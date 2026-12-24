#define _GNU_SOURCE
#include "bus.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "waiter.h"

#define MAX_CALLS   100    // sin contestar a la vez por bus: con más de 128, el bus las rechaza
#define MAX_WAITING 1000   // señales sin leer: a partir de ahí se pierden las más antiguas

typedef struct { DBusMessage** items; size_t first, count; } Queue;   // anillo de MAX_WAITING

struct Listener {
    DBusBusType     bus;
    char*           rule;
    DBusConnection* connection;   // solo el hilo
    pthread_mutex_t lock;
    Queue           queue;        // con lock
    char            error[256];   // se escribe antes de LISTENER_ENDED
    atomic_int      state, owners;
    atomic_bool     closed;
    Listener*       next;
};

static pthread_once_t  once = PTHREAD_ONCE_INIT;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Call*           new_calls;       // con lock, como los dos siguientes
static Listener*       new_listeners;
static bool            stopping;
static int             wake_fd = -1;
static pthread_t       thread;
static bool            running;         // el hilo está en marcha (tras once)

static void wake(void) {
    uint64_t one = 1;
    ssize_t n = write(wake_fd, &one, sizeof one);
    (void)n;   // lleno: ya está avisado
}

// ---------------------------------------------------------------------------
// El hilo
// ---------------------------------------------------------------------------

typedef struct {   // una por bus
    DBusConnection* connection;
    Call*           waiting;      // enviadas, sin respuesta
    int             sent;         // cuántas
    Call*           held;         // por enviar, en orden: no caben más a la vez
    Call**          held_end;
} Shared;

static DBusConnection* open_bus(DBusBusType bus, char* error, size_t size) {
    DBusError e;
    dbus_error_init(&e);
    DBusConnection* c = dbus_bus_get_private(bus, &e);
    if (!c) snprintf(error, size, "%s", dbus_error_is_set(&e) ? e.message : "could not connect to the bus");
    else dbus_connection_set_exit_on_disconnect(c, FALSE);
    dbus_error_free(&e);
    return c;
}

static void close_bus(DBusConnection* c) {
    dbus_connection_close(c);
    dbus_connection_unref(c);
}

// Termina una llamada: con respuesta (se queda con ella) o con un error.
static void call_finish(Call* call, DBusMessage* reply, const char* error) {
    call->reply = reply;
    if (!reply) snprintf(call->error, sizeof call->error, "%s", error);
    atomic_store(&call->done, true);
    waiter_wake();
    call_release(call);
}

static void call_send(Shared* shared, Call* call) {
    char error[256] = "";
    if (atomic_load(&call->cancelled)) {
        call_finish(call, NULL, "cancelled");
        return;
    }
    if (!shared->connection) shared->connection = open_bus(call->bus, error, sizeof error);
    if (!shared->connection) {
        call_finish(call, NULL, error);
        return;
    }
    if (!dbus_connection_send(shared->connection, call->message, &call->serial)) {
        call_finish(call, NULL, "out of memory");
        return;
    }
    call->next = shared->waiting;
    shared->waiting = call;
    shared->sent++;
}

static void call_hold(Shared* shared, Call* call) {
    call->next = NULL;
    *shared->held_end = call;
    shared->held_end = &call->next;
}

// Saca de la cola lo que ya cabe.
static void shared_send(Shared* shared) {
    while (shared->held && shared->sent < MAX_CALLS) {
        Call* call = shared->held;
        shared->held = call->next;
        if (!shared->held) shared->held_end = &shared->held;
        call_send(shared, call);
    }
}

// Nadie atiende aquí llamadas de otros: se contesta, para que no esperen.
static void refuse(DBusConnection* c, DBusMessage* m) {
    if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_METHOD_CALL || dbus_message_get_no_reply(m)) return;
    DBusMessage* reply = dbus_message_new_error(m, DBUS_ERROR_UNKNOWN_METHOD, "This program has no methods");
    if (!reply) return;
    dbus_connection_send(c, reply, NULL);
    dbus_message_unref(reply);
}

static void shared_read(Shared* shared) {
    DBusMessage* m;
    while ((m = dbus_connection_pop_message(shared->connection))) {
        int type = dbus_message_get_type(m);
        if (type == DBUS_MESSAGE_TYPE_METHOD_RETURN || type == DBUS_MESSAGE_TYPE_ERROR) {
            dbus_uint32_t serial = dbus_message_get_reply_serial(m);
            for (Call** at = &shared->waiting; *at; at = &(*at)->next) {
                if ((*at)->serial != serial) continue;
                Call* call = *at;
                *at = call->next;
                shared->sent--;
                call_finish(call, dbus_message_ref(m), NULL);
                break;
            }
        } else refuse(shared->connection, m);
        dbus_message_unref(m);
    }
    if (dbus_connection_get_is_connected(shared->connection)) return;
    close_bus(shared->connection);   // la siguiente llamada abre otra
    shared->connection = NULL;
    while (shared->waiting) {
        Call* call = shared->waiting;
        shared->waiting = call->next;
        shared->sent--;
        call_finish(call, NULL, "the bus closed the connection");
    }
}

// Quita de una lista las canceladas y las que agotaron su plazo; cuenta
// cuántas en `removed` y da el plazo más cercano.
static uint64_t list_expire(Call** list, uint64_t now, uint64_t nearest, int* removed) {
    for (Call** at = list; *at;) {
        Call* call = *at;
        bool cancelled = atomic_load(&call->cancelled);
        if (cancelled || call->deadline_ns <= now) {
            *at = call->next;
            (*removed)++;
            call_finish(call, NULL, cancelled ? "cancelled" : "no answer in time");
            continue;
        }
        if (call->deadline_ns < nearest) nearest = call->deadline_ns;
        at = &call->next;
    }
    return nearest;
}

static uint64_t shared_expire(Shared* shared, uint64_t now, uint64_t nearest) {
    int gone = 0, unsent = 0;
    nearest = list_expire(&shared->waiting, now, nearest, &gone);
    shared->sent -= gone;
    nearest = list_expire(&shared->held, now, nearest, &unsent);
    shared->held_end = &shared->held;
    while (*shared->held_end) shared->held_end = &(*shared->held_end)->next;
    // Dejó hueco y hay cola: otra vuelta en seguida.
    return shared->held && shared->sent < MAX_CALLS ? now : nearest;
}

static void listener_end(Listener* l) {
    if (l->connection) close_bus(l->connection);
    l->connection = NULL;
    atomic_store(&l->state, LISTENER_ENDED);
    waiter_wake();
    listener_release(l);
}

static bool listener_open(Listener* l) {
    if (atomic_load(&l->closed)) return false;
    l->connection = open_bus(l->bus, l->error, sizeof l->error);
    if (!l->connection) return false;
    DBusError e;
    dbus_error_init(&e);
    dbus_bus_add_match(l->connection, l->rule, &e);   // espera a que el bus la acepte
    bool ok = !dbus_error_is_set(&e);
    if (!ok) snprintf(l->error, sizeof l->error, "%s", e.message);
    dbus_error_free(&e);
    if (ok) {
        atomic_store(&l->state, LISTENER_READY);
        waiter_wake();
    }
    return ok;
}

// NameAcquired y NameLost llegan a todas las conexiones, sin pedirlas.
static bool is_own_name(DBusMessage* m) {
    return dbus_message_get_destination(m) && dbus_message_has_sender(m, DBUS_SERVICE_DBUS) &&
           (dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameAcquired") ||
            dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameLost"));
}

static void listener_read(Listener* l) {
    DBusMessage* m;
    bool any = false;
    while ((m = dbus_connection_pop_message(l->connection))) {
        if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_SIGNAL || is_own_name(m) ||
            dbus_message_has_interface(m, DBUS_INTERFACE_LOCAL)) {
            refuse(l->connection, m);
            dbus_message_unref(m);
            continue;
        }
        DBusMessage* lost = NULL;
        pthread_mutex_lock(&l->lock);
        Queue* q = &l->queue;
        if (q->count == MAX_WAITING) {
            lost = q->items[q->first];
            q->first = (q->first + 1) % MAX_WAITING;
            q->count--;
        }
        q->items[(q->first + q->count++) % MAX_WAITING] = m;
        pthread_mutex_unlock(&l->lock);
        if (lost) dbus_message_unref(lost);
        any = true;
    }
    if (any) waiter_wake();
}

static void poll_add(struct pollfd* fds, nfds_t* n, DBusConnection* c) {
    int fd = -1;
    if (!c || !dbus_connection_get_unix_fd(c, &fd)) return;
    fds[*n].fd = fd;
    fds[*n].events = (short)(POLLIN | (dbus_connection_has_messages_to_send(c) ? POLLOUT : 0));
    fds[(*n)++].revents = 0;
}

static void* run(void* unused) {
    (void)unused;
    Shared shared[2] = {0};      // DBUS_BUS_SESSION y DBUS_BUS_SYSTEM
    for (int i = 0; i < 2; i++) shared[i].held_end = &shared[i].held;
    Listener* listeners = NULL;
    struct pollfd* fds = NULL;
    size_t capacity = 0;
    for (;;) {
        pthread_mutex_lock(&lock);
        Call* calls = new_calls;
        Listener* fresh = new_listeners;
        new_calls = NULL;
        new_listeners = NULL;
        bool stop = stopping;
        pthread_mutex_unlock(&lock);

        // Llegan apiladas: se les da la vuelta para enviarlas en orden.
        Call* ordered = NULL;
        while (calls) {
            Call* next = calls->next;
            calls->next = ordered;
            ordered = calls;
            calls = next;
        }
        while (ordered) {
            Call* call = ordered;
            ordered = call->next;
            if (stop) call_finish(call, NULL, "the program is ending");
            else call_hold(&shared[call->bus == DBUS_BUS_SYSTEM], call);
        }
        while (fresh) {
            Listener* l = fresh;
            fresh = l->next;
            if (stop || !listener_open(l)) {
                listener_end(l);
                continue;
            }
            l->next = listeners;
            listeners = l;
        }

        nfds_t count = 3;
        for (int i = 0; i < 2; i++) {
            if (!stop) shared_send(&shared[i]);
            if (!shared[i].connection) continue;
            dbus_connection_read_write(shared[i].connection, 0);
            shared_read(&shared[i]);
        }
        for (Listener** at = &listeners; *at;) {
            Listener* l = *at;
            bool closed = stop || atomic_load(&l->closed);
            if (!closed) {
                dbus_connection_read_write(l->connection, 0);
                listener_read(l);
                if (!dbus_connection_get_is_connected(l->connection)) {
                    snprintf(l->error, sizeof l->error, "the bus closed the connection");
                    closed = true;
                }
            }
            if (closed) {
                *at = l->next;
                listener_end(l);
                continue;
            }
            count++;
            at = &l->next;
        }
        if (stop) break;

        uint64_t now = waiter_now_ns();
        uint64_t nearest = shared_expire(&shared[1], now, shared_expire(&shared[0], now, UINT64_MAX));
        int timeout = -1;
        if (nearest != UINT64_MAX) {
            uint64_t ms = nearest > now ? (nearest - now) / 1000000 + 1 : 0;
            timeout = ms > 60000 ? 60000 : (int)ms;
        }
        if (count > capacity) {
            struct pollfd* bigger = realloc(fds, count * 2 * sizeof *fds);
            if (!bigger) {
                usleep(10000);
                continue;
            }
            fds = bigger;
            capacity = count * 2;
        }
        nfds_t n = 0;
        fds[n++] = (struct pollfd){ .fd = wake_fd, .events = POLLIN };
        poll_add(fds, &n, shared[0].connection);
        poll_add(fds, &n, shared[1].connection);
        for (Listener* l = listeners; l; l = l->next) poll_add(fds, &n, l->connection);
        poll(fds, n, timeout);
        uint64_t seen;
        ssize_t r = read(wake_fd, &seen, sizeof seen);
        (void)r;
    }
    for (int i = 0; i < 2; i++) {
        *shared[i].held_end = shared[i].waiting;   // las dos listas, a la vez
        shared[i].waiting = shared[i].held;
        while (shared[i].waiting) {
            Call* call = shared[i].waiting;
            shared[i].waiting = call->next;
            call_finish(call, NULL, "the program is ending");
        }
        if (!shared[i].connection) continue;
        dbus_connection_flush(shared[i].connection);
        close_bus(shared[i].connection);
    }
    free(fds);
    return NULL;
}

static void stop_thread(void) {
    pthread_mutex_lock(&lock);
    stopping = true;
    pthread_mutex_unlock(&lock);
    wake();
    pthread_join(thread, NULL);
}

static void start_thread(void) {
    if (!dbus_threads_init_default()) return;
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd < 0) return;
    sigset_t all, before;   // las señales son del programa
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    running = pthread_create(&thread, NULL, run, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    if (running) atexit(stop_thread);
}

// ---------------------------------------------------------------------------
// Llamadas
// ---------------------------------------------------------------------------

Call* call_start(DBusBusType bus, DBusMessage* message, double timeout) {
    pthread_once(&once, start_thread);
    Call* call = running ? calloc(1, sizeof *call) : NULL;
    if (!call) {
        dbus_message_unref(message);
        return NULL;
    }
    call->bus = bus;
    call->message = message;
    call->deadline_ns = waiter_now_ns() + (uint64_t)(timeout * 1e9);
    atomic_init(&call->owners, 2);
    pthread_mutex_lock(&lock);
    bool late = stopping;
    if (!late) {
        call->next = new_calls;
        new_calls = call;
    }
    pthread_mutex_unlock(&lock);
    if (late) call_finish(call, NULL, "the program is ending");
    else wake();
    return call;
}

void call_cancel(Call* call) {
    if (atomic_load(&call->done)) return;
    atomic_store(&call->cancelled, true);
    wake();
}

void call_release(Call* call) {
    if (!call || atomic_fetch_sub(&call->owners, 1) != 1) return;
    dbus_message_unref(call->message);
    if (call->reply) dbus_message_unref(call->reply);
    free(call);
}

// ---------------------------------------------------------------------------
// Señales
// ---------------------------------------------------------------------------

Listener* listener_start(DBusBusType bus, const char* rule) {
    pthread_once(&once, start_thread);
    Listener* l = running ? calloc(1, sizeof *l) : NULL;
    if (!l) return NULL;
    l->bus = bus;
    l->rule = strdup(rule);
    l->queue.items = calloc(MAX_WAITING, sizeof *l->queue.items);
    pthread_mutex_init(&l->lock, NULL);
    atomic_init(&l->owners, 1);
    if (!l->rule || !l->queue.items) {
        listener_release(l);
        return NULL;
    }
    atomic_store(&l->owners, 2);
    pthread_mutex_lock(&lock);
    bool late = stopping;
    if (!late) {
        l->next = new_listeners;
        new_listeners = l;
    }
    pthread_mutex_unlock(&lock);
    if (late) listener_end(l);
    else wake();
    return l;
}

ListenerState listener_state(Listener* l) { return (ListenerState)atomic_load(&l->state); }
const char*   listener_error(Listener* l) { return l->error; }

DBusMessage* listener_take(Listener* l) {
    DBusMessage* m = NULL;
    pthread_mutex_lock(&l->lock);
    if (l->queue.count) {
        m = l->queue.items[l->queue.first];
        l->queue.first = (l->queue.first + 1) % MAX_WAITING;
        l->queue.count--;
    }
    pthread_mutex_unlock(&l->lock);
    return m;
}

void listener_close(Listener* l) {
    atomic_store(&l->closed, true);
    wake();
}

void listener_retain(Listener* l) { atomic_fetch_add(&l->owners, 1); }

void listener_release(Listener* l) {
    if (!l || atomic_fetch_sub(&l->owners, 1) != 1) return;
    DBusMessage* m;
    while (l->queue.items && (m = listener_take(l))) dbus_message_unref(m);
    free(l->queue.items);
    free(l->rule);
    pthread_mutex_destroy(&l->lock);
    free(l);
}

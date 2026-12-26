#define _GNU_SOURCE
#include "children.h"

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

#define GRACE_NS  1000000000ull    // lo que se espera a que acabe por las buenas
#define MAX_HELD  (1024u * 1024)   // líneas que nadie ha pedido: con más, deja de leerse
#define AT_ONCE   (1024u * 1024)   // de una tubería en cada vuelta
#define MAX_TAIL  (4u * 1024 * 1024)   // lo que queda en la tubería de uno que ya terminó

static pthread_once_t  once = PTHREAD_ONCE_INIT;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   // la lista y todo lo de cada proceso
static pthread_cond_t  launched = PTHREAD_COND_INITIALIZER;
static Child*          children;
static int64_t         last_id;
static bool            ending;
static bool            running;
static int             wake_fd = -1;
static pthread_t       thread;

// Solo del hilo:
static Bytes noise;          // para stderr, que se escribe sin el candado
static bool  something_done; // avisar a las esperas

static void wake(void) {
    uint64_t one = 1;
    ssize_t n = write(wake_fd, &one, sizeof one);
    (void)n;
}

// ---------------------------------------------------------------------------

static void bytes_free(Bytes* b) {
    free(b->data);
    *b = (Bytes){ 0 };
}

static void bytes_drop(Bytes* b, size_t length) {
    b->start += length;
    if (b->start < b->end) return;
    b->start = b->end = 0;
    if (b->capacity > MAX_HELD) bytes_free(b);
}

static bool bytes_add(Bytes* b, const char* data, size_t length) {
    if (b->start && b->start >= b->end / 2) {   // el hueco del principio, si ya compensa
        memmove(b->data, b->data + b->start, bytes_size(b));
        b->end -= b->start;
        b->start = 0;
    }
    if (b->end + length > b->capacity) {
        size_t capacity = b->capacity ? b->capacity : 4096;
        while (capacity < b->end + length) capacity *= 2;
        char* bigger = realloc(b->data, capacity);
        if (!bigger) return false;
        b->data = bigger;
        b->capacity = capacity;
    }
    if (length) memcpy(b->data + b->end, data, length);
    b->end += length;
    return true;
}

static void close_fd(int* fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

// ---------------------------------------------------------------------------
// Dueños. Todo con el candado puesto.
// ---------------------------------------------------------------------------

static void drop_ask(Ask* a) {
    if (--a->owners > 0) return;
    free(a->text);
    free(a->mark);
    free(a->answer);
    free(a);
}

static void drop_child(Child* c) {
    if (--c->owners > 0) return;
    launch_free(&c->what);
    bytes_free(&c->input);
    bytes_free(&c->output);
    bytes_free(&c->errors);
    free(c->mark);
    free(c);
}

// La primera de la cola acaba, con su respuesta o sin ella.
static void answer_first(Child* c, const char* text, size_t length) {
    Ask* a = c->asks;
    c->asks = a->next;
    a->next = NULL;
    a->child = NULL;
    if (text && !a->abandoned && (a->answer = malloc(length + 1))) {
        memcpy(a->answer, text, length);
        a->answer[length] = '\0';
        a->answer_length = length;
    }
    atomic_store(&a->done, true);
    something_done = true;
    drop_ask(a);
}

static void kill_child(Child* c) {
    if (c->killed || c->detached || !c->at.pid) return;
    c->killed = true;
    launch_kill(&c->at);
}

static void fail(Child* c, const char* text) {
    if (!c->error[0]) snprintf(c->error, sizeof c->error, "%s", text);
    kill_child(c);
}

// ---------------------------------------------------------------------------
// Las líneas y la cola de process.ask
// ---------------------------------------------------------------------------

static void converse(Child* c, uint64_t now) {
    bool deaf = c->at.in < 0;                       // ya no se le puede mandar nada
    bool mute = c->at.out < 0;                      // ni va a decir más
    bool over = c->stopping || c->killed;           // lo que diga ya no es de nadie
    for (;;) {
        Ask* a = over ? NULL : c->asks;
        if (a && !a->begun) {
            if (a->text && (deaf || mute)) {
                answer_first(c, NULL, 0);
                continue;
            }
            // La anterior ya contestó, aunque no hubiera leído todo lo suyo: detrás.
            if (a->text && !bytes_size(&c->input)) {
                bytes_free(&c->input);
                c->input = (Bytes){ .data = a->text, .end = a->length, .capacity = a->length };
                a->text = NULL;
            } else if (a->text && !bytes_add(&c->input, a->text, a->length)) {
                answer_first(c, NULL, 0);
                continue;
            }
            free(a->text);
            a->text = NULL;
            a->begun = true;
            a->until = a->limit ? now + a->limit : 0;
            free(c->mark);
            c->mark = strdup(a->mark);
        }
        const char* line = bytes_at(&c->output);
        const char* end = memchr(line + c->looked, '\n', bytes_size(&c->output) - c->looked);
        if (!end) {
            c->looked = bytes_size(&c->output);
            break;
        }
        size_t length = (size_t)(end - line);
        if (!over && !c->mark) break;   // nadie ha dicho qué busca: que espere
        size_t mark = c->mark ? strlen(c->mark) : 0;
        bool marked = c->mark && length >= mark && memcmp(line, c->mark, mark) == 0;
        if (marked && !a && !over) break;   // una respuesta que aún no se ha pedido
        if (marked && a) answer_first(c, line + mark, length - mark);
        else if (!marked) bytes_add(&noise, line, length + 1);
        bytes_drop(&c->output, length + 1);
        c->looked = 0;
    }
    while (c->asks && (over || mute)) answer_first(c, NULL, 0);
    if (bytes_size(&c->output) > MAX_LINE && c->looked > MAX_LINE) {
        kill_child(c);
        bytes_free(&c->output);
        c->looked = 0;
        while (c->asks) answer_first(c, NULL, 0);
    }
}

// ---------------------------------------------------------------------------
// Tuberías
// ---------------------------------------------------------------------------

static void read_some(Child* c, int* fd, Bytes* into, size_t at_most) {
    static char part[256 * 1024];
    for (size_t total = 0; *fd >= 0 && total < at_most;) {
        ssize_t n = read(*fd, part, sizeof part);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n <= 0) {
            close_fd(fd);
            return;
        }
        total += (size_t)n;
        if (c->run && bytes_size(into) + (size_t)n > MAX_LINE) fail(c, "the output is larger than 128 MB");
        else if (!bytes_add(into, part, (size_t)n)) fail(c, "out of memory");
    }
}

static void write_some(Child* c) {
    for (size_t total = 0; c->at.in >= 0 && bytes_size(&c->input);) {
        if (total >= AT_ONCE) return;   // que el script no espere el candado
        ssize_t n = write(c->at.in, bytes_at(&c->input), bytes_size(&c->input));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n < 0) {   // cerró su entrada: lo que tenga que decir, por su salida
            bytes_free(&c->input);
            close_fd(&c->at.in);
            return;
        }
        total += (size_t)n;
        bytes_drop(&c->input, (size_t)n);
    }
    if (c->run) close_fd(&c->at.in);
}

// ---------------------------------------------------------------------------
// El hilo
// ---------------------------------------------------------------------------

static void finished(Child* c) {
    c->fresh = false;
    launch_free(&c->what);
    bytes_free(&c->input);
    atomic_store(&c->done, true);
    something_done = true;
}

// Terminó: lo que dejó dicho, su estado, y nada suyo abierto.
static void end_child(Child* c, uint64_t now) {
    if (!c->detached) launch_kill(&c->at);   // lo que quede de su grupo, antes de vaciar
    read_some(c, &c->at.out, &c->output, MAX_TAIL);
    read_some(c, &c->at.err, &c->errors, MAX_TAIL);
    c->status = launch_reap(&c->at);
    close_fd(&c->at.in);
    close_fd(&c->at.out);
    close_fd(&c->at.err);
    if (!c->run) converse(c, now);
    finished(c);
}

static void launch_fresh(void) {
    for (;;) {
        Child* c = children;
        while (c && !c->fresh) c = c->next;
        if (!c) return;
        c->fresh = false;
        if (c->want_kill || c->want_stop) {
            snprintf(c->error, sizeof c->error, "cancelled");
            finished(c);
            pthread_cond_broadcast(&launched);
            continue;
        }
        // Sin el candado: c->what no la toca nadie más y arrancar puede tardar.
        Launched at;
        char error[sizeof c->error] = "";
        pthread_mutex_unlock(&lock);
        bool ok = launch(&c->what, &at, error, sizeof error);
        pthread_mutex_lock(&lock);
        c->at = at;
        c->pid = at.pid;
        c->until = c->limit ? waiter_now_ns() + c->limit : 0;
        if (!ok) {
            memcpy(c->error, error, sizeof error);
            c->forget = true;
            finished(c);
        }
        pthread_cond_broadcast(&launched);
    }
}

// Los encargos y los plazos. Da cuándo hay que volver a mirarlo (0: cuando pase algo).
static uint64_t attend(Child* c, uint64_t now) {
    if (atomic_load(&c->done)) {
        if (!c->run) converse(c, now);   // puede quedar una respuesta suya sin pedir
        return 0;
    }
    if (c->want_kill) kill_child(c);
    if (c->want_stop && !c->stopping) {
        c->stopping = true;
        c->stop_until = now + GRACE_NS;
        bytes_free(&c->input);
        close_fd(&c->at.in);
    }
    if (c->run && c->until && now >= c->until && !c->killed) {
        char text[96];
        snprintf(text, sizeof text, "it took longer than %g seconds", (double)c->limit / 1e9);
        fail(c, text);
    }
    if (c->stopping && now >= c->stop_until) kill_child(c);
    if (!c->run) {
        if (c->asks && c->asks->begun && c->asks->until && now >= c->asks->until) kill_child(c);
        converse(c, now);
    }
    if (c->killed) return 0;
    if (c->stopping) return c->stop_until;
    return c->run ? c->until : c->asks && c->asks->begun ? c->asks->until : 0;
}

static void say_noise(void) {
    while (bytes_size(&noise)) {
        ssize_t n = write(STDERR_FILENO, bytes_at(&noise), bytes_size(&noise));
        if (n > 0) {
            bytes_drop(&noise, (size_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        struct pollfd p = { .fd = STDERR_FILENO, .events = POLLOUT };
        if (n < 0 && errno == EAGAIN && poll(&p, 1, 1000) > 0 && (p.revents & POLLOUT)) continue;
        bytes_free(&noise);   // nadie lo lee
    }
}

enum { AT_END, AT_IN, AT_OUT, AT_ERR, FDS };   // los cuatro de cada proceso en `polled`

static void* run(void* unused) {
    (void)unused;
    struct pollfd* polled = NULL;
    size_t room = 0;
    pthread_mutex_lock(&lock);
    for (;;) {
        for (Child* c = children; ending && c; c = c->next) {
            if (c->run) c->want_kill = true;
            else if (!c->detached) c->want_stop = true;
        }
        launch_fresh();

        uint64_t now = waiter_now_ns(), next = 0;
        size_t count = 0;
        bool alive = false;
        for (Child** at = &children; *at;) {
            Child* c = *at;
            uint64_t when = attend(c, now);
            if (when && (!next || when < next)) next = when;
            if (atomic_load(&c->done) && (c->run || c->forget)) {
                *at = c->next;
                drop_child(c);
                continue;
            }
            alive = alive || (!atomic_load(&c->done) && !c->detached);
            count++;
            at = &c->next;
        }
        if (ending && !alive) break;

        size_t needed = 1 + count * FDS;
        if (needed > room) {
            struct pollfd* more = realloc(polled, needed * 2 * sizeof *polled);
            if (more) {
                polled = more;
                room = needed * 2;
            } else {
                count = room ? (room - 1) / FDS : 0;   // los demás, en otra vuelta
            }
        }
        struct pollfd only = { .fd = wake_fd, .events = POLLIN };
        struct pollfd* fds = polled ? polled : &only;
        fds[0] = only;
        Child* c = children;
        for (size_t i = 0; i < count; i++, c = c->next) {
            struct pollfd* p = &fds[1 + i * FDS];
            for (int k = 0; k < FDS; k++) p[k] = (struct pollfd){ .fd = -1, .events = POLLIN };
            if (atomic_load(&c->done)) continue;
            p[AT_END].fd = c->at.pidfd;
            p[AT_IN].events = POLLOUT;
            if (c->run || bytes_size(&c->input)) p[AT_IN].fd = c->at.in;
            // Lo que nadie pide se queda en la tubería: se para él, no crece esto.
            if (c->run || c->asks || c->stopping || c->killed || bytes_size(&c->output) < MAX_HELD) p[AT_OUT].fd = c->at.out;
            p[AT_ERR].fd = c->at.err;
        }
        pthread_mutex_unlock(&lock);

        if (something_done) waiter_wake();
        something_done = false;
        say_noise();
        int ms = -1;
        if (next) {
            now = waiter_now_ns();
            uint64_t left = next > now ? (next - now + 999999) / 1000000 : 0;
            ms = left > 60000 ? 60000 : (int)left;
        }
        int ready = poll(fds, (nfds_t)(1 + count * FDS), ms);

        pthread_mutex_lock(&lock);
        if (ready <= 0) continue;
        if (fds[0].revents) {
            uint64_t many;
            ssize_t n = read(wake_fd, &many, sizeof many);
            (void)n;
        }
        // Los nuevos entran por el final: los de antes siguen en el mismo orden.
        now = waiter_now_ns();
        c = children;
        for (size_t i = 0; i < count; i++, c = c->next) {
            struct pollfd* p = &fds[1 + i * FDS];
            if (p[AT_IN].revents) write_some(c);
            if (p[AT_OUT].revents) read_some(c, &c->at.out, &c->output, AT_ONCE);
            if (p[AT_ERR].revents) read_some(c, &c->at.err, &c->errors, AT_ONCE);
            if (p[AT_END].revents) end_child(c, now);
        }
    }
    pthread_mutex_unlock(&lock);
    if (something_done) waiter_wake();
    say_noise();
    launch_end();
    free(polled);
    bytes_free(&noise);
    return NULL;
}

static void stop_thread(void) {
    pthread_mutex_lock(&lock);
    ending = true;
    pthread_mutex_unlock(&lock);
    wake();
    pthread_join(thread, NULL);
}

static void start_thread(void) {
    // Con SIGCHLD ignorada (heredada) el sistema recoge a los hijos y su código se pierde.
    struct sigaction before;
    if (sigaction(SIGCHLD, NULL, &before) == 0 && before.sa_handler == SIG_IGN) signal(SIGCHLD, SIG_DFL);
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd < 0) return;
    // Sin señales en este hilo: son del programa (y escribir a uno que murió no debe terminarlo).
    sigset_t all, mask;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &mask);
    running = pthread_create(&thread, NULL, run, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &mask, NULL);
    if (running) atexit(stop_thread);
}

// ---------------------------------------------------------------------------
// Lo que llama el script
// ---------------------------------------------------------------------------

Child* child_new(void) {
    pthread_once(&once, start_thread);
    Child* c = running ? calloc(1, sizeof *c) : NULL;
    if (!c) return NULL;
    c->owners = 1;
    c->status = -1;
    c->at = (Launched){ .pidfd = -1, .in = -1, .out = -1, .err = -1 };
    return c;
}

bool child_start(Child* c, int* pid) {
    pthread_mutex_lock(&lock);
    bool late = ending;
    if (!late) {
        c->id = ++last_id;
        c->fresh = true;
        c->owners++;
        Child** end = &children;
        while (*end) end = &(*end)->next;
        *end = c;
        wake();
        while (pid && !c->pid && !atomic_load(&c->done)) pthread_cond_wait(&launched, &lock);
        if (pid) *pid = c->pid;
    }
    pthread_mutex_unlock(&lock);
    return !late;
}

Child* child_find(int64_t id) {
    pthread_mutex_lock(&lock);
    Child* c = children;
    while (c && (c->id != id || c->forget)) c = c->next;
    if (c) c->owners++;
    pthread_mutex_unlock(&lock);
    return c;
}

bool child_known(int64_t id) {
    pthread_mutex_lock(&lock);
    bool known = id > 0 && id <= last_id;
    pthread_mutex_unlock(&lock);
    return known;
}

bool child_alive(Child* c) {
    pthread_mutex_lock(&lock);
    bool alive = !atomic_load(&c->done) && !c->want_stop && !c->want_kill && !c->killed &&
                 (c->detached || c->at.out >= 0);
    if (alive) {   // el hilo puede no haberlo visto aún
        struct pollfd p[2] = { { .fd = c->at.pidfd, .events = POLLIN }, { .fd = c->at.out } };
        alive = poll(p, 2, 0) <= 0;
    }
    pthread_mutex_unlock(&lock);
    return alive;
}

static void order(Child* c, bool* what) {
    pthread_mutex_lock(&lock);
    *what = true;
    if (what == &c->forget) c->want_kill = true;
    pthread_mutex_unlock(&lock);
    wake();
}
void child_stop(Child* c) { order(c, &c->want_stop); }
void child_kill(Child* c) { order(c, &c->want_kill); }
void child_close(Child* c) { order(c, &c->forget); }

void child_release(Child* c) {
    pthread_mutex_lock(&lock);
    drop_child(c);
    pthread_mutex_unlock(&lock);
}

void ask_push(Child* c, Ask* a) {
    pthread_mutex_lock(&lock);
    a->owners = 2;
    a->child = c;
    Ask** end = &c->asks;
    while (*end) end = &(*end)->next;
    *end = a;
    pthread_mutex_unlock(&lock);
    wake();
}

void ask_leave(Ask* a) {
    pthread_mutex_lock(&lock);
    Child* c = a->child;
    if (c && a->text) {   // no se ha mandado: como si nunca se hubiera pedido
        Ask** at = &c->asks;
        while (*at != a) at = &(*at)->next;
        *at = a->next;
        drop_ask(a);
    } else {
        a->abandoned = true;   // su línea llegará: que no se la lleve la siguiente
    }
    drop_ask(a);
    pthread_mutex_unlock(&lock);
}

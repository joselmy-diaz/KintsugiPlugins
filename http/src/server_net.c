#define _GNU_SOURCE
#include "server_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <unistd.h>
#include "waiter.h"

#define MAX_WORKERS 512      // conexiones a la vez; las demás esperan en la cola del sistema
#define HEAD_MS     10000    // para mandar la cabecera entera
#define BODY_MS     30000    // y el cuerpo entero
#define SEND_MS     30000    // sin leer nada de la respuesta
#define LINGER_MS   1000     // para que lea la respuesta antes de cerrar
#define GRACE_MS    2000     // al parar, para lo que se está mandando
#define CHECK_MS    250      // leyendo un cuerpo: ¿ya se contestó sin él?
#define MAX_PENDING (8 * 1024 * 1024)   // de una respuesta abierta, sin que el cliente lo lea
#define STACK       (512 * 1024)

enum { ACT_NONE, ACT_READ, ACT_SEND, ACT_DROP };

typedef struct {
    pthread_t thread;
    int       fd;       // con net.lock: la conexión que lleva, o -1
} Worker;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  work;       // hay una conexión aceptada, o hay que parar
    pthread_cond_t  room;       // un hilo quedó libre, o hay que parar
    pthread_cond_t  idle_all;   // ninguna conexión en marcha
    Worker   workers[MAX_WORKERS];
    size_t   count, idle, busy;
    int      accepted[MAX_WORKERS];   // las que aún no ha cogido un hilo
    size_t   accepted_count;
    Conn    *first, *last;            // leídas, para el script
    bool     stopping;
    int      listener;
    int      stop_fd;           // legible desde que hay que parar
    size_t   max_head;
    const char* own_headers;    // de las respuestas que da el servidor por su cuenta
    pthread_t acceptor;
} net = { .lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .room = PTHREAD_COND_INITIALIZER,
          .idle_all = PTHREAD_COND_INITIALIZER, .listener = -1, .stop_fd = -1 };

// El que despierta al script no se cierra nunca: lo usan las señales y las esperas.
static int wake_fd = -1;
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;
static void make_wake_fd(void) { wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK); }
int net_wake_fd(void) { pthread_once(&wake_once, make_wake_fd); return wake_fd; }

void net_wake(void) {
    uint64_t one = 1;
    ssize_t n = write(net_wake_fd(), &one, sizeof one);
    (void)n;   // lleno: ya está despierto
}

void net_sleep(int ms) {
    struct pollfd p = { .fd = net_wake_fd(), .events = POLLIN };
    if (poll(&p, 1, ms) <= 0) return;
    uint64_t count;
    ssize_t n = read(p.fd, &count, sizeof count);
    (void)n;
}

static int64_t now_ms(void) { return (int64_t)(waiter_now_ns() / 1000000); }

// ---------------------------------------------------------------------------
// Leer y mandar (en el hilo de la conexión; el socket no bloquea)
// ---------------------------------------------------------------------------

// Espera datos hasta `until`. false si no llegaron o si hay que parar.
static bool readable(int fd, int64_t until) {
    for (;;) {
        int64_t left = until - now_ms();
        if (left <= 0) return false;
        struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = net.stop_fd, .events = POLLIN } };
        int n = poll(p, 2, (int)left);
        if (n < 0 && errno == EINTR) continue;
        return n > 0 && !p[1].revents;
    }
}

// Lee algo en el buffer, con un '\0' detrás. 0: se fue; -1: aún no hay nada.
static ssize_t receive(int fd, Bytes* in, size_t most) {
    if (!bytes_reserve(in, most)) return 0;
    ssize_t n;
    do n = recv(fd, in->data + in->length, most, 0); while (n < 0 && errno == EINTR);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? -1 : 0;
    in->length += (size_t)n;
    in->data[in->length] = '\0';
    return n;
}

static bool writable(int fd) {
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    int n;
    do n = poll(&p, 1, SEND_MS); while (n < 0 && errno == EINTR);
    return n > 0 && !(p.revents & (POLLERR | POLLHUP));
}

static bool send_bytes(int fd, const char* data, size_t length, int flags) {
    while (length) {
        ssize_t n = send(fd, data, length, MSG_NOSIGNAL | flags);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno != EAGAIN || !writable(fd))) return false;
        if (n > 0) {
            data += n;
            length -= (size_t)n;
        }
    }
    return true;
}

static void send_reply(int fd, Reply* r) {
    bool more = r->body.length || (r->file >= 0 && r->size > 0);
    if (!send_bytes(fd, r->head.data, r->head.length, more ? MSG_MORE : 0)) return;
    if (!send_bytes(fd, r->body.data, r->body.length, 0) || r->file < 0) return;
    off_t at = 0;
    while (at < r->size) {
        size_t part = r->size - at < 1 << 20 ? (size_t)(r->size - at) : 1 << 20;
        ssize_t n = sendfile(fd, r->file, &at, part);   // SIGPIPE está bloqueada en estos hilos
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) return;                             // el archivo menguó: se nota en la longitud
        if (n < 0 && (errno != EAGAIN || !writable(fd))) return;
    }
}

void reply_free(Reply* r) {
    bytes_free(&r->head);
    bytes_free(&r->body);
    if (r->file >= 0) close(r->file);
    r->file = -1;
}

static void text_reply(Reply* r, int status, const char* text) {
    char head[256];
    *r = (Reply){ .file = -1 };
    snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nConnection: close\r\nContent-Length: %zu\r\n"
             "Content-Type: text/plain; charset=utf-8\r\n", status, http_reason(status), strlen(text));
    bytes_text(&r->head, head);
    bytes_text(&r->head, net.own_headers);
    bytes_text(&r->head, "\r\n");
    bytes_text(&r->body, text);
}

static void send_text(int fd, int status, const char* text) {
    Reply r;
    text_reply(&r, status, text);
    send_reply(fd, &r);
    reply_free(&r);
}

// ---------------------------------------------------------------------------
// Una conexión
// ---------------------------------------------------------------------------

void conn_retain(Conn* c) { atomic_fetch_add(&c->owners, 1); }

void conn_release(Conn* c) {
    if (!c || atomic_fetch_sub(&c->owners, 1) != 1) return;
    request_free(&c->request);
    bytes_free(&c->body);
    reply_free(&c->reply);
    bytes_free(&c->out);
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->changed);
    free(c);
}

static bool give_answer(Conn* c, Reply* reply, bool open) {
    pthread_mutex_lock(&c->lock);
    bool ok = !c->answered;
    if (ok) {
        // Aquí fd sigue abierto: su hilo no lo cierra sin poner antes `answered`.
        // Quien solo cerró su mitad (POLLRDHUP) aún puede leer la respuesta.
        struct pollfd p = { .fd = c->fd };
        ok = !(poll(&p, 1, 0) > 0 && (p.revents & (POLLERR | POLLHUP)));
        c->answered = true;
        c->action = ok ? ACT_SEND : ACT_DROP;
        if (ok) {
            c->reply = *reply;
            c->streaming = open;
            *reply = (Reply){ .file = -1 };
        }
        pthread_cond_signal(&c->changed);
    }
    pthread_mutex_unlock(&c->lock);
    reply_free(reply);
    return ok;
}

bool conn_answer(Conn* c, Reply* reply) { return give_answer(c, reply, false); }
bool conn_open(Conn* c, Reply* reply) { return give_answer(c, reply, true); }

bool conn_send(Conn* c, const char* data, size_t length) {
    pthread_mutex_lock(&c->lock);
    bool ok = c->streaming && !c->finished && !c->left;
    if (ok) {
        // Una respuesta abierta la cierra el cliente: que cerrara solo su mitad ya es irse.
        struct pollfd p = { .fd = c->fd, .events = POLLRDHUP };
        c->left = poll(&p, 1, 0) > 0 && (p.revents & (POLLERR | POLLHUP | POLLRDHUP));
        ok = !c->left && c->out.length + length <= MAX_PENDING && bytes_add(&c->out, data, length);
        pthread_cond_signal(&c->changed);
    }
    pthread_mutex_unlock(&c->lock);
    return ok;
}

bool conn_finish(Conn* c) {
    pthread_mutex_lock(&c->lock);
    bool ok = c->streaming && !c->finished;
    c->finished = c->finished || c->streaming;
    pthread_cond_signal(&c->changed);
    pthread_mutex_unlock(&c->lock);
    return ok;
}

bool conn_answer_text(Conn* c, int status, const char* text) {
    Reply r;
    text_reply(&r, status, text);
    if (strcmp(c->request.method, "HEAD") == 0) bytes_free(&r.body);
    return conn_answer(c, &r);
}

bool conn_answered(Conn* c) {
    pthread_mutex_lock(&c->lock);
    bool answered = c->answered;
    pthread_mutex_unlock(&c->lock);
    return answered;
}

void conn_read_body(Conn* c) {
    atomic_store(&c->body_state, BODY_READING);
    pthread_mutex_lock(&c->lock);
    if (!c->answered) c->action = ACT_READ;
    pthread_cond_signal(&c->changed);
    pthread_mutex_unlock(&c->lock);
}

// Lee la cabecera. Si no vale, la contesta (o cierra sin más a quien no pidió nada).
static bool read_head(Conn* c) {
    Bytes in = {0};
    int64_t until = now_ms() + HEAD_MS;
    char* end = NULL;
    size_t seen = 0;
    int status = 0;
    while (!end && !status) {
        ssize_t n = receive(c->fd, &in, 4096);
        if (n == 0) break;
        if (n < 0) {
            if (readable(c->fd, until)) continue;
            if (in.length && now_ms() >= until) status = 408;
            break;
        }
        end = memmem(in.data + seen, in.length - seen, "\r\n\r\n", 4);
        seen = in.length > 3 ? in.length - 3 : 0;
        if ((end ? (size_t)(end - in.data) + 4 : in.length) > net.max_head) status = 431;
    }
    bool ok = end && !status;
    if (ok) {
        size_t head = (size_t)(end - in.data) + 2;   // con el \r\n de la última línea
        ok = request_parse(&c->request, in.data, head) && bytes_add(&c->body, in.data + head + 2, in.length - head - 2);
        if (!ok) status = 400;
    }
    bytes_free(&in);
    if (status) send_text(c->fd, status, status == 408 ? "the request took too long\n" : status == 431 ? "the headers are too large\n" : "bad request\n");
    return ok;
}

// El cuerpo entero en c->body. false si no llegó, o si ya se contestó sin él.
static bool read_body(Conn* c) {
    size_t length = (size_t)c->request.length;
    int64_t until = now_ms() + BODY_MS;
    if (c->request.expects && c->body.length < length) {
        static const char GO[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (!send_bytes(c->fd, GO, sizeof GO - 1, 0)) return false;
    }
    while (c->body.length < length) {
        size_t left = length - c->body.length;
        ssize_t n = receive(c->fd, &c->body, left < 65536 ? left : 65536);
        if (n == 0) return false;
        if (n > 0) continue;
        int64_t soon = now_ms() + CHECK_MS;
        if (!readable(c->fd, soon < until ? soon : until) && (now_ms() >= until || conn_answered(c))) return false;
        struct pollfd stop = { .fd = net.stop_fd, .events = POLLIN };
        if (poll(&stop, 1, 0) > 0) return false;
    }
    return c->body.length == length;   // de más: otra petición pegada
}

// Deja la petición al script. false si se está parando.
static bool hand_over(Conn* c) {
    static uint64_t last_id;   // con net.lock
    pthread_mutex_lock(&net.lock);
    bool ok = !net.stopping;
    if (ok) {
        c->id = ++last_id;
        conn_retain(c);
        if (net.last) net.last->next = c; else net.first = c;
        net.last = c;
    }
    pthread_mutex_unlock(&net.lock);
    if (ok) net_wake();
    return ok;
}

// Manda lo que va dando el script hasta conn_finish, o hasta que el cliente se va.
static void send_stream(Conn* c) {
    for (;;) {
        pthread_mutex_lock(&c->lock);
        while (!c->out.length && !c->finished && !c->left) pthread_cond_wait(&c->changed, &c->lock);
        Bytes part = c->out;
        c->out = (Bytes){0};
        bool left = c->left;
        pthread_mutex_unlock(&c->lock);
        bool ok = !left && part.length && send_bytes(c->fd, part.data, part.length, 0);
        bytes_free(&part);
        if (ok) continue;
        pthread_mutex_lock(&c->lock);
        c->left = true;
        pthread_mutex_unlock(&c->lock);
        return;
    }
}

static void answer_when_told(Conn* c) {
    for (;;) {
        pthread_mutex_lock(&c->lock);
        while (c->action == ACT_NONE) pthread_cond_wait(&c->changed, &c->lock);
        int action = c->action;
        c->action = ACT_NONE;
        pthread_mutex_unlock(&c->lock);
        if (action == ACT_SEND) {
            send_reply(c->fd, &c->reply);
            pthread_mutex_lock(&c->lock);
            bool open = c->streaming;
            pthread_mutex_unlock(&c->lock);
            if (open) send_stream(c);
        }
        if (action != ACT_READ) break;
        if (read_body(c)) {
            atomic_store(&c->body_state, BODY_READY);
        } else {
            pthread_mutex_lock(&c->lock);
            bool ours = !c->answered;   // si no, action dice qué mandar
            c->answered = true;
            pthread_mutex_unlock(&c->lock);
            atomic_store(&c->body_state, BODY_FAILED);
            waiter_wake();
            if (!ours) continue;
            send_text(c->fd, 400, "the body did not arrive\n");
            break;
        }
        waiter_wake();
    }
    // Contestada sin leer el cuerpo que alguien pidió: que no lo espere más.
    int reading = BODY_READING;
    if (atomic_compare_exchange_strong(&c->body_state, &reading, BODY_FAILED)) waiter_wake();
}

// Que lea la respuesta entera: cerrar con datos sin leer la cortaría.
static void linger(int fd) {
    shutdown(fd, SHUT_WR);
    char rest[16384];
    int64_t until = now_ms() + LINGER_MS;
    while (readable(fd, until)) {
        ssize_t n = recv(fd, rest, sizeof rest, 0);
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) break;
    }
}

static void attend(int fd) {
    Conn* c = calloc(1, sizeof *c);
    if (!c) return;
    atomic_init(&c->owners, 1);
    atomic_init(&c->body_state, BODY_NONE);
    c->fd = fd;
    c->reply.file = -1;
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->changed, NULL);
    struct sockaddr_storage from;
    socklen_t size = sizeof from;
    if (getpeername(fd, (struct sockaddr*)&from, &size) == 0)
        getnameinfo((struct sockaddr*)&from, size, c->address, sizeof c->address, NULL, 0, NI_NUMERICHOST);
    if (read_head(c)) {
        if (hand_over(c)) answer_when_told(c);
        else send_text(fd, 503, "the server is stopping\n");
    }
    linger(fd);
    conn_release(c);
}

// ---------------------------------------------------------------------------
// Los hilos
// ---------------------------------------------------------------------------

static void* work(void* data) {
    Worker* me = data;
    pthread_mutex_lock(&net.lock);
    for (;;) {
        net.idle++;
        pthread_cond_signal(&net.room);
        while (!net.accepted_count && !net.stopping) pthread_cond_wait(&net.work, &net.lock);
        net.idle--;
        if (net.stopping) break;   // las aceptadas que queden las cierra net_close
        me->fd = net.accepted[--net.accepted_count];
        net.busy++;
        pthread_mutex_unlock(&net.lock);
        attend(me->fd);
        pthread_mutex_lock(&net.lock);
        close(me->fd);   // con el candado: net_close no toca un número ya reutilizado
        me->fd = -1;
        if (--net.busy == 0) pthread_cond_broadcast(&net.idle_all);
    }
    pthread_mutex_unlock(&net.lock);
    return NULL;
}

// Con todas las señales bloqueadas: son del programa.
static bool start_thread(pthread_t* thread, void* (*run)(void*), void* data) {
    sigset_t all, before;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, STACK);
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    bool ok = pthread_create(thread, &attr, run, data) == 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    pthread_attr_destroy(&attr);
    return ok;
}

// Un hilo más. Con net.lock.
static bool add_worker(void) {
    if (net.count == MAX_WORKERS) return false;
    Worker* w = &net.workers[net.count];
    w->fd = -1;
    if (!start_thread(&w->thread, work, w)) return false;
    net.count++;
    return true;
}

static void* accept_all(void* unused) {
    (void)unused;
    for (;;) {
        // Sin un hilo para ella no se acepta: espera en la cola del sistema.
        pthread_mutex_lock(&net.lock);
        while (!net.stopping && net.idle <= net.accepted_count && !add_worker()) pthread_cond_wait(&net.room, &net.lock);
        while (!net.stopping && net.idle <= net.accepted_count) pthread_cond_wait(&net.room, &net.lock);
        bool stop = net.stopping;
        pthread_mutex_unlock(&net.lock);
        if (stop) return NULL;

        struct pollfd p[2] = { { .fd = net.listener, .events = POLLIN }, { .fd = net.stop_fd, .events = POLLIN } };
        if (poll(p, 2, -1) < 0) continue;
        if (p[1].revents) return NULL;
        int fd = accept4(net.listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {   // sin descriptores: a ver si se libera alguno
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM || errno == ENOBUFS) poll(p + 1, 1, 50);
            continue;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &(int){ 1 }, sizeof(int));
        pthread_mutex_lock(&net.lock);
        net.accepted[net.accepted_count++] = fd;
        pthread_cond_signal(&net.work);
        pthread_mutex_unlock(&net.lock);
    }
}

Conn* net_take(void) {
    pthread_mutex_lock(&net.lock);
    Conn* c = net.first;
    if (c) {
        net.first = c->next;
        if (!net.first) net.last = NULL;
        c->next = NULL;
    }
    pthread_mutex_unlock(&net.lock);
    return c;
}

static int listen_at(const char* host, int port, char* error, size_t size) {
    char service[16];
    snprintf(service, sizeof service, "%d", port);
    // localhost, siempre el de IPv4: es al que van los enlaces a 127.0.0.1.
    const char* name = strcmp(host, "localhost") == 0 ? "127.0.0.1" : host;
    struct addrinfo wanted = { .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE | AI_NUMERICSERV }, *found = NULL;
    int problem = getaddrinfo(name, service, &wanted, &found);
    if (problem) {
        snprintf(error, size, "%s: %s", host, gai_strerror(problem));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo* a = found; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &(int){ 1 }, sizeof(int));
        if (fd >= 0 && bind(fd, a->ai_addr, a->ai_addrlen) == 0 && listen(fd, SOMAXCONN) == 0) break;
        snprintf(error, size, "%s port %d: %s", host, port, strerror(errno));
        if (fd >= 0) close(fd);
        fd = -1;
    }
    freeaddrinfo(found);
    return fd;
}

bool net_open(const char* host, int* port, size_t max_head, const char* own_headers, char* error, size_t error_size) {
    if (net_wake_fd() < 0 || (net.stop_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) {
        snprintf(error, error_size, "%s", strerror(errno));
        return false;
    }
    net.listener = listen_at(host, *port, error, error_size);
    if (net.listener < 0) {
        close(net.stop_fd);
        return false;
    }
    struct sockaddr_storage at = {0};
    socklen_t size = sizeof at;
    getsockname(net.listener, (struct sockaddr*)&at, &size);
    *port = ntohs(at.ss_family == AF_INET6 ? ((struct sockaddr_in6*)&at)->sin6_port : ((struct sockaddr_in*)&at)->sin_port);
    pthread_mutex_lock(&net.lock);
    net.stopping = false;
    net.count = net.idle = net.busy = net.accepted_count = 0;
    net.max_head = max_head;
    net.own_headers = own_headers;
    bool ok = add_worker();   // con uno ya se atiende, aunque no haya más
    pthread_mutex_unlock(&net.lock);
    if (ok && start_thread(&net.acceptor, accept_all, NULL)) return true;
    snprintf(error, error_size, "could not start the threads");
    net.acceptor = pthread_self();   // no hay ninguno que esperar
    net_close();
    return false;
}

void net_close(void) {
    pthread_mutex_lock(&net.lock);
    net.stopping = true;
    pthread_cond_broadcast(&net.work);
    pthread_cond_broadcast(&net.room);
    pthread_mutex_unlock(&net.lock);
    uint64_t one = 1;
    ssize_t written = write(net.stop_fd, &one, sizeof one);
    (void)written;
    if (!pthread_equal(net.acceptor, pthread_self())) pthread_join(net.acceptor, NULL);
    close(net.listener);
    net.listener = -1;

    // Las que se quedaron sin leer por el script: que no lo esperen.
    for (Conn* c; (c = net_take());) {
        conn_answer_text(c, 503, "the server is stopping\n");
        conn_release(c);
    }
    pthread_mutex_lock(&net.lock);
    while (net.accepted_count) close(net.accepted[--net.accepted_count]);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += GRACE_MS / 1000;
    while (net.busy && pthread_cond_timedwait(&net.idle_all, &net.lock, &until) != ETIMEDOUT) {}
    // Clientes que no acaban de leer: se cortan.
    for (size_t i = 0; i < net.count; i++) if (net.workers[i].fd >= 0) shutdown(net.workers[i].fd, SHUT_RDWR);
    size_t count = net.count;
    pthread_mutex_unlock(&net.lock);
    for (size_t i = 0; i < count; i++) pthread_join(net.workers[i].thread, NULL);
    close(net.stop_fd);
    net.stop_fd = -1;
}

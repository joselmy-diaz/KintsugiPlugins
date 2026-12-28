// http.serve y lo que usa su handler: la parte del servidor que toca la VM,
// siempre en el hilo del script. Los sockets, en server_net.c.
//
//   http.serve({port: 8090, on_start: s => { print(s.port); }}, r => {
//       if (r.path == "/") { http.respond(r, {body: "hello"}); return; }
//       if (!http.send_file(r, "public" + r.path, {root: "public"})) { http.respond(r, {status: 404}); }
//   });
#define _GNU_SOURCE
#ifdef __linux__
#include <malloc.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "plugin_util.h"
#include "server_net.h"

#define MAX_HEAD (1024.0 * 1024)
#define MAX_BODY (1024.0 * 1024 * 1024)
#define AT_ONCE  16   // peticiones nuevas antes de volver a mirar las que esperaban

// ---------------------------------------------------------------------------
// Cabeceras de las respuestas
// ---------------------------------------------------------------------------

typedef struct { const char* function; Bytes* out; bool ok, type, etag; } HeaderWriter;

static bool write_header(HeaderWriter* w, const char* name, KValue value) {
    char number[64];
    const char* text = NULL;
    if (dc_is_string(value) && strlen(dc_string_chars(value)) == dc_string_len(value)) text = dc_string_chars(value);
    else if (kv_is_number(value)) {
        snprintf(number, sizeof number, "%.15g", kv_to_number(value));
        text = number;
    }
    bool good = text && http_is_token(name);
    // Un salto de línea en un valor añadiría otras cabeceras, u otra respuesta.
    for (const char* c = text; good && *c; c++) good = ((unsigned char)*c >= ' ' && *c != 0x7f) || *c == '\t';
    if (!good) {
        LOG_ERROR("%s: the header \"%s\" is not valid (a name and a text of one line)", w->function, name);
        return w->ok = false;
    }
    return w->ok = bytes_text(w->out, name) && bytes_text(w->out, ": ") && bytes_text(w->out, text) && bytes_text(w->out, "\r\n");
}

static bool add_header(const char* name, KValue value, void* data) {
    HeaderWriter* w = data;
    static const char* const OURS[] = { "Content-Length", "Transfer-Encoding", "Connection" };
    for (size_t i = 0; i < sizeof OURS / sizeof *OURS; i++) {
        if (strcasecmp(name, OURS[i]) != 0) continue;
        LOG_ERROR("%s: %s is written by the server", w->function, OURS[i]);
        return w->ok = false;
    }
    if (kv_is_null(value)) return true;
    if (strcasecmp(name, "Content-Type") == 0) w->type = true;
    if (strcasecmp(name, "ETag") == 0) w->etag = true;
    if (!dc_is_array(value)) return write_header(w, name, value);
    for (uint32_t i = 0; w->ok && i < dc_array_len(value); i++) write_header(w, name, dc_array_get(value, i));
    return w->ok;
}

// http.serve({headers}): van en todas las respuestas. Se guardan ya escritas.
typedef struct { char* name; Bytes lines; } Default;
typedef struct { Default* list; size_t count; Bytes own; bool ok, cache; } Defaults;

static bool add_default(const char* name, KValue value, void* data) {
    Defaults* d = data;
    d->ok = false;
    if (strcasecmp(name, "Content-Type") == 0 || strcasecmp(name, "ETag") == 0) {
        LOG_ERROR("http.serve: %s goes in each answer, not in headers", name);
        return false;
    }
    Default* more = realloc(d->list, (d->count + 1) * sizeof *more);
    if (!more) return false;
    d->list = more;
    Default* one = &d->list[d->count];
    *one = (Default){ .name = strdup(name) };
    if (!one->name) return false;
    d->count++;
    HeaderWriter w = { .function = "http.serve", .out = &one->lines, .ok = true };
    if (!add_header(name, value, &w)) return false;
    if (strcasecmp(name, "Cache-Control") == 0) d->cache = true;
    return d->ok = !one->lines.length || bytes_add(&d->own, one->lines.data, one->lines.length);
}

static void free_defaults(Defaults* d) {
    for (size_t i = 0; i < d->count; i++) {
        free(d->list[i].name);
        bytes_free(&d->list[i].lines);
    }
    free(d->list);
    bytes_free(&d->own);
}

static bool read_defaults(KValue headers, Defaults* d) {
    d->ok = true;
    if (!kv_is_null(headers) && !dc_is_dict(headers)) {
        LOG_ERROR("http.serve: headers must be an object ({name: value})");
        return false;
    }
    if (dc_is_dict(headers)) dc_dict_foreach(headers, add_default, d);
    // Un error no se guarda, si no se dice otra cosa.
    d->ok = d->ok && (d->cache || bytes_text(&d->own, "Cache-Control: no-store\r\n")) && bytes_text(&d->own, "");
    return d->ok;
}

typedef struct { const char* name; bool found; } Search;
static bool same_header(const char* name, KValue value, void* data) {
    (void)value;
    Search* s = data;
    s->found = strcasecmp(name, s->name) == 0;
    return !s->found;
}

// Las que la respuesta no da ella misma.
static bool write_defaults(const Defaults* d, KValue headers, Bytes* out) {
    for (size_t i = 0; i < d->count; i++) {
        Search s = { d->list[i].name, false };
        if (dc_is_dict(headers)) dc_dict_foreach(headers, same_header, &s);
        if (!s.found && d->list[i].lines.length && !bytes_add(out, d->list[i].lines.data, d->list[i].lines.length)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------

// Una llamada a handler: la petición y, si se paró en un await, su tarea.
typedef struct {
    Conn*    conn;      // NULL: es la de on_start
    VmTask*  task;
    uint64_t since;     // desde cuándo espera
} Call;

typedef struct {
    VM*    vm;
    KValue handler;
    size_t max_body;
    Defaults defaults;
    Call*  calls;
    size_t count, capacity;
    bool   stop;
} Server;

// Uno por proceso. Otras VMs solo comparan con la suya.
static _Atomic(Server*) running;

static Server* server_of(KContext* ctx) {
    Server* s = atomic_load(&running);
    return s && s->vm == kctx_vm(ctx) ? s : NULL;
}

// ---------------------------------------------------------------------------
// Señales
// ---------------------------------------------------------------------------

static const int SIGNALS[] = { SIGINT, SIGTERM, SIGHUP };
#define SIGNAL_COUNT (sizeof SIGNALS / sizeof *SIGNALS)
static volatile sig_atomic_t signalled;
static volatile sig_atomic_t signal_fd;

static void on_signal(int number) {
    int error = errno;
    if (signalled) {   // la segunda: el script no vuelve de lo que hace
        signal(number, SIG_DFL);
        raise(number);
    }
    signalled = 1;
    uint64_t one = 1;
    ssize_t n = write(signal_fd, &one, sizeof one);
    (void)n;
    errno = error;
}

static void catch_signals(struct sigaction* before) {
    signalled = 0;
    signal_fd = net_wake_fd();
    struct sigaction action = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < SIGNAL_COUNT; i++) {
        sigaction(SIGNALS[i], &action, &before[i]);
        // nohup: quien lo arrancó pidió que siguiera sin su terminal.
        if (SIGNALS[i] == SIGHUP && before[i].sa_handler == SIG_IGN) sigaction(SIGHUP, &before[i], NULL);
    }
}

static void restore_signals(const struct sigaction* before) {
    for (size_t i = 0; i < SIGNAL_COUNT; i++) sigaction(SIGNALS[i], &before[i], NULL);
}

// ---------------------------------------------------------------------------
// Las llamadas a handler
// ---------------------------------------------------------------------------

// La petición y sus cabeceras como las ve el script.
static KValue request_value(const Conn* c) {
    KValue r = dc_tree_new(), headers = dc_tree_new();
    for (size_t i = 0; i < c->request.header_count; i++) {
        const Header* h = &c->request.headers[i];
        KValue before = dc_dict_get(headers, h->name);
        if (dc_is_string(before)) {
            Bytes joined = {0};
            if (bytes_text(&joined, dc_string_chars(before)) && bytes_text(&joined, ", ") && bytes_text(&joined, h->value))
                kfn_put(headers, h->name, dc_string_new(joined.data));
            bytes_free(&joined);
        } else {
            kfn_put(headers, h->name, dc_string_new(h->value));
        }
    }
    dc_dict_put(r, "id", kv_int((int64_t)c->id));
    kfn_put(r, "method", dc_string_new(c->request.method));
    kfn_put(r, "path", dc_string_new(c->request.path));
    kfn_put(r, "query", dc_string_new(c->request.query));
    kfn_put(r, "headers", headers);
    kfn_put(r, "address", dc_string_new(c->address));
    dc_dict_put(r, "length", c->request.length < 0 ? KV_NULL : kv_int(c->request.length));
    return r;
}

// La llamada volvió o se paró. Si acabó, se quita (la última ocupa su sitio).
static void after_call(Server* s, size_t at, VmTask* task) {
    Call* call = &s->calls[at];
    call->task = task;
    if (task) {
        call->since = waiter_now_ns();
        return;
    }
    if (call->conn) {
        conn_answer_text(call->conn, 500, "internal error\n");   // nada si ya contestó
        conn_finish(call->conn);
        conn_release(call->conn);
    }
    s->calls[at] = s->calls[--s->count];
}

// Llama a function(value) como una tarea. Se queda con conn y con value.
static void call_function(Server* s, KValue function, Conn* conn, KValue value) {
    if (s->count == s->capacity) {
        size_t capacity = s->capacity ? s->capacity * 2 : 16;
        Call* more = realloc(s->calls, capacity * sizeof *more);
        if (!more) {
            if (conn) conn_answer_text(conn, 503, "out of memory\n");
            conn_release(conn);
            dc_release(value);
            return;
        }
        s->calls = more;
        s->capacity = capacity;
    }
    size_t at = s->count++;
    s->calls[at] = (Call){ .conn = conn };
    VmTask* task = NULL;
    dc_release(vm_call_task(s->vm, function, &value, 1, &task));
    dc_release(value);
    after_call(s, at, task);
}

static bool ending(const Server* s) {
    return s->stop || signalled || kvm_exit_requested(s->vm, NULL);
}

static void resume_ready(Server* s) {
    for (size_t i = 0; i < s->count && !ending(s);) {
        if (!vm_task_ready(s->calls[i].task)) {
            i++;
            continue;
        }
        VmTask *task = s->calls[i].task, *next = NULL;
        s->calls[i].task = NULL;
        size_t before = s->count;
        dc_release(vm_task_resume(s->vm, task, &next));
        after_call(s, i, next);
        if (s->count == before) i++;   // si acabó, en i está ahora otra
    }
}

// Quien acaba un trabajo en otro hilo (process, http.get...) llama a
// waiter_wake(), y entonces el servicio mira todas las esperas con wake_check,
// las más nuevas antes. Esta no termina nunca: es la más vieja, así que cuando
// la miran las demás ya constan como terminadas, y despierta al bucle.
static atomic_bool some_task;   // hay tareas esperando: si no, no hace falta

BEGIN_WAITER_CONTEXT(Watch)
END_WAITER_CONTEXT(Watch)
WAITER_CHECK(Watch) {
    (void)ctx;
    if (atomic_load(&some_task)) net_wake();
    return false;
}
WAITER_COMPLETE(Watch) { (void)ctx; return KV_NULL; }
WAITER_DEFAULT_CLEANUP(Watch)

static KValue start_watch(void) {
    WatchContext* watch = WAITER_NEW_CONTEXT(Watch);
    if (!watch) return KV_NULL;   // sin ella solo va más lento
    WaiterSpec spec = WAITER_SPEC(Watch, watch, "http.serve");
    spec.wake_check = true;
    spec.deadline_ns = waiter_now_ns() + 24 * 3600 * 1000000000ull;   // sin aviso no se mira
    spec.max_poll_ms = 60000;
    return waiter_start_spec(&spec);
}

// Cuánto dormir. Sin tareas, hasta que llegue algo. De las esperas con plazo
// (wait) o descriptor no avisa nadie: se miran cada vez más despacio, y el
// retraso no pasa del 6 % de lo que llevan esperando (de 1 a 20 ms).
static int pause_ms(const Server* s) {
    if (!s->count) return -1;
    uint64_t now = waiter_now_ns(), least = UINT64_MAX;
    for (size_t i = 0; i < s->count; i++) {
        uint64_t age = now - s->calls[i].since;
        if (age < least) least = age;
    }
    uint64_t ms = least / 16 / 1000000;
    return ms < 1 ? 1 : ms > 20 ? 20 : (int)ms;
}

static void loop(Server* s) {
    while (!ending(s)) {
        resume_ready(s);
        int taken = 0;
        Conn* c;
        while (taken < AT_ONCE && !ending(s) && (c = net_take())) {
            call_function(s, s->handler, c, request_value(c));
            taken++;
        }
        if (taken == AT_ONCE || ending(s)) continue;
        fflush(stdout);   // lo que dijo el script no se queda guardado si va a un archivo
        atomic_store(&some_task, s->count > 0);
        // Una pudo acabar justo antes de decirlo: se mira otra vez sin dormir.
        bool ready = false;
        for (size_t i = 0; i < s->count && !ready; i++) ready = vm_task_ready(s->calls[i].task);
        if (!ready) net_sleep(pause_ms(s));
    }
    fflush(stdout);
    // Lo que quede a medias no sigue.
    for (size_t i = 0; i < s->count; i++) {
        Call* call = &s->calls[i];
        vm_task_free(call->task);
        if (!call->conn) continue;
        conn_answer_text(call->conn, 503, "the server is stopping\n");
        conn_finish(call->conn);
        conn_release(call->conn);
    }
    free(s->calls);
}

KFN_ARGS(http_serve) {
    Args* a = argsNew(2);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    argAdd(a, "handler", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(http_serve) { return "Answers HTTP requests with handler(request) until http.stop() or a signal ({host, port, max_head, max_body, headers, on_start})"; }
KFN_FUN(http_serve) {
    (void)self;
    static const char* const NAMES[] = { "host", "port", "max_head", "max_body", "headers", "on_start", NULL };
    KValue options = kfn_arg(args, 0), handler = kfn_arg(args, 1);
    const char* host = "127.0.0.1";
    double port = 8090, max_head = 16384, max_body = 33554432;
    if (!kfn_outside_daemon(ctx, "http.serve") || !plugin_options(options, "http.serve", NAMES) ||
        !plugin_option_text(options, "http.serve", "host", &host) ||
        !plugin_option_number(options, "http.serve", "port", 0, 65535, &port) ||
        !plugin_option_number(options, "http.serve", "max_head", 256, MAX_HEAD, &max_head) ||
        !plugin_option_number(options, "http.serve", "max_body", 0, MAX_BODY, &max_body)) return KV_NULL;
    if (port != (double)(int)port) {
        LOG_ERROR("http.serve: port must be a whole number");
        return KV_NULL;
    }
    KValue on_start = kfn_option(options, "on_start");
    if (!kv_is_null(on_start) && !vm_is_callable(on_start)) {
        LOG_ERROR("http.serve: on_start must be a function");
        return KV_NULL;
    }
    if (!vm_is_callable(handler)) {
        LOG_ERROR("http.serve: give a function that answers the requests: http.serve(options, handler)");
        return KV_NULL;
    }
    Server server = { .vm = kctx_vm(ctx), .handler = handler, .max_body = (size_t)max_body }, *none = NULL;
    if (!atomic_compare_exchange_strong(&running, &none, &server)) {
        LOG_ERROR("http.serve: this program is already serving");
        return KV_NULL;
    }
    if (!read_defaults(kfn_option(options, "headers"), &server.defaults)) {
        free_defaults(&server.defaults);
        atomic_store(&running, NULL);
        return KV_NULL;
    }
    char error[256] = "";
    int at = (int)port;
    if (!net_open(host, &at, (size_t)max_head, server.defaults.own.data, error, sizeof error)) {
        free_defaults(&server.defaults);
        atomic_store(&running, NULL);
        KValue failed = dc_tree_new();
        kfn_put(failed, "error", dc_string_new(error));
        return failed;
    }
#ifdef __GLIBC__
    // glibc sube este límite al liberar un bloque grande, y entonces los cuerpos se quedan en
    // el montón: tras unos de 8 MB el programa no bajaba de 200. Fijo, se devuelven al soltarlos.
    mallopt(M_MMAP_THRESHOLD, 256 * 1024);
#endif
    struct sigaction before[SIGNAL_COUNT];
    catch_signals(before);
    KValue watch = start_watch();   // antes que cualquier otra espera
    if (!kv_is_null(on_start)) {
        KValue where = dc_tree_new();
        dc_dict_put(where, "port", kv_int(at));
        kfn_put(where, "host", dc_string_new(host));
        call_function(&server, on_start, NULL, where);
    }
    loop(&server);
    waiter_cancel(watch);
    dc_release(watch);
    net_close();
    free_defaults(&server.defaults);
    restore_signals(before);
    atomic_store(&running, NULL);
    return KV_TRUE;
}

KFN_DESC(http_stop) { return "Makes http.serve return; false if this program is not serving"; }
KFN_FUN(http_stop) {
    (void)args; (void)self;
    Server* s = server_of(ctx);
    if (s) s->stop = true;
    return kv_bool(s != NULL);
}

// ---------------------------------------------------------------------------
// Lo que usa handler
// ---------------------------------------------------------------------------

// La petición de `r` en *out, o NULL si su handler ya acabó. false (y lo dice) si no es una.
static bool find_conn(KContext* ctx, KValue r, const char* function, Conn** out) {
    *out = NULL;
    KValue id = dc_is_dict(r) ? dc_dict_get(r, "id") : KV_NULL;
    if (!kv_is_number(id)) {
        LOG_ERROR("%s: give the request that handler received", function);
        return false;
    }
    Server* s = server_of(ctx);
    double number = kv_to_number(id);
    for (size_t i = 0; s && i < s->count; i++)
        if (s->calls[i].conn && (double)s->calls[i].conn->id == number) *out = s->calls[i].conn;
    return true;
}

BEGIN_WAITER_CONTEXT(Body)
    Conn* conn;
END_WAITER_CONTEXT(Body)

WAITER_CHECK(Body) { return atomic_load(&ctx->conn->body_state) != BODY_READING; }
WAITER_COMPLETE(Body) {
    Conn* c = ctx->conn;
    if (atomic_load(&c->body_state) != BODY_READY) return KV_NULL;
    KValue text = dc_string_new_len(c->body.data ? c->body.data : "", c->body.length);
    bytes_free(&c->body);   // su hilo ya no la toca
    return text;
}
WAITER_CLEANUP(Body) {
    conn_release(ctx->conn);
    net_wake();   // la espera ya consta como terminada: el servidor sigue la tarea sin retraso
}

KFN_ARGS(http_body) {
    Args* a = argsNew(1);
    argAdd(a, "request", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(http_body) { return "The body of the request as a text (await), or null: then it is already answered"; }
KFN_FUN(http_body) {
    (void)self;
    Conn* c;
    if (!find_conn(ctx, kfn_arg(args, 0), "http.body", &c) || !c || conn_answered(c)) return KV_NULL;
    if (atomic_load(&c->body_state) != BODY_NONE) {
        LOG_ERROR("http.body: the body of this request was already read");
        return KV_NULL;
    }
    if (c->request.length < 0) {
        conn_answer_text(c, 411, "Content-Length is missing\n");
        return KV_NULL;
    }
    if ((unsigned long long)c->request.length > server_of(ctx)->max_body) {
        conn_answer_text(c, 413, "the body is too large\n");
        return KV_NULL;
    }
    BodyContext* waiting = WAITER_NEW_CONTEXT(Body);
    if (!waiting) return KV_NULL;
    waiting->conn = c;
    conn_retain(c);
    conn_read_body(c);
    KValue waiter = waiter_start_wake(kctx_vm(ctx), WAITER_SPEC(Body, waiting, "http.body"));
    if (kv_is_null(waiter)) conn_answer_text(c, 503, "too many things at once\n");
    return waiter;
}

// status y headers de las opciones: *status, y las cabeceras escritas en w->out.
static bool read_options(KContext* ctx, KValue options, HeaderWriter* w, int* status) {
    double number = *status;
    if (!plugin_option_number(options, w->function, "status", 200, 599, &number)) return false;
    *status = (int)number;
    KValue headers = kfn_option(options, "headers");
    if (!kv_is_null(headers) && !dc_is_dict(headers)) {
        LOG_ERROR("%s: headers must be an object ({name: value})", w->function);
        return false;
    }
    if (dc_is_dict(headers)) dc_dict_foreach(headers, add_header, w);
    const Server* s = server_of(ctx);
    return w->ok && (!s || write_defaults(&s->defaults, headers, w->out));
}

// La cabecera entera. length < 0: sin cuerpo y sin decir su longitud.
static bool write_head(Bytes* head, int status, const char* type, const char* etag, long long length, const Bytes* headers) {
    char line[128];
    snprintf(line, sizeof line, "HTTP/1.1 %d %s\r\nConnection: close\r\n", status, http_reason(status));
    bool ok = bytes_text(head, line);
    if (length >= 0) {
        snprintf(line, sizeof line, "Content-Length: %lld\r\n", length);
        ok = ok && bytes_text(head, line);
    }
    if (type) ok = ok && bytes_text(head, "Content-Type: ") && bytes_text(head, type) && bytes_text(head, "\r\n");
    if (etag) ok = ok && bytes_text(head, "ETag: ") && bytes_text(head, etag) && bytes_text(head, "\r\n");
    return ok && bytes_add(head, headers->data ? headers->data : "", headers->length) && bytes_text(head, "\r\n");
}

KFN_ARGS(http_respond) {
    Args* a = argsNew(2);
    argAdd(a, "request", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_respond) { return "Answers a request ({status, headers, body}); false if it was already answered or the client left"; }
KFN_FUN(http_respond) {
    (void)self;
    static const char* const NAMES[] = { "status", "headers", "body", NULL };
    Conn* c;
    KValue options = kfn_arg(args, 1);
    if (!find_conn(ctx, kfn_arg(args, 0), "http.respond", &c) || !plugin_options(options, "http.respond", NAMES)) return KV_NULL;
    KValue body = kfn_option(options, "body");
    if (!kv_is_null(body) && !dc_is_string(body)) {
        LOG_ERROR("http.respond: the body must be a text (for an object, to_json(object))");
        return KV_NULL;
    }
    int status = 200;
    Bytes headers = {0};
    HeaderWriter w = { .function = "http.respond", .out = &headers, .ok = true };
    if (!read_options(ctx, options, &w, &status)) {
        bytes_free(&headers);
        return KV_NULL;
    }
    Reply reply = { .file = -1 };
    bool ok = c != NULL;
    if (ok) {
        bool empty = status == 204 || status == 304;
        size_t length = !empty && dc_is_string(body) ? dc_string_len(body) : 0;
        ok = write_head(&reply.head, status, length && !w.type ? "text/plain; charset=utf-8" : NULL, NULL, empty ? -1 : (long long)length, &headers) &&
             (strcmp(c->request.method, "HEAD") == 0 || !length || bytes_add(&reply.body, dc_string_chars(body), length));
        if (ok) ok = conn_answer(c, &reply);
        else reply_free(&reply);
    }
    bytes_free(&headers);
    return kv_bool(ok);
}

// ---------------------------------------------------------------------------
// Respuestas que se quedan abiertas
// ---------------------------------------------------------------------------

KFN_ARGS(http_open) {
    Args* a = argsNew(2);
    argAdd(a, "request", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_open) { return "Answers a request and leaves the answer open for http.send ({status, headers}); false if it was already answered or the client left"; }
KFN_FUN(http_open) {
    (void)self;
    static const char* const NAMES[] = { "status", "headers", NULL };
    Conn* c;
    KValue options = kfn_arg(args, 1);
    if (!find_conn(ctx, kfn_arg(args, 0), "http.open", &c) || !plugin_options(options, "http.open", NAMES)) return KV_NULL;
    int status = 200;
    Bytes headers = {0};
    HeaderWriter w = { .function = "http.open", .out = &headers, .ok = true };
    Reply reply = { .file = -1 };
    bool ok = read_options(ctx, options, &w, &status);
    if (ok && (status == 204 || status == 304)) {
        LOG_ERROR("http.open: a %d has no body", status);
        ok = false;
    }
    if (!ok) {
        bytes_free(&headers);
        return KV_NULL;
    }
    ok = c && write_head(&reply.head, status, w.type ? NULL : "text/plain; charset=utf-8", NULL, -1, &headers);
    if (!ok) reply_free(&reply);
    else if (strcmp(c->request.method, "HEAD") == 0) ok = conn_answer(c, &reply);
    else ok = conn_open(c, &reply);
    bytes_free(&headers);
    return kv_bool(ok);
}

KFN_ARGS(http_send) {
    Args* a = argsNew(2);
    argAdd(a, "request", ARG_ANY, KV_NULL);
    argAdd(a, "text", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(http_send) { return "Sends more text of an answer left open with http.open; false if the client left or does not read"; }
KFN_FUN(http_send) {
    (void)self;
    Conn* c;
    KValue text = kfn_arg(args, 1);
    if (!find_conn(ctx, kfn_arg(args, 0), "http.send", &c)) return KV_NULL;
    if (!dc_is_string(text)) {
        LOG_ERROR("http.send: give a text (for an object, to_json(object))");
        return KV_NULL;
    }
    return kv_bool(c && conn_send(c, dc_string_chars(text), dc_string_len(text)));
}

KFN_ARGS(http_close) {
    Args* a = argsNew(1);
    argAdd(a, "request", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(http_close) { return "Closes an answer left open with http.open, after sending what is left; false if it was not open"; }
KFN_FUN(http_close) {
    (void)self;
    Conn* c;
    if (!find_conn(ctx, kfn_arg(args, 0), "http.close", &c)) return KV_NULL;
    return kv_bool(c && conn_finish(c));
}

// ---------------------------------------------------------------------------
// Archivos
// ---------------------------------------------------------------------------

// ¿Está `real` dentro de `root` (ruta real) y sin nada que empiece por punto?
static bool inside(const char* real, const char* root) {
    size_t n = strlen(root);
    if (n == 1) n = 0;   // la raíz
    return strncmp(real, root, n) == 0 && real[n] == '/' && !strstr(real + n, "/.");
}

// Abre el archivo si es uno normal y está dentro de root (o root es ""). -1 si no.
// Se comprueba lo que se ha abierto, no la ruta: así un enlace cambiado entre
// medias no saca nada. O_PATH: abrir una tubería o un dispositivo no hace nada.
static int open_file(const char* path, const char* root, char* real, size_t size, struct stat* s) {
    char base[PATH_MAX], link[64];
    if (*root) {
        // Tal como se pide: una parte con punto (o "..") tampoco vale si es un enlace a algo que sí.
        size_t n = strlen(root);
        while (n > 1 && root[n - 1] == '/') n--;
        if (strncmp(path, root, n) == 0 && strstr(path + n - (n == 1), "/.")) return -1;
        if (!realpath(root, base)) return -1;
    }
    int found = open(path, O_PATH | O_CLOEXEC);
    if (found < 0) return -1;
    snprintf(link, sizeof link, "/proc/self/fd/%d", found);
    ssize_t n = readlink(link, real, size);
    int file = -1;
    if (n > 0 && (size_t)n < size) {
        real[n] = '\0';
        if ((!*root || inside(real, base)) && fstat(found, s) == 0 && S_ISREG(s->st_mode)) file = open(link, O_RDONLY | O_CLOEXEC);
    }
    close(found);
    return file;
}

KFN_ARGS(http_send_file) {
    Args* a = argsNew(3);
    argAdd(a, "request", ARG_ANY, KV_NULL);
    argAdd(a, "path", ARG_STR, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_send_file) { return "Answers with a file ({root, headers, status}); false, without answering, if it is not there or is outside root"; }
KFN_FUN(http_send_file) {
    (void)self;
    static const char* const NAMES[] = { "root", "headers", "status", NULL };
    static const char NAME[] = "http.send_file";
    Conn* c;
    KValue given = kfn_arg(args, 1), options = kfn_arg(args, 2);
    if (!find_conn(ctx, kfn_arg(args, 0), NAME, &c)) return KV_NULL;
    if (!dc_is_string(given) || !dc_string_len(given)) {
        LOG_ERROR("%s: give the path of the file", NAME);
        return KV_NULL;
    }
    const char* root = NULL;
    if (!plugin_options(options, NAME, NAMES) || !plugin_option_text(options, NAME, "root", &root)) return KV_NULL;
    if (root && !*root) {   // una variable vacía no quiere decir «cualquier archivo»
        LOG_ERROR("%s: root is empty", NAME);
        return KV_NULL;
    }
    int status = 200;
    Bytes headers = {0};
    HeaderWriter w = { .function = NAME, .out = &headers, .ok = true };
    if (!read_options(ctx, options, &w, &status)) {
        bytes_free(&headers);
        return KV_NULL;
    }
    char path[PATH_MAX], base[PATH_MAX] = "", real[PATH_MAX];
    struct stat s;
    Reply reply = { .file = -1 };
    bool ok = c && !conn_answered(c) && strlen(dc_string_chars(given)) == dc_string_len(given) &&
              kvm_path(kctx_vm(ctx), dc_string_chars(given), path, sizeof path) &&
              (!root || kvm_path(kctx_vm(ctx), root, base, sizeof base)) &&
              (reply.file = open_file(path, base, real, sizeof real, &s)) >= 0;
    if (ok) {
        char etag[80];
        http_etag(&s, etag, sizeof etag);
        reply.size = s.st_size;
        bool same = status == 200 && !w.etag && http_etag_known(request_header(&c->request, "if-none-match"), etag);
        if (same) status = 304;
        bool empty = status == 204 || status == 304;
        ok = write_head(&reply.head, status, w.type || empty ? NULL : http_type(real), w.etag ? NULL : etag,
                        empty ? -1 : (long long)s.st_size, &headers);
        if (empty || strcmp(c->request.method, "HEAD") == 0) {
            close(reply.file);
            reply.file = -1;
        }
    }
    if (ok) ok = conn_answer(c, &reply);
    else reply_free(&reply);
    bytes_free(&headers);
    return kv_bool(ok);
}

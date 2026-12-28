// Plugin watch: saber cuándo cambian unos archivos, sin mirar cada poco (inotify).
//
//   var seen = watch.now();
//   var changed = await watch.changes(["app.pz", "data"], {since: seen, timeout: 30});
//
// Se vigila la carpeta de cada archivo y no el archivo: muchos editores guardan otro
// y le cambian el nombre, y así también se ve uno que aún no existe.
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "plugin_util.h"

KFN_PLUGIN_NAME("watch");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("Wait until files or folders change");

#define MAX_PATHS 4096
#define EVENTS (IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE | IN_ATTRIB | IN_ONLYDIR)

// Dónde se ve el cambio de una ruta: una carpeta y, si no es la ruta misma, el nombre dentro.
typedef struct { int folder; char* name; size_t path; } Place;

typedef struct {
    char** paths;      // como se dieron
    bool*  changed;
    size_t count;
    Place* places;     // hasta dos por ruta: la dada y, si es un enlace, a donde va
    size_t place_count;
} Set;

static void set_free(Set* s) {
    for (size_t i = 0; s->paths && i < s->count; i++) free(s->paths[i]);
    for (size_t i = 0; i < s->place_count; i++) free(s->places[i].name);
    free(s->paths);
    free(s->changed);
    free(s->places);
}

BEGIN_WAITER_CONTEXT(Changes)
    Set      set;
    int      fd;
    uint64_t until;    // 0: sin plazo
END_WAITER_CONTEXT(Changes)

// ---------------------------------------------------------------------------
// Fechas
// ---------------------------------------------------------------------------

static int64_t nanoseconds(const struct timespec* t) { return (int64_t)t->tv_sec * 1000000000 + t->tv_nsec; }

// El reloj de las fechas de los archivos. El sistema las pone con uno que avanza a saltos de
// unos milisegundos (COARSE) o, desde Linux 6.13, a veces con el exacto: `since` se toma del
// primero, para no perder nada, y lo que es futuro se mira con el segundo.
static int64_t file_clock(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return nanoseconds(&t);
}

// "segundos.nanosegundos", como `modified` de fs.info. -1 si no lo es.
static int64_t read_time(const char* text) {
    char* end;
    errno = 0;
    long long seconds = strtoll(text, &end, 10);
    if (end == text || *text == '-' || errno || seconds > INT64_MAX / 1000000000 - 1) return -1;
    int64_t fraction = 0;
    if (*end == '.') {
        int digits = 0;
        for (end++; *end >= '0' && *end <= '9' && digits < 9; end++, digits++) fraction = fraction * 10 + (*end - '0');
        for (; digits < 9; digits++) fraction *= 10;
    }
    return *end ? -1 : (int64_t)seconds * 1000000000 + fraction;
}

// La fecha del nodo y no la del contenido: poner encima un archivo viejo también es un cambio.
// Las del futuro no cuentan: quien pregunta en un bucle no pararía.
static bool newer(const char* path, int64_t since, int64_t now, bool* there) {
    struct stat s;
    *there = stat(path, &s) == 0;
    return *there && nanoseconds(&s.st_ctim) > since && nanoseconds(&s.st_ctim) <= now;
}

static void folder_of(const char* path, char* out, size_t size) {
    const char* slash = strrchr(path, '/');
    snprintf(out, size, "%.*s", slash && slash > path ? (int)(slash - path) : 1, slash ? path : ".");
}

// Lo que cambió antes de empezar a mirar. De uno que no está solo se sabe si cambió su carpeta.
static bool changed_since(Set* s, int64_t since) {
    int64_t now = file_clock(CLOCK_REALTIME);
    bool any = false;
    for (size_t i = 0; i < s->count; i++) {
        bool there;
        s->changed[i] = newer(s->paths[i], since, now, &there);
        if (!there) {
            char folder[PATH_MAX];
            folder_of(s->paths[i], folder, sizeof folder);
            s->changed[i] = newer(folder, since, now, &there);
        }
        any = any || s->changed[i];
    }
    return any;
}

// ---------------------------------------------------------------------------
// inotify
// ---------------------------------------------------------------------------

static bool add_place(Set* s, int fd, const char* path, size_t index) {
    struct stat st;
    bool folder = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    char dir[PATH_MAX];
    if (folder) snprintf(dir, sizeof dir, "%s", path);
    else folder_of(path, dir, sizeof dir);
    const char* slash = strrchr(path, '/');
    int watch = inotify_add_watch(fd, dir, EVENTS);
    char* name = folder ? NULL : strdup(slash ? slash + 1 : path);
    if (watch < 0 || (!folder && !name)) {
        free(name);
        return false;
    }
    s->places[s->place_count++] = (Place){ watch, name, index };
    return true;
}

// Un archivo recién creado aún está vacío: cuenta cuando lo cierran. Un enlace o una carpeta, ya.
static bool still_empty(const Set* s, const Place* p, const struct inotify_event* e) {
    if (!(e->mask & IN_CREATE) || e->mask & IN_ISDIR) return false;
    char path[PATH_MAX];
    struct stat st;
    if (p->name) snprintf(path, sizeof path, "%s", s->paths[p->path]);
    else if (snprintf(path, sizeof path, "%s/%s", s->paths[p->path], e->name) >= (int)sizeof path) return false;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1;
}

WAITER_CHECK(Changes) {
    Set* s = &ctx->set;
    _Alignas(struct inotify_event) char events[8192];
    bool any = false;
    for (ssize_t n; (n = read(ctx->fd, events, sizeof events)) > 0;) {
        for (char* at = events; at < events + n;) {
            const struct inotify_event* e = (const struct inotify_event*)at;
            at += sizeof *e + e->len;
            for (size_t i = 0; i < s->place_count; i++) {
                const Place* p = &s->places[i];
                // Demasiados avisos: el sistema tiró algunos y no se sabe de quién eran.
                bool all = e->mask & IN_Q_OVERFLOW;
                bool ours = e->wd == p->folder && (!p->name || (e->len && strcmp(e->name, p->name) == 0) || e->mask & IN_IGNORED);
                if (!all && (!ours || still_empty(s, p, e))) continue;
                s->changed[p->path] = any = true;
            }
        }
    }
    return any || (ctx->until && waiter_now_ns() >= ctx->until);
}

static KValue changed_list(const Set* s) {
    KValue list = dc_array_new((uint32_t)s->count);
    for (size_t i = 0; i < s->count; i++) {
        if (!s->changed[i]) continue;
        KValue path = dc_string_new(s->paths[i]);
        dc_array_push(list, path);
        dc_release(path);
    }
    return list;
}
WAITER_COMPLETE(Changes) { return changed_list(&ctx->set); }
WAITER_CLEANUP(Changes) {
    set_free(&ctx->set);
    if (ctx->fd >= 0) close(ctx->fd);
}

// ---------------------------------------------------------------------------
// Las funciones
// ---------------------------------------------------------------------------

KFN_DESC(watch_now) { return "The time of the files now, as a text for `since`"; }
KFN_FUN(watch_now) {
    (void)ctx; (void)args; (void)self;
    char text[32];
    int64_t now = file_clock(CLOCK_REALTIME_COARSE);
    snprintf(text, sizeof text, "%lld.%09lld", (long long)(now / 1000000000), (long long)(now % 1000000000));
    return dc_string_new(text);
}

static bool one_path(KContext* ctx, Set* s, KValue value) {
    char path[PATH_MAX];
    if (!dc_is_string(value) || !dc_string_len(value) || strlen(dc_string_chars(value)) != dc_string_len(value)) {
        LOG_ERROR("watch.changes: give a path, or a list of paths");
        return false;
    }
    if (!kvm_path(kctx_vm(ctx), dc_string_chars(value), path, sizeof path)) {
        LOG_ERROR("watch.changes: the path is too long");
        return false;
    }
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') path[--n] = '\0';
    char* copy = strdup(path);
    if (!copy) return false;
    s->paths[s->count++] = copy;
    return true;
}

KFN_ARGS(watch_changes) {
    Args* a = argsNew(2);
    argAdd(a, "paths", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(watch_changes) { return "Waits until one of the paths changes (await) and gives those that did; [] if the timeout passed ({since, timeout})"; }
KFN_FUN(watch_changes) {
    (void)self;
    static const char NAME[] = "watch.changes";
    static const char* const NAMES[] = { "since", "timeout", NULL };
    KValue paths = kfn_arg(args, 0), options = kfn_arg(args, 1);
    const char* since_text = NULL;
    double timeout = 0;
    if (!kfn_outside_daemon(ctx, NAME) || !plugin_options(options, NAME, NAMES) ||
        !plugin_option_text(options, NAME, "since", &since_text) ||
        !plugin_option_number(options, NAME, "timeout", 0, 31536000, &timeout)) return KV_NULL;
    int64_t since = since_text ? read_time(since_text) : 0;
    if (since < 0) {
        LOG_ERROR("%s: since must be a text of watch.now() or fs.info(path).modified", NAME);
        return KV_NULL;
    }
    size_t count = dc_is_array(paths) ? dc_array_len(paths) : 1;
    if (!count || count > MAX_PATHS) {
        LOG_ERROR("%s: give from 1 to %d paths", NAME, MAX_PATHS);
        return KV_NULL;
    }
    Set set = { .paths = calloc(count, sizeof *set.paths), .changed = calloc(count, sizeof *set.changed),
                .places = calloc(count * 2, sizeof *set.places) };
    bool ok = set.paths && set.changed && set.places;
    for (size_t i = 0; ok && i < count; i++) ok = one_path(ctx, &set, dc_is_array(paths) ? dc_array_get(paths, (uint32_t)i) : paths);
    int fd = ok ? inotify_init1(IN_CLOEXEC | IN_NONBLOCK) : -1;
    ok = ok && fd >= 0;
    for (size_t i = 0; ok && i < set.count; i++) {
        char real[PATH_MAX];
        ok = add_place(&set, fd, set.paths[i], i);
        if (ok && realpath(set.paths[i], real) && strcmp(real, set.paths[i]) != 0) ok = add_place(&set, fd, real, i);
    }
    // Ya se está mirando: lo que cambie desde aquí no se escapa.
    KValue before = ok && since_text && changed_since(&set, since) ? changed_list(&set) : KV_NULL;
    ChangesContext* waiting = ok && kv_is_null(before) ? WAITER_NEW_CONTEXT(Changes) : NULL;
    if (!waiting) {
        set_free(&set);
        if (fd >= 0) close(fd);
        return before;
    }
    waiting->set = set;
    waiting->fd = fd;
    WaiterSpec spec = WAITER_SPEC(Changes, waiting, NAME);
    if (timeout > 0) spec.deadline_ns = waiting->until = waiter_now_ns() + (uint64_t)(timeout * 1e9);
    return waiter_start_fd(kctx_vm(ctx), spec, fd);
}

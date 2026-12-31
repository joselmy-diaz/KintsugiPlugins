// Plugin picture: el tamaño de una imagen y copias más pequeñas en WebP.
//
//   var about = picture.info("uploads/photo.jpg");          // {width, height, kind}, o null
//   var made = await picture.resize("uploads/photo.jpg", "uploads/photo-640.webp", {width: 640});
//
// Lee archivos que manda cualquiera: mira cuánto mide antes de abrirlos y hace uno cada vez.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <webp/encode.h>
#include "pixels.h"
#include "plugin_util.h"

KFN_PLUGIN_NAME("picture");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("The size of a picture, and smaller copies of it");

#define MAX_FILE (128 * 1024 * 1024)
#define MAX_PIXELS 50e6              // 200 MB abierta
#define MAX_SIDE WEBP_MAX_DIMENSION

// ---------------------------------------------------------------- archivos

static uint8_t* read_all(const char* path, size_t* size, char* error, size_t error_size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat s;
    if (fd < 0 || fstat(fd, &s) != 0) {
        snprintf(error, error_size, "%s", strerror(errno));
        if (fd >= 0) close(fd);
        return NULL;
    }
    uint8_t* data = NULL;
    if (!S_ISREG(s.st_mode)) snprintf(error, error_size, "it is not a file");
    else if (s.st_size > MAX_FILE) snprintf(error, error_size, "the file is too large");
    else if (!(data = malloc((size_t)s.st_size + 1))) snprintf(error, error_size, "there is no memory");
    *size = 0;
    while (data && *size < (size_t)s.st_size) {
        ssize_t n = read(fd, data + *size, (size_t)s.st_size - *size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        *size += (size_t)n;
    }
    close(fd);
    return data;
}

// Aparte y cambiándole el nombre: nadie ve media imagen.
static bool write_all(const char* path, const uint8_t* data, size_t size, char* error, size_t error_size) {
    char next[PATH_MAX + 16];
    snprintf(next, sizeof next, "%s.XXXXXX", path);
    int fd = mkostemp(next, O_CLOEXEC);
    bool ok = fd >= 0;
    for (size_t done = 0; ok && done < size;) {
        ssize_t n = write(fd, data + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        if (ok) done += (size_t)n;
    }
    ok = ok && fchmod(fd, 0644) == 0;
    int why = errno;
    if (fd >= 0 && close(fd) != 0 && ok) { why = errno; ok = false; }
    if (ok && rename(next, path) != 0) { why = errno; ok = false; }
    if (!ok) {
        snprintf(error, error_size, "it could not be saved: %s", strerror(why));
        if (fd >= 0) unlink(next);
    }
    return ok;
}

// ---------------------------------------------------------------- el trabajo

typedef struct {
    atomic_int  references;   // la espera y el hilo
    atomic_bool done, cancelled;
    char        from[PATH_MAX], to[PATH_MAX];
    int         width, height;
    float       quality;
    double      max_pixels;
    int         made_width, made_height;
    size_t      size;
    char        error[160];
} Job;

// Una imagen cada vez: diez personas subiendo fotos no ocupan diez veces la memoria.
static pthread_mutex_t turn = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  idle = PTHREAD_COND_INITIALIZER;
static int             running;
static atomic_bool     closing;
static pthread_once_t  once = PTHREAD_ONCE_INIT;

static void wait_all(void) {
    atomic_store(&closing, true);
    pthread_mutex_lock(&lock);
    while (running > 0) pthread_cond_wait(&idle, &lock);
    pthread_mutex_unlock(&lock);
}
static void at_exit(void) { atexit(wait_all); }

static void job_release(Job* job) { if (atomic_fetch_sub(&job->references, 1) == 1) free(job); }
static bool unwanted(Job* job) { return atomic_load(&closing) || atomic_load(&job->cancelled); }

static void resize(Job* job) {
    size_t size = 0;
    Pixels image = { 0 };
    int w, h;
    uint8_t* data = read_all(job->from, &size, job->error, sizeof job->error);
    if (!data) return;
    bool ok = !unwanted(job);
    double scale = 1;
    if (ok && picture_size(data, size, &w, &h)) {   // cabe en lo pedido, y nunca más grande de lo que era
        if (job->width) scale = fmin(scale, (double)job->width / w);
        if (job->height) scale = fmin(scale, (double)job->height / h);
        scale = fmin(scale, (double)MAX_SIDE / (w > h ? w : h));
        job->made_width = (int)fmax(1, round(w * scale));
        job->made_height = (int)fmax(1, round(h * scale));
    }
    int side = job->made_width < job->made_height ? job->made_width : job->made_height;
    ok = ok && picture_read(data, size, job->max_pixels, side, &image, job->error, sizeof job->error);
    free(data);
    if (ok && !unwanted(job)) {
        uint8_t* webp = NULL;
        ok = picture_shrink(&image, job->made_width, job->made_height);
        if (ok) job->size = picture_webp(&image, job->quality, &webp);
        if (!job->size) snprintf(job->error, sizeof job->error, "there is no memory");
        else if (!unwanted(job)) write_all(job->to, webp, job->size, job->error, sizeof job->error);
        WebPFree(webp);
    }
    picture_free(&image);
}

static void* run(void* data) {
    Job* job = data;
    pthread_mutex_lock(&turn);
    if (!unwanted(job)) resize(job);
    pthread_mutex_unlock(&turn);
    atomic_store(&job->done, true);
    if (!atomic_load(&closing)) waiter_wake();
    job_release(job);
    pthread_mutex_lock(&lock);
    running--;
    pthread_cond_broadcast(&idle);
    pthread_mutex_unlock(&lock);
    return NULL;
}

BEGIN_WAITER_CONTEXT(Picture)
    Job* job;
END_WAITER_CONTEXT(Picture)

WAITER_CHECK(Picture) { return atomic_load(&ctx->job->done); }
WAITER_COMPLETE(Picture) {
    const Job* job = ctx->job;
    bool ok = !job->error[0];
    KValue r = dc_tree_new();
    dc_dict_put(r, "ok", ok ? KV_TRUE : KV_FALSE);
    dc_dict_put(r, "width", ok ? kv_int(job->made_width) : KV_NULL);
    dc_dict_put(r, "height", ok ? kv_int(job->made_height) : KV_NULL);
    dc_dict_put(r, "size", ok ? kv_num_value((double)job->size) : KV_NULL);
    kfn_put(r, "error", ok ? KV_NULL : dc_string_new(job->error));
    return r;
}
WAITER_CLEANUP(Picture) {
    atomic_store(&ctx->job->cancelled, true);
    job_release(ctx->job);
}

// ---------------------------------------------------------------- las funciones

static bool path_of(KContext* ctx, KValue value, const char* function, const char* what, char out[PATH_MAX]) {
    if (!dc_is_string(value) || !dc_string_len(value) || strlen(dc_string_chars(value)) != dc_string_len(value) ||
        !kvm_path(kctx_vm(ctx), dc_string_chars(value), out, PATH_MAX)) {
        LOG_ERROR("%s: %s must be the path of a file", function, what);
        return false;
    }
    return true;
}

KFN_DESC(picture_info) { return "What a JPEG, PNG or WebP file is: {width, height, kind}; null if it is not one"; }
KFN_FUN(picture_info) {
    (void)self;
    char path[PATH_MAX], error[160];
    if (!kfn_outside_daemon(ctx, "picture.info") || !path_of(ctx, kfn_arg(args, 0), "picture.info", "the first argument", path)) return KV_NULL;
    size_t size;
    int width, height;
    uint8_t* data = read_all(path, &size, error, sizeof error);
    KValue r = KV_NULL;
    if (data && picture_size(data, size, &width, &height)) {
        r = dc_tree_new();
        dc_dict_put(r, "width", kv_int(width));
        dc_dict_put(r, "height", kv_int(height));
        kfn_put(r, "kind", dc_string_new(picture_kind(data, size)));
    }
    free(data);
    return r;
}

KFN_ARGS(picture_resize) {
    Args* a = argsNew(3);
    argAdd(a, "from", ARG_ANY, KV_NULL);
    argAdd(a, "to", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(picture_resize) { return "Saves a copy as WebP that fits in {width, height} (await): {ok, width, height, size, error}. Also {quality: 80, max_pixels: 50000000}"; }
KFN_FUN(picture_resize) {
    (void)self;
    static const char NAME[] = "picture.resize";
    static const char* const NAMES[] = { "width", "height", "quality", "max_pixels", NULL };
    KValue options = kfn_arg(args, 2);
    double width = 0, height = 0, quality = 80, max_pixels = MAX_PIXELS;
    if (!kfn_outside_daemon(ctx, NAME) || !plugin_options(options, NAME, NAMES) ||
        !plugin_option_number(options, NAME, "width", 1, MAX_SIDE, &width) ||
        !plugin_option_number(options, NAME, "height", 1, MAX_SIDE, &height) ||
        !plugin_option_number(options, NAME, "quality", 0, 100, &quality) ||
        !plugin_option_number(options, NAME, "max_pixels", 1, 500e6, &max_pixels)) return KV_NULL;
    Job* job = calloc(1, sizeof *job);
    PictureContext* waiting = WAITER_NEW_CONTEXT(Picture);
    bool ok = job && waiting && path_of(ctx, kfn_arg(args, 0), NAME, "the first argument", job->from) &&
              path_of(ctx, kfn_arg(args, 1), NAME, "the second argument", job->to);
    size_t end = ok ? strlen(job->to) : 0;
    if (ok && (end < 6 || strcmp(job->to + end - 5, ".webp") != 0)) {
        LOG_ERROR("%s: the name of the copy must end in .webp", NAME);
        ok = false;
    }
    if (!ok) { free(job); free(waiting); return KV_NULL; }
    job->width = (int)width;
    job->height = (int)height;
    job->quality = (float)quality;
    job->max_pixels = max_pixels;
    atomic_store(&job->references, 2);
    waiting->job = job;
    pthread_once(&once, at_exit);
    pthread_mutex_lock(&lock);
    running++;
    pthread_mutex_unlock(&lock);
    pthread_t thread;
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    bool started = pthread_create(&thread, NULL, run, job) == 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    if (started) pthread_detach(thread);
    else {
        snprintf(job->error, sizeof job->error, "could not start a thread");
        atomic_store(&job->done, true);
        atomic_fetch_sub(&job->references, 1);
        pthread_mutex_lock(&lock);
        running--;
        pthread_mutex_unlock(&lock);
    }
    return waiter_start_wake(kctx_vm(ctx), WAITER_SPEC(Picture, waiting, "picture"));
}

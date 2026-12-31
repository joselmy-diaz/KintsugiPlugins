// Plugin learn: una red de "neural" aprende de ejemplos, en la gráfica o en la CPU.
//
//   !# import "neural" in neural
//   !# import "learn"
//   var net = neural.create([2, 16, 1], {code: "tanh"});
//   var r = await learn.train(net, [[0, 0], [0, 1], [1, 0], [1, 1]], [[0], [1], [1], [0]], {epochs: 500});
//   if (r.ok) { net.weights = r.weights; } else { console.log(r.error); }
//
//   learn.gpu()     {name, error}: la gráfica que se usaría, o por qué no hay
//
// Opciones: epochs (vueltas a los ejemplos), batch (ejemplos por cambio de pesos),
// rate (cuánto cambian), device ("auto", "gpu" o "cpu") y seed (el orden al azar).
// Página: learn/README.md.
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include "plugin_util.h"
#include "train.h"

KFN_PLUGIN_NAME("learn");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("Neural networks learn from samples, on the graphics card or the CPU");

// Con menos cuentas por lote que esto (pesos por ejemplos), la CPU acaba antes que
// lo que tarda la gráfica en empezar (learn/README.md, «Cuándo compensa»).
#define GPU_WORK 1e5

// ---------------------------------------------------------------------------
// El trabajo y su hilo
// ---------------------------------------------------------------------------

static pthread_mutex_t running_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t running_none = PTHREAD_COND_INITIALIZER;
static int running;
static atomic_bool closing;

bool job_stopped(const Job* job) { return atomic_load(&job->cancel) || atomic_load(&closing); }

void job_shuffle(Job* job) {
    for (uint32_t i = job->samples; i > 1; i--) {
        job->seed ^= job->seed << 13;       // xorshift64
        job->seed ^= job->seed >> 7;
        job->seed ^= job->seed << 17;
        uint32_t k = (uint32_t)(job->seed % i), one = job->order[i - 1];
        job->order[i - 1] = job->order[k];
        job->order[k] = one;
    }
}

bool job_epoch(Job* job, double squares) {
    double loss = squares / ((double)job->samples * job->sizes[job->layers]);
    if (!isfinite(loss)) {
        snprintf(job->error, sizeof job->error, "it did not converge (the numbers grew without end): use a smaller rate, or inputs and targets closer to 0");
        return false;
    }
    job->losses[job->done_epochs++] = (float)loss;
    return true;
}

float job_rate(const Job* job, uint64_t t) {
    return (float)(job->rate * sqrt(1 - pow(ADAM_B2, (double)t)) / (1 - pow(ADAM_B1, (double)t)));
}

static void job_release(Job* job) {
    if (atomic_fetch_sub(&job->references, 1) != 1) return;
    free(job->codes);
    free(job->weights);
    free(job->inputs);
    free(job->targets);
    free(job->order);
    free(job->losses);
    free(job);
}

static void* work(void* data) {
    Job* job = data;
    uint64_t start = waiter_now_ns();
    bool small = (double)job->weight_count * (job->batch < job->samples ? job->batch : job->samples) < GPU_WORK;
    bool cpu = job->device == DEVICE_CPU || (job->device == DEVICE_AUTO && small);
    if (!cpu) {
        uint64_t seed = job->seed;
        if (gpu_train(job) != GPU_DONE && job->device == DEVICE_AUTO) {
            // Desde el principio: los pesos no se han tocado.
            job->seed = seed;
            job->done_epochs = 0;
            job->error[0] = '\0';
            for (uint32_t i = 0; i < job->samples; i++) job->order[i] = i;
            cpu = true;
        }
    }
    if (cpu) cpu_train(job);
    job->seconds = (double)(waiter_now_ns() - start) / 1e9;
    atomic_store(&job->done, true);
    waiter_wake();
    job_release(job);
    pthread_mutex_lock(&running_lock);
    if (--running == 0) pthread_cond_broadcast(&running_none);
    pthread_mutex_unlock(&running_lock);
    return NULL;
}

// Al terminar el programa: que la gráfica acabe su tanda antes de que se cierre.
static void close_all(void) {
    atomic_store(&closing, true);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    pthread_mutex_lock(&running_lock);
    while (running > 0 && pthread_cond_timedwait(&running_none, &running_lock, &until) == 0) { }
    pthread_mutex_unlock(&running_lock);
}

static pthread_once_t close_once = PTHREAD_ONCE_INIT;
static void close_later(void) { atexit(close_all); }

static bool job_start(Job* job) {
    pthread_once(&close_once, close_later);
    pthread_mutex_lock(&running_lock);
    running++;
    pthread_mutex_unlock(&running_lock);
    atomic_fetch_add(&job->references, 1);
    pthread_t thread;
    if (pthread_create(&thread, NULL, work, job) == 0) {
        pthread_detach(thread);
        return true;
    }
    pthread_mutex_lock(&running_lock);
    running--;
    pthread_mutex_unlock(&running_lock);
    job_release(job);
    return false;
}

// ---------------------------------------------------------------------------
// El resultado (en el hilo de las esperas)
// ---------------------------------------------------------------------------

BEGIN_WAITER_CONTEXT(Learn)
    Job* job;
END_WAITER_CONTEXT(Learn)

static KValue numbers(const float* from, size_t count) {
    KValue list = dc_array_new(count);
    for (size_t i = 0; i < count; i++) dc_array_push(list, kv_double(from[i]));
    return list;
}

WAITER_CHECK(Learn) { return atomic_load(&ctx->job->done); }
WAITER_COMPLETE(Learn) {
    Job* job = ctx->job;
    bool ok = !job->error[0];
    KValue r = dc_tree_new();
    dc_dict_put(r, "ok", kv_bool(ok));
    kfn_put(r, "weights", ok ? numbers(job->weights, job->weight_count) : KV_NULL);
    dc_dict_put(r, "loss", job->done_epochs ? kv_double(job->losses[job->done_epochs - 1]) : KV_NULL);
    kfn_put(r, "losses", numbers(job->losses, job->done_epochs));
    kfn_put(r, "device", dc_string_new(job->used));
    dc_dict_put(r, "seconds", kv_double(job->seconds));
    kfn_put(r, "error", ok ? KV_NULL : dc_string_new(job->error));
    return r;
}
WAITER_CLEANUP(Learn) {
    atomic_store(&ctx->job->cancel, true);   // nada si ya terminó
    job_release(ctx->job);
}

// ---------------------------------------------------------------------------
// Lo que llega del programa
// ---------------------------------------------------------------------------

#define BAD(...) do { LOG_ERROR("learn.train: " __VA_ARGS__); return false; } while (0)

// Un número que cabe en un float.
static bool number_in(KValue v, float* out) {
    double n = kv_is_number(v) ? kv_to_number(v) : NAN;
    *out = (float)n;
    return isfinite(*out);
}

static bool read_code(KValue text, uint32_t* code) {
    // Los textos de neural.PRESETS (lib/neural.pz), que es lo que guarda net.code.
    static const char* const FORMULAS[] = { "sum / (1 + abs(sum))", "tanh(sum)", "1 / (1 + exp(-sum))", "max(sum, 0)", "sum > 0 ? sum : sum * 0.01", "sum" };
    if (!dc_is_string(text)) BAD("this is not a network of neural.create");
    for (uint32_t i = 0; i < sizeof FORMULAS / sizeof *FORMULAS; i++) {
        if (strcmp(dc_string_chars(text), FORMULAS[i]) != 0) continue;
        *code = i;
        return true;
    }
    BAD("a neuron with the code \"%.80s\" cannot learn: only softsign, tanh, sigmoid, relu, leaky and linear", dc_string_chars(text));
}

static bool read_net(Job* job, KValue net) {
    KValue sizes = dc_is_dict(net) ? dc_dict_get(net, "sizes") : KV_NULL, weights = dc_is_dict(net) ? dc_dict_get(net, "weights") : KV_NULL;
    KValue code = dc_is_dict(net) ? dc_dict_get(net, "code") : KV_NULL;
    if (!dc_is_array(sizes) || !dc_is_array(weights) || !dc_is_array(code) || dc_array_len(code) != dc_array_len(sizes)) BAD("give a network of neural.create");
    uint32_t count = dc_array_len(sizes);
    if (count < 2 || count > MAX_LAYERS + 1) BAD("the network must have from 2 to %d layers", MAX_LAYERS + 1);
    job->layers = count - 1;
    uint64_t total = 0;
    for (uint32_t l = 0; l < count; l++) {
        KValue v = dc_array_get(sizes, l);
        double size = kv_is_number(v) ? kv_to_number(v) : 0;
        if (!(size >= 1 && size <= MAX_SIZE) || size != floor(size)) BAD("a layer must have from 1 to %u neurons", MAX_SIZE);
        job->sizes[l] = (uint32_t)size;
        if (l == 0) continue;
        if (dc_is_string(dc_array_get(code, l))) BAD("a network with a block of code (layer %u) cannot learn from examples", l);
        total += (uint64_t)job->sizes[l] * (job->sizes[l - 1] + 1u);
        job->code_count += job->sizes[l];
    }
    if (total > MAX_WEIGHTS) BAD("the network is too big (more than %u weights)", MAX_WEIGHTS);
    if (dc_array_len(weights) != total) BAD("the network has %u weights and its layers need %llu", dc_array_len(weights), (unsigned long long)total);
    job->weight_count = total;
    job->weights = malloc(total * sizeof(float));
    job->codes = malloc(job->code_count * sizeof(uint32_t));
    if (!job->weights || !job->codes) BAD("not enough memory");
    for (uint32_t i = 0; i < total; i++) if (!number_in(dc_array_get(weights, i), &job->weights[i])) BAD("the weight %u is not a number", i);
    uint32_t* to = job->codes;
    for (uint32_t l = 1; l < count; l++) {
        KValue layer = dc_array_get(code, l);
        if (!dc_is_array(layer) || dc_array_len(layer) != job->sizes[l]) BAD("this is not a network of neural.create");
        for (uint32_t n = 0; n < job->sizes[l]; n++) if (!read_code(dc_array_get(layer, n), to++)) return false;
    }
    return true;
}

// [[...], ...] seguidos. `wide`: cuántos números lleva cada uno.
static bool read_samples(KValue list, const char* what, uint32_t samples, uint32_t wide, float** out) {
    if ((uint64_t)samples * wide > MAX_NUMBERS) BAD("too many %s (more than %u numbers)", what, MAX_NUMBERS);
    float* to = *out = malloc((size_t)samples * wide * sizeof(float));
    if (!to) BAD("not enough memory");
    for (uint32_t i = 0; i < samples; i++) {
        KValue one = dc_array_get(list, i);
        if (!dc_is_array(one) || dc_array_len(one) != wide) BAD("%s[%u] must be a list of %u numbers", what, i, wide);
        for (uint32_t k = 0; k < wide; k++) if (!number_in(dc_array_get(one, k), to++)) BAD("%s[%u][%u] is not a number", what, i, k);
    }
    return true;
}

static bool read_options(Job* job, KValue options) {
    static const char* const NAMES[] = { "epochs", "batch", "rate", "device", "seed", NULL };
    double epochs = 100, batch = 32, rate = 0.003, seed = (double)(waiter_now_ns() % 1000000007u);
    const char* device = "auto";
    if (!plugin_options(options, "learn.train", NAMES) || !plugin_option_number(options, "learn.train", "epochs", 1, 1000000, &epochs) ||
        !plugin_option_number(options, "learn.train", "batch", 1, MAX_SIZE, &batch) || !plugin_option_number(options, "learn.train", "rate", 0, 100, &rate) ||
        !plugin_option_number(options, "learn.train", "seed", 0, 9007199254740991.0, &seed) || !plugin_option_text(options, "learn.train", "device", &device)) return false;
    if (strcmp(device, "auto") == 0) job->device = DEVICE_AUTO;
    else if (strcmp(device, "gpu") == 0) job->device = DEVICE_GPU;
    else if (strcmp(device, "cpu") == 0) job->device = DEVICE_CPU;
    else BAD("device must be \"auto\", \"gpu\" or \"cpu\"");
    job->epochs = (uint32_t)epochs;
    job->batch = (uint32_t)batch < job->samples ? (uint32_t)batch : job->samples;
    job->rate = (float)rate;
    job->seed = (uint64_t)seed * 0x9E3779B97F4A7C15u + 0x2545F4914F6CDD1Du;
    if (!job->seed) job->seed = 1;          // con 0, xorshift no se mueve
    return true;
}

static bool read_job(Job* job, KValue net, KValue inputs, KValue targets, KValue options) {
    if (!read_net(job, net)) return false;
    if (!dc_is_array(inputs) || !dc_is_array(targets) || dc_array_len(inputs) == 0) BAD("give the inputs and the targets: two lists with one list of numbers per sample");
    job->samples = dc_array_len(inputs);
    if (dc_array_len(targets) != job->samples) BAD("there are %u inputs and %u targets", job->samples, dc_array_len(targets));
    if (!read_options(job, options) || !read_samples(inputs, "inputs", job->samples, job->sizes[0], &job->inputs) ||
        !read_samples(targets, "targets", job->samples, job->sizes[job->layers], &job->targets)) return false;
    job->order = malloc(job->samples * sizeof(uint32_t));
    job->losses = malloc(job->epochs * sizeof(float));
    if (!job->order || !job->losses) BAD("not enough memory");
    for (uint32_t i = 0; i < job->samples; i++) job->order[i] = i;
    return true;
}

// ---------------------------------------------------------------------------
// Las funciones
// ---------------------------------------------------------------------------

KFN_ARGS(learn_train) {
    Args* a = argsNew(4);
    argAdd(a, "net", ARG_ANY, KV_NULL);
    argAdd(a, "inputs", ARG_ANY, KV_NULL);
    argAdd(a, "targets", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(learn_train) { return "A network of neural learns from samples (await): {ok, weights, loss, losses, device, seconds, error}"; }
KFN_FUN(learn_train) {
    (void)self;
    if (!kfn_outside_daemon(ctx, "learn.train")) return KV_NULL;
    Job* job = calloc(1, sizeof *job);
    LearnContext* waiting = WAITER_NEW_CONTEXT(Learn);
    if (!job || !waiting) {
        free(job);
        free(waiting);
        return KV_NULL;
    }
    atomic_store(&job->references, 1);
    if (!read_job(job, kfn_arg(args, 0), kfn_arg(args, 1), kfn_arg(args, 2), kfn_arg(args, 3))) {
        job_release(job);
        free(waiting);
        return KV_NULL;
    }
    waiting->job = job;
    if (!job_start(job)) {
        snprintf(job->error, sizeof job->error, "could not start a thread");
        atomic_store(&job->done, true);
    }
    return waiter_start_wake(kctx_vm(ctx), WAITER_SPEC(Learn, waiting, "learn"));
}

KFN_DESC(learn_gpu) { return "The graphics card that learn.train would use: {name, error}"; }
KFN_FUN(learn_gpu) {
    (void)args; (void)self;
    if (!kfn_outside_daemon(ctx, "learn.gpu")) return KV_NULL;
    char why[256] = "";
    const char* name = gpu_name(why, sizeof why);
    KValue r = dc_tree_new();
    kfn_put(r, "name", name ? dc_string_new(name) : KV_NULL);
    kfn_put(r, "error", name ? KV_NULL : dc_string_new(why));
    return r;
}

// Plugin process: otros programas desde los scripts, sin shell y sin bloquear.
//
//   !# import "process"
//   var r = await process.run(["git", "status"], {cwd: "/srv", timeout: 10});
//   if (r.ok) { console.log(r.output); } else { console.log(r.error, r.code, r.errors); }
//
//   var p = process.start(["my-helper", "--mark", mark]);   // uno que contesta por líneas
//   var line = await process.ask(p, "question", {mark: mark, timeout: 30});
//   await process.stop(p);
//
// null es solo para una llamada mal escrita (y lo dice). Página: process/README.md.
#include <errno.h>
#include <math.h>
#include <sys/wait.h>
#include "plugin_util.h"
#include "children.h"

KFN_PLUGIN_NAME("process");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("Runs other programs and talks to them");

#define MAX_TIMEOUT 86400.0

extern char** environ;

// ---------------------------------------------------------------------------
// Las esperas (en su hilo)
// ---------------------------------------------------------------------------

static void put_status(KValue r, int status) {
    bool known = status != -1;
    dc_dict_put(r, "code", known && WIFEXITED(status) ? kv_int(WEXITSTATUS(status)) : KV_NULL);
    dc_dict_put(r, "signal", known && WIFSIGNALED(status) ? kv_int(WTERMSIG(status)) : KV_NULL);
}

BEGIN_WAITER_CONTEXT(Run)
    Child* child;
END_WAITER_CONTEXT(Run)

WAITER_CHECK(Run) { return atomic_load(&ctx->child->done); }
WAITER_COMPLETE(Run) {
    Child* c = ctx->child;
    KValue r = dc_tree_new();
    dc_dict_put(r, "ok", kv_bool(!c->error[0] && c->status == 0));
    put_status(r, c->status);
    plugin_put(r, "output", dc_string_new_len(bytes_at(&c->output), bytes_size(&c->output)));
    plugin_put(r, "errors", dc_string_new_len(bytes_at(&c->errors), bytes_size(&c->errors)));
    plugin_put(r, "error", c->error[0] ? dc_string_new(c->error) : KV_NULL);
    return r;
}
WAITER_CLEANUP(Run) {
    if (!atomic_load(&ctx->child->done)) child_kill(ctx->child);   // cancelada
    child_release(ctx->child);
}

BEGIN_WAITER_CONTEXT(Stop)
    Child* child;
END_WAITER_CONTEXT(Stop)

WAITER_CHECK(Stop) { return atomic_load(&ctx->child->done); }
WAITER_COMPLETE(Stop) {
    KValue r = dc_tree_new();
    put_status(r, ctx->child->status);
    return r;
}
WAITER_CLEANUP(Stop) { child_release(ctx->child); }

BEGIN_WAITER_CONTEXT(Ask)
    Ask* ask;
END_WAITER_CONTEXT(Ask)

WAITER_CHECK(Ask) { return atomic_load(&ctx->ask->done); }
WAITER_COMPLETE(Ask) { return ctx->ask->answer ? dc_string_new_len(ctx->ask->answer, ctx->ask->answer_length) : KV_NULL; }
WAITER_CLEANUP(Ask) { ask_leave(ctx->ask); }

static KValue start_waiting(KContext* ctx, WaiterSpec spec) {
    spec.vm = kctx_vm(ctx);
    spec.wake_check = true;
    spec.max_poll_ms = 1000;
    return waiter_start_spec(&spec);
}

// ---------------------------------------------------------------------------
// Lo que se arranca
// ---------------------------------------------------------------------------

static bool plain_text(KValue v) { return dc_is_string(v) && strlen(dc_string_chars(v)) == dc_string_len(v); }

static char** read_command(KValue command, const char* function) {
    uint32_t count = dc_is_array(command) ? dc_array_len(command) : 0;
    bool good = count > 0;
    for (uint32_t i = 0; i < count; i++) good = good && plain_text(dc_array_get(command, i));
    if (!good || !*dc_string_chars(dc_array_get(command, 0))) {
        LOG_ERROR("%s: the command must be an array of texts, the program first (there is no shell)", function);
        return NULL;
    }
    char** argv = calloc((size_t)count + 1, sizeof *argv);
    for (uint32_t i = 0; argv && i < count; i++) argv[i] = strdup(dc_string_chars(dc_array_get(command, i)));
    return argv;
}

typedef struct { const char* function; char** list; size_t count; bool ok; } Environment;

static void env_remove(Environment* e, const char* name) {
    size_t n = strlen(name), kept = 0;
    for (size_t i = 0; i < e->count; i++) {
        if (strncmp(e->list[i], name, n) == 0 && e->list[i][n] == '=') free(e->list[i]);
        else e->list[kept++] = e->list[i];
    }
    e->count = kept;
    e->list[kept] = NULL;
}

static bool env_add(const char* name, KValue value, void* data) {
    Environment* e = data;
    char number[64];
    const char* text = plain_text(value) ? dc_string_chars(value) : NULL;
    if (kv_is_number(value)) {
        snprintf(number, sizeof number, "%.15g", kv_to_number(value));
        text = number;
    }
    if (!*name || strchr(name, '=') || !text) {
        LOG_ERROR("%s: env: \"%s\" is not valid (a name without = and a text)", e->function, name);
        return e->ok = false;
    }
    env_remove(e, name);
    char** longer = realloc(e->list, (e->count + 2) * sizeof *longer);
    char* line = malloc(strlen(name) + strlen(text) + 2);
    if (longer) e->list = longer;
    if (!longer || !line) {
        free(line);
        return e->ok = false;
    }
    sprintf(line, "%s=%s", name, text);
    e->list[e->count++] = line;
    e->list[e->count] = NULL;
    return true;
}

// El del script, sin los de `drop` y con los de `env`. En `what` aunque falle.
static bool read_environment(Launch* what, KValue options, const char* function) {
    KValue set = plugin_option(options, "env"), drop = plugin_option(options, "drop");
    if (!kv_is_null(set) && !dc_is_dict(set)) {
        LOG_ERROR("%s: env must be an object ({NAME: value})", function);
        return false;
    }
    bool good = kv_is_null(drop) || dc_is_array(drop);
    for (uint32_t i = 0; good && dc_is_array(drop) && i < dc_array_len(drop); i++) good = plain_text(dc_array_get(drop, i));
    if (!good) {
        LOG_ERROR("%s: drop must be an array of names", function);
        return false;
    }
    Environment e = { .function = function, .ok = true };
    size_t count = 0;
    while (environ && environ[count]) count++;
    e.list = calloc(count + 1, sizeof *e.list);
    if (!e.list) return false;
    for (size_t i = 0; i < count; i++) if ((e.list[e.count] = strdup(environ[i]))) e.count++;
    for (uint32_t i = 0; dc_is_array(drop) && i < dc_array_len(drop); i++) env_remove(&e, dc_string_chars(dc_array_get(drop, i)));
    if (dc_is_dict(set)) dc_dict_foreach(set, env_add, &e);
    what->env = e.list;
    return e.ok;
}

// La orden, cwd, env y drop: lo común a run y start.
static bool read_launch(KContext* ctx, Launch* what, KValue command, KValue options, const char* function) {
    const char* cwd = NULL;
    char folder[PATH_MAX];
    what->argv = read_command(command, function);
    if (!what->argv || !read_environment(what, options, function) ||
        !plugin_option_text(options, function, "cwd", &cwd)) return false;
    if (!cwd) return true;
    if (!plugin_path(ctx, cwd, folder, sizeof folder)) {
        LOG_ERROR("%s: cwd is too long", function);
        return false;
    }
    return (what->cwd = strdup(folder)) != NULL;
}

static Child* new_child(const char* function) {
    Child* c = child_new();
    if (!c) LOG_ERROR("%s: could not start (%s)", function, strerror(errno));
    return c;
}

// ---------------------------------------------------------------------------
// process.run
// ---------------------------------------------------------------------------

KFN_ARGS(process_run) {
    Args* a = argsNew(2);
    argAdd(a, "command", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(process_run) { return "Runs a program ([program, args...], no shell) (await): {ok, code, signal, output, errors, error}"; }
KFN_FUN(process_run) {
    (void)self;
    static const char NAME[] = "process.run";
    static const char* const OPTIONS[] = { "cwd", "env", "drop", "input", "timeout", NULL };
    KValue options = kfn_arg(args, 1), input = plugin_option(options, "input");
    double timeout = 0;
    if (!plugin_allowed(ctx, NAME) || !plugin_options(options, NAME, OPTIONS) ||
        !plugin_option_number(options, NAME, "timeout", 0, MAX_TIMEOUT, &timeout)) return KV_NULL;
    if (!kv_is_null(input) && !dc_is_string(input)) {
        LOG_ERROR("%s: input must be a text", NAME);
        return KV_NULL;
    }
    Child* c = new_child(NAME);
    if (!c) return KV_NULL;
    c->run = true;
    c->limit = (uint64_t)(timeout * 1e9);
    c->what.errors = ERRORS_PIPE;
    size_t length = dc_is_string(input) ? dc_string_len(input) : 0;
    c->what.no_input = !length;
    bool good = read_launch(ctx, &c->what, kfn_arg(args, 0), options, NAME);
    if (good && length) {
        c->input = (Bytes){ .data = malloc(length), .end = length, .capacity = length };
        if (c->input.data) memcpy(c->input.data, dc_string_chars(input), length);
        else { c->input = (Bytes){ 0 }; good = false; }
    }
    RunContext* waiting = good ? WAITER_NEW_CONTEXT(Run) : NULL;
    if (!waiting) {
        child_release(c);
        return KV_NULL;
    }
    waiting->child = c;
    if (!child_start(c, NULL)) {
        snprintf(c->error, sizeof c->error, "the program is ending");
        atomic_store(&c->done, true);
    }
    return start_waiting(ctx, WAITER_SPEC(Run, waiting, "process.run"));
}

// ---------------------------------------------------------------------------
// Uno que sigue: start, ask, alive, stop, close
// ---------------------------------------------------------------------------

KFN_ARGS(process_start) {
    Args* a = argsNew(2);
    argAdd(a, "command", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(process_start) { return "Starts a program that answers by lines: {id, pid, error}, for process.ask; with {detach: true}, one that outlives the script"; }
KFN_FUN(process_start) {
    (void)self;
    static const char NAME[] = "process.start";
    static const char* const OPTIONS[] = { "cwd", "env", "drop", "errors", "detach", NULL };
    KValue options = kfn_arg(args, 1);
    const char* errors = "inherit";
    bool detach = false;
    if (!plugin_allowed(ctx, NAME) || !plugin_options(options, NAME, OPTIONS) ||
        !plugin_option_text(options, NAME, "errors", &errors) ||
        !plugin_option_bool(options, NAME, "detach", &detach)) return KV_NULL;
    if (detach && !kv_is_null(plugin_option(options, "errors"))) {
        LOG_ERROR("%s: errors cannot be used with detach (its output is discarded)", NAME);
        return KV_NULL;
    }
    bool mixed = strcmp(errors, "output") == 0;
    if (!mixed && strcmp(errors, "inherit") != 0) {
        LOG_ERROR("%s: errors must be \"inherit\" or \"output\"", NAME);
        return KV_NULL;
    }
    Child* c = new_child(NAME);
    if (!c) return KV_NULL;
    c->detached = c->what.detach = detach;
    c->what.errors = mixed ? ERRORS_OUTPUT : ERRORS_INHERIT;
    KValue p = KV_NULL;
    if (read_launch(ctx, &c->what, kfn_arg(args, 0), options, NAME)) {
        int pid = 0;
        if (!child_start(c, &pid)) snprintf(c->error, sizeof c->error, "the program is ending");
        p = dc_tree_new();
        dc_dict_put(p, "id", kv_int(c->id));
        dc_dict_put(p, "pid", pid ? kv_int(pid) : KV_NULL);
        plugin_put(p, "error", pid ? KV_NULL : dc_string_new(c->error));
    }
    child_release(c);
    return p;
}

// El proceso del primer argumento en *c, o NULL si ya no está (cerrado, o no
// arrancó). false, y lo dice, si no es lo que da process.start.
static bool read_child(KContext* ctx, KValue args, const char* function, Child** c) {
    if (!plugin_allowed(ctx, function)) return false;
    KValue p = kfn_arg(args, 0), id = dc_is_dict(p) ? dc_dict_get(p, "id") : KV_NULL;
    double number = kv_is_number(id) ? kv_to_number(id) : -1;
    if (!(number >= 0 && number < 9e15) || (number > 0 && !child_known((int64_t)number))) {
        LOG_ERROR("%s: give what process.start returned", function);
        return false;
    }
    *c = child_find((int64_t)number);
    return true;
}

KFN_ARGS(process_ask) {
    Args* a = argsNew(3);
    argAdd(a, "process", ARG_ANY, KV_NULL);
    argAdd(a, "text", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(process_ask) { return "Sends a line and gives the next line that starts with mark, without it (await); null if it ended"; }
KFN_FUN(process_ask) {
    (void)self;
    static const char NAME[] = "process.ask";
    static const char* const OPTIONS[] = { "mark", "timeout", NULL };
    KValue text = kfn_arg(args, 1), options = kfn_arg(args, 2);
    const char* mark = "";
    double timeout = 0;
    Child* c;
    if (!read_child(ctx, args, NAME, &c)) return KV_NULL;
    Ask* ask = NULL;
    size_t length = dc_is_string(text) ? dc_string_len(text) : 0;
    if (c && c->detached) {
        LOG_ERROR("%s: a program started with detach cannot be asked", NAME);
    } else if (!plugin_options(options, NAME, OPTIONS) || !plugin_option_text(options, NAME, "mark", &mark) ||
        !plugin_option_number(options, NAME, "timeout", 0, MAX_TIMEOUT, &timeout)) {
        // ya está dicho
    } else if (strchr(mark, '\n')) {
        LOG_ERROR("%s: mark must be one line", NAME);
    } else if (!kv_is_null(text) && (!dc_is_string(text) || memchr(dc_string_chars(text), '\n', length))) {
        // Dos líneas serían dos preguntas, y las respuestas ya no casarían.
        LOG_ERROR("%s: the text must be one line (or null, to only wait)", NAME);
    } else if (c && (ask = calloc(1, sizeof *ask))) {
        ask->limit = (uint64_t)(timeout * 1e9);
        ask->mark = strdup(mark);
        if (dc_is_string(text)) {
            ask->text = malloc(length + 1);
            if (ask->text) {
                memcpy(ask->text, dc_string_chars(text), length);
                ask->text[length] = '\n';
            }
            ask->length = length + 1;
        }
        AskContext* waiting = WAITER_NEW_CONTEXT(Ask);
        if (!waiting || !ask->mark || (dc_is_string(text) && !ask->text)) {
            free(ask->mark);
            free(ask->text);
            free(ask);
            free(waiting);
            child_release(c);
            return KV_NULL;
        }
        waiting->ask = ask;
        ask_push(c, ask);
        child_release(c);
        return start_waiting(ctx, WAITER_SPEC(Ask, waiting, "process.ask"));
    }
    if (c) child_release(c);
    return KV_NULL;
}

KFN_ARGS(process_alive) {
    Args* a = argsNew(1);
    argAdd(a, "process", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(process_alive) { return "Is it running and able to answer?"; }
KFN_FUN(process_alive) {
    (void)self;
    Child* c;
    if (!read_child(ctx, args, "process.alive", &c)) return KV_NULL;
    bool alive = c && child_alive(c);
    if (c) child_release(c);
    return kv_bool(alive);
}

KFN_ARGS(process_stop) {
    Args* a = argsNew(1);
    argAdd(a, "process", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(process_stop) { return "Closes its input and kills it if it is still there after 1 s (await): {code, signal}"; }
KFN_FUN(process_stop) {
    (void)self;
    Child* c;
    if (!read_child(ctx, args, "process.stop", &c)) return KV_NULL;
    if (!c) {
        KValue r = dc_tree_new();
        put_status(r, -1);
        return r;
    }
    if (c->detached) {
        LOG_ERROR("process.stop: a program started with detach is not stopped (process.close forgets it)");
        child_release(c);
        return KV_NULL;
    }
    StopContext* waiting = WAITER_NEW_CONTEXT(Stop);
    child_stop(c);
    if (!waiting) {
        child_release(c);
        return KV_NULL;
    }
    waiting->child = c;
    return start_waiting(ctx, WAITER_SPEC(Stop, waiting, "process.stop"));
}

KFN_ARGS(process_close) {
    Args* a = argsNew(1);
    argAdd(a, "process", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(process_close) { return "Kills it now if it is running (not with detach), and forgets it"; }
KFN_FUN(process_close) {
    (void)self;
    Child* c;
    if (!read_child(ctx, args, "process.close", &c)) return KV_NULL;
    if (c) {
        child_close(c);
        child_release(c);
    }
    return kv_bool(c != NULL);
}

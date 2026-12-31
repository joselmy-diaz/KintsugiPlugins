// Plugin sqlite: una base de datos SQL en un archivo.
//
//   var db = sqlite.open("./data/shop.db");
//   var made = sqlite.run(db, "INSERT INTO items (name) VALUES (?)", ["Pan"]);     // {ok, rows, changes, id, code, error}
//   var found = sqlite.run(db, "SELECT * FROM items WHERE name = :name", {name: "Pan"}).rows;
//
// Lo que falla en la base se devuelve en `error`; lo mal escrito en el programa sale además en la
// terminal. Las llamadas son cortas y no esperan con await. Un solo candado para todas: dos VMs
// del mismo proceso pueden usar el plugin a la vez.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "plugin_util.h"

KFN_PLUGIN_NAME("sqlite");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("SQL databases in a file");

#define MAX_OPEN 64

typedef struct { sqlite3* db; int64_t id; } Open;   // id 0: libre

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  once = PTHREAD_ONCE_INIT;
static Open            opened[MAX_OPEN];
static int64_t         last_id;                     // no se repiten: uno cerrado no abre otra

static void close_all(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_OPEN; i++) {
        if (opened[i].id) sqlite3_close_v2(opened[i].db);
        opened[i] = (Open){ 0 };
    }
    pthread_mutex_unlock(&lock);
}
static void at_exit(void) { atexit(close_all); }

/** La base de {id, path}; con el candado puesto. NULL si está cerrada o no es una. */
static Open* find(KValue handle) {
    KValue id = kfn_option(handle, "id");
    if (!kv_is_int(id) || kv_to_int64(id) <= 0) return NULL;
    for (int i = 0; i < MAX_OPEN; i++)
        if (opened[i].id == kv_to_int64(id)) return &opened[i];
    return NULL;
}

// ---------------------------------------------------------------- abrir

static bool set_up(sqlite3* db, bool readonly, double timeout) {
    sqlite3_busy_timeout(db, (int)(timeout * 1000));
    sqlite3_extended_result_codes(db, 1);
    // Un archivo que venga de otro no puede llamar a funciones desde su esquema ni estropearse con SQL.
    sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL);
    sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
    // Lo temporal, en memoria: un módulo limitado no puede escribir en /tmp.
    if (sqlite3_exec(db, "PRAGMA foreign_keys = ON; PRAGMA temp_store = MEMORY; PRAGMA synchronous = FULL;", NULL, NULL, NULL) != SQLITE_OK) return false;
    // Leer algo dice ya si el archivo no es una base; WAL deja leer mientras otro escribe.
    return sqlite3_exec(db, readonly ? "SELECT count(*) FROM sqlite_schema;" : "PRAGMA journal_mode = WAL;", NULL, NULL, NULL) == SQLITE_OK;
}

KFN_ARGS(sqlite_open) {
    Args* a = argsNew(2);
    argAdd(a, "path", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(sqlite_open) { return "Opens a database, and creates it if it is missing: what the other functions take, or null. {readonly: false, timeout: 5}. \":memory:\" is one without a file"; }
KFN_FUN(sqlite_open) {
    (void)self;
    static const char* const NAMES[] = { "readonly", "timeout", NULL };
    if (!kfn_outside_daemon(ctx, "sqlite.open")) return KV_NULL;
    KValue given = kfn_arg(args, 0), options = kfn_arg(args, 1);
    char path[PATH_MAX];
    if (!dc_is_string(given) || !dc_string_len(given) || strlen(dc_string_chars(given)) != dc_string_len(given)) {
        LOG_ERROR("sqlite.open: the first argument must be the path of a file");
        return KV_NULL;
    }
    bool readonly = false, memory = strcmp(dc_string_chars(given), ":memory:") == 0;
    double timeout = 5;
    if (!plugin_options(options, "sqlite.open", NAMES) || !plugin_option_bool(options, "sqlite.open", "readonly", &readonly) ||
        !plugin_option_number(options, "sqlite.open", "timeout", 0, 3600, &timeout)) return KV_NULL;
    if (memory) strcpy(path, ":memory:");
    else if (!kvm_path(kctx_vm(ctx), dc_string_chars(given), path, sizeof path)) {
        LOG_ERROR("sqlite.open: the path is too long");
        return KV_NULL;
    }
    if (!memory && !readonly) {   // solo la lee quien la crea; SQLite da los mismos permisos a -wal y -shm
        int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) {
            LOG_ERROR("sqlite.open: %s: %s", path, strerror(errno));
            return KV_NULL;
        }
        close(fd);
    }
    pthread_once(&once, at_exit);
    pthread_mutex_lock(&lock);
    Open* slot = NULL;
    for (int i = 0; i < MAX_OPEN && !slot; i++) if (!opened[i].id) slot = &opened[i];
    KValue r = KV_NULL;
    sqlite3* db = NULL;
    if (!slot) LOG_ERROR("sqlite.open: there are too many open databases (%d): close some with sqlite.close", MAX_OPEN);
    else if (sqlite3_open_v2(path, &db, SQLITE_OPEN_FULLMUTEX | (readonly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE), NULL) != SQLITE_OK ||
             !set_up(db, readonly, timeout)) {
        LOG_ERROR("sqlite.open: %s: %s", path, db ? sqlite3_errmsg(db) : "there is no memory");
        sqlite3_close_v2(db);
    } else {
        *slot = (Open){ db, ++last_id };
        r = dc_tree_new();
        dc_dict_put(r, "id", kv_int(slot->id));
        kfn_put(r, "path", dc_string_new(path));
    }
    pthread_mutex_unlock(&lock);
    return r;
}

KFN_ARGS(sqlite_close) {
    Args* a = argsNew(1);
    argAdd(a, "db", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(sqlite_close) { return "Closes a database: false if it was not open. The end of the program also closes them"; }
KFN_FUN(sqlite_close) {
    (void)ctx; (void)self;
    pthread_mutex_lock(&lock);
    Open* o = find(kfn_arg(args, 0));
    if (o) {
        sqlite3_close_v2(o->db);
        *o = (Open){ 0 };
    }
    pthread_mutex_unlock(&lock);
    return kv_bool(o != NULL);
}

// ---------------------------------------------------------------- los valores

/** Pone `v` en el parámetro i. NULL, o por qué no vale. */
static const char* bind(sqlite3_stmt* s, int i, KValue v) {
    int r;
    if (kv_is_null(v)) r = sqlite3_bind_null(s, i);
    else if (kv_is_bool(v)) r = sqlite3_bind_int(s, i, kv_is_true(v));
    else if (kv_is_int(v)) r = sqlite3_bind_int64(s, i, kv_to_int64(v));
    else if (kv_is_number(v)) {
        double d = kv_to_number(v);
        if (!isfinite(d)) return "it is not a finite number";
        r = sqlite3_bind_double(s, i, d);
    }
    else if (dc_is_string(v)) r = sqlite3_bind_text64(s, i, dc_string_chars(v), dc_string_len(v), SQLITE_TRANSIENT, SQLITE_UTF8);
    else return "it must be a text, a number, true, false or null (save a list or an object with to_json)";
    return r == SQLITE_OK ? NULL : sqlite3_errstr(r);
}

/** Todos los parámetros. En una lista, ni falta ni sobra uno sin decirlo. */
static bool bind_all(sqlite3_stmt* s, KValue params, char* error, size_t size) {
    int count = sqlite3_bind_parameter_count(s);
    bool list = dc_is_array(params), named = dc_is_dict(params);
    if (!list && !named && !kv_is_null(params)) {
        snprintf(error, size, "the parameters must be a list or an object");
        return false;
    }
    if (!named && (list ? (int)dc_array_len(params) : 0) != count) {
        snprintf(error, size, "the SQL has %d parameters and %d values came (a null in a list literal is lost: use names, like :name)",
                 count, list ? (int)dc_array_len(params) : 0);
        return false;
    }
    for (int i = 1; i <= count; i++) {
        const char* name = sqlite3_bind_parameter_name(s, i);
        KValue v;
        if (named) {
            if (!name || name[0] == '?') {
                snprintf(error, size, "with an object, the parameters of the SQL have a name: :name, not ?");
                return false;
            }
            v = dc_dict_get(params, name + 1);   // {name: null} no guarda la clave: si falta, es null
        } else v = dc_array_get(params, i - 1);
        const char* why = bind(s, i, v);
        if (why) {
            if (name) snprintf(error, size, "parameter %s: %s", name, why);
            else snprintf(error, size, "parameter %d: %s", i, why);
            return false;
        }
    }
    return true;
}

static KValue column(sqlite3_stmt* s, int i) {
    switch (sqlite3_column_type(s, i)) {
        case SQLITE_INTEGER: return kv_int(sqlite3_column_int64(s, i));
        case SQLITE_FLOAT: return kv_num_value(sqlite3_column_double(s, i));
        case SQLITE_TEXT: {
            const char* text = (const char*)sqlite3_column_text(s, i);   // antes que su tamaño
            return text ? dc_string_new_len(text, (size_t)sqlite3_column_bytes(s, i)) : KV_NULL;
        }
        case SQLITE_BLOB: {
            const void* data = sqlite3_column_blob(s, i);
            size_t n = (size_t)sqlite3_column_bytes(s, i);
            char* text = base64_encode(data ? data : "", n);
            KValue v = text ? dc_string_new(text) : KV_NULL;
            free(text);
            return v;
        }
        default: return KV_NULL;
    }
}

// ---------------------------------------------------------------- ejecutar

static const char* code_of(int r) {
    if (r == SQLITE_CONSTRAINT_UNIQUE || r == SQLITE_CONSTRAINT_PRIMARYKEY || r == SQLITE_CONSTRAINT_ROWID) return "unique";
    if ((r & 0xff) == SQLITE_CONSTRAINT) return "constraint";
    if ((r & 0xff) == SQLITE_BUSY || (r & 0xff) == SQLITE_LOCKED) return "busy";
    return "error";
}

static KValue failed(const char* code, const char* error) {
    KValue r = dc_tree_new();
    dc_dict_put(r, "ok", KV_FALSE);
    kfn_put(r, "rows", dc_array_new(0));
    dc_dict_put(r, "changes", kv_int(0));
    dc_dict_put(r, "id", KV_NULL);
    kfn_put(r, "code", dc_string_new(code));
    kfn_put(r, "error", dc_string_new(error));
    return r;
}

/** ¿Hay otra orden detrás? Un comentario o un ; de más no lo es. */
static bool more(sqlite3* db, const char* tail) {
    while (tail && *tail) {
        sqlite3_stmt* next = NULL;
        const char* rest = NULL;
        if (sqlite3_prepare_v2(db, tail, -1, &next, &rest) != SQLITE_OK) return true;
        if (next) {
            sqlite3_finalize(next);
            return true;
        }
        if (rest == tail) return false;
        tail = rest;
    }
    return false;
}

static KValue run(sqlite3* db, const char* sql, KValue params) {
    char error[320];
    const char* tail = NULL;
    sqlite3_stmt* s = NULL;
    int r = sqlite3_prepare_v2(db, sql, -1, &s, &tail);
    if (r != SQLITE_OK) return failed(code_of(r), sqlite3_errmsg(db));
    if (!s) return failed("error", "there is no SQL");
    if (more(db, tail)) {
        sqlite3_finalize(s);
        return failed("error", "only one statement at a time: use sqlite.script for several");
    }
    if (!bind_all(s, params, error, sizeof error)) {
        sqlite3_finalize(s);
        LOG_ERROR("sqlite.run: %s", error);
        return failed("error", error);
    }
    KValue rows = dc_array_new(0);
    int64_t before = sqlite3_total_changes64(db);
    while ((r = sqlite3_step(s)) == SQLITE_ROW) {
        KValue row = dc_tree_new();
        for (int i = 0, n = sqlite3_column_count(s); i < n; i++) kfn_put(row, sqlite3_column_name(s, i), column(s, i));
        dc_array_push(rows, row);
        dc_release(row);
    }
    if (r != SQLITE_DONE) {
        KValue out = failed(code_of(r), sqlite3_errmsg(db));
        sqlite3_finalize(s);
        dc_release(rows);
        return out;
    }
    bool wrote = !sqlite3_stmt_readonly(s) && sqlite3_total_changes64(db) != before;
    sqlite3_finalize(s);
    KValue out = dc_tree_new();
    dc_dict_put(out, "ok", KV_TRUE);
    kfn_put(out, "rows", rows);
    kfn_put(out, "changes", kv_int(wrote ? sqlite3_changes64(db) : 0));
    kfn_put(out, "id", wrote ? kv_int(sqlite3_last_insert_rowid(db)) : KV_NULL);
    dc_dict_put(out, "code", KV_NULL);
    dc_dict_put(out, "error", KV_NULL);
    return out;
}

/** El SQL del segundo argumento, o NULL (y lo dice). */
static const char* sql_of(KValue args, const char* function) {
    KValue v = kfn_arg(args, 1);
    if (dc_is_string(v) && strlen(dc_string_chars(v)) == dc_string_len(v)) return dc_string_chars(v);
    LOG_ERROR("%s: the second argument must be the SQL", function);
    return NULL;
}

KFN_ARGS(sqlite_run) {
    Args* a = argsNew(3);
    argAdd(a, "db", ARG_ANY, KV_NULL);
    argAdd(a, "sql", ARG_ANY, KV_NULL);
    argAdd(a, "params", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(sqlite_run) { return "Runs one statement, with its values apart ([1, \"a\"] for ?, {name: \"a\"} for :name): {ok, rows, changes, id, code, error}. code: \"unique\", \"constraint\", \"busy\" or \"error\""; }
KFN_FUN(sqlite_run) {
    (void)self;
    if (!kfn_outside_daemon(ctx, "sqlite.run")) return KV_NULL;
    const char* sql = sql_of(args, "sqlite.run");
    if (!sql) return failed("error", "the second argument must be the SQL");
    pthread_mutex_lock(&lock);
    Open* o = find(kfn_arg(args, 0));
    KValue r = o ? run(o->db, sql, kfn_arg(args, 2)) : failed("error", "the database is not open");
    pthread_mutex_unlock(&lock);
    if (!o) LOG_ERROR("sqlite.run: the database is not open");
    return r;
}

KFN_ARGS(sqlite_script) {
    Args* a = argsNew(2);
    argAdd(a, "db", ARG_ANY, KV_NULL);
    argAdd(a, "sql", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(sqlite_script) { return "Runs several statements separated by ;, without values, like the ones that create the tables: {ok, code, error}. It stops at the first one that fails"; }
KFN_FUN(sqlite_script) {
    (void)self;
    if (!kfn_outside_daemon(ctx, "sqlite.script")) return KV_NULL;
    const char* sql = sql_of(args, "sqlite.script");
    KValue out = dc_tree_new();
    pthread_mutex_lock(&lock);
    Open* o = sql ? find(kfn_arg(args, 0)) : NULL;
    int r = o ? sqlite3_exec(o->db, sql, NULL, NULL, NULL) : SQLITE_MISUSE;
    dc_dict_put(out, "ok", kv_bool(r == SQLITE_OK));
    kfn_put(out, "code", r == SQLITE_OK ? KV_NULL : dc_string_new(code_of(r)));
    kfn_put(out, "error", r == SQLITE_OK ? KV_NULL : dc_string_new(o ? sqlite3_errmsg(o->db) : sql ? "the database is not open" : "the second argument must be the SQL"));
    pthread_mutex_unlock(&lock);
    if (sql && !o) LOG_ERROR("sqlite.script: the database is not open");
    return out;
}

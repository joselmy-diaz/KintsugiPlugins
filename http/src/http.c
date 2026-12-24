// Plugin http: peticiones HTTP y HTTPS desde los scripts (libcurl).
//
//   !# import "http"
//   var r = await http.get("https://example.com/data.json");
//   if (r.ok) { var data = from_json(r.body); } else { console.log(r.status, r.error); }
//
//   await http.get(url, options)
//   await http.post(url, body, options)
//   await http.request(url, {method, body, ...})   cualquier otro método
//   await http.download(url, path, options)        a un archivo, sin pasar por la memoria
//   http.query({q: "a b", page: 2})                "q=a%20b&page=2"
//
// Opciones: headers ({nombre: valor}), timeout (segundos), max_size (bytes de
// la respuesta), follow (redirecciones), method y body.
//
// El resultado siempre es un objeto: {ok, status, headers, body, url, error,
// seconds}. Sin respuesta (sin red, plazo...), status es 0 y error dice por
// qué. null es solo para una llamada mal escrita. Página: http/README.md.
#include <math.h>
#include "plugin_util.h"
#include "transfer.h"

KFN_PLUGIN_NAME("http");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("HTTP and HTTPS requests");

#define DEFAULT_TIMEOUT  30.0
#define DEFAULT_MAX_SIZE (64.0 * 1024 * 1024)
#define MAX_MAX_SIZE     (1024.0 * 1024 * 1024)
#define MAX_TIMEOUT      86400.0

// ---------------------------------------------------------------------------
// El resultado (en el hilo de las esperas)
// ---------------------------------------------------------------------------

BEGIN_WAITER_CONTEXT(Http)
    Transfer* transfer;
END_WAITER_CONTEXT(Http)

// Las cabeceras como {nombre en minúsculas: valor}. Las repetidas, con ", "
// (como dice HTTP); set-cookie, que puede llevar comas, una por línea.
static KValue headers_value(Bytes* raw) {
    KValue headers = dc_tree_new();
    char* line = raw->length ? raw->data : NULL;
    while (line && *line) {
        char* end = strchr(line, '\n');
        char* next = end ? end + 1 : NULL;
        if (!end) end = line + strlen(line);
        while (end > line && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) end--;
        char saved = *end;
        *end = '\0';
        char* colon = strchr(line, ':');
        if (colon && colon > line) {
            for (char* c = line; c < colon; c++) if (*c >= 'A' && *c <= 'Z') *c += 'a' - 'A';
            *colon = '\0';
            char* text = colon + 1;
            while (*text == ' ' || *text == '\t') text++;
            KValue before = dc_dict_get(headers, line);
            if (dc_is_string(before)) {
                Bytes joined = {0};
                const char* between = strcmp(line, "set-cookie") == 0 ? "\n" : ", ";
                if (bytes_add(&joined, dc_string_chars(before), dc_string_len(before)) &&
                    bytes_add(&joined, between, strlen(between)) && bytes_add(&joined, text, strlen(text))) {
                    plugin_put(headers, line, dc_string_new_len(joined.data, joined.length));
                }
                free(joined.data);
            } else {
                plugin_put(headers, line, dc_string_new(text));
            }
        }
        *end = saved;
        line = next;
    }
    return headers;
}

WAITER_CHECK(Http) { return atomic_load(&ctx->transfer->done); }

WAITER_COMPLETE(Http) {
    Transfer* t = ctx->transfer;
    KValue r = dc_tree_new();
    bool answered = !t->error[0];
    dc_dict_put(r, "ok", kv_bool(answered && t->status >= 200 && t->status < 300));
    dc_dict_put(r, "status", kv_int(t->status));
    plugin_put(r, "headers", headers_value(&t->headers));
    plugin_put(r, "body", dc_string_new_len(t->response.data ? t->response.data : "", t->response.length));
    plugin_put(r, "url", dc_string_new(t->url ? t->url : ""));
    plugin_put(r, "error", answered ? KV_NULL : dc_string_new(t->error));
    plugin_put(r, "seconds", kv_double(t->seconds));
    return r;
}

WAITER_CLEANUP(Http) {
    transfer_cancel(ctx->transfer);   // nada si ya terminó
    transfer_release(ctx->transfer);
}

// ---------------------------------------------------------------------------
// La petición
// ---------------------------------------------------------------------------

static bool is_token(const char* s) {   // nombres de cabecera y métodos (RFC 9110)
    if (!*s) return false;
    for (; *s; s++) {
        if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9')) continue;
        if (!strchr("!#$%&'*+-.^_`|~", *s)) return false;
    }
    return true;
}

typedef struct { const char* function; Transfer* transfer; bool ok; } HeaderList;

static bool add_header(const char* name, KValue value, void* data) {
    HeaderList* list = data;
    char number[64];
    const char* text = NULL;
    if (dc_is_string(value) && strlen(dc_string_chars(value)) == dc_string_len(value)) text = dc_string_chars(value);
    else if (kv_is_number(value)) {
        snprintf(number, sizeof number, "%.15g", kv_to_number(value));
        text = number;
    }
    list->ok = false;
    // Un salto de línea en un valor añadiría otras cabeceras.
    if (!is_token(name) || !text || strpbrk(text, "\r\n")) {
        LOG_ERROR("%s: the header \"%s\" is not valid (a name and a text of one line)", list->function, name);
        return false;
    }
    size_t size = strlen(name) + strlen(text) + 3;
    char* line = malloc(size);
    if (!line) return false;
    // Vacía va con ';': con ':' curl la quitaría.
    snprintf(line, size, *text ? "%s: %s" : "%s;", name, text);
    struct curl_slist* longer = curl_slist_append(list->transfer->request_headers, line);
    free(line);
    if (!longer) return false;
    list->transfer->request_headers = longer;
    return list->ok = true;
}

// method y body: los de la función, o NULL y null si van en las opciones.
static KValue start(KContext* ctx, const char* function, const char* url, const char* method, KValue body,
                    const char* path, KValue options) {
    static const char* const ALL[] = { "headers", "timeout", "max_size", "follow", "method", "body", NULL };
    static const char* const FILE_ONES[] = { "headers", "timeout", "follow", NULL };
    if (!plugin_allowed(ctx, function)) return KV_NULL;
    if (!url || !*url) {
        LOG_ERROR("%s: give the url (a text)", function);
        return KV_NULL;
    }
    double timeout = path ? 0 : DEFAULT_TIMEOUT, max_size = DEFAULT_MAX_SIZE;
    bool follow = true;
    if (!plugin_options(options, function, path ? FILE_ONES : ALL) ||
        !plugin_option_text(options, function, "method", &method) ||
        !plugin_option_number(options, function, "timeout", 0, MAX_TIMEOUT, &timeout) ||
        !plugin_option_number(options, function, "max_size", 0, MAX_MAX_SIZE, &max_size) ||
        !plugin_option_bool(options, function, "follow", &follow)) return KV_NULL;
    if (kv_is_null(body)) body = plugin_option(options, "body");
    if (!kv_is_null(body) && !dc_is_string(body)) {
        LOG_ERROR("%s: the body must be a text (for an object, to_json(object))", function);
        return KV_NULL;
    }
    if (method && !is_token(method)) {
        LOG_ERROR("%s: \"%s\" is not a method", function, method);
        return KV_NULL;
    }
    KValue headers = plugin_option(options, "headers");
    if (!kv_is_null(headers) && !dc_is_dict(headers)) {
        LOG_ERROR("%s: headers must be an object ({name: value})", function);
        return KV_NULL;
    }

    Transfer* t = transfer_new();
    if (!t) {
        LOG_ERROR("%s: could not start libcurl", function);
        return KV_NULL;
    }
    HeaderList list = { function, t, true };
    if (dc_is_dict(headers)) dc_dict_foreach(headers, add_header, &list);
    if (!list.ok) {
        transfer_release(t);
        return KV_NULL;
    }
    if (path && !plugin_path(ctx, path, t->path, sizeof t->path)) {
        LOG_ERROR("%s: the path is too long", function);
        transfer_release(t);
        return KV_NULL;
    }
    CURL* easy = t->easy;
    t->max_size = (size_t)max_size;
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, follow ? 1L : 0L);
    if (timeout > 0) {
        long ms = (long)ceil(timeout * 1000);
        curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, ms);
    } else {
        // Sin plazo total: se corta si pasa un minuto casi sin recibir nada.
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 60L);
    }
    if (dc_is_string(body)) {
        size_t length = dc_string_len(body);
        t->body = malloc(length + 1);
        if (!t->body) {
            transfer_release(t);
            return KV_NULL;
        }
        memcpy(t->body, dc_string_chars(body), length + 1);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)length);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, t->body);
        if (!method) method = "POST";
    }
    // GET y POST, a su manera: así una redirección 303 cambia de método sola.
    if (method && strcmp(method, "HEAD") == 0) curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    else if (method && !(strcmp(method, "GET") == 0 && !t->body) && !(strcmp(method, "POST") == 0 && t->body))
        curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, t->request_headers);

    HttpContext* waiting = WAITER_NEW_CONTEXT(Http);
    if (!waiting) {
        transfer_release(t);
        return KV_NULL;
    }
    waiting->transfer = t;
    if (!transfer_start(t)) atomic_store(&t->done, true);   // t->error dice por qué
    WaiterSpec spec = WAITER_SPEC(Http, waiting, "http");
    spec.vm = kctx_vm(ctx);
    spec.wake_check = true;
    spec.max_poll_ms = 1000;
    return waiter_start_spec(&spec);
}

// ---------------------------------------------------------------------------
// Las funciones
// ---------------------------------------------------------------------------

KFN_ARGS(http_get) {
    Args* a = argsNew(2);
    argAdd(a, "url", ARG_STR, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_get) { return "GET a url (await): {ok, status, headers, body, url, error, seconds}"; }
KFN_FUN(http_get) {
    (void)self;
    KValue options = kfn_arg(args, 1);
    if (!kv_is_null(plugin_option(options, "body")) || !kv_is_null(plugin_option(options, "method"))) {
        LOG_ERROR("http.get: for a method or a body use http.request");
        return KV_NULL;
    }
    return start(ctx, "http.get", kfn_text(args, 0), NULL, KV_NULL, NULL, options);
}

KFN_ARGS(http_post) {
    Args* a = argsNew(3);
    argAdd(a, "url", ARG_STR, KV_NULL);
    argAdd(a, "body", ARG_STR, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_post) { return "POST a text to a url (await): the same result as http.get"; }
KFN_FUN(http_post) {
    (void)self;
    KValue body = kfn_arg(args, 1);
    if (kv_is_null(body)) {
        LOG_ERROR("http.post: give the body (a text; it can be \"\")");
        return KV_NULL;
    }
    return start(ctx, "http.post", kfn_text(args, 0), "POST", body, NULL, kfn_arg(args, 2));
}

KFN_ARGS(http_request) {
    Args* a = argsNew(2);
    argAdd(a, "url", ARG_STR, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_request) { return "A request with any method ({method, body, headers, timeout, max_size, follow}) (await)"; }
KFN_FUN(http_request) {
    (void)self;
    return start(ctx, "http.request", kfn_text(args, 0), NULL, KV_NULL, NULL, kfn_arg(args, 1));
}

KFN_ARGS(http_download) {
    Args* a = argsNew(3);
    argAdd(a, "url", ARG_STR, KV_NULL);
    argAdd(a, "path", ARG_STR, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(http_download) { return "GET a url into a file (await); the file only appears if everything went well"; }
KFN_FUN(http_download) {
    (void)self;
    const char* path = kfn_text(args, 1);
    if (!path || !*path) {
        LOG_ERROR("http.download: give the path of the file");
        return KV_NULL;
    }
    return start(ctx, "http.download", kfn_text(args, 0), NULL, KV_NULL, path, kfn_arg(args, 2));
}

static bool encode(Bytes* out, const char* text, size_t length) {
    static const char HEX[] = "0123456789ABCDEF";
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '-' || c == '.' || c == '_' || c == '~';
        char code[3] = { '%', HEX[c >> 4], HEX[c & 15] };
        if (!(plain ? bytes_add(out, text + i, 1) : bytes_add(out, code, 3))) return false;
    }
    return true;
}

typedef struct { Bytes out; bool ok; } Query;

static bool add_pair(const char* key, KValue value, void* data) {
    Query* q = data;
    char number[64];
    const char* text = number;
    if (kv_is_null(value)) return true;   // sin valor: no va
    size_t length;
    if (dc_is_string(value)) {
        text = dc_string_chars(value);
        length = dc_string_len(value);
    } else if (kv_is_number(value) || kv_is_bool(value)) {
        if (kv_is_bool(value)) snprintf(number, sizeof number, "%s", kv_is_true(value) ? "true" : "false");
        else snprintf(number, sizeof number, "%.15g", kv_to_number(value));
        length = strlen(number);
    } else {
        LOG_ERROR("http.query: %s must be a text, a number or true/false", key);
        return q->ok = false;
    }
    q->ok = (!q->out.length || bytes_add(&q->out, "&", 1)) && encode(&q->out, key, strlen(key)) &&
            bytes_add(&q->out, "=", 1) && encode(&q->out, text, length);
    return q->ok;
}

KFN_ARGS(http_query) {
    Args* a = argsNew(1);
    argAdd(a, "values", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(http_query) { return "An object as the query of a url: {q: \"a b\"} gives \"q=a%20b\""; }
KFN_FUN(http_query) {
    (void)ctx; (void)self;
    if (!dc_is_dict(kfn_arg(args, 0))) {
        LOG_ERROR("http.query: give an object ({name: value})");
        return KV_NULL;
    }
    Query q = { .ok = true };
    dc_dict_foreach(kfn_arg(args, 0), add_pair, &q);
    KValue text = q.ok ? dc_string_new_len(q.out.data ? q.out.data : "", q.out.length) : KV_NULL;
    free(q.out.data);
    return text;
}

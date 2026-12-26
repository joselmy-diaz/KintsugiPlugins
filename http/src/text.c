// http.escape, http.unescape, http.html, http.token y http.same.
#include "text.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include "plugin_util.h"

bool bytes_reserve(Bytes* b, size_t length) {
    if (length > SIZE_MAX / 4 - b->length) return false;
    size_t needed = b->length + length + 1;
    if (needed <= b->capacity) return true;
    size_t capacity = b->capacity ? b->capacity : 1024;
    while (capacity < needed) capacity *= 2;
    char* bigger = realloc(b->data, capacity);
    if (!bigger) return false;
    b->data = bigger;
    b->capacity = capacity;
    return true;
}

bool bytes_add(Bytes* b, const char* data, size_t length) {
    if (!bytes_reserve(b, length)) return false;
    if (length) memcpy(b->data + b->length, data, length);
    b->length += length;
    b->data[b->length] = '\0';
    return true;
}

bool bytes_text(Bytes* b, const char* text) { return bytes_add(b, text, strlen(text)); }

void bytes_free(Bytes* b) {
    free(b->data);
    *b = (Bytes){0};
}

bool http_is_token(const char* s) {
    if (!*s) return false;
    for (; *s; s++) {
        if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9')) continue;
        if (!strchr("!#$%&'*+-.^_`|~", *s)) return false;
    }
    return true;
}

bool http_escape(Bytes* out, const char* text, size_t length) {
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

static int hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool http_unescape(Bytes* out, const char* text, size_t length, bool plus) {
    for (size_t i = 0; i < length; i++) {
        char c = text[i];
        if (c == '+' && plus) c = ' ';
        else if (c == '%') {
            int a = i + 2 < length ? hex(text[i + 1]) : -1, b = i + 2 < length ? hex(text[i + 2]) : -1;
            if (a < 0 || b < 0 || (a == 0 && b == 0)) return false;
            c = (char)(a * 16 + b);
            i += 2;
        }
        if (!bytes_add(out, &c, 1)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Las funciones
// ---------------------------------------------------------------------------

static KValue give(Bytes* out, bool ok) {
    KValue text = ok ? dc_string_new_len(out->data ? out->data : "", out->length) : KV_NULL;
    bytes_free(out);
    return text;
}

static bool one_text(KValue value, const char* function) {
    if (dc_is_string(value)) return true;
    LOG_ERROR("%s: give a text", function);
    return false;
}

KFN_ARGS(http_escape) {
    Args* a = argsNew(1);
    argAdd(a, "text", ARG_STR, KV_NULL);
    return a;
}
KFN_DESC(http_escape) { return "A text as a part of a url: \"a b\" gives \"a%20b\""; }
KFN_FUN(http_escape) {
    (void)ctx; (void)self;
    KValue text = kfn_arg(args, 0);
    if (!one_text(text, "http.escape")) return KV_NULL;
    Bytes out = {0};
    return give(&out, http_escape(&out, dc_string_chars(text), dc_string_len(text)));
}

KFN_ARGS(http_unescape) {
    Args* a = argsNew(2);
    argAdd(a, "text", ARG_STR, KV_NULL);
    argAdd(a, "plus", ARG_BOOL, KV_FALSE);
    return a;
}
KFN_DESC(http_unescape) { return "The text without %XX (plus: \"+\" is a space), or null if it is badly written"; }
KFN_FUN(http_unescape) {
    (void)ctx; (void)self;
    KValue text = kfn_arg(args, 0);
    if (!one_text(text, "http.unescape")) return KV_NULL;
    Bytes out = {0};
    return give(&out, http_unescape(&out, dc_string_chars(text), dc_string_len(text), kv_is_true(kfn_arg(args, 1))));
}

KFN_ARGS(http_html) {
    Args* a = argsNew(1);
    argAdd(a, "text", ARG_STR, KV_NULL);
    return a;
}
KFN_DESC(http_html) { return "A text that can go inside HTML, also in an attribute between quotes"; }
KFN_FUN(http_html) {
    (void)ctx; (void)self;
    KValue text = kfn_arg(args, 0);
    if (!one_text(text, "http.html")) return KV_NULL;
    const char* chars = dc_string_chars(text);
    size_t length = dc_string_len(text);
    Bytes out = {0};
    bool ok = true;
    for (size_t i = 0; ok && i < length; i++) {
        char c = chars[i], code[8];
        if (c == '&' || c == '<' || c == '>' || c == '"' || c == '\'') {
            snprintf(code, sizeof code, "&#%d;", c);
            ok = bytes_text(&out, code);
        } else {
            ok = bytes_add(&out, &c, 1);
        }
    }
    return give(&out, ok);
}

#define MAX_TOKEN 1024

KFN_ARGS(http_token) {
    Args* a = argsNew(1);
    argAdd(a, "bytes", ARG_NUM, KV_NULL);
    return a;
}
KFN_DESC(http_token) { return "Random bytes of the system as a text for a key or a cookie (base64url)"; }
KFN_FUN(http_token) {
    (void)ctx; (void)self;
    static const char LETTERS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    KValue given = kfn_arg(args, 0);
    double number = kv_is_number(given) ? kv_to_number(given) : 0;
    if (!(number >= 1 && number <= MAX_TOKEN) || number != (double)(size_t)number) {
        LOG_ERROR("http.token: give how many bytes, from 1 to %d", MAX_TOKEN);
        return KV_NULL;
    }
    size_t bytes = (size_t)number, got = 0;
    unsigned char raw[MAX_TOKEN];
    while (got < bytes) {
        ssize_t n = getrandom(raw + got, bytes - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {   // nunca una clave a medias
            LOG_ERROR("http.token: the system gave no random numbers: %s", strerror(errno));
            return KV_NULL;
        }
        got += (size_t)n;
    }
    char out[MAX_TOKEN / 3 * 4 + 8];
    size_t at = 0;
    unsigned held = 0;
    int bits = 0;
    for (size_t i = 0; i < bytes; i++) {
        held = (held << 8 | raw[i]) & 0xffff;
        for (bits += 8; bits >= 6; bits -= 6) out[at++] = LETTERS[held >> (bits - 6) & 63];
    }
    if (bits) out[at++] = LETTERS[held << (6 - bits) & 63];
    return dc_string_new_len(out, at);
}

KFN_ARGS(http_same) {
    Args* a = argsNew(2);
    argAdd(a, "a", ARG_ANY, KV_NULL);
    argAdd(a, "b", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(http_same) { return "Are these two texts the same? It takes the same time wherever they differ (for keys)"; }
KFN_FUN(http_same) {
    (void)ctx; (void)self;
    KValue a = kfn_arg(args, 0), b = kfn_arg(args, 1);
    // Lo que manda un cliente puede faltar: null no es igual a nada, ni a null.
    if (!dc_is_string(a) || !dc_is_string(b) || dc_string_len(a) != dc_string_len(b)) return KV_FALSE;
    const volatile char *x = dc_string_chars(a), *y = dc_string_chars(b);
    unsigned char differ = 0;
    for (size_t i = 0, n = dc_string_len(a); i < n; i++) differ |= (unsigned char)(x[i] ^ y[i]);
    return kv_bool(differ == 0);
}

#include "server_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

const char* http_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 415: return "Unsupported Media Type";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return status < 300 ? "OK" : status < 400 ? "Redirect" : "Error";
    }
}

#define TEXT "text/plain; charset=utf-8"

const char* http_type(const char* path) {
    static const char* const TYPES[][2] = {
        { ".html", "text/html; charset=utf-8" }, { ".js", "text/javascript; charset=utf-8" },
        { ".mjs", "text/javascript; charset=utf-8" }, { ".css", "text/css; charset=utf-8" },
        { ".json", "application/json" }, { ".map", "application/json" }, { ".wasm", "application/wasm" },
        { ".pz", TEXT }, { ".trama", TEXT }, { ".txt", TEXT }, { ".md", TEXT }, { ".conf", TEXT },
        { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" }, { ".gif", "image/gif" },
        { ".svg", "image/svg+xml" }, { ".webp", "image/webp" }, { ".avif", "image/avif" }, { ".ico", "image/x-icon" },
        { ".mp4", "video/mp4" }, { ".webm", "video/webm" }, { ".mp3", "audio/mpeg" }, { ".ogg", "audio/ogg" },
        { ".wav", "audio/wav" }, { ".woff", "font/woff" }, { ".woff2", "font/woff2" }, { ".ttf", "font/ttf" },
        { ".otf", "font/otf" }, { ".pdf", "application/pdf" }, { ".xml", "application/xml" },
    };
    const char* slash = strrchr(path, '/');
    const char* dot = strrchr(slash ? slash : path, '.');
    for (size_t i = 0; dot && i < sizeof TYPES / sizeof *TYPES; i++) if (strcasecmp(dot, TYPES[i][0]) == 0) return TYPES[i][1];
    return "application/octet-stream";
}

void http_etag(const struct stat* s, char* out, size_t size) {
    snprintf(out, size, "\"%llx-%lx-%llx\"", (long long)s->st_mtim.tv_sec, s->st_mtim.tv_nsec, (long long)s->st_size);
}

bool http_etag_known(const char* list, const char* etag) {
    size_t n = strlen(etag);
    while (list && *list) {
        list += strspn(list, " \t,");
        if (*list == '*') return true;
        if (strncmp(list, "W/", 2) == 0) list += 2;
        if (strncmp(list, etag, n) == 0 && (!list[n] || strchr(" \t,", list[n]))) return true;
        list += strcspn(list, ",");
    }
    return false;
}

// ---------------------------------------------------------------------------
// La petición
// ---------------------------------------------------------------------------

// Dos veces, ¿cuál vale? Otro programa por delante podría entender la otra.
static bool only_once(const char* name) {
    static const char* const ONCE[] = { "host", "origin", "cookie", "authorization", "content-length", "content-type",
                                        "user-agent", "sec-fetch-site" };
    for (size_t i = 0; i < sizeof ONCE / sizeof *ONCE; i++) if (strcmp(name, ONCE[i]) == 0) return true;
    return false;
}

static bool add_header(Request* r, char* line) {
    char* colon = strchr(line, ':');
    if (!colon) return false;
    *colon = '\0';
    if (!http_is_token(line)) return false;   // también "Name :" y una línea que sigue a la anterior
    for (char* c = line; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 'a' - 'A';
    char* value = colon + 1 + strspn(colon + 1, " \t");
    size_t n = strlen(value);
    while (n && (value[n - 1] == ' ' || value[n - 1] == '\t')) value[--n] = '\0';
    for (const char* c = value; *c; c++) if (((unsigned char)*c < ' ' && *c != '\t') || *c == 0x7f) return false;
    if (only_once(line) && request_header(r, line)) return false;
    if (strcmp(line, "transfer-encoding") == 0) return false;   // el cuerpo, solo con Content-Length
    if (strcmp(line, "content-length") == 0) {
        if (!n || n > 18 || value[strspn(value, "0123456789")]) return false;
        r->length = strtoll(value, NULL, 10);
    }
    if (strcmp(line, "expect") == 0 && strcasecmp(value, "100-continue") == 0) r->expects = true;
    Header* more = realloc(r->headers, (r->header_count + 1) * sizeof *more);
    if (!more) return false;
    r->headers = more;
    r->headers[r->header_count++] = (Header){ line, value };
    return true;
}

bool request_parse(Request* r, const char* head, size_t length) {
    *r = (Request){ .length = -1 };
    if (memchr(head, '\0', length) || !(r->head = strndup(head, length))) return false;
    char* end = strstr(r->head, "\r\n");
    if (!end) return false;
    *end = '\0';
    char* next = end + 2;
    char* target = strchr(r->head, ' ');
    char* version = target ? strchr(target + 1, ' ') : NULL;
    if (!version) return false;
    *target++ = '\0';
    *version++ = '\0';
    if (!http_is_token(r->head) || *target != '/' || (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0)) return false;
    for (const char* c = target; *c; c++) if ((unsigned char)*c <= ' ' || (unsigned char)*c >= 0x7f) return false;
    r->method = r->head;
    while (*next) {
        char* line = next;
        if (!(end = strstr(line, "\r\n"))) return false;
        *end = '\0';
        next = end + 2;
        if (!add_header(r, line)) return false;
    }
    if (strcmp(version, "HTTP/1.0") == 0) r->expects = false;
    size_t path = strcspn(target, "?");
    r->query = target[path] == '?' ? target + path + 1 : "";
    Bytes clean = {0};
    if (!http_unescape(&clean, target, path, false)) {
        bytes_free(&clean);
        return false;
    }
    r->path = clean.data;
    return true;
}

const char* request_header(const Request* r, const char* name) {
    for (size_t i = 0; i < r->header_count; i++) if (strcmp(r->headers[i].name, name) == 0) return r->headers[i].value;
    return NULL;
}

void request_free(Request* r) {
    free(r->head);
    free(r->path);
    free(r->headers);
    *r = (Request){0};
}

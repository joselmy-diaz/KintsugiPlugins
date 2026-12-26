// El texto de HTTP/1.1 que lee y escribe el servidor. Sin sockets, hilos ni VM.
#ifndef HTTP_SERVER_HTTP_H
#define HTTP_SERVER_HTTP_H

#include <sys/stat.h>
#include "text.h"

typedef struct { char *name, *value; } Header;   // name, en minúsculas

typedef struct {
    char*       head;           // donde apuntan los demás, menos path
    const char* method;
    char*       path;           // sin %XX
    const char* query;          // lo de después de '?', sin tocar
    Header*     headers;
    size_t      header_count;
    long long   length;         // Content-Length, o -1 si no lo dice
    bool        expects;        // espera un "100 Continue" para mandar el cuerpo
} Request;

/**
 * Lee la cabecera (hasta el \r\n de la última línea, sin la línea vacía).
 * false si no es HTTP/1.x bien escrito o si deja dudas de dónde acaba el
 * cuerpo o de qué cabecera vale (contrabando de peticiones).
 */
bool request_parse(Request* r, const char* head, size_t length);
const char* request_header(const Request* r, const char* name);
void request_free(Request* r);

const char* http_reason(int status);
/** El tipo de un archivo por su extensión. */
const char* http_type(const char* path);
/** La marca de esa versión del archivo, entre comillas. */
void http_etag(const struct stat* s, char* out, size_t size);
/** ¿Está `etag` en un If-None-Match? */
bool http_etag_known(const char* if_none_match, const char* etag);

#endif // HTTP_SERVER_HTTP_H

// Textos de HTTP: lo comparten el cliente (http.c, transfer.c) y el servidor.
#ifndef HTTP_TEXT_H
#define HTTP_TEXT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char*  data;      // siempre termina en '\0' (NULL si no se ha escrito nada)
    size_t length, capacity;
} Bytes;

/** Sitio para `length` más; false si no hay memoria. */
bool bytes_reserve(Bytes* b, size_t length);
/** Añade al final; false si no hay memoria. */
bool bytes_add(Bytes* b, const char* data, size_t length);
bool bytes_text(Bytes* b, const char* text);
void bytes_free(Bytes* b);

/** ¿Vale como método o nombre de cabecera (RFC 9110)? */
bool http_is_token(const char* text);
/** Añade el texto con %XX en todo lo que no sea una letra, un número o -._~ */
bool http_escape(Bytes* out, const char* text, size_t length);
/** Añade el texto sin %XX (plus: '+' es un espacio). false si está mal escrito o lleva %00. */
bool http_unescape(Bytes* out, const char* text, size_t length, bool plus);

#endif // HTTP_TEXT_H

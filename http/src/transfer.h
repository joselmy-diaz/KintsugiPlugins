// Peticiones HTTP en marcha. Un solo hilo las lleva todas (curl_multi): muchas
// a la vez no son muchos hilos, y las conexiones se reutilizan.
#ifndef HTTP_TRANSFER_H
#define HTTP_TRANSFER_H

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <curl/curl.h>

typedef struct {
    char*  data;      // siempre termina en '\0'
    size_t length, capacity;
} Bytes;

/** Añade al final; false si no hay memoria. */
bool bytes_add(Bytes* b, const char* data, size_t length);

/**
 * Una petición. La prepara quien llama; desde transfer_start es del hilo de
 * curl hasta que `done` es true, y desde ahí solo se lee.
 * Tiene dos dueños (el hilo y quien espera): transfer_release suelta uno.
 */
typedef struct Transfer {
    CURL*              easy;
    struct curl_slist* request_headers;
    char*              body;              // lo que se envía
    size_t             max_size;          // de la respuesta
    char               path[PATH_MAX];    // http.download: dónde queda (o "")
    char               partial[PATH_MAX + 32];
    FILE*              file;

    Bytes  response, headers;             // las cabeceras, una por línea y solo las de la última respuesta
    long   status;
    double seconds;
    char*  url;                           // la final, tras las redirecciones
    char   error[CURL_ERROR_SIZE + 64];   // "" si hubo respuesta
    char   curl_error[CURL_ERROR_SIZE];

    atomic_bool done, cancelled;
    atomic_int  owners;
    struct Transfer* next;
} Transfer;

/** Petición a cero con su `easy` ya configurado para esta estructura, o NULL. */
Transfer* transfer_new(void);
/** La pone en marcha (con dos dueños). false si no se pudo: sigue siendo de quien llama. */
bool transfer_start(Transfer* t);
/** Quien esperaba ya no la quiere: el hilo la corta. */
void transfer_cancel(Transfer* t);
void transfer_release(Transfer* t);

#endif // HTTP_TRANSFER_H

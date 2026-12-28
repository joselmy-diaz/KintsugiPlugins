// Los sockets del servidor: un hilo acepta y otros, uno por conexión a la vez,
// leen las peticiones y mandan las respuestas. El hilo del script solo ve
// conexiones con la petición ya leída y nunca espera a un cliente.
#ifndef HTTP_SERVER_NET_H
#define HTTP_SERVER_NET_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>
#include "server_http.h"

/** Lo que se contesta. Al darlo a net_answer deja de ser de quien llama. */
typedef struct {
    Bytes head;     // con su línea vacía
    Bytes body;
    int   file;     // o -1
    off_t size;     // del archivo
} Reply;

typedef enum { BODY_NONE, BODY_READING, BODY_READY, BODY_FAILED } BodyState;

/** Una petición leída. Tiene dueños: su hilo, el del script y quien espera el cuerpo. */
typedef struct Conn {
    uint64_t     id;
    char         address[64];
    Request      request;       // no cambia desde que sale de net_take
    Bytes        body;          // del script cuando body_state es BODY_READY
    atomic_int   body_state;

    // Lo demás es de server_net.c.
    atomic_int      owners;
    int             fd;
    pthread_mutex_t lock;
    pthread_cond_t  changed;
    int             action;     // con lock
    bool            answered;   // con lock
    Reply           reply;      // con lock
    bool            streaming;  // con lock: la respuesta sigue abierta (conn_open)
    bool            finished;   // con lock: conn_finish
    bool            left;       // con lock: ya no hay a quién mandar
    Bytes           out;        // con lock: por mandar
    struct Conn*    next;
} Conn;

/**
 * Escucha y arranca los hilos. false: *error dice por qué. *port: el que queda.
 * own_headers: las cabeceras de las respuestas propias (errores), con sus \r\n;
 * tienen que valer hasta que vuelva net_close.
 */
bool net_open(const char* host, int* port, size_t max_head, const char* own_headers, char* error, size_t error_size);
/** Corta lo que quede (da un momento a lo que se está mandando) y espera a los hilos. */
void net_close(void);

/** Despierta a net_sleep; se puede llamar desde cualquier hilo. */
void net_wake(void);
/** El descriptor que despierta a net_sleep, para una señal (-1 si no se pudo crear). */
int  net_wake_fd(void);
/** Duerme hasta net_wake o ms milisegundos (-1: sin plazo). */
void net_sleep(int ms);
/** La siguiente petición, o NULL. Se suelta con conn_release. */
Conn* net_take(void);

/** Contesta. false si ya se contestó o el cliente se fue. */
bool conn_answer(Conn* c, Reply* reply);
/** Contesta con `reply` y la deja abierta: lo demás, con conn_send. */
bool conn_open(Conn* c, Reply* reply);
/** Más texto para una abierta. false si no lo está, el cliente se fue o no lee y se acumula. */
bool conn_send(Conn* c, const char* data, size_t length);
/** Cierra una abierta tras mandar lo que quede. false si no lo estaba. */
bool conn_finish(Conn* c);
/** Una respuesta corta de texto. */
bool conn_answer_text(Conn* c, int status, const char* text);
bool conn_answered(Conn* c);
/** Pide el cuerpo: body_state cambia después (y despierta a las esperas). */
void conn_read_body(Conn* c);
void conn_retain(Conn* c);
void conn_release(Conn* c);

void reply_free(Reply* r);

#endif // HTTP_SERVER_NET_H

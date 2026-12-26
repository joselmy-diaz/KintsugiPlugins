// Los programas en marcha. Un solo hilo del plugin los arranca, les escribe, los
// lee, les cuenta el plazo y los recoge; el script solo deja encargos.
#ifndef PROCESS_CHILDREN_H
#define PROCESS_CHILDREN_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "launch.h"

#define MAX_LINE (128u * 1024 * 1024)   // una línea, o cada salida de process.run

/** Texto que crece por el final y se gasta por el principio. */
typedef struct {
    char*  data;
    size_t start, end, capacity;
} Bytes;

static inline size_t bytes_size(const Bytes* b) { return b->end - b->start; }
static inline const char* bytes_at(const Bytes* b) { return b->data ? b->data + b->start : ""; }

typedef struct Child Child;

/** Un process.ask. Son dos dueños: la cola del proceso y quien espera. */
typedef struct Ask {
    struct Ask* next;
    Child*      child;       // mientras está en la cola
    char*       text;        // lo que se manda, con su salto; NULL: solo espera
    size_t      length;
    char*       mark;
    uint64_t    limit, until;   // ns; 0: sin plazo. until corre desde que le toca
    bool        begun, abandoned;
    int         owners;
    char*       answer;      // se lee cuando done; NULL: no hubo
    size_t      answer_length;
    atomic_bool done;
} Ask;

/** Un proceso. Dueños: la lista del hilo y cada espera. Lo de abajo de `done` se lee sin candado cuando es true. */
struct Child {
    Child*   next;
    int64_t  id;
    int      owners;
    bool     run;            // process.run: todo de una vez
    bool     detached;       // no se mata nunca; aquí solo se recoge
    Launch   what;
    uint64_t limit, until;   // process.run: su plazo (ns)

    bool fresh;              // aún sin arrancar
    bool want_stop, want_kill, forget;   // encargos del script
    bool stopping, killed;
    uint64_t stop_until;
    Launched at;
    int      pid;            // sigue aquí cuando ya se recogió
    Bytes  input;            // lo que falta por mandarle
    size_t looked;           // de output, ya sin salto de línea
    char*  mark;             // la última: qué líneas sueltas esperan a que las pidan
    Ask*   asks;

    atomic_bool done;        // terminó y está recogido (o no arrancó)
    Bytes  output, errors;
    int    status;           // el de waitpid; -1 si no se sabe
    char   error[512];       // "" si arrancó y terminó por su cuenta
};

/** Uno nuevo, a cero, de quien llama; NULL si no se pudo arrancar el hilo. */
Child* child_new(void);
/** Lo encarga al hilo. Con `pid`, no vuelve hasta saber si arrancó (0: no, y está en error). false: el programa está terminando. */
bool   child_start(Child* c, int* pid);
/** El de ese número (con un dueño más), o NULL. */
Child* child_find(int64_t id);
/** ¿Se dio alguna vez ese número? */
bool   child_known(int64_t id);
/** ¿Sigue y puede contestar? */
bool   child_alive(Child* c);
void   child_stop(Child* c);     // cierra su entrada; en 1 s, SIGKILL
void   child_kill(Child* c);     // process.run que nadie espera
void   child_close(Child* c);    // SIGKILL (salvo detached) y fuera de la lista
void   child_release(Child* c);

void   ask_push(Child* c, Ask* a);   // a->owners pasa a 2
void   ask_leave(Ask* a);            // quien espera se va

#endif // PROCESS_CHILDREN_H

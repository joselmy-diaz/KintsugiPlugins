// Arrancar un programa, sin shell, en su propio grupo de procesos.
//
// Que ninguno sobreviva al script, acabe como acabe: un proceso guardián (un
// fork que solo lee de una tubería) sabe qué grupos hay; cuando el script muere,
// aunque sea con SIGKILL, la tubería se cierra y los mata. PR_SET_PDEATHSIG, por
// si el guardián falta: solo alcanza al hijo directo y salta al morir el *hilo*
// que lo creó, así que todo esto se llama siempre desde el hilo de children.c.
#ifndef PROCESS_LAUNCH_H
#define PROCESS_LAUNCH_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef enum { ERRORS_INHERIT, ERRORS_OUTPUT, ERRORS_PIPE } ErrorsTo;

/** Qué arrancar. Todo es suyo: launch_free. */
typedef struct {
    char**   argv;
    char**   env;
    char*    cwd;        // NULL: la del script
    bool     no_input;   // /dev/null en vez de una tubería
    bool     detach;     // sigue vivo sin el script: otra sesión, sin tuberías y sin guardián
    ErrorsTo errors;
} Launch;

/** Las puntas de este lado, sin bloqueo y con O_CLOEXEC; -1 la que no hay. */
typedef struct {
    pid_t pid;           // también es el de su grupo
    bool  detached;
    int   pidfd;         // con datos cuando termina
    int   in, out, err;
} Launched;

/** false, y por qué en `error`, si no arrancó. */
bool launch(const Launch* what, Launched* child, char* error, size_t size);
void launch_free(Launch* what);
/** Mata al grupo. Solo mientras no se haya recogido: después el número puede ser de otro. */
void launch_kill(const Launched* child);
/** Ya terminó: mata lo que quede de su grupo (salvo con detach), lo recoge y da su estado (-1 si no se sabe). */
int  launch_reap(Launched* child);
/** Al terminar el script, con todos recogidos: acaba el guardián. */
void launch_end(void);

#endif // PROCESS_LAUNCH_H

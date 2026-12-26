// El diálogo de archivos del escritorio: otro programa (zenity o kdialog) que
// escribe por su salida las rutas elegidas.
#ifndef PICK_DIALOG_H
#define PICK_DIALOG_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define DIALOG_MAX_TYPES 32

typedef struct {
    const char* title;
    const char* types[DIALOG_MAX_TYPES];   // ".png"; type_count = 0: cualquiera
    size_t      type_count;
    bool        many;
    const char* save_as;                   // el nombre que se propone, o NULL si es para abrir
} DialogOptions;

typedef struct {
    pid_t  pid;
    int    fd;         // su salida, sin bloquear; -1 si ya se cerró
    char*  text;       // lo leído hasta ahora: una ruta por línea
    size_t length;
    bool   failed;     // no se pudo leer entera
} Dialog;

/** Lo abre. false si no hay ninguno de los dos programas o no arranca. */
bool dialog_open(Dialog* dialog, const DialogOptions* options);
/** Lee lo que haya, sin bloquear. true cuando se ha cerrado. */
bool dialog_read(Dialog* dialog);
/** Lo cierra si sigue abierto y suelta todo. */
void dialog_close(Dialog* dialog);

#endif // PICK_DIALOG_H

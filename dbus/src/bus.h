// Conexiones a D-Bus: un hilo es el único que las usa (libdbus no deja enviar
// desde un hilo mientras otro espera en la misma conexión). Los demás le dejan
// llamadas y le piden señales.
#ifndef PLUGIN_DBUS_BUS_H
#define PLUGIN_DBUS_BUS_H

#include <dbus/dbus.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/** Una llamada. Dos dueños: el hilo y quien espera. Con `done`, solo se lee. */
typedef struct Call {
    DBusBusType   bus;
    DBusMessage*  message;
    uint64_t      deadline_ns;
    dbus_uint32_t serial;
    DBusMessage*  reply;        // la respuesta (o un mensaje de error), o NULL
    char          error[256];   // sin respuesta: por qué
    atomic_bool   done, cancelled;
    atomic_int    owners;
    struct Call*  next;
} Call;

/** Se queda con la referencia de `message`. NULL si no se pudo (y la suelta). */
Call* call_start(DBusBusType bus, DBusMessage* message, double timeout);
void  call_cancel(Call* call);
void  call_release(Call* call);

/**
 * Señales que cumplen una regla, en su propia conexión: así el bus filtra y
 * cada quien recibe solo lo suyo. Dos dueños: el hilo y la tabla de dbus.c.
 */
typedef struct Listener Listener;
typedef enum { LISTENER_STARTING, LISTENER_READY, LISTENER_ENDED } ListenerState;

Listener*     listener_start(DBusBusType bus, const char* rule);
ListenerState listener_state(Listener* listener);
/** Por qué terminó ("" si se cerró a mano). */
const char*   listener_error(Listener* listener);
/** La señal más antigua (referencia de quien llama), o NULL si no hay. */
DBusMessage*  listener_take(Listener* listener);
void          listener_close(Listener* listener);
void          listener_retain(Listener* listener);
void          listener_release(Listener* listener);

#endif // PLUGIN_DBUS_BUS_H

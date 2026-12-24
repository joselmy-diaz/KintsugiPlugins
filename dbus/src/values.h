// Valores de Kintsugi <-> argumentos de un mensaje de D-Bus.
#ifndef PLUGIN_DBUS_VALUES_H
#define PLUGIN_DBUS_VALUES_H

#include <dbus/dbus.h>
#include "kintsugi_sdk.h"

/** Los argumentos del mensaje, como array (referencia nueva). */
KValue values_read(DBusMessage* message);

/**
 * Añade los valores de `list` (un array, o null) al mensaje. Con `signature`
 * ("a{sv}u"), con esos tipos; sin ella (NULL) se deducen: texto s, true/false
 * b, entero i (o x), decimal d, lista as/ai/av, objeto a{sv}. Donde va un
 * variant, {type: "u", value: 3} elige el tipo. false si algo no encaja, con
 * el motivo en `error`.
 */
bool values_append(DBusMessage* message, KValue list, const char* signature, char* error, size_t size);

#endif // PLUGIN_DBUS_VALUES_H

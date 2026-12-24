# Plugin `dbus`

D-Bus es como los programas de Linux ofrecen servicios a los demás: la red
(NetworkManager), Bluetooth (BlueZ), la batería (UPower), las notificaciones...

```js
!# import "dbus"
var r = await dbus.get({
    bus: "system", service: "org.freedesktop.UPower",
    path: "/org/freedesktop/UPower/devices/DisplayDevice",
    interface: "org.freedesktop.UPower.Device", property: "Percentage"
});
console.log(r.ok ? "Battery: " + r.value + " %" : r.error);
await dbus.notify("Done", "The files are copied", {icon: "dialog-information"});
```

| Función | Hace |
|---|---|
| `await dbus.call({bus, service, path, interface, method, args, signature, timeout, interactive})` | Llama a un método |
| `await dbus.get({bus, service, path, interface, property})` | Lee una propiedad; sin `property`, todas en un objeto |
| `await dbus.set({..., property, value, type})` | Cambia una propiedad |
| `await dbus.notify(title, body, {icon, timeout, urgency, replaces, app})` | Una notificación; `value` es su id |
| `await dbus.listen({bus, service, path, interface, signal})` | Escucha señales: un id, o `null` si no se pudo |
| `await dbus.next(id, {timeout})` | La siguiente señal: `{path, interface, signal, sender, args}`; `null` si se cerró o pasó el plazo |
| `dbus.signals(id)` | Las que ya llegaron, sin esperar (para `onframe`) |
| `dbus.close(id)` | Deja de escuchar |

- `bus`: `"session"` (el del usuario, por defecto) o `"system"`.
- `call`, `get`, `set` y `notify` dan `{ok, value, error, error_name}`. `value`: lo
  que respondió; si son varios valores, una lista; si no hay ninguno, `null`.
  `null` en lugar del objeto es solo para una llamada mal escrita.
- `timeout`: segundos, 25 por defecto.
- `interactive: true`: deja que el servicio pida la contraseña (polkit).
- Todos los campos de `listen` son opcionales. Sin leer, se guardan las últimas
  1000 señales. Hasta 64 a la vez.

## Tipos

Sin `signature` se deducen: texto `s`, `true`/`false` `b`, entero `i` (o `x` si no
cabe), decimal `d`, lista `as`, `ai` o `av`, y objeto `a{sv}`. Muchos métodos piden
otros (`u`, `o`, `ay`...): entonces hay que darla, con la firma de los argumentos
que da `busctl introspect SERVICIO RUTA`.

```js
await dbus.call({bus: "system", service: "org.freedesktop.login1", path: "/org/freedesktop/login1",
    interface: "org.freedesktop.login1.Manager", method: "GetUser", args: [1000], signature: "u"});
```

- Donde va un variant (`v`), `{type: "u", value: 3}` elige su tipo.
- Un valor que no encaja (300 en un `y`) es un error que dice cuál, y no se envía.
- Al recibir: los diccionarios son objetos (la clave, siempre texto), los structs y
  los arrays son listas, también los bytes (`ay`), y un variant es su valor. Los
  descriptores de archivo (`h`) no se reciben ni se envían.

## Cómo funciona

`src/bus.c`: un solo hilo es dueño de todas las conexiones: una por bus para las
llamadas y una por cada `listen`, para que el bus filtre. Como mucho 100
llamadas sin contestar por bus; las demás esperan su turno (el bus rechaza más
de 128). `src/values.c`: los tipos. `src/dbus.c`: las funciones. Pruebas:
`tests/run.sh`, en un bus propio con un servicio de prueba.

# Plugin `http`

Peticiones HTTP y HTTPS, y un [servidor HTTP](#servidor).

```js
!# import "http"
var r = await http.get("https://example.com/data.json", {timeout: 10});
if (r.ok) {
    var data = from_json(r.body);
} else {
    console.log("no:", r.status, r.error);
}
```

| Función | Hace |
|---|---|
| `await http.get(url, options)` | GET |
| `await http.post(url, body, options)` | POST de un texto; un objeto, con `to_json(objeto)` |
| `await http.request(url, options)` | Cualquier método: `{method: "PUT", body: "..."}` |
| `await http.download(url, path, options)` | GET a un archivo, sin pasar por la memoria |
| `http.query(objeto)` | `{q: "a b", page: 2}` da `"page=2&q=a%20b"`; los `null` no van |

El resultado: `{ok, status, headers, body, url, error, seconds}`.

- `ok`: hubo respuesta y es un 2xx. Un 404 es una respuesta: `ok` false, `status`
  404 y `error` null.
- Sin respuesta (sin red, plazo, certificado que no vale...), `status` es 0 y
  `error` dice por qué. Si se cortó a medias, `status` es el que llegó.
- `headers`: nombres en minúsculas. Las repetidas van unidas con `", "`;
  `set-cookie`, una por línea.
- `url`: la final, después de las redirecciones.
- `null` es solo para una llamada mal escrita; el error lo dice.

| Opción | Por defecto | |
|---|---|---|
| `headers` | | `{"Content-Type": "application/json"}` |
| `timeout` | 30 | Segundos en total. 0, sin límite: se corta tras un minuto sin recibir nada (así va `download`) |
| `max_size` | 64 MB | Bytes de la respuesta, como mucho 1 GB; si llega más, es un error |
| `follow` | `true` | Seguir las redirecciones (10 como mucho) |
| `method`, `body` | | Solo en `http.request` |

`http.download` escribe en un archivo aparte y lo pone en su sitio al terminar:
si algo falla o no es un 2xx, lo que hubiera en `path` no cambia. Las rutas
relativas lo son a la carpeta del script.

Varias a la vez: se empiezan y luego se esperan.

```js
var a = http.get(url1);
var b = http.get(url2);
var first = await a;
var second = await b;
```

`cancel(espera)` la corta. Los certificados se comprueban siempre. Solo `http://`
y `https://`, también en las redirecciones. Respeta `http_proxy` y `https_proxy`.

## Servidor

```js
!# import "http"
http.serve({port: 8090, on_start: s => { console.log("http://127.0.0.1:" + s.port); }}, r => {
    if (r.path == "/") { http.respond(r, {body: "<h1>Hi</h1>", headers: {"Content-Type": "text/html; charset=utf-8"}}); return; }
    if (r.path == "/save" && r.method == "POST") {
        var text = await http.body(r);
        if (text == null) { return; }        // ya está contestado (411, 413, 400)
        http.respond(r, {status: 201, body: "saved"});
        return;
    }
    if (!http.send_file(r, "public" + r.path, {root: "public"})) { http.respond(r, {status: 404, body: "not found"}); }
});
```

| Función | Hace |
|---|---|
| `http.serve(options, handler)` | Atiende hasta `http.stop()`, SIGINT, SIGTERM o SIGHUP. `true`, o `{error}` si no pudo escuchar |
| `http.stop()` | Hace volver a `http.serve`. Lo que esté esperando recibe un 503: primero contesta y luego para |
| `await http.body(r)` | El cuerpo, una vez. `null`: no llegó o no vale, y ya está contestado |
| `http.respond(r, {status, headers, body})` | Contesta. `false` si ya se contestó o el cliente se fue |
| `http.send_file(r, path, {root, headers, status})` | Contesta con un archivo. `false`, sin contestar, si no está o no se puede dar |

| `http.open(r, {status, headers})` | Contesta y deja la respuesta abierta (abajo). `false` si ya se contestó o el cliente se fue |
| `http.send(r, text)` | Manda más de una abierta. `false` si el cliente se fue, o si no lee y hay 8 MB esperando |
| `http.close(r)` | La cierra tras mandar lo que quede. También se cierra sola cuando acaba `handler` |

| Opción de `serve` | Por defecto | |
|---|---|---|
| `host` | `"127.0.0.1"` | Dónde escucha (`"0.0.0.0"`, toda la red) |
| `port` | 8090 | 0, uno libre: lo dice `on_start` |
| `max_head`, `max_body` | 16 KB, 32 MB | Más es un 431 o un 413 |
| `headers` | | Para todas las respuestas, también las que da el servidor solo (400, 408, 411, 413, 431, 500, 503). Las de `respond` o `send_file` con el mismo nombre ganan. `Content-Type` y `ETag` no van aquí |
| `on_start({port, host})` | | Se llama una vez, ya escuchando |

- La petición es `{id, method, path, query, headers, address, length}`. `path` va sin
  `%XX`; `query`, sin tocar (`http.unescape(valor, true)`); los nombres de `headers`, en
  minúsculas, y las repetidas unidas con `", "`; `length`, `null` sin `Content-Length`.
- `handler` puede usar `await`: mientras, se atienden las demás. Lo que calcule
  sin `await` (o un `await` dentro de un `map`) sí las para. Si falla o acaba
  sin contestar, es un 500.
- Una cabecera con un arreglo de valores sale repetida (`Set-Cookie`). Un valor con un
  salto de línea no vale: `null`, y un mensaje. `Content-Length`, `Connection` y
  `Transfer-Encoding` las pone el servidor. Sin `Content-Type`, es texto.
- `send_file`: las rutas relativas, desde la carpeta del script, también `root`. Con
  `root`, la ruta real (con los enlaces seguidos) tiene que estar dentro y nada
  puede empezar por `.`. **Con rutas que vienen de fuera, siempre con `root`.** Pone el tipo por la
  extensión y `ETag`; si el cliente ya tiene esa versión, un 304.
- Una petición por conexión, sin HTTPS ni WebSocket. Un cliente tiene 10 s para la
  cabecera, 30 s para el cuerpo y 30 s sin leer nada de la respuesta. 512 conexiones a la vez;
  las demás esperan.
- 400 sin llamar a `handler`: una cabecera mal escrita, `Transfer-Encoding`, un
  `Content-Length` raro, `%00` o repetidas `host`, `origin`, `cookie`, `authorization`,
  `content-length`, `content-type`, `user-agent` o `sec-fetch-site`.
- `Host` no se comprueba: en un servidor local, hazlo en `handler` (un nombre
  de fuera puede apuntar a 127.0.0.1).
- Un segundo Ctrl+C termina el programa aunque `handler` no vuelva. Uno por
  programa; no está en los scripts del demonio.

### Una respuesta abierta

Para avisar a una página (Server-Sent Events) o dar algo largo a medida que se hace:

```js
if (r.path == "/clock") {
    http.open(r, {headers: {"Content-Type": "text/event-stream"}});
    while (http.send(r, "data: " + clock() + "\n\n")) { await wait(1); }
    return;                                  // el cliente se fue
}
```

Que el cliente se fue se sabe al mandarle algo: si no hay nada que decir, manda de vez en cuando una línea
vacía (`":\n\n"` en `text/event-stream`). Cada una ocupa una de las 512 conexiones. A un `HEAD` solo le llega
la cabecera, y `send` da `false`.

| Textos | |
|---|---|
| `http.escape(text)`, `http.unescape(text, plus)` | `%XX`. `unescape` da `null` si está mal escrito o lleva `%00`; con `plus`, `+` es un espacio |
| `http.html(text)` | Para ponerlo dentro de HTML o de un atributo entre comillas |
| `http.token(bytes)` | Al azar, para claves y cookies (base64url): 32 bytes son 43 letras |
| `http.same(a, b)` | ¿Son iguales? Tarda lo mismo difieran donde difieran. `null` no es igual a nada |

## Cómo funciona

`src/transfer.c`: un hilo con `curl_multi` lleva todas las peticiones y reutiliza
las conexiones; se arranca con la primera y se para al terminar el programa.
`src/http.c`: las funciones y sus opciones. Pruebas: `tests/run.sh`, contra un
servidor local (`tests/server.py`).

El servidor: `src/server.c` es lo que toca la VM, en el hilo del script (las
llamadas a `handler` son tareas, `vm_call_task`); `src/server_net.c`, los sockets: un
hilo acepta y otros, uno por conexión, leen y mandan; `src/server_http.c`, el texto de
HTTP; `src/text.c`, los textos. Sin peticiones no se despierta nunca. Cuando acaba una
espera de `process`, `http.get` o `http.body`, la tarea sigue enseguida; las de plazo (`wait`)
se miran cada 1 a 20 ms. Pruebas: `tests/serve.sh` (con `--slow`, también los plazos largos).

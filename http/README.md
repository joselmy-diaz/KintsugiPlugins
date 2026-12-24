# Plugin `http`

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

## Cómo funciona

`src/transfer.c`: un hilo con `curl_multi` lleva todas las peticiones y reutiliza
las conexiones; se arranca con la primera y se para al terminar el programa.
`src/http.c`: las funciones y sus opciones. Pruebas: `tests/run.sh`, contra un
servidor local (`tests/server.py`).

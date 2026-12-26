# Plugin `process`

Otros programas desde un script, sin shell y sin bloquear.

```js
!# import "process"
var r = await process.run(["git", "status", "--short"], {cwd: "/srv/app", timeout: 10});
if (r.ok) { console.log(r.output); } else { console.log(r.error, r.code, r.errors); }
```

La orden es un arreglo de textos: el programa y sus argumentos, tal cual (`*`,
`$HOME` o `;` no significan nada). El programa se busca en el `PATH` que va a
recibir; con una `/`, es una ruta desde su carpeta (`cwd`).

| Función | Hace |
|---|---|
| `await process.run(command, options)` | Lo ejecuta hasta el final: `{ok, code, signal, output, errors, error}` |
| `process.start(command, options)` | Uno que sigue en marcha: `{id, pid, error}` |
| `await process.ask(p, text, {mark, timeout})` | Le manda una línea y da la siguiente que empieza por `mark`, sin ella |
| `process.alive(p)` | ¿Sigue y puede contestar? |
| `await process.stop(p)` | Cierra su entrada, le da 1 s y lo mata: `{code, signal}` |
| `process.close(p)` | Lo mata ya, si sigue, y lo olvida |

| Opción | En | |
|---|---|---|
| `cwd` | `run`, `start` | Su carpeta; una relativa lo es a la del script |
| `env` | `run`, `start` | `{NOMBRE: valor}`, además de las del script |
| `drop` | `run`, `start` | Las del script que no recibe: `["NOMBRE"]` |
| `input` | `run` | Lo que lee; sin ella, nada (`/dev/null`) |
| `timeout` | `run`, `ask` | Segundos; sin ella o con 0, sin límite |
| `errors` | `start` | `"inherit"`: al stderr del script. `"output"`: mezclados con su salida |
| `detach` | `start` | `true`: sigue vivo sin el script (abajo) |

- `ok`: terminó con código 0. `code` es `null` si lo mató una señal, y `signal`, su número.
- `error`: por qué no arrancó (`"gti: No such file or directory"`), si pasó el plazo
  o si dijo más de 128 MB por una de sus salidas; si no, `null`. Lo que dijera
  hasta entonces está en `output` y `errors`.
- `null` es solo para una llamada mal escrita; el error lo dice.
- `cancel(espera)` de un `run` lo mata.

## Preguntar a un proceso

```js
var p = process.start(["my-helper", "--mark", mark]);
if (p.error) { console.log(p.error); }
var ready = await process.ask(p, null, {mark: mark, timeout: 15});   // solo esperar
var answer = await process.ask(p, to_json({name: "sum"}), {mark: mark, timeout: 30});
```

- Una pregunta, una línea (hasta 128 MB la respuesta). Sin `mark` vale cualquiera; con ella (al azar,
  mejor) no se confunde con lo que imprima el programa, que va al stderr del script.
- Varias a la vez se ponen en cola: cada una se manda cuando la anterior tiene su
  respuesta, y su plazo cuenta desde entonces.
- `null`: el proceso terminó, o pasó el plazo. En ese caso se mata, porque lo
  que dijera después no se sabría de quién es; las que esperaban también dan `null`.
- `cancel(espera)`: si no se había mandado, no se manda; si sí, su respuesta se tira al
  llegar. Las demás no se descolocan.
- Lo que dice antes de que nadie pregunte se guarda; con más de 1 MB, se deja de
  leer y el proceso espera.

## Un programa que siga sin el script

```js
var b = process.start(["xdg-open", url], {detach: true});
if (b.error) { console.log(b.error); }   // no existe, sin permiso...
```

Con su sesión, y la entrada y las salidas en `/dev/null`. Nada lo mata: ni
`process.close` ni el final del script. No vale con `ask`, `stop` ni `errors`;
`process.alive` sí.

## Al terminar el script

Sin `detach` no queda ninguno vivo, ni sus hijos: cada programa va en su grupo de
procesos, y el grupo se mata cuando el programa termina, pasa su plazo o acaba el
script, también con Ctrl+C o un SIGKILL. Al salir bien, a los de `start` se les
cierra la entrada y tienen 1 s para acabar. Solo se escapa quien cambia de grupo a
propósito (`setsid`).

Como van en otro grupo, no pueden leer del teclado (`/dev/tty`).

## Cómo funciona

`src/children.c`: un hilo arranca, escribe, lee y recoge a todos, dormido en `poll`
(`pidfd` para saber que terminan); el script solo le deja encargos. `src/launch.c`: fork y
exec, y el guardián: un proceso pequeño (`kintsugi-guard`, solo si hay alguno sin
`detach`) que mata los grupos si el script muere sin poder hacerlo. `src/process.c`: las funciones
y sus opciones. Necesita Linux 5.11. Pruebas: `tests/run.sh`.

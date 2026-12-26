# pick: los archivos que elige quien usa el programa

```js
!# import "pick"
var f = await pick.file({title: "A photo", types: [".png", ".jpg"]});
if (f) { console.log(f.name, f.size); }
```

| Función | Da |
|---|---|
| `await pick.file({title, types})` | `{id, name, size}`, o `null` si no elige ninguno |
| `await pick.files({title, types})` | Una lista, vacía si no elige ninguno |
| `await pick.text(file)` | El archivo como texto |
| `await pick.base64(file, from, size)` | Sus bytes en base64 (todos, o `size` desde `from`): para lo que no es texto o para mandarlo por trozos |
| `await pick.save(name, text)` | Pregunta dónde y lo guarda; `true` si se guardó |

El archivo está siempre en el equipo de **quien está delante**, no donde corra un
módulo. El mismo programa vale en una ventana (diálogo del escritorio) y en el
navegador (KintsugiWed: su selector, y `save` va a las descargas). `id` es de
`pick`: en una ventana es la ruta, en el navegador no; no hay que usarlo.

- Como mucho 64 MB de una vez; uno más largo se lee por trozos con `base64`.
- En el navegador solo se abre desde un evento (`onclick`).
- Aquí hace falta `zenity` o `kdialog`. Un nombre con un salto de línea dentro no
  se puede elegir.
- No vale en los scripts instalados en el demonio: allí no hay nadie delante.

Pruebas: `ctest --preset debug-asan -R Pick`, con un `zenity` de mentira.

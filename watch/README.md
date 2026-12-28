# Plugin `watch`

Saber cuándo cambian unos archivos o carpetas, sin mirar cada poco (inotify, Linux).

```js
!# import "watch"
var seen = watch.now();
while (true) {
    var changed = await watch.changes(["app.pz", "themes"], {since: seen, timeout: 60});
    seen = watch.now();
    if (changed == null) { console.log("cannot watch them"); break; }
    changed.map(path => console.log("changed:", path));
}
```

| Función | Hace |
|---|---|
| `await watch.changes(paths, {since, timeout})` | Espera a que cambie una ruta (un texto o una lista) y da las que cambiaron, absolutas |
| `watch.now()` | La hora de los archivos, para `since` |

- `since`: cuenta también lo que cambió después de esa hora y antes de preguntar. Vale el texto de
  `watch.now()` o el `modified` de `fs.info(path)`. Sin ella, desde ahora. De un archivo que no está solo se
  sabe si cambió su carpeta.
- `timeout`: segundos; sin él, sin límite. Al pasar da `[]`.
- `null`: no se pueden mirar (su carpeta no existe, o el sistema no deja mirar más), o la llamada está mal
  escrita, y entonces el error lo dice.
- Cambiar es guardar, poner otro encima, borrar, crear o cambiar la fecha o los permisos. De una carpeta, lo
  que tiene dentro, sin entrar en las de más abajo. De un enlace, también a donde va.
- Un editor puede tocar un archivo varias veces al guardar: para juntarlo en un cambio, `await wait(0.06)`.
- `cancel(espera)` deja de mirar. No está en los scripts del demonio.

`src/watch.c`. Pruebas: `tests/run.sh`.

# Plugin `picture`

El tamaño de una imagen y copias más pequeñas de ella, en WebP. Lee JPEG, PNG y WebP.

```js
!# import "picture"
var made = await picture.resize("uploads/dog.jpg", "uploads/dog-400.webp", {width: 400});
if (!made.ok) { throw "That picture is not valid: " + made.error; }
```

| Función | Hace |
|---|---|
| `picture.info(path)` | `{width, height, kind}` (`"jpeg"`, `"png"` o `"webp"`, por lo que tiene dentro y no por su nombre), o null si no es una imagen. No la abre entera |
| `await picture.resize(from, to, {width, height, quality, max_pixels})` | Guarda en `to` (acaba en `.webp`) una copia que cabe en ese ancho y ese alto: `{ok, width, height, size, error}` |

- Conserva la proporción y nunca agranda. Sin `width` ni `height`, solo cambia a WebP. `quality`: de 0 a 100 (80).
- Una foto de móvil sale derecha, y la copia no lleva dónde ni cuándo se hizo.
- `max_pixels` (50 millones): una más grande se rechaza antes de abrirla. Un archivo, hasta 128 MB.
- Las abre de una en una, fuera del programa, y la copia aparece entera o no aparece.
- Las WebP animadas no.

Vale en los módulos de una web (`!# permission files.write "./uploads"`), y solo ve sus carpetas. Al subir una foto:

```js
function small(path) {
    for (w in [400, 800]) { await picture.resize(path, path + "-" + w + ".webp", {width: w}); }
}
```

En la página, el navegador elige: `<image src={url} srcset={url + "-400.webp 400w, " + url + "-800.webp 800w"} alt={title}/>`.

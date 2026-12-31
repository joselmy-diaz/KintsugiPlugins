# KintsugiPlugins

![KintsugiPlugins](docs/preview.png)

Plugins de Kintsugi que no son parte del lenguaje. Cada carpeta es uno, suelto:
un programa solo carga los que importa.

| Plugin | Para qué | Necesita |
|---|---|---|
| [`http`](http/README.md) | Peticiones HTTP y HTTPS: `await http.get(url)`; y un servidor: `http.serve` | libcurl 7.85 |
| [`dbus`](dbus/README.md) | Los servicios del sistema y del escritorio: red, batería, notificaciones | libdbus |
| [`learn`](learn/README.md) | Una red de `neural` aprende de ejemplos, en la gráfica o en la CPU | cabeceras de Vulkan |
| [`pick`](pick/README.md) | Los archivos que elige quien usa el programa: `await pick.file()` | `zenity` o `kdialog` al usarlo |
| [`picture`](picture/README.md) | El tamaño de una imagen y copias pequeñas en WebP: `await picture.resize(from, to, {width: 640})` | libjpeg, libpng y libwebp |
| [`process`](process/README.md) | Otros programas, sin shell y sin bloquear: `await process.run(["git", "status"])` | Linux 5.11 |
| [`sqlite`](sqlite/README.md) | Una base de datos SQL en un archivo: `sqlite.run(db, "SELECT * FROM t WHERE id = ?", [3])` | SQLite 3.37 |
| [`watch`](watch/README.md) | Saber cuándo cambian unos archivos: `await watch.changes(["app.pz"])` | Linux |
| [`terminal`](terminal/README.md) | Un emulador de terminal, para mostrarlo en una ventana | — |

Si falta una biblioteca, ese plugin no se compila y los demás sí. Ninguno vale
en los scripts instalados en el demonio: sus permisos no cubren esto.

## Compilar

Con el SDK de Kintsugi (`docs/vm/SDK.md` de Kintsugi):

```sh
cmake --preset debug-asan && cmake --build --preset debug-asan && ctest --preset debug-asan
cmake --preset release && cmake --build --preset release
cmake --install out/build/release      # los deja en ese Kintsugi
```

Los presets usan el Kintsugi de `~/Desktop/Kintsugi/out/build/<preset>`; otro,
con `-DKintsugi_DIR=/ruta`. El preset `system` es para el instalado en
`/usr/local`. Sin instalarlos:
`KINTSUGI_PLUGIN_PATH=out/build/release/plugins kintsugictl app.pz`.

## Añadir uno

Una carpeta con `NOMBRE.plugin`, su código y un `CMakeLists.txt` con
`kintsugi_add_plugin(NOMBRE ...)` y `plugin_test(...)`, y su línea en el
`CMakeLists.txt` de arriba. Lo que se repite está en `common/plugin_util.h`. Las
pruebas no salen a la red ni usan el bus del usuario. Antes de darlo por
terminado: ASan y TSan.

## Licencia

Gratis para uso personal, estudio y organizaciones sin ánimo de lucro ([PolyForm Noncommercial 1.0.0](LICENSE)). Una
empresa, o cualquier uso comercial, necesita una [licencia de pago](COMMERCIAL-LICENSE.md).

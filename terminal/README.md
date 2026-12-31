# Plugin `terminal`: un emulador de terminal

```js
!# import "terminal"
var t = terminal.open({command: "htop", cols: 100, rows: 30});   // sin command, $SHELL
terminal.key(t, e);              // el evento de onkey, o un nombre: "Return", "Up"
terminal.write(t, "ls\n");       // bytes tal cual
terminal.paste(t, texto);        // marcado como pegado si el programa lo pidió (2004)
terminal.mouse(t, {type: "down", button: "left", col: 0, row: 0});   // si el programa pidió el ratón
var screen = terminal.screen(t, {scroll: 0, focused: true});   // texto con SGR, una línea por fila
var info = terminal.info(t);     // {alive, exit_code, title, cols, rows, cursor_row,
                                 //  cursor_col, history, fullscreen, mouse, changed}
                                 // fullscreen: usa la pantalla alternativa (vim, less)
                                 // mouse: el programa pidió el ratón
terminal.resize(t, 120, 40);
terminal.close(t);
// A otro proceso, sin cortarla: lo arranca con ellas y las suelta cuando las tiene.
terminal.move([t], ["kintsugictl", "other.pz"], "a note");   // después, info(t).moved
var got = terminal.adopt();      // en el otro: {ids, note}, o null si no le dieron ninguna
```

`terminal.c` (`libterminal.so`). Hay que importarlo: un programa que no lo usa
no lo carga. **No vale en el demonio** (podría ejecutar cualquier cosa): ahí
`terminal.open` da error.

Ejemplos: `examples/interfaces/terminal.pz` de Trama (mínimo) y `terminal-tabs.pz` (con pestañas). Prueba: `tests/terminal.pz` (`ctest -R Terminal`).

## Cómo funciona

- **Proceso**: `posix_openpt` + `grantpt` + `unlockpt`; `fork`, `setsid`, el
  esclavo como terminal de control (`TIOCSCTTY`) y `sh -c command` (o
  `$SHELL`, o `/bin/sh`) con `TERM=xterm-256color` y `COLORTERM=truecolor`.
  `cwd` cambia de carpeta antes. El tamaño va con `TIOCSWINSZ` (el programa
  recibe `SIGWINCH`).
- **Lectura**: sin hilos. El maestro es no bloqueante y se lee todo lo que
  haya cada vez que se llama a `screen` o `info` (en una ventana, en
  `onframe`). `changed` dice si llegó algo desde la última `screen`. A mitad de
  una actualización sincronizada (`?2026`) todavía no, durante 150 ms como mucho.
- **Escritura**: `write`, `paste` y `key` no esperan a que el programa lea. Lo que
  no cabe en la terminal queda pendiente (hasta 16 MB; si no, dan `false` y un
  error) y se manda en las siguientes llamadas a `screen`, `info` o `resize`.
- **Pantalla**: celdas `{ch, fg, bg, marks, attrs}` de 16 bytes; pantalla principal y
  alternativa (`?47`, `?1047`, `?1049`), historial en anillo (`history`
  líneas, 1000 por defecto), región de desplazamiento (`r`).
- **Anchos** (`cell_width.h`): un carácter ancho (日, emoji) ocupa dos celdas; si no cabe
  al final de la línea, salta entero, y cambiar una mitad borra la otra. Los combinados
  van en la celda de su letra, 6 como mucho: la celda guarda un número y las series están
  una vez en la sesión. La misma tabla está en `Trama/src`: si cambia una, cambia la otra.
- **Secuencias**: CSI `@ A B C D E F G H f d J K L M P X S T m r s u h l n c`;
  modos `?1` (cursor de aplicación), `?7`, `?25`, `?1000`, `?1002`, `?1003`, `?1006`
  (ratón), `?2004`, `?2026`; `CSI Ps SP q` (forma del cursor); OSC 0/2 (título);
  ESC `7 8 D E M c`. Responde a `ESC[6n` (posición), `ESC[c` y `CSI ? Ps $ p` (cómo
  está un modo). Lo demás se salta.
- **`screen()`**: cada fila como texto con SGR (16, 256 y 24 bits, fondos, `1` negrita,
  `2` tenue, `3` cursiva, `4` subrayado, `7` inverso y `9` tachado), sin los blancos
  del final. Si el cursor se ve y no se mira el historial, su carácter va entre
  `ESC[?8801;Nh` y `ESC[?8801l`: 1 bloque, 2 subrayado, 3 barra (lo que pidió el
  programa) o 4 bloque hueco (con `focused: false`). `<text ansi>` de Trama lo dibuja
  con los colores del tema (`README.md` del proyecto Trama, «Texto con colores»).
- **`mouse()`**: `{type, button, dy, col, row, shift, ctrl, alt}`; `type` es `down`, `up`,
  `move` o `wheel` (`dy` positivo, hacia arriba), `button` es `left`, `middle`, `right` o
  `""`, y `col` y `row` van desde 0. Da `true` si se mandó: no, si el programa no pidió el
  ratón o ese movimiento, o si no cambió de celda. Para saber si lo pidió, `info().mouse`.
- **`key()`**: los nombres de SDL (los de `onkey`): `Return`, `Backspace`,
  `Tab` (`Shift+Tab` da `\e[Z`), `Escape`, flechas (con el modo de cursor de
  aplicación y modificadores `\e[1;Nx`), `Home`, `End`, `PageUp`, `PageDown`,
  `Delete`, `Insert`, `F1`-`F12`. Ctrl+letra da su carácter de control y Alt
  pone un ESC delante; si no, se manda `text`.
- **Cambiar el ancho** (`reflow`): la última celda de una fila dice si la línea sigue
  en la de abajo; al cambiar el ancho, esas filas se unen y se vuelven a partir, también
  en el historial, y no se pierde nada. La pantalla alternativa la repinta su programa.
- **A otro proceso** (`move`, `adopt`): el nuevo hereda el pseudo-terminal, un archivo en
  memoria con la pantalla y el historial, y un pidfd del programa; el entorno
  (`KINTSUGI_TERMINAL_MOVE`) dice cuáles son. Contesta por un tubo: si se cierra sin
  contestar, la sesión sigue en el primero. Mientras tanto no se lee ni se escribe en ella.
  Los dos tienen que usar el mismo plugin. De un programa adoptado se sabe que acabó,
  no con qué código: `exit_code` es `null`.
- **Hilos**: las sesiones (hasta 64) están en una tabla con un mutex; se
  pueden usar desde varias VMs.

## Lo que no hace

- Los emoji de varios códigos (familias, banderas) ocupan la suma de sus partes.
- El cursor no parpadea, y el subrayado es siempre liso y del color de la letra.

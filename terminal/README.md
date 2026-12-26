# Plugin `terminal`: un emulador de terminal

```js
!# import "terminal"
var t = terminal.open({command: "htop", cols: 100, rows: 30});   // sin command, $SHELL
terminal.key(t, e);              // el evento de onkey, o un nombre: "Return", "Up"
terminal.write(t, "ls\n");       // bytes tal cual
terminal.paste(t, texto);        // marcado como pegado si el programa lo pidió (2004)
var screen = terminal.screen(t, {scroll: 0});   // texto con SGR, una línea por fila
var info = terminal.info(t);     // {alive, exit_code, title, cols, rows, cursor_row,
                                 //  cursor_col, history, fullscreen, changed}
                                 // fullscreen: usa la pantalla alternativa (vim, less)
terminal.resize(t, 120, 40);
terminal.close(t);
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
  `onframe`). `changed` dice si llegó algo desde la última `screen`.
- **Escritura**: `write`, `paste` y `key` no esperan a que el programa lea. Lo que
  no cabe en la terminal queda pendiente (hasta 16 MB; si no, dan `false` y un
  error) y se manda en las siguientes llamadas a `screen`, `info` o `resize`.
- **Pantalla**: celdas `{ch, fg, bg, attrs}`; pantalla principal y
  alternativa (`?47`, `?1047`, `?1049`), historial en anillo (`history`
  líneas, 1000 por defecto), región de desplazamiento (`r`).
- **Secuencias**: CSI `@ A B C D E F G H f d J K L M P X S T m r s u h l n c`;
  modos `?1` (cursor de aplicación), `?7`, `?25`, `?2004`; OSC 0/2 (título);
  ESC `7 8 D E M c`. Responde a `ESC[6n` (posición) y `ESC[c`. Lo demás se
  salta.
- **`screen()`**: cada fila como texto con SGR (16, 256 y 24 bits, fondos,
  negrita `1`, que Trama no dibuja, e inverso), sin los blancos del final, y el cursor
  como una celda en inverso (`\e[0;7m \e[0m`) si se ve y no se mira el
  historial. `<text ansi>` de Trama lo dibuja con los colores del tema
  (`README.md` del proyecto Trama, «Texto con colores»).
- **`key()`**: los nombres de SDL (los de `onkey`): `Return`, `Backspace`,
  `Tab` (`Shift+Tab` da `\e[Z`), `Escape`, flechas (con el modo de cursor de
  aplicación y modificadores `\e[1;Nx`), `Home`, `End`, `PageUp`, `PageDown`,
  `Delete`, `Insert`, `F1`-`F12`. Ctrl+letra da su carácter de control y Alt
  pone un ESC delante; si no, se manda `text`.
- **Hilos**: las sesiones (hasta 64) están en una tabla con un mutex; se
  pueden usar desde varias VMs.

## Lo que no hace

- Los caracteres de doble ancho (CJK, algunos emoji) ocupan una celda.
- Sin ratón (`?1000`...), sin subrayado ni cursiva en `screen()`.

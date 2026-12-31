// Plugin terminal: un emulador de terminal (xterm) para los scripts.
//
//   !# import "terminal"
//   var t = terminal.open({cols: 80, rows: 24});    // la shell del usuario
//   terminal.write(t, "ls\r");                      // lo que se escribe
//   var pantalla = terminal.screen(t);              // texto con colores (SGR)
//   <text bind={pantalla} ansi font-mono/>          // así se ve en Trama
//
//   terminal.open({command, cols, rows, cwd, history})
//                         id de la sesión (número), o null. `command` se
//                         ejecuta con sh -c; sin él, $SHELL (o /bin/sh).
//   terminal.write(id, texto)      manda bytes tal cual (true/false)
//   terminal.key(id, evento)       una tecla de Trama ({key, text, ctrl,
//                                  shift, alt}, el evento de onkey) o su
//                                  nombre ("Return", "Up", "F5"...)
//   terminal.paste(id, texto)      pegar (con bracketed paste si se pidió)
//   terminal.mouse(id, evento)     el ratón, si el programa lo pidió: {type:
//                                  "down"|"up"|"move"|"wheel", button, dy,
//                                  col, row, shift, ctrl, alt}
//   terminal.screen(id, {scroll, focused})
//                                  la pantalla: una línea por fila, colores
//                                  y estilos SGR y el cursor entre
//                                  ESC[?8801;Nh y ESC[?8801l (add_row);
//                                  scroll = líneas hacia atrás en el
//                                  historial; focused: false, cursor hueco
//   terminal.info(id)              {alive, exit_code, title, cols, rows,
//                                  cursor_row, cursor_col, history,
//                                  fullscreen, mouse, moved, changed}
//   terminal.resize(id, cols, rows)
//   terminal.close(id)             termina el programa y libera la sesión
//
// Todo el emulador vive aquí: un .so aparte que solo se carga con
// `!# import "terminal"` (no está en la VM ni en Trama). Lo que el programa
// escribe se lee sin esperar cada vez que se pide la pantalla o la info (un
// script lo hace en onframe). Entiende lo que usan shells, editores y
// programas a pantalla completa: movimientos del cursor, borrar, insertar y
// quitar líneas, región de desplazamiento, pantalla alternativa (1049),
// colores de 16, 256 y 24 bits, estilos, forma del cursor, ratón, título (OSC
// 0/2), teclas del cursor en modo aplicación y respuestas a ESC[6n y ESC[c.
// Un carácter ancho (日, emoji) ocupa dos celdas y uno combinado va con su letra
// (cell_width.h, la misma tabla que usa Trama para pintarlos).
//
// No vale en el demonio: un script instalado podría ejecutar cualquier cosa
// con sus permisos.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "cell_width.h"
#include "kintsugi_sdk.h"

KFN_PLUGIN_NAME("terminal");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("Terminal emulator: run a shell or a program in a pseudo-terminal");

#define MAX_SESSIONS 64
#define MAX_COLS 500
#define MAX_ROWS 300
#define DEFAULT_HISTORY 1000
#define MAX_HISTORY 100000
#define READ_LIMIT (1u << 20)   // lo más que se lee de una vez (1 MB)
#define MAX_PARAMS 32
#define MAX_WAITING (16u << 20)  // lo más que puede estar pendiente de que el programa lo lea (16 MB)
#define MAX_MARKS 6              // los combinados que se guardan de una celda
#define MARK_BUCKETS 256
#define SYNC_LIMIT 0.15          // segundos que un programa puede tener la vista esperando (?2026)

// Un color: 0 el normal; COLOR_INDEX | n (0-255); COLOR_RGB | 0xRRGGBB.
#define COLOR_INDEX 0x1000000u
#define COLOR_RGB 0x2000000u

// ATTR_TAIL: la segunda celda de un carácter ancho. Siempre va detrás de la primera.
// ATTR_WRAPPED: en la última celda de una fila, la línea sigue en la de abajo (reflow). Si la celda está vacía es que
// el carácter ancho que venía no cabía.
enum {
    ATTR_BOLD = 1, ATTR_INVERSE = 2, ATTR_UNDERLINE = 4, ATTR_DIM = 8, ATTR_ITALIC = 16, ATTR_STRIKE = 32,
    ATTR_TAIL = 64, ATTR_WRAPPED = 128,
};

// 16 bytes: el historial son muchas.
typedef struct {
    uint32_t ch;   // código Unicode; 0 es una celda vacía (un espacio)
    uint32_t fg, bg;
    uint16_t marks;   // los combinados que lleva encima: un Mark de la sesión, o 0
    uint8_t attrs;
} Cell;
_Static_assert(sizeof(Cell) == 16, "la celda crece");

// Un combinado y los que van antes que él en la misma letra. Cada serie se guarda una sola vez.
typedef struct {
    uint32_t ch;
    uint16_t before;   // 0: es el primero
    uint16_t next;     // el siguiente de su lista (mark_heads)
} Mark;

enum { CURSOR_BLOCK = 1, CURSOR_UNDERLINE, CURSOR_BAR, CURSOR_HOLLOW };

enum { GROUND, ESCAPE, CSI, OSC, STRING, CHARSET };

typedef struct {
    int id;
    int fd;
    pid_t pid;
    bool alive;
    int exit_code;
    int cols, rows;
    Cell *main, *alt, *screen;
    bool alt_active;
    int cx, cy;
    bool wrap_pending;
    int saved_cx, saved_cy;
    int top, bottom;            // región de desplazamiento (filas, incluidas)
    uint32_t fg, bg;
    uint8_t attrs;
    bool cursor_visible, app_cursor, autowrap, bracketed_paste;
    int cursor_shape;           // CURSOR_*
    int mouse_mode;             // 0, 1000 (pulsar), 1002 (y arrastrar) o 1003 (y mover)
    bool mouse_sgr;             // ?1006: sin él, el formato de X10
    int mouse_col, mouse_row;   // el último sitio que se mandó: un movimiento dentro de la celda no se repite
    bool sync;                  // ?2026: a mitad de una actualización
    double held_since;          // desde cuándo espera algo por eso (0: nada)
    // Los combinados de las celdas (Mark); el 0 no se usa.
    Mark *marks;
    int mark_count, mark_capacity;
    uint16_t mark_heads[MARK_BUCKETS];
    // Historial: filas que salieron por arriba (anillo).
    Cell *history;
    int history_cap, history_count, history_head;
    // Lector de secuencias.
    int state;
    char params[64];
    int params_length;
    bool params_overflow;
    char intermediate;
    char osc[256];
    int osc_length;
    bool string_escape;         // en OSC/DCS: vino un ESC (¿el final ESC \?)
    uint32_t utf8, utf8_low;    // el código a medio leer y el menor que vale con esos bytes
    int utf8_need;
    char title[256];
    bool changed;
    // Lo que el programa aún no ha leído: nadie espera a que lo haga (flush).
    char *waiting;
    size_t waiting_length, waiting_capacity;
    // A otro proceso (terminal.move): el tubo por el que dice que ya la tiene, o -1. Mientras, aquí no se toca.
    int moving;
    bool moved;                 // la tiene el otro: aquí solo queda cerrarla
    int pid_fd;                 // la que llegó de otro proceso: su programa no es hijo de este. -1 si lo es
} Session;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Session *sessions[MAX_SESSIONS];
static int next_id = 1;
static pid_t given[MAX_SESSIONS];   // programas de sesiones que se dieron y ventanas que las tienen: al acabar se recogen

// ---------------------------------------------------------------- pantalla

static Cell blank_cell(const Session *s) {
    return (Cell){ .ch = 0, .fg = 0, .bg = s->bg, .attrs = 0 };
}

static Cell *row_of(Session *s, int y) {
    return s->screen + (size_t)y * (size_t)s->cols;
}

// Si un carácter ancho está a los dos lados del borde izquierdo de x, se borra: se va a cambiar una de sus mitades.
static void cut_wide(Cell *row, int cols, int x) {
    if (x <= 0 || x >= cols || !(row[x].attrs & ATTR_TAIL)) return;
    for (int i = x - 1; i <= x; i++) {
        row[i].ch = 0;
        row[i].marks = 0;
        row[i].attrs &= (uint8_t)~ATTR_TAIL;
    }
}

static void clear_cells(Session *s, int y, int from, int to) {
    if (y < 0 || y >= s->rows) return;
    if (from < 0) from = 0;
    if (to > s->cols) to = s->cols;
    if (from >= to) return;
    Cell blank = blank_cell(s);
    Cell *row = row_of(s, y);
    cut_wide(row, s->cols, from);
    cut_wide(row, s->cols, to);
    for (int x = from; x < to; x++) row[x] = blank;
}

static void push_history(Session *s, const Cell *row) {
    if (s->history_cap <= 0 || !s->history) return;
    int slot = (s->history_head + s->history_count) % s->history_cap;
    if (s->history_count == s->history_cap) {
        slot = s->history_head;
        s->history_head = (s->history_head + 1) % s->history_cap;
    } else {
        s->history_count++;
    }
    memcpy(s->history + (size_t)slot * (size_t)s->cols, row, (size_t)s->cols * sizeof(Cell));
}

// Sube las filas [top, bottom] n veces (las de arriba van al historial si
// es la pantalla normal y la región empieza arriba).
static void scroll_up(Session *s, int top, int bottom, int n) {
    if (n <= 0 || top > bottom) return;
    if (n > bottom - top + 1) n = bottom - top + 1;
    if (top == 0 && !s->alt_active) {
        for (int i = 0; i < n; i++) push_history(s, row_of(s, top + i));
    }
    size_t width = (size_t)s->cols * sizeof(Cell);
    memmove(row_of(s, top), row_of(s, top + n), (size_t)(bottom - top + 1 - n) * width);
    for (int y = bottom - n + 1; y <= bottom; y++) clear_cells(s, y, 0, s->cols);
}

static void scroll_down(Session *s, int top, int bottom, int n) {
    if (n <= 0 || top > bottom) return;
    if (n > bottom - top + 1) n = bottom - top + 1;
    size_t width = (size_t)s->cols * sizeof(Cell);
    memmove(row_of(s, top + n), row_of(s, top), (size_t)(bottom - top + 1 - n) * width);
    for (int y = top; y < top + n; y++) clear_cells(s, y, 0, s->cols);
}

static void line_feed(Session *s) {
    s->wrap_pending = false;
    if (s->cy == s->bottom) scroll_up(s, s->top, s->bottom, 1);
    else if (s->cy < s->rows - 1) s->cy++;
}

static void reverse_line_feed(Session *s) {
    s->wrap_pending = false;
    if (s->cy == s->top) scroll_down(s, s->top, s->bottom, 1);
    else if (s->cy > 0) s->cy--;
}

static void clamp_cursor(Session *s) {
    if (s->cx < 0) s->cx = 0;
    if (s->cx >= s->cols) s->cx = s->cols - 1;
    if (s->cy < 0) s->cy = 0;
    if (s->cy >= s->rows) s->cy = s->rows - 1;
    s->wrap_pending = false;
}

// La serie `before` más `ch`. Si no caben más, `before`: ese combinado no se ve.
static uint16_t mark_after(Session *s, uint16_t before, uint32_t ch) {
    int length = 1;
    for (uint16_t i = before; i; i = s->marks[i].before) length++;
    if (length > MAX_MARKS) return before;
    uint16_t *head = &s->mark_heads[(ch ^ ch >> 8 ^ before * 31u) % MARK_BUCKETS];
    for (uint16_t i = *head; i; i = s->marks[i].next) {
        if (s->marks[i].ch == ch && s->marks[i].before == before) return i;
    }
    if (s->mark_count + 1 >= s->mark_capacity) {
        int capacity = s->mark_capacity ? s->mark_capacity * 2 : 64;
        if (capacity > UINT16_MAX + 1) return before;
        Mark *grown = realloc(s->marks, (size_t)capacity * sizeof(Mark));
        if (!grown) return before;
        s->marks = grown;
        s->mark_capacity = capacity;
    }
    uint16_t index = (uint16_t)++s->mark_count;
    s->marks[index] = (Mark){ .ch = ch, .before = before, .next = *head };
    *head = index;
    return index;
}

// Un combinado: a la letra que hay detrás del cursor. Al principio de la línea no hay ninguna y se pierde.
static void put_mark(Session *s, uint32_t ch) {
    int x = s->wrap_pending ? s->cx : s->cx - 1;
    if (x < 0) return;
    Cell *row = row_of(s, s->cy);
    if (row[x].attrs & ATTR_TAIL) x--;
    row[x].marks = mark_after(s, row[x].marks, ch);
}

// cell_width, sin buscar en la tabla lo que más se escribe: el latín, las líneas y bloques, y el chino y el japonés.
static inline int width_of(uint32_t ch) {
    if (ch < 0x300 || (ch >= 0x2500 && ch < 0x25FD)) return 1;
    if ((ch >= 0x3250 && ch <= 0xA48C) || (ch >= 0x3041 && ch <= 0x3096)) return 2;
    return cell_width(ch);
}

static void put_char(Session *s, uint32_t ch) {
    if (ch >= 0x80 && ch < 0xA0) return;   // un control de C1: no ocupa
    int width = width_of(ch);
    if (width == 0) {
        put_mark(s, ch);
        return;
    }
    if (s->wrap_pending && s->autowrap) {
        row_of(s, s->cy)[s->cols - 1].attrs |= ATTR_WRAPPED;
        s->cx = 0;
        line_feed(s);
    }
    s->wrap_pending = false;
    if (s->cx + width > s->cols) {   // uno ancho en la última columna
        if (s->autowrap) {
            clear_cells(s, s->cy, s->cx, s->cols);
            row_of(s, s->cy)[s->cols - 1].attrs |= ATTR_WRAPPED;
            s->cx = 0;
            line_feed(s);
        } else {
            s->cx = s->cols - width;
        }
    }
    Cell *row = row_of(s, s->cy);
    cut_wide(row, s->cols, s->cx);
    cut_wide(row, s->cols, s->cx + width);
    row[s->cx] = (Cell){ .ch = ch, .fg = s->fg, .bg = s->bg, .attrs = s->attrs };
    if (width == 2) row[s->cx + 1] = (Cell){ .fg = s->fg, .bg = s->bg, .attrs = s->attrs | ATTR_TAIL };
    if (s->cx + width >= s->cols) {
        s->cx = s->cols - 1;
        s->wrap_pending = s->autowrap;
    } else {
        s->cx += width;
    }
}

static void reset_state(Session *s) {
    s->fg = s->bg = 0;
    s->attrs = 0;
    s->cx = s->cy = s->saved_cx = s->saved_cy = 0;
    s->top = 0;
    s->bottom = s->rows - 1;
    s->cursor_visible = true;
    s->autowrap = true;
    s->app_cursor = false;
    s->bracketed_paste = false;
    s->wrap_pending = false;
    s->cursor_shape = CURSOR_BLOCK;
    s->mouse_mode = 0;
    s->mouse_sgr = false;
    s->mouse_col = s->mouse_row = -1;
    s->sync = false;
}

static void set_alt_screen(Session *s, bool on, bool save_cursor) {
    if (on == s->alt_active) return;
    if (on) {
        if (save_cursor) {
            s->saved_cx = s->cx;
            s->saved_cy = s->cy;
        }
        s->screen = s->alt;
        s->alt_active = true;
        for (int y = 0; y < s->rows; y++) clear_cells(s, y, 0, s->cols);
    } else {
        s->screen = s->main;
        s->alt_active = false;
        if (save_cursor) {
            s->cx = s->saved_cx;
            s->cy = s->saved_cy;
            clamp_cursor(s);
        }
    }
}

// ---------------------------------------------------------------- secuencias

// Escribe lo pendiente que quepa, sin esperar. Si el programa no lee (o está
// parado porque nadie recoge lo que él escribe), el resto queda para el
// siguiente pump: esperar aquí colgaría la ventana.
static void flush(Session *s) {
    size_t sent = 0;
    while (sent < s->waiting_length) {
        ssize_t n = write(s->fd, s->waiting + sent, s->waiting_length - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += (size_t)n;
    }
    if (!sent) return;
    s->waiting_length -= sent;
    memmove(s->waiting, s->waiting + sent, s->waiting_length);
}

// ¿Caben `length` bytes más en lo pendiente? Hace el sitio.
static bool reserve(Session *s, size_t length) {
    if (length > MAX_WAITING - s->waiting_length) return false;
    size_t needed = s->waiting_length + length;
    if (needed <= s->waiting_capacity) return true;
    size_t capacity = s->waiting_capacity ? s->waiting_capacity : 256;
    while (capacity < needed) capacity *= 2;
    char *grown = realloc(s->waiting, capacity);
    if (!grown) return false;
    s->waiting = grown;
    s->waiting_capacity = capacity;
    return true;
}

// Manda al programa, detrás de lo que ya esperaba. O entra todo o nada (y lo dice).
static bool send(Session *s, const char *data, size_t length) {
    if (!s->alive || s->fd < 0 || s->moving >= 0 || s->moved) return false;
    if (!length) return true;
    if (!reserve(s, length)) {
        LOG_ERROR("terminal: the program is not reading; %zu bytes were not sent", length);
        return false;
    }
    memcpy(s->waiting + s->waiting_length, data, length);
    s->waiting_length += length;
    flush(s);
    return true;
}

static void reply(Session *s, const char *text) { (void)send(s, text, strlen(text)); }

// Los números de la secuencia. sub[i]: el i va detrás de «:», es un detalle del anterior (4:3, 38:2::R:G:B).
static int read_params(const Session *s, int *params, bool *sub) {
    int count = 0, value = 0;
    bool detail = false;
    for (int i = 0; i <= s->params_length && count < MAX_PARAMS; i++) {
        char c = i < s->params_length ? s->params[i] : ';';
        if (c >= '0' && c <= '9') {
            if (value < 100000) value = value * 10 + (c - '0');
        } else if (c == ';' || c == ':') {
            sub[count] = detail;
            params[count++] = value;
            value = 0;
            detail = c == ':';
        }
    }
    return count;
}

// El color extendido (38, 48 o 58) desde params[i], con «;» o con «:»: 5;N o 2;R;G;B. Avanza i hasta su final.
static uint32_t extended_color(const int *params, const bool *sub, int count, int *i) {
    int first = *i + 1, end = first;
    while (end < count && sub[end]) end++;
    bool details = end > first;
    if (!details) end = count;
    int kind = first < end ? params[first] : 0;
    int need = kind == 5 ? 1 : kind == 2 ? 3 : 0;
    int at = first + 1;
    if (details && kind == 2 && end - first >= 5) at++;   // 38:2:ESPACIO:R:G:B
    *i = details ? end - 1 : at + need - 1;
    if (!need || at + need > end) {
        if (!details) *i = count;   // incompleto: el resto no se entiende
        return 0;
    }
    if (kind == 5) return COLOR_INDEX | (uint32_t)(params[at] & 0xFF);
    return COLOR_RGB | ((uint32_t)params[at] & 0xFF) << 16 | ((uint32_t)params[at + 1] & 0xFF) << 8 |
           ((uint32_t)params[at + 2] & 0xFF);
}

static void set_attr(Session *s, uint8_t attr, bool on) {
    if (on) s->attrs |= attr;
    else s->attrs &= (uint8_t)~attr;
}

static void apply_sgr(Session *s, const int *params, const bool *sub, int count) {
    for (int i = 0; i < count; i++) {
        int n = params[i];
        if (sub[i]) continue;   // el detalle de uno que no lo usa
        switch (n) {
        case 0: s->fg = s->bg = 0; s->attrs = 0; break;
        case 1: set_attr(s, ATTR_BOLD, true); break;
        case 2: set_attr(s, ATTR_DIM, true); break;
        case 3: set_attr(s, ATTR_ITALIC, true); break;
        // 4:0 lo quita; 4:2, 4:3... son otras formas de subrayar.
        case 4: set_attr(s, ATTR_UNDERLINE, i + 1 >= count || !sub[i + 1] || params[i + 1] != 0); break;
        case 7: set_attr(s, ATTR_INVERSE, true); break;
        case 9: set_attr(s, ATTR_STRIKE, true); break;
        case 21: set_attr(s, ATTR_UNDERLINE, true); break;   // doble
        case 22: set_attr(s, ATTR_BOLD | ATTR_DIM, false); break;
        case 23: set_attr(s, ATTR_ITALIC, false); break;
        case 24: set_attr(s, ATTR_UNDERLINE, false); break;
        case 27: set_attr(s, ATTR_INVERSE, false); break;
        case 29: set_attr(s, ATTR_STRIKE, false); break;
        case 38: s->fg = extended_color(params, sub, count, &i); break;
        case 39: s->fg = 0; break;
        case 48: s->bg = extended_color(params, sub, count, &i); break;
        case 49: s->bg = 0; break;
        case 58: (void)extended_color(params, sub, count, &i); break;   // el color del subrayado: el de la letra
        default:
            if (n >= 30 && n <= 37) s->fg = COLOR_INDEX | (uint32_t)(n - 30);
            else if (n >= 40 && n <= 47) s->bg = COLOR_INDEX | (uint32_t)(n - 40);
            else if (n >= 90 && n <= 97) s->fg = COLOR_INDEX | (uint32_t)(n - 90 + 8);
            else if (n >= 100 && n <= 107) s->bg = COLOR_INDEX | (uint32_t)(n - 100 + 8);
            break;
        }
    }
}

static void set_mode(Session *s, int mode, bool on) {
    switch (mode) {
    case 1: s->app_cursor = on; break;
    case 7: s->autowrap = on; break;
    case 25: s->cursor_visible = on; break;
    case 47:
    case 1047: set_alt_screen(s, on, false); break;
    case 1049: set_alt_screen(s, on, true); break;
    case 1000:
    case 1002:
    case 1003:
        s->mouse_mode = on ? mode : 0;
        s->mouse_col = s->mouse_row = -1;
        break;
    case 1006: s->mouse_sgr = on; break;
    case 2004: s->bracketed_paste = on; break;
    case 2026: s->sync = on; break;
    default: break;
    }
}

// DECRQM: 1 si está puesto, 2 si no, 0 si no se conoce.
static int mode_state(const Session *s, int mode) {
    bool on;
    switch (mode) {
    case 1: on = s->app_cursor; break;
    case 7: on = s->autowrap; break;
    case 25: on = s->cursor_visible; break;
    case 47:
    case 1047:
    case 1049: on = s->alt_active; break;
    case 1000:
    case 1002:
    case 1003: on = s->mouse_mode == mode; break;
    case 1006: on = s->mouse_sgr; break;
    case 2004: on = s->bracketed_paste; break;
    case 2026: on = s->sync; break;
    default: return 0;
    }
    return on ? 1 : 2;
}

// Las que llevan un signo antes de la letra: CSI Ps SP q (la forma del cursor) y CSI ? Ps $ p (preguntar por un modo).
static void csi_intermediate(Session *s, char intermediate, char final) {
    int params[MAX_PARAMS];
    bool sub[MAX_PARAMS];
    (void)read_params(s, params, sub);
    bool private_mode = s->params_length > 0 && s->params[0] == '?';
    if (intermediate == ' ' && final == 'q') {
        int n = params[0];   // 0 a 2, bloque; 3 y 4, subrayado; 5 y 6, barra (el par parpadea o no: aquí nunca)
        if (n <= 6) s->cursor_shape = n <= 2 ? CURSOR_BLOCK : n <= 4 ? CURSOR_UNDERLINE : CURSOR_BAR;
    } else if (intermediate == '$' && final == 'p' && private_mode) {
        char answer[32];
        snprintf(answer, sizeof answer, "\x1b[?%d;%d$y", params[0], mode_state(s, params[0]));
        reply(s, answer);
    }
}

static void csi_dispatch(Session *s, char final) {
    char prefix = s->params_length > 0 && s->params[0] >= '<' ? s->params[0] : 0;   // < = > ?
    bool private_mode = prefix == '?';
    bool secondary = prefix == '>';
    // Con un prefijo son otras órdenes con la misma letra (CSI ? u no es CSI u): solo las que se conocen.
    if (prefix && !(private_mode && strchr("hlnJK", final)) && !(secondary && final == 'c')) return;
    int params[MAX_PARAMS];
    bool sub[MAX_PARAMS];
    int count = read_params(s, params, sub);
    int n = params[0] > 0 ? params[0] : 1;   // el número de veces (0 o nada es 1)
    switch (final) {
    case '@': {   // insertar n blancos
        Cell *row = row_of(s, s->cy);
        if (n > s->cols - s->cx) n = s->cols - s->cx;
        cut_wide(row, s->cols, s->cx);
        cut_wide(row, s->cols, s->cols - n);   // lo que se cae por la derecha
        memmove(row + s->cx + n, row + s->cx, (size_t)(s->cols - s->cx - n) * sizeof(Cell));
        clear_cells(s, s->cy, s->cx, s->cx + n);
        break;
    }
    case 'A': s->cy -= n; if (s->cy < s->top && s->cy + n >= s->top) s->cy = s->top; clamp_cursor(s); break;
    case 'B': s->cy += n; if (s->cy > s->bottom && s->cy - n <= s->bottom) s->cy = s->bottom; clamp_cursor(s); break;
    case 'C': s->cx += n; clamp_cursor(s); break;
    case 'D': s->cx -= n; clamp_cursor(s); break;
    case 'E': s->cy += n; s->cx = 0; clamp_cursor(s); break;
    case 'F': s->cy -= n; s->cx = 0; clamp_cursor(s); break;
    case 'G':
    case '`': s->cx = n - 1; clamp_cursor(s); break;
    case 'H':
    case 'f':
        s->cy = (count > 0 && params[0] > 0 ? params[0] : 1) - 1;
        s->cx = (count > 1 && params[1] > 0 ? params[1] : 1) - 1;
        clamp_cursor(s);
        break;
    case 'd': s->cy = n - 1; clamp_cursor(s); break;
    case 'J':
        if (params[0] == 0) {
            clear_cells(s, s->cy, s->cx, s->cols);
            for (int y = s->cy + 1; y < s->rows; y++) clear_cells(s, y, 0, s->cols);
        } else if (params[0] == 1) {
            for (int y = 0; y < s->cy; y++) clear_cells(s, y, 0, s->cols);
            clear_cells(s, s->cy, 0, s->cx + 1);
        } else {
            for (int y = 0; y < s->rows; y++) clear_cells(s, y, 0, s->cols);
            if (params[0] == 3) s->history_count = s->history_head = 0;
        }
        break;
    case 'K':
        if (params[0] == 0) clear_cells(s, s->cy, s->cx, s->cols);
        else if (params[0] == 1) clear_cells(s, s->cy, 0, s->cx + 1);
        else clear_cells(s, s->cy, 0, s->cols);
        break;
    case 'L': if (s->cy >= s->top && s->cy <= s->bottom) scroll_down(s, s->cy, s->bottom, n); s->cx = 0; break;
    case 'M':
        if (s->cy >= s->top && s->cy <= s->bottom) {
            // Quitar líneas no las manda al historial.
            bool alt = s->alt_active;
            s->alt_active = true;
            scroll_up(s, s->cy, s->bottom, n);
            s->alt_active = alt;
        }
        s->cx = 0;
        break;
    case 'P': {   // quitar n caracteres
        Cell *row = row_of(s, s->cy);
        if (n > s->cols - s->cx) n = s->cols - s->cx;
        cut_wide(row, s->cols, s->cx);
        cut_wide(row, s->cols, s->cx + n);
        memmove(row + s->cx, row + s->cx + n, (size_t)(s->cols - s->cx - n) * sizeof(Cell));
        clear_cells(s, s->cy, s->cols - n, s->cols);
        break;
    }
    case 'X': clear_cells(s, s->cy, s->cx, s->cx + n); break;
    case 'S': scroll_up(s, s->top, s->bottom, n); break;
    case 'T': scroll_down(s, s->top, s->bottom, n); break;
    case 'm': apply_sgr(s, params, sub, count); break;
    case 'r': {
        int top = (count > 0 && params[0] > 0 ? params[0] : 1) - 1;
        int bottom = (count > 1 && params[1] > 0 ? params[1] : s->rows) - 1;
        if (bottom >= s->rows) bottom = s->rows - 1;
        if (top < bottom) {
            s->top = top;
            s->bottom = bottom;
            s->cx = s->cy = 0;
            s->wrap_pending = false;
        }
        break;
    }
    case 's': s->saved_cx = s->cx; s->saved_cy = s->cy; break;
    case 'u': s->cx = s->saved_cx; s->cy = s->saved_cy; clamp_cursor(s); break;
    case 'h':
    case 'l':
        if (private_mode) {
            for (int i = 0; i < count; i++) set_mode(s, params[i], final == 'h');
        }
        break;
    case 'n':
        if (params[0] == 6) {
            char answer[32];
            snprintf(answer, sizeof answer, "\x1b[%d;%dR", s->cy + 1, s->cx + 1);
            reply(s, answer);
        } else if (params[0] == 5) {
            reply(s, "\x1b[0n");
        }
        break;
    case 'c':
        reply(s, secondary ? "\x1b[>0;0;0c" : "\x1b[?1;2c");
        break;
    default: break;
    }
}

static void osc_dispatch(Session *s) {
    s->osc[s->osc_length] = '\0';
    if ((s->osc[0] == '0' || s->osc[0] == '2') && s->osc[1] == ';') {
        snprintf(s->title, sizeof s->title, "%s", s->osc + 2);
    }
}

static void esc_dispatch(Session *s, char c) {
    s->state = GROUND;
    switch (c) {
    case '[': s->state = CSI; s->params_length = 0; s->params_overflow = false; s->intermediate = 0; break;
    case ']': s->state = OSC; s->osc_length = 0; s->string_escape = false; break;
    case 'P': case '_': case '^': case 'X': s->state = STRING; s->string_escape = false; break;
    case '(': case ')': case '*': case '+': s->state = CHARSET; break;
    case '7': s->saved_cx = s->cx; s->saved_cy = s->cy; break;
    case '8': s->cx = s->saved_cx; s->cy = s->saved_cy; clamp_cursor(s); break;
    case 'D': line_feed(s); break;
    case 'E': s->cx = 0; line_feed(s); break;
    case 'M': reverse_line_feed(s); break;
    case 'c':
        set_alt_screen(s, false, false);
        reset_state(s);
        for (int y = 0; y < s->rows; y++) clear_cells(s, y, 0, s->cols);
        break;
    default: break;   // = > y demás: no cambian lo que se ve
    }
}

static void control(Session *s, unsigned char c) {
    switch (c) {
    case '\r': s->cx = 0; s->wrap_pending = false; break;
    case '\n': case '\v': case '\f': line_feed(s); break;
    case '\b': if (s->cx > 0) s->cx--; s->wrap_pending = false; break;
    case '\t': {
        int next = (s->cx / 8 + 1) * 8;
        s->cx = next < s->cols ? next : s->cols - 1;
        s->wrap_pending = false;
        break;
    }
    case 0x1b: s->state = ESCAPE; break;
    default: break;   // campana y demás
    }
}

// Un código escrito con más bytes de los que necesita (podría ser un ESC), un sustituto o uno que no existe: U+FFFD.
static uint32_t valid_code(uint32_t code, uint32_t low) {
    return code < low || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF) ? 0xFFFD : code;
}

static void feed(Session *s, const unsigned char *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        unsigned char c = data[i];
        switch (s->state) {
        case ESCAPE:
            esc_dispatch(s, (char)c);
            continue;
        case CHARSET:
            s->state = GROUND;   // ESC ( B: el juego de caracteres no cambia nada aquí
            continue;
        case CSI:
            if (c >= 0x30 && c <= 0x3F) {
                if (s->params_length < (int)sizeof s->params - 1) s->params[s->params_length++] = (char)c;
                else s->params_overflow = true;
            } else if (c >= 0x20 && c <= 0x2F) {
                s->intermediate = (char)c;
            } else if (c >= 0x40 && c <= 0x7E) {
                s->state = GROUND;
                if (s->params_overflow) continue;
                if (s->intermediate) csi_intermediate(s, s->intermediate, (char)c);
                else csi_dispatch(s, (char)c);
            } else if (c == 0x1b) {
                s->state = ESCAPE;
            } else if (c < 0x20) {
                control(s, c);   // un control dentro de una secuencia se obedece
            }
            continue;
        case OSC:
        case STRING:
            if (s->string_escape) {
                s->string_escape = false;
                if (c == '\\') {
                    if (s->state == OSC) osc_dispatch(s);
                    s->state = GROUND;
                    continue;
                }
            }
            if (c == 0x07) {
                if (s->state == OSC) osc_dispatch(s);
                s->state = GROUND;
            } else if (c == 0x1b) {
                s->string_escape = true;
            } else if (s->state == OSC && s->osc_length < (int)sizeof s->osc - 1) {
                s->osc[s->osc_length++] = (char)c;
            }
            continue;
        default: break;
        }
        // Texto: UTF-8 a códigos.
        if (s->utf8_need > 0) {
            if ((c & 0xC0) == 0x80) {
                s->utf8 = s->utf8 << 6 | (c & 0x3F);
                if (--s->utf8_need == 0) put_char(s, valid_code(s->utf8, s->utf8_low));
                continue;
            }
            s->utf8_need = 0;
            put_char(s, 0xFFFD);
        }
        if (c < 0x20 || c == 0x7F) {
            control(s, c);
        } else if (c < 0x80) {
            put_char(s, c);
        } else if ((c & 0xE0) == 0xC0) {
            s->utf8 = c & 0x1F;
            s->utf8_low = 0x80;
            s->utf8_need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            s->utf8 = c & 0x0F;
            s->utf8_low = 0x800;
            s->utf8_need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            s->utf8 = c & 0x07;
            s->utf8_low = 0x10000;
            s->utf8_need = 3;
        } else {
            put_char(s, 0xFFFD);
        }
    }
    s->changed = true;
}

// ---------------------------------------------------------------- el proceso

// (pump) Lee lo que el programa escribió y le manda lo pendiente (sin esperar), y mira si terminó.
static void reap_given(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (given[i] && waitpid(given[i], NULL, WNOHANG) != 0) given[i] = 0;
    }
}

static void reap_later(pid_t pid) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (given[i]) continue;
        given[i] = pid;
        return;
    }
}

// ¿Contestó ya el proceso al que se dio? Un byte: la tiene. El tubo cerrado sin él: no llegó a abrirse, y sigue aquí.
static void check_moving(Session *s, int wait_ms) {
    if (s->moving < 0) return;
    struct pollfd p = { .fd = s->moving, .events = POLLIN };
    if (poll(&p, 1, wait_ms) <= 0) return;
    char byte;
    s->moved = read(s->moving, &byte, 1) == 1;
    close(s->moving);
    s->moving = -1;
    if (!s->moved) LOG_ERROR("terminal.move: the other program did not take the terminal; it stays here");
}

// ¿Terminó el programa? Del que llegó de otro proceso no se sabe con qué código (-1).
static bool program_ended(Session *s) {
    if (s->pid_fd >= 0) {
        struct pollfd p = { .fd = s->pid_fd, .events = POLLIN };
        s->exit_code = -1;
        return poll(&p, 1, 0) > 0;
    }
    int status;
    if (waitpid(s->pid, &status, WNOHANG) != s->pid) return false;
    s->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return true;
}

static void pump(Session *s) {
    reap_given();
    check_moving(s, 0);
    if (s->fd < 0 || s->moving >= 0 || s->moved) return;
    unsigned char buffer[16384];
    size_t total = 0;
    while (total < READ_LIMIT) {
        ssize_t n = read(s->fd, buffer, sizeof buffer);
        if (n > 0) {
            feed(s, buffer, (size_t)n);
            total += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;   // EAGAIN: no hay más; EIO o 0: el otro lado se cerró
    }
    if (s->alive) flush(s);
    if (s->alive) {
        if (program_ended(s)) {
            // Lo que quede por leer todavía se ve.
            for (;;) {
                ssize_t n = read(s->fd, buffer, sizeof buffer);
                if (n <= 0) break;
                feed(s, buffer, (size_t)n);
            }
            s->alive = false;
            s->sync = false;
            s->changed = true;
        }
    }
}

static bool allocate_screens(Session *s, int cols, int rows, int history) {
    size_t cells = (size_t)cols * (size_t)rows;
    s->main = calloc(cells, sizeof(Cell));
    s->alt = calloc(cells, sizeof(Cell));
    s->history = history > 0 ? calloc((size_t)history * (size_t)cols, sizeof(Cell)) : NULL;
    s->history_cap = s->history ? history : 0;
    return s->main && s->alt && (history == 0 || s->history);
}

static void session_free(Session *s) {
    if (!s) return;
    check_moving(s, 3000);
    if (s->moving >= 0) close(s->moving);
    if (s->fd >= 0) close(s->fd);
    if (s->moved) {
        if (s->pid_fd < 0) reap_later(s->pid);   // sigue, pero su padre es este proceso
    } else if (s->alive && s->pid_fd >= 0) {
        struct pollfd p = { .fd = s->pid_fd, .events = POLLIN };
        syscall(SYS_pidfd_send_signal, s->pid_fd, SIGHUP, NULL, 0);
        if (poll(&p, 1, 20) == 0) syscall(SYS_pidfd_send_signal, s->pid_fd, SIGKILL, NULL, 0);
    } else if (s->alive) {
        kill(s->pid, SIGHUP);
        int status;
        if (waitpid(s->pid, &status, WNOHANG) == 0) {
            usleep(20000);
            if (waitpid(s->pid, &status, WNOHANG) == 0) {
                kill(s->pid, SIGKILL);
                waitpid(s->pid, &status, 0);
            }
        }
    }
    free(s->main);
    free(s->alt);
    free(s->history);
    free(s->marks);
    free(s->waiting);
    if (s->pid_fd >= 0) close(s->pid_fd);
    free(s);
}

static bool start_process(Session *s, const char *command, const char *cwd) {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0) {
        LOG_ERROR("terminal.open: could not create a pseudo-terminal: %s", strerror(errno));
        if (master >= 0) close(master);
        return false;
    }
    char slave_name[128];
    if (ptsname_r(master, slave_name, sizeof slave_name) != 0) {
        LOG_ERROR("terminal.open: could not name the pseudo-terminal");
        close(master);
        return false;
    }
    struct winsize size = { .ws_row = (unsigned short)s->rows, .ws_col = (unsigned short)s->cols };
    ioctl(master, TIOCSWINSZ, &size);
    const char *shell = getenv("SHELL");
    if (!shell || !shell[0]) shell = "/bin/sh";

    pid_t pid = fork();
    if (pid < 0) {
        LOG_ERROR("terminal.open: could not start the program: %s", strerror(errno));
        close(master);
        return false;
    }
    if (pid == 0) {
        // El hijo: su propia sesión con la terminal como la de control.
        setsid();
        int slave = open(slave_name, O_RDWR);
        if (slave < 0) _exit(127);
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if (slave > 2) close(slave);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        unsetenv("COLUMNS");
        unsetenv("LINES");
        if (cwd && chdir(cwd) != 0) _exit(127);
        if (command) execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        else execl(shell, shell, (char *)NULL);
        _exit(127);
    }
    int flags = fcntl(master, F_GETFL);
    fcntl(master, F_SETFL, flags | O_NONBLOCK);
    s->fd = master;
    s->pid = pid;
    s->alive = true;
    return true;
}

// ---------------------------------------------------------------- sesiones

// El número entre low y high; `fallback` si no es un número.
static int number_in(KValue value, int fallback, int low, int high) {
    double number = kv_number_or(value, fallback);
    return number >= high ? high : number > low ? (int)number : low;
}

// La sesión del id (con el candado tomado), o NULL.
static Session *find(KValue id, const char *what) {
    int n = number_in(id, -1, -1, INT_MAX);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i] && sessions[i]->id == n) return sessions[i];
    }
    LOG_INFO("terminal.%s: no terminal with id %d", what, n);
    return NULL;
}

// Le da un id y un sitio en la tabla (con el candado tomado). false si no queda ninguno.
static bool keep(Session *s) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i]) continue;
        s->id = next_id++;
        sessions[i] = s;
        return true;
    }
    return false;
}

KFN_ARGS(terminal_open) {
    Args *a = argsNew(1);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_open) {
    return "Start a program in a terminal ({command, cols, rows, cwd, history}); gives the id or null";
}
KFN_FUN(terminal_open) {
    (void)self;
    if (!kfn_outside_daemon(ctx, "terminal.open")) return KV_NULL;
    KValue options = kfn_arg(args, 0);
    int cols = number_in(kfn_option(options, "cols"), 80, 2, MAX_COLS);
    int rows = number_in(kfn_option(options, "rows"), 24, 2, MAX_ROWS);
    int history = number_in(kfn_option(options, "history"), DEFAULT_HISTORY, 0, MAX_HISTORY);

    Session *s = calloc(1, sizeof *s);
    if (!s) return KV_NULL;
    s->fd = s->moving = s->pid_fd = -1;
    s->cols = cols;
    s->rows = rows;
    if (!allocate_screens(s, cols, rows, history)) {
        LOG_ERROR("terminal.open: out of memory");
        session_free(s);
        return KV_NULL;
    }
    s->screen = s->main;
    reset_state(s);
    if (!start_process(s, kfn_option_text(options, "command"), kfn_option_text(options, "cwd"))) {
        session_free(s);
        return KV_NULL;
    }
    pthread_mutex_lock(&lock);
    bool kept = keep(s);
    pthread_mutex_unlock(&lock);
    if (!kept) {
        LOG_ERROR("terminal.open: there are already %d terminals open", MAX_SESSIONS);
        session_free(s);
        return KV_NULL;
    }
    return kv_int(s->id);
}

KFN_ARGS(terminal_write) {
    Args *a = argsNew(2);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    argAdd(a, "text", ARG_STR, KV_NULL);
    return a;
}
KFN_DESC(terminal_write) { return "Send text to the program as if it were typed (bytes as they are)"; }
KFN_FUN(terminal_write) {
    (void)self;
    (void)ctx;
    KValue text = kfn_arg(args, 1);
    if (!dc_is_string(text)) return kv_bool(false);
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "write");
    bool ok = s && send(s, dc_string_chars(text), dc_string_len(text));
    pthread_mutex_unlock(&lock);
    return kv_bool(ok);
}

// Lo que manda una tecla con nombre (de SDL, como en el evento onkey), o NULL.
static const char *key_sequence(const Session *s, const char *key, bool shift, char *buffer, size_t size,
                                int modifier) {
    struct { const char *name; const char *normal; const char *application; char final; } arrows[] = {
        { "Up", "\x1b[A", "\x1bOA", 'A' },    { "Down", "\x1b[B", "\x1bOB", 'B' },
        { "Right", "\x1b[C", "\x1bOC", 'C' }, { "Left", "\x1b[D", "\x1bOD", 'D' },
        { "Home", "\x1b[H", "\x1bOH", 'H' },  { "End", "\x1b[F", "\x1bOF", 'F' },
    };
    for (size_t i = 0; i < sizeof arrows / sizeof arrows[0]; i++) {
        if (strcmp(key, arrows[i].name) != 0) continue;
        if (modifier > 1) {
            snprintf(buffer, size, "\x1b[1;%d%c", modifier, arrows[i].final);
            return buffer;
        }
        return s->app_cursor ? arrows[i].application : arrows[i].normal;
    }
    struct { const char *name; const char *sequence; } keys[] = {
        { "Return", "\r" }, { "Keypad Enter", "\r" }, { "Enter", "\r" },
        { "Backspace", "\x7f" }, { "Escape", "\x1b" }, { "Delete", "\x1b[3~" },
        { "Insert", "\x1b[2~" }, { "PageUp", "\x1b[5~" }, { "PageDown", "\x1b[6~" },
        { "F1", "\x1bOP" }, { "F2", "\x1bOQ" }, { "F3", "\x1bOR" }, { "F4", "\x1bOS" },
        { "F5", "\x1b[15~" }, { "F6", "\x1b[17~" }, { "F7", "\x1b[18~" }, { "F8", "\x1b[19~" },
        { "F9", "\x1b[20~" }, { "F10", "\x1b[21~" }, { "F11", "\x1b[23~" }, { "F12", "\x1b[24~" },
    };
    if (strcmp(key, "Tab") == 0) return shift ? "\x1b[Z" : "\t";
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if (strcmp(key, keys[i].name) == 0) return keys[i].sequence;
    }
    return NULL;
}

// Ctrl con una tecla: el carácter de control (Ctrl+C es 3), o -1.
static int control_char(const char *key) {
    if (strcmp(key, "Space") == 0) return 0;
    if (strlen(key) != 1) return -1;
    char c = key[0];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= '@' && c <= '_') return c - '@';   // A-Z, [ \ ] ^ _
    if (c == '?') return 0x7f;
    return -1;
}

KFN_ARGS(terminal_key) {
    Args *a = argsNew(2);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    argAdd(a, "key", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_key) {
    return "Send a key: the onkey event of Trama ({key, text, ctrl, shift, alt}) or a key name (\"Return\", \"Up\")";
}
KFN_FUN(terminal_key) {
    (void)self;
    (void)ctx;
    KValue event = kfn_arg(args, 1);
    const char *key = NULL, *text = NULL;
    bool ctrl = false, shift = false, alt = false;
    if (dc_is_string(event)) {
        key = dc_string_chars(event);
    } else if (dc_is_dict(event)) {
        key = kfn_option_text(event, "key");
        text = kfn_option_text(event, "text");
        ctrl = kv_is_true(dc_dict_get(event, "ctrl"));
        shift = kv_is_true(dc_dict_get(event, "shift"));
        alt = kv_is_true(dc_dict_get(event, "alt"));
    } else {
        return kv_bool(false);
    }
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "key");
    bool ok = s != NULL;
    if (ok && key && key[0]) {
        char buffer[32];
        int modifier = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);
        const char *sequence = key_sequence(s, key, shift, buffer, sizeof buffer, modifier);
        int control = ctrl ? control_char(key) : -1;
        if (sequence) {
            if (alt && sequence[0] != 0x1b) ok = send(s, "\x1b", 1);
            ok = ok && send(s, sequence, strlen(sequence));
            text = NULL;   // Tab y Enter también llegan como texto: ya se mandaron
        } else if (control >= 0) {
            char c = (char)control;
            if (alt) ok = send(s, "\x1b", 1);
            ok = ok && send(s, &c, 1);
            text = NULL;
        }
    }
    if (ok && s && text && text[0] && !ctrl) {
        if (alt) ok = send(s, "\x1b", 1);
        ok = ok && send(s, text, strlen(text));
    }
    pthread_mutex_unlock(&lock);
    return kv_bool(ok);
}

KFN_ARGS(terminal_paste) {
    Args *a = argsNew(2);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    argAdd(a, "text", ARG_STR, KV_NULL);
    return a;
}
KFN_DESC(terminal_paste) { return "Paste text (marked as pasted if the program asked for it)"; }
KFN_FUN(terminal_paste) {
    (void)self;
    (void)ctx;
    KValue text = kfn_arg(args, 1);
    if (!dc_is_string(text)) return kv_bool(false);
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "paste");
    bool ok = s != NULL;
    // Las marcas y el texto van juntos o no van: el sitio, antes de empezar.
    if (ok && s->bracketed_paste) ok = reserve(s, dc_string_len(text) + 12) && send(s, "\x1b[200~", 6);
    ok = ok && send(s, dc_string_chars(text), dc_string_len(text));
    if (ok && s->bracketed_paste) ok = send(s, "\x1b[201~", 6);
    pthread_mutex_unlock(&lock);
    return kv_bool(ok);
}

KFN_ARGS(terminal_mouse) {
    Args *a = argsNew(2);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    argAdd(a, "event", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_mouse) {
    return "Send the mouse ({type: \"down\", \"up\", \"move\" or \"wheel\", button, dy, col, row, shift, ctrl, alt}; "
           "col and row from 0); false if the program did not ask for it";
}
KFN_FUN(terminal_mouse) {
    (void)self;
    (void)ctx;
    KValue event = kfn_arg(args, 1);
    const char *type = dc_is_dict(event) ? kfn_option_text(event, "type") : NULL;
    if (!type) return kv_bool(false);
    const char *button = kfn_option_text(event, "button");
    // El número del botón; 3 es ninguno.
    int code = !button ? 3 : strcmp(button, "left") == 0 ? 0 : strcmp(button, "middle") == 0 ? 1 :
               strcmp(button, "right") == 0 ? 2 : 3;
    bool up = strcmp(type, "up") == 0, move = strcmp(type, "move") == 0, wheel = strcmp(type, "wheel") == 0;
    if (wheel) {
        double dy = kv_number_or(kfn_option(event, "dy"), 0);
        if (dy == 0) return kv_bool(false);
        code = dy > 0 ? 64 : 65;
    } else if (!move && (code == 3 || (!up && strcmp(type, "down") != 0))) {
        return kv_bool(false);
    }
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "mouse");
    bool ok = s && s->alive && s->mouse_mode;
    // Con ?1000 no hay movimientos; con ?1002, solo arrastrando.
    if (ok && move) ok = s->mouse_mode == 1003 || (s->mouse_mode == 1002 && code != 3);
    if (ok) {
        int col = number_in(kfn_option(event, "col"), 0, 0, s->cols - 1);
        int row = number_in(kfn_option(event, "row"), 0, 0, s->rows - 1);
        if (move) code += 32;
        if (kv_is_true(kfn_option(event, "shift"))) code += 4;
        if (kv_is_true(kfn_option(event, "alt"))) code += 8;
        if (kv_is_true(kfn_option(event, "ctrl"))) code += 16;
        char out[48];
        int length = 0;
        if (move && col == s->mouse_col && row == s->mouse_row) {
            ok = false;
        } else if (s->mouse_sgr) {
            length = snprintf(out, sizeof out, "\x1b[<%d;%d;%d%c", code, col + 1, row + 1, up ? 'm' : 'M');
        } else if (col > 222 || row > 222) {
            ok = false;   // en este formato no caben
        } else {
            if (up) code |= 3;   // no dice qué botón se soltó
            length = snprintf(out, sizeof out, "\x1b[M%c%c%c", 32 + code, 33 + col, 33 + row);
        }
        if (ok) {
            s->mouse_col = col;
            s->mouse_row = row;
            ok = send(s, out, (size_t)length);
        }
    }
    pthread_mutex_unlock(&lock);
    return kv_bool(ok);
}

// ---------------------------------------------------------------- la pantalla como texto

typedef struct {
    char *data;
    size_t length, capacity;
    bool failed;
} Buffer;

static void buffer_add(Buffer *b, const char *text, size_t length) {
    if (b->failed) return;
    if (b->length + length + 1 > b->capacity) {
        size_t capacity = b->capacity ? b->capacity * 2 : 4096;
        while (capacity < b->length + length + 1) capacity *= 2;
        char *grown = realloc(b->data, capacity);
        if (!grown) {
            b->failed = true;
            return;
        }
        b->data = grown;
        b->capacity = capacity;
    }
    memcpy(b->data + b->length, text, length);
    b->length += length;
}

static void add_utf8(Buffer *b, uint32_t ch) {
    char out[4];
    size_t n;
    if (ch == 0) ch = ' ';
    if (ch < 0x80) { out[0] = (char)ch; n = 1; }
    else if (ch < 0x800) { out[0] = (char)(0xC0 | ch >> 6); out[1] = (char)(0x80 | (ch & 0x3F)); n = 2; }
    else if (ch < 0x10000) {
        out[0] = (char)(0xE0 | ch >> 12); out[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
        out[2] = (char)(0x80 | (ch & 0x3F)); n = 3;
    } else {
        out[0] = (char)(0xF0 | ch >> 18); out[1] = (char)(0x80 | ((ch >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((ch >> 6) & 0x3F)); out[3] = (char)(0x80 | (ch & 0x3F)); n = 4;
    }
    buffer_add(b, out, n);
}

static int color_code(char *out, size_t size, uint32_t color, bool background) {
    int base = background ? 40 : 30;
    if (color & COLOR_INDEX) {
        unsigned n = color & 0xFF;
        if (n < 8) return snprintf(out, size, ";%u", base + n);
        if (n < 16) return snprintf(out, size, ";%u", base + 60 + n - 8);
        return snprintf(out, size, ";%d;5;%u", base + 8, n);
    }
    if (color & COLOR_RGB) {
        return snprintf(out, size, ";%d;2;%u;%u;%u", base + 8, (color >> 16) & 0xFF, (color >> 8) & 0xFF,
                        color & 0xFF);
    }
    return 0;
}

static void add_style(Buffer *b, uint32_t fg, uint32_t bg, uint8_t attrs) {
    char code[96] = "\x1b[0";
    size_t n = strlen(code);
    if (attrs & ATTR_BOLD) n += (size_t)snprintf(code + n, sizeof code - n, ";1");
    if (attrs & ATTR_DIM) n += (size_t)snprintf(code + n, sizeof code - n, ";2");
    if (attrs & ATTR_ITALIC) n += (size_t)snprintf(code + n, sizeof code - n, ";3");
    if (attrs & ATTR_UNDERLINE) n += (size_t)snprintf(code + n, sizeof code - n, ";4");
    if (attrs & ATTR_INVERSE) n += (size_t)snprintf(code + n, sizeof code - n, ";7");
    if (attrs & ATTR_STRIKE) n += (size_t)snprintf(code + n, sizeof code - n, ";9");
    n += (size_t)color_code(code + n, sizeof code - n, fg, false);
    n += (size_t)color_code(code + n, sizeof code - n, bg, true);
    snprintf(code + n, sizeof code - n, "m");
    buffer_add(b, code, strlen(code));
}

static bool plain_cell(const Cell *c) {
    return (c->ch == 0 || c->ch == ' ') && c->marks == 0 && c->bg == 0 &&
           !(c->attrs & (ATTR_INVERSE | ATTR_UNDERLINE | ATTR_STRIKE));
}

// La letra de una celda y sus combinados, en su orden.
static void add_letter(Buffer *b, const Session *s, const Cell *c) {
    add_utf8(b, c->ch);
    uint32_t codes[MAX_MARKS];
    int count = 0;
    for (uint16_t i = c->marks; i && count < MAX_MARKS; i = s->marks[i].before) codes[count++] = s->marks[i].ch;
    while (count > 0) add_utf8(b, codes[--count]);
}

// Una fila: los espacios del final sin fondo se quitan (salvo hasta el cursor). Un carácter ancho sale una vez, y el
// del cursor, entre ESC[?8801;Nh (N: `shape`) y ESC[?8801l: el 8801 es de Kintsugi, lo dibuja <text ansi> de Trama.
static void add_row(Buffer *b, const Session *s, const Cell *row, int cursor, int shape) {
    int last = s->cols - 1;
    while (last >= 0 && plain_cell(&row[last])) last--;
    if (cursor > 0 && (row[cursor].attrs & ATTR_TAIL)) cursor--;
    if (cursor > last) last = cursor;
    uint32_t fg = 0, bg = 0;
    uint8_t attrs = 0;
    for (int x = 0; x <= last; x++) {
        const Cell *c = &row[x];
        if (c->attrs & ATTR_TAIL) continue;
        uint8_t look = c->attrs & (uint8_t)~ATTR_WRAPPED;
        if (c->fg != fg || c->bg != bg || look != attrs) {
            add_style(b, c->fg, c->bg, look);
            fg = c->fg;
            bg = c->bg;
            attrs = look;
        }
        if (x == cursor) {
            char mark[16];
            buffer_add(b, mark, (size_t)snprintf(mark, sizeof mark, "\x1b[?8801;%dh", shape));
        }
        add_letter(b, s, c);
        if (x == cursor) buffer_add(b, "\x1b[?8801l", 8);
    }
    if (fg || bg || attrs) buffer_add(b, "\x1b[0m", 4);
}

KFN_ARGS(terminal_screen) {
    Args *a = argsNew(2);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_screen) {
    return "The screen as text with SGR styles, one line per row, and the cursor between ESC[?8801;Nh and ESC[?8801l "
           "({scroll: lines back, focused: false for a hollow cursor})";
}
KFN_FUN(terminal_screen) {
    (void)self;
    (void)ctx;
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "screen");
    if (!s) {
        pthread_mutex_unlock(&lock);
        return KV_NULL;
    }
    pump(s);
    KValue options = kfn_arg(args, 1);
    int scroll = s->alt_active ? 0 : number_in(kfn_option(options, "scroll"), 0, 0, s->history_count);
    int shape = kv_is_false(kfn_option(options, "focused")) ? CURSOR_HOLLOW : s->cursor_shape;
    Buffer b = { 0 };
    for (int y = 0; y < s->rows; y++) {
        int line = y - scroll;   // < 0: del historial
        const Cell *row;
        if (line < 0) {
            int index = (s->history_head + s->history_count + line) % s->history_cap;
            row = s->history + (size_t)index * (size_t)s->cols;
        } else {
            row = row_of(s, line);
        }
        bool cursor = scroll == 0 && s->cursor_visible && s->alive && line == s->cy;
        add_row(&b, s, row, cursor ? s->cx : -1, shape);
        if (y < s->rows - 1) buffer_add(&b, "\n", 1);
    }
    s->changed = false;
    s->held_since = 0;
    pthread_mutex_unlock(&lock);
    KValue result = b.failed ? KV_NULL : dc_string_new_len(b.data ? b.data : "", b.length);
    free(b.data);
    return result;
}

// ¿Hay algo nuevo que ver? A mitad de una actualización (?2026) todavía no, pero no más de SYNC_LIMIT: el programa
// puede no cerrarla, o empezar otra cada vez que se mira.
static bool something_new(Session *s) {
    if (!s->changed || !s->sync) return s->changed;
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    double now = (double)time.tv_sec + (double)time.tv_nsec / 1e9;
    if (s->held_since == 0) s->held_since = now;
    if (now - s->held_since < SYNC_LIMIT) return false;
    s->sync = false;
    return true;
}

KFN_ARGS(terminal_info) {
    Args *a = argsNew(1);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_info) {
    return "{alive, exit_code, title, cols, rows, cursor_row, cursor_col, history, fullscreen, mouse, moved, changed} of a terminal";
}
KFN_FUN(terminal_info) {
    (void)self;
    (void)ctx;
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "info");
    if (!s) {
        pthread_mutex_unlock(&lock);
        return KV_NULL;
    }
    pump(s);
    KValue info = dc_tree_new();
    dc_dict_put(info, "alive", kv_bool(s->alive));
    dc_dict_put(info, "exit_code", s->alive || s->exit_code < 0 ? KV_NULL : kv_int(s->exit_code));
    kfn_put(info, "title", dc_string_new(s->title));
    dc_dict_put(info, "cols", kv_int(s->cols));
    dc_dict_put(info, "rows", kv_int(s->rows));
    dc_dict_put(info, "cursor_row", kv_int(s->cy));
    dc_dict_put(info, "cursor_col", kv_int(s->cx));
    dc_dict_put(info, "history", kv_int(s->alt_active ? 0 : s->history_count));
    dc_dict_put(info, "fullscreen", kv_bool(s->alt_active));
    dc_dict_put(info, "mouse", kv_bool(s->alive && s->mouse_mode != 0));
    dc_dict_put(info, "moved", kv_bool(s->moved));
    dc_dict_put(info, "changed", kv_bool(something_new(s)));
    pthread_mutex_unlock(&lock);
    return info;
}

// Copia lo que cabe de una fila en otra de otro ancho. De un carácter ancho partido no queda nada.
static void copy_row(Cell *to, int cols, const Cell *from, int old_cols) {
    memcpy(to, from, (size_t)(cols < old_cols ? cols : old_cols) * sizeof(Cell));
    if (cols < old_cols && (from[cols].attrs & ATTR_TAIL)) to[cols - 1].ch = to[cols - 1].marks = 0;
}

// Copia lo que cabe de una pantalla en otra de otro tamaño.
static Cell *resized(const Cell *old, int old_cols, int old_rows, int cols, int rows, int shift) {
    Cell *cells = calloc((size_t)cols * (size_t)rows, sizeof(Cell));
    if (!cells) return NULL;
    for (int y = 0; y < rows; y++) {
        int from = y + shift;
        if (from < 0 || from >= old_rows) continue;
        copy_row(cells + (size_t)y * (size_t)cols, cols, old + (size_t)from * (size_t)old_cols, old_cols);
    }
    return cells;
}

// La pantalla principal y su historial, a otro ancho: las líneas que ocupaban varias filas se unen y se vuelven a
// partir, sin perder nada. Las filas nuevas salen por orden y se guardan las últimas (anillo).
typedef struct {
    Cell *rows;
    int64_t capacity, count;   // filas que caben y filas que han salido
    int cols, x;               // la celda siguiente de la última
} Flow;

static Cell *flow_row(const Flow *f, int64_t row) {
    return f->rows + (size_t)(row % f->capacity) * (size_t)f->cols;
}

static void flow_begin(Flow *f) {
    memset(flow_row(f, f->count++), 0, (size_t)f->cols * sizeof(Cell));
    f->x = 0;
}

static void flow_add(Flow *f, const Cell *cell, int width) {
    if (f->x + width > f->cols) {
        flow_row(f, f->count - 1)[f->cols - 1].attrs |= ATTR_WRAPPED;
        flow_begin(f);
    }
    Cell *to = flow_row(f, f->count - 1) + f->x;
    for (int i = 0; i < width; i++) {
        to[i] = cell[i];
        to[i].attrs &= (uint8_t)~ATTR_WRAPPED;
    }
    f->x += width;
}

// Cambia main y el historial; `cx`, `cy` y `pending`, el cursor de la principal. false sin memoria (y nada cambia).
static bool reflow(Session *s, int cols, int rows, int *cx, int *cy, bool *pending) {
    int used = s->rows;   // las filas de abajo sin nada no cuentan
    for (; used > *cy + 1; used--) {
        const Cell *row = s->main + (size_t)(used - 1) * (size_t)s->cols;
        int x = 0;
        while (x < s->cols && plain_cell(&row[x])) x++;
        if (x < s->cols) break;
    }
    Flow f = { .cols = cols,
               .capacity = (int64_t)s->history_cap + rows + (int64_t)s->rows * (s->cols / (cols - 1) + 2) };
    f.rows = calloc((size_t)f.capacity * (size_t)cols, sizeof(Cell));
    Cell *main = calloc((size_t)rows * (size_t)cols, sizeof(Cell));
    Cell *history = s->history_cap ? calloc((size_t)s->history_cap * (size_t)cols, sizeof(Cell)) : NULL;
    if (!f.rows || !main || (s->history_cap && !history)) {
        free(f.rows);
        free(main);
        free(history);
        return false;
    }
    int64_t top = 0, cursor = 0;   // la primera fila que se veía y la del cursor
    int cursor_x = 0;
    bool cursor_pending = false, joined = false;
    for (int i = 0; i < s->history_count + used; i++) {
        int y = i - s->history_count;
        const Cell *row = y >= 0 ? s->main + (size_t)y * (size_t)s->cols
            : s->history + (size_t)((s->history_head + i) % s->history_cap) * (size_t)s->cols;
        const Cell *last = &row[s->cols - 1];
        bool wrapped = last->attrs & ATTR_WRAPPED;
        int length = s->cols;
        if (wrapped) {
            if (last->ch == 0 && !(last->attrs & ATTR_TAIL)) length--;
        } else {
            while (length > 0 && plain_cell(&row[length - 1])) length--;
        }
        if (!joined) flow_begin(&f);
        // Un fondo de color hasta el final de la línea no se convierte en otra fila.
        while (!wrapped && length > 0 && f.x + length > cols && row[length - 1].ch == 0 &&
               !(row[length - 1].attrs & ATTR_TAIL)) length--;
        if (y == *cy && length < *cx + 1) length = *cx + 1;
        if (y == 0) top = f.count - 1;
        for (int x = 0; x < length;) {
            int width = x + 1 < s->cols && (row[x + 1].attrs & ATTR_TAIL) ? 2 : 1;
            flow_add(&f, &row[x], width);
            if (y == 0 && x == 0) top = f.count - 1;
            if (y == *cy && *cx >= x && *cx < x + width) {
                cursor = f.count - 1;
                cursor_x = f.x - width + (*cx - x);
                if (*pending) {   // detrás de la letra, no sobre ella
                    cursor_pending = f.x == cols;
                    cursor_x = cursor_pending ? cols - 1 : f.x;
                }
            }
            x += width;
        }
        joined = wrapped;
    }
    // Desde dónde se ve: lo de arriba sigue arriba si cabe; si la pantalla estaba llena, lo último abajo.
    int64_t start = top;
    if (f.count - start > rows || used == s->rows) start = f.count > rows ? f.count - rows : 0;
    if (start > cursor) start = cursor;
    if (cursor - start >= rows) start = cursor - rows + 1;
    for (int y = 0; y < rows && start + y < f.count; y++) {
        memcpy(main + (size_t)y * (size_t)cols, flow_row(&f, start + y), (size_t)cols * sizeof(Cell));
    }
    int64_t oldest = f.count > f.capacity ? f.count - f.capacity : 0;
    if (start - oldest > s->history_cap) oldest = start - s->history_cap;
    for (int64_t i = oldest; i < start; i++) {
        memcpy(history + (size_t)(i - oldest) * (size_t)cols, flow_row(&f, i), (size_t)cols * sizeof(Cell));
    }
    free(f.rows);
    free(s->main);
    free(s->history);
    s->main = main;
    s->history = history;
    s->history_head = 0;
    s->history_count = (int)(start - oldest);
    *cx = cursor_x;
    *cy = (int)(cursor - start);
    *pending = cursor_pending;
    return true;
}

KFN_ARGS(terminal_resize) {
    Args *a = argsNew(3);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    argAdd(a, "cols", ARG_NUM, KV_NULL);
    argAdd(a, "rows", ARG_NUM, KV_NULL);
    return a;
}
KFN_DESC(terminal_resize) { return "Change the size of the terminal (the program is told)"; }
KFN_FUN(terminal_resize) {
    (void)self;
    (void)ctx;
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "resize");
    if (!s) {
        pthread_mutex_unlock(&lock);
        return kv_bool(false);
    }
    int cols = number_in(kfn_arg(args, 1), s->cols, 2, MAX_COLS);
    int rows = number_in(kfn_arg(args, 2), s->rows, 2, MAX_ROWS);
    bool ok = true;
    check_moving(s, 0);
    if (s->moving >= 0 || s->moved) {
        ok = false;
    } else if (cols != s->cols || rows != s->rows) {
        pump(s);
        // La alternativa la vuelve a pintar su programa: se copia lo que cabe, con el cursor a la vista.
        int shift = s->alt_active && s->cy >= rows ? s->cy - rows + 1 : 0;
        Cell *alt = resized(s->alt, s->cols, s->rows, cols, rows, shift);
        bool pending = s->wrap_pending, no_pending = false;
        int saved_cx = s->saved_cx < s->cols ? s->saved_cx : s->cols - 1;
        int saved_cy = s->saved_cy < s->rows ? s->saved_cy : s->rows - 1;
        ok = alt && (s->alt_active ? reflow(s, cols, rows, &saved_cx, &saved_cy, &no_pending)
                                   : reflow(s, cols, rows, &s->cx, &s->cy, &pending));
        if (!ok) {
            free(alt);
        } else {
            if (s->alt_active) {
                s->saved_cx = saved_cx;
                s->saved_cy = saved_cy;
            }
            free(s->alt);
            s->alt = alt;
            s->screen = s->alt_active ? alt : s->main;
            s->cols = cols;
            s->rows = rows;
            s->cy -= shift;
            s->top = 0;
            s->bottom = rows - 1;
            clamp_cursor(s);
            if (!s->alt_active) s->wrap_pending = pending;
            struct winsize size = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
            ioctl(s->fd, TIOCSWINSZ, &size);
            s->changed = true;
        }
    }
    pthread_mutex_unlock(&lock);
    return kv_bool(ok);
}

KFN_ARGS(terminal_close) {
    Args *a = argsNew(1);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_close) { return "End the program of a terminal and free it"; }
KFN_FUN(terminal_close) {
    (void)self;
    (void)ctx;
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "close");
    for (int i = 0; s && i < MAX_SESSIONS; i++) {
        if (sessions[i] == s) sessions[i] = NULL;
    }
    pthread_mutex_unlock(&lock);
    session_free(s);
    return kv_bool(s != NULL);
}

// ---------------------------------------------------------------- a otro proceso
//
// terminal.move arranca otro programa y le da unas sesiones sin cortarlas: hereda abiertos el pseudo-terminal, lo que
// se ve y el historial (un archivo en memoria) y quién es el programa (pidfd). El entorno le dice cuáles:
//   KINTSUGI_TERMINAL_MOVE=tubo;memoria,terminal,pidfd;...    KINTSUGI_TERMINAL_NOTE=texto
// Cuando las tiene (terminal.adopt), escribe un byte en el tubo. Hasta entonces quien las dio las conserva.

#define MOVE_ENV "KINTSUGI_TERMINAL_MOVE"
#define NOTE_ENV "KINTSUGI_TERMINAL_NOTE"

typedef struct {
    char magic[8];
    uint32_t session_size, cell_size;   // las dos partes tienen que ser el mismo plugin
} MoveHeader;

static const MoveHeader move_header = { "kterm1", sizeof(Session), sizeof(Cell) };

static bool write_all(int fd, const void *data, size_t length) {
    const char *at = data;
    while (length > 0) {
        ssize_t n = write(fd, at, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        length -= (size_t)n;
    }
    return true;
}

static bool read_all(int fd, void *data, size_t length) {
    char *at = data;
    while (length > 0) {
        ssize_t n = read(fd, at, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        length -= (size_t)n;
    }
    return true;
}

// La sesión en un archivo de memoria, desde el principio. -1 si no se pudo.
static int session_save(const Session *s) {
    int fd = memfd_create("kintsugi-terminal", MFD_CLOEXEC);
    if (fd < 0) return -1;
    size_t row = (size_t)s->cols * sizeof(Cell), screen = row * (size_t)s->rows;
    bool ok = write_all(fd, &move_header, sizeof move_header) && write_all(fd, s, sizeof *s) &&
              write_all(fd, s->main, screen) && write_all(fd, s->alt, screen);
    for (int i = 0; ok && i < s->history_count; i++) {
        ok = write_all(fd, s->history + (size_t)((s->history_head + i) % s->history_cap) * (size_t)s->cols, row);
    }
    if (ok && s->mark_count) ok = write_all(fd, s->marks, (size_t)(s->mark_count + 1) * sizeof(Mark));
    if (ok && s->waiting_length) ok = write_all(fd, s->waiting, s->waiting_length);
    if (ok && lseek(fd, 0, SEEK_SET) == 0) return fd;
    close(fd);
    return -1;
}

// La sesión de ese archivo, todavía sin su terminal; NULL si no es de este plugin.
static Session *session_load(int fd) {
    MoveHeader header;
    Session *s = calloc(1, sizeof *s), from;
    if (!s) return NULL;
    s->fd = s->moving = s->pid_fd = -1;
    if (!read_all(fd, &header, sizeof header) || memcmp(&header, &move_header, sizeof header) != 0 ||
        !read_all(fd, &from, sizeof from) || from.cols < 2 || from.cols > MAX_COLS || from.rows < 2 ||
        from.rows > MAX_ROWS || from.history_cap < 0 || from.history_cap > MAX_HISTORY || from.history_count < 0 ||
        from.history_count > from.history_cap || from.mark_count < 0 || from.mark_count > UINT16_MAX ||
        from.waiting_length > MAX_WAITING) {
        session_free(s);
        return NULL;
    }
    *s = from;
    s->main = s->alt = s->history = NULL;
    s->marks = NULL;
    s->waiting = NULL;
    s->fd = s->moving = s->pid_fd = -1;
    s->alive = false;   // hasta que tenga su terminal: session_free no debe cerrar nada
    s->history_head = 0;
    s->mark_capacity = s->mark_count ? s->mark_count + 1 : 0;
    s->waiting_capacity = s->waiting_length;
    if (s->mark_capacity) s->marks = calloc((size_t)s->mark_capacity, sizeof(Mark));
    if (s->waiting_length) s->waiting = malloc(s->waiting_length);
    size_t row = (size_t)s->cols * sizeof(Cell), screen = row * (size_t)s->rows;
    if (!allocate_screens(s, s->cols, s->rows, from.history_cap) || (s->mark_capacity && !s->marks) ||
        (s->waiting_length && !s->waiting) || !read_all(fd, s->main, screen) || !read_all(fd, s->alt, screen) ||
        (s->history_count && !read_all(fd, s->history, row * (size_t)s->history_count)) ||
        (s->marks && !read_all(fd, s->marks, (size_t)s->mark_capacity * sizeof(Mark))) ||
        (s->waiting && !read_all(fd, s->waiting, s->waiting_length))) {
        session_free(s);
        return NULL;
    }
    s->screen = s->alt_active ? s->alt : s->main;
    s->changed = true;
    return s;
}

static void close_fd(int fd) {
    if (fd >= 0) close(fd);
}

// Arranca `argv` con esas sesiones (con el candado tomado). O van todas o ninguna.
static bool move_sessions(Session **moving, int count, char **argv, const char *note) {
    int memory[MAX_SESSIONS], program[MAX_SESSIONS], answer[MAX_SESSIONS], tube[2] = { -1, -1 };
    char list[MAX_SESSIONS * 40 + 16];
    for (int i = 0; i < count; i++) memory[i] = program[i] = answer[i] = -1;
    bool ok = pipe2(tube, O_CLOEXEC) == 0;
    size_t length = (size_t)snprintf(list, sizeof list, "%d", tube[1]);
    for (int i = 0; ok && i < count; i++) {
        Session *s = moving[i];
        memory[i] = session_save(s);
        program[i] = s->pid_fd >= 0 ? fcntl(s->pid_fd, F_DUPFD_CLOEXEC, 3) : (int)syscall(SYS_pidfd_open, s->pid, 0);
        answer[i] = fcntl(tube[0], F_DUPFD_CLOEXEC, 3);
        ok = memory[i] >= 0 && program[i] >= 0 && answer[i] >= 0;
        length += (size_t)snprintf(list + length, sizeof list - length, ";%d,%d,%d", memory[i], s->fd, program[i]);
    }
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        setsid();
        fcntl(tube[1], F_SETFD, 0);
        for (int i = 0; i < count; i++) {
            fcntl(memory[i], F_SETFD, 0);
            fcntl(moving[i]->fd, F_SETFD, 0);
            fcntl(program[i], F_SETFD, 0);
        }
        setenv(MOVE_ENV, list, 1);
        setenv(NOTE_ENV, note, 1);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (pid > 0) reap_later(pid);
    else LOG_ERROR("terminal.move: the program could not be started: %s", strerror(errno));
    for (int i = 0; i < count; i++) {
        close_fd(memory[i]);
        close_fd(program[i]);
        if (pid <= 0) {
            close_fd(answer[i]);
        } else {
            // Un byte para cada una: el tubo es el mismo.
            moving[i]->moving = answer[i];
        }
    }
    close_fd(tube[0]);
    close_fd(tube[1]);
    return pid > 0;
}

KFN_ARGS(terminal_move) {
    Args *a = argsNew(3);
    argAdd(a, "ids", ARG_ANY, KV_NULL);
    argAdd(a, "command", ARG_ANY, KV_NULL);
    argAdd(a, "note", ARG_STR, KV_NULL);
    return a;
}
KFN_DESC(terminal_move) {
    return "Start a program (a list of words) that takes these terminals with terminal.adopt(); they go on running. "
           "info().moved is true when it has them; if it never takes them, they stay here";
}
KFN_FUN(terminal_move) {
    (void)self;
    if (!kfn_outside_daemon(ctx, "terminal.move")) return kv_bool(false);
    KValue ids = kfn_arg(args, 0), command = kfn_arg(args, 1), note = kfn_arg(args, 2);
    uint32_t words = dc_is_array(command) ? dc_array_len(command) : 0;
    uint32_t count = dc_is_array(ids) ? dc_array_len(ids) : 0;
    bool ok = words > 0 && words < 256 && count > 0 && count <= MAX_SESSIONS;
    char *argv[257] = { 0 };
    for (uint32_t i = 0; ok && i < words; i++) {
        KValue word = dc_array_get(command, i);
        ok = dc_is_string(word) && strlen(dc_string_chars(word)) == dc_string_len(word);
        if (ok) argv[i] = (char *)dc_string_chars(word);
    }
    if (!ok) {
        LOG_ERROR("terminal.move: it needs a list of terminals and the command as a list of words");
        return kv_bool(false);
    }
    pthread_mutex_lock(&lock);
    Session *moving[MAX_SESSIONS];
    for (uint32_t i = 0; ok && i < count; i++) {
        moving[i] = find(dc_array_get(ids, i), "move");
        if (moving[i]) pump(moving[i]);
        ok = moving[i] && moving[i]->alive && moving[i]->moving < 0 && !moving[i]->moved;
        for (uint32_t j = 0; ok && j < i; j++) ok = moving[j] != moving[i];
    }
    ok = ok && move_sessions(moving, (int)count, argv, dc_is_string(note) ? dc_string_chars(note) : "");
    pthread_mutex_unlock(&lock);
    return kv_bool(ok);
}

KFN_ARGS(terminal_adopt) { return argsNew(0); }
KFN_DESC(terminal_adopt) {
    return "The terminals that terminal.move() gave to this program: {ids, note}, or null if there are none";
}
KFN_FUN(terminal_adopt) {
    (void)self;
    (void)args;
    const char *list = getenv(MOVE_ENV), *note = getenv(NOTE_ENV);
    if (!list || !kfn_outside_daemon(ctx, "terminal.adopt")) return KV_NULL;
    Session *taken[MAX_SESSIONS];
    int count = 0, tube = -1, used = 0;
    bool ok = sscanf(list, "%d%n", &tube, &used) == 1 && tube > 2;
    const char *at = list + used;
    while (ok && *at && count < MAX_SESSIONS) {
        int memory = -1, terminal = -1, program = -1;
        used = 0;
        ok = sscanf(at, ";%d,%d,%d%n", &memory, &terminal, &program, &used) == 3 && memory > 2 && terminal > 2 && program > 2;
        if (!ok) break;
        at += used;
        Session *s = session_load(memory);
        close(memory);
        ok = s != NULL && isatty(terminal);
        if (!ok) {
            session_free(s);
            break;
        }
        fcntl(terminal, F_SETFD, FD_CLOEXEC);
        fcntl(program, F_SETFD, FD_CLOEXEC);
        s->fd = terminal;
        s->pid_fd = program;
        s->alive = true;
        taken[count++] = s;
    }
    KValue result = KV_NULL;
    pthread_mutex_lock(&lock);
    int kept = 0;
    while (ok && kept < count && keep(taken[kept])) kept++;
    ok = ok && count > 0 && kept == count;
    char bytes[MAX_SESSIONS] = { 0 };
    ok = ok && write(tube, bytes, (size_t)count) == count;
    if (ok) {
        KValue ids = dc_array_new((size_t)count);
        for (int i = 0; i < count; i++) dc_array_push(ids, kv_int(taken[i]->id));
        result = dc_tree_new();
        kfn_put(result, "ids", ids);
        kfn_put(result, "note", dc_string_new(note ? note : ""));
    } else {
        // Siguen siendo de quien las dio: aquí se sueltan sin cerrar su programa.
        LOG_ERROR("terminal.adopt: the terminals could not be taken");
        for (int i = 0; i < MAX_SESSIONS; i++) {
            for (int j = 0; j < kept; j++) {
                if (sessions[i] == taken[j]) sessions[i] = NULL;
            }
        }
        for (int i = 0; i < count; i++) {
            taken[i]->alive = false;
            session_free(taken[i]);
        }
    }
    pthread_mutex_unlock(&lock);
    if (tube > 2) close(tube);
    unsetenv(MOVE_ENV);
    unsetenv(NOTE_ENV);
    return result;
}

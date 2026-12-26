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
//   terminal.screen(id, {scroll})  la pantalla: una línea por fila, colores
//                                  y fondos SGR y el cursor en inverso;
//                                  scroll = líneas hacia atrás en el historial
//   terminal.info(id)              {alive, exit_code, title, cols, rows,
//                                  cursor_row, cursor_col, history, changed}
//   terminal.resize(id, cols, rows)
//   terminal.close(id)             termina el programa y libera la sesión
//
// Todo el emulador vive aquí: un .so aparte que solo se carga con
// `!# import "terminal"` (no está en la VM ni en Trama). Lo que el programa
// escribe se lee sin esperar cada vez que se pide la pantalla o la info (un
// script lo hace en onframe). Entiende lo que usan shells, editores y
// programas a pantalla completa: movimientos del cursor, borrar, insertar y
// quitar líneas, región de desplazamiento, pantalla alternativa (1049),
// colores de 16, 256 y 24 bits, inverso, título (OSC 0/2), teclas del cursor
// en modo aplicación y respuestas a ESC[6n y ESC[c. Cada carácter ocupa una
// celda (los de doble ancho, como los CJK, no se alinean).
//
// No vale en el demonio: un script instalado podría ejecutar cualquier cosa
// con sus permisos.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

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
#define MAX_PARAMS 16
#define MAX_WAITING (16u << 20)  // lo más que puede estar pendiente de que el programa lo lea (16 MB)

// Un color: 0 el normal; COLOR_INDEX | n (0-255); COLOR_RGB | 0xRRGGBB.
#define COLOR_INDEX 0x1000000u
#define COLOR_RGB 0x2000000u

enum { ATTR_BOLD = 1, ATTR_INVERSE = 2, ATTR_UNDERLINE = 4 };

typedef struct {
    uint32_t ch;   // código Unicode; 0 es una celda vacía (un espacio)
    uint32_t fg, bg;
    uint8_t attrs;
} Cell;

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
    uint32_t utf8;
    int utf8_need;
    char title[256];
    bool changed;
    // Lo que el programa aún no ha leído: nadie espera a que lo haga (flush).
    char *waiting;
    size_t waiting_length, waiting_capacity;
} Session;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Session *sessions[MAX_SESSIONS];
static int next_id = 1;

// ---------------------------------------------------------------- pantalla

static Cell blank_cell(const Session *s) {
    return (Cell){ .ch = 0, .fg = 0, .bg = s->bg, .attrs = 0 };
}

static Cell *row_of(Session *s, int y) {
    return s->screen + (size_t)y * (size_t)s->cols;
}

static void clear_cells(Session *s, int y, int from, int to) {
    if (y < 0 || y >= s->rows) return;
    if (from < 0) from = 0;
    if (to > s->cols) to = s->cols;
    Cell blank = blank_cell(s);
    Cell *row = row_of(s, y);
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

static void put_char(Session *s, uint32_t ch) {
    if (s->wrap_pending && s->autowrap) {
        s->cx = 0;
        line_feed(s);
    }
    s->wrap_pending = false;
    row_of(s, s->cy)[s->cx] = (Cell){ .ch = ch, .fg = s->fg, .bg = s->bg, .attrs = s->attrs };
    if (s->cx == s->cols - 1) s->wrap_pending = s->autowrap;
    else s->cx++;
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
    if (!s->alive || s->fd < 0) return false;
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

static int read_params(const Session *s, int *params) {
    int count = 0, value = 0;
    bool any = false;
    for (int i = 0; i < s->params_length; i++) {
        char c = s->params[i];
        if (c >= '0' && c <= '9') {
            if (value < 100000) value = value * 10 + (c - '0');
            any = true;
        } else if (c == ';' || c == ':') {
            if (count < MAX_PARAMS) params[count++] = value;
            value = 0;
            any = true;
        }
    }
    if ((any || count == 0) && count < MAX_PARAMS) params[count++] = value;
    return count;
}

// El color extendido (38/48;5;N o 38/48;2;R;G;B) desde params[i]; avanza i.
static uint32_t extended_color(const int *params, int count, int *i) {
    if (*i + 2 < count && params[*i + 1] == 5) {
        uint32_t color = COLOR_INDEX | (uint32_t)(params[*i + 2] & 0xFF);
        *i += 2;
        return color;
    }
    if (*i + 4 < count && params[*i + 1] == 2) {
        uint32_t r = (uint32_t)params[*i + 2] & 0xFF, g = (uint32_t)params[*i + 3] & 0xFF,
                 b = (uint32_t)params[*i + 4] & 0xFF;
        *i += 4;
        return COLOR_RGB | r << 16 | g << 8 | b;
    }
    *i = count;
    return 0;
}

static void apply_sgr(Session *s, const int *params, int count) {
    for (int i = 0; i < count; i++) {
        int n = params[i];
        if (n == 0) {
            s->fg = s->bg = 0;
            s->attrs = 0;
        } else if (n == 1) s->attrs |= ATTR_BOLD;
        else if (n == 4) s->attrs |= ATTR_UNDERLINE;
        else if (n == 7) s->attrs |= ATTR_INVERSE;
        else if (n == 22) s->attrs &= (uint8_t)~ATTR_BOLD;
        else if (n == 24) s->attrs &= (uint8_t)~ATTR_UNDERLINE;
        else if (n == 27) s->attrs &= (uint8_t)~ATTR_INVERSE;
        else if (n >= 30 && n <= 37) s->fg = COLOR_INDEX | (uint32_t)(n - 30);
        else if (n == 38) s->fg = extended_color(params, count, &i);
        else if (n == 39) s->fg = 0;
        else if (n >= 40 && n <= 47) s->bg = COLOR_INDEX | (uint32_t)(n - 40);
        else if (n == 48) s->bg = extended_color(params, count, &i);
        else if (n == 49) s->bg = 0;
        else if (n >= 90 && n <= 97) s->fg = COLOR_INDEX | (uint32_t)(n - 90 + 8);
        else if (n >= 100 && n <= 107) s->bg = COLOR_INDEX | (uint32_t)(n - 100 + 8);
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
    case 2004: s->bracketed_paste = on; break;
    default: break;
    }
}

static void csi_dispatch(Session *s, char final) {
    bool private_mode = s->params_length > 0 && s->params[0] == '?';
    bool secondary = s->params_length > 0 && s->params[0] == '>';
    int params[MAX_PARAMS];
    int count = read_params(s, params);
    int n = params[0] > 0 ? params[0] : 1;   // el número de veces (0 o nada es 1)
    switch (final) {
    case '@': {   // insertar n blancos
        Cell *row = row_of(s, s->cy);
        if (n > s->cols - s->cx) n = s->cols - s->cx;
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
        memmove(row + s->cx, row + s->cx + n, (size_t)(s->cols - s->cx - n) * sizeof(Cell));
        clear_cells(s, s->cy, s->cols - n, s->cols);
        break;
    }
    case 'X': clear_cells(s, s->cy, s->cx, s->cx + n); break;
    case 'S': scroll_up(s, s->top, s->bottom, n); break;
    case 'T': scroll_down(s, s->top, s->bottom, n); break;
    case 'm': if (!private_mode && !secondary) apply_sgr(s, params, count); break;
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
                if (!s->params_overflow && !s->intermediate) csi_dispatch(s, (char)c);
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
                if (--s->utf8_need == 0) put_char(s, s->utf8);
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
            s->utf8_need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            s->utf8 = c & 0x0F;
            s->utf8_need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            s->utf8 = c & 0x07;
            s->utf8_need = 3;
        } else {
            put_char(s, 0xFFFD);
        }
    }
    s->changed = true;
}

// ---------------------------------------------------------------- el proceso

// Lee lo que el programa escribió y le manda lo pendiente (sin esperar), y mira si terminó.
static void pump(Session *s) {
    if (s->fd < 0) return;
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
        int status;
        pid_t done = waitpid(s->pid, &status, WNOHANG);
        if (done == s->pid) {
            // Lo que quede por leer todavía se ve.
            for (;;) {
                ssize_t n = read(s->fd, buffer, sizeof buffer);
                if (n <= 0) break;
                feed(s, buffer, (size_t)n);
            }
            s->alive = false;
            s->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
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
    if (s->fd >= 0) close(s->fd);
    if (s->alive) {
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
    free(s->waiting);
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

static bool allowed(KContext *ctx, const char *what) {
    KvmInfo info;
    kvm_info(kctx_vm(ctx), &info);
    if (!info.in_daemon) return true;
    LOG_ERROR("terminal.%s: terminal is not available to scripts installed in the daemon", what);
    return false;
}

static int number_or(KValue value, int fallback) {
    if (!kv_is_number(value)) return fallback;
    double number = kv_to_number(value);
    return number > 1e6 ? 1000000 : (number < -1e6 ? -1000000 : (int)number);
}

static int clamp_int(int value, int low, int high) {
    return value < low ? low : (value > high ? high : value);
}

// La sesión del id (con el candado tomado), o NULL.
static Session *find(KValue id, const char *what) {
    int n = number_or(id, -1);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i] && sessions[i]->id == n) return sessions[i];
    }
    LOG_INFO("terminal.%s: no terminal with id %d", what, n);
    return NULL;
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
    if (!allowed(ctx, "open")) return KV_NULL;
    KValue options = kfn_arg(args, 0);
    bool dict = dc_is_dict(options);
    KValue command_value = dict ? dc_dict_get(options, "command") : KV_NULL;
    KValue cwd_value = dict ? dc_dict_get(options, "cwd") : KV_NULL;
    int cols = clamp_int(number_or(dict ? dc_dict_get(options, "cols") : KV_NULL, 80), 2, MAX_COLS);
    int rows = clamp_int(number_or(dict ? dc_dict_get(options, "rows") : KV_NULL, 24), 2, MAX_ROWS);
    int history = clamp_int(number_or(dict ? dc_dict_get(options, "history") : KV_NULL, DEFAULT_HISTORY), 0,
                            MAX_HISTORY);

    Session *s = calloc(1, sizeof *s);
    if (!s) return KV_NULL;
    s->fd = -1;
    s->cols = cols;
    s->rows = rows;
    if (!allocate_screens(s, cols, rows, history)) {
        LOG_ERROR("terminal.open: out of memory");
        session_free(s);
        return KV_NULL;
    }
    s->screen = s->main;
    reset_state(s);
    const char *command = dc_is_string(command_value) ? dc_string_chars(command_value) : NULL;
    const char *cwd = dc_is_string(cwd_value) ? dc_string_chars(cwd_value) : NULL;
    if (!start_process(s, command, cwd)) {
        session_free(s);
        return KV_NULL;
    }
    pthread_mutex_lock(&lock);
    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS && slot < 0; i++) {
        if (!sessions[i]) slot = i;
    }
    if (slot >= 0) {
        s->id = next_id++;
        sessions[slot] = s;
    }
    pthread_mutex_unlock(&lock);
    if (slot < 0) {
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
        KValue v = dc_dict_get(event, "key");
        key = dc_is_string(v) ? dc_string_chars(v) : NULL;
        v = dc_dict_get(event, "text");
        text = dc_is_string(v) ? dc_string_chars(v) : NULL;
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
    if (attrs & ATTR_UNDERLINE) n += (size_t)snprintf(code + n, sizeof code - n, ";4");
    if (attrs & ATTR_INVERSE) n += (size_t)snprintf(code + n, sizeof code - n, ";7");
    n += (size_t)color_code(code + n, sizeof code - n, fg, false);
    n += (size_t)color_code(code + n, sizeof code - n, bg, true);
    snprintf(code + n, sizeof code - n, "m");
    buffer_add(b, code, strlen(code));
}

static bool plain_cell(const Cell *c) {
    return (c->ch == 0 || c->ch == ' ') && c->bg == 0 && !(c->attrs & (ATTR_INVERSE | ATTR_UNDERLINE));
}

// Una fila: los espacios del final sin fondo se quitan (salvo hasta el cursor).
static void add_row(Buffer *b, const Cell *row, int cols, int cursor) {
    int last = cols - 1;
    while (last >= 0 && plain_cell(&row[last])) last--;
    if (cursor > last) last = cursor;
    uint32_t fg = 0, bg = 0;
    uint8_t attrs = 0;
    for (int x = 0; x <= last && x < cols; x++) {
        Cell c = row[x];
        if (x == cursor) c.attrs ^= ATTR_INVERSE;
        if (c.fg != fg || c.bg != bg || c.attrs != attrs) {
            add_style(b, c.fg, c.bg, c.attrs);
            fg = c.fg;
            bg = c.bg;
            attrs = c.attrs;
        }
        add_utf8(b, c.ch);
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
    return "The screen as text with SGR colors, one line per row and the cursor in inverse ({scroll: lines back})";
}
KFN_FUN(terminal_screen) {
    (void)self;
    (void)ctx;
    KValue options = kfn_arg(args, 1);
    int scroll = dc_is_dict(options) ? number_or(dc_dict_get(options, "scroll"), 0) : 0;
    pthread_mutex_lock(&lock);
    Session *s = find(kfn_arg(args, 0), "screen");
    if (!s) {
        pthread_mutex_unlock(&lock);
        return KV_NULL;
    }
    pump(s);
    if (s->alt_active) scroll = 0;
    scroll = clamp_int(scroll, 0, s->history_count);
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
        add_row(&b, row, s->cols, cursor ? s->cx : -1);
        if (y < s->rows - 1) buffer_add(&b, "\n", 1);
    }
    s->changed = false;
    pthread_mutex_unlock(&lock);
    KValue result = b.failed ? KV_NULL : dc_string_new_len(b.data ? b.data : "", b.length);
    free(b.data);
    return result;
}

KFN_ARGS(terminal_info) {
    Args *a = argsNew(1);
    argAdd(a, "id", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(terminal_info) {
    return "{alive, exit_code, title, cols, rows, cursor_row, cursor_col, history, fullscreen, changed} of a terminal";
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
    dc_dict_put(info, "exit_code", s->alive ? KV_NULL : kv_int(s->exit_code));
    KValue title = dc_string_new(s->title);
    dc_dict_put(info, "title", title);
    dc_release(title);
    dc_dict_put(info, "cols", kv_int(s->cols));
    dc_dict_put(info, "rows", kv_int(s->rows));
    dc_dict_put(info, "cursor_row", kv_int(s->cy));
    dc_dict_put(info, "cursor_col", kv_int(s->cx));
    dc_dict_put(info, "history", kv_int(s->alt_active ? 0 : s->history_count));
    dc_dict_put(info, "fullscreen", kv_bool(s->alt_active));
    dc_dict_put(info, "changed", kv_bool(s->changed));
    pthread_mutex_unlock(&lock);
    return info;
}

// Copia lo que cabe de una pantalla en otra de otro tamaño.
static Cell *resized(const Cell *old, int old_cols, int old_rows, int cols, int rows, int shift) {
    Cell *cells = calloc((size_t)cols * (size_t)rows, sizeof(Cell));
    if (!cells) return NULL;
    for (int y = 0; y < rows; y++) {
        int from = y + shift;
        if (from < 0 || from >= old_rows) continue;
        memcpy(cells + (size_t)y * (size_t)cols, old + (size_t)from * (size_t)old_cols,
               (size_t)(cols < old_cols ? cols : old_cols) * sizeof(Cell));
    }
    return cells;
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
    int cols = clamp_int(number_or(kfn_arg(args, 1), s->cols), 2, MAX_COLS);
    int rows = clamp_int(number_or(kfn_arg(args, 2), s->rows), 2, MAX_ROWS);
    bool ok = true;
    if (cols != s->cols || rows != s->rows) {
        pump(s);
        // Si la pantalla se acorta, se quitan filas de arriba (el cursor se ve).
        int shift = s->cy >= rows ? s->cy - rows + 1 : 0;
        Cell *main = resized(s->main, s->cols, s->rows, cols, rows, s->alt_active ? 0 : shift);
        Cell *alt = resized(s->alt, s->cols, s->rows, cols, rows, s->alt_active ? shift : 0);
        Cell *history = s->history_cap ? calloc((size_t)s->history_cap * (size_t)cols, sizeof(Cell)) : NULL;
        if (!main || !alt || (s->history_cap && !history)) {
            free(main);
            free(alt);
            free(history);
            ok = false;
        } else {
            for (int i = 0; i < s->history_count; i++) {
                int index = (s->history_head + i) % s->history_cap;
                memcpy(history + (size_t)i * (size_t)cols, s->history + (size_t)index * (size_t)s->cols,
                       (size_t)(cols < s->cols ? cols : s->cols) * sizeof(Cell));
            }
            free(s->main);
            free(s->alt);
            free(s->history);
            s->main = main;
            s->alt = alt;
            s->history = history;
            s->history_head = 0;
            s->screen = s->alt_active ? alt : main;
            s->cols = cols;
            s->rows = rows;
            s->cy -= shift;
            s->top = 0;
            s->bottom = rows - 1;
            clamp_cursor(s);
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

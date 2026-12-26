// Plugin pick: los archivos que elige quien usa el programa.
//
//   !# import "pick"
//   var f = await pick.file({types: [".txt"]});       null si no elige ninguno
//   if (f) { console.log(f.name, f.size, await pick.text(f)); }
//   var all = await pick.files({title: "Photos"});    [] si no elige ninguno
//   await pick.base64(f, from, size)                  un trozo, para lo que no es texto
//   await pick.save("notes.txt", text)                pregunta dónde y lo guarda
//
// Son los del equipo de quien está delante: aquí, con el diálogo del
// escritorio; en el navegador (KintsugiWed) el mismo programa abre el suyo.
// Página: pick/README.md.
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "plugin_util.h"
#include "dialog.h"

KFN_PLUGIN_NAME("pick");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("Files chosen by whoever uses the program");

#define MAX_READ (64 * 1024 * 1024)

// ---------------------------------------------------------------------------
// Elegir
// ---------------------------------------------------------------------------

BEGIN_WAITER_CONTEXT(Pick)
    Dialog dialog;
    bool   many;
    bool   saving;
    char*  data;      // lo que se guarda
    size_t length;
END_WAITER_CONTEXT(Pick)

// {id, name, size}, o null si no es un archivo. id es de este plugin: aquí, la ruta.
static KValue file_value(const char* path) {
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) return KV_NULL;
    const char* slash = strrchr(path, '/');
    KValue file = dc_tree_new();
    plugin_put(file, "id", dc_string_new(path));
    plugin_put(file, "name", dc_string_new(slash ? slash + 1 : path));
    plugin_put(file, "size", kv_double((double)info.st_size));
    return file;
}

static bool write_all(const char* path, const char* data, size_t length) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, data + done, length - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    return close(fd) == 0 && done == length;
}

WAITER_CHECK(Pick) { return dialog_read(&ctx->dialog); }

WAITER_COMPLETE(Pick) {
    char* line = ctx->dialog.failed ? NULL : ctx->dialog.text;
    if (ctx->saving) {
        if (!line) return KV_FALSE;
        line[strcspn(line, "\n")] = '\0';
        if (!*line) return KV_FALSE;
        if (write_all(line, ctx->data, ctx->length)) return KV_TRUE;
        LOG_ERROR("pick.save: could not write %s: %s", line, strerror(errno));
        return KV_FALSE;
    }
    KValue files = ctx->many ? dc_array_new(4) : KV_NULL;
    while (line && *line) {
        char* end = strchr(line, '\n');
        if (end) *end = '\0';
        KValue file = *line ? file_value(line) : KV_NULL;
        if (!ctx->many) return file;
        if (!kv_is_null(file)) dc_array_push(files, file);
        dc_release(file);
        if (!end) break;
        line = end + 1;
    }
    return files;
}

WAITER_CLEANUP(Pick) {
    dialog_close(&ctx->dialog);
    free(ctx->data);
}

// ".png": lo que va al filtro no lleva espacios ni comodines.
static bool is_type(const char* text) {
    if (text[0] != '.' || !text[1] || strlen(text) > 16) return false;
    for (const char* p = text + 1; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("._-+", *p))) return false;
    }
    return true;
}

static bool read_types(KValue options, const char* function, DialogOptions* out) {
    KValue types = plugin_option(options, "types");
    if (kv_is_null(types)) return true;
    bool ok = dc_is_array(types) && dc_array_len(types) <= DIALOG_MAX_TYPES;
    for (uint32_t i = 0; ok && i < dc_array_len(types); i++) {
        KValue type = dc_array_get(types, i);
        ok = dc_is_string(type) && is_type(dc_string_chars(type));
        if (ok) out->types[out->type_count++] = dc_string_chars(type);
    }
    if (!ok) LOG_ERROR("%s: types must be a list of extensions ([\".png\", \".jpg\"])", function);
    return ok;
}

static KValue start(KContext* ctx, const char* function, const DialogOptions* dialog, const char* data, size_t length) {
    PickContext* pick = WAITER_NEW_CONTEXT(Pick);
    if (!pick) return KV_NULL;
    pick->dialog.fd = -1;
    pick->many = dialog->many;
    pick->saving = dialog->save_as != NULL;
    bool ok = true;
    if (data) {
        pick->data = malloc(length + 1);
        ok = pick->data != NULL;
        if (ok) memcpy(pick->data, data, length);
        pick->length = length;
    }
    if (ok && !dialog_open(&pick->dialog, dialog)) {
        LOG_ERROR("%s: there is no file dialog on this computer (install zenity or kdialog)", function);
        ok = false;
    }
    if (!ok) {
        Pick_cleanup_wrapper(pick);
        return KV_NULL;
    }
    WaiterSpec spec = WAITER_SPEC(Pick, pick, function);
    spec.vm = kctx_vm(ctx);
    spec.has_fd = true;
    spec.fd = pick->dialog.fd;
    return waiter_start_spec(&spec);
}

static KValue choose(KContext* ctx, const char* function, KValue options, bool many) {
    static const char* const NAMES[] = { "title", "types", NULL };
    DialogOptions dialog = { .title = many ? "Choose files" : "Choose a file", .many = many };
    if (!plugin_allowed(ctx, function) || !plugin_options(options, function, NAMES) ||
        !plugin_option_text(options, function, "title", &dialog.title) || !read_types(options, function, &dialog)) return KV_NULL;
    return start(ctx, function, &dialog, NULL, 0);
}

KFN_ARGS(pick_file) {
    Args* a = argsNew(1);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(pick_file) { return "Asks for a file ({title, types}) (await): {id, name, size}, or null"; }
KFN_FUN(pick_file) { (void)self; return choose(ctx, "pick.file", kfn_arg(args, 0), false); }

KFN_ARGS(pick_files) {
    Args* a = argsNew(1);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(pick_files) { return "Asks for several files ({title, types}) (await): a list, empty if none"; }
KFN_FUN(pick_files) { (void)self; return choose(ctx, "pick.files", kfn_arg(args, 0), true); }

KFN_ARGS(pick_save) {
    Args* a = argsNew(2);
    argAdd(a, "name", ARG_STR, KV_NULL);
    argAdd(a, "text", ARG_STR, KV_NULL);
    return a;
}
KFN_DESC(pick_save) { return "Asks where to save a text and writes it (await): true if it was saved"; }
KFN_FUN(pick_save) {
    (void)self;
    const char* name = kfn_text(args, 0);
    KValue text = kfn_arg(args, 1);
    if (!plugin_allowed(ctx, "pick.save")) return KV_FALSE;
    if (!name || !*name || strchr(name, '/') || strlen(name) > 255) {
        LOG_ERROR("pick.save: give a name for the file, without folders");
        return KV_FALSE;
    }
    if (!dc_is_string(text)) {
        LOG_ERROR("pick.save: give the text to save (for an object, to_json(object))");
        return KV_FALSE;
    }
    DialogOptions dialog = { .title = "Save as", .save_as = name };
    return start(ctx, "pick.save", &dialog, dc_string_chars(text), dc_string_len(text));
}

// ---------------------------------------------------------------------------
// Leer lo elegido
// ---------------------------------------------------------------------------

// Un trozo del archivo elegido en *out (con malloc), o false (y lo dice).
static bool read_part(KContext* ctx, KValue args, const char* function, double from, double size, char** out, size_t* length) {
    if (!plugin_allowed(ctx, function)) return false;
    KValue file = kfn_arg(args, 0), id = dc_is_dict(file) ? dc_dict_get(file, "id") : KV_NULL;
    if (!dc_is_string(id)) {
        LOG_ERROR("%s: give a file from pick.file or pick.files", function);
        return false;
    }
    const char* path = dc_string_chars(id);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        LOG_ERROR("%s: could not read %s", function, path);
        if (fd >= 0) close(fd);
        return false;
    }
    double left = (double)info.st_size - from;
    if (size < 0 || size > left) size = left > 0 ? left : 0;
    if (size > MAX_READ) {
        LOG_ERROR("%s: %s is too long (at most 64 MB at a time: pick.base64(file, from, size))", function, path);
        close(fd);
        return false;
    }
    size_t want = (size_t)size, done = 0;
    char* data = malloc(want + 1);
    while (data && done < want) {
        ssize_t n = pread(fd, data + done, want - done, (off_t)from + (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;   // se acortó mientras se leía
        done += (size_t)n;
    }
    close(fd);
    *out = data;
    *length = done;
    return data != NULL;
}

KFN_ARGS(pick_text) {
    Args* a = argsNew(1);
    argAdd(a, "file", ARG_ANY, KV_NULL);
    return a;
}
KFN_DESC(pick_text) { return "The text of a chosen file (await), or null"; }
KFN_FUN(pick_text) {
    (void)self;
    char* data = NULL;
    size_t length = 0;
    if (!read_part(ctx, args, "pick.text", 0, -1, &data, &length)) return KV_NULL;
    KValue text = dc_string_new_len(data, length);
    free(data);
    return text;
}

KFN_ARGS(pick_base64) {
    Args* a = argsNew(3);
    argAdd(a, "file", ARG_ANY, KV_NULL);
    argAdd(a, "from", ARG_NUM, KV_FALSE);
    argAdd(a, "size", ARG_NUM, KV_FALSE);
    return a;
}
KFN_DESC(pick_base64) { return "The bytes of a chosen file, or size of them after from, in base64 (await)"; }
KFN_FUN(pick_base64) {
    (void)self;
    static const char LETTERS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    KValue from = kfn_arg(args, 1), size = kfn_arg(args, 2);
    double start_at = kv_is_number(from) ? kv_to_number(from) : 0, count = kv_is_number(size) ? kv_to_number(size) : -1;
    if (!(start_at >= 0 && start_at < 9e15) || (kv_is_number(size) && !(count >= 0))) {
        LOG_ERROR("pick.base64: from and size must be 0 or more");
        return KV_NULL;
    }
    char* data = NULL;
    size_t length = 0;
    if (!read_part(ctx, args, "pick.base64", (double)(uint64_t)start_at, count, &data, &length)) return KV_NULL;
    char* out = malloc((length + 2) / 3 * 4 + 1);
    size_t at = 0;
    for (size_t i = 0; out && i < length; i += 3) {
        unsigned b = (unsigned)(unsigned char)data[i] << 16;
        if (i + 1 < length) b |= (unsigned)(unsigned char)data[i + 1] << 8;
        if (i + 2 < length) b |= (unsigned char)data[i + 2];
        out[at++] = LETTERS[b >> 18];
        out[at++] = LETTERS[b >> 12 & 63];
        out[at++] = i + 1 < length ? LETTERS[b >> 6 & 63] : '=';
        out[at++] = i + 2 < length ? LETTERS[b & 63] : '=';
    }
    KValue text = out ? dc_string_new_len(out, at) : KV_NULL;
    free(out);
    free(data);
    return text;
}

// Lo que repiten los plugins de este proyecto: quién puede usarlos, las
// opciones de una función y las rutas de los scripts.
#ifndef PLUGIN_UTIL_H
#define PLUGIN_UTIL_H

#include <limits.h>
#include <stdarg.h>
#include "kintsugi_sdk.h"

/** false (y lo dice) en un script instalado en el demonio: sus permisos no cubren esto. */
static inline bool plugin_allowed(KContext* ctx, const char* function) {
    KvmInfo info;
    kvm_info(kctx_vm(ctx), &info);
    if (!info.in_daemon) return true;
    LOG_ERROR("%s is not available to scripts installed in the daemon", function);
    return false;
}

typedef struct { const char* function; const char* const* names; bool ok; } PluginOptionCheck;

static inline bool plugin_option_known(const char* key, KValue value, void* data) {
    (void)value;
    PluginOptionCheck* check = data;
    for (const char* const* name = check->names; *name; name++) {
        if (strcmp(*name, key) == 0) return true;
    }
    char list[256] = "";
    for (const char* const* name = check->names; *name; name++) {
        size_t used = strlen(list);
        snprintf(list + used, sizeof list - used, "%s%s", used ? ", " : "", *name);
    }
    LOG_ERROR("%s: unknown option \"%s\" (there are: %s)", check->function, key, list);
    check->ok = false;
    return false;
}

/** ¿`options` es un objeto con solo claves de `names` (acaba en NULL)? null también vale. */
static inline bool plugin_options(KValue options, const char* function, const char* const* names) {
    if (kv_is_null(options)) return true;
    if (!dc_is_dict(options)) {
        LOG_ERROR("%s: the options must be an object", function);
        return false;
    }
    PluginOptionCheck check = { function, names, true };
    dc_dict_foreach(options, plugin_option_known, &check);
    return check.ok;
}

/** La opción (prestada), o null si no está. */
static inline KValue plugin_option(KValue options, const char* name) {
    return dc_is_dict(options) ? dc_dict_get(options, name) : KV_NULL;
}

/** La opción como texto en *out (prestado; no cambia si no está). false (y lo dice) si es otra cosa. */
static inline bool plugin_option_text(KValue options, const char* function, const char* name, const char** out) {
    KValue v = plugin_option(options, name);
    if (kv_is_null(v)) return true;
    if (dc_is_string(v) && strlen(dc_string_chars(v)) == dc_string_len(v)) {
        *out = dc_string_chars(v);
        return true;
    }
    LOG_ERROR("%s: %s must be a text", function, name);
    return false;
}

/** La opción como número entre low y high en *out (no cambia si no está). */
static inline bool plugin_option_number(KValue options, const char* function, const char* name,
                                        double low, double high, double* out) {
    KValue v = plugin_option(options, name);
    if (kv_is_null(v)) return true;
    double number = kv_is_number(v) ? kv_to_number(v) : low - 1;
    if (number >= low && number <= high) {
        *out = number;
        return true;
    }
    LOG_ERROR("%s: %s must be a number from %g to %g", function, name, low, high);
    return false;
}

static inline bool plugin_option_bool(KValue options, const char* function, const char* name, bool* out) {
    KValue v = plugin_option(options, name);
    if (kv_is_null(v)) return true;
    if (kv_is_bool(v)) {
        *out = kv_is_true(v);
        return true;
    }
    LOG_ERROR("%s: %s must be true or false", function, name);
    return false;
}

/** La ruta que se abre: las relativas, desde la carpeta del script. false si no cabe. */
static inline bool plugin_path(KContext* ctx, const char* path, char* out, size_t size) {
    const char* script = path[0] == '/' ? NULL : kvm_script_path(kctx_vm(ctx));
    const char* slash = script ? strrchr(script, '/') : NULL;
    int n = slash ? snprintf(out, size, "%.*s/%s", (int)(slash - script), script, path)
                  : snprintf(out, size, "%s", path);
    return n > 0 && (size_t)n < size;
}

/** Pone dict[key] = value y suelta la referencia de value. */
static inline void plugin_put(KValue dict, const char* key, KValue value) {
    dc_dict_put(dict, key, value);
    dc_release(value);
}

#endif // PLUGIN_UTIL_H

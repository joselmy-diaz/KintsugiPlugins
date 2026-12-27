// Lo que repiten los plugins de este proyecto: comprobar las opciones de una
// función y decir cuál está mal.
#ifndef PLUGIN_UTIL_H
#define PLUGIN_UTIL_H

#include "kintsugi_sdk.h"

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

/** La opción como texto en *out (prestado; no cambia si no está). false (y lo dice) si es otra cosa. */
static inline bool plugin_option_text(KValue options, const char* function, const char* name, const char** out) {
    KValue v = kfn_option(options, name);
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
    KValue v = kfn_option(options, name);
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
    KValue v = kfn_option(options, name);
    if (kv_is_null(v)) return true;
    if (kv_is_bool(v)) {
        *out = kv_is_true(v);
        return true;
    }
    LOG_ERROR("%s: %s must be true or false", function, name);
    return false;
}

#endif // PLUGIN_UTIL_H

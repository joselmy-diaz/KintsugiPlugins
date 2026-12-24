#include "values.h"

#include <inttypes.h>
#include <math.h>

// ---------------------------------------------------------------------------
// De D-Bus a Kintsugi
// ---------------------------------------------------------------------------

static KValue read_one(DBusMessageIter* it);

static KValue read_list(DBusMessageIter* it) {
    KValue list = dc_array_new(4);
    for (; dbus_message_iter_get_arg_type(it) != DBUS_TYPE_INVALID; dbus_message_iter_next(it)) {
        KValue v = read_one(it);
        dc_array_push(list, v);
        dc_release(v);
    }
    return list;
}

// La clave de un diccionario, que en Kintsugi siempre es un texto.
static const char* key_text(KValue key, char* out, size_t size) {
    if (dc_is_string(key)) return dc_string_chars(key);
    if (kv_is_bool(key)) return kv_is_true(key) ? "true" : "false";
    if (kv_is_int(key)) snprintf(out, size, "%" PRId64, kv_to_int64(key));
    else snprintf(out, size, "%.17g", kv_to_number(key));
    return out;
}

static KValue read_one(DBusMessageIter* it) {
    DBusMessageIter in;
    DBusBasicValue v;
    int type = dbus_message_iter_get_arg_type(it);
    switch (type) {
    case DBUS_TYPE_BYTE:    dbus_message_iter_get_basic(it, &v); return kv_int(v.byt);
    case DBUS_TYPE_BOOLEAN: dbus_message_iter_get_basic(it, &v); return kv_bool(v.bool_val);
    case DBUS_TYPE_INT16:   dbus_message_iter_get_basic(it, &v); return kv_int(v.i16);
    case DBUS_TYPE_UINT16:  dbus_message_iter_get_basic(it, &v); return kv_int(v.u16);
    case DBUS_TYPE_INT32:   dbus_message_iter_get_basic(it, &v); return kv_int(v.i32);
    case DBUS_TYPE_UINT32:  dbus_message_iter_get_basic(it, &v); return kv_int(v.u32);
    case DBUS_TYPE_INT64:   dbus_message_iter_get_basic(it, &v); return kv_int(v.i64);
    case DBUS_TYPE_UINT64:
        dbus_message_iter_get_basic(it, &v);
        return v.u64 <= INT64_MAX ? kv_int((int64_t)v.u64) : kv_double((double)v.u64);
    case DBUS_TYPE_DOUBLE:  dbus_message_iter_get_basic(it, &v); return kv_double(v.dbl);
    case DBUS_TYPE_STRING:
    case DBUS_TYPE_OBJECT_PATH:
    case DBUS_TYPE_SIGNATURE:
        dbus_message_iter_get_basic(it, &v);
        return dc_string_new(v.str);
    case DBUS_TYPE_VARIANT:
        dbus_message_iter_recurse(it, &in);
        return read_one(&in);
    case DBUS_TYPE_STRUCT:
        dbus_message_iter_recurse(it, &in);
        return read_list(&in);
    case DBUS_TYPE_ARRAY:
        if (dbus_message_iter_get_element_type(it) != DBUS_TYPE_DICT_ENTRY) {
            dbus_message_iter_recurse(it, &in);
            return read_list(&in);
        }
        KValue dict = dc_tree_new();
        for (dbus_message_iter_recurse(it, &in); dbus_message_iter_get_arg_type(&in) != DBUS_TYPE_INVALID;
             dbus_message_iter_next(&in)) {
            DBusMessageIter entry;
            dbus_message_iter_recurse(&in, &entry);
            KValue key = read_one(&entry);
            dbus_message_iter_next(&entry);
            KValue value = read_one(&entry);
            char text[40];
            dc_dict_put(dict, key_text(key, text, sizeof text), value);
            dc_release(key);
            dc_release(value);
        }
        return dict;
    default:   // un descriptor de archivo (h): no hay cómo usarlo en un script
        return KV_NULL;
    }
}

KValue values_read(DBusMessage* message) {
    DBusMessageIter it;
    if (!dbus_message_iter_init(message, &it)) return dc_array_new(1);
    return read_list(&it);
}

// ---------------------------------------------------------------------------
// De Kintsugi a D-Bus
// ---------------------------------------------------------------------------

typedef struct { char* error; size_t size; } Out;

// Más hondo no cabe en un mensaje (32 arrays y 32 structs), y un objeto que
// se contiene a sí mismo no debe seguir para siempre.
#define MAX_DEPTH 32

static bool no(Out* out, const char* what, const char* type) {
    snprintf(out->error, out->size, "%s for the type \"%s\"", what, type);
    return false;
}

static bool append(DBusMessageIter* it, DBusSignatureIter* type, KValue v, int depth, Out* out);

// libdbus no comprueba (o termina el programa) si un texto no vale: se mira antes.
static bool text_fits(int type, KValue v) {
    if (!dc_is_string(v)) return false;
    const char* s = dc_string_chars(v);
    if (strlen(s) != dc_string_len(v)) return false;
    if (type == DBUS_TYPE_OBJECT_PATH) return dbus_validate_path(s, NULL);
    if (type == DBUS_TYPE_SIGNATURE) return dbus_signature_validate(s, NULL);
    return dbus_validate_utf8(s, NULL);
}

static bool append_basic(DBusMessageIter* it, int type, KValue v, Out* out) {
    char name[2] = { (char)type, 0 };
    DBusBasicValue b;
    memset(&b, 0, sizeof b);
    switch (type) {
    case DBUS_TYPE_STRING: case DBUS_TYPE_OBJECT_PATH: case DBUS_TYPE_SIGNATURE:
        if (!text_fits(type, v)) return no(out, "not a valid text", name);
        b.str = (char*)dc_string_chars(v);
        break;
    case DBUS_TYPE_BOOLEAN:
        if (!kv_is_bool(v)) return no(out, "not true or false", name);
        b.bool_val = kv_is_true(v);
        break;
    case DBUS_TYPE_DOUBLE:
        if (!kv_is_number(v)) return no(out, "not a number", name);
        b.dbl = kv_to_number(v);
        break;
    default: {
        double low, high;
        switch (type) {
        case DBUS_TYPE_BYTE:   low = 0; high = UINT8_MAX; break;
        case DBUS_TYPE_INT16:  low = INT16_MIN; high = INT16_MAX; break;
        case DBUS_TYPE_UINT16: low = 0; high = UINT16_MAX; break;
        case DBUS_TYPE_INT32:  low = INT32_MIN; high = INT32_MAX; break;
        case DBUS_TYPE_UINT32: low = 0; high = UINT32_MAX; break;
        case DBUS_TYPE_INT64:  low = -9223372036854775808.0; high = 9223372036854774784.0; break;
        case DBUS_TYPE_UINT64: low = 0; high = 18446744073709549568.0; break;
        default: return no(out, "scripts cannot send a value", name);
        }
        double d = kv_is_number(v) ? kv_to_number(v) : NAN;
        bool whole = kv_is_int(v) || (d >= low && d <= high && d == floor(d));
        if (!whole || d < low || d > high) return no(out, "not a whole number that fits", name);
        int64_t i = kv_is_int(v) ? kv_to_int64(v) : (d <= 9223372036854774784.0 ? (int64_t)d : 0);
        switch (type) {
        case DBUS_TYPE_BYTE:   b.byt = (unsigned char)i; break;
        case DBUS_TYPE_INT16:  b.i16 = (dbus_int16_t)i; break;
        case DBUS_TYPE_UINT16: b.u16 = (dbus_uint16_t)i; break;
        case DBUS_TYPE_INT32:  b.i32 = (dbus_int32_t)i; break;
        case DBUS_TYPE_UINT32: b.u32 = (dbus_uint32_t)i; break;
        case DBUS_TYPE_INT64:  b.i64 = i; break;
        default:               b.u64 = d > 9223372036854774784.0 ? (dbus_uint64_t)d : (dbus_uint64_t)i; break;
        }
    }
    }
    return dbus_message_iter_append_basic(it, type, &b) || no(out, "out of memory", name);
}

typedef struct { DBusMessageIter* array; DBusSignatureIter key, value; int depth; Out* out; bool ok; } Entries;

static bool append_entry(const char* key, KValue value, void* data) {
    Entries* e = data;
    DBusMessageIter entry;
    int type = dbus_signature_iter_get_current_type(&e->key);
    if (!dbus_message_iter_open_container(e->array, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return e->ok = false;
    KValue text = dc_string_new(key), k = text;
    if (type == DBUS_TYPE_BOOLEAN) k = strcmp(key, "true") == 0 ? KV_TRUE : strcmp(key, "false") == 0 ? KV_FALSE : KV_NULL;
    else if (type != DBUS_TYPE_STRING && type != DBUS_TYPE_OBJECT_PATH && type != DBUS_TYPE_SIGNATURE) {   // un número
        char* end;
        double d = strtod(key, &end);
        k = *key && !*end ? kv_double(d) : KV_NULL;
    }
    DBusSignatureIter value_type = e->value;
    e->ok = append_basic(&entry, type, k, e->out) && append(&entry, &value_type, value, e->depth + 1, e->out);
    if (!kv_same(k, text)) dc_release(k);
    dc_release(text);
    if (e->ok) dbus_message_iter_close_container(e->array, &entry);
    else dbus_message_iter_abandon_container(e->array, &entry);
    return e->ok;
}

// El tipo de un valor sin firma, en `out` (al menos 5 bytes); NULL si no hay.
static const char* guess(KValue v, char* out) {
    const char* type = NULL;
    if (dc_is_string(v)) type = "s";
    else if (kv_is_bool(v)) type = "b";
    else if (kv_is_int(v)) type = kv_to_int64(v) >= INT32_MIN && kv_to_int64(v) <= INT32_MAX ? "i" : "x";
    else if (kv_is_number(v)) type = "d";
    else if (dc_is_dict(v)) type = "a{sv}";
    else if (dc_is_array(v)) {
        uint32_t n = dc_array_len(v), texts = 0, ints = 0;
        for (uint32_t i = 0; i < n; i++) {
            KValue e = dc_array_get(v, i);
            if (dc_is_string(e)) texts++;
            else if (kv_is_int(e) && kv_to_int64(e) >= INT32_MIN && kv_to_int64(e) <= INT32_MAX) ints++;
        }
        type = n && texts == n ? "as" : n && ints == n ? "ai" : "av";
    }
    return type ? strcpy(out, type) : NULL;
}

static bool append_variant(DBusMessageIter* it, KValue v, int depth, Out* out) {
    char guessed[8];
    const char* type = NULL;
    KValue chosen = dc_is_dict(v) && dc_dict_count(v) == 2 && dc_dict_has(v, "value") ? dc_dict_get(v, "type") : KV_NULL;
    if (dc_is_string(chosen)) {
        type = dc_string_chars(chosen);
        if (!dbus_signature_validate_single(type, NULL)) return no(out, "one valid type is needed", type);
        v = dc_dict_get(v, "value");
    } else {
        type = guess(v, guessed);
        if (!type) return no(out, "null or a function cannot be sent", "v");
    }
    DBusMessageIter in;
    DBusSignatureIter inner;
    dbus_signature_iter_init(&inner, type);
    if (!dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, type, &in)) return no(out, "out of memory", type);
    if (!append(&in, &inner, v, depth + 1, out)) {
        dbus_message_iter_abandon_container(it, &in);
        return false;
    }
    return dbus_message_iter_close_container(it, &in);
}

static bool append_array(DBusMessageIter* it, DBusSignatureIter* type, KValue v, int depth, Out* out) {
    DBusSignatureIter element;
    dbus_signature_iter_recurse(type, &element);
    int kind = dbus_signature_iter_get_current_type(&element);
    char* name = dbus_signature_iter_get_signature(&element);
    if (!name) return no(out, "out of memory", "a");
    DBusMessageIter in;
    bool ok = false;
    // Un texto también vale como lista de bytes (ay).
    bool bytes = kind == DBUS_TYPE_BYTE && dc_is_string(v);
    if (kind == DBUS_TYPE_DICT_ENTRY ? !dc_is_dict(v) : !bytes && !dc_is_array(v)) {
        no(out, kind == DBUS_TYPE_DICT_ENTRY ? "not an object" : "not a list", name);
    } else if (!dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, name, &in)) {
        no(out, "out of memory", name);
    } else {
        ok = true;
        if (kind == DBUS_TYPE_DICT_ENTRY) {
            Entries e = { .array = &in, .depth = depth, .out = out, .ok = true };
            dbus_signature_iter_recurse(&element, &e.key);
            e.value = e.key;
            dbus_signature_iter_next(&e.value);
            dc_dict_foreach(v, append_entry, &e);
            ok = e.ok;
        } else if (bytes) {
            const char* data = dc_string_chars(v);
            size_t length = dc_string_len(v);
            if (length > DBUS_MAXIMUM_ARRAY_LENGTH) ok = no(out, "too long", name);
            else ok = dbus_message_iter_append_fixed_array(&in, DBUS_TYPE_BYTE, &data, (int)length);
        } else {
            for (uint32_t i = 0; ok && i < dc_array_len(v); i++) {
                DBusSignatureIter each = element;
                ok = append(&in, &each, dc_array_get(v, i), depth + 1, out);
            }
        }
        if (ok) ok = dbus_message_iter_close_container(it, &in);
        else dbus_message_iter_abandon_container(it, &in);
    }
    dbus_free(name);
    return ok;
}

static bool append_struct(DBusMessageIter* it, DBusSignatureIter* type, KValue v, int depth, Out* out) {
    DBusSignatureIter field;
    DBusMessageIter in;
    dbus_signature_iter_recurse(type, &field);
    if (!dc_is_array(v)) return no(out, "not a list", "()");
    if (!dbus_message_iter_open_container(it, DBUS_TYPE_STRUCT, NULL, &in)) return no(out, "out of memory", "()");
    uint32_t i = 0;
    bool ok = true, more = true;
    for (; ok && more; i++, more = dbus_signature_iter_next(&field)) {
        ok = i < dc_array_len(v) ? append(&in, &field, dc_array_get(v, i), depth + 1, out)
                                 : no(out, "the list is too short", "()");
        if (!ok) break;
    }
    if (ok && i != dc_array_len(v)) ok = no(out, "the list is too long", "()");
    if (ok) return dbus_message_iter_close_container(it, &in);
    dbus_message_iter_abandon_container(it, &in);
    return false;
}

static bool append(DBusMessageIter* it, DBusSignatureIter* type, KValue v, int depth, Out* out) {
    if (depth > MAX_DEPTH) return no(out, "too deep", "v");
    int kind = dbus_signature_iter_get_current_type(type);
    if (kind == DBUS_TYPE_VARIANT) return append_variant(it, v, depth, out);
    if (kind == DBUS_TYPE_ARRAY) return append_array(it, type, v, depth, out);
    if (kind == DBUS_TYPE_STRUCT) return append_struct(it, type, v, depth, out);
    return append_basic(it, kind, v, out);
}

bool values_append(DBusMessage* message, KValue list, const char* signature, char* error, size_t size) {
    Out out = { error, size };
    uint32_t count = dc_is_array(list) ? dc_array_len(list) : 0;
    DBusMessageIter it;
    DBusSignatureIter type;
    error[0] = '\0';
    dbus_message_iter_init_append(message, &it);
    if (signature && !dbus_signature_validate(signature, NULL)) return no(&out, "not a valid signature", signature);
    if (signature && *signature) dbus_signature_iter_init(&type, signature);
    bool more = signature && *signature;
    for (uint32_t i = 0; i < count; i++) {
        char guessed[8], why[160];
        Out each = { why, sizeof why };
        KValue v = dc_array_get(list, i);
        bool ok;
        why[0] = '\0';
        if (signature) {
            if (!more) {
                snprintf(error, size, "there are more args than types in the signature \"%s\"", signature);
                return false;
            }
            ok = append(&it, &type, v, 0, &each);
            more = dbus_signature_iter_next(&type);
        } else {
            const char* found = guess(v, guessed);
            ok = found || no(&each, "null or a function cannot be sent", "v");
            if (ok) {
                dbus_signature_iter_init(&type, found);
                ok = append(&it, &type, v, 0, &each);
            }
        }
        if (!ok) {
            snprintf(error, size, "args[%u]: %s", i, why[0] ? why : "out of memory");
            return false;
        }
    }
    if (more) {
        snprintf(error, size, "there are fewer args than types in the signature \"%s\"", signature);
        return false;
    }
    return true;
}

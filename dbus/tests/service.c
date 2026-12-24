// Servicio de prueba org.kintsugi.Test en /test:
//   Echo(...)      devuelve los mismos argumentos
//   Types(...)     la firma con la que llegaron
//   Never()        no contesta
//   Emit(s, n)     emite n veces la señal Said(texto, i)
//   Many()         dos valores: "a", 2
//   Leave()        termina
//   Propiedades Name (s) y Level (u), con Get, GetAll y Set.
#include <dbus/dbus.h>
#include <stdio.h>
#include <string.h>

#define NAME "org.kintsugi.Test"
static char name[128] = "first";
static dbus_uint32_t level = 7;

static void put_variant(DBusMessageIter* it, const char* property) {
    DBusMessageIter v;
    const char* text = name;
    int is_name = strcmp(property, "Name") == 0;
    dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, is_name ? "s" : "u", &v);
    if (is_name) dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &text);
    else dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &level);
    dbus_message_iter_close_container(it, &v);
}

static void copy_all(DBusMessageIter* from, DBusMessageIter* to) {
    int type;
    for (; (type = dbus_message_iter_get_arg_type(from)) != DBUS_TYPE_INVALID; dbus_message_iter_next(from)) {
        if (dbus_type_is_basic(type)) {
            DBusBasicValue v;
            dbus_message_iter_get_basic(from, &v);
            dbus_message_iter_append_basic(to, type, &v);
            continue;
        }
        DBusMessageIter in, out;
        dbus_message_iter_recurse(from, &in);
        char* inner = type == DBUS_TYPE_ARRAY || type == DBUS_TYPE_VARIANT ? dbus_message_iter_get_signature(&in) : NULL;
        dbus_message_iter_open_container(to, type, inner, &out);
        copy_all(&in, &out);
        dbus_message_iter_close_container(to, &out);
        dbus_free(inner);
    }
}

int main(void) {
    DBusConnection* c = dbus_bus_get(DBUS_BUS_SESSION, NULL);
    if (!c || dbus_bus_request_name(c, NAME, 0, NULL) != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) return 1;
    while (dbus_connection_read_write(c, -1)) {
        DBusMessage* m;
        while ((m = dbus_connection_pop_message(c))) {
            const char* member = dbus_message_get_member(m);
            DBusMessage* r = NULL;
            int leave = 0;
            if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_METHOD_CALL) {
                DBusMessageIter it;
                r = dbus_message_new_method_return(m);
                if (strcmp(member, "Echo") == 0) {
                    DBusMessageIter from;
                    dbus_message_iter_init_append(r, &it);
                    if (dbus_message_iter_init(m, &from)) copy_all(&from, &it);
                } else if (strcmp(member, "Types") == 0) {
                    const char* s = dbus_message_get_signature(m);
                    dbus_message_append_args(r, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID);
                } else if (strcmp(member, "Never") == 0) {
                    dbus_message_unref(r);
                    r = NULL;
                } else if (strcmp(member, "Many") == 0) {
                    const char* s = "a";
                    dbus_int32_t two = 2;
                    dbus_message_append_args(r, DBUS_TYPE_STRING, &s, DBUS_TYPE_INT32, &two, DBUS_TYPE_INVALID);
                } else if (strcmp(member, "Emit") == 0) {
                    const char* s;
                    dbus_int32_t n;
                    if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &s, DBUS_TYPE_INT32, &n, DBUS_TYPE_INVALID)) {
                        for (dbus_int32_t i = 0; i < n; i++) {
                            DBusMessage* sig = dbus_message_new_signal("/test", NAME, "Said");
                            dbus_message_append_args(sig, DBUS_TYPE_STRING, &s, DBUS_TYPE_INT32, &i, DBUS_TYPE_INVALID);
                            dbus_connection_send(c, sig, NULL);
                            dbus_message_unref(sig);
                        }
                    }
                } else if (strcmp(member, "Get") == 0) {
                    const char *i, *p;
                    dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &i, DBUS_TYPE_STRING, &p, DBUS_TYPE_INVALID);
                    dbus_message_iter_init_append(r, &it);
                    put_variant(&it, p);
                } else if (strcmp(member, "GetAll") == 0) {
                    DBusMessageIter list, entry;
                    const char* names[] = { "Name", "Level" };
                    dbus_message_iter_init_append(r, &it);
                    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &list);
                    for (int k = 0; k < 2; k++) {
                        dbus_message_iter_open_container(&list, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
                        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &names[k]);
                        put_variant(&entry, names[k]);
                        dbus_message_iter_close_container(&list, &entry);
                    }
                    dbus_message_iter_close_container(&it, &list);
                } else if (strcmp(member, "Set") == 0) {
                    DBusMessageIter v;
                    const char* p;
                    dbus_message_iter_init(m, &it);
                    dbus_message_iter_next(&it);
                    dbus_message_iter_get_basic(&it, &p);
                    dbus_message_iter_next(&it);
                    dbus_message_iter_recurse(&it, &v);
                    int type = dbus_message_iter_get_arg_type(&v);
                    if (strcmp(p, "Name") == 0 && type == DBUS_TYPE_STRING) {
                        const char* s;
                        dbus_message_iter_get_basic(&v, &s);
                        snprintf(name, sizeof name, "%s", s);
                    } else if (strcmp(p, "Level") == 0 && type == DBUS_TYPE_UINT32) {
                        dbus_message_iter_get_basic(&v, &level);
                    } else {
                        dbus_message_unref(r);
                        r = dbus_message_new_error(m, "org.kintsugi.Test.BadType", "wrong type");
                    }
                } else if (strcmp(member, "Leave") == 0) {
                    leave = 1;
                } else {
                    dbus_message_unref(r);
                    r = dbus_message_new_error(m, DBUS_ERROR_UNKNOWN_METHOD, "no such method");
                }
            }
            if (r) {
                dbus_connection_send(c, r, NULL);
                dbus_connection_flush(c);
                dbus_message_unref(r);
            }
            dbus_message_unref(m);
            if (leave) return 0;
        }
    }
    return 0;
}

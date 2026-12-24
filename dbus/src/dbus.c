// Plugin dbus: hablar con los servicios del sistema y del escritorio (red,
// Bluetooth, batería, notificaciones...).
//
//   !# import "dbus"
//   var r = await dbus.get({bus: "system", service: "org.freedesktop.UPower",
//       path: "/org/freedesktop/UPower/devices/DisplayDevice",
//       interface: "org.freedesktop.UPower.Device", property: "Percentage"});
//   if (r.ok) { console.log(r.value); }
//
//   await dbus.call({bus, service, path, interface, method, args, signature, timeout, interactive})
//   await dbus.get({..., property})          sin property: todas, en un objeto
//   await dbus.set({..., property, value, type})
//   await dbus.notify(title, body, {icon, timeout, urgency, replaces, app})
//       {ok, value, error, error_name}; null es solo para una llamada mal escrita
//
//   var id = await dbus.listen({bus, service, path, interface, signal});   // null si no se pudo
//   var s = await dbus.next(id, {timeout});     {path, interface, signal, sender, args}, o null
//   dbus.signals(id)                            las que hay ya, sin esperar
//   dbus.close(id)
//
// bus es "session" (por defecto) o "system". Página: dbus/README.md.
#include <pthread.h>
#include "bus.h"
#include "plugin_util.h"
#include "values.h"

KFN_PLUGIN_NAME("dbus");
KFN_PLUGIN_VERSION("1.0.0");
KFN_PLUGIN_DESC("D-Bus: call the services of the system and the desktop, and hear their signals");

#define DEFAULT_TIMEOUT 25.0
#define MAX_TIMEOUT     86400.0
#define PROPERTIES      "org.freedesktop.DBus.Properties"

// ---------------------------------------------------------------------------
// Llamadas
// ---------------------------------------------------------------------------

BEGIN_WAITER_CONTEXT(Dbus)
    Call* call;
END_WAITER_CONTEXT(Dbus)

WAITER_CHECK(Dbus) { return atomic_load(&ctx->call->done); }

WAITER_COMPLETE(Dbus) {
    DBusMessage* reply = ctx->call->reply;
    bool ok = reply && dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN;
    KValue r = dc_tree_new();
    dc_dict_put(r, "ok", kv_bool(ok));
    if (ok) {
        // Un solo valor va tal cual; varios, en una lista.
        KValue values = values_read(reply);
        uint32_t n = dc_array_len(values);
        dc_dict_put(r, "value", n == 0 ? KV_NULL : n == 1 ? dc_array_get(values, 0) : values);
        dc_release(values);
        dc_dict_put(r, "error", KV_NULL);
        dc_dict_put(r, "error_name", KV_NULL);
        return r;
    }
    dc_dict_put(r, "value", KV_NULL);
    const char* name = reply ? dbus_message_get_error_name(reply) : NULL;
    const char* text = NULL;
    if (reply) dbus_message_get_args(reply, NULL, DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID);
    else text = ctx->call->error;
    plugin_put(r, "error", dc_string_new(text && *text ? text : name ? name : "unknown error"));
    plugin_put(r, "error_name", name ? dc_string_new(name) : KV_NULL);
    return r;
}

WAITER_CLEANUP(Dbus) {
    call_cancel(ctx->call);   // nada si ya terminó
    call_release(ctx->call);
}

// Se queda con la referencia de `message`.
static KValue send_message(KContext* ctx, const char* function, DBusBusType bus, DBusMessage* message, double timeout) {
    DbusContext* waiting = WAITER_NEW_CONTEXT(Dbus);
    if (!waiting) {
        dbus_message_unref(message);
        return KV_NULL;
    }
    waiting->call = call_start(bus, message, timeout);
    if (!waiting->call) {
        LOG_ERROR("%s: could not start D-Bus", function);
        free(waiting);
        return KV_NULL;
    }
    WaiterSpec spec = WAITER_SPEC(Dbus, waiting, "dbus");
    spec.vm = kctx_vm(ctx);
    spec.wake_check = true;
    spec.max_poll_ms = 1000;
    return waiter_start_spec(&spec);
}

// A quién se llama. Los textos son prestados (de las opciones).
typedef struct {
    DBusBusType bus;
    const char *service, *path, *interface;
    double timeout;
    bool interactive;
} Target;

static bool read_bus(KValue options, const char* function, DBusBusType* bus) {
    const char* name = "session";
    if (!plugin_option_text(options, function, "bus", &name)) return false;
    *bus = strcmp(name, "system") == 0 ? DBUS_BUS_SYSTEM : DBUS_BUS_SESSION;
    if (*bus == DBUS_BUS_SYSTEM || strcmp(name, "session") == 0) return true;
    LOG_ERROR("%s: bus must be \"session\" or \"system\"", function);
    return false;
}

// Un nombre que falta o no vale terminaría el programa dentro de libdbus.
static bool valid(const char* function, const char* what, const char* text, dbus_bool_t (*check)(const char*, DBusError*)) {
    if (text && check(text, NULL)) return true;
    if (text) LOG_ERROR("%s: \"%s\" is not a valid %s", function, text, what);
    else LOG_ERROR("%s: %s is missing", function, what);
    return false;
}

static bool read_target(KContext* ctx, KValue options, const char* function, const char* const* names, Target* t) {
    *t = (Target){ .timeout = DEFAULT_TIMEOUT };
    if (!plugin_allowed(ctx, function)) return false;
    if (!dc_is_dict(options)) {
        LOG_ERROR("%s: give an object ({service, path, interface...})", function);
        return false;
    }
    return plugin_options(options, function, names) && read_bus(options, function, &t->bus) &&
           plugin_option_text(options, function, "service", &t->service) &&
           plugin_option_text(options, function, "path", &t->path) &&
           plugin_option_text(options, function, "interface", &t->interface) &&
           plugin_option_number(options, function, "timeout", 0, MAX_TIMEOUT, &t->timeout) &&
           plugin_option_bool(options, function, "interactive", &t->interactive) &&
           valid(function, "service", t->service, dbus_validate_bus_name) &&
           valid(function, "path", t->path, dbus_validate_path) &&
           valid(function, "interface", t->interface, dbus_validate_interface);
}

static DBusMessage* new_message(const Target* t, const char* interface, const char* method) {
    DBusMessage* m = dbus_message_new_method_call(t->service, t->path, interface, method);
    if (m) dbus_message_set_allow_interactive_authorization(m, t->interactive);
    return m;
}

static Args* one_object(void) {
    Args* a = argsNew(1);
    argAdd(a, "options", ARG_ANY, KV_NULL);
    return a;
}

KFN_ARGS(dbus_call) { return one_object(); }
KFN_DESC(dbus_call) {
    return "Call a method ({bus, service, path, interface, method, args, signature, timeout, interactive}) "
           "(await): {ok, value, error, error_name}";
}
KFN_FUN(dbus_call) {
    static const char* const NAMES[] = { "bus", "service", "path", "interface", "method", "args", "signature",
                                         "timeout", "interactive", NULL };
    (void)self;
    const char* function = "dbus.call";
    KValue options = kfn_arg(args, 0);
    const char *method = NULL, *signature = NULL;
    Target t;
    if (!read_target(ctx, options, function, NAMES, &t) ||
        !plugin_option_text(options, function, "method", &method) ||
        !plugin_option_text(options, function, "signature", &signature) ||
        !valid(function, "method", method, dbus_validate_member)) return KV_NULL;
    KValue list = plugin_option(options, "args");
    if (!kv_is_null(list) && !dc_is_array(list)) {
        LOG_ERROR("%s: args must be a list", function);
        return KV_NULL;
    }
    DBusMessage* m = new_message(&t, t.interface, method);
    if (!m) return KV_NULL;
    char why[256];
    if (!values_append(m, list, signature, why, sizeof why)) {
        LOG_ERROR("%s: %s", function, why);
        dbus_message_unref(m);
        return KV_NULL;
    }
    return send_message(ctx, function, t.bus, m, t.timeout);
}

KFN_ARGS(dbus_get) { return one_object(); }
KFN_DESC(dbus_get) {
    return "Read a property ({bus, service, path, interface, property}), or all of them without property (await)";
}
KFN_FUN(dbus_get) {
    static const char* const NAMES[] = { "bus", "service", "path", "interface", "property", "timeout", "interactive", NULL };
    (void)self;
    KValue options = kfn_arg(args, 0);
    const char* property = NULL;
    Target t;
    if (!read_target(ctx, options, "dbus.get", NAMES, &t) ||
        !plugin_option_text(options, "dbus.get", "property", &property) ||
        (property && !valid("dbus.get", "property", property, dbus_validate_member))) return KV_NULL;
    DBusMessage* m = new_message(&t, PROPERTIES, property ? "Get" : "GetAll");
    if (!m) return KV_NULL;
    dbus_message_append_args(m, DBUS_TYPE_STRING, &t.interface, DBUS_TYPE_INVALID);
    if (property) dbus_message_append_args(m, DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID);
    return send_message(ctx, "dbus.get", t.bus, m, t.timeout);
}

KFN_ARGS(dbus_set) { return one_object(); }
KFN_DESC(dbus_set) { return "Change a property ({bus, service, path, interface, property, value, type}) (await)"; }
KFN_FUN(dbus_set) {
    static const char* const NAMES[] = { "bus", "service", "path", "interface", "property", "value", "type",
                                         "timeout", "interactive", NULL };
    (void)self;
    KValue options = kfn_arg(args, 0);
    const char *property = NULL, *type = NULL;
    Target t;
    if (!read_target(ctx, options, "dbus.set", NAMES, &t) ||
        !plugin_option_text(options, "dbus.set", "property", &property) ||
        !plugin_option_text(options, "dbus.set", "type", &type) ||
        !valid("dbus.set", "property", property, dbus_validate_member)) return KV_NULL;
    DBusMessage* m = new_message(&t, PROPERTIES, "Set");
    if (!m) return KV_NULL;
    // El valor va dentro de un variant: con type, {type, value}.
    KValue value = plugin_option(options, "value");
    KValue list = dc_array_new(3), wrapped = KV_NULL;
    KValue text = dc_string_new(t.interface);
    dc_array_push(list, text);
    dc_release(text);
    text = dc_string_new(property);
    dc_array_push(list, text);
    dc_release(text);
    if (type) {
        wrapped = dc_tree_new();
        plugin_put(wrapped, "type", dc_string_new(type));
        dc_dict_put(wrapped, "value", value);
        value = wrapped;
    }
    dc_array_push(list, value);
    char why[256];
    bool ok = values_append(m, list, "ssv", why, sizeof why);
    dc_release(list);
    dc_release(wrapped);
    if (!ok) {
        LOG_ERROR("dbus.set: the value is not valid (%s)", why);
        dbus_message_unref(m);
        return KV_NULL;
    }
    return send_message(ctx, "dbus.set", t.bus, m, t.timeout);
}

KFN_ARGS(dbus_notify) {
    Args* a = argsNew(3);
    argAdd(a, "title", ARG_STR, KV_NULL);
    argAdd(a, "body", ARG_STR, dc_string_new(""));
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(dbus_notify) {
    return "Show a desktop notification ({icon, timeout, urgency, replaces, app}) (await); value is its id";
}
KFN_FUN(dbus_notify) {
    static const char* const NAMES[] = { "icon", "timeout", "urgency", "replaces", "app", NULL };
    (void)self;
    const char* function = "dbus.notify";
    if (!plugin_allowed(ctx, function)) return KV_NULL;
    KValue options = kfn_arg(args, 2);
    const char *title = kfn_text(args, 0), *body = kv_is_null(kfn_arg(args, 1)) ? "" : kfn_text(args, 1);
    const char *icon = "", *urgency = "normal", *app = "Kintsugi";
    double seconds = -1, replaces = 0;
    if (!plugin_options(options, function, NAMES) || !plugin_option_text(options, function, "icon", &icon) ||
        !plugin_option_text(options, function, "urgency", &urgency) ||
        !plugin_option_text(options, function, "app", &app) ||
        !plugin_option_number(options, function, "timeout", 0, MAX_TIMEOUT, &seconds) ||
        !plugin_option_number(options, function, "replaces", 0, UINT32_MAX, &replaces)) return KV_NULL;
    unsigned char level = strcmp(urgency, "low") == 0 ? 0 : strcmp(urgency, "critical") == 0 ? 2 : 1;
    if (level == 1 && strcmp(urgency, "normal") != 0) {
        LOG_ERROR("%s: urgency must be \"low\", \"normal\" or \"critical\"", function);
        return KV_NULL;
    }
    const char* texts[] = { title, body, icon, app };
    for (size_t i = 0; i < 4; i++) {
        if (texts[i] && dbus_validate_utf8(texts[i], NULL)) continue;
        LOG_ERROR("%s: the title and the body must be valid texts", function);
        return KV_NULL;
    }
    Target t = { .service = "org.freedesktop.Notifications", .path = "/org/freedesktop/Notifications" };
    DBusMessage* m = new_message(&t, "org.freedesktop.Notifications", "Notify");
    if (!m) return KV_NULL;
    dbus_uint32_t old = (dbus_uint32_t)replaces;
    dbus_int32_t ms = seconds < 0 ? -1 : (dbus_int32_t)(seconds * 1000);
    const char* urgency_key = "urgency";
    DBusMessageIter it, list, entry, variant;
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &old);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &icon);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &body);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &list);   // sin botones
    dbus_message_iter_close_container(&it, &list);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &list);
    dbus_message_iter_open_container(&list, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &urgency_key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "y", &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_BYTE, &level);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(&list, &entry);
    dbus_message_iter_close_container(&it, &list);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &ms);
    return send_message(ctx, function, DBUS_BUS_SESSION, m, DEFAULT_TIMEOUT);
}

// ---------------------------------------------------------------------------
// Señales
// ---------------------------------------------------------------------------

#define MAX_LISTENERS 64
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { int id; Listener* listener; } table[MAX_LISTENERS];
static int next_id = 1;

static int table_add(Listener* l) {   // se queda con la referencia; 0 si no cabe
    int id = 0;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_LISTENERS && !id; i++) {
        if (table[i].listener) continue;
        table[i].listener = l;
        id = table[i].id = next_id++;
    }
    pthread_mutex_unlock(&table_lock);
    return id;
}

// La de ese id, con una referencia para quien llama; con `take`, fuera de la tabla.
static Listener* table_find(KValue id, bool take) {
    Listener* found = NULL;
    double wanted = kv_is_number(id) ? kv_to_number(id) : 0;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_LISTENERS && !found; i++) {
        if (!table[i].listener || table[i].id != wanted) continue;
        found = table[i].listener;
        if (take) table[i].listener = NULL;
        else listener_retain(found);
    }
    pthread_mutex_unlock(&table_lock);
    return found;
}

BEGIN_WAITER_CONTEXT(Listen)
    Listener* listener;   // NULL cuando ya está en la tabla
END_WAITER_CONTEXT(Listen)

WAITER_CHECK(Listen) { return listener_state(ctx->listener) != LISTENER_STARTING; }

WAITER_COMPLETE(Listen) {
    if (listener_state(ctx->listener) == LISTENER_ENDED) {
        LOG_WARN("dbus.listen: %s", listener_error(ctx->listener));
        return KV_NULL;
    }
    int id = table_add(ctx->listener);
    if (!id) {
        LOG_WARN("dbus.listen: there are already %d open (dbus.close)", MAX_LISTENERS);
        return KV_NULL;
    }
    ctx->listener = NULL;
    return kv_int(id);
}

WAITER_CLEANUP(Listen) {
    if (!ctx->listener) return;
    listener_close(ctx->listener);
    listener_release(ctx->listener);
}

KFN_ARGS(dbus_listen) { return one_object(); }
KFN_DESC(dbus_listen) {
    return "Hear signals ({bus, service, path, interface, signal}, all optional) (await): "
           "an id for dbus.next, dbus.signals and dbus.close, or null";
}
KFN_FUN(dbus_listen) {
    static const char* const NAMES[] = { "bus", "service", "path", "interface", "signal", NULL };
    (void)self;
    const char* function = "dbus.listen";
    KValue options = kfn_arg(args, 0);
    const char *service = NULL, *path = NULL, *interface = NULL, *member = NULL;
    DBusBusType bus = DBUS_BUS_SESSION;
    if (!plugin_allowed(ctx, function) || !plugin_options(options, function, NAMES) ||
        !read_bus(options, function, &bus) || !plugin_option_text(options, function, "service", &service) ||
        !plugin_option_text(options, function, "path", &path) ||
        !plugin_option_text(options, function, "interface", &interface) ||
        !plugin_option_text(options, function, "signal", &member) ||
        (service && !valid(function, "service", service, dbus_validate_bus_name)) ||
        (path && !valid(function, "path", path, dbus_validate_path)) ||
        (interface && !valid(function, "interface", interface, dbus_validate_interface)) ||
        (member && !valid(function, "signal", member, dbus_validate_member))) return KV_NULL;
    // Los nombres ya validados no pueden llevar comillas: la regla no se rompe.
    size_t size = 128 + (service ? strlen(service) : 0) + (path ? strlen(path) : 0) +
                  (interface ? strlen(interface) : 0) + (member ? strlen(member) : 0);
    char* rule = malloc(size);
    if (!rule) return KV_NULL;
    int n = snprintf(rule, size, "type='signal'");
    if (service) n += snprintf(rule + n, size - (size_t)n, ",sender='%s'", service);
    if (path) n += snprintf(rule + n, size - (size_t)n, ",path='%s'", path);
    if (interface) n += snprintf(rule + n, size - (size_t)n, ",interface='%s'", interface);
    if (member) snprintf(rule + n, size - (size_t)n, ",member='%s'", member);

    ListenContext* waiting = WAITER_NEW_CONTEXT(Listen);
    if (waiting) waiting->listener = listener_start(bus, rule);
    free(rule);
    if (!waiting || !waiting->listener) {
        LOG_ERROR("%s: could not start D-Bus", function);
        free(waiting);
        return KV_NULL;
    }
    WaiterSpec spec = WAITER_SPEC(Listen, waiting, "dbus.listen");
    spec.vm = kctx_vm(ctx);
    spec.wake_check = true;
    spec.max_poll_ms = 1000;
    return waiter_start_spec(&spec);
}

static KValue signal_value(DBusMessage* m) {
    KValue s = dc_tree_new();
    const char* fields[][2] = { { "path", dbus_message_get_path(m) }, { "interface", dbus_message_get_interface(m) },
                                { "signal", dbus_message_get_member(m) }, { "sender", dbus_message_get_sender(m) } };
    for (size_t i = 0; i < 4; i++) plugin_put(s, fields[i][0], fields[i][1] ? dc_string_new(fields[i][1]) : KV_NULL);
    plugin_put(s, "args", values_read(m));
    return s;
}

BEGIN_WAITER_CONTEXT(Next)
    Listener*    listener;
    DBusMessage* message;
    uint64_t     deadline_ns;   // 0: sin plazo
END_WAITER_CONTEXT(Next)

WAITER_CHECK(Next) {
    // El estado, antes que la cola: lo que llegó antes de cerrarse no se pierde.
    bool ended = listener_state(ctx->listener) == LISTENER_ENDED;
    ctx->message = listener_take(ctx->listener);
    return ctx->message || ended || (ctx->deadline_ns && waiter_now_ns() >= ctx->deadline_ns);
}
WAITER_COMPLETE(Next) { return ctx->message ? signal_value(ctx->message) : KV_NULL; }
WAITER_CLEANUP(Next) {
    if (ctx->message) dbus_message_unref(ctx->message);
    listener_release(ctx->listener);
}

KFN_ARGS(dbus_next) {
    Args* a = argsNew(2);
    argAdd(a, "id", ARG_NUM, KV_NULL);
    argAdd(a, "options", ARG_ANY, KV_FALSE);
    return a;
}
KFN_DESC(dbus_next) {
    return "The next signal (await): {path, interface, signal, sender, args}, or null if it was closed or timeout ran out";
}
KFN_FUN(dbus_next) {
    static const char* const NAMES[] = { "timeout", NULL };
    (void)self;
    double timeout = -1;
    KValue options = kfn_arg(args, 1);
    if (!plugin_options(options, "dbus.next", NAMES) ||
        !plugin_option_number(options, "dbus.next", "timeout", 0, MAX_TIMEOUT, &timeout)) return KV_NULL;
    Listener* l = table_find(kfn_arg(args, 0), false);
    if (!l) {
        LOG_ERROR("dbus.next: there is no listener with that id (dbus.listen gives it)");
        return KV_NULL;
    }
    NextContext* waiting = WAITER_NEW_CONTEXT(Next);
    if (!waiting) {
        listener_release(l);
        return KV_NULL;
    }
    waiting->listener = l;
    WaiterSpec spec = WAITER_SPEC(Next, waiting, "dbus.next");
    spec.vm = kctx_vm(ctx);
    spec.wake_check = true;
    spec.max_poll_ms = 1000;
    if (timeout >= 0) spec.deadline_ns = waiting->deadline_ns = waiter_now_ns() + (uint64_t)(timeout * 1e9);
    return waiter_start_spec(&spec);
}

KFN_ARGS(dbus_signals) {
    Args* a = argsNew(1);
    argAdd(a, "id", ARG_NUM, KV_NULL);
    return a;
}
KFN_DESC(dbus_signals) { return "The signals that have already arrived, without waiting (for onframe)"; }
KFN_FUN(dbus_signals) {
    (void)ctx; (void)self;
    Listener* l = table_find(kfn_arg(args, 0), false);
    if (!l) {
        LOG_ERROR("dbus.signals: there is no listener with that id (dbus.listen gives it)");
        return KV_NULL;
    }
    KValue list = dc_array_new(4);
    DBusMessage* m;
    while ((m = listener_take(l))) {
        KValue s = signal_value(m);
        dc_array_push(list, s);
        dc_release(s);
        dbus_message_unref(m);
    }
    listener_release(l);
    return list;
}

KFN_ARGS(dbus_close) {
    Args* a = argsNew(1);
    argAdd(a, "id", ARG_NUM, KV_NULL);
    return a;
}
KFN_DESC(dbus_close) { return "Stop hearing the signals of a listener (true, or false if there is none with that id)"; }
KFN_FUN(dbus_close) {
    (void)ctx; (void)self;
    Listener* l = table_find(kfn_arg(args, 0), true);
    if (!l) return KV_FALSE;
    listener_close(l);
    listener_release(l);
    return KV_TRUE;
}

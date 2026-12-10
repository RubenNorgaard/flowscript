/* fsble - Bluetooth LE for FlowScript scripts on a device (see fsble.h). */
#include <stdio.h>
#include <string.h>

#include "fsble.h"

static fsble *the;                  /* the externs' fsble (one per device) */

static void lock(fsble *b, int on)
{
    if (b->port && b->port->lock)
        b->port->lock(on, b->port->user);
}

static void say(fsble *b, const char *fmt, const char *a, const char *c)
{
    char text[160];
    if (!b->port || !b->port->say)
        return;
    snprintf(text, sizeof text, fmt, a, c);
    b->port->say(text, b->port->user);
}

static void apply(fsble *b)
{
    if (b->port && b->port->apply)
        b->port->apply(b, b->port->user);
    b->gatt_changed = 0;
}

void fsble_init(fsble *b, const fsble_port *port)
{
    memset(b, 0, sizeof *b);
    b->port = port;
    strcpy(b->name, "FlowScript");
    b->interval_ms = 100;
    b->current = -1;
}

void fsble_reset(fsble *b)
{
    int had = b->advertising || b->n_services;
    lock(b, 1);
    b->advertising = 0;
    b->n_services = b->n_chars = 0;
    b->battery = 0;
    b->current = -1;
    b->adv_bytes = 0;
    b->gatt_changed = 1;
    strcpy(b->name, "FlowScript");
    lock(b, 0);
    if (had)
        apply(b);
}

/* ---- UUIDs, properties, formats ------------------------------------------------------------- */
static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int fsble_uuid_bytes(const char *uuid, uint8_t out[16])
{
    size_t n = strlen(uuid), i;
    int k = 0;
    uint8_t be[16];
    if (n == 6 && uuid[0] == '0' && (uuid[1] == 'x' || uuid[1] == 'X')) {
        uuid += 2;
        n = 4;
    }
    if (n == 4) {
        int v = 0;
        for (i = 0; i < 4; i++) {
            int h = hexval(uuid[i]);
            if (h < 0)
                return 0;
            v = v * 16 + h;
        }
        out[0] = (uint8_t)(v & 0xff);
        out[1] = (uint8_t)(v >> 8);
        return 2;
    }
    if (n != 36)
        return 0;
    for (i = 0; i < 36; i++) {
        int h1, h2;
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (uuid[i] != '-')
                return 0;
            continue;
        }
        h1 = hexval(uuid[i]);
        h2 = i + 1 < 36 ? hexval(uuid[i + 1]) : -1;
        if (h1 < 0 || h2 < 0 || k >= 16)
            return 0;
        be[k++] = (uint8_t)(h1 * 16 + h2);
        i++;
    }
    if (k != 16)
        return 0;
    for (k = 0; k < 16; k++)
        out[k] = be[15 - k];        /* on the air: little endian */
    return 16;
}

void fsble_uuid_text(const uint8_t *bytes, int n, char out[FSBLE_UUID_LEN + 1])
{
    int i, p = 0;
    if (n == 2) {
        snprintf(out, FSBLE_UUID_LEN + 1, "%04x", bytes[0] | bytes[1] << 8);
        return;
    }
    for (i = 15; i >= 0; i--) {
        p += snprintf(out + p, (size_t)(FSBLE_UUID_LEN + 1 - p), "%02x", bytes[i]);
        if (i == 12 || i == 10 || i == 8 || i == 6)
            out[p++] = '-';
    }
    out[p] = 0;
}

/* a UUID as the script wrote it -> the canonical text (lower case); 0 if malformed */
static int canonical(const char *uuid, char out[FSBLE_UUID_LEN + 1])
{
    uint8_t bytes[16];
    int n = fsble_uuid_bytes(uuid, bytes);
    if (!n)
        return 0;
    fsble_uuid_text(bytes, n, out);
    return 1;
}

static int parse_props(const char *s)
{
    int props = 0;
    while (*s) {
        size_t n;
        while (*s == ' ' || *s == ',' || *s == '|')
            s++;
        n = strcspn(s, " ,|");
        if (!n)
            break;
        if (n == 4 && !strncmp(s, "read", 4))
            props |= FSBLE_READ;
        else if (n == 5 && !strncmp(s, "write", 5))
            props |= FSBLE_WRITE;
        else if (n == 6 && !strncmp(s, "notify", 6))
            props |= FSBLE_NOTIFY;
        else
            return -1;
        s += n;
    }
    return props ? props : -1;
}

static const char *const FORMATS[] = {"bool", "u8", "u16", "u32", "i8", "i16", "i32", "str"};

static int parse_format(const char *s)
{
    int i;
    for (i = 0; i < (int)(sizeof FORMATS / sizeof FORMATS[0]); i++)
        if (!strcmp(s, FORMATS[i]))
            return i;
    return -1;
}

static int width(int format)
{
    switch (format) {
    case FSBLE_BOOL: case FSBLE_U8: case FSBLE_I8: return 1;
    case FSBLE_U16: case FSBLE_I16: return 2;
    case FSBLE_U32: case FSBLE_I32: return 4;
    default: return 0;
    }
}

/* ---- values --------------------------------------------------------------------------------- */
static int32_t clamp(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

/* a number -> the characteristic's bytes (clamped to its format's range) */
static int encode(int format, int32_t v, uint8_t *out)
{
    uint32_t u;
    int n = width(format), i;
    switch (format) {
    case FSBLE_BOOL: v = v != 0; break;
    case FSBLE_U8: v = clamp(v, 0, 255); break;
    case FSBLE_U16: v = clamp(v, 0, 65535); break;
    case FSBLE_U32: v = v < 0 ? 0 : v; break;
    case FSBLE_I8: v = clamp(v, -128, 127); break;
    case FSBLE_I16: v = clamp(v, -32768, 32767); break;
    default: break;
    }
    u = (uint32_t)v;
    for (i = 0; i < n; i++)
        out[i] = (uint8_t)(u >> (8 * i));
    return n;
}

static int32_t decode(int format, const uint8_t *d, size_t n)
{
    uint32_t u = 0;
    size_t i;
    for (i = 0; i < n && i < 4; i++)
        u |= (uint32_t)d[i] << (8 * i);
    switch (format) {
    case FSBLE_BOOL: return u != 0;
    case FSBLE_I8: return (int32_t)(int8_t)(uint8_t)u;
    case FSBLE_I16: return (int32_t)(int16_t)(uint16_t)u;
    default: return (int32_t)u;
    }
}

int32_t fsble_number(const uint8_t *data, size_t n) { return decode(FSBLE_U32, data, n); }

void fsble_text(const uint8_t *data, size_t n, char *text, size_t cap)
{
    if (!cap)
        return;
    if (n > cap - 1)
        n = cap - 1;
    memcpy(text, data, n);
    text[n] = 0;
}

static fsble_char *chr(fsble *b, int32_t ch)
{
    return ch >= 1 && ch <= b->n_chars ? &b->chars[ch - 1] : NULL;
}

/* new bytes for ch; the peers are told if they changed */
static void store(fsble *b, int ch, const uint8_t *data, size_t n)
{
    fsble_char *c = chr(b, ch);
    int changed;
    if (!c)
        return;
    if (n > FSBLE_VALUE_MAX)
        n = FSBLE_VALUE_MAX;
    lock(b, 1);
    changed = c->len != n || memcmp(c->value, data, n) != 0;
    memcpy(c->value, data, n);
    c->len = (uint8_t)n;
    lock(b, 0);
    if (changed && (c->props & FSBLE_NOTIFY) && b->port && b->port->changed)
        b->port->changed(b, ch, b->port->user);
}

int fsble_written(fsble *b, int ch, const uint8_t *data, size_t n, int32_t *value, char *text, size_t cap)
{
    fsble_char *c = chr(b, ch);
    if (!c || !(c->props & FSBLE_WRITE))
        return -1;
    if (c->format == FSBLE_STR ? n > FSBLE_VALUE_MAX : n != (size_t)width(c->format))
        return -1;
    memcpy(c->value, data, n);      /* (the port holds the lock) */
    c->len = (uint8_t)n;
    if (c->format == FSBLE_STR) {
        *value = (int32_t)n;
        fsble_text(data, n, text, cap);
    } else {
        *value = decode(c->format, data, n);
        if (cap)
            text[0] = 0;
    }
    return 0;
}

size_t fsble_value(fsble *b, int ch, uint8_t *out, size_t cap)
{
    fsble_char *c = chr(b, ch);
    size_t n;
    if (!c)
        return 0;
    n = c->len < cap ? c->len : cap;
    memcpy(out, c->value, n);
    return n;
}

/* ---- the externs ---------------------------------------------------------------------------- */
#define ARGS fs_vm *vm, const fs_value *a, int argc, void *user
#define UNUSED (void)vm; (void)argc; (void)user

static const char *text_arg(fs_vm *vm, fs_value v, char *buf, size_t cap)
{
    uint16_t n = 0;
    const char *p = fs_str(vm, v, &n);
    if (!p)
        n = 0;
    if (n > cap - 1)
        n = (uint16_t)(cap - 1);
    memcpy(buf, p ? p : "", n);
    buf[n] = 0;
    return buf;
}

static fs_value x_name(ARGS)
{
    UNUSED;
    text_arg(vm, a[0], the->name, sizeof the->name);
    if (the->advertising)
        apply(the);
    return fs_int(0);
}

static fs_value x_advertise(ARGS)
{
    UNUSED;
    the->advertising = 1;
    the->connectable = a[0].as.i != 0;
    the->interval_ms = clamp(a[1].as.i, 20, 10240);
    apply(the);
    return fs_int(0);
}

static fs_value x_stop_advertising(ARGS)
{
    UNUSED; (void)a;
    if (the->advertising) {
        the->advertising = 0;
        apply(the);
    }
    return fs_int(0);
}

static fs_value x_adv_data(ARGS)
{
    UNUSED;
    the->company = a[0].as.i & 0xffff;
    the->adv_value = a[1].as.i;
    the->adv_bytes = clamp(a[2].as.i, 0, 4);
    if (the->advertising)
        apply(the);
    return fs_int(0);
}

static int add_service(fsble *b, const char *uuid)
{
    char canon[FSBLE_UUID_LEN + 1];
    int i;
    if (!canonical(uuid, canon)) {
        say(b, "ble-error service: '%s' is not a UUID (\"180f\" or \"6e400001-b5a3-...\")%s", uuid, "");
        return -1;
    }
    for (i = 0; i < b->n_services; i++)
        if (!strcmp(b->services[i].uuid, canon))
            return i;               /* again: characteristics go on being added to it */
    if (b->n_services >= FSBLE_MAX_SERVICES) {
        say(b, "ble-error service %s: too many services%s", canon, "");
        return -1;
    }
    strcpy(b->services[b->n_services].uuid, canon);
    b->gatt_changed = 1;
    return b->n_services++;
}

static int add_char(fsble *b, int service, const char *uuid, int props, int format)
{
    char canon[FSBLE_UUID_LEN + 1];
    fsble_char *c;
    int i;
    if (service < 0)
        return -1;
    if (!canonical(uuid, canon)) {
        say(b, "ble-error characteristic: '%s' is not a UUID%s", uuid, "");
        return -1;
    }
    for (i = 0; i < b->n_chars; i++)
        if (b->chars[i].service == service && !strcmp(b->chars[i].uuid, canon))
            return i + 1;           /* declared again (a handler that runs twice): the same one */
    if (b->n_chars >= FSBLE_MAX_CHARS) {
        say(b, "ble-error characteristic %s: too many characteristics%s", canon, "");
        return -1;
    }
    lock(b, 1);
    c = &b->chars[b->n_chars];
    memset(c, 0, sizeof *c);
    strcpy(c->uuid, canon);
    c->service = (uint8_t)service;
    c->props = (uint8_t)props;
    c->format = (uint8_t)format;
    c->len = (uint8_t)(format == FSBLE_STR ? 0 : encode(format, 0, c->value));
    b->n_chars++;
    b->gatt_changed = 1;
    lock(b, 0);
    return b->n_chars;
}

static fs_value x_battery(ARGS)
{
    uint8_t v;
    UNUSED;
    if (!the->battery) {
        int s = add_service(the, "180f");                   /* Battery Service (the script's own
                                                               ble_characteristic calls are not affected) */
        int ch = add_char(the, s, "2a19", FSBLE_READ | FSBLE_NOTIFY, FSBLE_U8);   /* Battery Level */
        if (ch < 0)
            return fs_int(0);
        the->battery = ch;
        if (the->advertising)
            apply(the);
    }
    v = (uint8_t)clamp(a[0].as.i, 0, 100);
    store(the, the->battery, &v, 1);
    return fs_int(0);
}

static fs_value x_service(ARGS)
{
    char uuid[48];
    int s;
    UNUSED;
    s = add_service(the, text_arg(vm, a[0], uuid, sizeof uuid));
    if (s >= 0)
        the->current = s;
    if (s >= 0 && the->gatt_changed && the->advertising)
        apply(the);
    return fs_int(0);
}

static fs_value x_characteristic(ARGS)
{
    char uuid[48], props_s[40], format_s[8];
    int props, format, ch;
    UNUSED;
    text_arg(vm, a[0], uuid, sizeof uuid);
    props = parse_props(text_arg(vm, a[1], props_s, sizeof props_s));
    format = parse_format(text_arg(vm, a[2], format_s, sizeof format_s));
    if (the->current < 0) {
        say(the, "ble-error characteristic %s: declare its service first (ble_service)%s", uuid, "");
        return fs_int(-1);
    }
    if (props < 0) {
        say(the, "ble-error characteristic %s: properties '%s' (any of read, write, notify)", uuid, props_s);
        return fs_int(-1);
    }
    if (format < 0) {
        say(the, "ble-error characteristic %s: format '%s' (bool u8 u16 u32 i8 i16 i32 str)", uuid, format_s);
        return fs_int(-1);
    }
    ch = add_char(the, the->current, uuid, props, format);
    if (ch > 0 && the->gatt_changed && the->advertising)
        apply(the);
    return fs_int(ch);
}

static fs_value x_set(ARGS)
{
    fsble_char *c = chr(the, a[0].as.i);
    uint8_t buf[4];
    UNUSED;
    if (c && c->format != FSBLE_STR)
        store(the, a[0].as.i, buf, (size_t)encode(c->format, a[1].as.i, buf));
    else if (c) {
        char t[16];
        snprintf(t, sizeof t, "%ld", (long)a[1].as.i);
        store(the, a[0].as.i, (const uint8_t *)t, strlen(t));
    }
    return fs_int(0);
}

static fs_value x_set_bool(ARGS)
{
    fs_value v[2];
    UNUSED;
    v[0] = a[0];
    v[1] = fs_int(a[1].as.i != 0);
    return x_set(vm, v, 2, user);
}

static fs_value x_set_text(ARGS)
{
    fsble_char *c = chr(the, a[0].as.i);
    uint16_t n = 0;
    const char *p;
    UNUSED;
    if (!c)
        return fs_int(0);
    p = fs_str(vm, a[1], &n);
    if (c->format == FSBLE_STR)
        store(the, a[0].as.i, (const uint8_t *)(p ? p : ""), p ? n : 0);
    else {                          /* a number in a text: as ble_set */
        char t[16];
        long v = 0;
        uint8_t buf[4];
        if (p && n < sizeof t) {
            memcpy(t, p, n);
            t[n] = 0;
            sscanf(t, "%ld", &v);
        }
        store(the, a[0].as.i, buf, (size_t)encode(c->format, (int32_t)v, buf));
    }
    return fs_int(0);
}

static fs_value x_get(ARGS)
{
    fsble_char *c = chr(the, a[0].as.i);
    int32_t v = 0;
    UNUSED;
    if (c) {
        lock(the, 1);
        v = c->format == FSBLE_STR ? c->len : decode(c->format, c->value, c->len);
        lock(the, 0);
    }
    return fs_int(v);
}

static fs_value x_get_text(ARGS)
{
    static char t[FSBLE_VALUE_MAX + 1];
    fsble_char *c = chr(the, a[0].as.i);
    UNUSED;
    t[0] = 0;
    if (c) {
        lock(the, 1);
        if (c->format == FSBLE_STR)
            fsble_text(c->value, c->len, t, sizeof t);
        else
            snprintf(t, sizeof t, "%ld", (long)decode(c->format, c->value, c->len));
        lock(the, 0);
    }
    return fs_cstr(t);
}

static fs_value x_scan(ARGS)
{
    char prefix[FSBLE_NAME_MAX + 1];
    UNUSED;
    if (the->port && the->port->scan)
        the->port->scan(the, clamp(a[0].as.i, 0, 600000), text_arg(vm, a[1], prefix, sizeof prefix), the->port->user);
    return fs_int(0);
}

static fs_value x_connect(ARGS)
{
    char addr[24];
    UNUSED;
    if (the->port && the->port->connect)
        the->port->connect(the, text_arg(vm, a[0], addr, sizeof addr), the->port->user);
    return fs_int(0);
}

static fs_value x_disconnect(ARGS)
{
    UNUSED;
    if (the->port && the->port->disconnect)
        the->port->disconnect(the, a[0].as.i, the->port->user);
    return fs_int(0);
}

static int uuid_arg(fs_vm *vm, fs_value v, char canon[FSBLE_UUID_LEN + 1])
{
    char uuid[48];
    text_arg(vm, v, uuid, sizeof uuid);
    if (canonical(uuid, canon))
        return 1;
    say(the, "ble-error '%s' is not a UUID%s", uuid, "");
    return 0;
}

static fs_value x_read(ARGS)
{
    char uuid[FSBLE_UUID_LEN + 1];
    UNUSED;
    if (uuid_arg(vm, a[1], uuid) && the->port && the->port->read)
        the->port->read(the, a[0].as.i, uuid, the->port->user);
    return fs_int(0);
}

static fs_value x_write(ARGS)
{
    char uuid[FSBLE_UUID_LEN + 1];
    uint8_t buf[4];
    int n = (int)clamp(a[3].as.i, 1, 4), i;
    UNUSED;
    for (i = 0; i < n; i++)
        buf[i] = (uint8_t)((uint32_t)a[2].as.i >> (8 * i));
    if (uuid_arg(vm, a[1], uuid) && the->port && the->port->write)
        the->port->write(the, a[0].as.i, uuid, buf, (size_t)n, the->port->user);
    return fs_int(0);
}

static fs_value x_write_text(ARGS)
{
    char uuid[FSBLE_UUID_LEN + 1];
    uint16_t n = 0;
    const char *p = fs_str(vm, a[2], &n);
    UNUSED;
    if (uuid_arg(vm, a[1], uuid) && the->port && the->port->write)
        the->port->write(the, a[0].as.i, uuid, (const uint8_t *)(p ? p : ""), p ? n : 0, the->port->user);
    return fs_int(0);
}

static fs_value x_subscribe(ARGS)
{
    char uuid[FSBLE_UUID_LEN + 1];
    UNUSED;
    if (uuid_arg(vm, a[1], uuid) && the->port && the->port->subscribe)
        the->port->subscribe(the, a[0].as.i, uuid, a[2].as.i != 0, the->port->user);
    return fs_int(0);
}

void fsble_bind(fsble *b, fs_vm *vm)
{
    the = b;
    fs_bind(vm, "ble_name", x_name);
    fs_bind(vm, "ble_advertise", x_advertise);
    fs_bind(vm, "ble_stop_advertising", x_stop_advertising);
    fs_bind(vm, "ble_adv_data", x_adv_data);
    fs_bind(vm, "ble_battery", x_battery);
    fs_bind(vm, "ble_service", x_service);
    fs_bind(vm, "ble_characteristic", x_characteristic);
    fs_bind(vm, "ble_set", x_set);
    fs_bind(vm, "ble_set_bool", x_set_bool);
    fs_bind(vm, "ble_set_text", x_set_text);
    fs_bind(vm, "ble_get", x_get);
    fs_bind(vm, "ble_get_text", x_get_text);
    fs_bind(vm, "ble_scan", x_scan);
    fs_bind(vm, "ble_connect", x_connect);
    fs_bind(vm, "ble_disconnect", x_disconnect);
    fs_bind(vm, "ble_read", x_read);
    fs_bind(vm, "ble_write", x_write);
    fs_bind(vm, "ble_write_text", x_write_text);
    fs_bind(vm, "ble_subscribe", x_subscribe);
}

/* fswifi - Wi-Fi for FlowScript scripts on a device (see fswifi.h). */
#include <stdio.h>
#include <string.h>

#include "fswifi.h"

#define STORE_VERSION 1

static fswifi *the;                 /* the externs' fswifi (one per device) */

/* what the key-value store keeps */
typedef struct {
    uint8_t version, enabled, n, pad;
    fswifi_net nets[FSWIFI_MAX];
} stored;

static void lock(fswifi *w, int on)
{
    if (w->port && w->port->lock)
        w->port->lock(on, w->port->user);
}

static void save(fswifi *w)
{
    static stored s;
    memset(&s, 0, sizeof s);
    s.version = STORE_VERSION;
    s.enabled = (uint8_t)w->enabled;
    s.n = (uint8_t)w->n;
    memcpy(s.nets, w->nets, sizeof s.nets);
    if (w->port && w->port->kv_set)
        w->port->kv_set("wifi", &s, sizeof s, w->port->user);
}

static void changed(fswifi *w)
{
    if (w->port && w->port->changed)
        w->port->changed(w, w->port->user);
}

void fswifi_init(fswifi *w, const fswifi_port *port)
{
    static stored s;
    memset(w, 0, sizeof *w);
    w->port = port;
    w->enabled = 1;
    if (port && port->kv_get && port->kv_get("wifi", &s, sizeof s, port->user) == (long)sizeof s &&
        s.version == STORE_VERSION && s.n <= FSWIFI_MAX) {
        int i;
        w->enabled = s.enabled != 0;
        for (i = 0; i < s.n; i++) {
            s.nets[i].ssid[FSWIFI_SSID_MAX] = 0;
            s.nets[i].password[FSWIFI_PASS_MAX] = 0;
            if (s.nets[i].ssid[0])
                w->nets[w->n++] = s.nets[i];
        }
    }
}

int fswifi_find(const fswifi *w, const char *ssid)
{
    int i;
    for (i = 0; i < w->n; i++)
        if (!strcmp(w->nets[i].ssid, ssid))
            return i;
    return -1;
}

void fswifi_link(fswifi *w, const char *ssid, const char *ip, int32_t rssi)
{
    lock(w, 1);
    snprintf(w->network, sizeof w->network, "%s", ssid ? ssid : "");
    snprintf(w->ip, sizeof w->ip, "%s", ssid && ssid[0] && ip ? ip : "");
    w->rssi = ssid && ssid[0] ? rssi : 0;
    lock(w, 0);
}

/* ---- the externs ---------------------------------------------------------------------------- */
#define ARGS fs_vm *vm, const fs_value *a, int argc, void *user
#define UNUSED (void)vm; (void)argc; (void)user

/* a str argument as C text; -1 if it is longer than cap - 1 or holds a NUL */
static int text_arg(fs_vm *vm, fs_value v, char *buf, size_t cap)
{
    uint16_t n = 0;
    const char *p = fs_str(vm, v, &n);
    if (!p)
        n = 0;
    if (n > cap - 1 || (n && memchr(p, 0, n)))
        return -1;
    memcpy(buf, p ? p : "", n);
    buf[n] = 0;
    return n;
}

static fs_value x_add(ARGS)
{
    char ssid[FSWIFI_SSID_MAX + 1], pass[FSWIFI_PASS_MAX + 1];
    int ns, np, i;
    UNUSED;
    ns = text_arg(vm, a[0], ssid, sizeof ssid);
    np = text_arg(vm, a[1], pass, sizeof pass);
    /* an SSID is 1..32 bytes; a password is none (an open network) or a WPA passphrase of 8..63
     * characters, or 64 hex digits */
    if (ns < 1 || np < 0 || (np > 0 && np < 8))
        return fs_bool(0);
    lock(the, 1);
    i = fswifi_find(the, ssid);
    if (i < 0 && the->n == FSWIFI_MAX) {
        lock(the, 0);
        return fs_bool(0);
    }
    if (i < 0)
        i = the->n++;
    strcpy(the->nets[i].ssid, ssid);
    strcpy(the->nets[i].password, pass);
    lock(the, 0);
    save(the);
    changed(the);
    return fs_bool(1);
}

static fs_value x_remove(ARGS)
{
    char ssid[FSWIFI_SSID_MAX + 1];
    int i;
    UNUSED;
    if (text_arg(vm, a[0], ssid, sizeof ssid) < 1)
        return fs_bool(0);
    lock(the, 1);
    if ((i = fswifi_find(the, ssid)) >= 0) {
        memmove(&the->nets[i], &the->nets[i + 1], sizeof the->nets[0] * (size_t)(the->n - i - 1));
        the->n--;
        memset(&the->nets[the->n], 0, sizeof the->nets[0]);
    }
    lock(the, 0);
    if (i < 0)
        return fs_bool(0);
    save(the);
    changed(the);
    return fs_bool(1);
}

static fs_value x_clear(ARGS)
{
    UNUSED; (void)a;
    lock(the, 1);
    the->n = 0;
    memset(the->nets, 0, sizeof the->nets);
    lock(the, 0);
    save(the);
    changed(the);
    return fs_int(0);
}

static fs_value x_count(ARGS)
{
    UNUSED; (void)a;
    return fs_int(the->n);
}

static fs_value x_ssid(ARGS)
{
    static char t[FSWIFI_SSID_MAX + 1];
    UNUSED;
    lock(the, 1);
    snprintf(t, sizeof t, "%s", a[0].as.i >= 0 && a[0].as.i < the->n ? the->nets[a[0].as.i].ssid : "");
    lock(the, 0);
    return fs_cstr(t);
}

static fs_value x_enable(ARGS)
{
    int on = a[0].as.i != 0;
    UNUSED;
    if (on == the->enabled)
        return fs_int(0);
    lock(the, 1);
    the->enabled = on;
    lock(the, 0);
    save(the);
    changed(the);
    return fs_int(0);
}

static fs_value x_enabled(ARGS)
{
    UNUSED; (void)a;
    return fs_bool(the->enabled);
}

static fs_value x_network(ARGS)
{
    static char t[FSWIFI_SSID_MAX + 1];
    UNUSED; (void)a;
    lock(the, 1);
    strcpy(t, the->network);
    lock(the, 0);
    return fs_cstr(t);
}

static fs_value x_ip(ARGS)
{
    static char t[16];
    UNUSED; (void)a;
    lock(the, 1);
    strcpy(t, the->ip);
    lock(the, 0);
    return fs_cstr(t);
}

static fs_value x_rssi(ARGS)
{
    UNUSED; (void)a;
    return fs_int(the->rssi);
}

void fswifi_bind(fswifi *w, fs_vm *vm)
{
    the = w;
    fs_bind(vm, "wifi_add", x_add);
    fs_bind(vm, "wifi_remove", x_remove);
    fs_bind(vm, "wifi_clear", x_clear);
    fs_bind(vm, "wifi_count", x_count);
    fs_bind(vm, "wifi_ssid", x_ssid);
    fs_bind(vm, "wifi_enable", x_enable);
    fs_bind(vm, "wifi_enabled", x_enabled);
    fs_bind(vm, "wifi_network", x_network);
    fs_bind(vm, "wifi_ip", x_ip);
    fs_bind(vm, "wifi_rssi", x_rssi);
}

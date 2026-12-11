/*
 * fsdev-sim - the device runtime (fsdev) on a desktop, for tests and for trying scripts
 * without hardware.  Its console is stdin/stdout; it is the "sim" board:
 *
 *   fsdev-sim DIR [--image BUILTIN.fsb]
 *
 * DIR holds the two image slots and the key-value store.  Besides "#FC ..." requests it reads
 * "sim ..." lines that play the hardware, so a test controls time exactly:
 *   sim tick MS            the clock and the timers move on MS
 *   sim button 0|1         the BOOT button (event button(pressed))
 *   sim gpio PIN LEVEL     an input level (event gpio(pin, level) if the script watches it)
 *   sim adc CH MV          what adc_mv(CH) reads
 *   sim quit
 * and Bluetooth LE (fsble): the radio prints "BLE ..." lines for what it would do, and
 *   sim ble-connect CONN ADDRESS        a peer connected (ble_connected)
 *   sim ble-disconnect CONN REASON      ... and went (ble_disconnected)
 *   sim ble-write CH HEX                a peer wrote characteristic CH (ble_written)
 *   sim ble-read CH                     a peer reads CH: prints "BLE value CH HEX"
 *   sim ble-found ADDRESS RSSI NAME     a scan found a device (ble_found)
 *   sim ble-scan-done N                 (ble_scan_done)
 *   sim ble-value CONN UUID HEX         a read answer or a notification (ble_value)
 *   sim ble-failed CONN UUID CODE       (ble_failed)
 * and Wi-Fi (fswifi): "WIFI on|off N" when the list or wifi_enable changes, and
 *   sim wifi-up SSID IP RSSI            connected to a known network (wifi_connected)
 *   sim wifi-down REASON                the connection dropped (wifi_disconnected)
 * and HTTP (fshttp): a request is printed as "HTTP ID METHOD URL", its headers as
 * "HTTP-HEADER Name: value" and its body as "HTTP-BODY TEXT" (secrets filled in, as the
 * server would see them); it is sent only while Wi-Fi is up (sim wifi-up).  Then
 *   sim http-reply ID STATUS TYPE BODY  the answer (TYPE: its Content-Type, "-" none; BODY:
 *                                       the rest of the line, may be empty; @FILE: the file's bytes)
 *   sim http-fail ID CODE               it failed (a negative status, fshttp.h)
 * deep_sleep(ms) snapshots the program, "reboots" (init again) and resumes it with wake(1),
 * as the ESP port does with RTC memory.
 */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fsble.h"
#include "fsdev.h"
#include "fshttp.h"
#include "fs_text.h"
#include "fswifi.h"

static const char *dir;
static int64_t now_ms;
static int gpio_in[64], gpio_watched[64], adc[16], sleep_ms = -1;
static fsdev dev;
static fsble ble;
static fswifi wifi;
static fshttp http;
static uint8_t *slots[2];
static size_t slot_size[2];
static uint8_t *builtin;
static size_t builtin_len;

/* who gets fsdev's output: the console or the network client that asked, or (output of
 * its own: notices, frames) the console and an authenticated client */
enum { REPLY_ALL, REPLY_CONSOLE, REPLY_CLIENT };

/* write to a socket; a client that went away is noticed when its read ends */
static void put(int fd, const void *s, size_t n)
{
    ssize_t r = write(fd, s, n);
    (void)r;
}
static int replying = REPLY_ALL;
static int client_fd = -1, client_authed;   /* the network client (--listen) */

static void con_write(const char *s, size_t n, void *u)
{
    (void)u;
    if (replying != REPLY_CLIENT) {
        fwrite(s, 1, n, stdout);
        fflush(stdout);
    }
    if (client_fd >= 0 && (replying == REPLY_CLIENT || (replying == REPLY_ALL && client_authed)))
        put(client_fd, s, n);
}

static char *path(const char *name)
{
    static char p[4096];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return p;
}

static uint8_t *read_all(const char *p, size_t *len)
{
    FILE *f = fopen(p, "rb");
    uint8_t *b;
    long n;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int write_all(const char *p, const void *d, size_t n)
{
    FILE *f = fopen(p, "wb");
    int ok = f && fwrite(d, 1, n, f) == n;
    if (f)
        ok = fclose(f) == 0 && ok;
    return ok ? 0 : -1;
}

static int slot_begin(int slot, size_t size, void *u)
{
    char name[16];
    (void)u;
    if (size > 65536)
        return -1;                  /* as a 64 KiB flash partition */
    free(slots[slot]);
    slots[slot] = malloc(size);
    memset(slots[slot], 0xff, size);
    slot_size[slot] = size;
    snprintf(name, sizeof name, "slot%d", slot);
    return write_all(path(name), slots[slot], size);
}

static int slot_write(int slot, size_t off, const uint8_t *data, size_t n, void *u)
{
    char name[16];
    (void)u;
    if (!slots[slot] || off + n > slot_size[slot])
        return -1;
    memcpy(slots[slot] + off, data, n);
    snprintf(name, sizeof name, "slot%d", slot);
    return write_all(path(name), slots[slot], slot_size[slot]);
}

static const uint8_t *slot_image(int slot, size_t len, void *u)
{
    char name[16];
    (void)u;
    if (!slots[slot]) {
        snprintf(name, sizeof name, "slot%d", slot);
        slots[slot] = read_all(path(name), &slot_size[slot]);
    }
    return slots[slot] && len <= slot_size[slot] ? slots[slot] : NULL;
}

static int kv_set(const char *key, const void *data, size_t n, void *u)
{
    char name[64];
    (void)u;
    snprintf(name, sizeof name, "kv_%s", key);
    return write_all(path(name), data, n);
}

static long kv_get(const char *key, void *data, size_t cap, void *u)
{
    char name[64];
    size_t n;
    uint8_t *b;
    (void)u;
    snprintf(name, sizeof name, "kv_%s", key);
    if (!(b = read_all(path(name), &n)))
        return -1;
    if (n > cap)
        n = cap;
    memcpy(data, b, n);
    free(b);
    return (long)n;
}

/* ---- the sim board's externs (the same names and types as esp/boards/esp32_devkit.fsh) ---- */
static fs_value x_led(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    printf("LED %ld %ld %ld\n", (long)a[0].as.i, (long)a[1].as.i, (long)a[2].as.i);
    return fs_int(0);
}

static fs_value x_gpio_write(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    printf("GPIO %ld = %ld\n", (long)a[0].as.i, (long)a[1].as.i);
    return fs_int(0);
}

static fs_value x_gpio_read(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    return fs_int(a[0].as.i >= 0 && a[0].as.i < 64 ? gpio_in[a[0].as.i] : 0);
}

static fs_value x_gpio_watch(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    if (a[0].as.i >= 0 && a[0].as.i < 64)
        gpio_watched[a[0].as.i] = 1;
    return fs_int(0);
}

static fs_value x_adc_mv(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    return fs_int(a[0].as.i >= 0 && a[0].as.i < 16 ? adc[a[0].as.i] : 0);
}

static fs_value x_deep_sleep(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    sleep_ms = a[0].as.i < 0 ? 0 : a[0].as.i;
    return fs_int(0);
}

static int64_t clock_ms(fs_vm *vm, void *u)
{
    (void)vm; (void)u;
    return now_ms;
}

/* ---- the sim board's radio ---- */
static void hex(const uint8_t *d, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        printf("%02x", d[i]);
}

static const char *props_text(int p)
{
    static char t[24];
    snprintf(t, sizeof t, "%s%s%s", p & FSBLE_READ ? "r" : "", p & FSBLE_WRITE ? "w" : "", p & FSBLE_NOTIFY ? "n" : "");
    return t;
}

static void ble_apply(fsble *b, void *u)
{
    static const char *const fmt[] = {"bool", "u8", "u16", "u32", "i8", "i16", "i32", "str"};
    int i, k;
    (void)u;
    if (b->gatt_changed) {
        printf("BLE gatt");
        for (i = 0; i < b->n_services; i++) {
            printf(" %s[", b->services[i].uuid);
            for (k = 0; k < b->n_chars; k++)
                if (b->chars[k].service == i)
                    printf(" %d:%s:%s:%s", k + 1, b->chars[k].uuid, props_text(b->chars[k].props), fmt[b->chars[k].format]);
            printf(" ]");
        }
        printf("\n");
    }
    if (b->advertising) {
        printf("BLE advertise \"%s\" %s %ldms", b->name, b->connectable ? "connectable" : "beacon", (long)b->interval_ms);
        if (b->adv_bytes)
            printf(" data %04lx:%ld/%ld", (long)b->company, (long)b->adv_value, (long)b->adv_bytes);
        printf("\n");
    } else {
        printf("BLE quiet\n");
    }
}

static void ble_changed(fsble *b, int ch, void *u)
{
    uint8_t v[FSBLE_VALUE_MAX];
    size_t n = fsble_value(b, ch, v, sizeof v);
    (void)u;
    printf("BLE notify %d ", ch);
    hex(v, n);
    printf("\n");
}

static void ble_scan(fsble *b, int32_t ms, const char *prefix, void *u)
{
    (void)b; (void)u;
    printf("BLE scan %ld \"%s\"\n", (long)ms, prefix);
}

static void ble_connect(fsble *b, const char *addr, void *u)
{
    (void)b; (void)u;
    printf("BLE connect %s\n", addr);
}

static void ble_disconnect(fsble *b, int conn, void *u)
{
    (void)b; (void)u;
    printf("BLE disconnect %d\n", conn);
}

static void ble_read(fsble *b, int conn, const char *uuid, void *u)
{
    (void)b; (void)u;
    printf("BLE read %d %s\n", conn, uuid);
}

static void ble_write(fsble *b, int conn, const char *uuid, const uint8_t *d, size_t n, void *u)
{
    (void)b; (void)u;
    printf("BLE write %d %s ", conn, uuid);
    hex(d, n);
    printf("\n");
}

static void ble_subscribe(fsble *b, int conn, const char *uuid, int on, void *u)
{
    (void)b; (void)u;
    printf("BLE subscribe %d %s %d\n", conn, uuid, on);
}

static void ble_say(const char *text, void *u)
{
    (void)u;
    printf("#FN %s\n", text);
}

static const fsble_port ble_port = {ble_apply, ble_changed, ble_scan, ble_connect, ble_disconnect, ble_read,
                                    ble_write, ble_subscribe, ble_say, NULL, NULL};

/* ---- the sim board's Wi-Fi ---- */
static int kv_set(const char *key, const void *data, size_t n, void *u);
static long kv_get(const char *key, void *data, size_t cap, void *u);

static char wifi_left[FSWIFI_SSID_MAX + 1];  /* a network let go of, to report after the handler */

static void wifi_changed(fswifi *w, void *u)
{
    (void)u;
    printf("WIFI %s %d\n", w->enabled ? "on" : "off", w->n);
    if (w->network[0] && (!w->enabled || fswifi_find(w, w->network) < 0)) {
        strcpy(wifi_left, w->network);  /* (as the radio would: it lets go of a removed network) */
        fswifi_link(w, NULL, NULL, 0);
    }
}

/* events of the radio's own, raised between handlers (as the ESP port's queue does) */
static void wifi_events(void)
{
    if (wifi_left[0]) {
        fs_value v[2];
        v[0] = fs_cstr(wifi_left);
        v[1] = fs_int(8);               /* "deauth: leaving" */
        fsdev_post(&dev, "wifi_disconnected", v, 2);
        wifi_left[0] = 0;
    }
}

static const fswifi_port wifi_port = {kv_set, kv_get, wifi_changed, NULL, NULL};

static void sim_wifi(char *w)
{
    char ssid[FSWIFI_SSID_MAX + 1], ip[16];
    fs_value v[2];
    int rssi = 0, reason = 0;
    if (sscanf(w, "wifi-up %32s %15s %d", ssid, ip, &rssi) == 3) {
        fswifi_link(&wifi, ssid, ip, rssi);
        v[0] = fs_cstr(ssid);
        v[1] = fs_cstr(ip);
        fsdev_post(&dev, "wifi_connected", v, 2);
    } else if (sscanf(w, "wifi-down %d", &reason) == 1 && wifi.network[0]) {
        strcpy(ssid, wifi.network);
        fswifi_link(&wifi, NULL, NULL, 0);
        v[0] = fs_cstr(ssid);
        v[1] = fs_int(reason);
        fsdev_post(&dev, "wifi_disconnected", v, 2);
    }
}

/* ---- the sim board's HTTP: printed, and answered by "sim http-..." lines ---- */
static int http_online(void *u)
{
    (void)u;
    return wifi.network[0] != 0;
}

static int http_start(fshttp *h, const fshttp_req *r, void *u)
{
    const char *l = r->headers;
    (void)h; (void)u;
    printf("HTTP %d %s %s\n", r->id, r->method, r->url);
    while (l && *l) {
        const char *e = strchr(l, '\n');
        printf("HTTP-HEADER %.*s\n", (int)(e - l), l);
        l = e + 1;
    }
    if (r->body)
        printf("HTTP-BODY %s (%s)\n", r->body, r->content_type);
    return 0;
}

static const fshttp_port http_port = {http_start, http_online, NULL, NULL};

static void sim_http(char *w)
{
    int id = 0, status = 0, at = 0;
    char type[128];
    if (sscanf(w, "http-reply %d %d %127s %n", &id, &status, type, &at) == 3) {
        char *body = w + at;
        size_t n = strlen(body);
        uint8_t *file = NULL;
        while (n && (body[n - 1] == '\n' || body[n - 1] == '\r'))
            n--;
        body[n] = 0;
        if (body[0] == '@' && (file = read_all(body + 1, &n)) == NULL) {
            printf("#FN sim cannot read %s\n", body + 1);
            return;
        }
        fshttp_answer(&http, id, status, fshttp_is_json(type), file ? (const char *)file : body, n);
        free(file);
    } else if (sscanf(w, "http-fail %d %d", &id, &status) == 2) {
        fshttp_answer(&http, id, status, 0, NULL, 0);
    }
}

static void booting(void *u)
{
    (void)u;
    fsble_reset(&ble);
    fshttp_reset(&http);
}

static void bind_board(fs_vm *vm, void *u)
{
    (void)u;
    fsble_bind(&ble, vm);
    fswifi_bind(&wifi, vm);
    fshttp_bind(&http, vm);
    fs_bind(vm, "led", x_led);
    fs_bind(vm, "gpio_write", x_gpio_write);
    fs_bind(vm, "gpio_read", x_gpio_read);
    fs_bind(vm, "gpio_watch", x_gpio_watch);
    fs_bind(vm, "adc_mv", x_adc_mv);
    fs_bind(vm, "deep_sleep", x_deep_sleep);
    fs_set_clock(vm, clock_ms);
}

static const fsdev_port port = {"sim", con_write, slot_begin, slot_write, slot_image, kv_set, kv_get, bind_board, NULL,
                                booting, "flowscript-sim", NULL};

/* "sim ble-..." lines: what a peer does */
static void sim_ble(char *w)
{
    char a[64], b[128], name[64];
    uint8_t data[FSBLE_VALUE_MAX];
    char text[FSBLE_VALUE_MAX + 1];
    fs_value v[4];
    int x = 0, y = 0;
    long n;
    a[0] = b[0] = name[0] = 0;
    if (sscanf(w, "ble-connect %d %63s", &x, a) == 2) {
        v[0] = fs_int(x);
        v[1] = fs_cstr(a);
        fsdev_post(&dev, "ble_connected", v, 2);
    } else if (sscanf(w, "ble-disconnect %d %d", &x, &y) == 2) {
        v[0] = fs_int(x);
        v[1] = fs_int(y);
        fsdev_post(&dev, "ble_disconnected", v, 2);
    } else if (sscanf(w, "ble-write %d %127s", &x, b) >= 1) {      /* (no HEX: an empty value) */
        int32_t value = 0;
        if ((n = fst_unhex(b, data, sizeof data)) < 0 ||
            fsble_written(&ble, x, data, (size_t)n, &value, text, sizeof text) < 0) {
            printf("BLE write refused\n");
            return;
        }
        v[0] = fs_int(x);
        v[1] = fs_int(value);
        v[2] = fs_cstr(text);
        fsdev_post(&dev, "ble_written", v, 3);
    } else if (sscanf(w, "ble-read %d", &x) == 1) {
        n = (long)fsble_value(&ble, x, data, sizeof data);
        printf("BLE value %d ", x);
        hex(data, (size_t)n);
        printf("\n");
    } else if (sscanf(w, "ble-found %63s %d %63[^\n]", a, &x, name) >= 2) {
        v[0] = fs_cstr(a);
        v[1] = fs_cstr(name);
        v[2] = fs_int(x);
        fsdev_post(&dev, "ble_found", v, 3);
    } else if (sscanf(w, "ble-scan-done %d", &x) == 1) {
        v[0] = fs_int(x);
        fsdev_post(&dev, "ble_scan_done", v, 1);
    } else if (sscanf(w, "ble-value %d %63s %127s", &x, a, b) == 3) {
        if ((n = fst_unhex(b, data, sizeof data)) < 0)
            return;
        fsble_text(data, (size_t)n, text, sizeof text);
        v[0] = fs_int(x);
        v[1] = fs_cstr(a);
        v[2] = fs_int(fsble_number(data, (size_t)n));
        v[3] = fs_cstr(text);
        fsdev_post(&dev, "ble_value", v, 4);
    } else if (sscanf(w, "ble-failed %d %63s %d", &x, a, &y) == 3) {
        v[0] = fs_int(x);
        v[1] = fs_cstr(a);
        v[2] = fs_int(y);
        fsdev_post(&dev, "ble_failed", v, 3);
    }
}

/* deep_sleep: snapshot, "reboot", resume with wake(1) */
static void maybe_sleep(void)
{
    uint8_t snap[8192];
    int n;
    fs_value cause = fs_int(1);
    if (sleep_ms < 0)
        return;
    n = fs_snapshot(&dev.vm, snap, sizeof snap);
    printf("#FN sleep %d\n", sleep_ms);
    now_ms += sleep_ms;
    sleep_ms = -1;
    memset(gpio_watched, 0, sizeof gpio_watched);
    fsble_reset(&ble);                  /* the radio is off after deep sleep (RAM is gone) */
    fshttp_reset(&http);
    fsdev_init(&dev, &port, builtin, builtin_len);
    printf("#FN woke %s\n", fsdev_start(&dev, n > 0 && n <= (int)sizeof snap ? snap : NULL, n > 0 ? (size_t)n : 0));
    fsdev_post(&dev, "wake", &cause, 1);
    fflush(stdout);
}

/* a console line: a request or "sim ..."; 0 for "sim quit" */
static int console_line(char *line)
{
    char *w = line;
    if (fsdev_line(&dev, line)) {
        wifi_events();
        fshttp_poll(&http);
        maybe_sleep();
        return 1;
    }
    if (strncmp(w, "sim ", 4))
        return 1;
    w += 4;
    if (!strncmp(w, "tick ", 5)) {
        long ms = strtol(w + 5, NULL, 10);
        now_ms += ms;
        fsdev_tick(&dev, (int32_t)ms);
    } else if (!strncmp(w, "button ", 7)) {
        fs_value v = fs_bool(atoi(w + 7));
        fsdev_post(&dev, "button", &v, 1);
    } else if (!strncmp(w, "gpio ", 5)) {
        int pin = -1, level = 0;
        sscanf(w + 5, "%d %d", &pin, &level);
        if (pin >= 0 && pin < 64) {
            gpio_in[pin] = level;
            if (gpio_watched[pin]) {
                fs_value v[2];
                v[0] = fs_int(pin);
                v[1] = fs_int(level);
                fsdev_post(&dev, "gpio", v, 2);
            }
        }
    } else if (!strncmp(w, "adc ", 4)) {
        int ch = -1, mv = 0;
        sscanf(w + 4, "%d %d", &ch, &mv);
        if (ch >= 0 && ch < 16)
            adc[ch] = mv;
    } else if (!strncmp(w, "ble-", 4)) {
        sim_ble(w);
    } else if (!strncmp(w, "wifi-", 5)) {
        sim_wifi(w);
    } else if (!strncmp(w, "http-", 5)) {
        sim_http(w);
    } else if (!strncmp(w, "quit", 4)) {
        return 0;
    }
    wifi_events();
    fshttp_poll(&http);
    maybe_sleep();
    printf("#FN sim ok\n");
    fflush(stdout);
    return 1;
}

/* ---- the network (--listen PORT): fsdev's requests over TCP, after the token ---- */
static int listen_fd = -1;
static char client_buf[FSDEV_LINE_MAX + 64];
static size_t client_len;

static void client_close(void)
{
    if (client_fd >= 0)
        close(client_fd);
    client_fd = -1;
    client_authed = 0;
    client_len = 0;
    replying = REPLY_ALL;
}

static int listen_on(int port_no)
{
    struct sockaddr_in a;
    int one = 1;
    if ((listen_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
        return -1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port_no);
    if (bind(listen_fd, (struct sockaddr *)&a, sizeof a) || listen(listen_fd, 1))
        return -1;
    return 0;
}

/* bytes from the client: whole lines go to fsdev_remote_line; answers go back to it alone */
static void client_bytes(const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n && client_fd >= 0; i++) {
        if (b[i] != '\n') {
            if (client_len < sizeof client_buf - 1)
                client_buf[client_len++] = b[i];
            continue;
        }
        client_buf[client_len] = 0;
        client_len = 0;
        replying = REPLY_CLIENT;
        if (fsdev_remote_line(&dev, client_buf, &client_authed) < 0) {
            client_close();             /* a wrong token: the connection ends */
            return;
        }
        replying = REPLY_ALL;
        wifi_events();
        fshttp_poll(&http);
        maybe_sleep();
    }
}

static int loop(void)
{
    static char buf[FSDEV_LINE_MAX + 64];
    size_t len = 0;
    for (;;) {
        fd_set r;
        int top = 0, i;
        ssize_t n;
        char chunk[4096];
        FD_ZERO(&r);
        FD_SET(0, &r);
        if (listen_fd >= 0) {
            FD_SET(listen_fd, &r);
            top = listen_fd;
        }
        if (client_fd >= 0) {
            FD_SET(client_fd, &r);
            top = client_fd > top ? client_fd : top;
        }
        if (select(top + 1, &r, NULL, NULL, NULL) < 0)
            return 1;
        if (listen_fd >= 0 && FD_ISSET(listen_fd, &r)) {
            int c = accept(listen_fd, NULL, NULL);
            if (c >= 0 && (client_fd >= 0 || !fsdev_has_token(&dev))) {
                const char *busy = client_fd >= 0 ? "#FR err busy another client is connected\n"
                                                  : "#FR err auth no token set on the device\n";
                put(c, busy, strlen(busy));
                close(c);
            } else if (c >= 0) {
                client_fd = c;
            }
        }
        if (client_fd >= 0 && FD_ISSET(client_fd, &r)) {
            n = read(client_fd, chunk, sizeof chunk);
            if (n <= 0)
                client_close();
            else
                client_bytes(chunk, (size_t)n);
        }
        if (FD_ISSET(0, &r)) {
            n = read(0, chunk, sizeof chunk);
            if (n <= 0)
                return 0;
            for (i = 0; i < n; i++) {
                if (chunk[i] != '\n') {
                    if (len < sizeof buf - 2)
                        buf[len++] = chunk[i];
                    continue;
                }
                buf[len++] = '\n';
                buf[len] = 0;
                len = 0;
                replying = strstr(buf, "#FC ") ? REPLY_CONSOLE : REPLY_ALL;    /* answers: to the console */
                if (!console_line(buf))
                    return 0;
                replying = REPLY_ALL;
            }
        }
    }
}

int main(int argc, char **argv)
{
    int i, listen_port = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--image") && i + 1 < argc) {
            if (!(builtin = read_all(argv[++i], &builtin_len))) {
                fprintf(stderr, "fsdev-sim: cannot read %s\n", argv[i]);
                return 1;
            }
        } else if (!strcmp(argv[i], "--listen") && i + 1 < argc) {
            listen_port = atoi(argv[++i]);
        } else if (!dir) {
            dir = argv[i];
        } else {
            fprintf(stderr, "usage: fsdev-sim DIR [--image BUILTIN.fsb] [--listen PORT]\n");
            return 2;
        }
    }
    if (!dir) {
        fprintf(stderr, "usage: fsdev-sim DIR [--image BUILTIN.fsb] [--listen PORT]\n");
        return 2;
    }
    for (i = 0; i < 64; i++)
        gpio_in[i] = 1;             /* inputs with pull-ups */
    fsble_init(&ble, &ble_port);
    fswifi_init(&wifi, &wifi_port);
    fshttp_init(&http, &http_port, &dev);
    printf("fsdev-sim: board sim\n");
    if (fsdev_init(&dev, &port, builtin, builtin_len) == 0) {
        printf("fsdev-sim: %s\n", fsdev_start(&dev, NULL, 0));
        fshttp_poll(&http);
    } else {
        printf("fsdev-sim: no program\n");
    }
    if (listen_port && listen_on(listen_port)) {
        fprintf(stderr, "fsdev-sim: cannot listen on port %d\n", listen_port);
        return 1;
    }
    if (listen_port)
        printf("fsdev-sim: listening on 127.0.0.1:%d\n", listen_port);
    fflush(stdout);
    return loop();
}

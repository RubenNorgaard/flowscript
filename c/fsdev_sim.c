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
 * deep_sleep(ms) snapshots the program, "reboots" (init again) and resumes it with wake(1),
 * as the ESP port does with RTC memory.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fsdev.h"

static const char *dir;
static int64_t now_ms;
static int gpio_in[64], gpio_watched[64], adc[16], sleep_ms = -1;
static fsdev dev;
static uint8_t *slots[2];
static size_t slot_size[2];
static uint8_t *builtin;
static size_t builtin_len;

static void con_write(const char *s, size_t n, void *u)
{
    (void)u;
    fwrite(s, 1, n, stdout);
    fflush(stdout);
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

static void bind(fs_vm *vm, void *u)
{
    (void)u;
    fs_bind(vm, "led", x_led);
    fs_bind(vm, "gpio_write", x_gpio_write);
    fs_bind(vm, "gpio_read", x_gpio_read);
    fs_bind(vm, "gpio_watch", x_gpio_watch);
    fs_bind(vm, "adc_mv", x_adc_mv);
    fs_bind(vm, "deep_sleep", x_deep_sleep);
    fs_set_clock(vm, clock_ms);
}

static const fsdev_port port = {"sim", con_write, slot_begin, slot_write, slot_image, kv_set, kv_get, bind, NULL};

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
    fsdev_init(&dev, &port, builtin, builtin_len);
    printf("#FN woke %s\n", fsdev_start(&dev, n > 0 && n <= (int)sizeof snap ? snap : NULL, n > 0 ? (size_t)n : 0));
    fsdev_post(&dev, "wake", &cause, 1);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    char line[FSDEV_LINE_MAX + 64];
    int i;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--image") && i + 1 < argc) {
            if (!(builtin = read_all(argv[++i], &builtin_len))) {
                fprintf(stderr, "fsdev-sim: cannot read %s\n", argv[i]);
                return 1;
            }
        } else if (!dir) {
            dir = argv[i];
        } else {
            fprintf(stderr, "usage: fsdev-sim DIR [--image BUILTIN.fsb]\n");
            return 2;
        }
    }
    if (!dir) {
        fprintf(stderr, "usage: fsdev-sim DIR [--image BUILTIN.fsb]\n");
        return 2;
    }
    for (i = 0; i < 64; i++)
        gpio_in[i] = 1;             /* inputs with pull-ups */
    printf("fsdev-sim: board sim\n");
    if (fsdev_init(&dev, &port, builtin, builtin_len) == 0)
        printf("fsdev-sim: %s\n", fsdev_start(&dev, NULL, 0));
    else
        printf("fsdev-sim: no program\n");
    fflush(stdout);
    while (fgets(line, sizeof line, stdin)) {
        char *w = line;
        if (fsdev_line(&dev, line)) {
            maybe_sleep();
            continue;
        }
        if (strncmp(w, "sim ", 4))
            continue;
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
        } else if (!strncmp(w, "quit", 4)) {
            break;
        }
        maybe_sleep();
        printf("#FN sim ok\n");
        fflush(stdout);
    }
    return 0;
}

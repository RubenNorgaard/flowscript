/* The ESP-IDF port of the FlowScript device runtime (see fsdev_esp.h and c/fsdev.h). */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_mac.h"
#include "lwip/sockets.h"
#include "esp_partition.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#else
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#endif

#include "fsble_esp.h"
#include "fsdev.h"
#include "fsdev_esp.h"
#include "fsnet_esp.h"
#include "fswifi_esp.h"
#include "fshttp_esp.h"

#define PART_SUBTYPE 0x40
#define RTC_MAGIC 0x46534e50u           /* "FSNP" */

enum { MSG_LINE, MSG_GPIO, MSG_EVENT, MSG_NET };

typedef struct {
    uint8_t kind;
    uint8_t n;
    int16_t pin, level;
    char *line;                         /* MSG_LINE: heap */
    char event[32];                     /* MSG_EVENT */
    fs_value args[FS_MAX_EVENT_ARGS];
    char *strs;                         /* MSG_EVENT: the str arguments' text (heap) */
    int fd;                             /* MSG_NET: the client (pin: FSNET_OPEN/LINE/CLOSE) */
} msg_t;

static fsdev dev;
static fsdev_port port;
static fsdev_esp_config config;
static QueueHandle_t queue;
static const esp_partition_t *parts[2];
static const void *maps[2];
static esp_partition_mmap_handle_t map_handles[2];
static int mapped[2];
static nvs_handle_t nvs;
static int sleep_pending_ms = -1;
static uint8_t watched[GPIO_NUM_MAX];
static int last_level[GPIO_NUM_MAX];

RTC_DATA_ATTR static uint32_t rtc_magic;
RTC_DATA_ATTR static uint32_t rtc_len;
RTC_DATA_ATTR static uint8_t rtc_snap[CONFIG_FLOWSCRIPT_RTC_SNAPSHOT_BYTES];

/* ---- console and network client ---------------------------------------------------------- */
/* fsdev's output goes to whoever asked: the console or the network client; output of its own
 * (notices, frames) to the console and an authenticated client */
enum { REPLY_ALL, REPLY_CONSOLE, REPLY_CLIENT };
static int replying = REPLY_ALL;
static int net_fd = -1, net_authed;
static char default_name[24];

static void con_write(const char *s, size_t n, void *u)
{
    (void)u;
    if (replying != REPLY_CLIENT) {
        fwrite(s, 1, n, stdout);
        fflush(stdout);
    }
    if (net_fd >= 0 && (replying == REPLY_CLIENT || (replying == REPLY_ALL && net_authed)) &&
        send(net_fd, s, n, 0) < 0)
        shutdown(net_fd, SHUT_RDWR);    /* gone or stuck: the network task closes it */
}

void fsdev_esp_net(int kind, int fd, const char *line)
{
    msg_t m = {.kind = MSG_NET, .pin = (int16_t)kind, .fd = fd};
    if (line && !(m.line = strdup(line)))
        return;
    if (xQueueSend(queue, &m, pdMS_TO_TICKS(1000)) != pdTRUE)
        free(m.line);
}

static void net_msg(msg_t *m)
{
    if (m->pin == FSNET_OPEN) {
        net_fd = m->fd;
        net_authed = 0;
    } else if (m->pin == FSNET_CLOSE) {
        if (net_fd == m->fd) {
            close(net_fd);
            net_fd = -1;
            net_authed = 0;
        }
    } else if (m->fd == net_fd) {
        replying = REPLY_CLIENT;
        if (fsdev_remote_line(&dev, m->line, &net_authed) < 0)
            shutdown(net_fd, SHUT_RDWR);  /* a wrong token: the connection ends */
        replying = REPLY_ALL;
    }
    free(m->line);
}

static void net_changed(void *u)
{
    (void)u;
    fsnet_esp_changed();
}

static void console_init(void)
{
    setvbuf(stdin, NULL, _IONBF, 0);
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t c = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    c.rx_buffer_size = 2 * FSDEV_LINE_MAX;      /* the default 256 drops bytes of a deploy-data line */
    c.tx_buffer_size = 1024;
    usb_serial_jtag_driver_install(&c);
    usb_serial_jtag_vfs_set_rx_line_endings(ESP_LINE_ENDINGS_LF);
    usb_serial_jtag_vfs_use_driver();
#else
    uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 2 * FSDEV_LINE_MAX, 0, 0, NULL, 0);
    uart_vfs_dev_port_set_rx_line_endings(CONFIG_ESP_CONSOLE_UART_NUM, ESP_LINE_ENDINGS_LF);
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
}

/* Whole lines from the console.  (Not fgets: the console's read returns what has arrived so
 * far, and fgets takes a short read for the end of the input, cutting long lines in two.) */
static void reader_task(void *arg)
{
    static char line[FSDEV_LINE_MAX + 64];
    char chunk[128];
    size_t len = 0;
    int overlong = 0, fd = fileno(stdin);
    (void)arg;
    for (;;) {
        int n = read(fd, chunk, sizeof chunk), i;
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        for (i = 0; i < n; i++) {
            char c = chunk[i];
            if (c != '\n') {
                if (len < sizeof line - 1)
                    line[len++] = c;
                else
                    overlong = 1;               /* dropped whole: the host gets no answer */
                continue;
            }
            line[len] = 0;
            if (!overlong && strstr(line, "#FC ")) {
                msg_t m = {.kind = MSG_LINE, .line = strdup(line)};
                if (m.line && xQueueSend(queue, &m, pdMS_TO_TICKS(1000)) != pdTRUE)
                    free(m.line);
            }
            len = 0;
            overlong = 0;
        }
    }
}

/* ---- image slots (partitions fs_a / fs_b) and NVS -------------------------------------------- */
static int slot_begin(int slot, size_t size, void *u)
{
    (void)u;
    if (!parts[slot] || size > parts[slot]->size)
        return -1;
    if (mapped[slot]) {
        esp_partition_munmap(map_handles[slot]);
        mapped[slot] = 0;
    }
    return esp_partition_erase_range(parts[slot], 0, (size + 4095) & ~(size_t)4095) == ESP_OK ? 0 : -1;
}

static int slot_write(int slot, size_t off, const uint8_t *data, size_t n, void *u)
{
    (void)u;
    return parts[slot] && esp_partition_write(parts[slot], off, data, n) == ESP_OK ? 0 : -1;
}

static const uint8_t *slot_image(int slot, size_t len, void *u)
{
    (void)u;
    if (!parts[slot] || len > parts[slot]->size)
        return NULL;
    if (mapped[slot])                   /* map again: the flash may have changed under the cache */
        esp_partition_munmap(map_handles[slot]);
    mapped[slot] = esp_partition_mmap(parts[slot], 0, len, ESP_PARTITION_MMAP_DATA, &maps[slot],
                                      &map_handles[slot]) == ESP_OK;
    return mapped[slot] ? maps[slot] : NULL;
}

static int kv_set(const char *key, const void *data, size_t n, void *u)
{
    (void)u;
    if (n == 0) {                       /* nothing: the key goes */
        esp_err_t err = nvs_erase_key(nvs, key);
        return (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) && nvs_commit(nvs) == ESP_OK ? 0 : -1;
    }
    if (nvs_set_blob(nvs, key, data, n) != ESP_OK)
        return -1;
    return nvs_commit(nvs) == ESP_OK ? 0 : -1;
}

static long kv_get(const char *key, void *data, size_t cap, void *u)
{
    size_t n = 0;
    (void)u;
    if (nvs_get_blob(nvs, key, NULL, &n) != ESP_OK)
        return -1;
    if (n > cap) {
        char *tmp = malloc(n);
        if (!tmp || nvs_get_blob(nvs, key, tmp, &n) != ESP_OK) {
            free(tmp);
            return -1;
        }
        memcpy(data, tmp, cap);
        free(tmp);
        return (long)cap;
    }
    return nvs_get_blob(nvs, key, data, &n) == ESP_OK ? (long)n : -1;
}

/* ---- the board: LED (WS2812 via RMT), GPIO, ADC, deep sleep ------------------------------------ */
static rmt_channel_handle_t led_chan;
static rmt_encoder_handle_t led_enc;

#if CONFIG_FLOWSCRIPT_LED_ACTIVE_LOW
#define LED_OFF_LEVEL 1
#else
#define LED_OFF_LEVEL 0
#endif

static void led_init(void)
{
#if CONFIG_FLOWSCRIPT_LED_GPIO >= 0 && CONFIG_FLOWSCRIPT_LED_PLAIN
    gpio_reset_pin(CONFIG_FLOWSCRIPT_LED_GPIO);
    gpio_set_direction(CONFIG_FLOWSCRIPT_LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(CONFIG_FLOWSCRIPT_LED_GPIO, LED_OFF_LEVEL);
#elif CONFIG_FLOWSCRIPT_LED_GPIO >= 0
    rmt_tx_channel_config_t ch = {
        .gpio_num = CONFIG_FLOWSCRIPT_LED_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,      /* 0.1 us ticks */
        .mem_block_symbols = 48,
        .trans_queue_depth = 2,
    };
    rmt_bytes_encoder_config_t enc = {
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},   /* WS2812: 0.3 / 0.9 us */
        .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3},
        .flags.msb_first = 1,
    };
    esp_err_t err = rmt_new_tx_channel(&ch, &led_chan);
    if (err == ESP_OK)
        err = rmt_new_bytes_encoder(&enc, &led_enc);
    if (err == ESP_OK)
        err = rmt_enable(led_chan);
    if (err != ESP_OK) {
        printf("#FN notice led-unavailable %s\n", esp_err_to_name(err));
        led_chan = NULL;
    }
#endif
}

static int clamp255(int32_t v) { return v < 0 ? 0 : v > 255 ? 255 : (int)v; }

static fs_value x_led(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
#if CONFIG_FLOWSCRIPT_LED_GPIO >= 0 && CONFIG_FLOWSCRIPT_LED_PLAIN
    {   /* a single-colour LED: on if any colour is above 0 */
        int on = a[0].as.i > 0 || a[1].as.i > 0 || a[2].as.i > 0;
        gpio_set_level(CONFIG_FLOWSCRIPT_LED_GPIO, on ? !LED_OFF_LEVEL : LED_OFF_LEVEL);
    }
#endif
    if (led_chan) {
        static uint8_t grb[3];
        rmt_transmit_config_t tx = {.loop_count = 0};
        grb[0] = (uint8_t)clamp255(a[1].as.i);
        grb[1] = (uint8_t)clamp255(a[0].as.i);
        grb[2] = (uint8_t)clamp255(a[2].as.i);
        esp_err_t err = rmt_transmit(led_chan, led_enc, grb, sizeof grb, &tx);
        if (err == ESP_OK)
            err = rmt_tx_wait_all_done(led_chan, 50);
        if (err != ESP_OK)
            printf("#FN notice led-failed %s\n", esp_err_to_name(err));
    }
    return fs_int(0);
}

static int valid_pin(int32_t pin) { return pin >= 0 && pin < GPIO_NUM_MAX && GPIO_IS_VALID_GPIO(pin); }

static fs_value x_gpio_write(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    if (valid_pin(a[0].as.i) && GPIO_IS_VALID_OUTPUT_GPIO(a[0].as.i)) {
        gpio_set_direction(a[0].as.i, GPIO_MODE_OUTPUT);
        gpio_set_level(a[0].as.i, a[1].as.i ? 1 : 0);
    }
    return fs_int(0);
}

static fs_value x_gpio_read(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    if (!valid_pin(a[0].as.i))
        return fs_int(0);
    if (!watched[a[0].as.i]) {
        gpio_set_direction(a[0].as.i, GPIO_MODE_INPUT);
        gpio_set_pull_mode(a[0].as.i, GPIO_PULLUP_ONLY);
    }
    return fs_int(gpio_get_level(a[0].as.i));
}

static void IRAM_ATTR gpio_isr(void *arg)
{
    int pin = (int)(intptr_t)arg;
    BaseType_t woken = pdFALSE;
    msg_t m = {.kind = MSG_GPIO, .pin = (int16_t)pin, .level = (int16_t)gpio_get_level(pin)};
    xQueueSendFromISR(queue, &m, &woken);
    if (woken)
        portYIELD_FROM_ISR();
}

static void watch(int pin)
{
    gpio_config_t c = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    if (watched[pin])
        return;
    gpio_config(&c);
    last_level[pin] = gpio_get_level(pin);
    gpio_isr_handler_add(pin, gpio_isr, (void *)(intptr_t)pin);
    watched[pin] = 1;
}

static fs_value x_gpio_watch(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    if (valid_pin(a[0].as.i) && a[0].as.i != CONFIG_FLOWSCRIPT_BUTTON_GPIO)
        watch(a[0].as.i);
    return fs_int(0);
}

static adc_oneshot_unit_handle_t adc1;
static adc_cali_handle_t adc_cali[10];
static uint16_t adc_ready;              /* bit per configured channel */

static fs_value x_adc_mv(fs_vm *vm, const fs_value *a, int n, void *u)
{
    int ch = a[0].as.i, raw = 0, mv = 0;
    (void)vm; (void)n; (void)u;
    if (ch < 0 || ch >= 10)
        return fs_int(0);
    if (!adc1) {
        adc_oneshot_unit_init_cfg_t uc = {.unit_id = ADC_UNIT_1};
        if (adc_oneshot_new_unit(&uc, &adc1) != ESP_OK)
            return fs_int(0);
    }
    if (!(adc_ready & (1u << ch))) {
        adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
        if (adc_oneshot_config_channel(adc1, ch, &cc) != ESP_OK)
            return fs_int(0);
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
        adc_cali_curve_fitting_config_t cf = {.unit_id = ADC_UNIT_1, .chan = ch, .atten = ADC_ATTEN_DB_12,
                                              .bitwidth = ADC_BITWIDTH_DEFAULT};
        if (adc_cali_create_scheme_curve_fitting(&cf, &adc_cali[ch]) != ESP_OK)
            adc_cali[ch] = NULL;
#endif
        adc_ready |= (uint16_t)(1u << ch);
    }
    if (adc_oneshot_read(adc1, ch, &raw) != ESP_OK)
        return fs_int(0);
    if (!adc_cali[ch] || adc_cali_raw_to_voltage(adc_cali[ch], raw, &mv) != ESP_OK)
        mv = raw * 3300 / 4095;         /* uncalibrated estimate */
    return fs_int(mv);
}

static fs_value x_deep_sleep(fs_vm *vm, const fs_value *a, int n, void *u)
{
    (void)vm; (void)n; (void)u;
    sleep_pending_ms = a[0].as.i < 0 ? 0 : a[0].as.i;
    return fs_int(0);
}

static int64_t clock_ms(fs_vm *vm, void *u)
{
    struct timeval tv;
    (void)vm; (void)u;
    gettimeofday(&tv, NULL);            /* keeps counting through deep sleep (RTC) */
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void bind_board(fs_vm *vm, void *u)
{
    int i;
    (void)u;
    fs_bind(vm, "led", x_led);
    fs_bind(vm, "gpio_write", x_gpio_write);
    fs_bind(vm, "gpio_read", x_gpio_read);
    fs_bind(vm, "gpio_watch", x_gpio_watch);
    fs_bind(vm, "adc_mv", x_adc_mv);
    fs_bind(vm, "deep_sleep", x_deep_sleep);
    fsble_esp_bind(vm);
    fswifi_esp_bind(vm);
    fshttp_esp_bind(vm);
    for (i = 0; i < config.n_externs; i++)
        fs_bind(vm, config.externs[i].name, config.externs[i].fn);
    fs_set_clock(vm, clock_ms);
}

static void booting(void *u)
{
    (void)u;
    fsble_esp_booting();
    fshttp_esp_reset();
}

static void go_to_sleep(void)
{
    int n = fs_snapshot(&dev.vm, rtc_snap, sizeof rtc_snap);
    if (n > 0 && n <= (int)sizeof rtc_snap) {
        rtc_len = (uint32_t)n;
        rtc_magic = RTC_MAGIC;
    } else {
        rtc_magic = 0;
        printf("#FN sleep-nosnapshot %d\n", n);     /* raise CONFIG_FLOWSCRIPT_RTC_SNAPSHOT_BYTES */
    }
    printf("#FN sleep %d\n", sleep_pending_ms);
    fflush(stdout);
    esp_sleep_enable_timer_wakeup((uint64_t)sleep_pending_ms * 1000);
    esp_deep_sleep_start();
}

/* ---- the task ------------------------------------------------------------------------------------ */
static void fs_task(void *arg)
{
    int64_t last = esp_timer_get_time();
    int woke = 0;
    msg_t m;
    (void)arg;
    if (fsdev_init(&dev, &port, config.image, config.image_len) == 0) {
        const char *how;
        if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER && rtc_magic == RTC_MAGIC) {
            how = fsdev_start(&dev, rtc_snap, rtc_len);
            woke = 1;
        } else {
            how = fsdev_start(&dev, NULL, 0);
        }
        rtc_magic = 0;
        printf("#FN start %s\n", how);
        if (woke) {
            fs_value cause = fs_int(1);
            fsdev_post(&dev, "wake", &cause, 1);
        }
    } else {
        printf("#FN start no-program\n");
    }
    for (;;) {
        int64_t now;
        if (xQueueReceive(queue, &m, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (m.kind == MSG_LINE) {
                replying = REPLY_CONSOLE;
                fsdev_line(&dev, m.line);
                replying = REPLY_ALL;
                free(m.line);
            } else if (m.kind == MSG_NET) {
                net_msg(&m);
            } else if (m.kind == MSG_GPIO) {
                if (m.level != last_level[m.pin]) {
                    last_level[m.pin] = m.level;
                    if (m.pin == CONFIG_FLOWSCRIPT_BUTTON_GPIO) {
                        fs_value pressed = fs_bool(m.level == 0);
                        fsdev_post(&dev, "button", &pressed, 1);
                    } else {
                        fs_value v[2] = {fs_int(m.pin), fs_int(m.level)};
                        fsdev_post(&dev, "gpio", v, 2);
                    }
                }
            } else {
                fsdev_post(&dev, m.event, m.args, m.n);
                free(m.strs);
            }
        }
        fshttp_esp_poll();          /* answers raise http_done; the next request starts */
        now = esp_timer_get_time();
        if (now - last >= 1000) {
            int32_t ms = (int32_t)((now - last) / 1000);
            last += (int64_t)ms * 1000;
            fsdev_tick(&dev, ms);
        }
        if (sleep_pending_ms >= 0 && !fs_active(&dev.vm))
            go_to_sleep();
    }
}

esp_err_t fsdev_esp_post(const char *event, const fs_value *args, int n)
{
    msg_t m = {.kind = MSG_EVENT};
    size_t need = 0, at = 0;
    int i;
    if (!queue)
        return ESP_ERR_INVALID_STATE;
    if (n < 0 || n > FS_MAX_EVENT_ARGS || strlen(event) >= sizeof m.event)
        return ESP_ERR_INVALID_ARG;
    for (i = 0; i < n; i++)
        if (args[i].type == FS_STR)
            return ESP_ERR_INVALID_ARG;     /* a VM's string: pass its text, fs_cstr(fs_str(...)) */
        else if (args[i].type == FS_CSTR || args[i].type == FS_JSONTEXT)
            need += strlen(args[i].as.c) + 1;
    strcpy(m.event, event);
    memcpy(m.args, args, sizeof args[0] * (size_t)n);
    m.n = (uint8_t)n;
    if (need) {                         /* the text travels with the event: copied */
        if (!(m.strs = malloc(need)))
            return ESP_ERR_NO_MEM;
        for (i = 0; i < n; i++)
            if (args[i].type == FS_CSTR || args[i].type == FS_JSONTEXT) {
                size_t len = strlen(args[i].as.c) + 1;
                memcpy(m.strs + at, args[i].as.c, len);
                m.args[i].as.c = m.strs + at;
                at += len;
            }
    }
    if (xQueueSend(queue, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(m.strs);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t fsdev_esp_start(const fsdev_esp_config *cfg)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK)
        return err;
    if ((err = nvs_open("flowscript", NVS_READWRITE, &nvs)) != ESP_OK)
        return err;
    config = *cfg;
    parts[0] = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, PART_SUBTYPE, "fs_a");
    parts[1] = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, PART_SUBTYPE, "fs_b");
    port = (fsdev_port){CONFIG_FLOWSCRIPT_BOARD_NAME, con_write, slot_begin, slot_write, slot_image,
                        kv_set, kv_get, bind_board, NULL, booting, default_name, net_changed};
    {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(default_name, sizeof default_name, "flowscript-%02x%02x%02x", mac[3], mac[4], mac[5]);
    }
    queue = xQueueCreate(16, sizeof(msg_t));
    fsble_esp_init();
    fswifi_esp_init(kv_set, kv_get);
    fshttp_esp_init(&dev);
    if (!queue)
        return ESP_ERR_NO_MEM;
    console_init();
    led_init();
    gpio_install_isr_service(0);
    watch(CONFIG_FLOWSCRIPT_BUTTON_GPIO);
    if (xTaskCreate(reader_task, "fs_console", 4096, NULL, cfg->priority, NULL) != pdPASS ||
        xTaskCreate(fs_task, "flowscript", cfg->stack_size, NULL, cfg->priority, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    fsnet_esp_start(&dev, CONFIG_FLOWSCRIPT_BOARD_NAME);    /* once on Wi-Fi: port 4747 and mDNS */
    return ESP_OK;
}

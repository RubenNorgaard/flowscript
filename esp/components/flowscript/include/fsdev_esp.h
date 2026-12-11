/*
 * The FlowScript device runtime on ESP-IDF (esp32c6, esp32c3, esp32s3 dev kits).
 *
 *   extern const uint8_t app_fsb_start[] asm("_binary_app_fsb_start");   // optional built-in program
 *   extern const uint8_t app_fsb_end[]   asm("_binary_app_fsb_end");
 *
 *   void app_main(void) {
 *       fsdev_esp_config cfg = FSDEV_ESP_CONFIG_DEFAULT();
 *       cfg.image = app_fsb_start;
 *       cfg.image_len = app_fsb_end - app_fsb_start;
 *       fsdev_esp_start(&cfg);
 *   }
 *
 * The program runs in its own task.  The console takes `flowscript device --port ...`
 * requests ("#FC ..."): deploy (to the image slot that isn't running, partitions fs_a and
 * fs_b), params (kept in NVS), status, observe ('#FS:' lines for `flowscript view`).
 * The board's externs and events are flowscript/boards/esp32_devkit.fsh: led, gpio_write,
 * gpio_read, gpio_watch, adc_mv, deep_sleep, the ble_* externs (with CONFIG_BT_NIMBLE_ENABLED),
 * the wifi_* externs, http_request; button, gpio, wake, the ble_* and wifi_* events, http_done.  Add your own with
 * cfg.externs, and raise events from your code with fsdev_esp_post().
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "flowscript.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;           /* as the script declares it: extern NAME(...) */
    fs_extern_fn fn;            /* runs in the FlowScript task */
} fsdev_esp_extern;

typedef struct {
    const uint8_t *image;       /* the built-in program, used until one is deployed (NULL: none) */
    size_t image_len;
    const fsdev_esp_extern *externs;   /* the firmware's own externs, besides the board's */
    int n_externs;
    uint32_t stack_size;
    int priority;
} fsdev_esp_config;

#define FSDEV_ESP_CONFIG_DEFAULT() { NULL, 0, NULL, 0, 8192, 5 }

esp_err_t fsdev_esp_start(const fsdev_esp_config *cfg);

/* Raise an event in the script from any task (not from an ISR): int, float, bool, time,
 * text (fs_cstr) and JSON text (fs_jsontext, for a json parameter) arguments (the text is
 * copied, so it need not outlive the call), at most
 * FS_MAX_EVENT_ARGS.  ESP_ERR_INVALID_STATE before fsdev_esp_start, ESP_ERR_TIMEOUT if the
 * queue stays full for 100 ms. */
esp_err_t fsdev_esp_post(const char *event, const fs_value *args, int n);

#ifdef __cplusplus
}
#endif

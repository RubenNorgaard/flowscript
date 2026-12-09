#include "fsdev_esp.h"

extern const uint8_t blink_fsb_start[] asm("_binary_blink_fsb_start");
extern const uint8_t blink_fsb_end[] asm("_binary_blink_fsb_end");

void app_main(void)
{
    fsdev_esp_config cfg = FSDEV_ESP_CONFIG_DEFAULT();
    cfg.image = blink_fsb_start;
    cfg.image_len = (size_t)(blink_fsb_end - blink_fsb_start);
    ESP_ERROR_CHECK(fsdev_esp_start(&cfg));
}

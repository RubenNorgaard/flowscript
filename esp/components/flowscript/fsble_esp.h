/* Bluetooth LE for scripts (fsble_esp.c): what fsdev_esp.c calls. */
#pragma once

#include "flowscript.h"

void fsble_esp_init(void);
void fsble_esp_bind(fs_vm *vm);         /* the ble_* externs (none without CONFIG_BT_NIMBLE_ENABLED) */
void fsble_esp_booting(void);           /* a program boots: its BLE set-up goes */

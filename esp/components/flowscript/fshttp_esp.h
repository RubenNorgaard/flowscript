/* HTTP(S) for scripts (fshttp_esp.c): what fsdev_esp.c calls. */
#pragma once

#include "fsdev.h"

void fshttp_esp_init(fsdev *dev);
void fshttp_esp_bind(fs_vm *vm);        /* http_request */
void fshttp_esp_reset(void);            /* a program boots: forget its requests */
void fshttp_esp_poll(void);             /* on the script's task, between handlers */

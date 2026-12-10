/* Wi-Fi for scripts (fswifi_esp.c): what fsdev_esp.c calls. */
#pragma once

#include <stddef.h>

#include "flowscript.h"

/* Load the list (NVS, through these) and connect if it knows networks. */
void fswifi_esp_init(int (*kv_set)(const char *, const void *, size_t, void *),
                     long (*kv_get)(const char *, void *, size_t, void *));
void fswifi_esp_bind(fs_vm *vm);        /* the wifi_* externs */
int fswifi_esp_online(void);            /* connected, with an IP address */

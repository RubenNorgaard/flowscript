/* The device runtime over Wi-Fi (fsnet_esp.c). */
#pragma once

#include "fsdev.h"

#define FSNET_PORT 4747

enum { FSNET_OPEN, FSNET_LINE, FSNET_CLOSE };

void fsnet_esp_start(fsdev *d, const char *board);
void fsnet_esp_changed(void);           /* the name changed: mDNS again */
/* (fsdev_esp.c) a client came, sent a line, or went: handled on the script's task */
void fsdev_esp_net(int kind, int fd, const char *line);

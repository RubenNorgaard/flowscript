/*
 * The device runtime over Wi-Fi: fsdev's requests on TCP port 4747, and the device's name
 * on mDNS ("NAME.local", service _flowscript._tcp), so `flowscript device --net NAME.local`
 * and `flowscript view app.fs tcp://NAME.local` work as they do over USB.
 *
 * One client at a time.  This task accepts it and reads its lines; the script's task
 * (fsdev_esp.c) checks the token (fsdev_remote_line) and answers it.  A client must give
 * the token first; a device with no token set takes nobody.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "lwip/sockets.h"
#include "mdns.h"

#include "fsdev.h"
#include "fsnet_esp.h"
#include "fswifi_esp.h"

static char name_now[FSDEV_NAME_MAX + 1];
static const char *board_name;
static int mdns_up, service_up;
static fsdev *device;

static void mdns_start(void)
{
    mdns_txt_item_t txt[1] = {{"board", NULL}};
    fsdev_name(device, name_now, sizeof name_now);
    if (!mdns_up) {
        if (mdns_init() != ESP_OK) {
            printf("#FN net-error mdns did not start\n");
            return;
        }
        mdns_up = 1;
    }
    mdns_hostname_set(name_now);
    mdns_instance_name_set(name_now);
    txt[0].value = board_name;
    if (service_up)
        mdns_service_remove("_flowscript", "_tcp");
    service_up = mdns_service_add(name_now, "_flowscript", "_tcp", FSNET_PORT, txt, 1) == ESP_OK;
}

void fsnet_esp_changed(void)
{
    if (mdns_up)
        mdns_start();               /* a new name */
}

static void say(int fd, const char *s)
{
    (void)send(fd, s, strlen(s), 0);
}

static void net_task(void *arg)
{
    struct sockaddr_in a;
    static char buf[FSDEV_LINE_MAX + 64];
    int lfd, cfd = -1, one = 1;
    size_t len = 0;
    (void)arg;
    while (!fswifi_esp_online())    /* lwIP is up once Wi-Fi has connected */
        vTaskDelay(pdMS_TO_TICKS(1000));
    mdns_start();
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(FSNET_PORT);
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof a) || listen(lfd, 2)) {
        printf("#FN net-error cannot listen on port %d\n", FSNET_PORT);
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        fd_set r;
        int top = lfd;
        FD_ZERO(&r);
        FD_SET(lfd, &r);
        if (cfd >= 0) {
            FD_SET(cfd, &r);
            top = cfd > lfd ? cfd : lfd;
        }
        if (select(top + 1, &r, NULL, NULL, NULL) < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (FD_ISSET(lfd, &r)) {
            int c = accept(lfd, NULL, NULL);
            if (c >= 0) {
                if (cfd >= 0) {
                    say(c, "#FR err busy another client is connected\n");
                    close(c);
                } else if (!fsdev_has_token(device)) {
                    say(c, "#FR err auth no token set on the device\n");
                    close(c);
                } else {
                    struct timeval tv = {.tv_sec = 2};
                    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    cfd = c;
                    len = 0;
                    fsdev_esp_net(FSNET_OPEN, cfd, NULL);
                }
            }
        }
        if (cfd >= 0 && FD_ISSET(cfd, &r)) {
            char chunk[256];
            int n = recv(cfd, chunk, sizeof chunk, 0), i;
            if (n <= 0) {
                fsdev_esp_net(FSNET_CLOSE, cfd, NULL);  /* (the script's task closes it) */
                cfd = -1;
                continue;
            }
            for (i = 0; i < n; i++) {
                if (chunk[i] == '\r')
                    continue;
                if (chunk[i] != '\n') {
                    if (len < sizeof buf - 1)
                        buf[len++] = chunk[i];
                    continue;
                }
                buf[len] = 0;
                len = 0;
                if (strstr(buf, "#FC "))
                    fsdev_esp_net(FSNET_LINE, cfd, buf);
            }
        }
    }
}

void fsnet_esp_start(fsdev *d, const char *board)
{
    device = d;
    board_name = board;
    xTaskCreate(net_task, "fs_net", 4096, NULL, 4, NULL);
}

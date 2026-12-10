/*
 * fswifi - Wi-Fi for FlowScript scripts on a device (the wifi_* externs of the board profile,
 * flowscript/boards/esp32_devkit.fsh).
 *
 * The device keeps a list of up to FSWIFI_MAX networks (SSID and password) in its key-value
 * store, so it survives reboots, deploys and deep sleep.  While Wi-Fi is enabled (the
 * default; also kept) and the list isn't empty, the port's radio connects on its own to the
 * strongest known network in range, and again whenever the connection drops, whatever the
 * program does.  A script changes the list and is told of connections with the events
 * wifi_connected and wifi_disconnected.
 *
 * Portable: this file keeps the list and binds the externs; a port drives the radio (the
 * ESP-IDF port in esp/components/flowscript, the desktop simulator c/fsdev_sim.c).
 */
#ifndef FSWIFI_H
#define FSWIFI_H

#include <stddef.h>
#include <stdint.h>

#include "flowscript.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FSWIFI_MAX
#define FSWIFI_MAX 10
#endif
#define FSWIFI_SSID_MAX 32
#define FSWIFI_PASS_MAX 64

typedef struct {
    char ssid[FSWIFI_SSID_MAX + 1];
    char password[FSWIFI_PASS_MAX + 1];
} fswifi_net;

typedef struct fswifi fswifi;

typedef struct {
    /* the key-value store (as fsdev_port's): the list is kept under the key "wifi" */
    int (*kv_set)(const char *key, const void *data, size_t n, void *user);
    long (*kv_get)(const char *key, void *data, size_t cap, void *user);
    /* the list or w->enabled changed: connect, disconnect, or look for another network */
    void (*changed)(fswifi *w, void *user);
    /* the list is shared with the radio's task: lock(1) ... lock(0) (NULL: one task) */
    void (*lock)(int on, void *user);
    void *user;
} fswifi_port;

struct fswifi {
    const fswifi_port *port;
    int enabled;
    int n;
    fswifi_net nets[FSWIFI_MAX];
    /* the link, set by the port with fswifi_link */
    char network[FSWIFI_SSID_MAX + 1];
    char ip[16];
    int32_t rssi;
};

/* Load the list (enabled, and empty, if there is none). */
void fswifi_init(fswifi *w, const fswifi_port *port);
/* Bind the wifi_* externs (fs_bind); one fswifi per device. */
void fswifi_bind(fswifi *w, fs_vm *vm);

/* For the port: the known network called ssid, -1 if none.  (Under lock.) */
int fswifi_find(const fswifi *w, const char *ssid);
/* For the port: connected to ssid with this address ("" / NULL: not connected). */
void fswifi_link(fswifi *w, const char *ssid, const char *ip, int32_t rssi);

#ifdef __cplusplus
}
#endif
#endif

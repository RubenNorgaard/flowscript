/*
 * Wi-Fi for scripts on ESP-IDF: the radio under c/fswifi.c (the wifi_* externs of
 * flowscript/boards/esp32_devkit.fsh).
 *
 * The list of networks lives in NVS (fswifi.c keeps it).  While Wi-Fi is enabled and the
 * list isn't empty, this connects on its own: scan, pick the strongest known network,
 * connect; when the connection drops or no known network is in range, scan again after a
 * pause that grows from 2 s to a minute.  It starts at power-up, before any program runs.
 * All of it runs on the default event loop's task and esp_timer's; the script's task only
 * changes the list and calls changed().
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "fsdev_esp.h"
#include "fswifi.h"
#include "fswifi_esp.h"

#define SCAN_MAX 24
#define RETRY_FIRST_MS 2000
#define RETRY_MAX_MS 60000

ESP_EVENT_DEFINE_BASE(FSWIFI_EVENT);    /* changed() -> reconsider() */

static fswifi wifi;
static void reconsider(void *arg, esp_event_base_t base, int32_t id, void *data);
static SemaphoreHandle_t mutex;
static esp_timer_handle_t retry_timer;
static int radio_up;                /* esp_wifi_start'ed */
static int scanning, linking;       /* a scan / a connection attempt is under way */
static int connected;               /* associated (an IP may not have come yet) */
static int32_t retry_ms = RETRY_FIRST_MS;
static char trying[FSWIFI_SSID_MAX + 1];

static void lock(int on, void *u)
{
    (void)u;
    if (on)
        xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
    else
        xSemaphoreGiveRecursive(mutex);
}

static int wanted(void)
{
    int w;
    lock(1, NULL);
    w = wifi.enabled && wifi.n > 0;
    lock(0, NULL);
    return w;
}

static void scan(void)
{
    wifi_scan_config_t c = {.show_hidden = true};
    if (!radio_up || scanning || linking || connected || !wanted())
        return;
    if (esp_wifi_scan_start(&c, false) == ESP_OK)
        scanning = 1;
    else
        esp_timer_start_once(retry_timer, (uint64_t)retry_ms * 1000);
}

static void later(void)
{
    esp_timer_stop(retry_timer);
    esp_timer_start_once(retry_timer, (uint64_t)retry_ms * 1000);
    retry_ms = retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : retry_ms * 2;
}

static void retry(void *arg)
{
    (void)arg;
    scan();
}

/* the scan is done: connect to the strongest known network in it */
static void pick(void)
{
    static wifi_ap_record_t recs[SCAN_MAX];
    uint16_t n = SCAN_MAX;
    wifi_config_t c;
    int i, best = -1, k = -1;
    scanning = 0;
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK)
        n = 0;
    memset(&c, 0, sizeof c);
    lock(1, NULL);
    for (i = 0; i < n; i++) {       /* (sorted by signal, strongest first) */
        int j = fswifi_find(&wifi, (const char *)recs[i].ssid);
        if (j >= 0 && (best < 0 || recs[i].rssi > recs[best].rssi)) {
            best = i;
            k = j;
        }
    }
    if (best >= 0 && wifi.enabled) {
        memcpy(c.sta.ssid, wifi.nets[k].ssid, strlen(wifi.nets[k].ssid));
        memcpy(c.sta.password, wifi.nets[k].password, strlen(wifi.nets[k].password));
        c.sta.threshold.authmode = wifi.nets[k].password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
        c.sta.pmf_cfg.capable = true;
        c.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        memcpy(c.sta.bssid, recs[best].bssid, 6);
        c.sta.bssid_set = true;
        strcpy(trying, wifi.nets[k].ssid);
    }
    lock(0, NULL);
    if (best < 0) {
        later();                    /* no known network in range: look again */
        return;
    }
    if (esp_wifi_set_config(WIFI_IF_STA, &c) == ESP_OK && esp_wifi_connect() == ESP_OK)
        linking = 1;
    else
        later();
}

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    switch (id) {
    case WIFI_EVENT_STA_START:
        retry_ms = RETRY_FIRST_MS;
        scan();
        if (!scanning && !linking && !connected && wanted())
            later();                /* (the scan couldn't start yet: try again shortly) */
        break;
    case WIFI_EVENT_SCAN_DONE:
        pick();
        break;
    case WIFI_EVENT_STA_CONNECTED:
        connected = 1;
        linking = 0;
        break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        wifi_event_sta_disconnected_t *d = data;
        char ssid[FSWIFI_SSID_MAX + 1];
        int was;
        connected = linking = 0;
        lock(1, NULL);
        was = wifi.network[0] != 0;
        strcpy(ssid, was ? wifi.network : trying);
        lock(0, NULL);
        fswifi_link(&wifi, NULL, NULL, 0);
        if (was) {
            fs_value v[2] = {fs_cstr(ssid), fs_int(d->reason)};
            fsdev_esp_post("wifi_disconnected", v, 2);
            retry_ms = RETRY_FIRST_MS;
        } else {
            printf("#FN wifi-failed %s %d\n", ssid, d->reason);  /* e.g. 15: a wrong password */
        }
        if (wanted())
            later();
        break;
    }
    default:
        break;
    }
}

static void on_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ip_event_got_ip_t *e = data;
    wifi_ap_record_t ap;
    char ip[16];
    fs_value v[2];
    (void)arg; (void)base;
    if (id != IP_EVENT_STA_GOT_IP)
        return;
    snprintf(ip, sizeof ip, IPSTR, IP2STR(&e->ip_info.ip));
    fswifi_link(&wifi, trying, ip, esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0);
    retry_ms = RETRY_FIRST_MS;
    v[0] = fs_cstr(trying);
    v[1] = fs_cstr(ip);
    fsdev_esp_post("wifi_connected", v, 2);
}

static int bring_up(void)
{
    static int inited;
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err;
    if (!inited) {
        if ((err = esp_netif_init()) != ESP_OK)
            return err;
        err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
            return err;
        esp_netif_create_default_wifi_sta();
        if ((err = esp_wifi_init(&cfg)) != ESP_OK)
            return err;
        esp_log_level_set("wifi", ESP_LOG_ERROR);       /* (its warnings fill the console) */
        esp_wifi_set_storage(WIFI_STORAGE_RAM);     /* the list is fswifi's, in its own NVS key */
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip, NULL);
        esp_event_handler_register(FSWIFI_EVENT, ESP_EVENT_ANY_ID, reconsider, NULL);
        esp_wifi_set_mode(WIFI_MODE_STA);
        inited = 1;
    }
    radio_up = 1;                   /* (before: STA_START may be handled before esp_wifi_start returns) */
    if ((err = esp_wifi_start()) != ESP_OK)
        radio_up = 0;
    return err;
}

/* the list or enabled changed: on the event loop's task, with the radio's other events */
static void reconsider(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    fswifi *w = &wifi;
    int leave;
    (void)arg; (void)base; (void)id; (void)data;
    lock(1, NULL);
    leave = w->network[0] && (!w->enabled || fswifi_find(w, w->network) < 0);
    if (!leave && linking && fswifi_find(w, trying) < 0)
        leave = 1;                  /* (still connecting to a network just removed) */
    lock(0, NULL);
    if (!wanted()) {
        if (radio_up) {
            esp_timer_stop(retry_timer);
            esp_wifi_disconnect();
            esp_wifi_stop();        /* off: the radio sleeps (the disconnected event still comes) */
            radio_up = scanning = linking = 0;
        }
        return;
    }
    if (!radio_up) {
        if (bring_up() != ESP_OK)
            printf("#FN wifi-error the radio did not start\n");
        return;                     /* STA_START scans */
    }
    if (leave) {
        esp_wifi_disconnect();      /* the disconnected event looks for another */
        return;
    }
    if (!connected && !linking && !scanning) {
        retry_ms = RETRY_FIRST_MS;
        esp_timer_stop(retry_timer);
        scan();                     /* a new network may be in range now */
    }
}

/* (the script's task) */
static void changed(fswifi *w, void *u)
{
    static int loop;
    (void)w; (void)u;
    if (!loop) {                    /* the first time: the radio, its event loop and handlers */
        if (!wanted())
            return;
        if (bring_up() != ESP_OK) {
            printf("#FN wifi-error the radio did not start\n");
            return;
        }
    }
    loop = 1;
    esp_event_post(FSWIFI_EVENT, 0, NULL, 0, pdMS_TO_TICKS(100));
}

static const fswifi_port port_template = {NULL, NULL, changed, lock, NULL};
static fswifi_port port;

void fswifi_esp_init(int (*kv_set)(const char *, const void *, size_t, void *),
                     long (*kv_get)(const char *, void *, size_t, void *))
{
    esp_timer_create_args_t t = {.callback = retry, .name = "fs_wifi"};
    mutex = xSemaphoreCreateRecursiveMutex();
    esp_timer_create(&t, &retry_timer);
    port = port_template;
    port.kv_set = kv_set;
    port.kv_get = kv_get;
    fswifi_init(&wifi, &port);
    if (wanted() && bring_up() != ESP_OK)    /* known networks: connect, before any program runs */
        printf("#FN wifi-error the radio did not start\n");
}

void fswifi_esp_bind(fs_vm *vm) { fswifi_bind(&wifi, vm); }

int fswifi_esp_online(void)
{
    int on;
    lock(1, NULL);
    on = wifi.ip[0] != 0;
    lock(0, NULL);
    return on;
}

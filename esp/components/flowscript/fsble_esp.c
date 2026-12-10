/*
 * Bluetooth LE for scripts on ESP-IDF, with NimBLE: the radio under c/fsble.c (the ble_*
 * externs of flowscript/boards/esp32_devkit.fsh).
 *
 * The script's task calls the externs; NimBLE's host task runs the radio.  Everything that
 * changes the radio's set-up (the GATT table, advertising) runs on the host task: apply()
 * only marks what changed and wakes it.  The GATT table can only change while nothing is
 * connected, advertising or scanning, so a new table first ends those.
 * NimBLE starts the first time a script uses Bluetooth; a script that doesn't, costs nothing.
 */
#include "sdkconfig.h"

#if CONFIG_BT_NIMBLE_ENABLED

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "host/ble_esp_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "fsble.h"
#include "fsble_esp.h"
#include "fsdev_esp.h"

/* NimBLE adds to these on every ble_gatts_count_cfg and zeroes them only in ble_gatts_stop */
extern uint16_t ble_hs_max_attrs, ble_hs_max_services, ble_hs_max_client_configs;

#define MAX_CONNS CONFIG_BT_NIMBLE_MAX_CONNECTIONS
#define PEER_CHARS 24
#define SEEN_MAX 24

static fsble ble;
static SemaphoreHandle_t mutex, synced;
static int started, ready;
static uint8_t own_addr_type;
static struct ble_npl_event wake_ev;

/* what the host task still has to do (under the mutex) */
static int gatt_dirty, adv_dirty;

/* ---- the GATT table, built from ble (static: NimBLE keeps pointers into it) ---------------- */
static struct ble_gatt_svc_def svc_defs[FSBLE_MAX_SERVICES + 1];
static struct ble_gatt_chr_def chr_defs[FSBLE_MAX_CHARS + FSBLE_MAX_SERVICES];
static ble_uuid_any_t svc_uuids[FSBLE_MAX_SERVICES], chr_uuids[FSBLE_MAX_CHARS];
static uint16_t val_handles[FSBLE_MAX_CHARS];
static int n_registered;            /* characteristics in the table NimBLE has */

/* ---- connections ----------------------------------------------------------------------------- */
typedef struct {
    char uuid[FSBLE_UUID_LEN + 1];
    uint16_t def, val, end, cccd;
    uint8_t props;
} peer_char;

typedef struct {
    int used, central;              /* central: this device connected to it (ble_connect) */
    uint16_t handle;
    int n_chars, discovered;
    peer_char chars[PEER_CHARS];
    char pending_uuid[FSBLE_UUID_LEN + 1];  /* the subscription waiting for its CCCD */
    int pending_on;
} conn_t;

static conn_t conns[MAX_CONNS];

/* scanning */
static int scan_found;
static char scan_prefix[FSBLE_NAME_MAX + 1];
static struct {
    ble_addr_t addr;
    int reported;
} seen[SEEN_MAX];
static int n_seen;

static void lock(int on, void *u)
{
    (void)u;
    if (on)
        xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
    else
        xSemaphoreGiveRecursive(mutex);
}

static void addr_text(const ble_addr_t *a, char out[18])
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a->val[5], a->val[4], a->val[3], a->val[2], a->val[1],
             a->val[0]);
}

static int parse_addr(const char *s, ble_addr_t *a)
{
    unsigned v[6];
    int i;
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
        return -1;
    for (i = 0; i < 6; i++)
        a->val[5 - i] = (uint8_t)v[i];
    a->type = BLE_ADDR_PUBLIC;
    for (i = 0; i < n_seen; i++)    /* a scan told us its type */
        if (!memcmp(seen[i].addr.val, a->val, 6))
            a->type = seen[i].addr.type;
    return 0;
}

static conn_t *conn_of(uint16_t handle)
{
    int i;
    for (i = 0; i < MAX_CONNS; i++)
        if (conns[i].used && conns[i].handle == handle)
            return &conns[i];
    return NULL;
}

static conn_t *conn_new(uint16_t handle, int central)
{
    int i;
    for (i = 0; i < MAX_CONNS; i++)
        if (!conns[i].used) {
            memset(&conns[i], 0, sizeof conns[i]);
            conns[i].used = 1;
            conns[i].handle = handle;
            conns[i].central = central;
            return &conns[i];
        }
    return NULL;
}

static int n_conns(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_CONNS; i++)
        n += conns[i].used;
    return n;
}

static void uuid_of(const ble_uuid_t *u, char out[FSBLE_UUID_LEN + 1])
{
    uint8_t b[16];
    if (u->type == BLE_UUID_TYPE_16) {
        uint16_t v = BLE_UUID16(u)->value;
        b[0] = (uint8_t)v;
        b[1] = (uint8_t)(v >> 8);
        fsble_uuid_text(b, 2, out);
    } else if (u->type == BLE_UUID_TYPE_128) {
        fsble_uuid_text(BLE_UUID128(u)->value, 16, out);
    } else {
        out[0] = 0;
    }
}

static int to_uuid(const char *text, ble_uuid_any_t *u)
{
    uint8_t b[16];
    int n = fsble_uuid_bytes(text, b);
    if (n == 2) {
        u->u16.u.type = BLE_UUID_TYPE_16;
        u->u16.value = (uint16_t)(b[0] | b[1] << 8);
        return 0;
    }
    if (n == 16) {
        u->u128.u.type = BLE_UUID_TYPE_128;
        memcpy(u->u128.value, b, 16);
        return 0;
    }
    return -1;
}

/* ---- events for the script ----------------------------------------------------------------------- */
static void post(const char *event, const fs_value *args, int n)
{
    if (fsdev_esp_post(event, args, n) != ESP_OK)
        printf("#FN ble-dropped %s\n", event);
}

static void post_value(uint16_t conn, const char *uuid, const uint8_t *data, size_t n)
{
    char text[FSBLE_VALUE_MAX + 1];
    fs_value v[4];
    fsble_text(data, n, text, sizeof text);
    v[0] = fs_int(conn);
    v[1] = fs_cstr(uuid);
    v[2] = fs_int(fsble_number(data, n));
    v[3] = fs_cstr(text);
    post("ble_value", v, 4);
}

static void post_failed(uint16_t conn, const char *uuid, int code)
{
    fs_value v[3] = {fs_int(conn), fs_cstr(uuid), fs_int(code)};
    post("ble_failed", v, 3);
}

/* ---- the peripheral: characteristic access ------------------------------------------------------ */
static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    int ch = (int)(intptr_t)arg;
    uint8_t buf[FSBLE_VALUE_MAX];
    (void)attr;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        size_t n;
        lock(1, NULL);
        n = fsble_value(&ble, ch, buf, sizeof buf);
        lock(0, NULL);
        return os_mbuf_append(ctxt->om, buf, n) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        char text[FSBLE_VALUE_MAX + 1];
        uint16_t n = 0;
        int32_t value = 0;
        int rc;
        fs_value v[3];
        if (OS_MBUF_PKTLEN(ctxt->om) > sizeof buf)
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &n))
            return BLE_ATT_ERR_UNLIKELY;
        lock(1, NULL);
        rc = fsble_written(&ble, ch, buf, n, &value, text, sizeof text);
        lock(0, NULL);
        if (rc < 0)
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        v[0] = fs_int(ch);
        v[1] = fs_int(value);
        v[2] = fs_cstr(text);
        post("ble_written", v, 3);
        (void)conn;
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

/* the table for what ble holds now (under the mutex) */
static int build_table(void)
{
    int s, k, c = 0;
    memset(svc_defs, 0, sizeof svc_defs);
    memset(chr_defs, 0, sizeof chr_defs);
    for (s = 0; s < ble.n_services; s++) {
        if (to_uuid(ble.services[s].uuid, &svc_uuids[s]))
            return -1;
        svc_defs[s].type = BLE_GATT_SVC_TYPE_PRIMARY;
        svc_defs[s].uuid = &svc_uuids[s].u;
        svc_defs[s].characteristics = &chr_defs[c];
        for (k = 0; k < ble.n_chars; k++) {
            const fsble_char *ch = &ble.chars[k];
            struct ble_gatt_chr_def *d = &chr_defs[c];
            if (ch->service != s)
                continue;
            if (to_uuid(ch->uuid, &chr_uuids[k]))
                return -1;
            d->uuid = &chr_uuids[k].u;
            d->access_cb = chr_access;
            d->arg = (void *)(intptr_t)(k + 1);
            d->val_handle = &val_handles[k];
            d->flags = (ch->props & FSBLE_READ ? BLE_GATT_CHR_F_READ : 0) |
                       (ch->props & FSBLE_WRITE ? BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP : 0) |
                       (ch->props & FSBLE_NOTIFY ? BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_INDICATE : 0);
            c++;
        }
        c++;                        /* the zeroed entry that ends this service's list */
    }
    return 0;
}

/* register the table; only while nothing is connected, advertising or scanning */
static int register_table(void)
{
    int rc;
    lock(1, NULL);
    rc = build_table();
    lock(0, NULL);
    if (rc) {
        printf("#FN ble-error bad UUID\n");
        return 0;
    }
    if ((rc = ble_gatts_reset()) != 0)
        return rc;
    ble_gatts_stop();               /* (the counts start again from 0) */
    ble_hs_max_attrs = ble_hs_max_services = ble_hs_max_client_configs = 0;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble.n_services && ((rc = ble_gatts_count_cfg(svc_defs)) != 0 || (rc = ble_gatts_add_svcs(svc_defs)) != 0)) {
        printf("#FN ble-error the services were refused (%d)\n", rc);
    }
    if ((rc = ble_gatts_start()) != 0)
        printf("#FN ble-error gatt start %d\n", rc);
    n_registered = ble.n_chars;
    return 0;
}

/* ---- advertising ------------------------------------------------------------------------------- */
static int gap_event(struct ble_gap_event *e, void *arg);

static void advertise(void)
{
    struct ble_hs_adv_fields adv, rsp;
    struct ble_gap_adv_params p;
    ble_uuid16_t u16[FSBLE_MAX_SERVICES];
    ble_uuid128_t u128;
    uint8_t mfg[6];
    char name[FSBLE_NAME_MAX + 1];
    int i, n16 = 0, has128 = 0, rc, connectable;
    int32_t interval;

    if (ble_gap_adv_active())
        ble_gap_adv_stop();
    lock(1, NULL);
    if (!ble.advertising) {
        lock(0, NULL);
        return;
    }
    strcpy(name, ble.name);
    connectable = ble.connectable;
    interval = ble.interval_ms;
    memset(&adv, 0, sizeof adv);
    memset(&rsp, 0, sizeof rsp);
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    if (ble.adv_bytes) {
        mfg[0] = (uint8_t)ble.company;
        mfg[1] = (uint8_t)(ble.company >> 8);
        for (i = 0; i < ble.adv_bytes; i++)
            mfg[2 + i] = (uint8_t)((uint32_t)ble.adv_value >> (8 * i));
        adv.mfg_data = mfg;
        adv.mfg_data_len = (uint8_t)(2 + ble.adv_bytes);
    }
    for (i = 0; i < ble.n_services; i++) {
        ble_uuid_any_t u;
        if (to_uuid(ble.services[i].uuid, &u))
            continue;
        if (u.u.type == BLE_UUID_TYPE_16)
            u16[n16++] = u.u16;
        else if (!has128) {
            u128 = u.u128;
            has128 = 1;
        }
    }
    lock(0, NULL);
    ble_svc_gap_device_name_set(name);
    /* the advertisement: flags, manufacturer data, the name if it fits; the scan response:
     * the services and the whole name */
    adv.name = (uint8_t *)name;
    adv.name_len = (uint8_t)strlen(name);
    adv.name_is_complete = 1;
    if (3 + (adv.mfg_data_len ? 2 + adv.mfg_data_len : 0) + 2 + adv.name_len > 31) {
        int room = 31 - 3 - (adv.mfg_data_len ? 2 + adv.mfg_data_len : 0) - 2;
        adv.name_len = (uint8_t)(room > 0 ? room : 0);
        adv.name_is_complete = 0;
        if (!room)
            adv.name = NULL;
    }
    if (has128) {
        rsp.uuids128 = &u128;
        rsp.num_uuids128 = 1;
        rsp.uuids128_is_complete = 0;
    } else if (n16) {
        rsp.uuids16 = u16;
        rsp.num_uuids16 = (uint8_t)n16;
        rsp.uuids16_is_complete = 1;
    }
    if (!adv.name_is_complete && (has128 ? 18 : n16 ? 2 + 2 * n16 : 0) + 2 + strlen(name) <= 31) {
        rsp.name = (uint8_t *)name;
        rsp.name_len = (uint8_t)strlen(name);
        rsp.name_is_complete = 1;
    }
    if ((rc = ble_gap_adv_set_fields(&adv)) != 0 || (rc = ble_gap_adv_rsp_set_fields(&rsp)) != 0) {
        printf("#FN ble-error advertising data (%d)\n", rc);
        return;
    }
    memset(&p, 0, sizeof p);
    p.conn_mode = connectable ? BLE_GAP_CONN_MODE_UND : BLE_GAP_CONN_MODE_NON;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    p.itvl_min = p.itvl_max = (uint16_t)(interval * 1000 / 625);
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc && rc != BLE_HS_EALREADY && !(connectable && rc == BLE_HS_EBUSY))
        printf("#FN ble-error advertise (%d)\n", rc);
}

/* ---- the host task: make the radio match ble ------------------------------------------------------ */
static void sync_radio(struct ble_npl_event *ev)
{
    int gatt, i;
    (void)ev;
    if (!ready)
        return;
    lock(1, NULL);
    gatt = gatt_dirty;
    lock(0, NULL);
    if (gatt) {
        /* the GATT table changes only while idle: stop what keeps it busy first */
        if (ble_gap_adv_active())
            ble_gap_adv_stop();
        if (ble_gap_disc_active())
            ble_gap_disc_cancel();
        if (ble_gap_conn_active())
            ble_gap_conn_cancel();
        if (n_conns()) {
            for (i = 0; i < MAX_CONNS; i++)
                if (conns[i].used)
                    ble_gap_terminate(conns[i].handle, BLE_ERR_REM_USER_CONN_TERM);
            return;                 /* again when the last one is gone */
        }
        if (register_table() == BLE_HS_EBUSY)
            return;
        lock(1, NULL);
        gatt_dirty = 0;
        adv_dirty = 1;
        lock(0, NULL);
    }
    lock(1, NULL);
    i = adv_dirty;
    adv_dirty = 0;
    lock(0, NULL);
    if (i) {
        if (ble.advertising && !(ble.connectable && n_conns()))
            advertise();
        else if (!ble.advertising && ble_gap_adv_active())
            ble_gap_adv_stop();
    }
}

static void wake_host(void)
{
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &wake_ev);
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &own_addr_type);
    ready = 1;
    xSemaphoreGive(synced);
    sync_radio(NULL);
}

static void on_reset(int reason)
{
    ready = 0;
    printf("#FN ble-reset %d\n", reason);
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static int start(void)
{
    if (started)
        return ready ? 0 : -1;
    started = 1;
    if (nimble_port_init() != ESP_OK) {
        printf("#FN ble-error the Bluetooth controller did not start\n");
        return -1;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_npl_event_init(&wake_ev, sync_radio, NULL);
    nimble_port_freertos_init(host_task);
    return xSemaphoreTake(synced, pdMS_TO_TICKS(3000)) == pdTRUE ? 0 : -1;
}

/* ---- GAP: connections, scanning, notifications --------------------------------------------------- */
static int disc_chr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *arg);

static int gap_event(struct ble_gap_event *e, void *arg)
{
    struct ble_gap_conn_desc d;
    char addr[18];
    fs_value v[3];
    conn_t *c;
    int central = arg != NULL;
    switch (e->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (e->connect.status) {
            if (central) {
                v[0] = fs_int(-1);
                v[1] = fs_int(e->connect.status);
                post("ble_disconnected", v, 2);
            }
            lock(1, NULL);
            adv_dirty = 1;
            lock(0, NULL);
            sync_radio(NULL);
            return 0;
        }
        if (ble_gap_conn_find(e->connect.conn_handle, &d))
            return 0;
        c = conn_new(e->connect.conn_handle, central);
        addr_text(&d.peer_id_addr, addr);
        if (central && c) {         /* learn its characteristics first: ble_connected when known */
            if (ble_gattc_disc_all_chrs(c->handle, 1, 0xffff, disc_chr, NULL))
                ble_gap_terminate(c->handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        v[0] = fs_int(e->connect.conn_handle);
        v[1] = fs_cstr(addr);
        post("ble_connected", v, 2);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        c = conn_of(e->disconnect.conn.conn_handle);
        if (c)
            c->used = 0;
        v[0] = fs_int(e->disconnect.conn.conn_handle);
        v[1] = fs_int(e->disconnect.reason & 0xff);    /* the HCI code */
        post("ble_disconnected", v, 2);
        lock(1, NULL);
        adv_dirty = 1;              /* advertise again */
        lock(0, NULL);
        sync_radio(NULL);
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        return 0;
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields f;
        char name[FSBLE_NAME_MAX + 1] = "";
        int i;
        if (ble_hs_adv_parse_fields(&f, e->disc.data, e->disc.length_data) == 0 && f.name && f.name_len)
            fsble_text(f.name, f.name_len, name, sizeof name);
        for (i = 0; i < n_seen; i++)
            if (!ble_addr_cmp(&seen[i].addr, &e->disc.addr))
                break;
        if (i == n_seen) {
            if (n_seen == SEEN_MAX)
                return 0;
            seen[n_seen].addr = e->disc.addr;
            seen[n_seen++].reported = 0;
        }
        /* once per device, when its name is known (it may come in the scan response) */
        if (seen[i].reported || (scan_prefix[0] && (!name[0] || strncmp(name, scan_prefix, strlen(scan_prefix)))))
            return 0;
        if (!scan_prefix[0] && !name[0] && e->disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP &&
            e->disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND)
            return 0;               /* (wait for the scan response, which may name it) */
        seen[i].reported = 1;
        scan_found++;
        addr_text(&e->disc.addr, addr);
        v[0] = fs_cstr(addr);
        v[1] = fs_cstr(name);
        v[2] = fs_int(e->disc.rssi);
        post("ble_found", v, 3);
        return 0;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        v[0] = fs_int(scan_found);
        post("ble_scan_done", v, 1);
        sync_radio(NULL);           /* a GATT change may have waited for the scan */
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint8_t buf[FSBLE_VALUE_MAX];
        uint16_t n = 0;
        int k;
        c = conn_of(e->notify_rx.conn_handle);
        if (!c || ble_hs_mbuf_to_flat(e->notify_rx.om, buf, sizeof buf, &n) == BLE_HS_EMSGSIZE)
            n = sizeof buf;
        for (k = 0; c && k < c->n_chars; k++)
            if (c->chars[k].val == e->notify_rx.attr_handle) {
                post_value(c->handle, c->chars[k].uuid, buf, n);
                break;
            }
        return 0;
    }
    case BLE_GAP_EVENT_MTU:
    case BLE_GAP_EVENT_SUBSCRIBE:
    default:
        return 0;
    }
}

/* ---- the central: discovery, read, write, subscribe ----------------------------------------------- */
static int disc_chr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *arg)
{
    conn_t *c = conn_of(conn);
    struct ble_gap_conn_desc d;
    char addr[18];
    fs_value v[2];
    (void)arg;
    if (!c)
        return 0;
    if (!err->status && chr) {
        if (c->n_chars) {
            peer_char *prev = &c->chars[c->n_chars - 1];
            prev->end = chr->def_handle - 1;
        }
        if (c->n_chars < PEER_CHARS) {
            peer_char *p = &c->chars[c->n_chars++];
            uuid_of(&chr->uuid.u, p->uuid);
            p->def = chr->def_handle;
            p->val = chr->val_handle;
            p->end = 0xffff;
            p->props = chr->properties;
        }
        return 0;
    }
    /* done (BLE_HS_EDONE) or failed: the script hears of the connection now */
    c->discovered = 1;
    if (ble_gap_conn_find(conn, &d) == 0)
        addr_text(&d.peer_id_addr, addr);
    else
        strcpy(addr, "?");
    v[0] = fs_int(conn);
    v[1] = fs_cstr(addr);
    post("ble_connected", v, 2);
    return 0;
}

static peer_char *peer_chr(conn_t *c, const char *uuid)
{
    int k;
    for (k = 0; c && k < c->n_chars; k++)
        if (!strcmp(c->chars[k].uuid, uuid))
            return &c->chars[k];
    return NULL;
}

static int read_done(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    conn_t *c = conn_of(conn);
    uint8_t buf[FSBLE_VALUE_MAX];
    uint16_t n = 0;
    int k;
    (void)arg;
    for (k = 0; c && k < c->n_chars; k++)
        if (attr && c->chars[k].val == attr->handle)
            break;
    if (!c || (attr && k == c->n_chars))
        return 0;
    if (err->status || !attr) {
        post_failed(conn, c->pending_uuid, err->status);
        return 0;
    }
    if (ble_hs_mbuf_to_flat(attr->om, buf, sizeof buf, &n) == BLE_HS_EMSGSIZE)
        n = sizeof buf;
    post_value(conn, c->chars[k].uuid, buf, n);
    return 0;
}

static int write_done(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    conn_t *c = conn_of(conn);
    int k;
    (void)arg;
    if (!err->status || !c)
        return 0;
    for (k = 0; k < c->n_chars; k++)
        if (attr && (c->chars[k].val == attr->handle || c->chars[k].cccd == attr->handle)) {
            post_failed(conn, c->chars[k].uuid, err->status);
            return 0;
        }
    post_failed(conn, "", err->status);
    return 0;
}

static void write_cccd(conn_t *c, peer_char *p, int on)
{
    uint8_t v[2] = {0, 0};
    if (on)
        v[0] = p->props & BLE_GATT_CHR_PROP_NOTIFY ? 1 : 2;     /* notify, else indicate */
    if (ble_gattc_write_flat(c->handle, p->cccd, v, sizeof v, write_done, NULL))
        post_failed(c->handle, p->uuid, BLE_HS_EUNKNOWN);
}

static int disc_dsc(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_val, const struct ble_gatt_dsc *dsc,
                    void *arg)
{
    conn_t *c = conn_of(conn);
    peer_char *p;
    (void)arg;
    if (!c || !(p = peer_chr(c, c->pending_uuid)))
        return 0;
    if (!err->status && dsc) {
        if (!p->cccd && ble_uuid_cmp(&dsc->uuid.u, BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0)
            p->cccd = dsc->handle;
        return 0;
    }
    if (p->cccd)
        write_cccd(c, p, c->pending_on);
    else
        post_failed(conn, p->uuid, BLE_ATT_ERR_ATTR_NOT_FOUND);
    (void)chr_val;
    return 0;
}

/* ---- fsble's port (the script's task) ------------------------------------------------------------- */
static void apply(fsble *b, void *u)
{
    (void)u;
    lock(1, NULL);
    if (b->gatt_changed)
        gatt_dirty = 1;
    adv_dirty = 1;
    lock(0, NULL);
    if ((b->advertising || b->n_services || started) && start() == 0)
        wake_host();
}

static void changed(fsble *b, int ch, void *u)
{
    (void)b; (void)u;
    if (ready && ch >= 1 && ch <= n_registered && val_handles[ch - 1])
        ble_gatts_chr_updated(val_handles[ch - 1]);     /* NimBLE tells the peers that subscribed */
}

static void p_scan(fsble *b, int32_t ms, const char *prefix, void *u)
{
    struct ble_gap_disc_params p;
    int rc;
    (void)b; (void)u;
    if (start())
        return;
    if (ble_gap_disc_active())
        ble_gap_disc_cancel();
    snprintf(scan_prefix, sizeof scan_prefix, "%s", prefix);
    scan_found = 0;
    n_seen = 0;
    memset(&p, 0, sizeof p);
    p.filter_duplicates = 0;        /* the scan response may come after the advertisement */
    p.passive = 0;
    if ((rc = ble_gap_disc(own_addr_type, ms ? ms : BLE_HS_FOREVER, &p, gap_event, NULL)) != 0) {
        fs_value v = fs_int(0);
        printf("#FN ble-error scan (%d)\n", rc);
        post("ble_scan_done", &v, 1);
    }
}

static void p_connect(fsble *b, const char *address, void *u)
{
    ble_addr_t a;
    int rc;
    (void)b; (void)u;
    if (start())
        return;
    if (parse_addr(address, &a)) {
        printf("#FN ble-error '%s' is not an address (aa:bb:cc:dd:ee:ff)\n", address);
        return;
    }
    if (ble_gap_disc_active())
        ble_gap_disc_cancel();
    if ((rc = ble_gap_connect(own_addr_type, &a, 10000, NULL, gap_event, (void *)1)) != 0) {
        fs_value v[2] = {fs_int(-1), fs_int(rc)};
        post("ble_disconnected", v, 2);
    }
}

static void p_disconnect(fsble *b, int conn, void *u)
{
    (void)b; (void)u;
    if (ready)
        ble_gap_terminate((uint16_t)conn, BLE_ERR_REM_USER_CONN_TERM);
}

static void p_read(fsble *b, int conn, const char *uuid, void *u)
{
    conn_t *c;
    peer_char *p;
    (void)b; (void)u;
    if (!ready || !(c = conn_of((uint16_t)conn)) || !(p = peer_chr(c, uuid))) {
        post_failed((uint16_t)conn, uuid, BLE_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }
    strcpy(c->pending_uuid, uuid);
    if (ble_gattc_read(c->handle, p->val, read_done, NULL))
        post_failed(c->handle, uuid, BLE_HS_EUNKNOWN);
}

static void p_write(fsble *b, int conn, const char *uuid, const uint8_t *data, size_t n, void *u)
{
    conn_t *c;
    peer_char *p;
    (void)b; (void)u;
    if (!ready || !(c = conn_of((uint16_t)conn)) || !(p = peer_chr(c, uuid))) {
        post_failed((uint16_t)conn, uuid, BLE_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }
    if (ble_gattc_write_flat(c->handle, p->val, data, (uint16_t)n, write_done, NULL))
        post_failed(c->handle, uuid, BLE_HS_EUNKNOWN);
}

static void p_subscribe(fsble *b, int conn, const char *uuid, int on, void *u)
{
    conn_t *c;
    peer_char *p;
    (void)b; (void)u;
    if (!ready || !(c = conn_of((uint16_t)conn)) || !(p = peer_chr(c, uuid)) ||
        !(p->props & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE))) {
        post_failed((uint16_t)conn, uuid, BLE_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }
    if (p->cccd) {
        write_cccd(c, p, on);
        return;
    }
    strcpy(c->pending_uuid, uuid);
    c->pending_on = on;
    if (ble_gattc_disc_all_dscs(c->handle, p->val, p->end, disc_dsc, NULL))
        post_failed(c->handle, uuid, BLE_HS_EUNKNOWN);
}

static void say(const char *text, void *u)
{
    (void)u;
    printf("#FN %s\n", text);
}

static const fsble_port port = {apply, changed, p_scan, p_connect, p_disconnect, p_read, p_write, p_subscribe, say, lock, NULL};

void fsble_esp_init(void)
{
    mutex = xSemaphoreCreateRecursiveMutex();
    synced = xSemaphoreCreateBinary();
    fsble_init(&ble, &port);
}

void fsble_esp_bind(fs_vm *vm) { fsble_bind(&ble, vm); }

void fsble_esp_booting(void) { fsble_reset(&ble); }

#else   /* no Bluetooth in this build: the ble_* externs are not bound (a deploy says so) */

#include "fsble_esp.h"

void fsble_esp_init(void) {}
void fsble_esp_bind(fs_vm *vm) { (void)vm; }
void fsble_esp_booting(void) {}

#endif

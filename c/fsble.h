/*
 * fsble - Bluetooth LE for FlowScript scripts on a device (the ble_* externs of the board
 * profile, flowscript/boards/esp32_devkit.fsh).
 *
 * Portable: this file keeps what a script declares (its name, advertising, services and
 * characteristics with their values) and turns values into bytes and back.  A port drives
 * the radio: the ESP-IDF port (esp/components/flowscript) with NimBLE, the desktop simulator
 * (c/fsdev_sim.c) by printing what the radio would do.  The port also raises the ble_*
 * events (fsble_* helpers below build their arguments).
 *
 * A script is a peripheral (phones connect and use its services), a broadcaster (advertising
 * only) or a central (it scans, connects and uses other devices' services), or several at
 * once.  Characteristic values are numbers (bool, u8 .. i32, little endian as GATT has them)
 * or text; a script sees a number as an int, a bool as 1/0 and text as a str.
 */
#ifndef FSBLE_H
#define FSBLE_H

#include <stddef.h>
#include <stdint.h>

#include "flowscript.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FSBLE_MAX_SERVICES
#define FSBLE_MAX_SERVICES 4
#endif
#ifndef FSBLE_MAX_CHARS
#define FSBLE_MAX_CHARS 12          /* characteristics, over all services */
#endif
#ifndef FSBLE_VALUE_MAX
#define FSBLE_VALUE_MAX 64          /* bytes of a text value */
#endif
#define FSBLE_UUID_LEN 36           /* "6e400001-b5a3-f393-e0a9-e50e24dcca9e" (or "180f") */
#define FSBLE_NAME_MAX 29

enum { FSBLE_READ = 1, FSBLE_WRITE = 2, FSBLE_NOTIFY = 4 };
enum { FSBLE_BOOL, FSBLE_U8, FSBLE_U16, FSBLE_U32, FSBLE_I8, FSBLE_I16, FSBLE_I32, FSBLE_STR };

typedef struct {
    char uuid[FSBLE_UUID_LEN + 1];
} fsble_service;

typedef struct {
    char uuid[FSBLE_UUID_LEN + 1];
    uint8_t service;                /* index into services */
    uint8_t props;                  /* FSBLE_READ | FSBLE_WRITE | FSBLE_NOTIFY */
    uint8_t format;                 /* FSBLE_BOOL ... FSBLE_STR */
    uint8_t len;
    uint8_t value[FSBLE_VALUE_MAX];
} fsble_char;

typedef struct fsble fsble;

/* The radio.  Every hook is optional; they run on the task that runs the script, except
 * that a port calls fsble_written / fsble_value from its own task under lock(). */
typedef struct {
    /* advertising, name or services changed: make the radio match b (b->advertising 0: stop).
     * b->gatt_changed: the services differ from the ones the radio has. */
    void (*apply)(fsble *b, void *user);
    /* characteristic ch changed: notify the peers that subscribed */
    void (*changed)(fsble *b, int ch, void *user);
    /* central role */
    void (*scan)(fsble *b, int32_t ms, const char *prefix, void *user);
    void (*connect)(fsble *b, const char *address, void *user);
    void (*disconnect)(fsble *b, int conn, void *user);
    void (*read)(fsble *b, int conn, const char *uuid, void *user);
    void (*write)(fsble *b, int conn, const char *uuid, const uint8_t *data, size_t n, void *user);
    void (*subscribe)(fsble *b, int conn, const char *uuid, int on, void *user);
    /* a notice for the console ("#FN ble ...") */
    void (*say)(const char *text, void *user);
    /* values are shared with the radio's task: lock(1) ... lock(0) */
    void (*lock)(int on, void *user);
    void *user;
} fsble_port;

struct fsble {
    const fsble_port *port;
    char name[FSBLE_NAME_MAX + 1];
    int advertising, connectable;
    int32_t interval_ms;
    int32_t company, adv_value, adv_bytes;  /* manufacturer data (adv_bytes 0: none) */
    int n_services, n_chars;
    fsble_service services[FSBLE_MAX_SERVICES];
    fsble_char chars[FSBLE_MAX_CHARS];
    int current;                    /* the service ble_characteristic adds to, -1: none yet */
    int battery;                    /* the Battery Level characteristic's number, 0: none */
    int gatt_changed;
};

/* Characteristics are numbered from 1 (what ble_characteristic returns). */

void fsble_init(fsble *b, const fsble_port *port);
/* A program boots: advertising stops, the services go (the script declares its own). */
void fsble_reset(fsble *b);
/* Bind the ble_* externs (fs_bind); one fsble per device. */
void fsble_bind(fsble *b, fs_vm *vm);

/* For the port: a peer wrote characteristic ch.  Stores the bytes; *value and text (cap
 * bytes, NUL-terminated) are the arguments of the event ble_written(ch, value, text).
 * -1 if ch is not writable or the data doesn't fit its format. */
int fsble_written(fsble *b, int ch, const uint8_t *data, size_t n, int32_t *value, char *text, size_t cap);
/* For the port: the bytes of characteristic ch (a peer reads it).  Their count. */
size_t fsble_value(fsble *b, int ch, uint8_t *out, size_t cap);
/* For the port: bytes a peer sent (ble_value): the first 4 as a little-endian int, all as text. */
int32_t fsble_number(const uint8_t *data, size_t n);
void fsble_text(const uint8_t *data, size_t n, char *text, size_t cap);
/* A UUID as ble_service/ble_characteristic take it: 16 bits ("180f") or 128 bits.
 * Fills bytes (little endian, as on the air) and returns 2 or 16, or 0 if malformed. */
int fsble_uuid_bytes(const char *uuid, uint8_t out[16]);
/* The other way: 2 or 16 little-endian bytes -> the text form (lower case). */
void fsble_uuid_text(const uint8_t *bytes, int n, char out[FSBLE_UUID_LEN + 1]);

#ifdef __cplusplus
}
#endif
#endif

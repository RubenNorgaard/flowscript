/*
 * fsdev - one FlowScript program on a device, controlled over its console (FSDEV in FSD.md).
 *
 * The host writes request lines "#FC WORDS..." on the console; the device answers with
 * "#FR = ..." data lines and "#FR ok ..." or "#FR err CODE MESSAGE", and pushes "#FN ..."
 * lines (logs, faults) and, while observed, "#FS:..." observation frames (SPEC 10.4/10.5).
 * Everything else on the console is left alone, so it can be shared with boot messages
 * and the firmware's own logs.  `flowscript device` is the host side.
 *
 * Portable: the port gives console output, two image slots (A/B: a new image is written
 * to the slot not running, and replaces the old one only if it loads and the board has
 * every extern it needs), a small key-value store and the board's externs.  The ESP-IDF
 * port is esp/components/flowscript; c/fsdev_sim.c is a desktop simulator.
 *
 * A port may also take requests from the network (fsdev_remote_line): a client gives the
 * device's token first ("#FC auth TOKEN"), and the token and the device's name can only be
 * changed from the console.
 */
#ifndef FSDEV_H
#define FSDEV_H

#include <stddef.h>
#include <stdint.h>

#include "flowscript.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FSDEV_PROTOCOL 1
#define FSDEV_LINE_MAX 1200     /* a request line: deploy-data carries 512 bytes as hex */
#define FSDEV_CHUNK 512         /* bytes per deploy-data line */
#ifndef FSDEV_FRAME_MAX         /* an observation frame as text, "#FS:" + hex: room for a
                                   keyframe with all of string memory (a bigger one is dropped,
                                   with a '#FN frame-dropped BYTES' notice).  Taken from the
                                   heap only while observing. */
#define FSDEV_FRAME_MAX (2 * FS_MEM_BYTES + 4096)
#endif

typedef struct {
    const char *board;
    /* console output: whole lines (or a whole frame line) per call */
    void (*write)(const char *s, size_t n, void *user);
    /* image slots 0 and 1 */
    int (*slot_begin)(int slot, size_t size, void *user);       /* erase / prepare: 0 or -1 */
    int (*slot_write)(int slot, size_t off, const uint8_t *data, size_t n, void *user);
    const uint8_t *(*slot_image)(int slot, size_t len, void *user);  /* the bytes, readable while loaded */
    /* small persistent values ("slot", "len", "params"): 0 / -1, and the length or -1 */
    int (*kv_set)(const char *key, const void *data, size_t n, void *user);
    long (*kv_get)(const char *key, void *data, size_t cap, void *user);
    /* bind the board's externs (fs_bind ...), set the clock; called after each fs_load */
    void (*bind)(fs_vm *vm, void *user);
    void *user;
    /* optional: a program boots (not when it resumes from a snapshot): let go of what the
     * last run set up on the board (BLE services, advertising ...) */
    void (*booting)(void *user);
    /* optional: the name the device goes by when none is set ("flowscript-a1b2c3") */
    const char *default_name;
    /* optional: the name or the token changed (the port restarts its network service) */
    void (*net_changed)(void *user);
} fsdev_port;

typedef struct {
    fs_vm vm;
    const fsdev_port *port;
    int loaded, running, observing;
    int slot;                           /* the running image's slot, -1: the built-in one */
    size_t len;
    const uint8_t *fallback;            /* the firmware's built-in image */
    size_t fallback_len;
    int stage_slot;                     /* deploy in progress: its slot, -1 none */
    size_t stage_size, stage_done;
    char *obs;                          /* FSDEV_FRAME_MAX bytes while observing, else NULL */
    int obs_len, obs_in, obs_over;
    struct { int code, pc, state; } faults[4];
    int n_faults;
    int remote;                         /* the request being handled came from the network */
} fsdev;

#define FSDEV_NAME_MAX 32
#define FSDEV_TOKEN_MIN 16
#define FSDEV_TOKEN_MAX 64
#define FSDEV_SECRETS 8                 /* secrets a device keeps (#FC secret, console only) */
#define FSDEV_SECRET_NAME_MAX 15        /* A-Z, a-z, 0-9, '_' */
#define FSDEV_SECRET_MAX 512            /* a value: printable ASCII, no spaces */

/* Load the image of the active slot (or the built-in fallback), bind, apply the saved
 * parameters.  0, or -1 if there is no image that loads (the device still answers). */
int  fsdev_init(fsdev *d, const fsdev_port *port, const uint8_t *fallback, size_t fallback_len);
/* Start: from the snapshot if given and it belongs to the image, else boot.  "restored"/"boot". */
const char *fsdev_start(fsdev *d, const uint8_t *snapshot, size_t n);
/* A console line from the host: handled if it is "#FC ...", else ignored.  1 if handled. */
int  fsdev_line(fsdev *d, char *line);
/* A line from a network client.  Until the client has given the token (*authed 0) only
 * "#FC auth TOKEN" is taken.  1 handled, 0 not a request, -1: a wrong token or none set on
 * the device (close the connection). */
int  fsdev_remote_line(fsdev *d, char *line, int *authed);
/* The device's name (its own, or the port's default): for mDNS, "NAME.local". */
void fsdev_name(fsdev *d, char *out, size_t cap);
/* 1 if a token is set (only then should a port listen on the network). */
int  fsdev_has_token(fsdev *d);
/* The device's secret called name into out (NUL terminated): its length, or -1 if there is
 * none (or it doesn't fit cap).  For the port's own use (fshttp fills them into requests):
 * no request reads them back. */
long fsdev_secret(fsdev *d, const char *name, char *out, size_t cap);
/* Run to idle (after fs_post / fs_tick / fs_timer_expired). */
void fsdev_run(fsdev *d);
/* Post an event by name, then run to idle: 0, or -1 (not running, unknown, queue full). */
int  fsdev_post(fsdev *d, const char *event, const fs_value *args, int n);
/* Advance the built-in timers by ms, then run to idle. */
void fsdev_tick(fsdev *d, int32_t ms);

#ifdef __cplusplus
}
#endif
#endif

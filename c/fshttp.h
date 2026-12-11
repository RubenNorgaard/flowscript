/*
 * fshttp - HTTP(S) requests for FlowScript scripts on a device (the http_request extern and
 * the http_done event of flowscript/boards/esp32_devkit.fsh).
 *
 *   id = http_request("GET", "https://api.example.com/v1/now", {"Authorization": "Bearer ${API_KEY}"}, null)
 *   on http_done(id, status, body): ...
 *
 * http_request queues the request and returns its id (1, 2, ...), or 0 if FSHTTP_QUEUE
 * requests are already waiting (no event then).  For every id, http_done comes once:
 * the HTTP status and the body, or a negative status (FSHTTP_E*) and null.  The body is
 * parsed as JSON if the response says it is JSON (Content-Type application/json or
 * ...+json), else it is the text as a json string (null if empty).  Requests run one at a
 * time, in order.  A program that boots again (deploy, reset) or wakes from deep sleep
 * gets no answer to the requests of the run before.
 *
 * The request body: null sends none; a json string sends its text as is (text/plain); any
 * other value its JSON text (application/json).  A Content-Type header overrides.  Headers
 * are an object of strings (or numbers), or null.
 *
 * Secrets: "${NAME}" in the URL or a header value is replaced by the device's secret NAME
 * (fsdev_secret: #FC secret set NAME VALUE, console only; they never enter the VM, the
 * recordings or the observation).  Only for https URLs: elsewhere a ${...} is an error (FSHTTP_EARG).
 *
 * Portable: this file keeps the queue and binds the extern; a port does the requests (the
 * ESP-IDF port in esp/components/flowscript, the desktop simulator c/fsdev_sim.c).
 */
#ifndef FSHTTP_H
#define FSHTTP_H

#include <stddef.h>

#include "fsdev.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FSHTTP_QUEUE
#define FSHTTP_QUEUE 4          /* requests waiting or running */
#endif
#define FSHTTP_URL_MAX 1024     /* with the secrets filled in */
#define FSHTTP_HEADERS_MAX 4096 /* all the header lines, secrets filled in */

/* negative statuses */
#define FSHTTP_EARG      -1     /* bad method, URL, headers or body; an unknown secret */
#define FSHTTP_EOFFLINE  -2     /* not connected to a network */
#define FSHTTP_ECONNECT  -3     /* no answer: name lookup or connection failed */
#define FSHTTP_ETLS      -4     /* TLS failed (e.g. the server's certificate) */
#define FSHTTP_ETIMEOUT  -5
#define FSHTTP_ETOOBIG   -6     /* the response is larger than the port takes */
#define FSHTTP_EBODY     -7     /* the body did not fit the VM's memory, or is not valid JSON */
#define FSHTTP_EMEM      -8     /* the device ran out of memory for the request */

typedef struct {
    int id;
    char method[8];
    char *url;                  /* secrets filled in */
    char *headers;              /* "Name: value\n" lines, secrets filled in ("" none) */
    char *body;                 /* NULL: none */
    size_t body_len;
    const char *content_type;   /* of the body, unless the headers give one */
} fshttp_req;

typedef struct fshttp fshttp;

typedef struct {
    /* start the request (the port answers with fshttp_answer, from any task); the request
     * stays valid until then.  0, or a negative status to answer at once. */
    int (*start)(fshttp *h, const fshttp_req *r, void *user);
    int (*online)(void *user);
    /* the queue is shared with the port's task: lock(1) ... lock(0) (NULL: one task) */
    void (*lock)(int on, void *user);
    void *user;
} fshttp_port;

struct fshttp {
    const fshttp_port *port;
    fsdev *dev;
    int next_id;
    struct fshttp_slot {
        int state;              /* 0 free, 1 waiting, 2 running, 3 answered */
        fshttp_req req;
        int status, json;
        char *body;             /* the answer (NUL terminated), or NULL */
        size_t body_len;
    } slots[FSHTTP_QUEUE];
};

void fshttp_init(fshttp *h, const fshttp_port *port, fsdev *dev);
/* Bind http_request (fs_bind); one fshttp per device. */
void fshttp_bind(fshttp *h, fs_vm *vm);
/* A program boots (fsdev_port.booting) or the device is about to sleep: forget the requests. */
void fshttp_reset(fshttp *h);
/* On the script's task, between handlers: start the next request, raise http_done for the
 * answered ones.  Cheap when there is nothing to do. */
void fshttp_poll(fshttp *h);
/* For the port, from any task: request id was answered.  body: n bytes (copied; NULL: none);
 * json: the response said its body is JSON. */
void fshttp_answer(fshttp *h, int id, int status, int json, const char *body, size_t n);
/* For the port: Content-Type says JSON (application/json, application/...+json). */
int  fshttp_is_json(const char *content_type);

#ifdef __cplusplus
}
#endif
#endif

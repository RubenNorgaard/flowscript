/* fshttp - HTTP(S) requests for FlowScript scripts on a device (see fshttp.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fshttp.h"

enum { FREE, WAITING, RUNNING, ANSWERED };

static fshttp *the;                 /* the extern's fshttp (one per device) */

static void lock(fshttp *h, int on)
{
    if (h->port && h->port->lock)
        h->port->lock(on, h->port->user);
}

static void wipe(char *p, size_t n)
{
    if (p) {
        volatile char *v = p;       /* (secrets: not left in the heap) */
        while (n--)
            *v++ = 0;
    }
}

static void free_slot(struct fshttp_slot *s)
{
    if (s->req.url)
        wipe(s->req.url, strlen(s->req.url));
    if (s->req.headers)
        wipe(s->req.headers, strlen(s->req.headers));
    free(s->req.url);
    free(s->req.headers);
    free(s->req.body);
    free(s->body);
    memset(s, 0, sizeof *s);
}

void fshttp_init(fshttp *h, const fshttp_port *port, fsdev *dev)
{
    memset(h, 0, sizeof *h);
    h->port = port;
    h->dev = dev;
    h->next_id = 1;
}

void fshttp_reset(fshttp *h)
{
    int i;
    lock(h, 1);
    for (i = 0; i < FSHTTP_QUEUE; i++)
        if (h->slots[i].state == RUNNING)
            h->slots[i].req.id = -h->slots[i].req.id;   /* the port still holds it: its answer is dropped */
        else if (h->slots[i].state != FREE)
            free_slot(&h->slots[i]);
    h->next_id = 1;
    lock(h, 0);
}

static int ieq(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        if (x != *b)
            return 0;
    }
    return 1;
}

int fshttp_is_json(const char *t)
{
    size_t n;
    const char *semi;
    if (!t)
        return 0;
    while (*t == ' ')
        t++;
    semi = strchr(t, ';');
    n = semi ? (size_t)(semi - t) : strlen(t);
    while (n && t[n - 1] == ' ')
        n--;
    if (n == 16 && ieq(t, "application/json", 16))
        return 1;
    return n > 17 && ieq(t, "application/", 12) && ieq(t + n - 5, "+json", 5);
}

void fshttp_answer(fshttp *h, int id, int status, int json, const char *body, size_t n)
{
    int i;
    char *copy = NULL;
    if (body && n) {
        if (!(copy = malloc(n + 1))) {
            status = FSHTTP_EMEM;
            n = 0;
        } else {
            memcpy(copy, body, n);
            copy[n] = 0;
        }
    }
    lock(h, 1);
    for (i = 0; i < FSHTTP_QUEUE; i++) {
        struct fshttp_slot *s = &h->slots[i];
        if (s->state != RUNNING || (s->req.id != id && s->req.id != -id))
            continue;
        if (s->req.id < 0) {        /* a request of the run before */
            free_slot(s);
            break;
        }
        s->state = ANSWERED;
        s->status = status;
        s->json = json;
        s->body = copy;
        s->body_len = copy ? n : 0;
        copy = NULL;
        break;
    }
    lock(h, 0);
    free(copy);
}

/* ---- the request, from the extern's arguments --------------------------------------------- */
typedef struct {
    char *p;
    size_t n, cap, max;
    int bad;
} buf;

static void put(buf *b, const char *s, size_t n)
{
    if (b->bad)
        return;
    if (b->n + n + 1 > b->max) {
        b->bad = FSHTTP_EARG;
        return;
    }
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 128;
        char *p;
        while (cap < b->n + n + 1)
            cap *= 2;
        if (!(p = realloc(b->p, cap))) {
            b->bad = FSHTTP_EMEM;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

/* text with ${NAME} filled in from the device's secrets (only if allowed); CR, LF and NUL
 * are refused (they would split a header) */
static void put_filled(buf *b, fsdev *d, const char *s, size_t n, int allowed)
{
    size_t i = 0;
    while (i < n && !b->bad) {
        const char *end;
        if (s[i] == '\r' || s[i] == '\n' || s[i] == 0) {
            b->bad = FSHTTP_EARG;
            return;
        }
        if (s[i] == '$' && i + 1 < n && s[i + 1] == '{' &&
            (end = memchr(s + i + 2, '}', n - i - 2)) != NULL) {
            char name[FSDEV_SECRET_NAME_MAX + 1], value[FSDEV_SECRET_MAX + 1];
            size_t k = (size_t)(end - (s + i + 2));
            long v;
            if (!allowed || k < 1 || k > FSDEV_SECRET_NAME_MAX) {
                b->bad = FSHTTP_EARG;
                return;
            }
            memcpy(name, s + i + 2, k);
            name[k] = 0;
            if ((v = fsdev_secret(d, name, value, sizeof value)) < 0) {
                b->bad = FSHTTP_EARG;
                return;
            }
            put(b, value, (size_t)v);
            wipe(value, sizeof value);
            i += k + 3;
            continue;
        }
        put(b, s + i, 1);
        i++;
    }
}

/* a header value or name: a string, or a number as its text */
static int text_of(fs_vm *vm, fs_value v, const char **p, uint16_t *n, char *tmp, int cap)
{
    int k = fs_json_kind(vm, v);
    if (k == FS_JSON_STRING) {
        *p = fs_str(vm, v, n);
        return *p ? 0 : -1;
    }
    if (k == FS_JSON_NUMBER || k == FS_JSON_BOOL) {
        int len = fs_format(vm, v, tmp, cap);
        if (len >= cap)
            return -1;
        *p = tmp;
        *n = (uint16_t)len;
        return 0;
    }
    return -1;
}

static int token_char(char c)
{
    return c > ' ' && c < 127 && !strchr("()<>@,;:\\\"/[]?={}", c);
}

static int build(fs_vm *vm, const fs_value *a, fshttp_req *r, fsdev *d)
{
    static const char *methods[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"};
    const char *m, *url;
    uint16_t mn = 0, un = 0;
    buf u = {0}, hd = {0};
    int i, https, kind;
    m = fs_str(vm, a[0], &mn);
    url = fs_str(vm, a[1], &un);
    for (i = 0; i < 6; i++)
        if (m && strlen(methods[i]) == mn && !memcmp(m, methods[i], mn))
            break;
    if (i == 6 || !url)
        return FSHTTP_EARG;
    strcpy(r->method, methods[i]);
    https = un >= 8 && !memcmp(url, "https://", 8);
    if (!https && !(un >= 7 && !memcmp(url, "http://", 7)))
        return FSHTTP_EARG;
    for (i = 0; i < un; i++)
        if (url[i] == ' ')
            return FSHTTP_EARG;
    u.max = FSHTTP_URL_MAX + 1;
    put_filled(&u, d, url, un, https);
    if (u.bad) {
        wipe(u.p, u.cap);
        free(u.p);
        return u.bad;
    }
    r->url = u.p;
    /* headers */
    hd.max = FSHTTP_HEADERS_MAX + 1;
    put(&hd, "", 0);
    kind = fs_json_kind(vm, a[2]);
    if (kind == FS_JSON_OBJECT) {
        int n = fs_json_len(vm, a[2]);
        for (i = 0; i < n && !hd.bad; i++) {
            uint16_t kn = 0, vn = 0, j;
            const char *k = fs_json_key(vm, a[2], i, &kn), *v;
            char tmp[48];
            if (!k || kn == 0 || text_of(vm, fs_json_index(vm, a[2], i), &v, &vn, tmp, sizeof tmp)) {
                hd.bad = FSHTTP_EARG;
                break;
            }
            for (j = 0; j < kn; j++)
                if (!token_char(k[j]))
                    hd.bad = FSHTTP_EARG;
            put(&hd, k, kn);
            put(&hd, ": ", 2);
            put_filled(&hd, d, v, vn, https);
            put(&hd, "\n", 1);
        }
    } else if (kind != FS_JSON_NULL) {
        hd.bad = FSHTTP_EARG;
    }
    if (hd.bad) {
        wipe(hd.p, hd.cap);
        free(hd.p);
        return hd.bad;
    }
    r->headers = hd.p;
    /* the body */
    kind = fs_json_kind(vm, a[3]);
    if (kind == FS_JSON_STRING) {
        uint16_t n = 0;
        const char *p = fs_str(vm, a[3], &n);
        if (!(r->body = malloc((size_t)n + 1)))
            return FSHTTP_EMEM;
        memcpy(r->body, p, n);
        r->body[n] = 0;
        r->body_len = n;
        r->content_type = "text/plain; charset=utf-8";
    } else if (kind > FS_JSON_NULL) {
        char one;
        int n = fs_format(vm, a[3], &one, 1);
        if (!(r->body = malloc((size_t)n + 1)))
            return FSHTTP_EMEM;
        fs_format(vm, a[3], r->body, n + 1);
        r->body_len = (size_t)n;
        r->content_type = "application/json";
    } else if (kind < 0) {
        return FSHTTP_EARG;
    }
    return 0;
}

/* extern http_request(str method, str url, json headers, json body) -> int */
static fs_value x_request(fs_vm *vm, const fs_value *a, int argc, void *user)
{
    fshttp *h = the;
    struct fshttp_slot *s = NULL;
    int i, err;
    (void)argc; (void)user;
    lock(h, 1);
    for (i = 0; i < FSHTTP_QUEUE && !s; i++)
        if (h->slots[i].state == FREE)
            s = &h->slots[i];
    if (s)
        s->state = WAITING;         /* (taken: the port's task leaves it alone) */
    lock(h, 0);
    if (!s)
        return fs_int(0);
    s->req.id = h->next_id++;
    if (h->next_id > 0x3FFFFFFF)
        h->next_id = 1;
    if ((err = build(vm, a, &s->req, h->dev)) != 0) {
        int id = s->req.id;
        lock(h, 1);
        free_slot(s);
        s->req.id = id;
        s->state = ANSWERED;
        s->status = err;
        lock(h, 0);
    }
    return fs_int(s->req.id);
}

void fshttp_bind(fshttp *h, fs_vm *vm)
{
    the = h;
    fs_bind(vm, "http_request", x_request);
}

/* ---- between handlers ------------------------------------------------------------------------- */
/* post http_done for s: 1 if it went (or can never go), 0 to try again later (the queue is full) */
static int deliver(fshttp *h, struct fshttp_slot *s)
{
    fsdev *d = h->dev;
    fs_value v[3];
    int ev, rc;
    if (!d || !d->loaded || !d->running || (ev = fs_event_id(&d->vm, "http_done")) < 0)
        return 1;
    if (d->vm.q_count >= FS_QUEUE_SIZE)
        return 0;
    v[0] = fs_int(s->req.id);
    v[1] = fs_int(s->status);
    v[2] = fs_null();
    if (s->body && s->body_len)
        v[2] = s->json ? fs_jsontext(s->body) : fs_cstr(s->body);
    rc = fs_post(&d->vm, ev, v, 3);
    if (rc == FS_ERR_MEM && v[2].type != FS_NULL) {     /* (the fault, 11-14, is reported) */
        v[1] = fs_int(FSHTTP_EBODY);
        v[2] = fs_null();
        rc = fs_post(&d->vm, ev, v, 3);
    }
    if (rc == FS_OK)
        fsdev_run(d);
    return 1;
}

void fshttp_poll(fshttp *h)
{
    int i, best, running;
    for (;;) {
        for (;;) {                  /* the answers, in id order */
            best = -1;
            lock(h, 1);
            for (i = 0; i < FSHTTP_QUEUE; i++)
                if (h->slots[i].state == ANSWERED &&
                    (best < 0 || h->slots[i].req.id < h->slots[best].req.id))
                    best = i;
            lock(h, 0);
            if (best < 0 || !deliver(h, &h->slots[best]))
                break;
            lock(h, 1);
            free_slot(&h->slots[best]);
            lock(h, 0);
        }
        if (best >= 0)
            return;                 /* (the event queue is full: later) */
        lock(h, 1);
        best = -1;
        running = 0;
        for (i = 0; i < FSHTTP_QUEUE; i++) {
            if (h->slots[i].state == RUNNING)
                running = 1;
            if (h->slots[i].state == WAITING && (best < 0 || h->slots[i].req.id < h->slots[best].req.id))
                best = i;
        }
        if (!running && best >= 0)
            h->slots[best].state = RUNNING;
        lock(h, 0);
        if (running || best < 0)
            return;
        {
            struct fshttp_slot *s = &h->slots[best];
            int err = h->port && h->port->online && !h->port->online(h->port->user) ? FSHTTP_EOFFLINE
                    : h->port && h->port->start ? h->port->start(h, &s->req, h->port->user) : FSHTTP_EOFFLINE;
            if (!err)
                return;
            fshttp_answer(h, s->req.id, err, 0, NULL, 0);   /* answered at once: deliver it, go on */
        }
    }
}

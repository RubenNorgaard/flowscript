/*
 * fsd - the FlowScript runner daemon (FSD.md).
 *
 *   fsd -d STATE_DIR -s SOCKET [-t TICK_MS] [-n SNAPSHOT_SECS]
 *
 * Runs many FlowScript programs ("runners") in one process, on one poll() loop.
 * Clients talk to it over a Unix socket in lines: requests get "= ..." data lines and
 * then "ok ..." or "err CODE MESSAGE"; lines pushed to a client start with "> RUNNER ".
 * Externs are bound by kind: read (from values adapters `set`), action (pushed to the
 * adapters attached to the runner), pure (the daemon's library) and store (a table the
 * runner keeps).  Runners live in STATE_DIR/NAME/ and resume from their snapshots.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "flowscript.h"

#define FSD_PROTOCOL 1
#define MAX_LINE (16u << 20)          /* a request line (an image in hex fits) */
#define OUT_LIMIT (8u << 20)          /* pushed lines are dropped beyond this much queued output */
#define MAX_WORDS 200
#define MAX_FAULTS 10
#define NAME_MAX_LEN 64

enum { K_READ, K_ACTION, K_PURE, K_STORE };
static const char *const KIND_NAMES[] = {"read", "action", "pure", "store"};
enum { SUB_OBSERVE = 1, SUB_RECORD = 2, SUB_LOG = 4 };

/* ---- small helpers ------------------------------------------------------------------ */
typedef struct {
    char *p;
    size_t n, cap;
} sbuf;

static void sb_grow(sbuf *b, size_t extra)
{
    if (b->n + extra + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (b->n + extra + 1 > cap)
            cap *= 2;
        b->p = realloc(b->p, cap);
        if (!b->p) {
            fputs("fsd: out of memory\n", stderr);
            exit(1);
        }
        b->cap = cap;
    }
}

static void sb_addn(sbuf *b, const char *s, size_t n)
{
    sb_grow(b, n);
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void sb_add(sbuf *b, const char *s) { sb_addn(b, s, strlen(s)); }

static void sb_printf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    sb_grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
}

static void sb_free(sbuf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

/* values.quote: "..." with \" \\ \n \t and \xNN escapes */
static void sb_quoted(sbuf *b, const char *s, size_t n)
{
    size_t i;
    sb_add(b, "\"");
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') sb_add(b, "\\\"");
        else if (c == '\\') sb_add(b, "\\\\");
        else if (c == '\n') sb_add(b, "\\n");
        else if (c == '\t') sb_add(b, "\\t");
        else if (c >= 0x20 && c < 0x7f) sb_addn(b, (const char *)&c, 1);
        else sb_printf(b, "\\x%02x", c);
    }
    sb_add(b, "\"");
}

static void sb_value(sbuf *b, const fs_vm *vm, fs_value v)
{
    char small[256];
    int n = fs_format(vm, v, small, (int)sizeof small);
    if (n < (int)sizeof small) {
        sb_addn(b, small, (size_t)n);
    } else {
        char *big = malloc((size_t)n + 1);
        fs_format(vm, v, big, n + 1);
        sb_addn(b, big, (size_t)n);
        free(big);
    }
}

static int is_ws(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* hex text -> bytes (malloc'd); -1 if invalid */
static long unhex(const char *s, uint8_t **out)
{
    size_t n = strlen(s), i;
    uint8_t *b;
    if (n % 2)
        return -1;
    b = malloc(n / 2 + 1);
    for (i = 0; i < n / 2; i++) {
        int h = hexval((unsigned char)s[2 * i]), l = hexval((unsigned char)s[2 * i + 1]);
        if (h < 0 || l < 0) {
            free(b);
            return -1;
        }
        b[i] = (uint8_t)(h * 16 + l);
    }
    *out = b;
    return (long)(n / 2);
}

static void sb_hex(sbuf *b, const uint8_t *d, size_t n)
{
    static const char H[] = "0123456789abcdef";
    size_t i;
    sb_grow(b, 2 * n);
    for (i = 0; i < n; i++) {
        b->p[b->n++] = H[d[i] >> 4];
        b->p[b->n++] = H[d[i] & 15];
    }
    b->p[b->n] = 0;
}

/* runner.split_words: whitespace separated; a word starting with '"' runs to the closing
 * quote (backslash escapes).  No comments: '#' is an ordinary character here. */
static int split_words(char *line, char **w, int max)
{
    int n = 0, i = 0, len = (int)strlen(line);
    while (i < len) {
        int j;
        if (is_ws((unsigned char)line[i])) {
            i++;
            continue;
        }
        j = i;
        if (line[i] == '"') {
            j++;
            while (j < len && line[j] != '"')
                j += line[j] == '\\' ? 2 : 1;
            j = j + 1 < len ? j + 1 : len;
        }
        while (j < len && !is_ws((unsigned char)line[j]))
            j++;
        if (n == max)
            return -1;
        w[n++] = line + i;
        if (j < len)
            line[j++] = 0;
        i = j;
    }
    return n;
}

/* values.unquote -> bytes in out (NUL terminated); length or -1 */
static int unquote(const char *text, char *out, int size)
{
    int n = (int)strlen(text), i, len = 0;
    if (n < 2 || text[0] != '"' || text[n - 1] != '"')
        return -1;
    for (i = 1; i < n - 1;) {
        int c = (unsigned char)text[i], v;
        if (c == '\\') {
            if (i + 1 >= n - 1)
                return -1;
            switch (text[i + 1]) {
            case 'x':
                if (i + 3 > n - 2 || hexval((unsigned char)text[i + 2]) < 0 || hexval((unsigned char)text[i + 3]) < 0)
                    return -1;
                v = hexval((unsigned char)text[i + 2]) * 16 + hexval((unsigned char)text[i + 3]);
                i += 4;
                break;
            case 'n': v = '\n'; i += 2; break;
            case 't': v = '\t'; i += 2; break;
            case '"': v = '"'; i += 2; break;
            case '\\': v = '\\'; i += 2; break;
            default: return -1;
            }
        } else {
            v = c;
            i++;
        }
        if (len >= size - 1)
            return -1;
        out[len++] = (char)v;
    }
    out[len] = 0;
    return len;
}

static int parse_i64(const char *s, int64_t *out)
{
    char *end;
    long long v;
    if (!*s)
        return -1;
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno || *end)
        return -1;
    *out = (int64_t)v;
    return 0;
}

/* The text of a value of type t (as in scenarios and traces).  A str goes to buf.
 * Returns 0, or -1 if the text is not a value of that type. */
static int parse_value(int t, const char *text, char *buf, int size, fs_value *out)
{
    switch (t) {
    case FS_INT: {
        int64_t v;
        if (parse_i64(text, &v) || v < INT32_MIN || v > INT32_MAX)
            return -1;
        *out = fs_int((int32_t)v);
        return 0;
    }
    case FS_FLOAT: {
        double f;
        if (fs_parse_float(text, strlen(text), &f))
            return -1;
        *out = fs_float(f);
        return 0;
    }
    case FS_STR:
        if (unquote(text, buf, size) < 0) {
            if ((int)strlen(text) >= size)
                return -1;
            strcpy(buf, text);
        }
        *out = fs_cstr(buf);
        return 0;
    case FS_TIME: {
        int64_t ms;
        if (parse_i64(text, &ms) == 0 || fs_parse_time(text, strlen(text), &ms) == 0) {
            *out = fs_time(ms);
            return 0;
        }
        return -1;
    }
    default:
        return -1;
    }
}

static int64_t wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static uint64_t fnv64(const char *s, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    size_t i;
    for (i = 0; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * 1099511628211ull;
    return h;
}

/* ---- a string -> string table (values, stores) ------------------------------------- */
typedef struct entry {
    char *key, *val;
    struct entry *next;
} entry;

typedef struct {
    entry **slots;
    size_t n, cap;
} table;

static entry **tab_find(table *t, const char *key)
{
    entry **e;
    if (!t->cap)
        return NULL;
    for (e = &t->slots[fnv64(key, strlen(key)) & (t->cap - 1)]; *e; e = &(*e)->next)
        if (!strcmp((*e)->key, key))
            return e;
    return e;
}

static const char *tab_get(table *t, const char *key)
{
    entry **e = tab_find(t, key);
    return e && *e ? (*e)->val : NULL;
}

static void tab_put(table *t, const char *key, const char *val)
{
    entry **e;
    if (t->n + 1 > t->cap / 2) {
        size_t cap = t->cap ? t->cap * 2 : 64, i;
        entry **slots = calloc(cap, sizeof *slots);
        for (i = 0; i < t->cap; i++) {
            entry *x = t->slots[i], *nx;
            for (; x; x = nx) {
                entry **d = &slots[fnv64(x->key, strlen(x->key)) & (cap - 1)];
                nx = x->next;
                x->next = *d;
                *d = x;
            }
        }
        free(t->slots);
        t->slots = slots;
        t->cap = cap;
    }
    e = tab_find(t, key);
    if (*e) {
        free((*e)->val);
        (*e)->val = strdup(val);
        return;
    }
    *e = calloc(1, sizeof **e);
    (*e)->key = strdup(key);
    (*e)->val = strdup(val);
    t->n++;
}

static void tab_clear(table *t)
{
    size_t i;
    for (i = 0; i < t->cap; i++) {
        entry *x = t->slots[i], *nx;
        for (; x; x = nx) {
            nx = x->next;
            free(x->key);
            free(x->val);
            free(x);
        }
    }
    free(t->slots);
    memset(t, 0, sizeof *t);
}

/* ---- runners and connections ---------------------------------------------------------- */
typedef struct {
    int code, pc;
    char state[NAME_MAX_LEN + 1];
    int64_t at;
} fault_rec;

typedef struct runner {
    char name[NAME_MAX_LEN + 1];
    fs_vm *vm;                  /* NULL: nothing deployed */
    uint8_t *image;
    size_t image_len;
    char *source;
    uint8_t kind[FS_MAX_EXTERNS];
    int running;
    int lockstep;               /* clock external: time moves on `run T` only */
    int64_t clock_ms;           /* now() in lock-step mode */
    int has_t;
    uint64_t rng;
    table store;
    int store_dirty;
    fault_rec faults[MAX_FAULTS];
    int n_faults;
    uint64_t st_posts, st_actions, st_faults, st_unset, st_logs, st_runs, st_us, st_max_us, st_unattached;
    sbuf obs_line, rec_line;    /* a text-transport line being built */
    int obs_in, rec_in;
    int sinks;                  /* SUB_* sinks set on the VM */
    uint8_t *last_snap;
    int last_snap_len;
    struct runner *next;
} runner;

typedef struct sub {
    char runner[NAME_MAX_LEN + 1];   /* "*" for attach to all */
    int kinds;                       /* SUB_* (subscriptions) */
    struct sub *next;
} sub;

typedef struct conn {
    int fd;
    sbuf in, out;
    size_t out_off;
    sub *subs;                  /* subscribe R KIND */
    sub *attached;              /* attach R|* */
    uint64_t dropped;
    int closing;
    struct conn *next;
} conn;

static runner *runners;
static conn *conns;
static const char *state_dir;
static int tick_ms = 10, snapshot_secs = 10;
static volatile sig_atomic_t stop_flag;
static table values;            /* "scope\x1fname\x1fargs" -> value text */
static int64_t next_snapshot_us;

static runner *find_runner(const char *name)
{
    runner *r;
    for (r = runners; r; r = r->next)
        if (!strcmp(r->name, name))
            return r;
    return NULL;
}

static int valid_name(const char *s)
{
    size_t n = strlen(s), i;
    if (!n || n > NAME_MAX_LEN || s[0] == '.' || !strcmp(s, "*"))
        return 0;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.'))
            return 0;
    }
    return 1;
}

static void conn_write(conn *c, const char *s, size_t n) { sb_addn(&c->out, s, n); }

/* A pushed line: dropped (and counted) while the client is far behind. */
static void conn_push(conn *c, const char *line, size_t n)
{
    if (c->out.n - c->out_off > OUT_LIMIT) {
        c->dropped++;
        return;
    }
    conn_write(c, line, n);
}

static int sub_matches(const sub *s, const char *runner) { return !strcmp(s->runner, "*") || !strcmp(s->runner, runner); }

/* push to the connections attached to r (adapters) */
static int push_attached(runner *r, const char *line, size_t n)
{
    conn *c;
    sub *s;
    int any = 0;
    for (c = conns; c; c = c->next)
        for (s = c->attached; s; s = s->next)
            if (sub_matches(s, r->name)) {
                conn_push(c, line, n);
                any = 1;
                break;
            }
    return any;
}

static void push_subscribers(runner *r, int kind, const char *line, size_t n)
{
    conn *c;
    sub *s;
    for (c = conns; c; c = c->next)
        for (s = c->subs; s; s = s->next)
            if (!strcmp(s->runner, r->name) && (s->kinds & kind)) {
                conn_push(c, line, n);
                break;
            }
}

static int subscribed_kinds(runner *r)
{
    conn *c;
    sub *s;
    int k = 0;
    for (c = conns; c; c = c->next)
        for (s = c->subs; s; s = s->next)
            if (!strcmp(s->runner, r->name))
                k |= s->kinds;
    return k;
}

/* ---- files ---------------------------------------------------------------------------- */
static void path_of(sbuf *p, const runner *r, const char *file)
{
    p->n = 0;
    sb_printf(p, "%s/%s%s%s", state_dir, r->name, file ? "/" : "", file ? file : "");
}

static int write_file(const runner *r, const char *file, const void *data, size_t n)
{
    sbuf p = {0}, tmp = {0};
    FILE *f;
    int ok;
    path_of(&p, r, file);
    sb_printf(&tmp, "%s.tmp", p.p);
    f = fopen(tmp.p, "wb");
    ok = f && fwrite(data, 1, n, f) == n;
    if (f)
        ok = (fclose(f) == 0) && ok;
    ok = ok && rename(tmp.p, p.p) == 0;
    if (!ok)
        fprintf(stderr, "fsd: %s: cannot write %s: %s\n", r->name, p.p, strerror(errno));
    sb_free(&p);
    sb_free(&tmp);
    return ok ? 0 : -1;
}

static uint8_t *read_file(const runner *r, const char *file, size_t *len)
{
    sbuf p = {0};
    FILE *f;
    uint8_t *buf = NULL;
    long n;
    path_of(&p, r, file);
    f = fopen(p.p, "rb");
    sb_free(&p);
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = malloc((size_t)n + 1);
        if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        } else {
            buf[n] = 0;
            *len = (size_t)n;
        }
    }
    fclose(f);
    return buf;
}

static void remove_file(const runner *r, const char *file)
{
    sbuf p = {0};
    path_of(&p, r, file);
    unlink(p.p);
    sb_free(&p);
}

static void save_params(runner *r)
{
    sbuf b = {0};
    int i, n = fs_param_count(r->vm);
    for (i = 0; i < n; i++) {
        sb_printf(&b, "%s ", fs_param_name(r->vm, i));
        sb_value(&b, r->vm, fs_param(r->vm, i));
        sb_add(&b, "\n");
    }
    write_file(r, "params", b.p ? b.p : "", b.n);
    sb_free(&b);
}

static void save_store(runner *r)
{
    sbuf b = {0};
    size_t i;
    entry *e;
    for (i = 0; i < r->store.cap; i++)
        for (e = r->store.slots[i]; e; e = e->next)
            sb_printf(&b, "%s\t%s\n", e->key, e->val);
    write_file(r, "store", b.p ? b.p : "", b.n);
    sb_free(&b);
    {
        char rng[32];
        int n = snprintf(rng, sizeof rng, "%llu\n", (unsigned long long)r->rng);
        write_file(r, "rng", rng, (size_t)n);
    }
    r->store_dirty = 0;
}

/* snapshot an idle running runner; force: also when unchanged */
static void save_snapshot(runner *r, int force)
{
    uint8_t small[4096], *buf = small;
    int n;
    if (!r->vm || !r->running)
        return;
    n = fs_snapshot(r->vm, small, sizeof small);
    if (n < 0)
        return;                 /* busy: next time */
    if (n > (int)sizeof small) {
        buf = malloc((size_t)n);
        n = fs_snapshot(r->vm, buf, (size_t)n);
    }
    if (n >= 0 && (force || n != r->last_snap_len || memcmp(buf, r->last_snap, (size_t)n))) {
        if (write_file(r, "snapshot", buf, (size_t)n) == 0) {
            free(r->last_snap);
            r->last_snap = malloc((size_t)n);
            memcpy(r->last_snap, buf, (size_t)n);
            r->last_snap_len = n;
        }
    }
    if (buf != small)
        free(buf);
    if (r->store_dirty || force)
        save_store(r);
}

/* ---- the VM's callbacks ----------------------------------------------------------------- */
static int64_t on_clock(fs_vm *vm, void *user)
{
    runner *r = user;
    (void)vm;
    return r->lockstep ? r->clock_ms : wall_ms();
}

static void args_text(sbuf *b, fs_vm *vm, const fs_value *a, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        if (i)
            sb_add(b, ",");
        sb_value(b, vm, a[i]);
    }
}

static void notice(runner *r, const char *fmt, ...)
{
    sbuf b = {0};
    va_list ap;
    int n;
    sb_printf(&b, "> %s notice ", r->name);
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    sb_grow(&b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b.p + b.n, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b.n += (size_t)n;
    sb_add(&b, "\n");
    push_attached(r, b.p, b.n);
    push_subscribers(r, SUB_LOG, b.p, b.n);
    sb_free(&b);
}

static uint64_t rng_next(runner *r)
{
    uint64_t x = r->rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    r->rng = x;
    r->store_dirty = 1;
    return x * 2685821657736338717ull;
}

static fs_value bad_result(int ret)
{
    return ret == FS_STR ? fs_int(0) : fs_cstr("");   /* the wrong type: the call faults (10) */
}

static fs_value value_of(fs_vm *vm, int ret, const char *text, int *ok)
{
    static char buf[1 << 16];
    fs_value v = fs_int(0);
    *ok = parse_value(ret, text, buf, (int)sizeof buf, &v) == 0;
    (void)vm;
    return v;
}

static fs_value pure_call(runner *r, const char *name, const fs_value *a, int n)
{
    (void)n;
    if (!strcmp(name, "clamp")) {
        double x = a[0].as.f, lo = a[1].as.f, hi = a[2].as.f;
        x = x < lo ? lo : x;
        return fs_float(x > hi ? hi : x);
    }
    if (!strcmp(name, "round_even"))
        return fs_float(nearbyint(a[0].as.f));
    if (!strcmp(name, "random"))
        return fs_float((double)(rng_next(r) >> 11) * (1.0 / 9007199254740992.0));
    if (!strcmp(name, "random_int")) {
        int64_t lo = a[0].as.i, hi = a[1].as.i;
        if (hi < lo)
            return fs_int((int32_t)lo);
        return fs_int((int32_t)(lo + (int64_t)(rng_next(r) % (uint64_t)(hi - lo + 1))));
    }
    return fs_int(0);
}

static fs_value on_extern(fs_vm *vm, const fs_value *a, int n, void *user)
{
    runner *r = user;
    int idx = fs_current_extern(vm), ret = fs_extern_ret(vm, idx), ok;
    const char *name = fs_extern_name(vm, idx);
    sbuf b = {0}, args = {0};
    fs_value v = fs_int(0);
    args_text(&args, vm, a, n);
    switch (r->kind[idx]) {
    case K_ACTION:
        r->st_actions++;
        sb_printf(&b, "> %s action %s", r->name, name);
        {
            int i;
            for (i = 0; i < n; i++) {
                sb_add(&b, " ");
                sb_value(&b, vm, a[i]);
            }
        }
        sb_add(&b, "\n");
        if (!push_attached(r, b.p, b.n))
            r->st_unattached++;
        break;
    case K_PURE:
        v = pure_call(r, name, a, n);
        break;
    case K_STORE:
        if (ret == FS_NONE_TYPE) {                  /* set_NAME(keys..., value) */
            sbuf key = {0}, val = {0};
            sb_printf(&key, "%s\x1f", name + 4);
            args_text(&key, vm, a, n - 1);
            sb_value(&val, vm, a[n - 1]);
            tab_put(&r->store, key.p, val.p);
            r->store_dirty = 1;
            sb_free(&key);
            sb_free(&val);
        } else {
            const char *text;
            sb_printf(&b, "%s\x1f%s", name, args.p ? args.p : "");
            text = tab_get(&r->store, b.p);
            if (!text)
                v = ret == FS_STR ? fs_empty_str() : ret == FS_FLOAT ? fs_float(0.0) : ret == FS_TIME ? fs_time(0)
                                                                                    : fs_int(0);
            else {
                v = value_of(vm, ret, text, &ok);
                if (!ok)
                    v = bad_result(ret);
            }
        }
        break;
    default: {                                       /* K_READ */
        const char *scopes[2] = {r->name, "*"}, *text = NULL;
        int s, w;
        for (s = 0; s < 2 && !text; s++)
            for (w = 0; w < 2 && !text; w++) {
                b.n = 0;
                sb_printf(&b, "%s\x1f%s\x1f%s", scopes[s], name, w ? "*" : (args.p ? args.p : ""));
                text = tab_get(&values, b.p);
            }
        if (text) {
            v = value_of(vm, ret, text, &ok);
            if (ok)
                break;
            notice(r, "badvalue %s(%s) %s", name, args.p ? args.p : "", text);
        } else {
            notice(r, "unset %s(%s)", name, args.p ? args.p : "");
        }
        r->st_unset++;
        v = bad_result(ret);
    }
    }
    sb_free(&b);
    sb_free(&args);
    return v;
}

static void on_emit(fs_vm *vm, int event, const fs_value *a, int n, void *user)
{
    runner *r = user;
    sbuf b = {0};
    int i;
    sb_printf(&b, "> %s emit %s", r->name, fs_event_name(vm, event));
    for (i = 0; i < n; i++) {
        sb_add(&b, " ");
        sb_value(&b, vm, a[i]);
    }
    sb_add(&b, "\n");
    push_attached(r, b.p, b.n);
    sb_free(&b);
}

static void on_fault(fs_vm *vm, int code, int pc, void *user)
{
    runner *r = user;
    fault_rec *f;
    const char *st = fs_state(vm) >= 0 ? fs_state_name(vm, fs_state(vm)) : "-";
    r->st_faults++;
    if (r->n_faults == MAX_FAULTS)
        memmove(r->faults, r->faults + 1, sizeof r->faults[0] * (MAX_FAULTS - 1)), r->n_faults--;
    f = &r->faults[r->n_faults++];
    f->code = code;
    f->pc = pc;
    f->at = wall_ms();
    snprintf(f->state, sizeof f->state, "%s", st);
    {
        sbuf b = {0};
        sb_printf(&b, "> %s fault %d %d %s\n", r->name, code, pc, st);
        push_attached(r, b.p, b.n);
        push_subscribers(r, SUB_LOG, b.p, b.n);
        sb_free(&b);
    }
}

static void on_log(fs_vm *vm, int level, const char *tmpl, uint16_t len, const fs_value *values_, int n,
                   void *user)
{
    static const char *const names[] = {"debug", "info", "warning", "error"};
    static char buf[8192];
    runner *r = user;
    sbuf b = {0};
    int m = fs_format_log(vm, tmpl, len, values_, n, buf, (int)sizeof buf);
    r->st_logs++;
    if (!(r->sinks & SUB_LOG))
        return;
    if (m > (int)sizeof buf - 1)
        m = (int)sizeof buf - 1;
    sb_printf(&b, "> %s log %s ", r->name, names[level & 3]);
    sb_quoted(&b, buf, (size_t)m);
    sb_add(&b, "\n");
    push_subscribers(r, SUB_LOG, b.p, b.n);
    sb_free(&b);
}

static void text_piece(runner *r, sbuf *line, int *in, int kind, const uint8_t *d, int len, int end)
{
    char piece[FS_RECORD_TEXT_MAX];
    int n;
    if (!line->n)
        sb_printf(line, "> %s ", r->name);
    n = fs_record_text(d, len, end, in, piece);
    sb_addn(line, piece, (size_t)n);
    if (end) {
        push_subscribers(r, kind, line->p, line->n);
        line->n = 0;
    }
}

static void on_observe(fs_vm *vm, const uint8_t *d, int len, int end, void *user)
{
    runner *r = user;
    (void)vm;
    text_piece(r, &r->obs_line, &r->obs_in, SUB_OBSERVE, d, len, end);
}

static void on_record(fs_vm *vm, const uint8_t *d, int len, int end, void *user)
{
    runner *r = user;
    (void)vm;
    text_piece(r, &r->rec_line, &r->rec_in, SUB_RECORD, d, len, end);
}

/* ---- running ------------------------------------------------------------------------------ */
static void drive(runner *r)
{
    int64_t t0 = mono_us(), dt;
    while (fs_run(r->vm, 100000) == 100000)
        ;
    dt = mono_us() - t0;
    r->st_runs++;
    r->st_us += (uint64_t)dt;
    if ((uint64_t)dt > r->st_max_us)
        r->st_max_us = (uint64_t)dt;
}

/* Move r's time on by dt ms, expiry by expiry: fs_tick() fires a timer at most once per call,
 * so a jump over several periods is cut at each due timer (and now() reads the expiry's time
 * in lock-step).  At most MAX_CATCHUP expiries per call; the rest of the jump is one tick. */
#define MAX_CATCHUP 100000
static void advance(runner *r, int64_t dt)
{
    int n = 0;
    while (dt > 0) {
        int64_t step = dt, i;
        if (n++ < MAX_CATCHUP)
            for (i = 0; i < r->vm->n_timers; i++)
                if (r->vm->timers[i].active && r->vm->timers[i].remaining > 0 && r->vm->timers[i].remaining < step)
                    step = r->vm->timers[i].remaining;
        if (step > INT32_MAX)
            step = INT32_MAX;
        if (r->lockstep)
            r->clock_ms += step;
        fs_tick(r->vm, (int32_t)step);
        drive(r);
        dt -= step;
    }
}

/* set the sinks the subscribers need; a new observe/record subscriber gets a keyframe */
static void update_sinks(runner *r, int keyframe)
{
    int want = subscribed_kinds(r);
    if (!r->vm)
        return;
    if ((want & SUB_OBSERVE) != (r->sinks & SUB_OBSERVE)) {
        fs_set_observe_sink(r->vm, (want & SUB_OBSERVE) ? on_observe : NULL);
        r->obs_line.n = 0;
        r->obs_in = 0;
    }
    if ((want & SUB_RECORD) != (r->sinks & SUB_RECORD)) {
        fs_set_record_sink(r->vm, (want & SUB_RECORD) ? on_record : NULL);
        r->rec_line.n = 0;
        r->rec_in = 0;
    }
    r->sinks = want;
    if (keyframe && r->running && (want & (SUB_OBSERVE | SUB_RECORD)))
        fs_record_keyframe(r->vm);
}

static void free_vm(runner *r)
{
    free(r->vm);
    free(r->image);
    r->vm = NULL;
    r->image = NULL;
    r->running = 0;
    r->sinks = 0;
    free(r->last_snap);
    r->last_snap = NULL;
    r->last_snap_len = 0;
}

static int pure_signature(fs_vm *vm, int idx)
{
    const char *n = fs_extern_name(vm, idx);
    int argc = fs_extern_argc(vm, idx), ret = fs_extern_ret(vm, idx), i;
    struct { const char *name; int argc; int types[3]; int ret; } lib[] = {
        {"clamp", 3, {FS_FLOAT, FS_FLOAT, FS_FLOAT}, FS_FLOAT},
        {"round_even", 1, {FS_FLOAT, 0, 0}, FS_FLOAT},
        {"random", 0, {0, 0, 0}, FS_FLOAT},
        {"random_int", 2, {FS_INT, FS_INT, 0}, FS_INT},
    };
    size_t k;
    for (k = 0; k < sizeof lib / sizeof lib[0]; k++) {
        if (strcmp(lib[k].name, n) || lib[k].argc != argc || lib[k].ret != ret)
            continue;
        for (i = 0; i < argc; i++)
            if (fs_extern_arg_type(vm, idx, i) != lib[k].types[i])
                break;
        if (i == argc)
            return 1;
    }
    return 0;
}

static const char *load_error(int rc)
{
    switch (rc) {
    case FS_ERR_MAGIC: return "not a FlowScript image";
    case FS_ERR_VERSION: return "unsupported image format version";
    case FS_ERR_TRUNCATED: return "truncated image";
    case FS_ERR_LIMIT: return "the image needs more than this fsd allows (FS_MAX_*)";
    case FS_ERR_INDEX: return "bad index in the image";
    case FS_ERR_OFFSET: return "bad code offset in the image";
    case FS_ERR_FEATURE: return "the image needs a feature this build left out";
    default: return "invalid image";
    }
}

/* Load image (taken over) into r with the given kinds ("NAME=KIND" words); err: message */
static int install(runner *r, uint8_t *image, size_t len, char **kinds, int nk, sbuf *err)
{
    fs_vm *vm = calloc(1, sizeof *vm);
    uint8_t kind[FS_MAX_EXTERNS];
    int rc = fs_load(vm, image, len), i, k;
    if (rc != FS_OK) {
        sb_printf(err, "image %s", load_error(rc));
        free(vm);
        free(image);
        return -1;
    }
    for (i = 0; i < vm->n_externs; i++)
        kind[i] = fs_extern_ret(vm, i) == FS_NONE_TYPE ? K_ACTION : K_READ;
    for (k = 0; k < nk; k++) {
        char *eq = strchr(kinds[k], '=');
        int idx, kk;
        if (!eq) {
            sb_printf(err, "arg expected NAME=KIND, not %s", kinds[k]);
            goto fail;
        }
        *eq = 0;
        idx = fs_extern_id(vm, kinds[k]);
        for (kk = 0; kk < 4 && strcmp(KIND_NAMES[kk], eq + 1); kk++)
            ;
        *eq = '=';
        if (kk == 4) {
            sb_printf(err, "arg unknown kind in %s (read, action, pure, store)", kinds[k]);
            goto fail;
        }
        if (idx >= 0)                       /* a kind for an extern the script doesn't use: fine */
            kind[idx] = (uint8_t)kk;
    }
    for (i = 0; i < vm->n_externs; i++) {
        const char *n = fs_extern_name(vm, i);
        int ret = fs_extern_ret(vm, i);
        if (kind[i] == K_PURE && !pure_signature(vm, i)) {
            sb_printf(err, "pure fsd has no pure extern %s with these types (it has clamp(float, float, float) -> "
                           "float, round_even(float) -> float, random() -> float, random_int(int, int) -> int)", n);
            goto fail;
        }
        if (kind[i] == K_ACTION && ret != FS_NONE_TYPE) {
            sb_printf(err, "kind extern %s returns a value: it can't be an action", n);
            goto fail;
        }
        if (kind[i] == K_STORE && ret == FS_NONE_TYPE &&
            (strncmp(n, "set_", 4) || fs_extern_argc(vm, i) < 1)) {
            sb_printf(err, "kind @store setter %s must be set_NAME(keys..., value)", n);
            goto fail;
        }
        fs_bind_index(vm, i, on_extern);
    }
    fs_set_callbacks(vm, on_emit, on_fault, r);
    fs_set_log_handler(vm, on_log);
    fs_set_clock(vm, on_clock);
    free_vm(r);
    r->vm = vm;
    r->image = image;
    r->image_len = len;
    memcpy(r->kind, kind, sizeof kind);
    return 0;
fail:
    free(vm);
    free(image);
    return -1;
}

static void save_kinds(runner *r)
{
    sbuf b = {0};
    int i;
    for (i = 0; i < r->vm->n_externs; i++)
        sb_printf(&b, "%s=%s\n", fs_extern_name(r->vm, i), KIND_NAMES[r->kind[i]]);
    write_file(r, "kinds", b.p ? b.p : "", b.n);
    sb_free(&b);
}

/* apply "NAME VALUE" lines (the params file, or the old image's values): those that fit */
static void apply_params(runner *r, const char *text)
{
    char *copy = strdup(text), *line, *save = NULL;
    static char bufs[64][1024];
    int ids[64], n = 0, why;
    fs_value vals[64];
    for (line = strtok_r(copy, "\n", &save); line && n < 64; line = strtok_r(NULL, "\n", &save)) {
        char *w[3];
        int p;
        if (split_words(line, w, 3) != 2)
            continue;
        p = fs_param_id(r->vm, w[0]);
        if (p < 0 || parse_value(fs_param_type(r->vm, p), w[1], bufs[n], (int)sizeof bufs[n], &vals[n]))
            continue;
        ids[n++] = p;
    }
    if (n && fs_set_params(r->vm, ids, vals, n, &why) != FS_OK) {
        /* all together failed (e.g. a rule): try one by one, keep what fits */
        int k;
        for (k = 0; k < n; k++)
            fs_set_params(r->vm, &ids[k], &vals[k], 1, &why);
    }
    free(copy);
}

static void params_text(runner *r, sbuf *b)
{
    int i, n = fs_param_count(r->vm);
    for (i = 0; i < n; i++) {
        sb_printf(b, "%s ", fs_param_name(r->vm, i));
        sb_value(b, r->vm, fs_param(r->vm, i));
        sb_add(b, "\n");
    }
}

static void load_store(runner *r)
{
    size_t len;
    char *text = (char *)read_file(r, "store", &len), *line, *save = NULL;
    uint8_t *rng;
    tab_clear(&r->store);
    if (text) {
        for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *tab = strrchr(line, '\t');
            if (tab) {
                *tab = 0;
                tab_put(&r->store, line, tab + 1);
            }
        }
        free(text);
    }
    rng = read_file(r, "rng", &len);
    r->rng = rng ? strtoull((char *)rng, NULL, 10) : 0;
    free(rng);
    if (!r->rng) {
        r->rng = fnv64(r->name, strlen(r->name));
        if (!r->rng)
            r->rng = 1;
    }
}

/* start: from the snapshot when it belongs to this image, else boot */
static const char *start_runner(runner *r)
{
    size_t len;
    uint8_t *snap;
    const char *how = "boot";
    if (r->running)
        return "running";
    if (r->lockstep && !r->has_t)
        r->clock_ms = wall_ms();
    snap = read_file(r, "snapshot", &len);
    r->running = 1;
    update_sinks(r, 0);
    if (snap && fs_restore(r->vm, snap, len) == FS_OK) {
        how = "restored";
    } else {
        if (snap)
            fs_reset(r->vm);
        fs_start(r->vm);
    }
    free(snap);
    drive(r);
    update_sinks(r, 1);
    write_file(r, "running", "", 0);
    save_snapshot(r, 1);
    return how;
}

static void stop_runner(runner *r, int keep_marker)
{
    if (!r->running)
        return;
    drive(r);
    save_snapshot(r, 1);
    r->running = 0;
    if (!keep_marker)
        remove_file(r, "running");
    fs_reset(r->vm);
}

static runner *new_runner(const char *name)
{
    runner *r = calloc(1, sizeof *r), **tail = &runners;
    snprintf(r->name, sizeof r->name, "%s", name);
    while (*tail)
        tail = &(*tail)->next;
    *tail = r;
    return r;
}

/* load a runner from its directory (daemon start) */
static void restore_runner(const char *name)
{
    runner *r = new_runner(name);
    size_t len;
    uint8_t *image = read_file(r, "image.fsb", &len), *k, *p, *mode, *marker;
    char *kinds[FS_MAX_EXTERNS], *save = NULL, *line;
    int nk = 0;
    sbuf err = {0};
    if (!image)
        return;
    k = read_file(r, "kinds", &(size_t){0});
    if (k)
        for (line = strtok_r((char *)k, "\n", &save); line && nk < FS_MAX_EXTERNS; line = strtok_r(NULL, "\n", &save))
            kinds[nk++] = line;
    if (install(r, image, len, kinds, nk, &err)) {
        fprintf(stderr, "fsd: %s: %s\n", name, err.p);
        free(k);
        sb_free(&err);
        return;
    }
    free(k);
    r->source = (char *)read_file(r, "source.fs", &(size_t){0});
    mode = read_file(r, "clock", &(size_t){0});
    r->lockstep = mode && !strncmp((char *)mode, "external", 8);
    free(mode);
    p = read_file(r, "params", &(size_t){0});
    if (p)
        apply_params(r, (char *)p);
    free(p);
    load_store(r);
    marker = read_file(r, "running", &(size_t){0});
    if (marker) {
        free(marker);
        fprintf(stderr, "fsd: %s: %s\n", name, start_runner(r));
    }
}

static void remove_runner(runner *r)
{
    runner **pp;
    sbuf p = {0};
    static const char *const files[] = {"image.fsb", "source.fs", "kinds", "params", "snapshot", "store",
                                        "rng", "clock", "running"};
    size_t i;
    stop_runner(r, 0);
    for (i = 0; i < sizeof files / sizeof files[0]; i++)
        remove_file(r, files[i]);
    path_of(&p, r, NULL);
    rmdir(p.p);
    sb_free(&p);
    for (pp = &runners; *pp != r; pp = &(*pp)->next)
        ;
    *pp = r->next;
    free_vm(r);
    free(r->source);
    tab_clear(&r->store);
    sb_free(&r->obs_line);
    sb_free(&r->rec_line);
    free(r);
}

/* ---- requests ---------------------------------------------------------------------------- */
#define ERR(code, ...) do { sb_printf(out, "err %s ", code); sb_printf(out, __VA_ARGS__); sb_add(out, "\n"); return; } while (0)

static runner *need_runner(const char *name, sbuf *out, int deployed)
{
    runner *r = find_runner(name);
    if (!r || (deployed && !r->vm)) {
        sb_printf(out, "err unknown no runner %s\n", name);
        return NULL;
    }
    return r;
}

/* the runners a request names: one, or "*" for every running one */
static int each_runner(const char *name, runner **list, int max)
{
    runner *r;
    int n = 0;
    if (strcmp(name, "*")) {
        r = find_runner(name);
        if (r && r->vm)
            list[n++] = r;
        return n;
    }
    for (r = runners; r && n < max; r = r->next)
        if (r->vm && r->running)
            list[n++] = r;
    return n;
}

static int count_runners(void)
{
    runner *r;
    int n = 0;
    for (r = runners; r; r = r->next)
        n++;
    return n;
}

static void cmd_deploy(char **w, int n, sbuf *out)
{
    runner *r;
    uint8_t *image, *src = NULL;
    long len, slen = 0;
    char *kinds[MAX_WORDS];
    int nk = 0, i, was_running, created = 0;
    sbuf err = {0}, oldp = {0}, dir = {0};
    uint32_t old_hash = 0;
    if (n < 3)
        ERR("arg", "deploy RUNNER IMAGE_HEX [source=HEX] [NAME=KIND ...]");
    if (!valid_name(w[1]))
        ERR("arg", "bad runner name %s (letters, digits, _ - .; at most 64)", w[1]);
    if ((len = unhex(w[2], &image)) < 0)
        ERR("arg", "the image is not hex");
    for (i = 3; i < n; i++) {
        if (!strncmp(w[i], "source=", 7)) {
            free(src);
            if ((slen = unhex(w[i] + 7, &src)) < 0) {
                free(image);
                ERR("arg", "the source is not hex");
            }
        } else {
            kinds[nk++] = w[i];
        }
    }
    r = find_runner(w[1]);
    if (!r) {
        r = new_runner(w[1]);
        created = 1;
    }
    was_running = r->running;
    if (r->vm) {
        params_text(r, &oldp);
        old_hash = fs_image_hash(r->vm);
        stop_runner(r, 1);
    }
    path_of(&dir, r, NULL);
    mkdir(dir.p, 0750);
    sb_free(&dir);
    if (install(r, image, (size_t)len, kinds, nk, &err)) {
        sb_printf(out, "err %s\n", err.p);
        sb_free(&err);
        free(src);
        if (created)
            remove_runner(r);
        else if (r->vm && was_running)
            start_runner(r);
        sb_free(&oldp);
        return;
    }
    write_file(r, "image.fsb", r->image, r->image_len);
    free(r->source);
    r->source = NULL;
    if (src) {
        r->source = malloc((size_t)slen + 1);
        memcpy(r->source, src, (size_t)slen);
        r->source[slen] = 0;
        write_file(r, "source.fs", src, (size_t)slen);
        free(src);
    } else {
        remove_file(r, "source.fs");
    }
    save_kinds(r);
    if (oldp.p)
        apply_params(r, oldp.p);      /* the parameters that still fit keep their values */
    sb_free(&oldp);
    save_params(r);
    if (old_hash != fs_image_hash(r->vm))
        remove_file(r, "snapshot");
    if (created)
        load_store(r);
    if (was_running)
        start_runner(r);
    sb_printf(out, "ok %08lx %s\n", (unsigned long)fs_image_hash(r->vm), was_running ? "running" : "stopped");
}

static void cmd_params(runner *r, char **w, int n, sbuf *out)
{
    static char bufs[MAX_WORDS / 2][4096];
    int ids[MAX_WORDS / 2], m = 0, k, why = 0, rc;
    fs_value vals[MAX_WORDS / 2];
    if (n < 4 || n % 2)
        ERR("arg", "params RUNNER NAME VALUE ...");
    for (k = 2; k + 1 < n; k += 2) {
        int p = fs_param_id(r->vm, w[k]);
        if (p < 0)
            ERR("arg", "no parameter %s", w[k]);
        if (parse_value(fs_param_type(r->vm, p), w[k + 1], bufs[m], (int)sizeof bufs[m], &vals[m]))
            ERR("arg", "%s: not a value of its type: %s", w[k], w[k + 1]);
        ids[m++] = p;
    }
    rc = fs_set_params(r->vm, ids, vals, m, &why);
    switch (rc) {
    case FS_OK:
        break;
    case FS_ERR_RANGE: ERR("range", "%s", fs_param_name(r->vm, why));
    case FS_ERR_RULE: {
        const char *msg = fs_rule_message(r->vm, why);
        sb_add(out, "err rule ");
        sb_quoted(out, msg ? msg : "", msg ? strlen(msg) : 0);
        sb_add(out, "\n");
        return;
    }
    case FS_ERR_BUSY: ERR("busy", "a handler is running");
    case FS_ERR_FAULT: ERR("fault", "the rules' check faulted");
    case FS_ERR_MEM: ERR("mem", "no room for the strings");
    default: ERR("arg", "%s", why >= 0 && why < fs_param_count(r->vm) ? fs_param_name(r->vm, why) : "?");
    }
    if (r->running && !r->lockstep)
        drive(r);
    save_params(r);
    sb_add(out, "ok\n");
}

static void cmd_post(char **w, int n, sbuf *out)
{
    static char bufs[FS_MAX_EVENT_ARGS][4096];
    runner *list[4096];
    int nr, i, posted = 0;
    if (n < 3)
        ERR("arg", "post RUNNER|* EVENT ARGS...");
    nr = each_runner(w[1], list, 4096);
    if (!nr && strcmp(w[1], "*"))
        ERR("unknown", "no runner %s", w[1]);
    for (i = 0; i < nr; i++) {
        runner *r = list[i];
        int ev = fs_event_id(r->vm, w[2]), argc, k, rc;
        fs_value args[FS_MAX_EVENT_ARGS];
        if (ev < 0 || ev < 4) {          /* not declared (or a built-in event) */
            if (strcmp(w[1], "*"))
                ERR("arg", "%s declares no event %s", r->name, w[2]);
            continue;
        }
        if (!r->running) {
            if (strcmp(w[1], "*"))
                ERR("stopped", "%s is not running", r->name);
            continue;
        }
        argc = fs_event_argc(r->vm, ev);
        if (n - 3 > argc)
            ERR("arg", "event %s takes %d argument(s)", w[2], argc);
        for (k = 0; k < n - 3; k++)
            if (parse_value(fs_event_arg_type(r->vm, ev, k), w[3 + k], bufs[k], (int)sizeof bufs[k], &args[k]))
                ERR("arg", "argument %d of %s: not a value of its type: %s", k + 1, w[2], w[3 + k]);
        rc = fs_post(r->vm, ev, args, n - 3);
        r->st_posts++;
        if (rc == FS_OK)
            posted++;
        if (!r->lockstep)
            drive(r);
    }
    sb_printf(out, "ok %d\n", posted);
}

static void cmd_set(char **w, int n, sbuf *out)
{
    sbuf key = {0};
    int eq, k;
    for (eq = 0; eq < n && strcmp(w[eq], "="); eq++)
        ;
    if (n < 5 || eq != n - 2 || eq < 3)
        ERR("arg", "set RUNNER|* NAME [ARG...|*] = VALUE");
    if (strcmp(w[1], "*") && !valid_name(w[1]))
        ERR("arg", "bad runner name %s", w[1]);
    sb_printf(&key, "%s\x1f%s\x1f", w[1], w[2]);
    for (k = 3; k < eq; k++) {
        if (k > 3)
            sb_add(&key, ",");
        sb_add(&key, w[k]);
    }
    tab_put(&values, key.p, w[n - 1]);
    sb_free(&key);
    sb_add(out, "ok\n");
}

static void cmd_run(char **w, int n, sbuf *out)
{
    fs_value t;
    char buf[8];
    runner *r;
    int k, ran = 0;
    if (n < 2 || parse_value(FS_TIME, w[1], buf, (int)sizeof buf, &t))
        ERR("arg", "run TIME [RUNNER...] (TIME: ms since 1970 or 2026-12-09T12:00:00Z)");
    for (r = runners; r; r = r->next) {
        if (!r->vm || !r->running || !r->lockstep)
            continue;
        if (n > 2) {
            for (k = 2; k < n && strcmp(w[k], r->name); k++)
                ;
            if (k == n)
                continue;
        }
        if (r->has_t && t.as.t > r->clock_ms)
            advance(r, t.as.t - r->clock_ms);
        r->clock_ms = t.as.t;
        r->has_t = 1;
        drive(r);
        ran++;
    }
    sb_printf(out, "ok %lld %d\n", (long long)t.as.t, ran);
}

static void cmd_status(runner *r, sbuf *out)
{
    int i, n;
    sb_printf(out, "= run %s\n= clock %s\n", r->running ? "running" : "stopped", r->lockstep ? "external" : "wall");
    sb_printf(out, "= image %08lx %s\n", (unsigned long)fs_image_hash(r->vm),
              fs_program_name(r->vm) ? fs_program_name(r->vm) : "-");
    sb_printf(out, "= state %s\n", fs_state(r->vm) >= 0 ? fs_state_name(r->vm, fs_state(r->vm)) : "-");
    n = fs_param_count(r->vm);
    for (i = 0; i < n; i++) {
        sb_printf(out, "= param %s ", fs_param_name(r->vm, i));
        sb_value(out, r->vm, fs_param(r->vm, i));
        sb_add(out, "\n");
    }
    n = fs_global_count(r->vm);
    for (i = 0; i < n; i++) {
        sb_printf(out, "= global %d ", i);
        sb_value(out, r->vm, fs_global(r->vm, i));
        sb_add(out, "\n");
    }
    for (i = 0; i < r->vm->n_externs; i++)
        sb_printf(out, "= extern %s %s\n", fs_extern_name(r->vm, i), KIND_NAMES[r->kind[i]]);
    for (i = 0; i < r->n_faults; i++)
        sb_printf(out, "= fault %d %d %s %lld\n", r->faults[i].code, r->faults[i].pc, r->faults[i].state,
                  (long long)r->faults[i].at);
    sb_printf(out, "= stat posts %llu\n= stat actions %llu\n= stat unattached %llu\n= stat faults %llu\n"
                   "= stat unset %llu\n= stat logs %llu\n= stat runs %llu\n= stat run_us %llu\n= stat max_run_us %llu\n",
              (unsigned long long)r->st_posts, (unsigned long long)r->st_actions,
              (unsigned long long)r->st_unattached, (unsigned long long)r->st_faults,
              (unsigned long long)r->st_unset, (unsigned long long)r->st_logs, (unsigned long long)r->st_runs,
              (unsigned long long)r->st_us, (unsigned long long)r->st_max_us);
    sb_add(out, "ok\n");
}

static void add_sub(sub **list, const char *name, int kinds)
{
    sub *s;
    for (s = *list; s; s = s->next)
        if (!strcmp(s->runner, name)) {
            s->kinds |= kinds;
            return;
        }
    s = calloc(1, sizeof *s);
    snprintf(s->runner, sizeof s->runner, "%s", name);
    s->kinds = kinds;
    s->next = *list;
    *list = s;
}

static void drop_sub(sub **list, const char *name, int kinds)
{
    sub **pp = list, *s;
    while ((s = *pp)) {
        if (!strcmp(s->runner, name)) {
            s->kinds &= ~kinds;
            if (!s->kinds) {
                *pp = s->next;
                free(s);
                continue;
            }
        }
        pp = &s->next;
    }
}

static int sub_kind(const char *k)
{
    return !strcmp(k, "observe") ? SUB_OBSERVE : !strcmp(k, "record") ? SUB_RECORD : !strcmp(k, "log") ? SUB_LOG : 0;
}

static void request(conn *c, char *line)
{
    char *w[MAX_WORDS];
    int n = split_words(line, w, MAX_WORDS);
    sbuf *out = &c->out;
    runner *r;
    if (n < 0)
        ERR("arg", "too many words");
    if (n == 0)
        return;
    if (!strcmp(w[0], "hello")) {
        sb_printf(out, "ok fsd %d %d\n", FSD_PROTOCOL, count_runners());
    } else if (!strcmp(w[0], "deploy")) {
        cmd_deploy(w, n, out);
    } else if (!strcmp(w[0], "list")) {
        for (r = runners; r; r = r->next)
            if (r->vm)
                sb_printf(out, "= %s %s %s %08lx %s\n", r->name, r->running ? "running" : "stopped",
                          fs_state(r->vm) >= 0 ? fs_state_name(r->vm, fs_state(r->vm)) : "-",
                          (unsigned long)fs_image_hash(r->vm), fs_program_name(r->vm) ? fs_program_name(r->vm) : "-");
        sb_add(out, "ok\n");
    } else if (!strcmp(w[0], "set")) {
        cmd_set(w, n, out);
    } else if (!strcmp(w[0], "post")) {
        cmd_post(w, n, out);
    } else if (!strcmp(w[0], "run")) {
        cmd_run(w, n, out);
    } else if (!strcmp(w[0], "attach") || !strcmp(w[0], "detach")) {
        if (n != 2)
            ERR("arg", "%s RUNNER|*", w[0]);
        if (w[0][0] == 'a')
            add_sub(&c->attached, w[1], 1);
        else
            drop_sub(&c->attached, w[1], 1);
        sb_add(out, "ok\n");
    } else if (n < 2) {
        ERR("arg", "unknown request %s (or wrong arguments)", w[0]);
    } else if (!(r = need_runner(w[1], out, 1))) {
        return;
    } else if (!strcmp(w[0], "start") && n == 2) {
        sb_printf(out, "ok %s\n", start_runner(r));
    } else if (!strcmp(w[0], "stop") && n == 2) {
        stop_runner(r, 0);
        sb_add(out, "ok\n");
    } else if (!strcmp(w[0], "reset") && n == 2) {
        if (!r->running)
            ERR("stopped", "%s is not running", r->name);
        fs_reset(r->vm);
        fs_start(r->vm);
        drive(r);
        update_sinks(r, 1);
        save_snapshot(r, 1);
        sb_add(out, "ok\n");
    } else if (!strcmp(w[0], "remove") && n == 2) {
        remove_runner(r);
        sb_add(out, "ok\n");
    } else if (!strcmp(w[0], "params")) {
        cmd_params(r, w, n, out);
    } else if (!strcmp(w[0], "status") && n == 2) {
        cmd_status(r, out);
    } else if (!strcmp(w[0], "source") && n == 2) {
        sb_add(out, "= ");
        if (r->source)
            sb_hex(out, (const uint8_t *)r->source, strlen(r->source));
        sb_add(out, "\nok\n");
    } else if (!strcmp(w[0], "store") && n == 2) {
        size_t i;
        entry *e;
        for (i = 0; i < r->store.cap; i++)
            for (e = r->store.slots[i]; e; e = e->next) {
                char *sep = strchr(e->key, '\x1f');
                sb_printf(out, "= %.*s(%s) %s\n", (int)(sep - e->key), e->key, sep + 1, e->val);
            }
        sb_add(out, "ok\n");
    } else if (!strcmp(w[0], "snapshot") && n == 2) {
        save_snapshot(r, 1);
        sb_printf(out, "ok %d\n", r->last_snap_len);
    } else if (!strcmp(w[0], "clock") && n == 3 && (!strcmp(w[2], "external") || !strcmp(w[2], "wall"))) {
        r->lockstep = w[2][0] == 'e';
        if (r->lockstep && !r->has_t)
            r->clock_ms = wall_ms();
        write_file(r, "clock", w[2], strlen(w[2]));
        sb_add(out, "ok\n");
    } else if ((!strcmp(w[0], "subscribe") || !strcmp(w[0], "unsubscribe")) && n == 3 && sub_kind(w[2])) {
        if (w[0][0] == 's')
            add_sub(&c->subs, r->name, sub_kind(w[2]));
        else
            drop_sub(&c->subs, r->name, sub_kind(w[2]));
        sb_add(out, "ok\n");
        update_sinks(r, w[0][0] == 's');       /* the keyframe follows the ok */
    } else {
        ERR("arg", "unknown request %s (or wrong arguments)", w[0]);
    }
}

/* ---- the loop ---------------------------------------------------------------------------- */
static void close_conn(conn *c)
{
    conn **pp;
    sub *s, *nx;
    runner *r;
    for (pp = &conns; *pp != c; pp = &(*pp)->next)
        ;
    *pp = c->next;
    close(c->fd);
    for (s = c->subs; s; s = nx) {
        nx = s->next;
        free(s);
    }
    for (s = c->attached; s; s = nx) {
        nx = s->next;
        free(s);
    }
    sb_free(&c->in);
    sb_free(&c->out);
    free(c);
    for (r = runners; r; r = r->next)
        update_sinks(r, 0);
}

static void on_readable(conn *c)
{
    char buf[65536];
    ssize_t n = read(c->fd, buf, sizeof buf);
    size_t start = 0, i;
    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EINTR))
            c->closing = 1;
        return;
    }
    sb_addn(&c->in, buf, (size_t)n);
    for (i = c->in.n - (size_t)n; i < c->in.n; i++) {
        if (c->in.p[i] != '\n')
            continue;
        c->in.p[i] = 0;
        if (i > start && c->in.p[i - 1] == '\r')
            c->in.p[i - 1] = 0;
        request(c, c->in.p + start);
        start = i + 1;
    }
    if (start) {
        memmove(c->in.p, c->in.p + start, c->in.n - start);
        c->in.n -= start;
    }
    if (c->in.n > MAX_LINE) {
        conn_write(c, "err arg line too long\n", 22);
        c->closing = 1;
    }
}

static void on_writable(conn *c)
{
    ssize_t n = write(c->fd, c->out.p + c->out_off, c->out.n - c->out_off);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR)
            c->closing = 2;
        return;
    }
    c->out_off += (size_t)n;
    if (c->out_off == c->out.n) {
        c->out.n = c->out_off = 0;
        if (c->dropped) {
            /* the client fell behind: tell it, and give its streams a keyframe to rejoin at */
            sub *s;
            sb_printf(&c->out, "> * notice dropped %llu\n", (unsigned long long)c->dropped);
            c->dropped = 0;
            for (s = c->subs; s; s = s->next) {
                runner *r = find_runner(s->runner);
                if (r && r->vm && r->running && (s->kinds & (SUB_OBSERVE | SUB_RECORD)))
                    fs_record_keyframe(r->vm);
            }
        }
    } else if (c->out_off > (1u << 20)) {
        memmove(c->out.p, c->out.p + c->out_off, c->out.n - c->out_off);
        c->out.n -= c->out_off;
        c->out_off = 0;
    }
}

static void on_signal(int sig)
{
    (void)sig;
    stop_flag = 1;
}

static void usage(void)
{
    fputs("usage: fsd -d STATE_DIR -s SOCKET [-t TICK_MS] [-n SNAPSHOT_SECS]\n", stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    const char *sock_path = NULL;
    struct sockaddr_un addr;
    int lfd, i;
    int64_t last_tick;
    DIR *d;
    struct dirent *de;
    struct sigaction sa;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) state_dir = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) sock_path = argv[++i];
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) tick_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) snapshot_secs = atoi(argv[++i]);
        else usage();
    }
    if (!state_dir || !sock_path || tick_ms < 1 || snapshot_secs < 1)
        usage();
    mkdir(state_dir, 0750);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    d = opendir(state_dir);
    if (!d) {
        fprintf(stderr, "fsd: %s: %s\n", state_dir, strerror(errno));
        return 1;
    }
    while ((de = readdir(d)))
        if (valid_name(de->d_name))
            restore_runner(de->d_name);
    closedir(d);

    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof addr.sun_path) {
        fputs("fsd: socket path too long\n", stderr);
        return 1;
    }
    strcpy(addr.sun_path, sock_path);
    unlink(sock_path);
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof addr) || listen(lfd, 64)) {
        fprintf(stderr, "fsd: %s: %s\n", sock_path, strerror(errno));
        return 1;
    }
    chmod(sock_path, 0660);
    fcntl(lfd, F_SETFL, O_NONBLOCK);
    fprintf(stderr, "fsd: listening on %s, %d runner(s)\n", sock_path, count_runners());

    last_tick = mono_us();
    next_snapshot_us = last_tick + (int64_t)snapshot_secs * 1000000;
    while (!stop_flag) {
        struct pollfd *fds;
        conn *c, *nx;
        runner *r;
        int nfds = 1, k, timeout;
        int64_t now, dt_ms;
        for (c = conns; c; c = c->next)
            nfds++;
        fds = calloc((size_t)nfds, sizeof *fds);
        fds[0].fd = lfd;
        fds[0].events = POLLIN;
        for (k = 1, c = conns; c; c = c->next, k++) {
            fds[k].fd = c->fd;
            fds[k].events = POLLIN | (c->out.n > c->out_off ? POLLOUT : 0);
        }
        now = mono_us();
        timeout = (int)((last_tick + tick_ms * 1000 - now) / 1000);
        if (timeout < 0)
            timeout = 0;
        if (poll(fds, (nfds_t)nfds, timeout) < 0 && errno != EINTR) {
            perror("fsd: poll");
            break;
        }
        if (fds[0].revents & POLLIN) {
            int fd;
            while ((fd = accept(lfd, NULL, NULL)) >= 0) {
                conn *nc = calloc(1, sizeof *nc), **tail = &conns;
                fcntl(fd, F_SETFL, O_NONBLOCK);
                nc->fd = fd;
                while (*tail)
                    tail = &(*tail)->next;
                *tail = nc;
            }
        }
        for (k = 1, c = conns; c && k < nfds; c = c->next, k++) {
            if (fds[k].revents & (POLLIN | POLLHUP | POLLERR))
                on_readable(c);
        }
        free(fds);
        /* timers of the free-running runners */
        now = mono_us();
        dt_ms = (now - last_tick) / 1000;
        if (dt_ms >= tick_ms) {
            last_tick += dt_ms * 1000;
            for (r = runners; r; r = r->next)
                if (r->vm && r->running && !r->lockstep)
                    advance(r, dt_ms);
        }
        if (now >= next_snapshot_us) {
            next_snapshot_us = now + (int64_t)snapshot_secs * 1000000;
            for (r = runners; r; r = r->next)
                save_snapshot(r, 0);
        }
        for (c = conns; c; c = c->next)
            if (c->out.n > c->out_off && c->closing != 2)
                on_writable(c);
        for (c = conns; c; c = nx) {
            nx = c->next;
            if (c->closing == 2 || (c->closing && c->out.n == c->out_off))
                close_conn(c);
        }
    }
    {
        runner *r;
        for (r = runners; r; r = r->next)
            if (r->running) {
                drive(r);
                save_snapshot(r, 1);
            }
    }
    unlink(sock_path);
    fputs("fsd: stopped, snapshots saved\n", stderr);
    return 0;
}

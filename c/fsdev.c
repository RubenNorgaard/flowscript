/* fsdev: see fsdev.h */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs_text.h"
#include "fsdev.h"

static void out(fsdev *d, const char *s) { d->port->write(s, strlen(s), d->port->user); }

#if defined(__GNUC__)
static void outf(fsdev *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#endif
static void outf(fsdev *d, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof buf)
        n = (int)sizeof buf - 1;
    if (n > 0)
        d->port->write(buf, (size_t)n, d->port->user);
}

/* "#FR = KEY " + value + "\n", in a heap block of just the right size.  Without the heap
 * for it, the value is cut and ends in "..." (a whole one is a token, a quoted string or "-"). */
static void out_value_line(fsdev *d, const char *prefix, fs_value v)
{
    char small[128], one[1], *buf;
    int p = (int)strlen(prefix), m = fs_format(&d->vm, v, one, 1), cap = p + m + 2, n;
    buf = malloc((size_t)cap);
    if (!buf) {
        buf = small;
        cap = (int)sizeof small;
    }
    n = snprintf(buf, (size_t)cap, "%s", prefix);
    if (n > cap - 2)
        n = cap - 2;
    n += fs_format(&d->vm, v, buf + n, cap - n - 1);
    if (n > cap - 2) {                          /* cut: only without the heap */
        n = cap - 2;
        memcpy(buf + n - 3, "...", 3);
    }
    buf[n++] = '\n';
    d->port->write(buf, (size_t)n, d->port->user);
    if (buf != small)
        free(buf);
}

static const char *state_name(fsdev *d)
{
    int st = fs_state(&d->vm);
    return st >= 0 ? fs_state_name(&d->vm, st) : "-";
}

/* ---- the VM's callbacks ------------------------------------------------------------------ */
static void on_fault(fs_vm *vm, int code, int pc, void *user)
{
    fsdev *d = user;
    (void)vm;
    if (d->n_faults == 4)
        memmove(d->faults, d->faults + 1, sizeof d->faults[0] * 3), d->n_faults--;
    d->faults[d->n_faults].code = code;
    d->faults[d->n_faults].pc = pc;
    d->faults[d->n_faults].state = fs_state(&d->vm);
    d->n_faults++;
    outf(d, "#FN fault %d %d %s\n", code, pc, state_name(d));
}

static void on_emit(fs_vm *vm, int event, const fs_value *args, int argc, void *user)
{
    (void)vm; (void)event; (void)args; (void)argc; (void)user;
}

static void on_log(fs_vm *vm, int level, const char *tmpl, uint16_t len, const fs_value *v, int n, void *user)
{
    static const char *const names[] = {"debug", "info", "warning", "error"};
    char msg[200], q[420];
    fsdev *d = user;
    int m = fs_format_log(vm, tmpl, len, v, n, msg, (int)sizeof msg);
    if (m > (int)sizeof msg - 1)
        m = (int)sizeof msg - 1;
    fst_quote(msg, (size_t)m, q, (int)sizeof q);
    outf(d, "#FN log %s %s\n", names[level & 3], q);
}

#if FS_HAS_RECORD
static void on_observe(fs_vm *vm, const uint8_t *data, int len, int end, void *user)
{
    fsdev *d = user;
    char piece[FS_RECORD_TEXT_MAX];
    int n = fs_record_text(data, len, end, &d->obs_in, piece);
    (void)vm;
    if (!d->obs || d->obs_over || d->obs_len + n > FSDEV_FRAME_MAX)
        d->obs_over = 1;                            /* too big for the buffer: dropped */
    else
        memcpy(d->obs + d->obs_len, piece, (size_t)n);
    d->obs_len += n;                                /* counted on, for the notice */
    if (end) {
        if (!d->obs_over)
            d->port->write(d->obs, (size_t)d->obs_len, d->port->user);
        else
            outf(d, "#FN frame-dropped %d\n", d->obs_len);
        d->obs_len = d->obs_over = 0;
    }
}
#endif

/* The frame buffer, from the heap while observing.  Returns 0, or -1 if the heap has no
 * room for it (then nothing is observed). */
static int obs_buffer(fsdev *d)
{
    if (d->observing && !d->obs) {
        d->obs = malloc(FSDEV_FRAME_MAX);
        d->obs_len = d->obs_over = d->obs_in = 0;
        if (!d->obs) {
            d->observing = 0;
            return -1;
        }
    } else if (!d->observing && d->obs) {
        free(d->obs);
        d->obs = NULL;
    }
    return 0;
}

static void set_sinks(fsdev *d)
{
    fs_set_callbacks(&d->vm, on_emit, on_fault, d);
    fs_set_log_handler(&d->vm, on_log);
#if FS_HAS_RECORD
    fs_set_observe_sink(&d->vm, d->observing ? on_observe : NULL);
#endif
}

/* ---- parameters ---------------------------------------------------------------------------- */
static void params_text(fsdev *d, char *buf, size_t cap)
{
    int i, n = fs_param_count(&d->vm);
    size_t len = 0;
    buf[0] = 0;
    for (i = 0; i < n; i++) {
        static char v[FSDEV_LINE_MAX];
        int k;
        fs_format(&d->vm, fs_param(&d->vm, i), v, (int)sizeof v);
        k = snprintf(buf + len, cap - len, "%s %s\n", fs_param_name(&d->vm, i), v);
        if (k < 0 || (size_t)k >= cap - len) {
            buf[len] = 0;               /* the rest doesn't fit: kept at their defaults */
            return;
        }
        len += (size_t)k;
    }
}

static void save_params(fsdev *d)
{
    char buf[1024];
    params_text(d, buf, sizeof buf);
    if (d->port->kv_set)
        d->port->kv_set("params", buf, strlen(buf), d->port->user);
}

/* The text values of one request decode into one buffer: their text is never longer than
 * the line they came in (the saved parameters are shorter than a line too). */
static char val_text[FSDEV_LINE_MAX + FS_MAX_EVENT_ARGS + FS_MAX_PARAMS];

static int parse_value(int type, const char *word, size_t *used, fs_value *out)
{
    char *b = val_text + *used;
    if (fst_parse_value(type, word, b, (int)(sizeof val_text - *used), out))
        return -1;
    if (out->type == FS_CSTR || out->type == FS_JSONTEXT)
        *used += strlen(b) + 1;
    return 0;
}

/* "NAME VALUE" lines: those that still fit the image (all at once, else one by one) */
static void apply_params(fsdev *d, char *text)
{
    size_t used = 0;
    int ids[FS_MAX_PARAMS], n = 0, why, k;
    fs_value vals[FS_MAX_PARAMS];
    char *line = text;
    while (line && *line && n < FS_MAX_PARAMS) {
        char *nl = strchr(line, '\n'), *w[3];
        int p;
        if (nl)
            *nl = 0;
        if (fst_split_words(line, w, 3) == 2 && (p = fs_param_id(&d->vm, w[0])) >= 0 &&
            parse_value(fs_param_type(&d->vm, p), w[1], &used, &vals[n]) == 0)
            ids[n++] = p;
        line = nl ? nl + 1 : NULL;
    }
    if (n && fs_set_params(&d->vm, ids, vals, n, &why) != FS_OK)
        for (k = 0; k < n; k++)
            fs_set_params(&d->vm, &ids[k], &vals[k], 1, &why);
}

/* ---- images ---------------------------------------------------------------------------------- */
static int load_image(fsdev *d, const uint8_t *img, size_t len)
{
    int rc;
    if (!img)
        return FS_ERR_NOTLOADED;
    rc = fs_load(&d->vm, img, len);
    if (rc != FS_OK) {
        d->loaded = 0;
        return rc;
    }
    if (d->port->bind)
        d->port->bind(&d->vm, d->port->user);
    set_sinks(d);
    d->loaded = 1;
    return FS_OK;
}

static const uint8_t *slot_bytes(fsdev *d, int slot, size_t len)
{
    if (slot < 0)
        return d->fallback;
    return d->port->slot_image ? d->port->slot_image(slot, len, d->port->user) : NULL;
}

int fsdev_init(fsdev *d, const fsdev_port *port, const uint8_t *fallback, size_t fallback_len)
{
    int32_t slot = -1;
    uint32_t len = 0;
    char params[1024];
    long n;
    memset(d, 0, sizeof *d);
    d->port = port;
    d->fallback = fallback;
    d->fallback_len = fallback_len;
    d->stage_slot = -1;
    d->slot = -1;
    if (port->kv_get && port->kv_get("slot", &slot, sizeof slot, port->user) == (long)sizeof slot &&
        port->kv_get("len", &len, sizeof len, port->user) == (long)sizeof len && (slot == 0 || slot == 1) &&
        load_image(d, slot_bytes(d, slot, len), len) == FS_OK) {
        d->slot = slot;
        d->len = len;
    } else if (fallback && load_image(d, fallback, fallback_len) == FS_OK) {
        d->slot = -1;
        d->len = fallback_len;
    } else {
        return -1;
    }
    if (port->kv_get && (n = port->kv_get("params", params, sizeof params - 1, port->user)) > 0) {
        params[n] = 0;
        apply_params(d, params);
    }
    if (port->kv_get && port->kv_get("observe", params, 1, port->user) == 1 && params[0] == '1') {
        d->observing = 1;                       /* a viewer keeps following across reboots and sleep */
        if (obs_buffer(d) != 0)
            outf(d, "#FN observe-off nomem %d\n", FSDEV_FRAME_MAX);
        set_sinks(d);
    }
    return 0;
}

const char *fsdev_start(fsdev *d, const uint8_t *snapshot, size_t n)
{
    const char *how = "boot";
    if (!d->loaded)
        return "no image";
    if (d->running)
        return "running";
    if (snapshot && n && fs_restore(&d->vm, snapshot, n) == FS_OK)
        how = "restored";
    else {
        if (d->port->booting)
            d->port->booting(d->port->user);
        fs_reset(&d->vm);
        fs_start(&d->vm);
    }
    d->running = 1;
    fsdev_run(d);
    return how;
}

void fsdev_run(fsdev *d)
{
    if (d->loaded && d->running)
        while (fs_run(&d->vm, 100000) == 100000)
            ;
}

int fsdev_post(fsdev *d, const char *event, const fs_value *args, int n)
{
    int ev;
    if (!d->loaded || !d->running || (ev = fs_event_id(&d->vm, event)) < 0)
        return -1;
    if (fs_post(&d->vm, ev, args, n) != FS_OK)
        return -1;
    fsdev_run(d);
    return 0;
}

/* fs_tick() fires a timer at most once per call: cut the time at each due timer, so a periodic
 * timer fires once per period however late the host is (at most 1000 cuts a call). */
void fsdev_tick(fsdev *d, int32_t ms)
{
    int cuts = 0;
    if (!d->loaded || !d->running)
        return;
    while (ms > 0) {
        int32_t step = ms;
        int i;
        if (cuts++ < 1000)
            for (i = 0; i < d->vm.n_timers; i++)
                if (d->vm.timers[i].active && d->vm.timers[i].remaining > 0 && d->vm.timers[i].remaining < step)
                    step = (int32_t)d->vm.timers[i].remaining;
        fs_tick(&d->vm, step);
        fsdev_run(d);
        ms -= step;
    }
}

/* ---- requests ---------------------------------------------------------------------------------- */
#define ERR(...) do { out(d, "#FR err "); outf(d, __VA_ARGS__); out(d, "\n"); return; } while (0)

static void req_status(fsdev *d)
{
    int i, n;
    char line[96];
    outf(d, "#FR = run %s\n", !d->loaded ? "none" : d->running ? "running" : "stopped");
    outf(d, "#FR = board %s\n", d->port->board ? d->port->board : "-");
    outf(d, "#FR = limit mem_bytes %lu\n", (unsigned long)FS_MEM_BYTES);
    if (!d->loaded) {
        out(d, "#FR ok\n");
        return;
    }
    outf(d, "#FR = image %08lx %s %s\n", (unsigned long)fs_image_hash(&d->vm),
         fs_program_name(&d->vm) ? fs_program_name(&d->vm) : "-", d->slot < 0 ? "built-in" : d->slot ? "B" : "A");
    outf(d, "#FR = state %s\n", state_name(d));
    n = fs_param_count(&d->vm);
    for (i = 0; i < n; i++) {
        snprintf(line, sizeof line, "#FR = param %s ", fs_param_name(&d->vm, i));
        out_value_line(d, line, fs_param(&d->vm, i));
    }
    n = fs_global_count(&d->vm);
    for (i = 0; i < n; i++) {
        snprintf(line, sizeof line, "#FR = global %d ", i);
        out_value_line(d, line, fs_global(&d->vm, i));
    }
    for (i = 0; i < d->n_faults; i++)
        outf(d, "#FR = fault %d %d %s\n", d->faults[i].code, d->faults[i].pc,
             d->faults[i].state >= 0 ? fs_state_name(&d->vm, d->faults[i].state) : "-");
    outf(d, "#FR = stat strings %d\n#FR = stat mem_bytes_used %ld\n",
         fs_strings_in_use(&d->vm), fs_str_bytes_used(&d->vm));
    outf(d, "#FR = stat faults %lu\n#FR ok\n", (unsigned long)d->vm.faults);
}

static void req_params(fsdev *d, char **w, int n)
{
    size_t used = 0;
    int ids[FS_MAX_PARAMS], m = 0, k, why = 0, rc;
    fs_value vals[FS_MAX_PARAMS];
    if (n < 3 || n % 2 == 0 || (n - 1) / 2 > FS_MAX_PARAMS)
        ERR("arg params NAME VALUE ...");
    for (k = 1; k + 1 < n; k += 2) {
        int p = fs_param_id(&d->vm, w[k]);
        if (p < 0)
            ERR("arg no parameter %s", w[k]);
        if (parse_value(fs_param_type(&d->vm, p), w[k + 1], &used, &vals[m]))
            ERR("arg %s: not a value of its type: %s", w[k], w[k + 1]);
        ids[m++] = p;
    }
    rc = fs_set_params(&d->vm, ids, vals, m, &why);
    if (rc == FS_ERR_RANGE)
        ERR("range %s", fs_param_name(&d->vm, why));
    if (rc == FS_ERR_RULE) {
        char q[200];
        const char *msg = fs_rule_message(&d->vm, why);
        fst_quote(msg ? msg : "", msg ? strlen(msg) : 0, q, (int)sizeof q);
        ERR("rule %s", q);
    }
    if (rc != FS_OK)
        ERR("%s rejected", rc == FS_ERR_BUSY ? "busy" : rc == FS_ERR_FAULT ? "fault" : rc == FS_ERR_MEM ? "mem" : "arg");
    save_params(d);
    fsdev_run(d);
    out(d, "#FR ok\n");
}

static void req_deploy(fsdev *d, char **w, int n)
{
    if (!strcmp(w[0], "deploy-begin")) {
        long size;
        int slot = d->slot == 0 ? 1 : 0;
        if (n != 2 || (size = strtol(w[1], NULL, 10)) <= 0)
            ERR("arg deploy-begin SIZE");
        if (!d->port->slot_begin || d->port->slot_begin(slot, (size_t)size, d->port->user))
            ERR("flash no room for %ld bytes in slot %c", size, slot ? 'B' : 'A');
        d->stage_slot = slot;
        d->stage_size = (size_t)size;
        d->stage_done = 0;
        outf(d, "#FR ok %c %d\n", slot ? 'B' : 'A', FSDEV_CHUNK);
    } else if (!strcmp(w[0], "deploy-data")) {
        static uint8_t buf[FSDEV_CHUNK];
        long off, len;
        if (d->stage_slot < 0)
            ERR("arg no deploy in progress (deploy-begin first)");
        if (n != 3 || (off = strtol(w[1], NULL, 10)) != (long)d->stage_done)
            ERR("arg deploy-data %lu HEX expected", (unsigned long)d->stage_done);
        if ((len = fst_unhex(w[2], buf, sizeof buf)) < 0 || d->stage_done + (size_t)len > d->stage_size)
            ERR("arg bad or too much data");
        if (d->port->slot_write(d->stage_slot, d->stage_done, buf, (size_t)len, d->port->user))
            ERR("flash write failed");
        d->stage_done += (size_t)len;
        outf(d, "#FR ok %lu\n", (unsigned long)d->stage_done);
    } else {                                    /* deploy-end HASH */
        const uint8_t *img;
        unsigned long want;
        int rc, was_running = d->running;
        const char *missing;
        char old_params[1024];
        uint8_t *snap = NULL;
        int snap_len = 0;
        if (d->stage_slot < 0 || d->stage_done != d->stage_size)
            ERR("arg the image is incomplete (%lu of %lu bytes)", (unsigned long)d->stage_done,
                (unsigned long)d->stage_size);
        if (n != 2)
            ERR("arg deploy-end HASH");
        want = strtoul(w[1], NULL, 16);
        img = d->port->slot_image(d->stage_slot, d->stage_size, d->port->user);
        old_params[0] = 0;
        if (d->loaded)
            params_text(d, old_params, sizeof old_params);
        /* the running program's snapshot: if the new image is refused, it carries on as it was */
        if (d->loaded && was_running && (snap_len = fs_snapshot(&d->vm, NULL, 0)) > 0 &&
            (snap = malloc((size_t)snap_len)) != NULL &&
            fs_snapshot(&d->vm, snap, (size_t)snap_len) != snap_len) {
            free(snap);
            snap = NULL;
        }
        d->running = 0;
        rc = load_image(d, img, d->stage_size);
        missing = rc == FS_OK ? fs_unbound(&d->vm) : NULL;
        if (rc != FS_OK || missing || fs_image_hash(&d->vm) != want) {
            /* keep the old program */
            char why[96];
            if (rc != FS_OK)
                snprintf(why, sizeof why, "image rejected by the loader (%d)", rc);
            else if (missing)
                snprintf(why, sizeof why, "unbound the board has no extern %s", missing);
            else
                snprintf(why, sizeof why, "hash the image arrived damaged");
            d->stage_slot = -1;
            if (load_image(d, slot_bytes(d, d->slot, d->len), d->len) == FS_OK) {
                apply_params(d, old_params);
                if (was_running)
                    fsdev_start(d, snap, snap ? (size_t)snap_len : 0);
            }
            free(snap);
            ERR("%s", why);
        }
        free(snap);
        d->slot = d->stage_slot;
        d->len = d->stage_size;
        d->stage_slot = -1;
        if (d->port->kv_set) {
            int32_t s = d->slot;
            uint32_t l = (uint32_t)d->len;
            d->port->kv_set("slot", &s, sizeof s, d->port->user);
            d->port->kv_set("len", &l, sizeof l, d->port->user);
        }
        apply_params(d, old_params);
        save_params(d);
        fsdev_start(d, NULL, 0);
        outf(d, "#FR ok %08lx\n", (unsigned long)fs_image_hash(&d->vm));
    }
}

/* ---- the network: name and token ---------------------------------------------------------- */
void fsdev_name(fsdev *d, char *out, size_t cap)
{
    long n = d->port->kv_get ? d->port->kv_get("name", out, cap - 1, d->port->user) : -1;
    if (n > 0)
        out[n] = 0;
    else
        snprintf(out, cap, "%s", d->port->default_name ? d->port->default_name : "flowscript");
}

static long get_token(fsdev *d, char *out, size_t cap)
{
    long n = d->port->kv_get ? d->port->kv_get("token", out, cap - 1, d->port->user) : -1;
    if (n < FSDEV_TOKEN_MIN)
        n = 0;
    out[n] = 0;
    return n;
}

int fsdev_has_token(fsdev *d)
{
    char t[FSDEV_TOKEN_MAX + 1];
    return get_token(d, t, sizeof t) > 0;
}

/* letters, digits, '-' and '_' (and for a name: lower case, digits and '-') */
static int plain(const char *s, size_t lo, size_t hi, int name)
{
    size_t n = strlen(s), i;
    if (n < lo || n > hi)
        return 0;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
              (!name && ((c >= 'A' && c <= 'Z') || c == '_'))))
            return 0;
    }
    return !name || (s[0] != '-' && s[n - 1] != '-');
}

static void req_name(fsdev *d, char **w, int n)
{
    char name[FSDEV_NAME_MAX + 1];
    if (n == 2) {
        if (d->remote)
            ERR("denied the name is changed on the console");
        if (!plain(w[1], 1, FSDEV_NAME_MAX, 1))
            ERR("arg a name is 1..%d of a-z, 0-9 and '-'", FSDEV_NAME_MAX);
        if (!d->port->kv_set || d->port->kv_set("name", w[1], strlen(w[1]), d->port->user))
            ERR("flash the name was not kept");
        if (d->port->net_changed)
            d->port->net_changed(d->port->user);
    } else if (n != 1) {
        ERR("arg name [NEW]");
    }
    fsdev_name(d, name, sizeof name);
    outf(d, "#FR ok %s\n", name);
}

static void req_token(fsdev *d, char **w, int n)
{
    char t[FSDEV_TOKEN_MAX + 1];
    if (n == 1) {
        outf(d, "#FR ok %s\n", get_token(d, t, sizeof t) ? "set" : "none");
        return;
    }
    if (d->remote)
        ERR("denied the token is changed on the console");
    if (n == 3 && !strcmp(w[1], "set")) {
        if (!plain(w[2], FSDEV_TOKEN_MIN, FSDEV_TOKEN_MAX, 0))
            ERR("arg a token is %d..%d of A-Z, a-z, 0-9, '-' and '_'", FSDEV_TOKEN_MIN, FSDEV_TOKEN_MAX);
        if (!d->port->kv_set || d->port->kv_set("token", w[2], strlen(w[2]), d->port->user))
            ERR("flash the token was not kept");
    } else if (n == 2 && !strcmp(w[1], "clear")) {
        if (d->port->kv_set)
            d->port->kv_set("token", "", 0, d->port->user);
    } else {
        ERR("arg token [set TOKEN | clear]");
    }
    if (d->port->net_changed)
        d->port->net_changed(d->port->user);
    out(d, "#FR ok\n");
}

/* ---- secrets: "NAME VALUE\n" lines under the key "secrets" ------------------------------------- */
#define SECRETS_CAP (FSDEV_SECRETS * (FSDEV_SECRET_NAME_MAX + FSDEV_SECRET_MAX + 2) + 1)

static char *secrets_load(fsdev *d)
{
    char *s = malloc(SECRETS_CAP);
    long n;
    if (!s)
        return NULL;
    n = d->port->kv_get ? d->port->kv_get("secrets", s, SECRETS_CAP - 1, d->port->user) : -1;
    s[n > 0 ? n : 0] = 0;
    return s;
}

/* the line of name in s, or NULL */
static char *secret_line(char *s, const char *name)
{
    size_t k = strlen(name);
    while (*s) {
        if (!strncmp(s, name, k) && s[k] == ' ')
            return s;
        s = strchr(s, '\n');
        if (!s)
            break;
        s++;
    }
    return NULL;
}

long fsdev_secret(fsdev *d, const char *name, char *out, size_t cap)
{
    char *s = secrets_load(d), *l, *v;
    long n = -1;
    if (!s)
        return -1;
    if ((l = secret_line(s, name)) != NULL) {
        v = l + strlen(name) + 1;
        n = (long)(strchr(v, '\n') - v);
        if ((size_t)n < cap) {
            memcpy(out, v, (size_t)n);
            out[n] = 0;
        } else {
            n = -1;
        }
    }
    memset(s, 0, SECRETS_CAP);
    free(s);
    return n;
}

static int secret_name_ok(const char *s)
{
    size_t n = strlen(s), i;
    if (n < 1 || n > FSDEV_SECRET_NAME_MAX)
        return 0;
    for (i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
              (s[i] >= '0' && s[i] <= '9') || s[i] == '_'))
            return 0;
    return 1;
}

static void req_secret(fsdev *d, char **w, int n)
{
    char *s, *l;
    int count = 0, kept;
    if (n != 1 && d->remote)
        ERR("denied secrets are changed on the console");
    if (!(s = secrets_load(d)))
        ERR("mem no memory");
    if (n == 1) {                       /* the names, never the values */
        for (l = s; *l; l = strchr(l, '\n') + 1, count++)
            outf(d, "#FR = secret %.*s\n", (int)(strchr(l, ' ') - l), l);
        free(s);
        outf(d, "#FR ok %d\n", count);
        return;
    }
    if (!((n == 4 && !strcmp(w[1], "set")) || (n == 3 && !strcmp(w[1], "clear"))) || !secret_name_ok(w[2])) {
        free(s);
        ERR("arg secret [set NAME VALUE | clear NAME]: a NAME is 1..%d of A-Z, a-z, 0-9 and '_'",
            FSDEV_SECRET_NAME_MAX);
    }
    if (n == 4) {
        size_t len = strlen(w[3]), i;
        for (i = 0; i < len && w[3][i] > ' ' && w[3][i] < 127; i++)
            ;
        if (len < 1 || len > FSDEV_SECRET_MAX || i < len) {
            free(s);
            ERR("arg a secret is 1..%d printable characters without spaces", FSDEV_SECRET_MAX);
        }
    }
    if ((l = secret_line(s, w[2])) != NULL)     /* the old value goes */
        memmove(l, strchr(l, '\n') + 1, strlen(strchr(l, '\n') + 1) + 1);
    for (l = s; *l; l = strchr(l, '\n') + 1)
        count++;
    if (n == 4) {
        if (count >= FSDEV_SECRETS) {
            free(s);
            ERR("full a device keeps %d secrets", FSDEV_SECRETS);
        }
        l = s + strlen(s);
        snprintf(l, SECRETS_CAP - (size_t)(l - s), "%s %s\n", w[2], w[3]);
    }
    kept = d->port->kv_set && d->port->kv_set("secrets", s, strlen(s), d->port->user) == 0;
    memset(s, 0, SECRETS_CAP);
    free(s);
    if (!kept)
        ERR("flash the secrets were not kept");
    out(d, "#FR ok\n");
}

static void request(fsdev *d, char **w, int n);

int fsdev_remote_line(fsdev *d, char *line, int *authed)
{
    char *p = strstr(line, "#FC ");
    int rc;
    if (!p)
        return 0;
    if (!*authed) {
        char t[FSDEV_TOKEN_MAX + 1], given[FSDEV_TOKEN_MAX + 2];
        long n = get_token(d, t, sizeof t);
        size_t i, len;
        unsigned diff;
        if (sscanf(p + 4, "auth %65s", given) != 1) {
            out(d, "#FR err auth give the token first (#FC auth TOKEN)\n");
            return -1;
        }
        len = strlen(given);
        diff = n == 0 || len != (size_t)n;
        for (i = 0; i < len && i < (size_t)n; i++)      /* (the same time for every wrong token) */
            diff |= (unsigned)(t[i] ^ given[i]);
        if (diff) {
            out(d, "#FR err auth wrong token\n");
            return -1;
        }
        *authed = 1;
        out(d, "#FR ok\n");
        return 1;
    }
    d->remote = 1;
    rc = fsdev_line(d, line);
    d->remote = 0;
    return rc;
}

int fsdev_line(fsdev *d, char *line)
{
    char *w[2 * FS_MAX_PARAMS + 2], *p = strstr(line, "#FC ");
    int n;
    size_t len;
    if (!p)
        return 0;
    p += 4;
    len = strlen(p);
    while (len && (p[len - 1] == '\r' || p[len - 1] == '\n'))
        p[--len] = 0;
    n = fst_split_words(p, w, (int)(sizeof w / sizeof w[0]));
    if (n < 0)
        out(d, "#FR err arg too many words\n");
    else if (n > 0)
        request(d, w, n);
    return 1;
}

static void request(fsdev *d, char **w, int n)
{
    if (!strcmp(w[0], "hello")) {
        char name[FSDEV_NAME_MAX + 1];
        fsdev_name(d, name, sizeof name);
        outf(d, "#FR ok fsdev %d %s %s %s\n", FSDEV_PROTOCOL, d->port->board ? d->port->board : "-",
             d->loaded ? "loaded" : "empty", name);
    } else if (!strcmp(w[0], "name")) {
        req_name(d, w, n);
    } else if (!strcmp(w[0], "token")) {
        req_token(d, w, n);
    } else if (!strcmp(w[0], "secret")) {
        req_secret(d, w, n);
    } else if (!strcmp(w[0], "auth")) {
        out(d, "#FR ok\n");                    /* (the console needs none) */
    } else if (!strcmp(w[0], "status") && n == 1) {
        req_status(d);
    } else if (!strncmp(w[0], "deploy-", 7)) {
        req_deploy(d, w, n);
    } else if (!d->loaded) {
        out(d, "#FR err image no program on the device (deploy one)\n");
    } else if (!strcmp(w[0], "params")) {
        req_params(d, w, n);
    } else if (!strcmp(w[0], "start") && n == 1) {
        outf(d, "#FR ok %s\n", fsdev_start(d, NULL, 0));
    } else if (!strcmp(w[0], "stop") && n == 1) {
        d->running = 0;
        out(d, "#FR ok\n");
    } else if (!strcmp(w[0], "reset") && n == 1) {
        d->running = 0;
        outf(d, "#FR ok %s\n", fsdev_start(d, NULL, 0));
    } else if (!strcmp(w[0], "post") && n >= 2) {
        size_t used = 0;
        fs_value args[FS_MAX_EVENT_ARGS];
        int ev = fs_event_id(&d->vm, w[1]), k;
        if (ev < 4)
            ERR("arg no event %s", w[1]);
        if (n - 2 > fs_event_argc(&d->vm, ev))
            ERR("arg event %s takes %d argument(s)", w[1], fs_event_argc(&d->vm, ev));
        for (k = 0; k < n - 2; k++)
            if (parse_value(fs_event_arg_type(&d->vm, ev, k), w[2 + k], &used, &args[k]))
                ERR("arg argument %d: not a value of its type: %s", k + 1, w[2 + k]);
        if (!d->running)
            ERR("stopped the program is stopped");
        k = fs_post(&d->vm, ev, args, n - 2);
        if (k == FS_ERR_ARG)
            ERR("arg an argument has the wrong type");
        if (k != FS_OK)                     /* the fault (7 queue full, 11-14) is reported */
            ERR("full the event was not queued (see the fault)");
        fsdev_run(d);
        out(d, "#FR ok\n");
    } else if (!strcmp(w[0], "observe") && n == 2 && (!strcmp(w[1], "on") || !strcmp(w[1], "off"))) {
#if FS_HAS_RECORD
        d->observing = w[1][1] == 'n';
        if (obs_buffer(d) != 0) {
            set_sinks(d);
            ERR("mem no memory for observation frames (%d bytes)", FSDEV_FRAME_MAX);
        }
        set_sinks(d);
        if (d->port->kv_set)
            d->port->kv_set("observe", d->observing ? "1" : "0", 1, d->port->user);
        out(d, "#FR ok\n");
        if (d->observing && d->running)
            fs_record_keyframe(&d->vm);
#else
        ERR("feature this build has no observation (FS_NO_RECORD)");
#endif
    } else {
        ERR("arg unknown request %s (or wrong arguments)", w[0]);
    }
}

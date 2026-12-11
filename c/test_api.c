/*
 * API-level tests for paths the scenario runner cannot reach:
 *   test_api program.fsb      (compiled from tests/programs/api.fs)
 * - host fs_post / fs_tick into a full queue -> fault 7 at pc -1
 * - fs_post from inside an extern -> fault 7 at the XCALL pc
 * - unbound extern -> fault 8, fs_unbound()
 * - fs_post with an unknown event, zero-filled args
 * - fs_load rejects every truncation of the image and bad magic/version
 * - typed values: fs_post with C strings and int -> float, wrong types, a string
 *   too long (FS_ERR_MEM + fault 12), an extern returning the wrong type (fault 10),
 *   strings moved by the collector (also under an extern's result pointing into them),
 *   fs_format / fs_parse_float / fs_parse_time, the clock
 * - snapshots: fs_snapshot busy / too small / round trip, fs_restore errors
 * - recording: frames arrive in pieces with end = 1 last, lengths are right
 * - parameters (test_api api.fsb params.fsb, from tests/api/params.fs): the accessors,
 *   fs_set_params and each way it rejects a change, reset keeping the values, the check
 *   routine's guard against instructions that would change the program
 * - json (test_api api.fsb params.fsb json.fsb, from tests/api/json.fs): a json global
 *   through fs_global / fs_format (also cut short), its text in an extern, faults 11 and
 *   13 that leave the VM running, snapshot and restore, an image claiming format 6
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flowscript.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int last_fault = -1, last_fault_pc = -2, n_faults, n_calls;
static int32_t last_args[8];

static void on_fault(fs_vm *vm, int code, int pc, void *user)
{
    (void)vm; (void)user;
    last_fault = code;
    last_fault_pc = pc;
    n_faults++;
}

static fs_value x_record(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    int i;
    (void)vm; (void)user;
    n_calls++;
    for (i = 0; i < argc && i < 8; i++)
        last_args[i] = args[i].as.i;
    return fs_int(0);
}

static char echoed[128];
static fs_value x_echo(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    uint16_t n = 0;
    const char *s = fs_str(vm, args[0], &n);
    (void)argc; (void)user;
    snprintf(echoed, sizeof(echoed), "%s?", s ? s : "(null)");
    return fs_cstr(echoed);              /* copied into string memory by the VM */
}

/* returns the VM's own text: a pointer into string memory */
static fs_value x_same(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    (void)argc; (void)user;
    return fs_cstr(fs_str(vm, args[0], NULL));
}

static fs_value x_wrong(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    (void)vm; (void)args; (void)argc; (void)user;
    return fs_cstr("not a float");
}

/* recording sink: frames may come in pieces; check each frame's length prefix */
static uint8_t rec_buf[4096];
static int rec_len, rec_frames, rec_bad, rec_frame_start;
static char rec_text[2 * sizeof(rec_buf) + 1024];
static int rec_text_len;

/* the text transport decoded: every line "#FS:<hex>", their bytes = the binary recording */
static int text_matches_binary(void)
{
    int i = 0, o = 0, lines = 0;
    while (i < rec_text_len) {
        if (strncmp(rec_text + i, "#FS:", 4) != 0)
            return 0;
        for (i += 4; rec_text[i] != '\n'; i += 2) {
            unsigned v;
            if (i + 1 >= rec_text_len || sscanf(rec_text + i, "%2x", &v) != 1 || o >= rec_len || rec_buf[o++] != v)
                return 0;
        }
        i++;
        lines++;
    }
    return o == rec_len && lines == rec_frames;
}
static void x_record_sink(fs_vm *vm, const uint8_t *data, int len, int end, void *user)
{
    (void)vm; (void)user;
    if (rec_len + len > (int)sizeof(rec_buf)) {
        rec_bad++;
        return;
    }
    memcpy(rec_buf + rec_len, data, (size_t)len);
    rec_len += len;
    {                                   /* the same pieces as text lines (SPEC 10.4) */
        static int in_frame;
        char line[FS_RECORD_TEXT_MAX];
        int n = fs_record_text(data, len, end, &in_frame, line);
        if (n > 2 * len + 5 || (int)strlen(line) != n || rec_text_len + n >= (int)sizeof(rec_text))
            rec_bad++;
        else {
            memcpy(rec_text + rec_text_len, line, (size_t)n + 1);
            rec_text_len += n;
        }
    }
    if (end) {                          /* the whole frame is in: varint length + that many bytes */
        int pos = rec_frame_start, shift = 0;
        unsigned n = 0;
        while (pos < rec_len) {
            unsigned b = rec_buf[pos++];
            n |= (b & 0x7Fu) << shift;
            shift += 7;
            if (!(b & 0x80u))
                break;
        }
        if ((int)(pos + n) != rec_len)
            rec_bad++;
        rec_frames++;
        rec_frame_start = rec_len;
    }
}

static int64_t x_clock(fs_vm *vm, void *user)
{
    (void)vm; (void)user;
    return 1793534400000LL;              /* 2026-11-01T12:00:00Z */
}

/* posts until the queue is full while a handler is running */
static int t_calls, t_last_timer = -1, t_last_start = -1, t_last_periodic = -1;
static int32_t t_last_ms = -1;
static void on_timer(fs_vm *vm, int timer, int start, int32_t ms, int periodic, void *user)
{
    (void)vm; (void)user;
    t_calls++;
    t_last_timer = timer;
    t_last_start = start;
    t_last_ms = ms;
    t_last_periodic = periodic;
}

static fs_value x_flood(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    int i, ev = fs_event_id(vm, "noop");
    (void)args; (void)argc; (void)user;
    for (i = 0; i < FS_QUEUE_SIZE + 1; i++)
        fs_post(vm, ev, NULL, 0);
    return fs_int(0);
}

/* A text that can never fit in string memory: fault 12 */
static const char *too_long(void)
{
    static char t[FS_MEM_BYTES + 1];
    memset(t, 'x', FS_MEM_BYTES);
    t[FS_MEM_BYTES] = 0;
    return t;
}

static int global_index(fs_vm *vm, const char *name)
{
    /* the test program's globals in declaration order: g, last, lastx */
    (void)vm;
    return strcmp(name, "g") == 0 ? 0 : strcmp(name, "last") == 0 ? 1 : 2;
}

static fs_vm pvm;
static int poke_result = 99;

static fs_value x_poke(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    int p = fs_param_id(vm, "lo"), why = 0;
    fs_value v = fs_int(2);
    (void)args; (void)argc; (void)user;
    poke_result = fs_set_params(vm, &p, &v, 1, &why);     /* a handler is running */
    return fs_int(0);
}

static void test_params(const char *path)
{
    static uint8_t img[65536], bad[65536];
    FILE *f = fopen(path, "rb");
    size_t len, cut;
    int ids[2], why, lo, gain, tag, at, d, faults;
    fs_value v[2], rlo, rhi;
    uint16_t n;
    if (!f) {
        failures++;
        printf("FAIL: cannot open %s\n", path);
        return;
    }
    len = fread(img, 1, sizeof(img), f);
    fclose(f);
    for (cut = 0; cut < len; cut++) {
        memcpy(bad, img, cut);
        CHECK(fs_load(&pvm, bad, cut) != FS_OK);
    }
    fs_set_callbacks(&pvm, NULL, on_fault, NULL);
    CHECK(fs_load(&pvm, img, len) == FS_OK);
    fs_bind(&pvm, "poke", x_poke);
    lo = fs_param_id(&pvm, "lo");
    gain = fs_param_id(&pvm, "gain");
    tag = fs_param_id(&pvm, "tag");
    at = fs_param_id(&pvm, "at");
    d = fs_param_id(&pvm, "d");

    /* accessors */
    CHECK(fs_param_count(&pvm) == 5 && fs_rule_count(&pvm) == 2);
    CHECK(lo == 0 && gain == 1 && tag == 2 && at == 3 && d == 4 && fs_param_id(&pvm, "nope") == -1);
    CHECK(strcmp(fs_param_name(&pvm, gain), "gain") == 0 && fs_param_name(&pvm, 5) == NULL);
    CHECK(fs_param_help(&pvm, lo) && strcmp(fs_param_help(&pvm, lo), "the lowest level") == 0);
    CHECK(fs_param_help(&pvm, gain) == NULL);
    CHECK(fs_param_type(&pvm, lo) == FS_INT && fs_param_type(&pvm, gain) == FS_FLOAT &&
          fs_param_type(&pvm, tag) == FS_STR && fs_param_type(&pvm, at) == FS_TIME && fs_param_type(&pvm, 9) == -1);
    CHECK(fs_param_range(&pvm, lo, &rlo, &rhi) == 1 && rlo.as.i == 0 && rhi.as.i == 10);
    CHECK(fs_param_range(&pvm, gain, &rlo, &rhi) == 0);
    CHECK(fs_param_default(&pvm, gain).as.f == 0.5 && fs_param(&pvm, lo).as.i == 1);
    CHECK(fs_param_default(&pvm, at).as.t == 1767225600000LL);
    CHECK(strcmp(fs_str(&pvm, fs_param(&pvm, tag), &n), "t") == 0);
    CHECK(strcmp(fs_rule_message(&pvm, 0), "lo must stay below 10") == 0 && fs_rule_message(&pvm, 2) == NULL);

    /* before the start: accepted, nothing queued */
    ids[0] = gain;
    v[0] = fs_int(2);                                   /* an int for a float */
    CHECK(fs_set_params(&pvm, ids, v, 1, &why) == FS_OK);
    CHECK(fs_param(&pvm, gain).type == FS_FLOAT && fs_param(&pvm, gain).as.f == 2.0);
    CHECK(pvm.q_count == 0);
    fs_start(&pvm);
    fs_run(&pvm, 100000);

    /* a change queues 'params' */
    ids[0] = lo;
    v[0] = fs_int(5);
    ids[1] = tag;
    v[1] = fs_cstr("runtime text");
    CHECK(fs_set_params(&pvm, ids, v, 2, NULL) == FS_OK);
    CHECK(pvm.q_count == 1);
    fs_run(&pvm, 100000);
    CHECK(fs_global(&pvm, 5).as.i == 1);                /* changes */
    CHECK(strcmp(fs_str(&pvm, fs_param(&pvm, tag), &n), "runtime text") == 0);

    /* rejections change nothing and report no fault */
    faults = n_faults;
    ids[0] = lo;
    v[0] = fs_int(11);
    CHECK(fs_set_params(&pvm, ids, v, 1, &why) == FS_ERR_RANGE && why == lo);
    v[0] = fs_int(10);
    CHECK(fs_set_params(&pvm, ids, v, 1, &why) == FS_ERR_RULE && why == 0);
    ids[0] = d;
    v[0] = fs_int(0);
    CHECK(fs_set_params(&pvm, ids, v, 1, &why) == FS_ERR_FAULT && why == FS_FAULT_DIV_ZERO);
    ids[0] = lo;
    v[0] = fs_int(3);
    ids[1] = 7;
    v[1] = fs_int(0);
    CHECK(fs_set_params(&pvm, ids, v, 2, &why) == FS_ERR_ARG && why == 1);
    ids[1] = tag;
    v[1] = fs_int(1);                                   /* an int for a str */
    CHECK(fs_set_params(&pvm, ids, v, 2, &why) == FS_ERR_ARG && why == 1);
    v[1] = fs_cstr(too_long());                         /* more than all of string memory */
    CHECK(fs_set_params(&pvm, ids, v, 2, &why) == FS_ERR_MEM && why == FS_FAULT_STR_LONG);
    CHECK(fs_param(&pvm, lo).as.i == 5 && strcmp(fs_str(&pvm, fs_param(&pvm, tag), &n), "runtime text") == 0);
    CHECK(n_faults == faults && pvm.q_count == 0);
    CHECK(fs_set_params(NULL, ids, v, 1, &why) == FS_ERR_ARG);
    CHECK(fs_set_params(&pvm, NULL, v, 1, &why) == FS_ERR_ARG);
    CHECK(fs_set_params(&pvm, NULL, NULL, 0, &why) == FS_OK);   /* an empty change */
    fs_run(&pvm, 100000);

    /* busy: from inside a handler */
    fs_post(&pvm, fs_event_id(&pvm, "go"), NULL, 0);
    fs_run(&pvm, 100000);
    CHECK(poke_result == FS_ERR_BUSY && fs_param(&pvm, lo).as.i == 5);

    /* reset keeps the values (and the run-time string) */
    fs_reset(&pvm);
    CHECK(fs_param(&pvm, lo).as.i == 5 && strcmp(fs_str(&pvm, fs_param(&pvm, tag), &n), "runtime text") == 0);
    CHECK(fs_strings_in_use(&pvm) == 1 && fs_global(&pvm, 5).as.i == 0);

    /* the check routine only computes: aimed at the handler (an extern call), it faults */
    memcpy(bad, img, len);
    bad[36] = 0;
    bad[37] = 0;                                        /* check routine = code offset 0: 'on go' */
    CHECK(fs_load(&pvm, bad, len) == FS_OK);
    fs_bind(&pvm, "poke", x_poke);
    ids[0] = lo;
    v[0] = fs_int(2);
    poke_result = 99;
    CHECK(fs_set_params(&pvm, ids, v, 1, &why) == FS_ERR_FAULT && why == FS_FAULT_BAD_OPCODE);
    CHECK(poke_result == 99 && fs_param(&pvm, lo).as.i == 1);
}

#if FS_HAS_JSON
static char said[4096];
static fs_value x_say(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    uint16_t n = 0;
    const char *s = fs_str(vm, args[0], &n);
    (void)argc; (void)user;
    snprintf(said, sizeof(said), "%.*s", (int)n, s ? s : "");
    return fs_int(0);
}

static void test_json(const char *path)
{
    static fs_vm jvm;
    static uint8_t img[65536], bad[65536], snap[16384];
    static char buf[8192], before[8192];
    FILE *f = fopen(path, "rb");
    size_t len;
    int set, grow, bump, faults, n;
    fs_value a;
    if (!f) {
        failures++;
        printf("FAIL: cannot open %s\n", path);
        return;
    }
    len = fread(img, 1, sizeof(img), f);
    fclose(f);
    memcpy(bad, img, len);
    bad[4] = 6;                                   /* a json global in a format-6 image */
    CHECK(fs_load(&jvm, bad, len) != FS_OK);
    fs_set_callbacks(&jvm, NULL, on_fault, NULL);
    CHECK(fs_load(&jvm, img, len) == FS_OK);
    fs_bind(&jvm, "say", x_say);
    set = fs_event_id(&jvm, "set");
    grow = fs_event_id(&jvm, "grow");
    bump = fs_event_id(&jvm, "bump");
    fs_start(&jvm);
    fs_run(&jvm, 10000);
    CHECK(fs_global(&jvm, 0).type == FS_JSON);
    n = fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(n == 20 && strcmp(buf, "{\"n\":1,\"tags\":[\"a\"]}") == 0);
    memset(buf, '#', 16);
    CHECK(fs_format(&jvm, fs_global(&jvm, 0), buf, 8) == 20 && strcmp(buf, "{\"n\":1,") == 0);
    CHECK(fs_format(&jvm, fs_global(&jvm, 0), buf, 1) == 20 && buf[0] == 0);

    fs_post(&jvm, bump, NULL, 0);
    fs_run(&jvm, 10000);
    CHECK(strcmp(said, "{\"n\":2,\"tags\":[\"a\"]}") == 0);

    faults = n_faults;                            /* bad text: fault 13, doc unchanged */
    a = fs_cstr("[1, 2");
    fs_post(&jvm, set, &a, 1);
    fs_run(&jvm, 10000);
    CHECK(n_faults == faults + 1 && last_fault == FS_FAULT_VALUE);
    fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"n\":2,\"tags\":[\"a\"]}") == 0);

    a = fs_int(100000);                           /* out of memory part way: fault 11 */
    fs_post(&jvm, grow, &a, 1);
    fs_run(&jvm, 1000000);
    CHECK(n_faults == faults + 2 && last_fault == FS_FAULT_NO_STRINGS);
    fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(strncmp(buf, "{\"n\":2,\"tags\":[\"a\",\"tag 0\",", 27) == 0 && buf[strlen(buf) - 1] == '}');
    CHECK(fs_strings_in_use(&jvm) > 1);

    n = fs_snapshot(&jvm, snap, sizeof(snap));    /* snapshot and restore keep the value */
    CHECK(n > 0);
    strcpy(before, buf);
    a = fs_cstr("{\"other\": [true, null, 2.5]}");
    fs_post(&jvm, set, &a, 1);
    fs_run(&jvm, 10000);
    fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"other\":[true,null,2.5]}") == 0);
    CHECK(fs_restore(&jvm, snap, (size_t)n) == FS_OK);
    fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(strcmp(buf, before) == 0);

    a = fs_cstr("null");                          /* a json global may be null */
    fs_post(&jvm, set, &a, 1);
    fs_run(&jvm, 10000);
    CHECK(fs_global(&jvm, 0).type == FS_NULL);
    fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(strcmp(buf, "null") == 0);
    fs_reset(&jvm);                               /* reset: the initial value again */
    fs_format(&jvm, fs_global(&jvm, 0), buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"n\":1,\"tags\":[\"a\"]}") == 0);
}
#endif

#if FS_HAS_JSON
/* fetch(which): 0 text, 1 bad text, 2 a string, 3 null, 4 the json value look() saw last,
 * 5 deep text, 6 a float */
static fs_value looked;
static char look_text[512];
static fs_value x_fetch(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    (void)vm; (void)argc; (void)user;
    switch (args[0].as.i) {
    case 0: return fs_jsontext("{\"name\": \"pump\", \"on\": true, \"list\": [1, 2.5, null, \"x\"]}");
    case 1: return fs_jsontext("{\"name\" \"pump\"}");
    case 2: return fs_cstr("plain");
    case 3: return fs_null();
    case 4: return looked;
    case 5: return fs_jsontext("[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]");
    default: return fs_float(0.25);
    }
}

/* look(doc): walks doc with the accessors into look_text; returns the kind */
static void walk(fs_vm *vm, fs_value v)
{
    char buf[64];
    size_t at = strlen(look_text);
    int k = fs_json_kind(vm, v), i;
    if (k == FS_JSON_ARRAY || k == FS_JSON_OBJECT) {
        snprintf(look_text + at, sizeof(look_text) - at, k == FS_JSON_ARRAY ? "[" : "{");
        for (i = 0; i < fs_json_len(vm, v); i++) {
            if (k == FS_JSON_OBJECT) {
                uint16_t n = 0;
                const char *key = fs_json_key(vm, v, i, &n);
                at = strlen(look_text);
                snprintf(look_text + at, sizeof(look_text) - at, "%.*s=", (int)n, key);
            }
            walk(vm, fs_json_index(vm, v, i));
            at = strlen(look_text);
            snprintf(look_text + at, sizeof(look_text) - at, ";");
        }
        at = strlen(look_text);
        snprintf(look_text + at, sizeof(look_text) - at, k == FS_JSON_ARRAY ? "]" : "}");
        return;
    }
    fs_format(vm, v, buf, sizeof(buf));
    snprintf(look_text + at, sizeof(look_text) - at, "%d:%s", k, buf);
}

static fs_value x_look(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    (void)argc; (void)user;
    look_text[0] = 0;
    looked = args[0];
    walk(vm, args[0]);
    return fs_int(fs_json_kind(vm, args[0]));
}

static void test_hostjson(const char *path)
{
    static fs_vm hvm;
    static uint8_t img[65536], bad[65536];
    static char buf[512];
    FILE *f = fopen(path, "rb");
    size_t len;
    int go, got, faults;
    fs_value a;
    if (!f) {
        failures++;
        printf("FAIL: cannot open %s\n", path);
        return;
    }
    len = fread(img, 1, sizeof(img), f);
    fclose(f);
    CHECK(img[4] == 8);
    memcpy(bad, img, len);
    bad[4] = 7;                                   /* json in signatures needs format 8 */
    CHECK(fs_load(&hvm, bad, len) == FS_ERR_LIMIT);
    fs_set_callbacks(&hvm, NULL, on_fault, NULL);
    CHECK(fs_load(&hvm, img, len) == FS_OK);
    CHECK(fs_extern_ret(&hvm, fs_extern_id(&hvm, "fetch")) == FS_JSON);
    fs_bind(&hvm, "fetch", x_fetch);
    fs_bind(&hvm, "look", x_look);
    go = fs_event_id(&hvm, "go");
    got = fs_event_id(&hvm, "got");
    CHECK(fs_event_arg_type(&hvm, got, 0) == FS_JSON);
    fs_start(&hvm);
    fs_run(&hvm, 10000);

    a = fs_int(0);                                /* text from the host */
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    CHECK(strcmp(look_text, "{name=3:\"pump\";on=1:true;list=[2:1;2:2.5;0:null;3:\"x\";];}") == 0);
    CHECK(fs_global(&hvm, 1).as.i == FS_JSON_OBJECT);
    CHECK(fs_json_get(&hvm, fs_global(&hvm, 0), "on").type == FS_BOOL);
    CHECK(fs_json_get(&hvm, fs_global(&hvm, 0), "nope").type == FS_NULL);
    CHECK(fs_json_index(&hvm, fs_global(&hvm, 0), 9).type == FS_NULL);
    CHECK(fs_json_key(&hvm, fs_global(&hvm, 0), 3, NULL) == NULL);
    CHECK(fs_json_len(&hvm, fs_int(3)) == 0 && fs_json_kind(&hvm, fs_time(0)) == -1);

    a = fs_int(4);                                /* a value the VM gave back: copied */
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    fs_format(&hvm, fs_global(&hvm, 0), buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"name\":\"pump\",\"on\":true,\"list\":[1,2.5,null,\"x\"]}") == 0);

    faults = n_faults;
    a = fs_int(1);                                /* bad text: fault 13, doc unchanged */
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    CHECK(n_faults == faults + 1 && last_fault == FS_FAULT_VALUE);
    fs_format(&hvm, fs_global(&hvm, 0), buf, sizeof(buf));
    CHECK(strncmp(buf, "{\"name\"", 7) == 0);
    a = fs_int(5);                                /* too deep: fault 14 */
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    CHECK(last_fault == FS_FAULT_JSON_DEPTH);

    a = fs_int(2);                                /* scalars */
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    CHECK(fs_global(&hvm, 0).type == FS_STR && fs_global(&hvm, 1).as.i == FS_JSON_STRING);
    a = fs_int(3);
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    CHECK(fs_global(&hvm, 0).type == FS_NULL && fs_global(&hvm, 1).as.i == FS_JSON_NULL);
    a = fs_int(6);
    fs_post(&hvm, go, &a, 1);
    fs_run(&hvm, 10000);
    CHECK(fs_global(&hvm, 0).type == FS_FLOAT && fs_global(&hvm, 1).as.i == FS_JSON_NUMBER);

    a = fs_jsontext("[1, {\"k\": [true]}]");    /* an event argument as text */
    CHECK(fs_post(&hvm, got, &a, 1) == FS_OK);
    fs_run(&hvm, 10000);
    CHECK(strcmp(look_text, "[2:1;{k=[1:true;];};]") == 0);
    a = fs_jsontext("[1,");
    CHECK(fs_post(&hvm, got, &a, 1) == FS_ERR_MEM);  /* refused (fault 13 reported) */
    CHECK(last_fault == FS_FAULT_VALUE);
    a = fs_time(5);
    CHECK(fs_post(&hvm, got, &a, 1) == FS_ERR_ARG);
    a = fs_int(7);
    CHECK(fs_post(&hvm, got, &a, 1) == FS_OK);
    fs_run(&hvm, 10000);
    CHECK(fs_global(&hvm, 0).type == FS_INT && fs_global(&hvm, 0).as.i == 7);
}
#endif

int main(int argc, char **argv)
{
    static fs_vm vm;
    static uint8_t img[65536], bad[65536];
    FILE *f;
    size_t len, cut;
    int i, ev_noop, ev_rec;
    fs_value a[2];
    a[0] = fs_int(11);
    a[1] = fs_int(22);

    if (argc < 2 || argc > 5 || !(f = fopen(argv[1], "rb"))) {
        fprintf(stderr, "usage: test_api api.fsb [params.fsb [json.fsb [hostjson.fsb]]]\n");
        return 2;
    }
    len = fread(img, 1, sizeof(img), f);
    fclose(f);

    /* every truncation must be rejected (image has no trailing slack) */
    for (cut = 0; cut < len; cut++) {
        memcpy(bad, img, cut);
        CHECK(fs_load(&vm, bad, cut) != FS_OK);
    }
    memcpy(bad, img, len);
    bad[0] = 'X';
    CHECK(fs_load(&vm, bad, len) == FS_ERR_MAGIC);
    memcpy(bad, img, len);
    bad[4] = 1;                                   /* FlowScript v1 images (untyped) */
    CHECK(fs_load(&vm, bad, len) == FS_ERR_VERSION);
    memcpy(bad, img, len);
    bad[16] = 0xFF;                               /* n_externs = 255 */
    CHECK(fs_load(&vm, bad, len) == FS_ERR_LIMIT);
    CHECK(fs_step(&vm) == FS_IDLE);               /* not loaded: harmless */

    fs_set_callbacks(&vm, NULL, on_fault, NULL);
    CHECK(fs_load(&vm, img, len) == FS_OK);
    CHECK(strcmp(fs_program_name(&vm), "api") == 0);
    CHECK(fs_unbound(&vm) && strcmp(fs_unbound(&vm), "record") == 0);
    CHECK(fs_bind(&vm, "record", x_record) == 1);
    CHECK(fs_bind(&vm, "nope", x_record) == FS_ERR_NOTFOUND);
    CHECK(fs_unbound(&vm) && strcmp(fs_unbound(&vm), "flood") == 0);
    CHECK(fs_bind(&vm, "echo", x_echo) == 1);
    CHECK(fs_bind(&vm, "wrong", x_wrong) == 1);
    CHECK(fs_bind(&vm, "same", x_same) == 1);
    CHECK(fs_extern_ret(&vm, fs_extern_id(&vm, "echo")) == FS_STR);
    CHECK(fs_extern_ret(&vm, fs_extern_id(&vm, "record")) == FS_INT);
    CHECK(fs_extern_arg_type(&vm, fs_extern_id(&vm, "echo"), 0) == FS_STR);
    CHECK(fs_extern_arg_type(&vm, fs_extern_id(&vm, "echo"), 1) == -1);

    ev_noop = fs_event_id(&vm, "noop");
    ev_rec = fs_event_id(&vm, "rec");
    CHECK(ev_noop > 2 && ev_rec > 2);
    CHECK(fs_event_id(&vm, "missing") == -1);
    CHECK(fs_post(&vm, 999, NULL, 0) == FS_ERR_ARG);
    CHECK(fs_post(&vm, -1, NULL, 0) == FS_ERR_ARG);

    fs_start(&vm);
    fs_run(&vm, 1000000);
    CHECK(n_faults == 0);

    /* missing args are zero filled */
    CHECK(fs_post(&vm, ev_rec, a, 1) == FS_OK);
    fs_run(&vm, 1000000);
    CHECK(n_calls == 1 && last_args[0] == 11 && last_args[1] == 0);
    CHECK(fs_post(&vm, ev_rec, a, 2) == FS_OK);
    fs_run(&vm, 1000000);
    CHECK(last_args[0] == 11 && last_args[1] == 22);

    /* host post into a full queue: fault 7 at pc -1 */
    for (i = 0; i < FS_QUEUE_SIZE; i++)
        CHECK(fs_post(&vm, ev_noop, NULL, 0) == FS_OK);
    CHECK(fs_post(&vm, ev_noop, NULL, 0) == FS_ERR_FULL);
    CHECK(last_fault == 7 && last_fault_pc == -1 && n_faults == 1);
    /* tick with a full queue: one-shot timer started by boot (10 ms) */
    fs_tick(&vm, 10);
    CHECK(n_faults == 2 && last_fault == 7 && last_fault_pc == -1);
    fs_run(&vm, 1000000);
    CHECK(vm.q_count == 0);

    /* unbound extern: fault 8 at the XCALL */
    CHECK(fs_post(&vm, fs_event_id(&vm, "doflood"), NULL, 0) == FS_OK);
    fs_run(&vm, 1000000);
    CHECK(n_faults == 3 && last_fault == 8 && last_fault_pc >= 0);

    /* post from inside an extern: fault 7 reported at the XCALL pc */
    CHECK(fs_bind(&vm, "flood", x_flood) == 1);
    CHECK(fs_unbound(&vm) == NULL);
    {
        int xpc = last_fault_pc;
        CHECK(fs_post(&vm, fs_event_id(&vm, "doflood"), NULL, 0) == FS_OK);
        fs_run(&vm, 1000000);
        CHECK(n_faults == 4 && last_fault == 7 && last_fault_pc == xpc);
    }

    /* typed values ------------------------------------------------------------------- */
    {
        int ev_text = fs_event_id(&vm, "text"), faults0;
        fs_value t[2];
        char buf[64];
        double f;
        int64_t ms;
        uint16_t n;
        CHECK(fs_event_arg_type(&vm, ev_text, 0) == FS_STR && fs_event_arg_type(&vm, ev_text, 1) == FS_FLOAT);
        t[0] = fs_cstr("hi");
        t[1] = fs_int(3);                             /* int accepted for a float */
        CHECK(fs_post(&vm, ev_text, t, 2) == FS_OK);
        CHECK(fs_strings_in_use(&vm) == 1 && fs_str_bytes_used(&vm) == 8);   /* "hi" copied */
        fs_run(&vm, 100000);
        CHECK(strcmp(echoed, "hi!?") == 0);
        CHECK(fs_global(&vm, global_index(&vm, "lastx")).type == FS_FLOAT &&
              fs_global(&vm, global_index(&vm, "lastx")).as.f == 3.0);
        CHECK(strcmp(fs_str(&vm, fs_global(&vm, global_index(&vm, "last")), &n), "hi!?") == 0 && n == 4);
        CHECK(fs_format(&vm, fs_global(&vm, 1), buf, sizeof(buf)) == 6 && strcmp(buf, "\"hi!?\"") == 0);
        CHECK(fs_format(&vm, fs_float(0.1), buf, sizeof(buf)) == 3 && strcmp(buf, "0.1") == 0);
        CHECK(fs_format(&vm, fs_time(0), buf, 8) == 24 && strcmp(buf, "1970-01") == 0);   /* truncated */
        CHECK(fs_format(&vm, fs_int(INT32_MIN), buf, sizeof(buf)) == 11 && strcmp(buf, "-2147483648") == 0);

        t[1] = fs_cstr("3");                          /* a str for a float: refused */
        CHECK(fs_post(&vm, ev_text, t, 2) == FS_ERR_ARG);
        CHECK(vm.q_count == 0);
        t[0] = fs_cstr(too_long());
        t[1] = fs_float(1.5);
        faults0 = n_faults;
        CHECK(fs_post(&vm, ev_text, t, 2) == FS_ERR_MEM);
        CHECK(n_faults == faults0 + 1 && last_fault == FS_FAULT_STR_LONG && last_fault_pc == -1);
        CHECK(vm.q_count == 0);
        CHECK(fs_post(&vm, ev_text, NULL, 0) == FS_OK);   /* missing: "" and 0.0, no memory */
        fs_run(&vm, 100000);
        CHECK(strcmp(echoed, "!?") == 0);

        /* an extern returning the wrong type: fault 10 at the XCALL */
        CHECK(fs_post(&vm, fs_event_id(&vm, "mistype"), NULL, 0) == FS_OK);
        fs_run(&vm, 100000);
        CHECK(n_faults == faults0 + 2 && last_fault == FS_FAULT_TYPE && last_fault_pc >= 0);

        /* the collector moves strings: the text stays right, also when it runs while an
         * extern's result (pointing into string memory) is copied.  A fresh VM each time,
         * so that for some n the first collection is exactly then. */
        {
            static fs_vm cvm;
            int k, bad = 0, ok = 1;
            for (k = 0; k < 80; k++) {
                fs_value ca[2];
                char piece[80], want[96];
                ok &= fs_load(&cvm, img, len) == FS_OK && fs_bind(&cvm, "same", x_same) == 1;
                fs_start(&cvm);
                fs_run(&cvm, 100000);
                snprintf(piece, sizeof piece, "piece %d of a text long enough to need some room", k);
                snprintf(want, sizeof want, "%s-tail", piece);
                ca[0] = fs_cstr(piece);
                ca[1] = fs_int(k);
                ok &= fs_post(&cvm, fs_event_id(&cvm, "churn"), ca, 2) == FS_OK;
                fs_run(&cvm, 1000000);
                if (strcmp(fs_str(&cvm, fs_global(&cvm, global_index(&cvm, "last")), NULL), want) != 0)
                    bad++;
                ok &= fs_str_bytes_used(&cvm) <= FS_MEM_BYTES && cvm.faults == 0;
            }
            CHECK(ok && bad == 0);
        }

        CHECK(fs_parse_float("2.5e3", 5, &f) == 0 && f == 2500.0);
        CHECK(fs_parse_float("2.5x", 4, &f) == -1);
        CHECK(fs_parse_time("2026-11-01T12:00:00Z", 20, &ms) == 0 && ms == 1793534400000LL);
        CHECK(fs_parse_time("2026-11-31", 10, &ms) == -1);
        CHECK(fs_str(&vm, fs_int(1), NULL) == NULL);
        CHECK(fs_str(&vm, fs_empty_str(), &n) && n == 0);
        fs_set_clock(&vm, x_clock);
        CHECK(vm.clock == x_clock);
    }

    /* fs_reset restores globals and clears state */
    fs_reset(&vm);
    CHECK(fs_state(&vm) == -1 && fs_global(&vm, 0).as.i == 5 && fs_strings_in_use(&vm) == 0);

    /* host-managed timers (api.fs: on boot: start t 10) */
    CHECK(fs_timer_count(&vm) == 1 && strcmp(fs_timer_name(&vm, 0), "t") == 0);
    CHECK(fs_timer_name(&vm, 1) == NULL);
    fs_set_timer_handler(&vm, on_timer);
    fs_start(&vm);
    fs_run(&vm, 100000);
    CHECK(t_calls == 1 && t_last_timer == 0 && t_last_start == 1 && t_last_ms == 10 && t_last_periodic == 0);
    fs_tick(&vm, 1000);                               /* no-op with a timer handler */
    CHECK(vm.q_count == 0 && vm.timers[0].active);
    CHECK(fs_timer_expired(&vm, 5) == FS_ERR_ARG);
    CHECK(fs_timer_expired(&vm, 0) == FS_OK);         /* one-shot: queued, now stopped */
    CHECK(vm.q_count == 1 && !vm.timers[0].active);
    CHECK(fs_timer_expired(&vm, 0) == FS_TIMER_STOPPED);
    fs_run(&vm, 100000);
    fs_reset(&vm);
    fs_start(&vm);
    fs_run(&vm, 100000);                              /* started again */
    t_calls = 0;
    fs_reset(&vm);                                    /* active timer: host is told to stop it */
    CHECK(t_calls == 1 && t_last_start == 0 && t_last_timer == 0);
    fs_set_timer_handler(&vm, NULL);

    /* ---- snapshots ---- */
    {
        int ev_text = fs_event_id(&vm, "text");
        uint8_t snap[512], small[8];
        int n, m;
        fs_value a[2];
        fs_reset(&vm);
        fs_start(&vm);
        CHECK(fs_snapshot(&vm, snap, sizeof(snap)) == FS_ERR_BUSY);   /* boot is pending */
        fs_run(&vm, 100000);
        a[0] = fs_cstr("snap");
        a[1] = fs_float(2.5);
        CHECK(fs_post(&vm, ev_text, a, 2) == FS_OK);
        fs_run(&vm, 100000);
        n = fs_snapshot(&vm, NULL, 0);                                /* the size it needs */
        CHECK(n > 14 && n < (int)sizeof(snap));
        CHECK(fs_snapshot(&vm, small, sizeof(small)) == n);           /* too small: nothing written */
        CHECK(fs_snapshot(&vm, snap, sizeof(snap)) == n);
        CHECK(memcmp(snap, "FSNP", 4) == 0);
        fs_reset(&vm);
        CHECK(fs_restore(&vm, snap, (size_t)n) == FS_OK);
        {
            uint16_t sl = 0;
            const char *t = fs_str(&vm, fs_global(&vm, 1), &sl);      /* last = echo("snap!") */
            CHECK(t && strcmp(t, "snap!?") == 0 && fs_global(&vm, 2).as.f == 2.5);
        }
        m = fs_snapshot(&vm, small, 0);
        CHECK(m == n);                                                /* the same state again */
        CHECK(fs_restore(&vm, snap, (size_t)n - 1) == FS_ERR_TRUNCATED);
        snap[6] ^= 1;
        CHECK(fs_restore(&vm, snap, (size_t)n) == FS_ERR_IMAGE);
        snap[6] ^= 1;
        snap[0] = 'X';
        CHECK(fs_restore(&vm, snap, (size_t)n) == FS_ERR_MAGIC);
        snap[0] = 'F';
        CHECK(fs_restore(&vm, snap, (size_t)n) == FS_OK);
    }

    /* ---- recording ---- */
    {
        int ev_text = fs_event_id(&vm, "text"), ev_noop = fs_event_id(&vm, "noop");
        fs_value a[2];
        fs_set_record_sink(&vm, x_record_sink);
        fs_reset(&vm);
        fs_start(&vm);
        fs_run(&vm, 100000);
        a[0] = fs_cstr("a text long enough for pieces of 32 bytes!");
        a[1] = fs_int(3);                                             /* an int for a float */
        CHECK(fs_post(&vm, ev_text, a, 2) == FS_OK);
        fs_run(&vm, 100000);
        CHECK(fs_record_keyframe(&vm) == FS_OK);
        fs_post(&vm, ev_noop, NULL, 0);
        CHECK(fs_record_keyframe(&vm) == FS_ERR_BUSY);               /* an event is waiting */
        fs_run(&vm, 100000);
        fs_record_flush(&vm);
        /* reset, start, steps, post, steps(+result), keyframe, post, steps */
        CHECK(rec_bad == 0 && rec_frames >= 7 && rec_len > 100);
        CHECK(text_matches_binary());
        {                                                             /* no in_frame: no marker */
            char out[FS_RECORD_TEXT_MAX];
            const uint8_t b[2] = {0x01, 0xAB};
            CHECK(fs_record_text(b, 2, 1, NULL, out) == 5 && strcmp(out, "01ab\n") == 0);
        }
        fs_set_record_sink(&vm, NULL);
    }

    if (argc >= 3)
        test_params(argv[2]);
#if FS_HAS_JSON
    if (argc >= 4)
        test_json(argv[3]);
    if (argc >= 5)
        test_hostjson(argv[4]);
#endif

    if (failures) {
        printf("test_api: %d failures\n", failures);
        return 1;
    }
    printf("test_api: all checks passed\n");
    return 0;
}

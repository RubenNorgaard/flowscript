/*
 * FlowScript virtual machine - see flowscript.h and SPEC.md.
 * Behaviour mirrors flowscript/vm.py exactly (fault codes, fault pcs, the
 * order in which checks are made, dispatch order).
 */
#include "flowscript.h"

#if FS_HAS_FLOAT
#include <math.h>
#endif
#include <string.h>

/* ---- opcodes (flowscript/bytecode.py) -------------------------------------- */
enum {
    OP_NOP = 0x00, OP_PUSH = 0x01, OP_PUSH8 = 0x02, OP_PUSHS = 0x03, OP_POP = 0x04,
    OP_DUP = 0x05, OP_PUSHF = 0x06, OP_PUSHT = 0x07, OP_PUSHB = 0x08,
    OP_LOADG = 0x10, OP_STOREG = 0x11, OP_LOADL = 0x12, OP_STOREL = 0x13,
    OP_ADD = 0x20, OP_SUB = 0x21, OP_MUL = 0x22, OP_DIV = 0x23, OP_MOD = 0x24,
    OP_NEG = 0x25, OP_BAND = 0x26, OP_BOR = 0x27, OP_BXOR = 0x28, OP_BNOT = 0x29,
    OP_SHL = 0x2A, OP_SHR = 0x2B, OP_CONCAT = 0x2C,
    OP_EQ = 0x30, OP_NE = 0x31, OP_LT = 0x32, OP_LE = 0x33, OP_GT = 0x34, OP_GE = 0x35,
    OP_NOT = 0x36, OP_BOOL = 0x37,
    OP_JMP = 0x40, OP_JZ = 0x41, OP_JNZ = 0x42,
    OP_CALL = 0x50, OP_RET = 0x51, OP_RET0 = 0x52, OP_XCALL = 0x53, OP_BUILTIN = 0x54, OP_RETN = 0x55,
    OP_GOTO = 0x60, OP_EMIT = 0x61, OP_TSTART = 0x62, OP_TEVERY = 0x63, OP_TSTOP = 0x64,
    OP_LOGD = 0x65, OP_LOGI = 0x66, OP_LOGW = 0x67, OP_LOGE = 0x68
};

/* recording frame tags and snapshot string kinds (flowscript/record.py) */
enum { TAG_START = 1, TAG_KEYFRAME, TAG_POST, TAG_POSTFAIL, TAG_TICK, TAG_EXPIRED, TAG_STEPS,
       TAG_RESULT, TAG_XFAULT, TAG_CLOCK, TAG_RESET, TAG_SETG, TAG_PARAMS };
enum { STR_EMPTY = 0, STR_IMAGE = 1, STR_RUNTIME = 2 };

static uint32_t crc32_bytes(const uint8_t *p, size_t n);
static void reset_vm(fs_vm *vm, int keep_params);
static void rec_simple(fs_vm *vm, int tag, int64_t num, int flush);
#if FS_HAS_RECORD
static void rec_keyframe(fs_vm *vm);
#endif
static int leaving_timers(const fs_vm *vm);
/* Monitor mode (SPEC 10.5).  The VM reaches it only through vm->obs_ops, which only
 * fs_set_observe_sink() sets: a device that never calls it links none of it (with
 * --gc-sections), only these null checks. */
typedef struct {
    void (*header)(fs_vm *vm, int keyframe);
    void (*flush)(fs_vm *vm);
    void (*state)(fs_vm *vm);
    void (*handler)(fs_vm *vm, int h, const fs_value *args, int n);
    void (*store)(fs_vm *vm, int i, fs_value v);
    void (*values)(fs_vm *vm, int tag, int idx, const fs_value *args, int n);
    void (*log)(fs_vm *vm, int level, const char *t, uint16_t tl, const fs_value *args, int n);
    void (*call)(fs_vm *vm, int ext, const fs_value *args, int n, fs_value result, int refused);
    void (*fault)(fs_vm *vm, int code, int pc);
} obs_ops;
#if FS_HAS_RECORD
#define OBS(vm, fn, args) do { if ((vm)->obs_ops) ((const obs_ops *)(vm)->obs_ops)->fn args; } while (0)
#else
#define OBS(vm, fn, args) ((void)0)
#endif

#define EV_BOOT  0
#define EV_ENTER 1
#define EV_EXIT  2
#define EV_PARAMS 3
#define BUILTIN_NOW 11          /* now(): not in the check routine */

/* ---- byte access ------------------------------------------------------------- */
static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((unsigned)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* uint32 -> int32 two's complement without implementation-defined behaviour */
static int32_t s32(uint32_t u)
{
    if (u & 0x80000000u)
        return -(int32_t)(~u) - 1;
    return (int32_t)u;
}

#if FS_HAS_TIME
static int64_t s64(uint64_t u)
{
    if (u & 0x8000000000000000u)
        return -(int64_t)(~u) - 1;
    return (int64_t)u;
}
#endif

#if FS_HAS_FLOAT
static double f64(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}
#endif

#define EMPTY_STR INT32_MIN     /* fs_value.as.s of the empty string constant */

static fs_value v_str(int32_t ref) { fs_value v = fs_int(0); v.type = FS_STR; v.as.s = ref; return v; }
#define STR_WORDS(n) (1u + ((uint32_t)(n) + 4u) / 4u)   /* a header word, the bytes, a NUL */

static fs_value zero_of(int type)
{
    switch (type) {
#if FS_HAS_FLOAT
    case FS_FLOAT: return fs_float(0.0);
#endif
    case FS_STR:   return v_str(EMPTY_STR);
#if FS_HAS_TIME
    case FS_TIME:  return fs_time(0);
#endif
    case FS_BOOL:  return fs_bool(0);
    default:       return fs_int(0);
    }
}

/* ---- stored values: payload cell + separate type tag ------------------------- */
static fs_value cell_value(uint8_t type, fs_cell c)
{
    fs_value v = fs_int(0);
    v.type = type;
    memcpy(&v.as, &c, sizeof(c));       /* every cell member is also in fs_value.as */
    return v;
}

static fs_cell value_cell(fs_value v)
{
    fs_cell c;
    memcpy(&c, &v.as, sizeof(c));
    return c;
}

static fs_value gget(const fs_vm *vm, int i) { return cell_value(vm->gtypes[i], vm->globals[i]); }
static void gset(fs_vm *vm, int i, fs_value v) { vm->gtypes[i] = v.type; vm->globals[i] = value_cell(v); }
static void sset(fs_vm *vm, int i, fs_value v) { vm->stypes[i] = v.type; vm->stack[i] = value_cell(v); }
static fs_value qget(const fs_qentry *e, int j) { return cell_value(e->types[j], e->args[j]); }
static void qset(fs_qentry *e, int j, fs_value v) { e->types[j] = v.type; e->args[j] = value_cell(v); }

/* parameter type i (2 bits each; format 6: a bool where bit i of mask is set) */
static int ptype(uint32_t packed, int i) { return (int)((packed >> (2 * i)) & 3u); }
static int ptype_m(uint32_t packed, uint32_t mask, int i)
{
    return (mask >> i) & 1u ? FS_BOOL : ptype(packed, i);
}

/* signature tables (format 5: no bool masks) */
#define EXT(vm, i) ((vm)->externs_tab + (size_t)(vm)->ext_stride * (unsigned)(i))
static uint32_t ext_mask(const fs_vm *vm, int i) { return vm->bools ? rd32(EXT(vm, i) + 8) : 0u; }
static uint32_t ev_mask(const fs_vm *vm, int i) { return vm->bools ? vm->events_tab[6 * i + 3] : 0u; }

/* ---- value rules (flowscript/values.py: same arithmetic, same text) ----------- */
#if FS_HAS_FLOAT
static const double P10[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

static double scale_up(double m, int k)
{
    while (k > 22) {
        m = m * 1e22;
        k -= 22;
    }
    return m * P10[k];
}

static double scale_down(double m, int k)
{
    while (k > 22) {
        m = m / 1e22;
        k -= 22;
    }
    return m / P10[k];
}

static int dec_exp(double a)
{
    int d = 0;
    if (a >= 1.0) {
        while (d < 400 && scale_up(1.0, d + 1) <= a)
            d++;
    } else {
        while (d > -400 && scale_up(a, -d) < 1.0)
            d--;
    }
    return d;
}

static int64_t digits15(double a, int d)
{
    int s = 14 - d;
    double m = s >= 0 ? scale_up(a, s) : scale_down(a, -s);
    return (int64_t)(m + 0.5);
}

#endif /* FS_HAS_FLOAT */

/* Python str(int) */
static int fmt_i64(int64_t v, char *out)
{
    char tmp[24];
    int n = 0, len = 0;
#if FS_HAS_TIME || FS_HAS_FLOAT
    /* times, and the 15-digit mantissas of fmt_float */
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
#else
    /* only int32 values: 32-bit division, no 64-bit runtime helper */
    uint32_t u = v < 0 ? 0u - (uint32_t)v : (uint32_t)v;
#endif
    do {
        tmp[n++] = (char)('0' + (int)(u % 10u));
        u /= 10u;
    } while (u);
    if (v < 0)
        out[len++] = '-';
    while (n)
        out[len++] = tmp[--n];
    out[len] = 0;
    return len;
}

#if FS_HAS_FLOAT
/* values.fmt_float; out needs 32 bytes */
static int fmt_float(double x, char *out)
{
    char dg[24], *o = out;
    int d, nd, i, neg;
    int64_t n;
    const int64_t E15 = 1000000000000000LL, E14 = 100000000000000LL;
    double a;
    if (x != x) {
        memcpy(out, "nan", 4);
        return 3;
    }
    if (x == INFINITY || x == -INFINITY) {
        memcpy(out, x > 0 ? "inf" : "-inf", x > 0 ? 4 : 5);
        return x > 0 ? 3 : 4;
    }
    if (x == 0.0) {
        if (signbit(x)) {
            memcpy(out, "-0.0", 5);
            return 4;
        }
        memcpy(out, "0.0", 4);
        return 3;
    }
    neg = x < 0;
    a = neg ? -x : x;
    d = dec_exp(a);
    n = digits15(a, d);
    if (n >= E15) {
        n = (n + 5) / 10;
        d++;
    } else if (n < E14) {
        d--;
        n = digits15(a, d);
        if (n >= E15) {
            n = (n + 5) / 10;
            d++;
        }
    }
    nd = fmt_i64(n, dg);
    while (nd > 1 && dg[nd - 1] == '0')
        nd--;
    if (neg)
        *o++ = '-';
    if (d >= -4 && d < 15) {
        if (d >= 0) {
            for (i = 0; i <= d; i++)
                *o++ = i < nd ? dg[i] : '0';
            *o++ = '.';
            if (nd > d + 1)
                for (i = d + 1; i < nd; i++)
                    *o++ = dg[i];
            else
                *o++ = '0';
        } else {
            *o++ = '0';
            *o++ = '.';
            for (i = 0; i < -d - 1; i++)
                *o++ = '0';
            for (i = 0; i < nd; i++)
                *o++ = dg[i];
        }
    } else {
        int ad = d < 0 ? -d : d;
        *o++ = dg[0];
        if (nd > 1) {
            *o++ = '.';
            for (i = 1; i < nd; i++)
                *o++ = dg[i];
        }
        *o++ = 'e';
        *o++ = d < 0 ? '-' : '+';
        if (ad < 10)
            *o++ = '0';
        o += fmt_i64(ad, o);
    }
    *o = 0;
    return (int)(o - out);
}

int fs_parse_float(const char *s, size_t n, double *out)
{
    size_t i = 0;
    int neg = 0, ndig = 0, seen = 0;
    long exp = 0;
    uint64_t mant = 0;
    double v;
    if (!s || !out)
        return -1;
    if (i < n && (s[i] == '+' || s[i] == '-'))
        neg = s[i++] == '-';
    if (n - i == 3 && memcmp(s + i, "nan", 3) == 0) {
        *out = NAN;
        return 0;
    }
    if (n - i == 3 && memcmp(s + i, "inf", 3) == 0) {
        *out = neg ? -INFINITY : INFINITY;
        return 0;
    }
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        seen++;
        if (ndig < 18) {
            mant = mant * 10u + (uint64_t)(s[i] - '0');
            if (mant)
                ndig++;
        } else {
            exp++;
        }
        i++;
    }
    if (i < n && s[i] == '.') {
        i++;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            seen++;
            if (ndig < 18) {
                mant = mant * 10u + (uint64_t)(s[i] - '0');
                if (mant)
                    ndig++;
                exp--;
            }
            i++;
        }
    }
    if (!seen)
        return -1;
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        int eneg = 0;
        long e = 0;
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-'))
            eneg = s[i++] == '-';
        if (i >= n || s[i] < '0' || s[i] > '9')
            return -1;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            if (e < 100000)
                e = e * 10 + (s[i] - '0');
            i++;
        }
        exp += eneg ? -e : e;
    }
    if (i != n)
        return -1;
    v = (double)mant;
    if (mant) {
        if (exp > 0)
            v = scale_up(v, exp > 400 ? 400 : (int)exp);
        else if (exp < 0)
            v = scale_down(v, -exp > 400 ? 400 : (int)-exp);
    }
    *out = neg ? -v : v;
    return 0;
}

#endif /* FS_HAS_FLOAT */

/* values.parse_int: [+-]digits within int32 */
static int parse_i32(const char *s, size_t n, int32_t *out)
{
    size_t i = 0;
    int neg = 0;
    int64_t v = 0;
    if (i < n && (s[i] == '+' || s[i] == '-'))
        neg = s[i++] == '-';
    if (i >= n)
        return -1;
    for (; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
        if (v > 2147483648LL)
            return -1;
    }
    if (neg)
        v = -v;
    if (v > INT32_MAX || v < INT32_MIN)
        return -1;
    *out = (int32_t)v;
    return 0;
}

#if FS_HAS_TIME
#define DAY_MS 86400000LL

static int64_t floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        q--;
    return q;
}

static int64_t days_from_civil(int64_t y, int64_t m, int64_t d)
{
    int64_t era, yoe, doy, doe;
    y -= m <= 2;
    era = floor_div(y, 400);
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, int64_t *m, int64_t *d)
{
    int64_t era, doe, yoe, doy, mp;
    z += 719468;
    era = floor_div(z, 146097);
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y = yoe + era * 400 + (*m <= 2);
}

static int days_in_month(int64_t y, int64_t m)
{
    if (m == 2)
        return ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 29 : 28;
    return (m == 4 || m == 6 || m == 9 || m == 11) ? 30 : 31;
}

static int make_time(int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s, int64_t *out)
{
    if (!(y >= 1 && y <= 9999 && mo >= 1 && mo <= 12 && d >= 1 && d <= days_in_month(y, mo) &&
          h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && s >= 0 && s <= 59))
        return -1;
    *out = days_from_civil(y, mo, d) * DAY_MS + ((h * 60 + mi) * 60 + s) * 1000;
    return 0;
}

/* year, month, day, hour, minute, second, millisecond, weekday (0 = Monday) */
static void split_time(int64_t ms, int64_t f[8])
{
    int64_t days = floor_div(ms, DAY_MS), rem = ms - days * DAY_MS, wd;
    civil_from_days(days, &f[0], &f[1], &f[2]);
    f[3] = rem / 3600000;
    f[4] = rem / 60000 % 60;
    f[5] = rem / 1000 % 60;
    f[6] = rem % 1000;
    wd = (days + 3) % 7;
    f[7] = wd < 0 ? wd + 7 : wd;
}

static void put2(char **o, int64_t v)
{
    *(*o)++ = (char)('0' + (int)(v / 10 % 10));
    *(*o)++ = (char)('0' + (int)(v % 10));
}

/* values.fmt_time; out needs 40 bytes */
static int fmt_time(int64_t ms, char *out)
{
    int64_t f[8], ay;
    char ys[24], *o = out;
    int n, i;
    split_time(ms, f);
    ay = f[0] < 0 ? -f[0] : f[0];
    if (f[0] < 0)
        *o++ = '-';
    n = fmt_i64(ay, ys);
    for (i = n; i < 4; i++)
        *o++ = '0';
    memcpy(o, ys, (size_t)n);
    o += n;
    *o++ = '-';
    put2(&o, f[1]);
    *o++ = '-';
    put2(&o, f[2]);
    *o++ = 'T';
    put2(&o, f[3]);
    *o++ = ':';
    put2(&o, f[4]);
    *o++ = ':';
    put2(&o, f[5]);
    *o++ = '.';
    *o++ = (char)('0' + (int)(f[6] / 100));
    put2(&o, f[6] % 100);
    *o++ = 'Z';
    *o = 0;
    return (int)(o - out);
}

static int digits_at(const char *s, size_t n, size_t *pos, int k, int64_t *out)
{
    int64_t v = 0;
    int i;
    if (*pos + (size_t)k > n)
        return -1;
    for (i = 0; i < k; i++) {
        char c = s[*pos + (size_t)i];
        if (c < '0' || c > '9')
            return -1;
        v = v * 10 + (c - '0');
    }
    *pos += (size_t)k;
    *out = v;
    return 0;
}

int fs_parse_time(const char *s, size_t n, int64_t *out)
{
    size_t pos = 0;
    int64_t y, mo, d, h = 0, mi = 0, sec = 0, milli = 0, offset = 0, t, oh, om;
    if (!s || !out)
        return -1;
    if (digits_at(s, n, &pos, 4, &y) || pos >= n || s[pos++] != '-' ||
        digits_at(s, n, &pos, 2, &mo) || pos >= n || s[pos++] != '-' || digits_at(s, n, &pos, 2, &d))
        return -1;
    if (pos < n && (s[pos] == 'T' || s[pos] == ' ')) {
        pos++;
        if (digits_at(s, n, &pos, 2, &h) || pos >= n || s[pos++] != ':' || digits_at(s, n, &pos, 2, &mi))
            return -1;
        if (pos < n && s[pos] == ':') {
            pos++;
            if (digits_at(s, n, &pos, 2, &sec))
                return -1;
            if (pos < n && s[pos] == '.') {
                int k = 0;
                pos++;
                while (k < 3 && pos < n && s[pos] >= '0' && s[pos] <= '9') {
                    milli = milli * 10 + (s[pos] - '0');
                    pos++;
                    k++;
                }
                if (k == 0)
                    return -1;
                milli *= k == 1 ? 100 : k == 2 ? 10 : 1;
            }
        }
    }
    if (pos < n && s[pos] == 'Z') {
        pos++;
    } else if (pos < n && (s[pos] == '+' || s[pos] == '-')) {
        int plus = s[pos++] == '+';
        if (digits_at(s, n, &pos, 2, &oh) || pos >= n || s[pos++] != ':' || digits_at(s, n, &pos, 2, &om))
            return -1;
        if (oh > 23 || om > 59)
            return -1;
        offset = (oh * 60 + om) * 60000 * (plus ? 1 : -1);
    }
    if (pos != n)
        return -1;
    if (make_time(y, mo, d, h, mi, sec, &t))
        return -1;
    *out = t + milli - offset;
    return 0;
}

#endif /* FS_HAS_TIME */

#if FS_HAS_FLOAT
/* values.fround: half away from zero, exactly (not "fround": keep clear of C23 math names) */
static double round_half_away(double x)
{
    double a, t;
    if (x != x || x == INFINITY || x == -INFINITY)
        return x;
    a = fabs(x);
    t = floor(a);
    if (a - t >= 0.5)
        t += 1.0;
    return copysign(t, x);
}

/* values.fdiv: IEEE without relying on the compiler for x / 0 (C23 <math.h> has its own fdiv) */
static double ieee_div(double a, double b)
{
    if (b == 0.0) {
        if (a != a || a == 0.0)
            return NAN;
        return copysign(INFINITY, a) * copysign(1.0, b);
    }
    return a / b;
}
#endif /* FS_HAS_FLOAT */

/* Text of a string in traces: values.quote */
static int quote(const char *b, int n, char *out, int size)
{
    static const char hex[] = "0123456789abcdef";
    int len = 0, i;
#define QPUT(c) do { if (len < size - 1) out[len] = (c); len++; } while (0)
    QPUT('"');
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)b[i];
        if (c == '"') { QPUT('\\'); QPUT('"'); }
        else if (c == '\\') { QPUT('\\'); QPUT('\\'); }
        else if (c == '\n') { QPUT('\\'); QPUT('n'); }
        else if (c == '\t') { QPUT('\\'); QPUT('t'); }
        else if (c >= 0x20 && c < 0x7f) QPUT((char)c);
        else { QPUT('\\'); QPUT('x'); QPUT(hex[c >> 4]); QPUT(hex[c & 15]); }
    }
    QPUT('"');
#undef QPUT
    if (size > 0)
        out[len < size ? len : size - 1] = 0;
    return len;
}

/* ---- image validation -------------------------------------------------------- */
/* Is values of type t supported by this build?  (FS_NO_STR keeps str literals.) */
static int type_built(int t)
{
    return (t != FS_FLOAT || FS_HAS_FLOAT) && (t != FS_TIME || FS_HAS_TIME);
}

/* The n packed parameter types are all built.  host_str: the values come from
 * the host (event arguments), so a str would be copied into string memory. */
static int types_built(uint32_t packed, int n, int host_str)
{
    int i;
    for (i = 0; i < n; i++)
        if (!type_built(ptype(packed, i)) || (host_str && ptype(packed, i) == FS_STR && !FS_HAS_STR))
            return 0;
    return 1;
}

/* Reserve `n` bytes at *off; returns pointer or NULL if out of bounds. */
static const uint8_t *take(const uint8_t *img, size_t len, size_t *off, size_t n)
{
    const uint8_t *p;
    if (*off > len || len - *off < n)
        return NULL;
    p = img + *off;
    *off += n;
    return p;
}

int fs_load(fs_vm *vm, const uint8_t *img, size_t len)
{
    fs_emit_fn on_emit;
    fs_fault_fn on_fault;
    fs_timer_fn on_timer;
    fs_log_fn on_log;
#if FS_HAS_RECORD
    fs_record_fn on_record, on_observe;
    const void *obs;
#endif
#if FS_HAS_TIME
    fs_clock_fn clock;
#endif
    void *user;
    size_t off, n;
    uint16_t ns, flags;
    unsigned i;
    const uint8_t *p;

    if (!vm)
        return FS_ERR_ARG;
    on_emit = vm->on_emit;
    on_fault = vm->on_fault;
    on_timer = vm->on_timer;
    on_log = vm->on_log;
#if FS_HAS_RECORD
    on_record = vm->on_record;
    on_observe = vm->on_observe;
    obs = vm->obs_ops;
#endif
#if FS_HAS_TIME
    clock = vm->clock;
#endif
    user = vm->user;
    memset(vm, 0, sizeof(*vm));
    vm->on_emit = on_emit;
    vm->on_fault = on_fault;
    vm->on_timer = on_timer;
    vm->on_log = on_log;
#if FS_HAS_RECORD
    vm->on_record = on_record;
    vm->on_observe = on_observe;
    vm->obs_ops = obs;
#endif
#if FS_HAS_TIME
    vm->clock = clock;
#endif
    vm->user = user;
    vm->handler = -1;
    vm->state = vm->pending = vm->transition = -1;
    vm->cur_pc = -1;
    vm->cur_extern = -1;

    if (!img || len < 6)
        return img ? FS_ERR_MAGIC : FS_ERR_ARG;
    if (memcmp(img, "FSB1", 4) != 0)
        return FS_ERR_MAGIC;
    if (rd16(img + 4) != 5 && rd16(img + 4) != 6)
        return FS_ERR_VERSION;
    vm->bools = rd16(img + 4) >= 6;
    vm->ext_stride = vm->bools ? 12 : 8;
    if (len < 40)
        return FS_ERR_TRUNCATED;
    flags = rd16(img + 6);
    if (((flags & 2u) && !FS_HAS_FLOAT) || ((flags & 4u) && !FS_HAS_TIME) ||
        ((flags & 8u) && !FS_HAS_STR) || ((flags & 16u) && !FS_HAS_TEXT))
        return FS_ERR_FEATURE;
    vm->prog_name = rd16(img + 8);
    vm->prog_version = rd16(img + 10);
    ns = vm->n_strings = rd16(img + 12);
    vm->n_globals = rd16(img + 14);
    vm->n_externs = rd16(img + 16);
    vm->n_events = rd16(img + 18);
    vm->n_states = rd16(img + 20);
    vm->n_timers = rd16(img + 22);
    vm->n_funcs = rd16(img + 24);
    vm->n_handlers = rd16(img + 26);
    vm->code_size = rd32(img + 28);
    vm->n_params = rd16(img + 32);
    vm->n_rules = rd16(img + 34);
    vm->check = rd16(img + 36);

    if (vm->n_globals > FS_MAX_GLOBALS || vm->n_externs > FS_MAX_EXTERNS ||
        vm->n_timers > FS_MAX_TIMERS || vm->n_params > FS_MAX_PARAMS)
        return FS_ERR_LIMIT;
    if (vm->n_params > vm->n_globals)
        return FS_ERR_INDEX;
    if (vm->prog_name != FS_NONE16 && vm->prog_name >= ns)
        return FS_ERR_INDEX;

    off = 40;
    vm->strings = img + off;
    for (i = 0; i < ns; i++) {
        if (!(p = take(img, len, &off, 2)))
            return FS_ERR_TRUNCATED;
        n = rd16(p);
        if (!(p = take(img, len, &off, n + 1)))
            return FS_ERR_TRUNCATED;
        if (p[n] != 0)
            return FS_ERR_TRUNCATED;   /* missing NUL terminator */
    }
    if (!(vm->globals_init = take(img, len, &off, (size_t)vm->n_globals * 9)))
        return FS_ERR_TRUNCATED;
    if (!(vm->params_tab = take(img, len, &off, (size_t)vm->n_params * 24)))
        return FS_ERR_TRUNCATED;
    if (!(vm->rules_tab = take(img, len, &off, (size_t)vm->n_rules * 2)))
        return FS_ERR_TRUNCATED;
    if (!(vm->externs_tab = take(img, len, &off, (size_t)vm->n_externs * vm->ext_stride)))
        return FS_ERR_TRUNCATED;
    if (!(vm->events_tab = take(img, len, &off, (size_t)vm->n_events * 6)))
        return FS_ERR_TRUNCATED;
    if (!(vm->states_tab = take(img, len, &off, (size_t)vm->n_states * 2)))
        return FS_ERR_TRUNCATED;
    if (!(vm->timers_tab = take(img, len, &off, (size_t)vm->n_timers * 2)))
        return FS_ERR_TRUNCATED;
    if (!(vm->funcs_tab = take(img, len, &off, (size_t)vm->n_funcs * 6)))
        return FS_ERR_TRUNCATED;
    if (!(vm->handlers_tab = take(img, len, &off, (size_t)vm->n_handlers * 8)))
        return FS_ERR_TRUNCATED;
    if (vm->code_size > len || !(vm->code = take(img, len, &off, vm->code_size)))
        return FS_ERR_TRUNCATED;
    if (flags & 1u) {            /* debug section: not used, but must be sane */
        if (!(p = take(img, len, &off, 2)))
            return FS_ERR_TRUNCATED;
        if (!take(img, len, &off, (size_t)rd16(p) * 6))
            return FS_ERR_TRUNCATED;
        if (!(p = take(img, len, &off, (size_t)vm->n_globals * 2)))
            return FS_ERR_TRUNCATED;
        for (i = 0; i < vm->n_globals; i++)
            if (rd16(p + 2 * i) >= ns)
                return FS_ERR_INDEX;
    }

    for (i = 0; i < vm->n_globals; i++) {
        const uint8_t *g = vm->globals_init + 9 * i;
        if (g[0] > FS_TIME && !(g[0] == FS_BOOL && vm->bools))
            return FS_ERR_INDEX;
        if (!type_built(g[0]))
            return FS_ERR_FEATURE;
        if (g[0] == FS_STR && rd64(g + 1) >= ns)
            return FS_ERR_INDEX;
    }
    for (i = 0; i < vm->n_params; i++) {
        p = vm->params_tab + 24 * i;
        if (rd16(p) >= ns || (rd16(p + 2) != FS_NONE16 && rd16(p + 2) >= ns))
            return FS_ERR_INDEX;
        if ((p[4] & 1u) && (vm->globals_init[9 * i] == FS_STR || vm->globals_init[9 * i] == FS_BOOL))
            return FS_ERR_INDEX;                                 /* a str or bool has no range */
    }
    for (i = 0; i < vm->n_rules; i++)
        if (rd16(vm->rules_tab + 2 * i) >= ns)
            return FS_ERR_INDEX;
    if (vm->check != FS_NONE16 && vm->check >= vm->code_size)
        return FS_ERR_OFFSET;
    for (i = 0; i < vm->n_externs; i++) {
        const uint8_t *x = EXT(vm, i);
        if (rd16(x) >= ns)
            return FS_ERR_INDEX;
        if (x[2] > 16 || (x[3] > FS_NONE_TYPE && !(x[3] == FS_BOOL && vm->bools)))
            return FS_ERR_LIMIT;
        if (!types_built(rd32(x + 4), x[2], 0) ||
            (x[3] != FS_NONE_TYPE && !type_built(x[3])) || (x[3] == FS_STR && !FS_HAS_STR))
            return FS_ERR_FEATURE;
    }
    for (i = 0; i < vm->n_events; i++) {
        if (rd16(vm->events_tab + 6 * i) >= ns)
            return FS_ERR_INDEX;
        if (vm->events_tab[6 * i + 2] > FS_MAX_EVENT_ARGS)
            return FS_ERR_LIMIT;
        if (!types_built(rd16(vm->events_tab + 6 * i + 4), vm->events_tab[6 * i + 2], 1))
            return FS_ERR_FEATURE;
    }
    for (i = 0; i < vm->n_states; i++)
        if (rd16(vm->states_tab + 2 * i) >= ns)
            return FS_ERR_INDEX;
    for (i = 0; i < vm->n_timers; i++)
        if (rd16(vm->timers_tab + 2 * i) >= vm->n_events)
            return FS_ERR_INDEX;
    for (i = 0; i < vm->n_events; i++)       /* built-in and timer events take no arguments */
        if (i < 4 && vm->events_tab[6 * i + 2] != 0)
            return FS_ERR_INDEX;
    for (i = 0; i < vm->n_funcs; i++) {
        p = vm->funcs_tab + 6 * i;
        if (rd16(p) >= ns)
            return FS_ERR_INDEX;
        if (rd16(p + 4) >= vm->code_size)
            return FS_ERR_OFFSET;
    }
    for (i = 0; i < vm->n_handlers; i++) {
        uint16_t st;
        p = vm->handlers_tab + 8 * i;
        st = rd16(p);
        if ((st != FS_NONE16 && st >= vm->n_states) || rd16(p + 2) >= vm->n_events)
            return FS_ERR_INDEX;
        if (rd16(p + 6) >= vm->code_size)
            return FS_ERR_OFFSET;
    }

    vm->image = img;
    vm->image_len = len;
    vm->loaded = 1;
    vm->image_hash = crc32_bytes(img, len);
    reset_vm(vm, 0);
    return FS_OK;
}

void fs_reset(fs_vm *vm)
{
    if (!vm || !vm->loaded)
        return;
    reset_vm(vm, 1);
    rec_simple(vm, TAG_RESET, 0, 1);
}

/* keep_params: the parameters (globals 0..n_params-1) keep their values, and a
 * run-time string of theirs keeps its slot (vm.py _reset) */
#if FS_HAS_STR
static void collect(fs_vm *vm, fs_value *pins, int npins, const char **src);
#endif
static void reset_vm(fs_vm *vm, int keep_params)
{
    unsigned i, first = keep_params ? vm->n_params : 0;
    if (!vm || !vm->loaded)
        return;
    for (i = first; i < vm->n_globals; i++) {
        const uint8_t *g = vm->globals_init + 9 * i;
        uint64_t u = rd64(g + 1);
        switch (g[0]) {
#if FS_HAS_FLOAT
        case FS_FLOAT: gset(vm, (int)i, fs_float(f64(u))); break;
#endif
        case FS_STR:   gset(vm, (int)i, v_str((int32_t)u)); break;
#if FS_HAS_TIME
        case FS_TIME:  gset(vm, (int)i, fs_time(s64(u))); break;
#endif
        case FS_BOOL:  gset(vm, (int)i, fs_bool(u != 0)); break;
        default:       gset(vm, (int)i, fs_int(s32((uint32_t)u))); break;   /* fs_load checked the type */
        }
    }
    vm->started = 0;
    vm->in_check = 0;
    vm->n_keep = 0;
    vm->sp = 0;
    vm->nframes = 0;
    vm->pc = 0;
    vm->cur_pc = -1;
    vm->handler = -1;
    vm->state = vm->pending = vm->transition = -1;
    vm->in_exit = 0;
    vm->boot_pending = 0;
    vm->steps = 0;
    vm->cur_extern = -1;
    vm->faults = 0;
    vm->chain = 0;
    vm->q_head = vm->q_count = 0;
    for (i = 0; i < vm->n_timers; i++)
        if (vm->timers[i].active && vm->on_timer)
            vm->on_timer(vm, (int)i, 0, 0, 0, vm->user);
    memset(vm->timers, 0, sizeof(vm->timers));
#if FS_HAS_RECORD
    memset(vm->obs_dirty, 0, sizeof(vm->obs_dirty));
#endif
#if FS_HAS_STR
    collect(vm, NULL, 0, NULL);         /* only the parameters' strings stay */
#endif
}

/* ---- names ---------------------------------------------------------------------- */
const char *fs_string(const fs_vm *vm, int idx, uint16_t *len_out)
{
    const uint8_t *p;
    int i;
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_strings)
        return NULL;
    p = vm->strings;
    for (i = 0; i < idx; i++)
        p += 3 + rd16(p);
    if (len_out)
        *len_out = rd16(p);
    return (const char *)(p + 2);
}

static int name_eq(const fs_vm *vm, uint16_t sidx, const char *name)
{
    uint16_t n;
    const char *s = fs_string(vm, sidx, &n);
    return s && strlen(name) == n && memcmp(s, name, n) == 0;
}

static int find_name(const fs_vm *vm, const uint8_t *tab, unsigned stride, unsigned count,
                     const char *name)
{
    unsigned i;
    if (!vm || !vm->loaded || !name)
        return -1;
    for (i = 0; i < count; i++)
        if (name_eq(vm, rd16(tab + stride * i), name))
            return (int)i;
    return -1;
}

int fs_event_id(const fs_vm *vm, const char *name)
{
    return vm ? find_name(vm, vm->events_tab, 6, vm->n_events, name) : -1;
}

int fs_state_id(const fs_vm *vm, const char *name)
{
    return vm ? find_name(vm, vm->states_tab, 2, vm->n_states, name) : -1;
}

int fs_extern_id(const fs_vm *vm, const char *name)
{
    return vm ? find_name(vm, vm->externs_tab, vm->ext_stride, vm->n_externs, name) : -1;
}

const char *fs_state_name(const fs_vm *vm, int idx)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_states)
        return NULL;
    return fs_string(vm, rd16(vm->states_tab + 2 * idx), NULL);
}

const char *fs_event_name(const fs_vm *vm, int idx)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_events)
        return NULL;
    return fs_string(vm, rd16(vm->events_tab + 6 * idx), NULL);
}

const char *fs_extern_name(const fs_vm *vm, int idx)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_externs)
        return NULL;
    return fs_string(vm, rd16(EXT(vm, idx)), NULL);
}

const char *fs_program_name(const fs_vm *vm)
{
    if (!vm || !vm->loaded || vm->prog_name == FS_NONE16)
        return NULL;
    return fs_string(vm, vm->prog_name, NULL);
}

int fs_event_argc(const fs_vm *vm, int idx)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_events)
        return -1;
    return vm->events_tab[6 * idx + 2];
}

int fs_extern_argc(const fs_vm *vm, int idx)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_externs)
        return -1;
    return EXT(vm, idx)[2];
}

int fs_event_arg_type(const fs_vm *vm, int idx, int arg)
{
    if (fs_event_argc(vm, idx) <= arg || arg < 0)
        return -1;
    return ptype_m(rd16(vm->events_tab + 6 * idx + 4), ev_mask(vm, idx), arg);
}

int fs_extern_arg_type(const fs_vm *vm, int idx, int arg)
{
    if (fs_extern_argc(vm, idx) <= arg || arg < 0)
        return -1;
    return ptype_m(rd32(EXT(vm, idx) + 4), ext_mask(vm, idx), arg);
}

int fs_extern_ret(const fs_vm *vm, int idx)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_externs)
        return -1;
    return EXT(vm, idx)[3];
}

int fs_current_extern(const fs_vm *vm) { return vm ? vm->cur_extern : -1; }
int fs_state(const fs_vm *vm) { return vm ? vm->state : -1; }
int fs_active(const fs_vm *vm) { return vm && vm->handler >= 0; }
int fs_handler(const fs_vm *vm) { return vm ? vm->handler : -1; }
int32_t fs_pc(const fs_vm *vm) { return vm ? vm->pc : 0; }
int fs_sp(const fs_vm *vm) { return vm ? vm->sp : 0; }
int fs_global_count(const fs_vm *vm) { return vm && vm->loaded ? vm->n_globals : 0; }
int fs_frame_count(const fs_vm *vm) { return vm ? vm->nframes : 0; }

fs_value fs_stack_at(const fs_vm *vm, int i)
{
    if (!vm || i < 0 || i >= vm->sp || i >= FS_STACK_SIZE)
        return fs_int(0);
    return cell_value(vm->stypes[i], vm->stack[i]);
}

fs_value fs_global(const fs_vm *vm, int i)
{
    if (!vm || !vm->loaded || i < 0 || i >= vm->n_globals)
        return fs_int(0);
    return gget(vm, i);
}

const fs_frame *fs_frame_at(const fs_vm *vm, int i)
{
    if (!vm || i < 0 || i >= vm->nframes)
        return NULL;
    return &vm->frames[i];
}

/* ---- binding --------------------------------------------------------------------- */
int fs_bind(fs_vm *vm, const char *name, fs_extern_fn fn)
{
    unsigned i;
    int n = 0;
    if (!vm || !vm->loaded || !name)
        return FS_ERR_ARG;
    for (i = 0; i < vm->n_externs; i++) {
        if (name_eq(vm, rd16(EXT(vm, i)), name)) {
            vm->bound[i] = fn;
            n++;
        }
    }
    return n ? n : FS_ERR_NOTFOUND;
}

int fs_bind_index(fs_vm *vm, int idx, fs_extern_fn fn)
{
    if (!vm || !vm->loaded || idx < 0 || idx >= vm->n_externs)
        return FS_ERR_ARG;
    vm->bound[idx] = fn;
    return FS_OK;
}

const char *fs_unbound(const fs_vm *vm)
{
    unsigned i;
    if (!vm || !vm->loaded)
        return NULL;
    for (i = 0; i < vm->n_externs; i++)
        if (!vm->bound[i])
            return fs_extern_name(vm, (int)i);
    return NULL;
}

void fs_set_callbacks(fs_vm *vm, fs_emit_fn on_emit, fs_fault_fn on_fault, void *user)
{
    if (!vm)
        return;
    vm->on_emit = on_emit;
    vm->on_fault = on_fault;
    vm->user = user;
}

/* ---- host API ----------------------------------------------------------------------- */
static void report_fault(fs_vm *vm, int code, int pc)
{
    vm->faults++;
    OBS(vm, fault, (vm, code, pc));
    if (vm->on_fault)
        vm->on_fault(vm, code, pc, vm->user);
}

/* ---- strings --------------------------------------------------------------------------- */
fs_value fs_empty_str(void) { return v_str(EMPTY_STR); }

static int str_valid(const fs_vm *vm, int32_t ref)
{
    if (ref == EMPTY_STR)
        return 1;
    if (ref >= 0)
        return ref < vm->n_strings;
#if FS_HAS_STR
    {
        uint32_t w = (uint32_t)(-1 - ref);
        return w < vm->str_top && w + STR_WORDS(vm->strmem[w] & 0xFFFFu) <= vm->str_top;
    }
#else
    return 0;
#endif
}

const char *fs_str(const fs_vm *vm, fs_value v, uint16_t *len_out)
{
    if (!vm || !vm->loaded || v.type != FS_STR || !str_valid(vm, v.as.s))
        return NULL;
    if (v.as.s == EMPTY_STR) {
        if (len_out)
            *len_out = 0;
        return "";
    }
    if (v.as.s >= 0)
        return fs_string(vm, v.as.s, len_out);
#if FS_HAS_STR
    if (len_out)
        *len_out = (uint16_t)(vm->strmem[-1 - v.as.s] & 0xFFFFu);
    return (const char *)&vm->strmem[-1 - v.as.s + 1];
#else
    return NULL;                          /* str_valid() already refused it */
#endif
}

int fs_strings_in_use(const fs_vm *vm)
{
    int n = 0;
#if FS_HAS_STR
    uint32_t w;
    for (w = 0; vm && w < vm->str_top; w += STR_WORDS(vm->strmem[w] & 0xFFFFu))
        n++;
#else
    (void)vm;
#endif
    return n;
}

long fs_str_bytes_used(const fs_vm *vm)
{
#if FS_HAS_STR
    return vm ? 4L * (long)vm->str_top : 0;
#else
    (void)vm;
    return 0;
#endif
}

#if FS_HAS_STR

/* The collector (SPEC 7.1).  Every string in use is marked from the roots (globals,
 * kept parameter values, the stack, the queue, and the caller's pins: values it holds
 * in C locals, which are on the stack too), then the strings slide down in order and
 * every reference is rewritten.  Afterwards str_top is exactly the memory the strings
 * in use take, so running out does not depend on when collections happen. */
#define STR_MARK_NONE 0xFFFFu

static void str_root(fs_vm *vm, uint8_t type, int32_t *s, int forward)
{
    uint32_t w;
    if (type != FS_STR || *s >= 0 || *s == EMPTY_STR)
        return;
    w = (uint32_t)(-1 - *s);
    if (w >= vm->str_top)
        return;
    if (forward)
        *s = -1 - (int32_t)(vm->strmem[w] >> 16);
    else
        vm->strmem[w] &= 0xFFFFu;           /* forwarding address 0: in use */
}

static void str_roots(fs_vm *vm, fs_value *pins, int npins, int forward)
{
    int i, j, top = vm->sp < FS_STACK_SIZE ? vm->sp : FS_STACK_SIZE;
    for (i = 0; i < vm->n_globals; i++)
        str_root(vm, vm->gtypes[i], &vm->globals[i].s, forward);
    for (i = 0; i < vm->n_keep; i++)            /* a parameter change: the old values */
        str_root(vm, vm->keep_t[i], &vm->keep[i].s, forward);
    for (i = 0; i < top; i++)
        str_root(vm, vm->stypes[i], &vm->stack[i].s, forward);
    for (i = 0; i < vm->q_count; i++) {
        fs_qentry *e = &vm->queue[(vm->q_head + i) % FS_QUEUE_SIZE];
        for (j = 0; j < FS_MAX_EVENT_ARGS; j++)
            str_root(vm, e->types[j], &e->args[j].s, forward);
    }
    for (i = 0; i < npins; i++)
        str_root(vm, pins[i].type, &pins[i].as.s, forward);
}

/* *src (may be NULL) is text the caller is about to copy; if it lies in string memory
 * it is kept and moved along. */
static void collect(fs_vm *vm, fs_value *pins, int npins, const char **src)
{
    uint32_t w, size, to = 0, top = vm->str_top, src_w = top, src_off = 0;
    const char *base = (const char *)vm->strmem;
    for (w = 0; w < top; w += STR_WORDS(vm->strmem[w] & 0xFFFFu))
        vm->strmem[w] |= STR_MARK_NONE << 16;
    str_roots(vm, pins, npins, 0);
    if (src && *src >= base && *src < base + 4u * top) {
        uint32_t at = (uint32_t)(*src - base) / 4u;
        for (w = 0; w < top; w += size) {
            size = STR_WORDS(vm->strmem[w] & 0xFFFFu);
            if (at < w + size) {
                src_w = w;
                src_off = (uint32_t)(*src - base) - 4u * w;
                vm->strmem[w] &= 0xFFFFu;
                break;
            }
        }
    }
    for (w = 0; w < top; w += size) {           /* where each string goes */
        size = STR_WORDS(vm->strmem[w] & 0xFFFFu);
        if ((vm->strmem[w] >> 16) != STR_MARK_NONE) {
            vm->strmem[w] = (vm->strmem[w] & 0xFFFFu) | (to << 16);
            to += size;
        }
    }
    str_roots(vm, pins, npins, 1);
    if (src_w < top)
        *src = base + 4u * (vm->strmem[src_w] >> 16) + src_off;
    to = 0;
    for (w = 0; w < top; w += size) {           /* slide down, in order */
        uint32_t h = vm->strmem[w];
        size = STR_WORDS(h & 0xFFFFu);
        if ((h >> 16) != STR_MARK_NONE) {
            if (to != w)
                memmove(&vm->strmem[to], &vm->strmem[w], 4u * size);
            vm->strmem[to] = h & 0xFFFFu;
            to += size;
        }
    }
    vm->str_top = to;
}

/* A new string of n bytes copied from p (may be NULL: filled by the caller, through
 * str_data).  pins are values the caller holds and uses afterwards: they are updated
 * if strings move.  Returns 0 and the value, or the fault code (12 too long, 11 full). */
static int alloc_str(fs_vm *vm, const char *p, size_t n, fs_value *out, fs_value *pins, int npins)
{
    uint32_t need, w;
    char *data;
    if (n > 0xFFFFu || STR_WORDS(n) > FS_STR_WORDS)
        return FS_FAULT_STR_LONG;
    need = STR_WORDS(n);
    if (vm->str_top + need > FS_STR_WORDS) {
        collect(vm, pins, npins, &p);
        if (vm->str_top + need > FS_STR_WORDS)
            return FS_FAULT_NO_STRINGS;
    }
    w = vm->str_top;
    vm->str_top += need;
    vm->strmem[w] = (uint32_t)n;
    data = (char *)&vm->strmem[w + 1];
    if (p && n)
        memmove(data, p, n);
    data[n] = 0;
    *out = v_str(-1 - (int32_t)w);
    return 0;
}

static char *str_data(fs_vm *vm, fs_value s)
{
    return (char *)&vm->strmem[-1 - s.as.s + 1];
}
#endif /* FS_HAS_STR */

/* A value from the host as type t (vm.py host_value).  Returns 0 or a fault code. */
static int host_value(fs_vm *vm, fs_value v, int t, fs_value *out)
{
#if FS_HAS_FLOAT
    if (t == FS_FLOAT && v.type == FS_INT) {
        *out = fs_float((double)v.as.i);
        return 0;
    }
#endif
#if FS_HAS_STR
    if (t == FS_STR && v.type == FS_CSTR)
        return alloc_str(vm, v.as.c, strlen(v.as.c), out, NULL, 0);
#endif
    if (t == FS_BOOL && v.type == FS_INT) {       /* non-zero: true */
        *out = fs_bool(v.as.i != 0);
        return 0;
    }
    if (t == FS_INT && v.type == FS_BOOL) {
        *out = fs_int(v.as.i != 0);
        return 0;
    }
    if (t == FS_BOOL && v.type == FS_BOOL) {
        *out = fs_bool(v.as.i != 0);
        return 0;
    }
    if (v.type != t)
        return FS_FAULT_TYPE;
    if (t == FS_STR && !str_valid(vm, v.as.s))
        return FS_FAULT_TYPE;
    *out = v;
    return 0;
}

int fs_format(const fs_vm *vm, fs_value v, char *buf, int size)
{
    char tmp[48];
    int n;
    if (!buf || size <= 0)
        return 0;
    switch (v.type) {
    case FS_INT:   n = fmt_i64(v.as.i, tmp); break;
    case FS_BOOL:  n = v.as.i ? 4 : 5; memcpy(tmp, v.as.i ? "true" : "false", (size_t)n + 1); break;
#if FS_HAS_FLOAT
    case FS_FLOAT: n = fmt_float(v.as.f, tmp); break;
#endif
#if FS_HAS_TIME
    case FS_TIME:  n = fmt_time(v.as.t, tmp); break;
#endif
    case FS_STR: {
        uint16_t len = 0;
        const char *p = fs_str(vm, v, &len);
        return quote(p ? p : "", p ? len : 0, buf, size);
    }
#if FS_HAS_STR
    case FS_CSTR:
        return quote(v.as.c, (int)strlen(v.as.c), buf, size);
#endif
    default:
        n = 0;
        tmp[0] = 0;
    }
    memcpy(buf, tmp, (size_t)(n < size ? n + 1 : size));
    buf[size - 1 < n ? size - 1 : n] = 0;
    return n;
}

/* ---- snapshots and recording (SPEC 10, flowscript/record.py) -------------------- */

static uint32_t crc32_bytes(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

uint32_t fs_image_hash(const fs_vm *vm) { return vm && vm->loaded ? vm->image_hash : 0; }

/* Output: into memory (snapshots), counting only, or streamed to the record sink in
 * small pieces (so no frame-sized buffer is needed). */
typedef struct {
    fs_vm *vm;                  /* stream to sink; NULL: memory / count */
    fs_record_fn sink;          /* vm->on_record or vm->on_observe */
    uint8_t *mem;
    size_t cap, n;              /* n: bytes produced, also past cap */
    uint8_t chunk[32];
    int c;
} fs_out;

static void out_put(fs_out *o, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    for (i = 0; i < len; i++) {
#if FS_HAS_RECORD
        if (o->vm) {
            o->chunk[o->c++] = p[i];
            if (o->c == (int)sizeof(o->chunk)) {
                o->sink(o->vm, o->chunk, o->c, 0, o->vm->user);
                o->c = 0;
            }
        } else
#endif
        if (o->mem && o->n < o->cap) {
            o->mem[o->n] = p[i];
        }
        o->n++;
    }
}

static void out_byte(fs_out *o, unsigned b) { uint8_t x = (uint8_t)b; out_put(o, &x, 1); }

static void out_le(fs_out *o, uint64_t v, int bytes)
{
    int i;
    for (i = 0; i < bytes; i++)
        out_byte(o, (unsigned)(v >> (8 * i)) & 0xFFu);
}

#if FS_HAS_RECORD
static void out_varint(fs_out *o, uint64_t v)
{
    do {
        unsigned b = (unsigned)(v & 0x7Fu);
        v >>= 7;
        out_byte(o, v ? b | 0x80u : b);
    } while (v);
}

static void out_zig(fs_out *o, int64_t v)
{
    out_varint(o, v < 0 ? ((~(uint64_t)v) << 1) | 1u : (uint64_t)v << 1);
}

#endif

#if FS_HAS_RECORD
/* a value of declared type t, without a type tag (frames) */
static void out_value(fs_out *o, const fs_vm *vm, int t, fs_value v)
{
    if (t == FS_BOOL) {
        out_byte(o, v.as.i ? 1u : 0u);
    } else if (t == FS_INT) {
        out_zig(o, v.as.i);
#if FS_HAS_FLOAT
    } else if (t == FS_FLOAT) {
        uint64_t u;
        memcpy(&u, &v.as.f, sizeof(u));
        out_le(o, u, 8);
#endif
#if FS_HAS_TIME
    } else if (t == FS_TIME) {
        out_zig(o, v.as.t);
#endif
    } else {
        uint16_t n = 0;
        const char *p = fs_str(vm, v, &n);
        out_varint(o, p ? n : 0);
        if (p)
            out_put(o, p, n);
    }
}

#endif

static int vm_idle(const fs_vm *vm)
{
    return vm->handler < 0 && !vm->boot_pending && vm->pending < 0 && vm->transition < 0 &&
           vm->q_count == 0 && !leaving_timers(vm);
}

static void out_snapshot(fs_out *o, const fs_vm *vm)
{
    unsigned i;
    out_put(o, "FSNP", 4);
    out_le(o, 1, 2);
    out_le(o, vm->image_hash, 4);
    out_le(o, (uint64_t)(uint16_t)(int16_t)vm->state, 2);
    out_le(o, vm->n_globals, 2);
    for (i = 0; i < vm->n_globals; i++) {
        fs_value g = gget(vm, (int)i);
        out_byte(o, g.type);
        if (g.type == FS_BOOL) {
            out_byte(o, g.as.i ? 1u : 0u);
        } else if (g.type == FS_INT) {
            out_le(o, (uint32_t)g.as.i, 4);
#if FS_HAS_FLOAT
        } else if (g.type == FS_FLOAT) {
            uint64_t u;
            memcpy(&u, &g.as.f, sizeof(u));
            out_le(o, u, 8);
#endif
#if FS_HAS_TIME
        } else if (g.type == FS_TIME) {
            out_le(o, (uint64_t)g.as.t, 8);
#endif
        } else {
            uint16_t n = 0;
            const char *p = fs_str(vm, g, &n);
            if (!p || n == 0) {
                out_byte(o, STR_EMPTY);
            } else if (g.as.s >= 0) {
                out_byte(o, STR_IMAGE);
                out_le(o, (uint32_t)g.as.s, 2);
            } else {
                out_byte(o, STR_RUNTIME);
                out_le(o, n, 2);
                out_put(o, p, n);
            }
        }
    }
    out_le(o, vm->n_timers, 2);
    for (i = 0; i < vm->n_timers; i++) {       /* a stopped timer is all zeros (owner -1) */
        const fs_timer *t = &vm->timers[i];
        out_byte(o, t->active ? 1u | (t->periodic ? 2u : 0u) : 0u);
        out_le(o, t->active ? (uint32_t)t->period : 0u, 4);
        out_le(o, t->active ? (uint64_t)t->remaining : 0u, 8);
        out_le(o, (uint16_t)(t->active ? t->owner : -1), 2);
    }
}

int fs_snapshot(const fs_vm *vm, uint8_t *buf, size_t size)
{
    fs_out o;
    if (!vm || !vm->loaded)
        return FS_ERR_NOTLOADED;
    if (!vm_idle(vm))
        return FS_ERR_BUSY;
    memset(&o, 0, sizeof(o));
    out_snapshot(&o, vm);                       /* count first: write only if it fits */
    if (buf && o.n <= size) {
        size_t n = o.n;
        memset(&o, 0, sizeof(o));
        o.mem = buf;
        o.cap = size;
        out_snapshot(&o, vm);
        return (int)n;
    }
    return (int)o.n;
}

#if FS_HAS_STR
static int alloc_str(fs_vm *vm, const char *p, size_t n, fs_value *out, fs_value *pins, int npins);
#endif

int fs_restore(fs_vm *vm, const uint8_t *d, size_t len)
{
    size_t off;
    unsigned i, pass, nstr = 0;
    int16_t state;
    if (!vm || !vm->loaded)
        return FS_ERR_NOTLOADED;
    if (!d || len < 14 || memcmp(d, "FSNP", 4) != 0 || rd16(d + 4) != 1)
        return FS_ERR_MAGIC;
    if (rd32(d + 6) != vm->image_hash)
        return FS_ERR_IMAGE;
    state = (int16_t)rd16(d + 10);
    if (state < -1 || state >= (int)vm->n_states || rd16(d + 12) != vm->n_globals)
        return FS_ERR_INDEX;
    /* pass 0 checks everything, pass 1 applies it */
    for (pass = 0; pass < 2; pass++) {
        off = 14;
        if (pass == 1) {
            reset_vm(vm, 0);            /* the snapshot has the parameters' values too */
            vm->state = state;
            vm->started = 1;
        }
        for (i = 0; i < vm->n_globals; i++) {
            int t;
            if (off >= len)
                return FS_ERR_TRUNCATED;
            t = d[off++];
            if (t != vm->globals_init[9 * i])
                return FS_ERR_INDEX;
            if (t == FS_BOOL) {
                if (off >= len)
                    return FS_ERR_TRUNCATED;
                if (pass)
                    gset(vm, (int)i, fs_bool(d[off] != 0));
                off++;
            } else if (t == FS_INT) {
                if (len - off < 4)
                    return FS_ERR_TRUNCATED;
                if (pass)
                    gset(vm, (int)i, fs_int(s32(rd32(d + off))));
                off += 4;
            } else if (t == FS_FLOAT || t == FS_TIME) {
                if (len - off < 8)
                    return FS_ERR_TRUNCATED;
#if FS_HAS_FLOAT
                if (pass && t == FS_FLOAT)
                    gset(vm, (int)i, fs_float(f64(rd64(d + off))));
#endif
#if FS_HAS_TIME
                if (pass && t == FS_TIME)
                    gset(vm, (int)i, fs_time(s64(rd64(d + off))));
#endif
                off += 8;
            } else {
                int kind;
                if (off >= len)
                    return FS_ERR_TRUNCATED;
                kind = d[off++];
                if (kind == STR_EMPTY) {
                    if (pass)
                        gset(vm, (int)i, v_str(EMPTY_STR));
                } else if (kind == STR_IMAGE) {
                    unsigned k;
                    if (len - off < 2)
                        return FS_ERR_TRUNCATED;
                    k = rd16(d + off);
                    off += 2;
                    if (k >= vm->n_strings)
                        return FS_ERR_INDEX;
                    if (pass)
                        gset(vm, (int)i, v_str((int32_t)k));
                } else if (kind == STR_RUNTIME) {
                    unsigned n;
                    if (len - off < 2)
                        return FS_ERR_TRUNCATED;
                    n = rd16(d + off);
                    off += 2;
                    if (len - off < n)
                        return FS_ERR_TRUNCATED;
                    nstr += STR_WORDS(n);
                    if (!pass && (!FS_HAS_STR || nstr > FS_STR_WORDS))
                        return FS_ERR_MEM;
#if FS_HAS_STR
                    if (pass) {
                        fs_value v;
                        if (alloc_str(vm, (const char *)d + off, n, &v, NULL, 0) != 0)
                            return FS_ERR_MEM;
                        gset(vm, (int)i, v);
                    }
#endif
                    off += n;
                } else {
                    return FS_ERR_INDEX;
                }
            }
        }
        if (len - off < 2 || rd16(d + off) != vm->n_timers)
            return len - off < 2 ? FS_ERR_TRUNCATED : FS_ERR_INDEX;
        off += 2;
        if (len - off != (size_t)vm->n_timers * 15)
            return FS_ERR_TRUNCATED;
        for (i = 0; i < vm->n_timers; i++) {
            const uint8_t *q = d + off + 15 * i;
            int16_t owner = (int16_t)rd16(q + 13);
            if (owner < -1 || owner >= (int)vm->n_states)
                return FS_ERR_INDEX;
            if (pass) {
                fs_timer *t = &vm->timers[i];
                t->active = q[0] & 1u;
                t->periodic = (q[0] & 2u) ? 1 : 0;
                t->period = s32(rd32(q + 1));
#if FS_HAS_TIME
                t->remaining = s64(rd64(q + 5));
#else
                t->remaining = (int64_t)rd64(q + 5);
#endif
                t->owner = owner;
            }
        }
    }
    if (vm->on_timer)
        for (i = 0; i < vm->n_timers; i++)
            if (vm->timers[i].active)
                vm->on_timer(vm, (int)i, 1, (int32_t)(vm->timers[i].remaining > 0 ? vm->timers[i].remaining
                                                      : vm->timers[i].period),
                             vm->timers[i].periodic, vm->user);
#if FS_HAS_RECORD
    rec_keyframe(vm);                           /* a recording says where the run continues from */
#endif
    OBS(vm, header, (vm, 1));
    return FS_OK;
}

#if FS_HAS_RECORD
/* recording: payloads are written twice, once to count them (the frame's length
 * comes first) and once to the sink */
typedef struct {
    int tag;
    int event, ext, code;       /* POST, RESULT/XFAULT, POSTFAIL/XFAULT */
    int64_t num;                /* TICK/EXPIRED/STEPS/CLOCK */
    const fs_qentry *entry;     /* POST */
    fs_value value;             /* RESULT; XFAULT: the refused host value */
    const int *params;          /* PARAMS: the parameters changed (their values are the globals') */
    int n;
} rec_frame;

static void out_session(fs_out *o, const fs_vm *vm)
{
    unsigned i, nb = (vm->n_externs + 7u) / 8u;
    out_le(o, vm->image_hash, 4);
    out_byte(o, vm->on_timer ? 1u : 0u);
    for (i = 0; i < nb; i++) {
        unsigned b = 0, k;
        for (k = 0; k < 8 && 8 * i + k < vm->n_externs; k++)
            if (vm->bound[8 * i + k])
                b |= 1u << k;
        out_byte(o, b);
    }
    for (i = 0; i < vm->n_params; i++)          /* the parameters' values (SPEC 10.2) */
        out_value(o, vm, vm->gtypes[i], gget(vm, (int)i));
}

static void out_payload(fs_out *o, const fs_vm *vm, const rec_frame *f)
{
    out_byte(o, (unsigned)f->tag);
    switch (f->tag) {
    case TAG_START: out_session(o, vm); break;
    case TAG_POST: {
        int i, n = vm->events_tab[6 * f->event + 2];
        uint16_t types = rd16(vm->events_tab + 6 * f->event + 4);
        uint32_t mask = ev_mask(vm, f->event);
        out_varint(o, (uint64_t)f->event);
        for (i = 0; i < n; i++)
            out_value(o, vm, ptype_m(types, mask, i), qget(f->entry, i));
        break;
    }
    case TAG_POSTFAIL: out_varint(o, (uint64_t)f->code); break;
    case TAG_PARAMS: {
        int i;
        out_varint(o, (uint64_t)f->n);
        for (i = 0; i < f->n; i++) {
            out_varint(o, (uint64_t)f->params[i]);
            out_value(o, vm, vm->gtypes[f->params[i]], gget(vm, f->params[i]));
        }
        break;
    }
    case TAG_TICK: case TAG_CLOCK: out_zig(o, f->num); break;
    case TAG_EXPIRED: case TAG_STEPS: out_varint(o, (uint64_t)f->num); break;
    case TAG_RESULT:
        out_varint(o, (uint64_t)f->ext);
        out_value(o, vm, EXT(vm, f->ext)[3], f->value);
        break;
    case TAG_XFAULT:
        out_varint(o, (uint64_t)f->ext);
        out_byte(o, (unsigned)f->code);
        /* a str that was too long / didn't fit is kept (the replay can show it) */
        if ((f->code == FS_FAULT_STR_LONG || f->code == FS_FAULT_NO_STRINGS) &&
            EXT(vm, f->ext)[3] == FS_STR) {
#if FS_HAS_STR
            if (f->value.type == FS_CSTR) {
                size_t n = strlen(f->value.as.c);
                out_varint(o, n);
                out_put(o, f->value.as.c, n);
            } else
#endif
                out_value(o, vm, FS_STR, f->value);
        }
        break;
    default: break;                             /* RESET: no payload */
    }
}

static void rec_emit(fs_vm *vm, const rec_frame *f)
{
    fs_out o;
    size_t n;
    memset(&o, 0, sizeof(o));
    out_payload(&o, vm, f);
    n = o.n;
    memset(&o, 0, sizeof(o));
    o.vm = vm;
    o.sink = vm->on_record;
    out_varint(&o, n);
    out_payload(&o, vm, f);
    vm->on_record(vm, o.chunk, o.c, 1, vm->user);
}

/* a keyframe (session + snapshot): apart from out_payload, so a device that records
 * without keyframes doesn't link the snapshot code */
static void rec_keyframe(fs_vm *vm)
{
    fs_out o;
    size_t n;
    int pass;
    if (!vm->on_record)
        return;
    fs_record_flush(vm);
    n = 0;
    for (pass = 0; pass < 2; pass++) {
        memset(&o, 0, sizeof(o));
        if (pass) {
            o.vm = vm;
            o.sink = vm->on_record;
            out_varint(&o, n);
        }
        out_byte(&o, TAG_KEYFRAME);
        out_session(&o, vm);
        out_snapshot(&o, vm);
        if (!pass)
            n = o.n;
    }
    vm->on_record(vm, o.chunk, o.c, 1, vm->user);
}

void fs_record_flush(fs_vm *vm)
{
    if (vm && vm->on_record && vm->rec_steps) {
        rec_frame f;
        memset(&f, 0, sizeof(f));
        f.tag = TAG_STEPS;
        f.num = vm->rec_steps;
        vm->rec_steps = 0;
        rec_emit(vm, &f);
    }
}

/* a host input: the steps before it go first */
static void rec_input(fs_vm *vm, rec_frame *f)
{
    if (!vm->on_record)
        return;
    fs_record_flush(vm);
    rec_emit(vm, f);
}

static void rec_simple(fs_vm *vm, int tag, int64_t num, int flush)
{
    rec_frame f;
    if (!vm->on_record)
        return;
    memset(&f, 0, sizeof(f));
    f.tag = tag;
    f.num = num;
    f.code = (int)num;
    if (flush)
        rec_input(vm, &f);
    else
        rec_emit(vm, &f);
}

#else
static void rec_simple(fs_vm *vm, int tag, int64_t num, int flush)
{
    (void)vm;
    (void)tag;
    (void)num;
    (void)flush;
}

void fs_record_flush(fs_vm *vm) { (void)vm; }
#endif

int fs_record_text(const uint8_t *data, int len, int end, int *in_frame, char *out)
{
    static const char hex[] = "0123456789abcdef";
    int i, n = 0;
    if (!out)
        return 0;
    if (in_frame && !*in_frame) {
        memcpy(out, "#FS:", 4);
        n = 4;
        *in_frame = 1;
    }
    for (i = 0; data && i < len; i++) {
        out[n++] = hex[data[i] >> 4];
        out[n++] = hex[data[i] & 15];
    }
    if (end) {
        out[n++] = '\n';
        if (in_frame)
            *in_frame = 0;
    }
    out[n] = 0;
    return n;
}

void fs_set_record_sink(fs_vm *vm, fs_record_fn fn)
{
#if FS_HAS_RECORD
    if (vm) {
        vm->on_record = fn;
        vm->rec_steps = 0;
    }
#else
    (void)vm;
    (void)fn;
#endif
}

int fs_record_keyframe(fs_vm *vm)
{
    if (!vm || !vm->loaded)
        return FS_ERR_NOTLOADED;
    if (!vm_idle(vm))
        return FS_ERR_BUSY;
#if FS_HAS_RECORD
    rec_keyframe(vm);
#endif
    OBS(vm, header, (vm, 1));
    return FS_OK;
}

void fs_start(fs_vm *vm)
{
    if (!vm || !vm->loaded)
        return;
    vm->boot_pending = 1;
    vm->started = 1;
    if (vm->n_states)
        vm->pending = 0;
    rec_simple(vm, TAG_START, 0, 1);
    OBS(vm, header, (vm, 0));
}

/* record: a host input (fs_post); not for the VM's own events (raise_event, timers) */
static int post_event(fs_vm *vm, int event, const fs_value *args, int argc, int record)
{
    fs_qentry *e;
    int i, n, pc;
    uint16_t types;
    if (!vm || !vm->loaded || event < 0 || event >= vm->n_events)
        return FS_ERR_ARG;
#if FS_HAS_RECORD
    record = record && vm->on_record;
#else
    record = 0;
#endif
    pc = vm->handler >= 0 ? (int)vm->cur_pc : -1;
    if (vm->q_count >= FS_QUEUE_SIZE) {
        if (record)
            rec_simple(vm, TAG_POSTFAIL, FS_FAULT_QUEUE_FULL, 1);
        report_fault(vm, FS_FAULT_QUEUE_FULL, pc);
        return FS_ERR_FULL;
    }
    /* the entry is queued first, so the strings already copied are roots */
    e = &vm->queue[(vm->q_head + vm->q_count) % FS_QUEUE_SIZE];
    vm->q_count++;
    e->event = (uint16_t)event;
    n = vm->events_tab[6 * event + 2];          /* <= FS_MAX_EVENT_ARGS */
    types = rd16(vm->events_tab + 6 * event + 4);
    for (i = 0; i < FS_MAX_EVENT_ARGS; i++)
        qset(e, i, fs_int(0));
    for (i = 0; i < n; i++) {
        int t = ptype_m(types, ev_mask(vm, event), i), err;
        fs_value v = (args && i < argc) ? args[i] : zero_of(t), stored;
        err = host_value(vm, v, t, &stored);
        if (!err)
            qset(e, i, stored);
        if (err) {
            vm->q_count--;
            if (err == FS_FAULT_TYPE)
                return FS_ERR_ARG;
            if (record)
                rec_simple(vm, TAG_POSTFAIL, err, 1);
            report_fault(vm, err, pc);
            return FS_ERR_MEM;
        }
    }
#if FS_HAS_RECORD
    if (record) {
        rec_frame f;
        memset(&f, 0, sizeof(f));
        f.tag = TAG_POST;
        f.event = event;
        f.entry = e;
        rec_input(vm, &f);
    }
#endif
    return FS_OK;
}

int fs_post(fs_vm *vm, int event, const fs_value *args, int argc)
{
    return post_event(vm, event, args, argc, 1);
}

void fs_set_clock(fs_vm *vm, fs_clock_fn fn)
{
#if FS_HAS_TIME
    if (vm)
        vm->clock = fn;
#else
    (void)vm;
    (void)fn;
#endif
}

#define FS_REM_LIMIT ((int64_t)1 << 62)   /* keeps int64 math free of overflow */

static void timer_stop(fs_vm *vm, unsigned i)
{
    if (!vm->timers[i].active)
        return;
    vm->timers[i].active = 0;
    if (vm->on_timer)
        vm->on_timer(vm, (int)i, 0, 0, 0, vm->user);
}

void fs_set_log_handler(fs_vm *vm, fs_log_fn fn)
{
    if (vm)
        vm->on_log = fn;
}

/* '{}' slots in a log template (values.template_args) */
static int template_args(const char *t, unsigned len)
{
    unsigned i = 0;
    int n = 0;
    while (i < len) {
        if (i + 1 < len && ((t[i] == '{' && t[i + 1] == '{') || (t[i] == '}' && t[i + 1] == '}'))) {
            i += 2;
        } else if (i + 1 < len && t[i] == '{' && t[i + 1] == '}') {
            n++;
            i += 2;
        } else {
            i++;
        }
    }
    return n;
}

int fs_format_log(const fs_vm *vm, const char *tmpl, uint16_t len, const fs_value *values, int n,
                  char *buf, int size)
{
    char tmp[64];
    int out = 0, k = 0;
    unsigned i = 0;
#define LPUT(c) do { if (out < size - 1) buf[out] = (c); out++; } while (0)
    if (!buf || size <= 0 || !tmpl)
        return 0;
    while (i < len) {
        if (i + 1 < len && ((tmpl[i] == '{' && tmpl[i + 1] == '{') || (tmpl[i] == '}' && tmpl[i + 1] == '}'))) {
            LPUT(tmpl[i]);
            i += 2;
        } else if (i + 1 < len && tmpl[i] == '{' && tmpl[i + 1] == '}') {
            if (k < n) {
                const char *p = NULL;
                uint16_t pl = 0;
                int j, m;
                if (values[k].type == FS_STR) {
                    p = fs_str(vm, values[k], &pl);
                    m = p ? (int)pl : 0;
                } else {
                    m = fs_format(vm, values[k], tmp, (int)sizeof(tmp));
                    p = tmp;
                    if (m > (int)sizeof(tmp) - 1)
                        m = (int)sizeof(tmp) - 1;
                }
                for (j = 0; j < m; j++)
                    LPUT(p[j]);
            }
            k++;
            i += 2;
        } else {
            LPUT(tmpl[i]);
            i++;
        }
    }
#undef LPUT
    buf[out < size ? out : size - 1] = 0;
    return out;
}

void fs_set_timer_handler(fs_vm *vm, fs_timer_fn fn)
{
    if (vm)
        vm->on_timer = fn;
}

int fs_timer_count(const fs_vm *vm) { return vm && vm->loaded ? vm->n_timers : 0; }

const char *fs_timer_name(const fs_vm *vm, int timer)
{
    if (!vm || !vm->loaded || timer < 0 || timer >= vm->n_timers)
        return NULL;
    return fs_string(vm, rd16(vm->events_tab + 6 * rd16(vm->timers_tab + 2 * timer)), NULL);
}

int fs_timer_expired(fs_vm *vm, int timer)
{
    fs_timer *t;
    if (!vm || !vm->loaded || timer < 0 || timer >= vm->n_timers)
        return FS_ERR_ARG;
    t = &vm->timers[timer];
    if (!t->active)
        return FS_TIMER_STOPPED;
    rec_simple(vm, TAG_EXPIRED, timer, 1);
    if (!t->periodic)
        t->active = 0;
    return post_event(vm, rd16(vm->timers_tab + 2 * timer), NULL, 0, 0);
}

void fs_tick(fs_vm *vm, int32_t ms)
{
    unsigned i;
    if (!vm || !vm->loaded)
        return;
    rec_simple(vm, TAG_TICK, ms, 1);
    if (vm->on_timer)
        return;
    for (i = 0; i < vm->n_timers; i++) {
        fs_timer *t = &vm->timers[i];
        if (!t->active)
            continue;
        t->remaining -= ms;
        if (t->remaining > FS_REM_LIMIT)
            t->remaining = FS_REM_LIMIT;
        if (t->remaining < -FS_REM_LIMIT)
            t->remaining = -FS_REM_LIMIT;
        if (t->remaining <= 0) {
            post_event(vm, rd16(vm->timers_tab + 2 * i), NULL, 0, 0);
            if (t->periodic) {
                t->remaining += t->period;
                if (t->remaining <= 0)
                    t->remaining = t->period;
            } else {
                t->active = 0;
            }
        }
    }
}

/* ---- dispatch -------------------------------------------------------------------------- */
/* Handler for (state, event): the state's own handler, else the first global
 * one, else -1.  state < 0 means "no state" (only global handlers match). */
static int find_handler(const fs_vm *vm, int state, int event)
{
    int glob = -1;
    unsigned i;
    for (i = 0; i < vm->n_handlers; i++) {
        const uint8_t *h = vm->handlers_tab + 8 * i;
        uint16_t st = rd16(h);
        if (rd16(h + 2) != event)
            continue;
        if (state >= 0 && st == state)
            return (int)i;
        if (st == FS_NONE16 && glob < 0)
            glob = (int)i;
    }
    return glob;
}

static int handler_state(const fs_vm *vm, int h)
{
    uint16_t st = rd16(vm->handlers_tab + 8 * h);
    return st == FS_NONE16 ? -1 : st;
}

/* e: the queued event whose arguments start the handler, or NULL */
static void begin(fs_vm *vm, int h, const fs_qentry *e)
{
    const uint8_t *p = vm->handlers_tab + 8 * h;
    int argc = p[4], nlocals = p[5], n, i;
    n = argc > nlocals ? argc : nlocals;
    for (i = 0; i < n && i < FS_STACK_SIZE; i++)
        sset(vm, i, (e && i < argc && i < FS_MAX_EVENT_ARGS) ? qget(e, i) : fs_int(0));
    vm->sp = n;       /* may exceed FS_STACK_SIZE: see fs_vm.sp */
    vm->handler = h;
    vm->frames[0].ret_pc = -1;
    vm->frames[0].base = 0;
    vm->nframes = 1;
    vm->pc = rd16(p + 6);
    vm->steps = 0;
#if FS_HAS_RECORD
    if (vm->obs_ops) {
        fs_value a[FS_MAX_EVENT_ARGS];
        int na = argc < FS_MAX_EVENT_ARGS ? argc : FS_MAX_EVENT_ARGS;
        for (i = 0; i < na; i++)
            a[i] = e ? qget(e, i) : fs_int(0);
        OBS(vm, handler, (vm, h, a, na));
    }
#endif
}

#define OWNER_LEAVING (-2)      /* timer owner while its state is being left (see dispatch) */
#define MAX_RESULTS 16          /* RETN operand limit (the compiler allows 8) */

/* Timers of a state being left whose new state's 'on enter' did not start them again. */
static int leaving_timers(const fs_vm *vm)
{
    unsigned i;
    for (i = 0; i < vm->n_timers; i++)
        if (vm->timers[i].active && vm->timers[i].owner == OWNER_LEAVING)
            return 1;
    return 0;
}

static int dispatch(fs_vm *vm)
{
    int h;
    unsigned i;
    /* A transition marked the old state's timers OWNER_LEAVING; the new state's 'on enter'
     * has run (or there was none), so the ones it did not start again stop now. */
    for (i = 0; i < vm->n_timers; i++)
        if (vm->timers[i].active && vm->timers[i].owner == OWNER_LEAVING)
            timer_stop(vm, i);
    if (vm->boot_pending) {
        vm->boot_pending = 0;
        h = find_handler(vm, vm->n_states ? 0 : -1, EV_BOOT);   /* 'on boot' lives in the initial state */
        if (h >= 0) {
            begin(vm, h, NULL);
            return 1;
        }
    }
    if (vm->pending >= 0) {
        vm->transition = vm->pending;
        vm->pending = -1;
        if (vm->state >= 0) {
            h = find_handler(vm, vm->state, EV_EXIT);
            if (h >= 0 && handler_state(vm, h) == vm->state) {
                vm->in_exit = 1;
                begin(vm, h, NULL);
                return 1;
            }
        }
    }
    if (vm->transition >= 0) {
        /* Leaving: the old state's timers stop once the new state has been entered, unless
         * its 'on enter' starts them again (a periodic timer restarted with the same period
         * keeps running).  Before the first entry they belong to the initial state ('on boot'). */
        int old = vm->state >= 0 ? vm->state : 0;
        if (!(vm->state < 0 && vm->transition == old))
            for (i = 0; i < vm->n_timers; i++)
                if (vm->timers[i].active && vm->timers[i].owner == old)
                    vm->timers[i].owner = OWNER_LEAVING;
        vm->state = vm->transition;
        vm->transition = -1;
        OBS(vm, state, (vm));
        h = find_handler(vm, vm->state, EV_ENTER);
        if (h >= 0 && handler_state(vm, h) == vm->state)
            begin(vm, h, NULL);
        return 1;
    }
    while (vm->q_count > 0) {
        const fs_qentry *e = &vm->queue[vm->q_head];
        vm->q_head = (vm->q_head + 1) % FS_QUEUE_SIZE;
        vm->q_count--;
        h = find_handler(vm, vm->state, e->event);
        if (h >= 0) {
            /* e stays valid: nothing is queued before begin() copies args */
            begin(vm, h, e);
            return 1;
        }
    }
    return 0;
}

static void finish(fs_vm *vm)
{
    vm->handler = -1;
    vm->nframes = 0;
    vm->sp = 0;
    vm->in_exit = 0;
    if (!vm->in_check)
        OBS(vm, flush, (vm));
}

/* ---- monitor mode: the observation stream (SPEC 10.5, flowscript/observe.py) ------------- */
#if FS_HAS_RECORD
#define OBS_VERSION 2            /* 2: bool values; a refused call result is 6 (1: 5) */
enum { OBS_START = 16, OBS_KEYFRAME, OBS_STATE, OBS_GLOBALS, OBS_HANDLER, OBS_LOG, OBS_EMIT,
       OBS_CALL, OBS_FAULT };
#define OBS_RESULT_NONE    4
#define OBS_RESULT_REFUSED 6

typedef struct {
    int tag;
    int idx;                    /* HANDLER: handler, EMIT: event, CALL: extern */
    const fs_value *vals;       /* arguments, log values */
    int n;
    int level;                  /* LOG */
    const char *tmpl;           /* LOG */
    uint16_t tlen;
    int code;                   /* FAULT; CALL: the fault that refused the result (0: none) */
    int pc;                     /* FAULT */
    fs_value result;            /* CALL */
} obs_frame;

static void out_text(fs_out *o, const char *p, size_t n)
{
    out_varint(o, n);
    if (n)
        out_put(o, p, n);
}

static void out_cstr(fs_out *o, const char *p) { out_text(o, p ? p : "", p ? strlen(p) : 0); }

/* a value with its type tag (values whose type the stream does not declare) */
static void out_tagged(fs_out *o, const fs_vm *vm, fs_value v)
{
#if FS_HAS_STR
    if (v.type == FS_CSTR) {
        out_byte(o, FS_STR);
        out_cstr(o, v.as.c);
        return;
    }
#endif
    out_byte(o, v.type);
    out_value(o, vm, v.type, v);
}

/* the state and event of handler h ("" "" for none) */
static void out_where(fs_out *o, const fs_vm *vm, int h)
{
    int st;
    if (h < 0) {
        out_varint(o, 0);
        out_varint(o, 0);
        return;
    }
    st = handler_state(vm, h);
    out_cstr(o, st >= 0 ? fs_state_name(vm, st) : "");
    out_cstr(o, fs_event_name(vm, rd16(vm->handlers_tab + 8 * h + 2)));
}

static void out_obs_header(fs_out *o, const fs_vm *vm)
{
    unsigned i;
    out_byte(o, OBS_VERSION);
    out_cstr(o, fs_program_name(vm));
    out_varint(o, vm->prog_version);
    out_le(o, vm->image_hash, 4);
    out_varint(o, vm->n_globals);
    for (i = 0; i < vm->n_globals; i++)
        out_byte(o, vm->gtypes[i]);
    out_cstr(o, vm->state >= 0 ? fs_state_name(vm, vm->state) : "");
    for (i = 0; i < vm->n_globals; i++)
        out_value(o, vm, vm->gtypes[i], gget(vm, (int)i));
}

static void obs_payload(fs_out *o, const fs_vm *vm, const obs_frame *f)
{
    int i;
    out_byte(o, (unsigned)f->tag);
    switch (f->tag) {
    case OBS_START: case OBS_KEYFRAME: out_obs_header(o, vm); break;
    case OBS_STATE: out_cstr(o, fs_state_name(vm, vm->state)); break;
    case OBS_GLOBALS: {
        unsigned k, n = 0;
        for (k = 0; k < vm->n_globals; k++)
            n += (vm->obs_dirty[k >> 3] >> (k & 7)) & 1u;
        out_varint(o, n);
        for (k = 0; k < vm->n_globals; k++)
            if ((vm->obs_dirty[k >> 3] >> (k & 7)) & 1u) {
                out_varint(o, k);
                out_value(o, vm, vm->gtypes[k], gget(vm, (int)k));
            }
        break;
    }
    case OBS_HANDLER:
        out_where(o, vm, f->idx);
        out_varint(o, (uint64_t)f->n);
        for (i = 0; i < f->n; i++)
            out_tagged(o, vm, f->vals[i]);
        break;
    case OBS_LOG:
        out_byte(o, (unsigned)f->level);
        out_text(o, f->tmpl, f->tlen);
        out_varint(o, (uint64_t)f->n);
        for (i = 0; i < f->n; i++)
            out_tagged(o, vm, f->vals[i]);
        break;
    case OBS_EMIT: case OBS_CALL:
        out_cstr(o, f->tag == OBS_EMIT ? fs_event_name(vm, f->idx) : fs_extern_name(vm, f->idx));
        out_varint(o, (uint64_t)f->n);
        for (i = 0; i < f->n; i++)
            out_tagged(o, vm, f->vals[i]);
        if (f->tag == OBS_CALL) {
            int ret = EXT(vm, f->idx)[3];
            if (f->code) {
                out_byte(o, OBS_RESULT_REFUSED);
                out_varint(o, (uint64_t)f->code);
                /* a str that was too long / didn't fit is kept, as in XFAULT */
                if ((f->code == FS_FAULT_STR_LONG || f->code == FS_FAULT_NO_STRINGS) && ret == FS_STR) {
#if FS_HAS_STR
                    if (f->result.type == FS_CSTR)
                        out_cstr(o, f->result.as.c);
                    else
#endif
                        out_value(o, vm, FS_STR, f->result);
                }
            } else if (ret == FS_NONE_TYPE) {
                out_byte(o, OBS_RESULT_NONE);
            } else {
                out_tagged(o, vm, f->result);
            }
        }
        break;
    case OBS_FAULT:
        out_varint(o, (uint64_t)f->code);
        out_where(o, vm, vm->handler);
        out_zig(o, f->pc);
        break;
    default: break;
    }
}

static void obs_emit(fs_vm *vm, const obs_frame *f)
{
    fs_out o;
    size_t n;
    memset(&o, 0, sizeof(o));
    obs_payload(&o, vm, f);                     /* count */
    n = o.n;
    memset(&o, 0, sizeof(o));
    o.vm = vm;
    o.sink = vm->on_observe;
    out_varint(&o, n);
    obs_payload(&o, vm, f);
    vm->on_observe(vm, o.chunk, o.c, 1, vm->user);
}

static void obs_tag(fs_vm *vm, int tag)
{
    obs_frame f;
    memset(&f, 0, sizeof(f));
    f.tag = tag;
    obs_emit(vm, &f);
}

static void obs_header(fs_vm *vm, int keyframe)
{
    memset(vm->obs_dirty, 0, sizeof(vm->obs_dirty));
    obs_tag(vm, keyframe ? OBS_KEYFRAME : OBS_START);
}

static void obs_flush(fs_vm *vm)
{
    unsigned i, any = 0;
    for (i = 0; i < (vm->n_globals + 7u) / 8u; i++)
        any |= vm->obs_dirty[i];
    if (!any)
        return;
    obs_tag(vm, OBS_GLOBALS);
    memset(vm->obs_dirty, 0, sizeof(vm->obs_dirty));
}

static void obs_state(fs_vm *vm)
{
    obs_flush(vm);
    obs_tag(vm, OBS_STATE);
}

static void obs_handler(fs_vm *vm, int h, const fs_value *args, int n)
{
    obs_frame f;
    obs_flush(vm);
    memset(&f, 0, sizeof(f));
    f.tag = OBS_HANDLER;
    f.idx = h;
    f.vals = args;
    f.n = n;
    obs_emit(vm, &f);
}

/* a global is changed only if the value differs: floats bit for bit, strings byte for byte */
static int obs_same(const fs_vm *vm, fs_value a, fs_value b)
{
    if (a.type != b.type)
        return 0;
    switch (a.type) {
    case FS_INT: case FS_BOOL: return a.as.i == b.as.i;
#if FS_HAS_FLOAT
    case FS_FLOAT: return memcmp(&a.as.f, &b.as.f, sizeof(double)) == 0;
#endif
#if FS_HAS_TIME
    case FS_TIME: return a.as.t == b.as.t;
#endif
    case FS_STR: {
        uint16_t la = 0, lb = 0;
        const char *pa = fs_str(vm, a, &la), *pb = fs_str(vm, b, &lb);
        return pa && pb && la == lb && memcmp(pa, pb, la) == 0;
    }
    default: return 0;
    }
}

static void obs_store(fs_vm *vm, int i, fs_value v)
{
    if (!obs_same(vm, gget(vm, i), v))
        vm->obs_dirty[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static void obs_values(fs_vm *vm, int tag, int idx, const fs_value *args, int n)
{
    obs_frame f;
    memset(&f, 0, sizeof(f));
    f.tag = tag;
    f.idx = idx;
    f.vals = args;
    f.n = n;
    obs_emit(vm, &f);
}

static void obs_log(fs_vm *vm, int level, const char *t, uint16_t tl, const fs_value *args, int n)
{
    obs_frame f;
    memset(&f, 0, sizeof(f));
    f.tag = OBS_LOG;
    f.level = level;
    f.tmpl = t;
    f.tlen = tl;
    f.vals = args;
    f.n = n;
    obs_emit(vm, &f);
}

static void obs_call(fs_vm *vm, int ext, const fs_value *args, int n, fs_value result, int refused)
{
    obs_frame f;
    memset(&f, 0, sizeof(f));
    f.tag = OBS_CALL;
    f.idx = ext;
    f.vals = args;
    f.n = n;
    f.result = result;
    f.code = refused;
    obs_emit(vm, &f);
}

static void obs_fault(fs_vm *vm, int code, int pc)
{
    obs_frame f;
    memset(&f, 0, sizeof(f));
    f.tag = OBS_FAULT;
    f.code = code;
    f.pc = pc;
    obs_emit(vm, &f);
}

static const obs_ops OBS_OPS = {
    obs_header, obs_flush, obs_state, obs_handler, obs_store, obs_values, obs_log, obs_call, obs_fault
};

void fs_set_observe_sink(fs_vm *vm, fs_record_fn fn)
{
    if (vm) {
        vm->on_observe = fn;
        vm->obs_ops = fn ? &OBS_OPS : NULL;
        memset(vm->obs_dirty, 0, sizeof(vm->obs_dirty));
    }
}
#else
void fs_set_observe_sink(fs_vm *vm, fs_record_fn fn) { (void)vm; (void)fn; }
#endif

/* ---- execution --------------------------------------------------------------------------- */
/* Stack slot access; slots >= FS_STACK_SIZE are virtual int zeros (see fs_vm.sp). */
#define SLOT(i) ((i) < FS_STACK_SIZE ? cell_value(vm->stypes[(i)], vm->stack[(i)]) : fs_int(0))

#define FAULT(c) do { fault = (c); goto faulted; } while (0)
#define POP(v) do { if (vm->sp <= 0) FAULT(FS_FAULT_STACK_UNDERFLOW); \
                    vm->sp--; (v) = SLOT(vm->sp); } while (0)
#define PUSH(v) do { fs_value pv_ = (v); if (vm->sp >= FS_STACK_SIZE) FAULT(FS_FAULT_STACK_OVERFLOW); \
                     sset(vm, vm->sp++, pv_); } while (0)
#define POPINT(v) do { if (vm->sp <= 0) FAULT(FS_FAULT_STACK_UNDERFLOW); vm->sp--; \
                       if (vm->sp >= FS_STACK_SIZE) (v) = 0; \
                       else if (vm->stypes[vm->sp] != FS_INT) FAULT(FS_FAULT_TYPE); \
                       else (v) = vm->stack[vm->sp].i; } while (0)
/* a condition: a bool, or an int (non-zero: true) */
#define POPTRUTH(v) do { if (vm->sp <= 0) FAULT(FS_FAULT_STACK_UNDERFLOW); vm->sp--; \
                       if (vm->sp >= FS_STACK_SIZE) (v) = 0; \
                       else if (vm->stypes[vm->sp] != FS_INT && vm->stypes[vm->sp] != FS_BOOL) FAULT(FS_FAULT_TYPE); \
                       else (v) = vm->stack[vm->sp].i; } while (0)

/* the result of a comparison or logic operator: a bool (format 5: int 0/1) */
static fs_value truth(const fs_vm *vm, int32_t b) { return vm->bools ? fs_bool(b != 0) : fs_int(b != 0); }

/* externs take at most 16 arguments (fs_load), built-ins 6, events FS_MAX_EVENT_ARGS */
#define MAX_CALL_ARGS (FS_MAX_EVENT_ARGS > 16 ? FS_MAX_EVENT_ARGS : 16)

/* The top n values (caller checked sp >= n), left on the stack, gathered into
 * tmp (MAX_CALL_ARGS entries) as fs_values for type checks and callbacks.
 * Returns NULL if n does not fit, which only hand-crafted bytecode can cause. */
static const fs_value *arg_view(fs_vm *vm, int n, fs_value *tmp)
{
    int base = vm->sp - n, i;
    if (n > MAX_CALL_ARGS)
        return NULL;
    for (i = 0; i < n; i++)
        tmp[i] = SLOT(base + i);
    return tmp;
}

static int check_types(const fs_value *args, int n, uint32_t types, uint32_t mask)
{
    int i;
    for (i = 0; i < n; i++)
        if (args[i].type != ptype_m(types, mask, i))
            return FS_FAULT_TYPE;
    return 0;
}

static const char *sbytes(const fs_vm *vm, fs_value v, int *len)
{
    uint16_t n = 0;
    const char *p = fs_str(vm, v, &n);
    *len = n;
    return p ? p : "";
}

/* Opcode op (an arithmetic, bitwise or comparison one, not CONCAT) on two ints. */
static int int_binop(uint8_t op, int32_t x, int32_t y, int32_t *out)
{
    uint32_t ux = (uint32_t)x, uy = (uint32_t)y;
    int32_t v;
    switch (op) {
    case OP_ADD: v = s32(ux + uy); break;
    case OP_SUB: v = s32(ux - uy); break;
    case OP_MUL: v = s32(ux * uy); break;
    case OP_DIV:
        if (y == 0)
            return FS_FAULT_DIV_ZERO;
        v = (x == INT32_MIN && y == -1) ? INT32_MIN : x / y;
        break;
    case OP_MOD:
        if (y == 0)
            return FS_FAULT_DIV_ZERO;
        v = (y == -1) ? 0 : x % y;
        break;
    case OP_BAND: v = s32(ux & uy); break;
    case OP_BOR:  v = s32(ux | uy); break;
    case OP_BXOR: v = s32(ux ^ uy); break;
    case OP_SHL:  v = s32(ux << (uy & 31u)); break;
    case OP_SHR: {
        unsigned n = uy & 31u;
        /* arithmetic shift without relying on implementation-defined >> */
        v = x >= 0 ? (int32_t)((uint32_t)x >> n) : -(int32_t)((uint32_t)(-(x + 1)) >> n) - 1;
        break;
    }
    case OP_EQ: v = x == y; break;
    case OP_NE: v = x != y; break;
    case OP_LT: v = x < y; break;
    case OP_LE: v = x <= y; break;
    case OP_GT: v = x > y; break;
    default:    v = x >= y; break;
    }
    *out = v;
    return 0;
}

/* values.binary for opcode op on a and b (still on the stack). */
static int binop(fs_vm *vm, uint8_t op, fs_value a, fs_value b, fs_value *r)
{
    int cmp = op >= OP_EQ && op <= OP_GE;
    if (op == OP_CONCAT && !FS_HAS_STR)
        return FS_FAULT_BAD_OPCODE;      /* left out of this build (FS_NO_STR) */
    if (op == OP_CONCAT && !(a.type == FS_STR && b.type == FS_STR))
        return FS_FAULT_TYPE;            /* strings are joined by CONCAT, numbers by ADD */
    if (a.type == FS_BOOL && b.type == FS_BOOL && (op == OP_EQ || op == OP_NE)) {
        *r = fs_int((a.as.i == b.as.i) == (op == OP_EQ));
        return 0;
    }
    if (a.type == FS_INT && b.type == FS_INT) {
        int32_t v;
        int err = int_binop(op, a.as.i, b.as.i, &v);
        if (!err)
            *r = fs_int(v);
        return err;
    }
#if FS_HAS_FLOAT
    if (a.type == FS_FLOAT && b.type == FS_FLOAT) {
        double x = a.as.f, y = b.as.f;
        switch (op) {
        case OP_ADD: *r = fs_float(x + y); return 0;
        case OP_SUB: *r = fs_float(x - y); return 0;
        case OP_MUL: *r = fs_float(x * y); return 0;
        case OP_DIV: *r = fs_float(ieee_div(x, y)); return 0;
        case OP_MOD: *r = fs_float(fmod(x, y)); return 0;
        case OP_EQ: *r = fs_int(x == y); return 0;
        case OP_NE: *r = fs_int(x != y); return 0;
        case OP_LT: *r = fs_int(x < y); return 0;
        case OP_LE: *r = fs_int(x <= y); return 0;
        case OP_GT: *r = fs_int(x > y); return 0;
        case OP_GE: *r = fs_int(x >= y); return 0;
        default: return FS_FAULT_TYPE;
        }
    }
#endif
    if (a.type == FS_STR && b.type == FS_STR && (op == OP_CONCAT || cmp)) {
        int la, lb, c;
        const char *pa = sbytes(vm, a, &la), *pb = sbytes(vm, b, &lb);
#if FS_HAS_STR
        if (op == OP_CONCAT) {
            int err;
            fs_value s, pin[2];
            pin[0] = a;
            pin[1] = b;
            if ((err = alloc_str(vm, NULL, (size_t)(la + lb), &s, pin, 2)) != 0)
                return err;
            /* a and b are still on the stack; the collector may have moved them */
            pa = sbytes(vm, pin[0], &la);
            pb = sbytes(vm, pin[1], &lb);
            memcpy(str_data(vm, s), pa, (size_t)la);
            memcpy(str_data(vm, s) + la, pb, (size_t)lb);
            *r = s;
            return 0;
        }
#endif
        c = memcmp(pa, pb, (size_t)(la < lb ? la : lb));
        if (c == 0)
            c = la - lb;
        switch (op) {
        case OP_EQ: *r = fs_int(c == 0); break;
        case OP_NE: *r = fs_int(c != 0); break;
        case OP_LT: *r = fs_int(c < 0); break;
        case OP_LE: *r = fs_int(c <= 0); break;
        case OP_GT: *r = fs_int(c > 0); break;
        default:    *r = fs_int(c >= 0); break;
        }
        return 0;
    }
#if FS_HAS_TIME
    if (a.type == FS_TIME && b.type == FS_INT && (op == OP_ADD || op == OP_SUB)) {
        uint64_t t = (uint64_t)a.as.t, d = (uint64_t)(int64_t)b.as.i;
        *r = fs_time(s64(op == OP_ADD ? t + d : t - d));
        return 0;
    }
    if (a.type == FS_INT && b.type == FS_TIME && op == OP_ADD) {
        *r = fs_time(s64((uint64_t)b.as.t + (uint64_t)(int64_t)a.as.i));
        return 0;
    }
    if (a.type == FS_TIME && b.type == FS_TIME && (op == OP_SUB || cmp)) {
        int64_t x = a.as.t, y = b.as.t;
        if (op == OP_SUB) {
            int64_t d = s64((uint64_t)x - (uint64_t)y);
            *r = fs_int(d > INT32_MAX ? INT32_MAX : d < INT32_MIN ? INT32_MIN : (int32_t)d);
            return 0;
        }
        switch (op) {
        case OP_EQ: *r = fs_int(x == y); break;
        case OP_NE: *r = fs_int(x != y); break;
        case OP_LT: *r = fs_int(x < y); break;
        case OP_LE: *r = fs_int(x <= y); break;
        case OP_GT: *r = fs_int(x > y); break;
        default:    *r = fs_int(x >= y); break;
        }
        return 0;
    }
#endif
    return FS_FAULT_TYPE;
}

/* values.BUILTINS: parameter types by id (I int, F float, S str, T time) */
static const char *const BUILTIN_PARAMS[] = {
    "I", "S", "T", "F", "S", "I", "F", "T", "S", "III", "IIIIII", "", "T",
    "T", "T", "T", "T", "T", "T", "T", "T", "S", "SII", "SS", "I", "F",
    "II", "II", "FF", "FF", "F", "F", "F", "F", "F", "F", "FF",
    "B", "B"                                                    /* int(bool), str(bool) */
};
#define N_BUILTINS ((unsigned)(sizeof(BUILTIN_PARAMS) / sizeof(BUILTIN_PARAMS[0])))

static uint32_t builtin_types(unsigned id, int *argc, uint32_t *mask)
{
    const char *p = BUILTIN_PARAMS[id];
    uint32_t t = 0;
    int i;
    *mask = 0;
    for (i = 0; p[i]; i++) {
        if (p[i] == 'B')
            *mask |= 1u << i;
        else
            t |= (uint32_t)(p[i] == 'I' ? FS_INT : p[i] == 'F' ? FS_FLOAT : p[i] == 'S' ? FS_STR : FS_TIME) << (2 * i);
    }
    *argc = i;
    return t;
}

#if FS_HAS_STR
static int new_text(fs_vm *vm, const char *p, int n, fs_value *r)
{
    return alloc_str(vm, p, (size_t)n, r, NULL, 0);
}
#endif

/* values.call_builtin; a = arguments (still on the stack). */
/* Built-ins that need a left-out feature are not compiled in: they fall to
 * `default` and fault like an unknown id (fs_load already refuses images
 * whose feature flags ask for them). */
static int builtin(fs_vm *vm, unsigned id, const fs_value *a, fs_value *r)
{
#if FS_HAS_STR
    char tmp[48];
#endif
    int n;
    switch (id) {
#if FS_HAS_FLOAT
    case 0: *r = fs_float((double)a[0].as.i); return 0;
#if FS_HAS_TEXT
    case 1: {
        double f;
        const char *p = sbytes(vm, a[0], &n);
        if (fs_parse_float(p, (size_t)n, &f))
            return FS_FAULT_VALUE;
        *r = fs_float(f);
        return 0;
    }
#endif
#if FS_HAS_TIME
    case 2: *r = fs_float((double)a[0].as.t / 1000.0); return 0;
#endif
    case 3: {
        double x = a[0].as.f;
        if (x != x || x >= 2147483648.0 || x <= -2147483649.0)
            return FS_FAULT_VALUE;
        *r = fs_int((int32_t)x);
        return 0;
    }
#endif /* FS_HAS_FLOAT */
    case 37: *r = fs_int(a[0].as.i != 0); return 0;       /* int(bool) */
    case 4: {
        int32_t v;
        const char *p = sbytes(vm, a[0], &n);
        if (parse_i32(p, (size_t)n, &v))
            return FS_FAULT_VALUE;
        *r = fs_int(v);
        return 0;
    }
#if FS_HAS_STR
    case 5: n = fmt_i64(a[0].as.i, tmp); return new_text(vm, tmp, n, r);
    case 38: return a[0].as.i ? new_text(vm, "true", 4, r) : new_text(vm, "false", 5, r);
#if FS_HAS_FLOAT && FS_HAS_TEXT
    case 6: n = fmt_float(a[0].as.f, tmp); return new_text(vm, tmp, n, r);
#endif
#if FS_HAS_TIME && FS_HAS_TEXT
    case 7: n = fmt_time(a[0].as.t, tmp); return new_text(vm, tmp, n, r);
#endif
#endif /* FS_HAS_STR */
#if FS_HAS_TIME
#if FS_HAS_TEXT
    case 8: {
        int64_t t;
        const char *p = sbytes(vm, a[0], &n);
        if (fs_parse_time(p, (size_t)n, &t))
            return FS_FAULT_VALUE;
        *r = fs_time(t);
        return 0;
    }
#endif
    case 9: case 10: {
        int64_t t;
        if (make_time(a[0].as.i, a[1].as.i, a[2].as.i, id == 10 ? a[3].as.i : 0,
                      id == 10 ? a[4].as.i : 0, id == 10 ? a[5].as.i : 0, &t))
            return FS_FAULT_VALUE;
        *r = fs_time(t);
        return 0;
    }
    case 11: {
        int64_t ms = vm->clock ? vm->clock(vm, vm->user) : 0;
        rec_simple(vm, TAG_CLOCK, ms, 0);
        *r = fs_time(ms);
        return 0;
    }
    case 12: *r = fs_time(floor_div(a[0].as.t, DAY_MS) * DAY_MS); return 0;
    case 13: case 14: case 15: case 16: case 17: case 18: case 19: case 20: {
        int64_t f[8];
        split_time(a[0].as.t, f);
        *r = fs_int(s32((uint32_t)(uint64_t)f[id - 13]));
        return 0;
    }
#endif /* FS_HAS_TIME */
    case 21: sbytes(vm, a[0], &n); *r = fs_int(n); return 0;
#if FS_HAS_STR
    case 22: {
        int32_t start = a[1].as.i, count = a[2].as.i, end;
        const char *p = sbytes(vm, a[0], &n);
        fs_value pin = a[0];
        int err;
        if (start < 0)
            start = 0;
        if (start > n)
            start = n;
        if (count < 0)
            count = 0;
        end = count < n - start ? start + count : n;
        if ((err = alloc_str(vm, NULL, (size_t)(end - start), r, &pin, 1)) != 0)
            return err;
        p = sbytes(vm, pin, &n);            /* it may have moved */
        memcpy(str_data(vm, *r), p + start, (size_t)(end - start));
        return 0;
    }
#endif
    case 23: {
        int lb, i, found = -1;
        const char *p = sbytes(vm, a[0], &n), *q = sbytes(vm, a[1], &lb);
        for (i = 0; i + lb <= n; i++) {
            if (memcmp(p + i, q, (size_t)lb) == 0) {
                found = i;
                break;
            }
        }
        *r = fs_int(found);
        return 0;
    }
    case 24: *r = fs_int(s32(a[0].as.i < 0 ? 0u - (uint32_t)a[0].as.i : (uint32_t)a[0].as.i)); return 0;
#if FS_HAS_FLOAT
    case 25: *r = fs_float(fabs(a[0].as.f)); return 0;
#endif
    case 26: *r = fs_int(a[1].as.i < a[0].as.i ? a[1].as.i : a[0].as.i); return 0;
    case 27: *r = fs_int(a[1].as.i > a[0].as.i ? a[1].as.i : a[0].as.i); return 0;
#if FS_HAS_FLOAT
    case 28: *r = fs_float(a[1].as.f < a[0].as.f ? a[1].as.f : a[0].as.f); return 0;
    case 29: *r = fs_float(a[1].as.f > a[0].as.f ? a[1].as.f : a[0].as.f); return 0;
    case 30: *r = fs_float(floor(a[0].as.f)); return 0;
    case 31: *r = fs_float(ceil(a[0].as.f)); return 0;
    case 32: *r = fs_float(round_half_away(a[0].as.f)); return 0;
    case 33: *r = fs_float(sqrt(a[0].as.f)); return 0;
    case 34: *r = fs_float(exp(a[0].as.f)); return 0;
    case 35: *r = fs_float(log(a[0].as.f)); return 0;
    case 36: *r = fs_float(pow(a[0].as.f, a[1].as.f)); return 0;
#endif
    default: return FS_FAULT_BAD_OPCODE;
    }
}

/* Instruction length (opcode and operand) by opcode; 0 = no such opcode. */
static const uint8_t OP_LEN[OP_LOGE + 1] = {
    [OP_NOP] = 1, [OP_PUSH] = 5, [OP_PUSH8] = 2, [OP_PUSHS] = 3, [OP_POP] = 1, [OP_DUP] = 1,
    [OP_PUSHF] = 9, [OP_PUSHT] = 9, [OP_PUSHB] = 2,
    [OP_LOADG] = 3, [OP_STOREG] = 3, [OP_LOADL] = 2, [OP_STOREL] = 2,
    [OP_ADD] = 1, [OP_SUB] = 1, [OP_MUL] = 1, [OP_DIV] = 1, [OP_MOD] = 1, [OP_NEG] = 1,
    [OP_BAND] = 1, [OP_BOR] = 1, [OP_BXOR] = 1, [OP_BNOT] = 1, [OP_SHL] = 1, [OP_SHR] = 1,
    [OP_CONCAT] = 1,
    [OP_EQ] = 1, [OP_NE] = 1, [OP_LT] = 1, [OP_LE] = 1, [OP_GT] = 1, [OP_GE] = 1,
    [OP_NOT] = 1, [OP_BOOL] = 1,
    [OP_JMP] = 3, [OP_JZ] = 3, [OP_JNZ] = 3,
    [OP_CALL] = 3, [OP_RET] = 1, [OP_RET0] = 1, [OP_XCALL] = 3, [OP_BUILTIN] = 2, [OP_RETN] = 2,
    [OP_GOTO] = 3, [OP_EMIT] = 3, [OP_TSTART] = 3, [OP_TEVERY] = 3, [OP_TSTOP] = 3,
    [OP_LOGD] = 3, [OP_LOGI] = 3, [OP_LOGW] = 3, [OP_LOGE] = 3
};

/* Execute up to max (>= 1) instructions of the active handler, each one a step
 * exactly as fs_step takes it, without returning in between; stops early when
 * the handler finishes or faults.  *count = instructions executed (steps);
 * returns the result of the last one. */
static int execute(fs_vm *vm, int max, int *count)
{
    const uint8_t *code = vm->code;
    uint32_t csize = vm->code_size;
    int32_t pc, npc;
    unsigned arg, len;
    fs_value v, r;
    int32_t iv;
    int fault, err, ran = 0;
    uint8_t op;

next:
    if (ran >= max || vm->handler < 0) {
        *count = ran;
        return FS_RUNNING;
    }
    ran++;
#if FS_HAS_RECORD
    if (vm->on_record && !vm->in_check)         /* the check routine runs inside fs_set_params */
        vm->rec_steps++;
#endif
    pc = vm->pc;
    vm->cur_pc = pc;
    vm->steps++;
    if (vm->steps > FS_BUDGET)
        FAULT(FS_FAULT_BUDGET);
    if (pc < 0 || (uint32_t)pc >= csize)
        FAULT(FS_FAULT_BAD_OPCODE);
    op = code[pc];
    len = op <= OP_LOGE ? OP_LEN[op] : 0;
    if (len == 0 || (uint32_t)pc + len > csize)      /* unknown, or operand cut off */
        FAULT(FS_FAULT_BAD_OPCODE);
    arg = len == 2 ? code[pc + 1] : len == 3 ? rd16(code + pc + 1) : 0;
    npc = pc + (int32_t)len;
    vm->pc = npc;
    /* the check routine only computes: what would change the program or reach the host
     * (only in a corrupt image) faults (vm.py CHECK_FORBIDDEN) */
    if (vm->in_check && (op == OP_STOREG || op == OP_XCALL || (op >= OP_GOTO && op <= OP_LOGE) ||
                         (op == OP_BUILTIN && arg == BUILTIN_NOW)))
        FAULT(FS_FAULT_BAD_OPCODE);

    switch (op) {
    case OP_NOP:
        break;
    case OP_PUSH:
        PUSH(fs_int(s32(rd32(code + pc + 1))));
        break;
    case OP_PUSH8:
        PUSH(fs_int(arg < 0x80 ? (int32_t)arg : (int32_t)arg - 256));
        break;
    case OP_PUSHB:
        PUSH(fs_bool(arg != 0));
        break;
    case OP_PUSHF:
#if FS_HAS_FLOAT
        PUSH(fs_float(f64(rd64(code + pc + 1))));
        break;
#else
        FAULT(FS_FAULT_BAD_OPCODE);
#endif
    case OP_PUSHT:
#if FS_HAS_TIME
        PUSH(fs_time(s64(rd64(code + pc + 1))));
        break;
#else
        FAULT(FS_FAULT_BAD_OPCODE);
#endif
    case OP_PUSHS:
        if (arg >= vm->n_strings)
            FAULT(FS_FAULT_BAD_OPCODE);
        PUSH(v_str((int32_t)arg));
        break;
    case OP_POP:
        POP(v);
        (void)v;
        break;
    case OP_DUP:
        POP(v);
        PUSH(v);
        PUSH(v);
        break;
    /* Loads and stores copy the payload cell and its type tag as they are. */
    case OP_LOADG:
        if (arg >= vm->n_globals)
            FAULT(FS_FAULT_BAD_OPCODE);
        if (vm->sp >= FS_STACK_SIZE)
            FAULT(FS_FAULT_STACK_OVERFLOW);
        vm->stypes[vm->sp] = vm->gtypes[arg];
        vm->stack[vm->sp++] = vm->globals[arg];
        break;
    case OP_STOREG:
        if (arg >= vm->n_globals)
            FAULT(FS_FAULT_BAD_OPCODE);
        if (vm->sp <= 0)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        vm->sp--;
        OBS(vm, store, (vm, (int)arg, SLOT(vm->sp)));
        if (vm->sp < FS_STACK_SIZE) {
            vm->gtypes[arg] = vm->stypes[vm->sp];
            vm->globals[arg] = vm->stack[vm->sp];
        } else {
            gset(vm, (int)arg, fs_int(0));          /* a virtual slot */
        }
        break;
    case OP_LOADL: {
        int i = vm->frames[vm->nframes - 1].base + (int)arg;
        if (i >= vm->sp)
            FAULT(FS_FAULT_BAD_OPCODE);
        if (vm->sp >= FS_STACK_SIZE)
            FAULT(FS_FAULT_STACK_OVERFLOW);
        vm->stypes[vm->sp] = vm->stypes[i];         /* i < sp: a real slot */
        vm->stack[vm->sp++] = vm->stack[i];
        break;
    }
    case OP_STOREL: {
        int i;
        if (vm->sp <= 0)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        vm->sp--;
        i = vm->frames[vm->nframes - 1].base + (int)arg;
        if (i >= vm->sp)
            FAULT(FS_FAULT_BAD_OPCODE);
        if (vm->sp < FS_STACK_SIZE) {
            vm->stypes[i] = vm->stypes[vm->sp];
            vm->stack[i] = vm->stack[vm->sp];
        } else if (i < FS_STACK_SIZE) {
            sset(vm, i, fs_int(0));                  /* from a virtual slot */
        }
        break;
    }
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
    case OP_BAND: case OP_BOR: case OP_BXOR: case OP_SHL: case OP_SHR:
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_CONCAT:
        if (vm->sp < 2)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        if (vm->sp <= FS_STACK_SIZE && op != OP_CONCAT &&
            vm->stypes[vm->sp - 2] == FS_INT && vm->stypes[vm->sp - 1] == FS_INT) {
            /* two ints: the result replaces them in place */
            if ((err = int_binop(op, vm->stack[vm->sp - 2].i, vm->stack[vm->sp - 1].i, &iv)) != 0)
                FAULT(err);
            vm->sp--;
            sset(vm, vm->sp - 1, op >= OP_EQ && op <= OP_GE ? truth(vm, iv) : fs_int(iv));
            break;
        }
        /* the operands stay on the stack (string roots) until the result exists */
        if ((err = binop(vm, op, SLOT(vm->sp - 2), SLOT(vm->sp - 1), &r)) != 0)
            FAULT(err);
        if (op >= OP_EQ && op <= OP_GE)
            r = truth(vm, r.as.i);
        vm->sp -= 2;
        PUSH(r);
        break;
    case OP_NEG:
        POP(v);
        if (v.type == FS_INT)
            PUSH(fs_int(s32(0u - (uint32_t)v.as.i)));
#if FS_HAS_FLOAT
        else if (v.type == FS_FLOAT)
            PUSH(fs_float(-v.as.f));
#endif
        else
            FAULT(FS_FAULT_TYPE);
        break;
    case OP_BNOT:
        POPINT(iv);
        PUSH(fs_int(s32(~(uint32_t)iv)));
        break;
    case OP_NOT:
        POPTRUTH(iv);
        PUSH(truth(vm, iv == 0));
        break;
    case OP_BOOL:
        POPTRUTH(iv);
        PUSH(truth(vm, iv != 0));
        break;
    case OP_JMP:
        vm->pc = (int32_t)arg;   /* an out-of-range target faults on the next step */
        break;
    case OP_JZ:
        POPTRUTH(iv);
        if (iv == 0)
            vm->pc = (int32_t)arg;
        break;
    case OP_JNZ:
        POPTRUTH(iv);
        if (iv != 0)
            vm->pc = (int32_t)arg;
        break;
    case OP_CALL: {
        const uint8_t *f;
        int fargc, nlocals, base, i;
        if (arg >= vm->n_funcs)
            FAULT(FS_FAULT_BAD_OPCODE);
        f = vm->funcs_tab + 6 * arg;
        fargc = f[2];
        nlocals = f[3];
        if (vm->nframes >= FS_MAX_FRAMES)
            FAULT(FS_FAULT_CALL_DEPTH);
        base = vm->sp - fargc;
        if (base < 0)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        for (i = 0; i < nlocals - fargc; i++)
            PUSH(fs_int(0));
        vm->frames[vm->nframes].ret_pc = npc;
        vm->frames[vm->nframes].base = base;
        vm->nframes++;
        vm->pc = rd16(f + 4);
        break;
    }
    case OP_RETN: {         /* return several results, in order */
        fs_value res[MAX_RESULTS];
        const fs_frame *fr;
        int n = (int)arg, i;
        if (n > MAX_RESULTS)
            FAULT(FS_FAULT_BAD_OPCODE);
        if (vm->sp < n)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        for (i = 0; i < n; i++)
            res[i] = SLOT(vm->sp - n + i);
        vm->sp -= n;
        fr = &vm->frames[--vm->nframes];
        if (vm->sp > fr->base)
            vm->sp = fr->base;
        if (vm->nframes == 0) {
            finish(vm);
            goto done;
        }
        vm->pc = fr->ret_pc;
        for (i = 0; i < n; i++)
            PUSH(res[i]);
        break;
    }
    case OP_RET:
    case OP_RET0: {
        const fs_frame *fr;
        v = fs_int(0);
        if (op == OP_RET)
            POP(v);
        fr = &vm->frames[--vm->nframes];
        if (vm->sp > fr->base)
            vm->sp = fr->base;
        if (vm->nframes == 0) {
            vm->check_ret = value_cell(v);
            vm->check_ret_t = v.type;
            finish(vm);
            goto done;
        }
        vm->pc = fr->ret_pc;
        PUSH(v);
        break;
    }
    case OP_XCALL: {
        fs_value tmp[MAX_CALL_ARGS];
        const fs_value *args;
        const uint8_t *x;
        int xargc, ret;
        fs_extern_fn fn;
        if (arg >= vm->n_externs)
            FAULT(FS_FAULT_BAD_OPCODE);
        x = EXT(vm, arg);
        xargc = x[2];
        ret = x[3];
        if (vm->sp < xargc)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        args = arg_view(vm, xargc, tmp);
        if (!args)                   /* only reachable with virtual slots */
            FAULT(FS_FAULT_STACK_OVERFLOW);
        if ((err = check_types(args, xargc, rd32(x + 4), ext_mask(vm, (int)arg))) != 0)
            FAULT(err);
        fn = vm->bound[arg];
        if (!fn)
            FAULT(FS_FAULT_UNBOUND);
        vm->cur_extern = (int)arg;
        v = fn(vm, args, xargc, vm->user);   /* the arguments stay on the stack meanwhile */
        vm->cur_extern = -1;
        if (ret == FS_NONE_TYPE) {
            r = fs_int(0);
        } else {
            err = host_value(vm, v, ret, &r);
            args = arg_view(vm, xargc, tmp);     /* strings may have moved */
            if (err) {
#if FS_HAS_RECORD
                if (vm->on_record) {
                    rec_frame f;
                    memset(&f, 0, sizeof(f));
                    f.tag = TAG_XFAULT;
                    f.ext = (int)arg;
                    f.code = err;
                    f.value = v;
                    rec_emit(vm, &f);
                }
#endif
                OBS(vm, call, (vm, (int)arg, args, xargc, v, err));
                FAULT(err);
            }
#if FS_HAS_RECORD
            if (vm->on_record) {
                rec_frame f;
                memset(&f, 0, sizeof(f));
                f.tag = TAG_RESULT;
                f.ext = (int)arg;
                f.value = r;
                rec_emit(vm, &f);
            }
#endif
        }
        OBS(vm, call, (vm, (int)arg, args, xargc, r, 0));
        vm->sp -= xargc;
        PUSH(r);
        break;
    }
    case OP_BUILTIN: {
        fs_value tmp[MAX_CALL_ARGS];
        const fs_value *args;
        int bargc;
        uint32_t types, bmask;
        if (arg >= N_BUILTINS)
            FAULT(FS_FAULT_BAD_OPCODE);
        types = builtin_types(arg, &bargc, &bmask);
        if (vm->sp < bargc)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        args = arg_view(vm, bargc, tmp);
        if (!args)
            FAULT(FS_FAULT_STACK_OVERFLOW);
        if ((err = check_types(args, bargc, types, bmask)) != 0)
            FAULT(err);
        if ((err = builtin(vm, arg, args, &r)) != 0)
            FAULT(err);
        vm->sp -= bargc;
        PUSH(r);
        break;
    }
    case OP_GOTO:
        if (arg >= vm->n_states)
            FAULT(FS_FAULT_BAD_OPCODE);
        if (!vm->in_exit)
            vm->pending = (int)arg;
        finish(vm);
        goto done;
    case OP_EMIT: {
        fs_value tmp[MAX_CALL_ARGS], copy[FS_MAX_EVENT_ARGS];
        const fs_value *args;
        int eargc, i;
        if (arg >= vm->n_events)
            FAULT(FS_FAULT_BAD_OPCODE);
        eargc = vm->events_tab[6 * arg + 2];      /* <= FS_MAX_EVENT_ARGS */
        if (vm->sp < eargc)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        args = arg_view(vm, eargc, tmp);
        if (!args)
            FAULT(FS_FAULT_STACK_OVERFLOW);
        if ((err = check_types(args, eargc, rd16(vm->events_tab + 6 * arg + 4), ev_mask(vm, (int)arg))) != 0)
            FAULT(err);
        for (i = 0; i < eargc; i++)
            copy[i] = args[i];    /* the callback may not see stack slots change */
        OBS(vm, values, (vm, 22, (int)arg, copy, eargc));     /* OBS_EMIT */
        if (vm->on_emit)
            vm->on_emit(vm, (int)arg, copy, eargc, vm->user);
        /* queue-full is reported but does not abort the handler (as vm.py) */
        post_event(vm, (int)arg, copy, eargc, 0);
        vm->sp -= eargc;
        break;
    }
    case OP_TSTART:
    case OP_TEVERY: {
        fs_timer *t;
        if (arg >= vm->n_timers)
            FAULT(FS_FAULT_BAD_OPCODE);
        POPINT(iv);
        t = &vm->timers[arg];
        if (op == OP_TEVERY && t->active && t->periodic && t->period == iv) {
            /* already running with this period: keep it (and its phase) */
            t->owner = (int16_t)handler_state(vm, vm->handler);
            break;
        }
        t->active = 1;
        t->periodic = op == OP_TEVERY;
        t->period = iv;
        t->remaining = iv;
        t->owner = (int16_t)handler_state(vm, vm->handler);
        if (vm->on_timer)
            vm->on_timer(vm, (int)arg, 1, iv, t->periodic, vm->user);
        break;
    }
    case OP_TSTOP:
        if (arg >= vm->n_timers)
            FAULT(FS_FAULT_BAD_OPCODE);
        timer_stop(vm, arg);
        break;
    case OP_LOGD: case OP_LOGI: case OP_LOGW: case OP_LOGE: {
        fs_value tmp[MAX_CALL_ARGS];
        const fs_value *args;
        const char *t;
        uint16_t tl = 0;
        int n;
        if (arg >= vm->n_strings)
            FAULT(FS_FAULT_BAD_OPCODE);
        t = fs_string(vm, (int)arg, &tl);
        n = template_args(t, tl);
        if (n > 16)                         /* MAX_LOG_ARGS (the compiler allows 8) */
            FAULT(FS_FAULT_BAD_OPCODE);
        if (vm->sp < n)
            FAULT(FS_FAULT_STACK_UNDERFLOW);
        args = arg_view(vm, n, tmp);
        if (!args)
            FAULT(FS_FAULT_STACK_OVERFLOW);
        OBS(vm, log, (vm, op - OP_LOGD, t, tl, args, n));
        if (vm->on_log)
            vm->on_log(vm, op - OP_LOGD, t, tl, args, n, vm->user);
        vm->sp -= n;
        break;
    }
    default:
        FAULT(FS_FAULT_BAD_OPCODE);
    }
    goto next;

done:
    *count = ran;
    return FS_DONE;

faulted:
    if (vm->in_check)
        vm->check_fault = fault;               /* fs_set_params reports it as its result */
    else
        report_fault(vm, fault, (int)vm->cur_pc);
    finish(vm);
    /* pending is kept: only the initial entry queued by fs_start can be pending here */
    *count = ran;
    return FS_FAULT;
}

int fs_step(fs_vm *vm)
{
    int n;
    if (!vm || !vm->loaded)
        return FS_IDLE;
    if (vm->handler >= 0)
        return execute(vm, 1, &n);
#if FS_HAS_RECORD
    if (vm->on_record)
        vm->rec_steps++;
#endif
    if (vm->chain >= FS_MAX_CHAIN && (vm->boot_pending || vm->pending >= 0 ||
                                      vm->transition >= 0 || vm->q_count > 0 ||
                                      leaving_timers(vm))) {
        /* the script keeps itself busy (goto_state/emit loop): drop the pending work */
        vm->boot_pending = 0;
        vm->pending = vm->transition = -1;
        vm->q_head = vm->q_count = 0;
        vm->chain = 0;
        report_fault(vm, FS_FAULT_CHAIN, -1);
        OBS(vm, flush, (vm));
        return FS_IDLE;
    }
    if (dispatch(vm)) {
        vm->chain++;
        return FS_DISPATCHED;
    }
    vm->chain = 0;
    OBS(vm, flush, (vm));
    return FS_IDLE;
}

int fs_run(fs_vm *vm, int max_steps)
{
    int n = 0, k;
    while (n < max_steps) {
        if (vm && vm->loaded && vm->handler >= 0) {
            execute(vm, max_steps - n, &k);    /* the handler's instructions, a step each */
            n += k;
        } else if (fs_step(vm) == FS_IDLE) {
            break;
        } else {
            n++;
        }
    }
    return n;
}

/* ---- parameters (SPEC 4.5, 7.2) ------------------------------------------------------------ */
int fs_param_count(const fs_vm *vm) { return vm && vm->loaded ? vm->n_params : 0; }

int fs_param_id(const fs_vm *vm, const char *name)
{
    unsigned i;
    if (!vm || !vm->loaded || !name)
        return -1;
    for (i = 0; i < vm->n_params; i++)
        if (name_eq(vm, rd16(vm->params_tab + 24 * i), name))
            return (int)i;
    return -1;
}

const char *fs_param_name(const fs_vm *vm, int p)
{
    if (!vm || !vm->loaded || p < 0 || p >= vm->n_params)
        return NULL;
    return fs_string(vm, rd16(vm->params_tab + 24 * p), NULL);
}

const char *fs_param_help(const fs_vm *vm, int p)
{
    uint16_t h;
    if (!vm || !vm->loaded || p < 0 || p >= vm->n_params)
        return NULL;
    h = rd16(vm->params_tab + 24 * p + 2);
    return h == FS_NONE16 ? NULL : fs_string(vm, h, NULL);
}

int fs_param_type(const fs_vm *vm, int p)
{
    if (!vm || !vm->loaded || p < 0 || p >= vm->n_params)
        return -1;
    return vm->globals_init[9 * p];
}

fs_value fs_param(const fs_vm *vm, int p)
{
    if (!vm || !vm->loaded || p < 0 || p >= vm->n_params)
        return fs_int(0);
    return gget(vm, p);
}

/* a value of type t from its 8 bytes in the image (a global's initial value, a range bound) */
static fs_value image_value(int t, uint64_t u)
{
    switch (t) {
#if FS_HAS_FLOAT
    case FS_FLOAT: return fs_float(f64(u));
#endif
    case FS_STR:   return v_str((int32_t)u);
#if FS_HAS_TIME
    case FS_TIME:  return fs_time(s64(u));
#endif
    case FS_BOOL:  return fs_bool(u != 0);
    default:       return fs_int(s32((uint32_t)u));
    }
}

fs_value fs_param_default(const fs_vm *vm, int p)
{
    if (!vm || !vm->loaded || p < 0 || p >= vm->n_params)
        return fs_int(0);
    return image_value(vm->globals_init[9 * p], rd64(vm->globals_init + 9 * p + 1));
}

int fs_param_range(const fs_vm *vm, int p, fs_value *lo, fs_value *hi)
{
    const uint8_t *e;
    int t;
    if (!vm || !vm->loaded || p < 0 || p >= vm->n_params)
        return 0;
    e = vm->params_tab + 24 * p;
    if (!(e[4] & 1u))
        return 0;
    t = vm->globals_init[9 * p];
    if (lo)
        *lo = image_value(t, rd64(e + 8));
    if (hi)
        *hi = image_value(t, rd64(e + 16));
    return 1;
}

int fs_rule_count(const fs_vm *vm) { return vm && vm->loaded ? vm->n_rules : 0; }

const char *fs_rule_message(const fs_vm *vm, int r)
{
    if (!vm || !vm->loaded || r < 0 || r >= vm->n_rules)
        return NULL;
    return fs_string(vm, rd16(vm->rules_tab + 2 * r), NULL);
}

/* a <= b for two values of one type (int, float, time); a nan float is in no range */
static int value_le(fs_value a, fs_value b)
{
    switch (a.type) {
#if FS_HAS_FLOAT
    case FS_FLOAT: return a.as.f <= b.as.f;
#endif
#if FS_HAS_TIME
    case FS_TIME: return a.as.t <= b.as.t;
#endif
    default: return a.as.i <= b.as.i;
    }
}

/* Run the check routine on the parameters' current values: 0 if every rule holds, k > 0 if
 * rule k (1-based) is broken, -fault if it faulted.  Changes nothing else (vm.py run_check). */
static int run_check(fs_vm *vm)
{
    int32_t pc = vm->pc, cur = vm->cur_pc, steps = vm->steps;
    int n, r;
    if (vm->check == FS_NONE16)
        return 0;
    vm->in_check = 1;
    vm->check_fault = 0;
    vm->check_ret = value_cell(fs_int(0));
    vm->check_ret_t = FS_INT;
    vm->handler = vm->n_handlers;       /* running; the guards in execute() keep it unused */
    vm->sp = 0;
    vm->frames[0].ret_pc = -1;
    vm->frames[0].base = 0;
    vm->nframes = 1;
    vm->pc = vm->check;
    vm->steps = 0;
    while (vm->handler >= 0)
        execute(vm, FS_BUDGET + 1, &n);
    vm->in_check = 0;
    vm->pc = pc;
    vm->cur_pc = cur;
    vm->steps = steps;
    if (vm->check_fault)
        return -vm->check_fault;
    if (vm->check_ret_t != FS_INT)
        return -FS_FAULT_TYPE;
    r = vm->check_ret.i;
    if (r < 0 || r > (int)vm->n_rules)
        return -FS_FAULT_BAD_OPCODE;           /* a corrupt routine: no such rule */
    return r;
}

int fs_set_params(fs_vm *vm, const int *params, const fs_value *values, int n, int *why)
{
    int k, err, r, dummy;
    unsigned i;
    if (!why)
        why = &dummy;
    *why = 0;
    if (!vm || !vm->loaded || n < 0 || (n > 0 && (!params || !values)))
        return FS_ERR_ARG;
    if (vm->handler >= 0)
        return FS_ERR_BUSY;
    /* the old values are kept (roots) for a rejection; the new ones go into the globals */
    for (i = 0; i < vm->n_params; i++) {
        vm->keep[i] = vm->globals[i];
        vm->keep_t[i] = vm->gtypes[i];
    }
    vm->n_keep = vm->n_params;
    err = FS_OK;
    for (k = 0; k < n && !err; k++) {
        int p = params[k], f;
        fs_value stored;
        if (p < 0 || p >= vm->n_params) {
            *why = k;
            err = FS_ERR_ARG;
            break;
        }
        f = host_value(vm, values[k], vm->globals_init[9 * p], &stored);
        if (f == FS_FAULT_TYPE) {
            *why = k;
            err = FS_ERR_ARG;
        } else if (f) {
            *why = f;
            err = FS_ERR_MEM;
        } else {
            gset(vm, p, stored);
        }
    }
    for (k = 0; k < n && !err; k++) {
        fs_value lo, hi, v = gget(vm, params[k]);
        if (fs_param_range(vm, params[k], &lo, &hi) && !(value_le(lo, v) && value_le(v, hi))) {
            *why = params[k];
            err = FS_ERR_RANGE;
        }
    }
    if (!err) {
        r = run_check(vm);
        if (r > 0) {
            *why = r - 1;
            err = FS_ERR_RULE;
        } else if (r < 0) {
            *why = -r;
            err = FS_ERR_FAULT;
        }
    }
    if (err) {
        for (i = 0; i < vm->n_params; i++) {
            vm->globals[i] = vm->keep[i];
            vm->gtypes[i] = vm->keep_t[i];
        }
        vm->n_keep = 0;
        return err;
    }
#if FS_HAS_RECORD
    if (vm->obs_ops) {
        for (i = 0; i < vm->n_params; i++) {
            fs_value nv = gget(vm, (int)i);
            vm->globals[i] = vm->keep[i];
            vm->gtypes[i] = vm->keep_t[i];
            OBS(vm, store, (vm, (int)i, nv));
            gset(vm, (int)i, nv);
        }
        OBS(vm, flush, (vm));
    }
#endif
    vm->n_keep = 0;
#if FS_HAS_RECORD
    if (vm->on_record) {
        rec_frame f;
        memset(&f, 0, sizeof(f));
        f.tag = TAG_PARAMS;
        f.params = params;
        f.n = n;
        rec_input(vm, &f);
    }
#endif
    if (vm->started)
        post_event(vm, EV_PARAMS, NULL, 0, 0);
    return FS_OK;
}

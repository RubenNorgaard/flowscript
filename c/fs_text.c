/* fs_text: see fs_text.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "fs_text.h"

static int is_ws(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

int fst_hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

long fst_unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = strlen(s), i;
    if (n % 2 || n / 2 > cap)
        return -1;
    for (i = 0; i < n / 2; i++) {
        int h = fst_hexval((unsigned char)s[2 * i]), l = fst_hexval((unsigned char)s[2 * i + 1]);
        if (h < 0 || l < 0)
            return -1;
        out[i] = (uint8_t)(h * 16 + l);
    }
    return (long)(n / 2);
}

int fst_split_words(char *line, char **w, int max)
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
        } else if (line[i] == '{' || line[i] == '[') {    /* json: to the matching bracket */
            int level = 0;
            while (j < len) {
                if (line[j] == '"') {
                    j++;
                    while (j < len && line[j] != '"')
                        j += line[j] == '\\' ? 2 : 1;
                } else if (line[j] == '{' || line[j] == '[') {
                    level++;
                } else if ((line[j] == '}' || line[j] == ']') && --level == 0) {
                    j++;
                    break;
                }
                j++;
            }
            if (j > len)
                j = len;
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

int fst_unquote(const char *text, char *out, int size)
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
                if (i + 3 > n - 2 || fst_hexval((unsigned char)text[i + 2]) < 0 ||
                    fst_hexval((unsigned char)text[i + 3]) < 0)
                    return -1;
                v = fst_hexval((unsigned char)text[i + 2]) * 16 + fst_hexval((unsigned char)text[i + 3]);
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

int fst_parse_value(int t, const char *text, char *buf, int size, fs_value *out)
{
    switch (t) {
    case FS_BOOL:               /* (a host may give 1/0 for a bool, as in the C API) */
        if (!strcmp(text, "true") || !strcmp(text, "1"))
            *out = fs_bool(1);
        else if (!strcmp(text, "false") || !strcmp(text, "0"))
            *out = fs_bool(0);
        else
            return -1;
        return 0;
    case FS_INT: {
        int64_t v;
        if (!strcmp(text, "true") || !strcmp(text, "false")) {
            *out = fs_int(text[0] == 't');
            return 0;
        }
        if (parse_i64(text, &v) || v < INT32_MIN || v > INT32_MAX)
            return -1;
        *out = fs_int((int32_t)v);
        return 0;
    }
#if FS_HAS_FLOAT
    case FS_FLOAT: {
        double f;
        if (fs_parse_float(text, strlen(text), &f))
            return -1;
        *out = fs_float(f);
        return 0;
    }
#endif
#if FS_HAS_STR
    case FS_STR:
        if (fst_unquote(text, buf, size) < 0) {
            if ((int)strlen(text) >= size)
                return -1;
            strcpy(buf, text);
        }
        *out = fs_cstr(buf);
        return 0;
#endif
#if FS_HAS_JSON
    case FS_JSON:               /* json text, parsed by the VM (invalid text: fault 13) */
        if ((int)strlen(text) >= size)
            return -1;
        strcpy(buf, text);
        *out = fs_jsontext(buf);
        return 0;
#endif
#if FS_HAS_TIME
    case FS_TIME: {
        int64_t ms;
        if (parse_i64(text, &ms) == 0 || fs_parse_time(text, strlen(text), &ms) == 0) {
            *out = fs_time(ms);
            return 0;
        }
        return -1;
    }
#endif
    default:
        (void)buf;
        (void)size;
        return -1;
    }
}

int fst_quote(const char *s, size_t n, char *out, int size)
{
    static const char H[] = "0123456789abcdef";
    int len = 0;
    size_t i;
#define PUT(ch) do { if (len < size - 1) out[len] = (ch); len++; } while (0)
    PUT('"');
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') { PUT('\\'); PUT('"'); }
        else if (c == '\\') { PUT('\\'); PUT('\\'); }
        else if (c == '\n') { PUT('\\'); PUT('n'); }
        else if (c == '\t') { PUT('\\'); PUT('t'); }
        else if (c >= 0x20 && c < 0x7f) PUT((char)c);
        else { PUT('\\'); PUT('x'); PUT(H[c >> 4]); PUT(H[c & 15]); }
    }
    PUT('"');
#undef PUT
    if (size > 0)
        out[len < size ? len : size - 1] = 0;
    return len;
}

/* jscan.c — see jscan.h. Tolerant of malformed input: every walker stops at NUL. */
#include <string.h>
#include <stdlib.h>
#include "jscan.h"

const char *js_ws(const char *p)
{
    while (p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char *skip_str(const char *p)
{
    /* p at the opening quote */
    for (p++; *p; p++) {
        if (*p == '\\') { if (!*++p) return NULL; }
        else if (*p == '"') return p + 1;
    }
    return NULL;
}

const char *js_skip(const char *p)
{
    p = js_ws(p);
    if (!p || !*p) return NULL;
    if (*p == '"') return skip_str(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        for (; *p; p++) {
            if (*p == '"') { p = skip_str(p); if (!p) return NULL; p--; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
        }
        return NULL;
    }
    /* number / true / false / null */
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p;
}

static bool key_eq(const char *q, const char *key)
{
    /* q at opening quote of a key; keys we look up never contain escapes */
    size_t n = strlen(key);
    return !strncmp(q + 1, key, n) && q[1 + n] == '"';
}

const char *js_get(const char *obj, const char *key)
{
    const char *p = js_ws(obj);
    if (!p || *p != '{') return NULL;
    p = js_ws(p + 1);
    while (p && *p == '"') {
        bool match = key_eq(p, key);
        p = skip_str(p);
        p = js_ws(p);
        if (!p || *p != ':') return NULL;
        p = js_ws(p + 1);
        if (match) return p;
        p = js_ws(js_skip(p));
        if (!p) return NULL;
        if (*p == ',') p = js_ws(p + 1);
        else break;
    }
    return NULL;
}

void js_arr_begin(js_iter_t *it, const char *arr)
{
    const char *p = js_ws(arr);
    it->p = (p && *p == '[') ? js_ws(p + 1) : NULL;
    if (it->p && *it->p == ']') it->p = NULL;
}

const char *js_arr_next(js_iter_t *it)
{
    const char *v = it->p;
    if (!v || !*v) return NULL;
    const char *e = js_ws(js_skip(v));
    if (e && *e == ',') it->p = js_ws(e + 1);
    else it->p = NULL;
    return v;
}

int js_arr_len(const char *arr)
{
    js_iter_t it;
    int n = 0;
    js_arr_begin(&it, arr);
    while (js_arr_next(&it)) n++;
    return n;
}

const char *js_path(const char *v, const char *dotted)
{
    char seg[48];
    while (v && *dotted) {
        size_t n = strcspn(dotted, ".");
        if (n >= sizeof seg) return NULL;
        memcpy(seg, dotted, n);
        seg[n] = 0;
        dotted += n + (dotted[n] == '.');
        const char *w = js_ws(v);
        if (w && *w == '[') {
            int idx = atoi(seg);
            js_iter_t it;
            js_arr_begin(&it, w);
            v = NULL;
            for (int i = 0; i <= idx; i++) v = js_arr_next(&it);
        } else {
            v = js_get(w, seg);
        }
    }
    return v;
}

bool js_is_null(const char *v)
{
    v = js_ws(v);
    return !v || !strncmp(v, "null", 4);
}

static void put_utf8(char **o, char *end, uint32_t c)
{
    char b[4];
    int n;
    if (c < 0x80) { b[0] = (char)c; n = 1; }
    else if (c < 0x800) { b[0] = (char)(0xc0 | c >> 6); b[1] = (char)(0x80 | (c & 63)); n = 2; }
    else if (c < 0x10000) { b[0] = (char)(0xe0 | c >> 12); b[1] = (char)(0x80 | (c >> 6 & 63)); b[2] = (char)(0x80 | (c & 63)); n = 3; }
    else { b[0] = (char)(0xf0 | c >> 18); b[1] = (char)(0x80 | (c >> 12 & 63)); b[2] = (char)(0x80 | (c >> 6 & 63)); b[3] = (char)(0x80 | (c & 63)); n = 4; }
    if (*o + n > end) return;
    memcpy(*o, b, (size_t)n);
    *o += n;
}

static int hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}

int js_str(const char *v, char *out, size_t n)
{
    if (!out || !n) return -1;
    out[0] = 0;
    v = js_ws(v);
    if (!v || *v != '"') {
        /* numbers/bools: copy the raw token */
        const char *e = v ? js_skip(v) : NULL;
        if (!e || js_is_null(v)) return -1;
        size_t k = (size_t)(e - v) < n - 1 ? (size_t)(e - v) : n - 1;
        memcpy(out, v, k);
        out[k] = 0;
        return (int)k;
    }
    char *o = out, *end = out + n - 1;
    /* never cut a UTF-8 sequence in half: stop when a full char will not fit */
    for (const char *p = v + 1; *p && *p != '"'; p++) {
        if (*p == '\\') {
            p++;
            uint32_t c;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u': {
                int h = hex4(p + 1);
                if (h < 0) { *o = 0; return (int)(o - out); }
                p += 4;
                c = (uint32_t)h;
                if (c >= 0xd800 && c < 0xdc00 && p[1] == '\\' && p[2] == 'u') {
                    int l = hex4(p + 3);
                    if (l >= 0xdc00 && l < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + ((uint32_t)l - 0xdc00); p += 6; }
                }
                break;
            }
            case 0: *o = 0; return (int)(o - out);
            default: c = (uint8_t)*p; break;
            }
            put_utf8(&o, end, c);
        } else {
            unsigned char c = (unsigned char)*p;
            int len = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
            if (o + len > end) break;
            for (int i = 0; i < len && p[i]; i++) *o++ = p[i];
            p += len - 1;
        }
    }
    *o = 0;
    return (int)(o - out);
}

int64_t js_int(const char *v, int64_t def)
{
    v = js_ws(v);
    if (!v || !*v) return def;
    if (*v == '"') v++;
    if (!((*v >= '0' && *v <= '9') || *v == '-')) return def;
    bool neg = *v == '-';
    if (neg) v++;
    int64_t r = 0;
    while (*v >= '0' && *v <= '9') r = r * 10 + (*v++ - '0');
    return neg ? -r : r;
}

bool js_bool(const char *v, bool def)
{
    v = js_ws(v);
    if (!v) return def;
    if (!strncmp(v, "true", 4)) return true;
    if (!strncmp(v, "false", 5)) return false;
    return def;
}

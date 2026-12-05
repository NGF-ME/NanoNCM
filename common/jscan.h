/*
 * jscan.h — zero-allocation JSON navigation over a NUL-terminated text.
 *
 * Values are referred to by a pointer to their first character. Nothing is
 * copied until js_str()/js_num() is called, so multi-megabyte responses can
 * be walked with no heap.
 *
 *   const char *pl = js_path(body, "playlist.tracks");
 *   js_iter_t it; const char *t;
 *   for (js_arr_begin(&it, pl); (t = js_arr_next(&it)); ) {
 *       char name[128]; js_str(js_get(t, "name"), name, sizeof name);
 *       int64_t id = js_int(js_get(t, "id"), 0);
 *   }
 */
#ifndef JSCAN_H
#define JSCAN_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct { const char *p; } js_iter_t;

const char *js_ws(const char *p);                 /* skip whitespace */
const char *js_skip(const char *p);               /* past one value, NULL on error */
const char *js_get(const char *obj, const char *key);       /* member value or NULL */
const char *js_path(const char *v, const char *dotted);     /* "a.b.0.c" (numbers index arrays) */
void        js_arr_begin(js_iter_t *it, const char *arr);
const char *js_arr_next(js_iter_t *it);           /* next element or NULL */
int         js_arr_len(const char *arr);
bool        js_is_null(const char *v);
/* Copy a string value (unescaped, UTF-8) into out; returns length or -1. */
int         js_str(const char *v, char *out, size_t n);
int64_t     js_int(const char *v, int64_t def);  /* number or numeric string */
bool        js_bool(const char *v, bool def);
#endif

/* net.c — glue to NanoNET. */
#include <stdlib.h>
#include "http.h"

nanonet_api_t *g_net;

char *http_read_all(http_t *h, uint32_t max, uint32_t *out_len, int *err)
{
    uint32_t cap = h->content_length > 0 && h->content_length < max ? (uint32_t)h->content_length + 1 : 8192, n = 0;
    char *buf = malloc(cap);
    if (!buf) { if (err) *err = NN_ERR_NOMEM; return NULL; }
    for (;;) {
        if (n + 1 >= cap) {
            if (cap >= max) break;
            uint32_t nc = cap * 2 > max ? max : cap * 2;
            char *nb = realloc(buf, nc);
            if (!nb) { free(buf); if (err) *err = NN_ERR_NOMEM; return NULL; }
            buf = nb; cap = nc;
        }
        int r = http_read(h, buf + n, cap - 1 - n);
        if (r == 0) break;
        if (r < 0) { free(buf); if (err) *err = r; return NULL; }
        n += (uint32_t)r;
    }
    buf[n] = 0;
    if (out_len) *out_len = n;
    return buf;
}

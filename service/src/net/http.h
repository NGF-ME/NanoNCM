/* http.h — NanoNET's HTTP client under the names the NanoNCM code uses. */
#ifndef NCM_HTTP_H
#define NCM_HTTP_H
#include <stdlib.h>
#include "net.h"

typedef nn_http_t      http_t;
typedef nn_http_opts_t http_opts_t;

static inline http_t *http_open(const char *method, const char *url, const char *headers,
                                const void *body, uint32_t body_len, const http_opts_t *opts, int *err)
{
    return g_net->http_open(method, url, headers, body, body_len, opts, err);
}
static inline int  http_read(http_t *h, void *buf, uint32_t len) { return g_net->http_read(h, buf, len); }
static inline void http_abort(http_t *h) { g_net->http_abort(h); }
static inline void http_close(http_t *h) { g_net->http_close(h); }
/* Whole body (up to max-1 bytes) in a buffer from OUR heap (free() it). */
char *http_read_all(http_t *h, uint32_t max, uint32_t *out_len, int *err);
#endif

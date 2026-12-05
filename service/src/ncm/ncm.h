/* ncm.h — NetEase Cloud Music request layer (service-internal). */
#ifndef NCM_H
#define NCM_H
#include <stdint.h>
#include "nanoncm.h"

#define NCM_EAPI  0
#define NCM_WEAPI 1

void  ncm_init(nanoncm_api_t *api);
/* Blocking request from a service worker thread; malloc'd NUL-terminated body. */
char *ncm_request_sync(const char *uri, const char *json_params, int crypto,
                       int *http_status, uint32_t *out_len, int *err);
#endif

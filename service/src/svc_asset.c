/* svc_asset.c — read-only files loaded once per boot into the OS heap and
   shared with every app (CJK font, IME dictionary). */
#include <string.h>
#include <stdio.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "nanoncm.h"

#define MAX_ASSETS 8
#define ASSET_DIR  "/Library/NanoNCM/"

typedef struct { char name[32]; void *data; uint32_t len; } asset_t;
static asset_t s_assets[MAX_ASSETS];
static nano_mutex_t s_lock;
static volatile uint32_t s_inited;

extern nano_mutex_t *svc_fs_lock(void);

static const void *api_asset(const char *name, uint32_t *len)
{
    if (len) *len = 0;
    if (!name || strlen(name) >= sizeof s_assets[0].name || strchr(name, '/')) return NULL;
    if (nano_atomic_cas(&s_inited, 0, 1)) { nano_mutex_init(&s_lock); s_inited = 2; }
    while (s_inited != 2) nano_sleep_ms(1);
    nano_mutex_lock(&s_lock);
    const void *r = NULL;
    for (int i = 0; i < MAX_ASSETS; i++)
        if (s_assets[i].data && !strcmp(s_assets[i].name, name)) {
            r = s_assets[i].data;
            if (len) *len = s_assets[i].len;
            goto out;
        }
    for (int i = 0; i < MAX_ASSETS; i++) {
        if (s_assets[i].data) continue;
        char path[64];
        snprintf(path, sizeof path, ASSET_DIR "%s", name);
        nano_mutex_t *fs = svc_fs_lock();
        nano_mutex_lock(fs);
        uint32_t n = hb_fs_exists(path) ? hb_fs_size(path) : 0;
        void *d = n ? nano_os_alloc(n + 1) : NULL;
        uint32_t got = d ? hb_fs_read_chunked(path, d, n) : 0;
        nano_mutex_unlock(fs);
        if (!d || got != n) {
            nano_log("asset: %s %s (size %lu, read %lu)", name, d ? "short read" : "not loaded",
                     (unsigned long)n, (unsigned long)got);
            nano_os_free(d);
            break;
        }
        ((uint8_t *)d)[n] = 0;
        strcpy(s_assets[i].name, name);
        s_assets[i].len = n;
        nano_dmb();
        s_assets[i].data = d;
        nano_log("asset: %s loaded (%lu bytes, os free %lu)", name, (unsigned long)n,
                 (unsigned long)nano_os_heap_free());
        r = d;
        if (len) *len = n;
        break;
    }
out:
    nano_mutex_unlock(&s_lock);
    return r;
}

void svc_asset_fill_api(nanoncm_api_t *a) { a->asset = api_asset; }

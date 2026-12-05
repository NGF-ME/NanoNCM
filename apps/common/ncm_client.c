/* ncm_client.c — see ncm_client.h. */
#include <string.h>
#include <stdlib.h>
#include "hb_sdk.h"
#include "hb_reloc.h"
#include "nanonet_client.h"
#include "ncm_client.h"

static nanoncm_api_t *probe(uint32_t addr, uint32_t nonce)
{
    if (addr < 0x08000000u || addr >= 0x0c000000u - sizeof(nanoncm_api_t) || (addr & 3u))
        return NULL;
    nanoncm_api_t *a = (nanoncm_api_t *)(uintptr_t)addr;
    if (a->magic != NANONCM_MAGIC || a->self != a || a->nonce != nonce)
        return NULL;
    /* RAM survives a reboot: a stale image keeps a valid header, so require a
       heartbeat that is recent in this boot's clock */
    for (int i = 0; i < 20; i++) {
        uint32_t now = nano_ms(), alive = a->alive_ms;
        if (alive <= now && now - alive < 1500) return a;
        if (alive > now + 50) return NULL;
        nano_sleep_ms(25);
    }
    return NULL;
}

nanoncm_api_t *ncm_connect(const char **err)
{
    char buf[48];
    uint32_t n = hb_fs_exists(NANONCM_LOC_PATH) ? hb_fs_read(NANONCM_LOC_PATH, buf, sizeof buf - 1) : 0;
    if (n > 0) {
        buf[n] = 0;
        char *end;
        uint32_t addr = (uint32_t)strtoul(buf, &end, 16);
        uint32_t nonce = (uint32_t)strtoul(end, NULL, 16);
        nanoncm_api_t *a = probe(addr, nonce);
        if (a) {
            if (a->version < NANONCM_VERSION || a->size < sizeof(nanoncm_api_t)) {
                if (err) *err = "an older NanoNCM is running; restart the iPod";
                return NULL;
            }
            return a;
        }
    }
    nanonet_api_t *net = nanonet_connect(err);
    if (!net) return NULL;
    void *arena = NULL;
    uint32_t len = 0;
    void *entry = hb_reloc_load_file(NANONCM_PATH, &arena, &len, NULL, NULL);
    if (!entry) {
        if (err) *err = len ? "NanoNCM image invalid or out of memory" : "NanoNCM missing: " NANONCM_PATH;
        return NULL;
    }
    nanoncm_api_t *a = ((nanoncm_entry_t)entry)(0, net);
    if (!a && err) *err = "NanoNCM init failed";
    return a;
}

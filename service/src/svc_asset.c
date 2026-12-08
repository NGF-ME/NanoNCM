/* svc_asset.c — read-only files loaded once per boot into the OS heap and
   shared with every app (CJK font, IME dictionary).

   The CJK font is 1.4 MB. One block that size is often not available once
   the OS heap has been in use for a while (the app then showed every Chinese
   character as a box), so assets are kept in parts of ASSET_PART bytes and
   apps that can (asset_parts) read them in place. asset() still returns one
   block, for assets that fit in a single part. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "nanoncm.h"
#include "fobj.h"

#define MAX_ASSETS 8
#define ASSET_DIR  "/Library/NanoNCM/"
#define ASSET_PART (256u * 1024u)
#define READ_STEP  (32u * 1024u)
#define MAX_PARTS  32

typedef struct {
    char name[32];
    uint32_t len, nparts;
    void *parts[MAX_PARTS];
} asset_t;
static asset_t s_assets[MAX_ASSETS];
static nano_mutex_t s_lock;
static volatile uint32_t s_inited;

extern nano_mutex_t *svc_fs_lock(void);

static void free_parts(void **parts, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) nano_os_free(parts[i]);
}

/* the whole file into parts; the fs lock is held per read, not for the whole
   file, so the player's cache reads are not held up */
static bool load_parts(const char *path, asset_t *a)
{
    nano_mutex_t *fs = svc_fs_lock();
    nano_mutex_lock(fs);
    uint32_t n = hb_fs_exists(path) ? hb_fs_size(path) : 0;
    nano_mutex_unlock(fs);
    if (!n || n > MAX_PARTS * ASSET_PART) {
        nano_log("asset: %s missing or too big (%lu bytes)", path, (unsigned long)n);
        return false;
    }
    uint32_t np = (n + ASSET_PART - 1) / ASSET_PART;
    void *parts[MAX_PARTS] = { 0 };
    for (uint32_t i = 0; i < np; i++) {
        uint32_t k = i + 1 < np ? ASSET_PART : n - i * ASSET_PART;
        parts[i] = nano_os_alloc(k + 1);   /* +1: a NUL after the last byte */
        if (!parts[i]) {
            nano_log("asset: %s: no memory for part %lu/%lu (os free %lu, largest %lu)", path,
                     (unsigned long)i + 1, (unsigned long)np, (unsigned long)nano_os_heap_free(),
                     (unsigned long)nano_os_heap_largest());
            free_parts(parts, i);
            return false;
        }
    }
    fslot_t *f = nano_os_alloc(sizeof *f);
    if (!f) { free_parts(parts, np); return false; }
    memset(f, 0, sizeof *f);
    nano_mutex_lock(fs);
    FOBJ_OPEN(f->obj, path, 1, 0, 0x1000, 1, f->cache);
    bool ok = FOBJ_READY(f->obj) != 0;
    if (!ok) FOBJ_CLOSE(f->obj);
    nano_mutex_unlock(fs);
    bool opened = ok;
    uint32_t done = 0;
    /* exactly n bytes: the firmware reports an error, not 0, for a read that
       starts at the end of the file */
    while (ok && done < n) {
        uint32_t part = done / ASSET_PART, off = done % ASSET_PART;
        uint32_t want = n - done;
        if (want > READ_STEP) want = READ_STEP;
        if (want > ASSET_PART - off) want = ASSET_PART - off;
        uint64_t got = 0;   /* the firmware stores 64 bits here */
        nano_mutex_lock(fs);
        int rc = FOBJ_READ(f->obj, want, (uint8_t *)parts[part] + off, (uint32_t *)&got);
        nano_mutex_unlock(fs);
        if (rc != 0 || got == 0 || got > want) ok = false;
        else done += (uint32_t)got;
    }
    if (opened) {
        nano_mutex_lock(fs);
        FOBJ_CLOSE(f->obj);
        nano_mutex_unlock(fs);
    }
    nano_os_free(f);
    if (!ok || done != n) {
        nano_log("asset: %s short read (%lu of %lu)", path, (unsigned long)done, (unsigned long)n);
        free_parts(parts, np);
        return false;
    }
    ((uint8_t *)parts[np - 1])[n - (np - 1) * ASSET_PART] = 0;
    memcpy(a->parts, parts, sizeof parts);
    a->nparts = np;
    a->len = n;
    return true;
}

static asset_t *get(const char *name)
{
    if (!name || strlen(name) >= sizeof s_assets[0].name || strchr(name, '/')) return NULL;
    if (nano_atomic_cas(&s_inited, 0, 1)) { nano_mutex_init(&s_lock); s_inited = 2; }
    while (s_inited != 2) nano_sleep_ms(1);
    nano_mutex_lock(&s_lock);
    asset_t *r = NULL, *slot = NULL;
    for (int i = 0; i < MAX_ASSETS && !r; i++) {
        if (s_assets[i].nparts && !strcmp(s_assets[i].name, name)) r = &s_assets[i];
        else if (!s_assets[i].nparts && !slot) slot = &s_assets[i];
    }
    if (!r && slot) {
        char path[64];
        snprintf(path, sizeof path, ASSET_DIR "%s", name);
        uint32_t t0 = nano_ms();
        if (load_parts(path, slot)) {
            strcpy(slot->name, name);
            nano_dmb();
            r = slot;
            nano_log("asset: %s loaded (%lu bytes in %lu parts, %lu ms, os free %lu, largest %lu)", name,
                     (unsigned long)slot->len, (unsigned long)slot->nparts, (unsigned long)(nano_ms() - t0),
                     (unsigned long)nano_os_heap_free(), (unsigned long)nano_os_heap_largest());
        } else {
            memset(slot, 0, sizeof *slot);
        }
    }
    nano_mutex_unlock(&s_lock);
    return r;
}

/* one block: only for assets that fit in one part */
static const void *api_asset(const char *name, uint32_t *len)
{
    if (len) *len = 0;
    asset_t *a = get(name);
    if (!a || a->nparts != 1) return NULL;
    if (len) *len = a->len;
    return a->parts[0];
}

static const void *const *api_asset_parts(const char *name, uint32_t *len, uint32_t *part_size)
{
    if (len) *len = 0;
    if (part_size) *part_size = ASSET_PART;
    asset_t *a = get(name);
    if (!a) return NULL;
    if (len) *len = a->len;
    return (const void *const *)a->parts;
}

void svc_asset_fill_api(nanoncm_api_t *a)
{
    a->asset = api_asset;
    a->asset_parts = api_asset_parts;
}

#include <stdlib.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "svc_fs.h"

#include "net.h"

/* hb_fs is not reentrant: share NanoNET's lock so our cache/cookie writes
   never overlap its pairing-database writes. */
#define s_lock (*g_net->fs_lock())

void svc_fs_init(void) {}
nano_mutex_t *svc_fs_lock(void) { return g_net->fs_lock(); }

bool svc_fs_write(const char *path, const void *data, uint32_t len)
{
    nano_mutex_lock(&s_lock);
    bool ok = hb_fs_write(path, data, len);
    nano_mutex_unlock(&s_lock);
    if (!ok) nano_log("fs: write %s failed", path);
    return ok;
}

uint8_t *svc_fs_read_all(const char *path, uint32_t *len)
{
    uint8_t *buf = NULL;
    *len = 0;
    nano_mutex_lock(&s_lock);
    if (hb_fs_exists(path)) {
        uint32_t n = hb_fs_size(path);
        buf = malloc(n + 1);
        if (buf) {
            *len = n ? hb_fs_read(path, buf, n) : 0;
            buf[*len] = 0;
        }
    }
    nano_mutex_unlock(&s_lock);
    return buf;
}

bool svc_fs_mkdir(const char *path)
{
    nano_mutex_lock(&s_lock);
    bool ok = hb_fs_exists(path) || hb_fs_mkdir(path);
    nano_mutex_unlock(&s_lock);
    return ok;
}

bool svc_fs_remove(const char *path)
{
    nano_mutex_lock(&s_lock);
    bool ok = !hb_fs_exists(path) || hb_fs_remove(path);
    nano_mutex_unlock(&s_lock);
    return ok;
}

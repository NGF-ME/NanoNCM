/* svc_library.c — downloads and the iPod's own music library.

   Songs reach the music library through Music Sync (NanoSYNC) on the iPod
   or tools/ipod_import.py on a Mac; both list what they added in
   NCM_LIBRARY_PATH. The app asks here how many downloads are not there yet,
   and to have Music Sync add them: the request file tells Music Sync to sync
   as soon as it opens, /Apps/.autolaunch makes the NanoApps resident open it
   on the next return to the Home screen. Files go through svc_fs (the app
   must not use hb_fs while service threads do). */
#include <string.h>
#include <stdlib.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "nanoncm.h"
#include "svc_fs.h"
#include "player/cache.h"

#define AUTOLAUNCH "/Apps/.autolaunch"
#define MAX_KEPT 2000

static bool listed(const char *list, uint64_t id)
{
    for (const char *l = list; l && *l; ) {
        char *end;
        unsigned long long v = strtoull(l, &end, 10);
        if (end != l && v == id && (*end == ' ' || *end == '\t')) return true;
        l = strchr(l, '\n');
        if (l) l++;
    }
    return false;
}

static int api_dl_unsynced(void)
{
    uint64_t *ids = malloc(MAX_KEPT * sizeof *ids);
    if (!ids) return -1;
    int n = cache_kept_list(ids, MAX_KEPT), left = 0;
    uint32_t len;
    char *list = (char *)svc_fs_read_all(NCM_LIBRARY_PATH, &len);
    for (int i = 0; i < n; i++) if (!listed(list, ids[i])) left++;
    free(list);
    free(ids);
    return left;
}

static bool installed(void)
{
    nano_mutex_t *fs = svc_fs_lock();
    nano_mutex_lock(fs);
    bool ok = hb_fs_exists(NCM_MS_APP_PATH);
    nano_mutex_unlock(fs);
    return ok;
}

static int api_musicsync(int op)
{
    if (op == NCM_MS_INSTALLED) return installed();
    if (op == NCM_MS_REQUEST) {
        if (!installed()) return 0;
        bool ok = svc_fs_write(NCM_MS_REQ_PATH, "netease\n", 8) &&
                  svc_fs_write(AUTOLAUNCH, NCM_MS_SBID "\n", sizeof NCM_MS_SBID "\n" - 1);
        nano_log("library: Music Sync request %s", ok ? "written" : "failed");
        if (!ok) api_musicsync(NCM_MS_CANCEL);
        return ok;
    }
    if (op == NCM_MS_CANCEL) {
        uint32_t len;
        char *al = (char *)svc_fs_read_all(AUTOLAUNCH, &len);
        if (al && !strncmp(al, NCM_MS_SBID, sizeof NCM_MS_SBID - 1)) svc_fs_remove(AUTOLAUNCH);   /* only ours */
        free(al);
        svc_fs_remove(NCM_MS_REQ_PATH);
        return 1;
    }
    return 0;
}

void svc_library_fill_api(nanoncm_api_t *a)
{
    a->dl_unsynced = api_dl_unsynced;
    a->musicsync = api_musicsync;
}

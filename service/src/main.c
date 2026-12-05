/* main.c — NanoNCM service entry, API table, heartbeat. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "hb_sdk.h"
#include "nanoncm.h"
#include "net.h"
#include "svc.h"
#include "svc_fs.h"
void devscript_start(nanoncm_api_t *api);

static nanoncm_api_t s_api;
static volatile uint32_t s_inited;

static void heap_stats(uint32_t *used, uint32_t *peak, uint32_t *os_free, uint32_t *os_largest)
{
    unsigned long u = 0, p = 0;
    nano_malloc_stats(&u, &p, NULL);
    if (used) *used = u;
    if (peak) *peak = p;
    if (os_free) *os_free = nano_os_heap_free();
    if (os_largest) *os_largest = nano_os_heap_largest();
}

/* Above the UI task (like NanoNET's): alive_ms tells apps the service is
   running (apps/common/ncm_client.c); NanoNET's monitor reports stalls. */
static void *heartbeat(void *arg)
{
    (void)arg;
    for (uint32_t n = 0;; n++) {
        s_api.alive_ms = nano_ms();
        if (n % 300 == 0) {
            uint32_t u, p, f, l;
            heap_stats(&u, &p, &f, &l);
            nano_log("hb: nanoncm used=%lu peak=%lu os free=%lu largest=%lu", u, p, f, l);
        }
        nano_sleep_ms(100);
    }
    return NULL;
}

static void write_loc(void)
{
    char line[48];
    svc_fs_mkdir(NANONCM_DATA_DIR);
    int n = snprintf(line, sizeof line, "%08lx %08lx\n",
                     (unsigned long)(uintptr_t)&s_api, (unsigned long)s_api.nonce);
    if (!svc_fs_write(NANONCM_LOC_PATH, line, (uint32_t)n))
        nano_log("nanoncm: cannot write %s", NANONCM_LOC_PATH);
}

/* arg: the running NanoNET (nanonet_api_t *), required on the first call */
__attribute__((section(".text.entry"), used, noinline))
nanoncm_api_t *payload_entry(int op, void *arg)
{
    if (op != 0) return NULL;
    if (s_inited) return &s_api;
    nanonet_api_t *net = arg;
    if (!net || net->magic != NANONET_MAGIC || net->self != net || net->version < NANONET_VERSION
        || net->size < sizeof(nanonet_api_t))
        return NULL;
    if (!nano_atomic_cas(&s_inited, 0, 1)) return &s_api;

    g_net = net;
    nano_log_attach(net->log);           /* one shared log ring */
    nano_log("NanoNCM v%u loaded at %p on NanoNET v%lu, os heap free=%lu largest=%lu", NANONCM_VERSION,
             (void *)&s_api, (unsigned long)net->version,
             (unsigned long)nano_os_heap_free(), (unsigned long)nano_os_heap_largest());

    s_api.version = NANONCM_VERSION;
    s_api.self = &s_api;
    s_api.nonce = (uint32_t)nano_us64() ^ 0x4e434d53u;
    s_api.size = sizeof s_api;
    s_api.log = net->log;
    s_api.net = net;
    s_api.alive_ms = nano_ms();
    s_api.heap_stats = heap_stats;
    svc_fs_init();
    if (nano_thread_create_prio(heartbeat, NULL, 4096, NANO_PRIO_UI - 1) != 0)
        nano_log("nanoncm: heartbeat thread failed");
    svc_fill_api(&s_api);
    nano_dmb();
    s_api.magic = NANONCM_MAGIC;

    write_loc();
    nano_log("nanoncm: ready");
    devscript_start(&s_api);
    return &s_api;
}

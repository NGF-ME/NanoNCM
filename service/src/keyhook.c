/*
 * keyhook.c — route the side Play/Pause button (and headphone/remote keys) to
 * our player while it is playing or paused.
 *
 * Every hardware key reaches the home controller as a named event that one
 * dispatcher (0x0823e520, firmware 1.1.2) matches by strcmp: (self, name, arg).
 * arg == 0xdeadbeef is a "do you handle this?" probe; anything else performs the
 * action ("HandlePlayPause" -> 0x08240154 starts the stock Music player, which
 * then blocks launching our app). Its first 10 bytes (push.w; mov r5,r0;
 * mov r6,r1; mov r4,r2) are position independent, so we copy them into a
 * trampoline and put a 10-byte absolute jump at the entry. The patch lives in
 * RAM only: a reboot restores the stock firmware.
 */
#include <stdint.h>
#include <string.h>
#include "nano_os.h"
#include "keyhook.h"

#define A_DISPATCH 0x0823e520u
#define PROBE_ARG  0xdeadbeefu

static const uint8_t k_stock[10] = { 0x2d, 0xe9, 0xf0, 0x41, 0x05, 0x46, 0x0e, 0x46, 0x14, 0x46 };
static uint8_t s_tramp[32] __attribute__((aligned(4)));
typedef int (*dispatch_t)(void *self, const char *name, uint32_t arg, uint32_t a3);
static dispatch_t s_orig;
static keyhook_handler_t s_handler;

static void icache_invalidate(uint32_t addr, uint32_t size)
{
    register uint32_t r12 __asm__("r12") = 7;     /* firmware cache-maintenance SVC */
    register uint32_t r0 __asm__("r0") = addr;
    register uint32_t r1 __asm__("r1") = size;
    __asm__ volatile("svc #70" : "+r"(r12), "+r"(r0), "+r"(r1) : : "memory");
}

/* movw r12,#lo; movt r12,#hi; bx r12 */
static void emit_jump(uint8_t *d, uint32_t target)
{
    uint32_t lo = target & 0xffffu, hi = target >> 16, h1, h2;
    h1 = 0xf240u | (((lo >> 11) & 1u) << 10) | ((lo >> 12) & 0xfu);
    h2 = (((lo >> 8) & 7u) << 12) | (0xcu << 8) | (lo & 0xffu);
    d[0] = (uint8_t)h1; d[1] = (uint8_t)(h1 >> 8); d[2] = (uint8_t)h2; d[3] = (uint8_t)(h2 >> 8);
    h1 = 0xf2c0u | (((hi >> 11) & 1u) << 10) | ((hi >> 12) & 0xfu);
    h2 = (((hi >> 8) & 7u) << 12) | (0xcu << 8) | (hi & 0xffu);
    d[4] = (uint8_t)h1; d[5] = (uint8_t)(h1 >> 8); d[6] = (uint8_t)h2; d[7] = (uint8_t)(h2 >> 8);
    d[8] = 0x60; d[9] = 0x47;
}

static const struct { const char *name; int key; } k_keys[] = {
    { "HandlePlayPause", KEY_TOGGLE },
    { "TogglePlayPause", KEY_TOGGLE },
    { "HandlePlayPauseDoubleClick", KEY_NEXT },
    { "HandlePlayPauseTripleClick", KEY_PREV },
    { "HandleMikeyCenter", KEY_TOGGLE },
    { "HandleMikeyCenterDoubleClick", KEY_NEXT },
    { "HandleMikeyCenterTripleClick", KEY_PREV },
    { "HandleRemotePlayPause", KEY_TOGGLE },
    { "HandleAudioPlayPause", KEY_TOGGLE },
    { "HandleRemotePlay", KEY_PLAY },
    { "HandleAudioPlay", KEY_PLAY },
    { "HandleRemotePause", KEY_PAUSE },
    { "HandleAudioPause", KEY_PAUSE },
    { "HandleRemoteStop", KEY_PAUSE },
    { "HandleAudioStop", KEY_PAUSE },
    { "HandleNext", KEY_NEXT },
    { "HandleRemoteNext", KEY_NEXT },
    { "HandleAudioNext", KEY_NEXT },
    { "HandlePrevious", KEY_PREV },
    { "HandleRemotePrevious", KEY_PREV },
    { "HandleAudioPrevious", KEY_PREV },
};

__attribute__((noinline))
static int dispatch_hook(void *self, const char *name, uint32_t arg, uint32_t a3)
{
    static unsigned s_logged;
    if (arg != PROBE_ARG && name && s_logged < 200) {   /* diagnostics: every real key event */
        s_logged++;
        nano_log("keyhook: event %s arg %08lx", name, (unsigned long)arg);
    }
    if (arg != PROBE_ARG && name && s_handler) {
        /* cheap prefilter: all of ours start with "Handle"/"Toggle" */
        if (name[0] == 'H' || name[0] == 'T') {
            for (unsigned i = 0; i < sizeof k_keys / sizeof k_keys[0]; i++) {
                if (strcmp(name, k_keys[i].name)) continue;
                bool claimed = s_handler(k_keys[i].key);
                nano_log("keyhook: %s -> %s", name, claimed ? "ours" : "stock");
                if (claimed) return 1;
                break;
            }
        }
    }
    return s_orig(self, name, arg, a3);
}

bool keyhook_install(keyhook_handler_t handler)
{
    uint8_t *f = (uint8_t *)(uintptr_t)A_DISPATCH;
    s_handler = handler;
    if (s_orig) return true;
    if (memcmp(f, k_stock, sizeof k_stock)) {
        /* A previous service instance patched it (warm restart without a
           reboot) — its trampoline is gone with it, so rebuild from k_stock. */
        uint8_t probe[10];
        emit_jump(probe, 0);
        if (memcmp(f, probe, 2) || f[8] != 0x60 || f[9] != 0x47) {
            nano_log("keyhook: unexpected bytes at %08lx, not patching", (unsigned long)A_DISPATCH);
            return false;
        }
    }
    memcpy(s_tramp, k_stock, sizeof k_stock);
    emit_jump(s_tramp + 10, (A_DISPATCH + 10u) | 1u);
    icache_invalidate((uint32_t)(uintptr_t)s_tramp, sizeof s_tramp);
    s_orig = (dispatch_t)((uintptr_t)s_tramp | 1u);
    nano_dmb();
    emit_jump(f, ((uint32_t)(uintptr_t)&dispatch_hook) | 1u);
    icache_invalidate(A_DISPATCH, 16u);
    nano_log("keyhook: installed at %08lx", (unsigned long)A_DISPATCH);
    return true;
}

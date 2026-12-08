/*
 * powerhook.c — keep the iPod out of hibernation while we are playing.
 *
 * After the screen is locked the system model (firmware 1.1.2) starts a timer
 * and, about a minute later, hibernates unless something objects. Our SFX
 * audio keeps the CPU busy but does not count as "playing" for it, so the
 * audio output was shut down mid-song and came back only when the screen woke.
 *
 * The OS asks every registered ISL::IPodPowerListener before it sleeps.
 * ISL::TPodPower (singleton getter 0x0841cfc8) keeps the list:
 *   vtable +0x34 AddListener(this, listener)   +0x38 RemoveListener
 *   vtable +0x3c AND of listener slot 0  — "OK to hibernate?"  (0x0821b2aa)
 *   vtable +0x44 AND of listener slot 2(arg) — "OK to sleep now?" (0x0821a8d0)
 * The stock FM radio, voice memos and the disk-mode storage object answer
 * slot 0 with false while they are active; we do the same for slots 0 and 2
 * while a song is playing or loading. The listener vtable has eight slots:
 * 0-2 are bool queries (default true), 3-7 are notifications (default no-op).
 *
 * The service is never unloaded (it stays until reboot), so the listener is
 * registered once and never removed.
 */
#include <stdint.h>
#include "nano_os.h"
#include "powerhook.h"

#define A_PODPOWER_GET 0x0841cfc8u
#define VT_ADD_LISTENER 0x34u

static powerhook_busy_t s_busy;
static volatile uint32_t s_vetoes;

static bool busy(void) { return s_busy && s_busy(); }

static int q_ok_hibernate(void *self)
{
    (void)self;
    if (!busy()) return 1;
    if (s_vetoes++ < 20) nano_log("powerhook: hibernation vetoed (playing)");
    return 0;
}
static int q_true(void *self) { (void)self; return 1; }
static int q_ok_sleep(void *self, uint32_t arg)
{
    (void)self;
    if (!busy()) return 1;
    if (s_vetoes++ < 20) nano_log("powerhook: sleep(%lu) vetoed (playing)", (unsigned long)arg);
    return 0;
}
static void n_void(void *self) { (void)self; }

static const void *const k_vtable[8] = {
    (const void *)q_ok_hibernate, (const void *)q_true, (const void *)q_ok_sleep,
    (const void *)n_void, (const void *)n_void, (const void *)n_void,
    (const void *)n_void, (const void *)n_void,
};
static struct { const void *const *vt; uint32_t pad[3]; } s_listener = { k_vtable, { 0, 0, 0 } };

bool powerhook_install(powerhook_busy_t fn)
{
    s_busy = fn;
    static bool s_added;
    if (s_added) return true;
    typedef void *(*get_t)(void);
    typedef void (*add_t)(void *pp, void *listener);
    void *pp = ((get_t)(A_PODPOWER_GET | 1u))();
    if (!pp) { nano_log("powerhook: no TPodPower"); return false; }
    add_t add = *(add_t *)((uint8_t *)*(void **)pp + VT_ADD_LISTENER);
    nano_dmb();
    add(pp, &s_listener);
    s_added = true;
    nano_log("powerhook: listener %p added to TPodPower %p", (void *)&s_listener, pp);
    return true;
}

/* ao_sfx.c — PCM output through the OS sound-effect player.
 *
 * The SFX player plays a 0x78-byte descriptor pointing at a buffer; with format
 * code 0 the buffer is interleaved LPCM described by rate/channels/bits. A
 * descriptor's +0x54 names the next one: the player moves on to it without a gap
 * (measured: 4 x 500 ms chained = 2006 ms; play() per buffer leaves ~11 ms holes).
 *
 * We keep a ring of NB descriptors with their own buffers, fill them from
 * write(), and append each full one to the tail of the playing chain. Observed
 * descriptor state:
 *   +0x40  frame count, written when the player binds it (0 before)  -> "started"
 *   +0x48  voice pointer while bound
 *   +0x64  1 while playing, 0 once finished
 * If an append lands after the tail already finished (underrun), the chain ends
 * (the completion callback fires) and we start a new one with play().
 */
#include <string.h>
#include <stdlib.h>
#include "nano_os.h"
#include "audio_out.h"

#define SFX_CTOR      (0x08417efcu | 1u)
#define SFX_INSTANCE  (0x08417eb8u | 1u)
#define SFX_PLAY      (0x0841828cu | 1u)
typedef void *(*sfx_ctor_t)(void *self);
typedef void *(*sfx_instance_t)(void);
typedef void  (*sfx_play_t)(void *player, void *desc, void *cb, void *cbdata);

#define NB          8
#define BUF_FRAMES  6144          /* ~139 ms at 44.1 kHz; ring ~1 s, 192 KB */
#define MAX_QUEUED  (NB - 1)

typedef struct { uint8_t b[0x78]; } __attribute__((aligned(8))) desc_t;

static desc_t   s_desc[NB];
static int16_t *s_buf[NB];
static bool     s_ready;
static void    *s_player;

static int      s_head, s_count;   /* submitted, not yet reclaimed (ring order) */
static int      s_fill;            /* buffer being filled (== (head + count) % NB) */
static uint32_t s_fill_frames;
static uint32_t s_rate = 44100;
static uint32_t s_vol = 0x6000;
static bool     s_paused;
static volatile uint32_t s_chain_end;   /* completion callbacks seen */
static uint32_t s_underruns;

#define U32(i, off) (*(volatile uint32_t *)(s_desc[i].b + (off)))
#define U8(i, off)  (*(volatile uint8_t *)(s_desc[i].b + (off)))

static bool d_started(int i) { return U32(i, 0x40) != 0 || U32(i, 0x48) != 0 || U8(i, 0x64); }
static bool d_playing(int i) { return U8(i, 0x64) != 0; }
static bool d_done(int i)    { return d_started(i) && !d_playing(i) && U32(i, 0x48) == 0; }

static void on_chain_end(uint32_t voice, uint32_t data, uint32_t a2, uint32_t a3)
{
    (void)voice; (void)data; (void)a2; (void)a3;
    s_chain_end++;
}

static bool init_once(void)
{
    if (s_ready) return true;
    s_player = ((sfx_instance_t)SFX_INSTANCE)();
    if (!s_player) { nano_log("ao_sfx: no player instance"); return false; }
    for (int i = 0; i < NB; i++) {
        s_buf[i] = malloc(BUF_FRAMES * 4);
        if (!s_buf[i]) { nano_log("ao_sfx: out of memory"); return false; }
        ((sfx_ctor_t)SFX_CTOR)(s_desc[i].b);     /* once: ctor allocates a small block */
    }
    s_ready = true;
    nano_log("ao_sfx: ready, player %p", s_player);
    return true;
}

static void d_prepare(int i, uint32_t frames)
{
    uint8_t *d = s_desc[i].b;
    *(void **)(d + 0x04) = s_buf[i];
    *(void **)(d + 0x08) = s_buf[i];
    *(uint32_t *)(d + 0x0c) = frames * 4;
    d[0x10] = 0;                                  /* LPCM */
    *(uint32_t *)(d + 0x14) = s_rate;
    *(uint32_t *)(d + 0x18) = 2;
    *(uint32_t *)(d + 0x1c) = 16;
    *(uint32_t *)(d + 0x24) = s_vol;
    *(uint32_t *)(d + 0x40) = 0;
    *(uint32_t *)(d + 0x48) = 0;
    d[0x51] = 1;                                  /* play */
    d[0x52] = 0;
    *(void **)(d + 0x54) = NULL;
    d[0x64] = 0;
}

/* Drop finished buffers from the head. */
static void reap(void)
{
    while (s_count && d_done(s_head)) {
        s_head = (s_head + 1) % NB;
        s_count--;
    }
}

/* Nothing of ours is playing but buffers are queued: the chain broke. */
static void restart_if_stalled(void)
{
    reap();
    if (!s_count || s_paused) return;
    for (int k = 0; k < s_count; k++) if (d_playing((s_head + k) % NB)) return;
    if (d_started(s_head)) return;                /* finishing; reap will catch it */
    /* the player may be between two chained buffers: look again shortly */
    nano_sleep_ms(3);
    if (d_started(s_head)) return;
    s_underruns++;
    if (s_underruns <= 20 || s_underruns % 50 == 0)
        nano_log("ao_sfx: (re)start chain, %d queued, underruns %lu", s_count, (unsigned long)s_underruns);
    ((sfx_play_t)SFX_PLAY)(s_player, s_desc[s_head].b, (void *)on_chain_end, NULL);
}

static void submit(void)
{
    int i = s_fill;
    d_prepare(i, s_fill_frames);
    if (s_count) {
        int tail = (s_head + s_count - 1) % NB;
        __asm__ volatile("dmb" ::: "memory");
        *(void *volatile *)(s_desc[tail].b + 0x54) = s_desc[i].b;
        __asm__ volatile("dmb" ::: "memory");
    }
    s_count++;
    s_fill = (s_fill + 1) % NB;
    s_fill_frames = 0;
    if (s_count == 1 && !s_paused) {
        static int first = 1;
        if (first) nano_log("ao_sfx: first play, desc %p buf %p", (void *)s_desc[i].b, (void *)s_buf[i]);
        ((sfx_play_t)SFX_PLAY)(s_player, s_desc[i].b, (void *)on_chain_end, NULL);
        if (first) { first = 0; nano_log("ao_sfx: play returned, +40 %lx +48 %lx +64 %d", (unsigned long)U32(i, 0x40), (unsigned long)U32(i, 0x48), U8(i, 0x64)); }
    }
    else
        restart_if_stalled();
}

/* Wait until every queued buffer finished (or a timeout). */
static void drain(uint32_t timeout_ms)
{
    uint32_t t0 = nano_ms();
    for (;;) {
        restart_if_stalled();
        if (!s_count || nano_ms() - t0 > timeout_ms) break;
        nano_sleep_ms(5);
    }
}

/* Cut the chain after whatever is playing now and wait for it. */
static void unlink_all(void);
static void cut(void)
{
    unlink_all();
    uint32_t t0 = nano_ms();
    for (;;) {
        bool any = false;
        for (int k = 0; k < s_count; k++) if (d_playing((s_head + k) % NB)) any = true;
        if (!any || nano_ms() - t0 > 600) break;
        nano_sleep_ms(5);
    }
    s_head = s_fill;
    s_count = 0;
    s_fill_frames = 0;
}

static int o_open(uint32_t rate)
{
    if (!init_once()) return -1;
    rate = rate ? rate : 44100;
    if (rate != s_rate && s_count) {
        if (s_fill_frames) submit();
        drain(3000);
    }
    s_rate = rate;
    return 0;
}

static int o_write(const int16_t *pcm, uint32_t frames)
{
    if (!s_ready) return -1;
    uint32_t done = 0;
    while (done < frames) {
        while (s_count >= MAX_QUEUED) {
            restart_if_stalled();
            if (s_count < MAX_QUEUED) break;
            nano_sleep_ms(20);      /* ~1 s queued: no hurry, and fewer wake-ups for the UI */
        }
        uint32_t n = BUF_FRAMES - s_fill_frames;
        if (n > frames - done) n = frames - done;
        memcpy(s_buf[s_fill] + s_fill_frames * 2, pcm + done * 2, n * 4);
        s_fill_frames += n;
        done += n;
        if (s_fill_frames == BUF_FRAMES) submit();
    }
    restart_if_stalled();
    return (int)frames;
}

/* Unlink everything so playback stops after the buffer playing now. */
static void unlink_all(void)
{
    for (int k = 0; k < s_count; k++) *(void *volatile *)(s_desc[(s_head + k) % NB].b + 0x54) = NULL;
}
static void relink_all(void)
{
    for (int k = 0; k + 1 < s_count; k++)
        *(void *volatile *)(s_desc[(s_head + k) % NB].b + 0x54) = s_desc[(s_head + k + 1) % NB].b;
}

/* Pause: let the current buffer (<= ~186 ms) finish, keep the rest queued. */
static void o_pause(bool on)
{
    if (on == s_paused) return;
    s_paused = on;
    if (on) {
        unlink_all();
        uint32_t t0 = nano_ms();
        while (nano_ms() - t0 < 600) {
            bool any = false;
            for (int k = 0; k < s_count; k++) if (d_playing((s_head + k) % NB)) any = true;
            if (!any) break;
            nano_sleep_ms(5);
        }
        reap();
        /* a buffer that started but got cut keeps its "started" marks: drop it */
        while (s_count && d_started(s_head) && !d_playing(s_head)) { s_head = (s_head + 1) % NB; s_count--; }
    } else {
        relink_all();
        restart_if_stalled();
    }
}

static void o_flush(void) { cut(); }

/* End of a track: hand the partly filled buffer to the chain without waiting,
   so the next track (same rate) follows without a gap. */
static void o_close(void)
{
    if (s_ready && s_fill_frames) submit();
}

static void o_vol(int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    /* perceptual-ish curve: 0..100 -> 0..0x7fff */
    s_vol = (uint32_t)(v * v) * 0x7fffu / 10000u;
}

static uint32_t o_queued(void)
{
    reap();
    uint32_t frames = s_fill_frames;
    for (int k = 0; k < s_count; k++) {
        int i = (s_head + k) % NB;
        if (!d_started(i) || d_playing(i)) frames += U32(i, 0x0c) / 4;
    }
    return s_rate ? frames * 1000u / s_rate : 0;
}

static const audio_out_t s_ao = { "sfx", o_open, o_write, o_pause, o_flush, o_close, o_vol, o_queued };
const audio_out_t *ao_sfx(void) { return &s_ao; }

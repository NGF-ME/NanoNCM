/* ao_null.c — consumes PCM at the real playback rate without producing sound. */
#include "nano_os.h"
#include "audio_out.h"

static uint32_t s_rate = 44100;
static uint64_t s_written_us;     /* audio time handed to us */
static uint64_t s_start_us;       /* wall clock when audio time 0 played */
static bool s_paused;
static uint64_t s_pause_at;

static int o_open(uint32_t rate) { s_rate = rate ? rate : 44100; s_written_us = 0; s_start_us = nano_us64(); s_paused = false; return 0; }
static uint32_t o_queued(void)
{
    uint64_t now = s_paused ? s_pause_at : nano_us64();
    uint64_t played = now - s_start_us;
    return s_written_us > played ? (uint32_t)((s_written_us - played) / 1000u) : 0;
}
static int o_write(const int16_t *pcm, uint32_t frames)
{
    (void)pcm;
    while (o_queued() > 500 || s_paused) nano_sleep_ms(10);
    if (s_written_us < nano_us64() - s_start_us) s_written_us = nano_us64() - s_start_us;  /* underrun */
    s_written_us += (uint64_t)frames * 1000000u / s_rate;
    return (int)frames;
}
static void o_pause(bool on)
{
    if (on == s_paused) return;
    if (on) s_pause_at = nano_us64();
    else s_start_us += nano_us64() - s_pause_at;
    s_paused = on;
}
static void o_flush(void) { s_written_us = nano_us64() - s_start_us; }
static void o_close(void) {}
static void o_vol(int v) { (void)v; }

static const audio_out_t s_ao = { "null", o_open, o_write, o_pause, o_flush, o_close, o_vol, o_queued };
const audio_out_t *ao_null(void) { return &s_ao; }

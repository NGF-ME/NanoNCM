/* audio_out.h — PCM sink for the player (interleaved stereo s16). */
#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    const char *name;
    int      (*open)(uint32_t rate);                 /* 0 ok */
    /* Blocks while more than ~0.5 s is queued; returns frames accepted or <0. */
    int      (*write)(const int16_t *pcm, uint32_t frames);
    void     (*pause)(bool on);
    void     (*flush)(void);                         /* drop queued audio */
    void     (*close)(void);                         /* end of track: queue what is buffered */
    void     (*set_volume)(int vol_0_100);
    uint32_t (*queued_ms)(void);
} audio_out_t;

const audio_out_t *ao_null(void);     /* paced in real time, no sound (pipeline tests) */
const audio_out_t *ao_sfx(void);      /* OS sound-effect player, chained LPCM buffers */
#endif

/* decode.h — streaming MP3 / FLAC to interleaved s16 (built with VFP/NEON;
   the calling thread must have run hb_fpu_attach_current_task). */
#ifndef DECODE_H
#define DECODE_H
#include <stdint.h>

enum { DEC_MP3 = 0, DEC_FLAC = 1 };
typedef struct dec dec_t;
/* >0 bytes read, 0 end of stream, <0 error */
typedef int (*dec_read_fn)(void *ctx, uint8_t *buf, uint32_t n);

dec_t   *dec_open(int type, dec_read_fn rd, void *ctx);
/* Interleaved stereo s16 frames into out (max_frames * 2 samples).
   >0 frames, 0 end, <0 error. Rate/channels are valid after the first read. */
int      dec_read(dec_t *d, int16_t *out, uint32_t max_frames);
uint32_t dec_rate(dec_t *d);
uint32_t dec_bitrate(dec_t *d);      /* bits per second, 0 if unknown */
uint64_t dec_total_frames(dec_t *d); /* 0 if unknown (MP3) */
void     dec_close(dec_t *d);
#endif

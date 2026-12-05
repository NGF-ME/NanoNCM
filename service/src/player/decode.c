/* decode.c — see decode.h. */
#include <string.h>
#include <stdlib.h>
#include "nano_os.h"
#include "decode.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_FLAC_NO_WCHAR
#define DR_FLAC_NO_SIMD
#define DRFLAC_ASSERT(x) ((void)0)
#include "dr_flac.h"

#define MP3_IN 16384

struct dec {
    int type;
    dec_read_fn rd;
    void *ctx;
    bool eof;
    uint32_t rate, channels, bitrate;
    /* mp3 */
    mp3dec_t mp3;
    uint8_t *in;
    uint32_t in_len;
    int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    uint32_t pcm_pos, pcm_frames;
    /* flac */
    drflac *flac;
    int16_t *fbuf;
};

static size_t flac_read(void *u, void *out, size_t n)
{
    dec_t *d = u;
    size_t got = 0;
    while (got < n && !d->eof) {
        int r = d->rd(d->ctx, (uint8_t *)out + got, (uint32_t)(n - got));
        if (r <= 0) { d->eof = true; break; }
        got += (size_t)r;
    }
    return got;
}
static drflac_bool32 flac_seek(void *u, int off, drflac_seek_origin o)
{
    /* stream is forward-only: emulate small forward seeks by reading */
    dec_t *d = u;
    if (o != DRFLAC_SEEK_CUR || off < 0) return DRFLAC_FALSE;
    uint8_t tmp[256];
    while (off > 0) {
        size_t k = flac_read(d, tmp, off > (int)sizeof tmp ? sizeof tmp : (size_t)off);
        if (!k) return DRFLAC_FALSE;
        off -= (int)k;
    }
    return DRFLAC_TRUE;
}
static drflac_bool32 flac_tell(void *u, drflac_int64 *c) { (void)u; (void)c; return DRFLAC_FALSE; }

dec_t *dec_open(int type, dec_read_fn rd, void *ctx)
{
    dec_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->type = type; d->rd = rd; d->ctx = ctx;
    if (type == DEC_MP3) {
        d->in = malloc(MP3_IN);
        if (!d->in) { free(d); return NULL; }
        mp3dec_init(&d->mp3);
    } else {
        d->flac = drflac_open(flac_read, flac_seek, flac_tell, d, NULL);
        if (!d->flac) { free(d); return NULL; }
        d->rate = d->flac->sampleRate;
        d->channels = d->flac->channels;
        d->fbuf = malloc(4096 * d->channels * sizeof(int16_t));
        if (!d->fbuf) { drflac_close(d->flac); free(d); return NULL; }
    }
    return d;
}

static int mp3_fill(dec_t *d)
{
    if (d->eof || d->in_len == MP3_IN) return 0;
    int r = d->rd(d->ctx, d->in + d->in_len, MP3_IN - d->in_len);
    if (r <= 0) { d->eof = true; return r; }
    d->in_len += (uint32_t)r;
    return r;
}

static int mp3_next_frame(dec_t *d)
{
    for (;;) {
        if (d->in_len < MP3_IN / 2 && !d->eof) {
            int r = mp3_fill(d);
            if (r < 0) return r;
        }
        if (!d->in_len) return 0;
        mp3dec_frame_info_t fi;
        int n = mp3dec_decode_frame(&d->mp3, d->in, (int)d->in_len, d->pcm, &fi);
        if (fi.frame_bytes > 0) {
            memmove(d->in, d->in + fi.frame_bytes, d->in_len - (uint32_t)fi.frame_bytes);
            d->in_len -= (uint32_t)fi.frame_bytes;
        } else if (!d->eof) {
            /* need more data (or junk at the head) */
            if (d->in_len == MP3_IN) { d->in_len = 0; }   /* no sync in a full buffer: drop */
            int r = mp3_fill(d);
            if (r < 0) return r;
            if (r == 0 && d->eof && !d->in_len) return 0;
            continue;
        } else {
            return 0;
        }
        if (n <= 0) continue;           /* ID3 / skipped frame */
        d->rate = (uint32_t)fi.hz;
        d->channels = (uint32_t)fi.channels;
        if (fi.bitrate_kbps) d->bitrate = (uint32_t)fi.bitrate_kbps * 1000u;
        if (fi.channels == 1) {
            for (int i = n - 1; i >= 0; i--) { d->pcm[2 * i] = d->pcm[i]; d->pcm[2 * i + 1] = d->pcm[i]; }
        }
        d->pcm_pos = 0;
        d->pcm_frames = (uint32_t)n;
        return n;
    }
}

int dec_read(dec_t *d, int16_t *out, uint32_t max_frames)
{
    if (d->type == DEC_MP3) {
        uint32_t done = 0;
        while (done < max_frames) {
            if (d->pcm_pos == d->pcm_frames) {
                int r = mp3_next_frame(d);
                if (r < 0) return done ? (int)done : r;
                if (r == 0) break;
            }
            uint32_t k = d->pcm_frames - d->pcm_pos;
            if (k > max_frames - done) k = max_frames - done;
            memcpy(out + 2 * done, d->pcm + 2 * d->pcm_pos, k * 4);
            d->pcm_pos += k;
            done += k;
        }
        return (int)done;
    }
    uint32_t ch = d->channels, want = max_frames > 4096 ? 4096 : max_frames;
    drflac_uint64 n = drflac_read_pcm_frames_s16(d->flac, want, d->fbuf);
    if (!n) return 0;
    for (uint32_t i = 0; i < n; i++) {
        int16_t l = d->fbuf[i * ch], r = ch > 1 ? d->fbuf[i * ch + 1] : l;
        out[2 * i] = l;
        out[2 * i + 1] = r;
    }
    if (!d->bitrate && d->flac->totalPCMFrameCount) d->bitrate = 0;
    return (int)n;
}

uint32_t dec_rate(dec_t *d) { return d->rate; }
uint32_t dec_bitrate(dec_t *d) { return d->bitrate; }
uint64_t dec_total_frames(dec_t *d) { return d->type == DEC_FLAC ? d->flac->totalPCMFrameCount : 0; }

void dec_close(dec_t *d)
{
    if (!d) return;
    if (d->flac) drflac_close(d->flac);
    free(d->fbuf);
    free(d->in);
    free(d);
}

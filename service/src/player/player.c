/*
 * player.c — NetEase playback queue in the service, so audio keeps going
 * after the app exits. One thread: song detail -> URL (per quality level) ->
 * HTTP stream -> MP3/FLAC decode -> audio_out sink.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "nanoncm.h"
#include "http.h"
#include "ncm.h"
#include "jscan.h"
#include "decode.h"
#include "audio_out.h"
#include "player.h"
#include "cache.h"
#include "../keyhook.h"
#include "../powerhook.h"

#define MAX_QUEUE 2000

enum { C_NONE = 0, C_PLAY, C_STOP, C_NEXT, C_PREV, C_SEEK, C_END /* track finished */,
       C_HALT /* play_one: stop here and keep the error on screen */ };

static nano_mutex_t s_mx;
static nano_sem_t s_wake;
static uint64_t *s_queue;
static int s_qlen, s_qidx = -1;
static char s_level[16] = "exhigh";
static volatile int s_cmd, s_cmd_arg;
static volatile uint32_t s_seek_ms;
static volatile bool s_paused;
static int s_volume = 80;
static volatile int s_repeat = NCM_REPEAT_OFF;
static ncm_player_status_t s_st;
static http_t *volatile s_http;
static const audio_out_t *s_ao;

static void set_msg(ncm_play_state_t st, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_msg(ncm_play_state_t st, const char *fmt, ...)
{
    va_list ap;
    nano_mutex_lock(&s_mx);
    s_st.state = st;
    va_start(ap, fmt);
    vsnprintf(s_st.message, sizeof s_st.message, fmt, ap);
    va_end(ap);
    nano_mutex_unlock(&s_mx);
    nano_log("player: %s", s_st.message);
}

static void post(int cmd, int arg)
{
    s_cmd_arg = arg;
    nano_dmb();
    s_cmd = cmd;
    http_t *h = s_http;
    if (h && cmd != C_NONE) http_abort(h);
    nano_sem_post(&s_wake);
}

/* ---- metadata ---- */

static bool fetch_meta(uint64_t id, cache_meta_t *m)
{
    char params[96];
    snprintf(params, sizeof params, "{\"c\":\"[{\\\"id\\\":%llu}]\"}", (unsigned long long)id);
    int st = 0, err = 0;
    uint32_t len = 0;
    memset(m, 0, sizeof *m);
    char *b = ncm_request_sync("/api/v3/song/detail", params, NCM_EAPI, &st, &len, &err);
    if (!b) return false;
    const char *s = js_path(b, "songs.0");
    if (s) {
        js_str(js_get(s, "name"), m->title, sizeof m->title);
        js_str(js_path(s, "al.name"), m->album, sizeof m->album);
        js_iter_t it;
        const char *a;
        js_arr_begin(&it, js_get(s, "ar"));
        while ((a = js_arr_next(&it))) {
            size_t n = strlen(m->artist);
            if (n && n < sizeof m->artist - 4) { strcat(m->artist, " / "); n += 3; }
            if (n < sizeof m->artist - 1) js_str(js_get(a, "name"), m->artist + n, sizeof m->artist - n);
        }
        m->duration_ms = (uint32_t)js_int(js_get(s, "dt"), 0);
    }
    free(b);
    return s != NULL;
}

static void show_meta(const cache_meta_t *m)
{
    nano_mutex_lock(&s_mx);
    strlcpy(s_st.title, m->title, sizeof s_st.title);
    strlcpy(s_st.artist, m->artist, sizeof s_st.artist);
    strlcpy(s_st.album, m->album, sizeof s_st.album);
    if (m->duration_ms) s_st.duration_ms = m->duration_ms;
    nano_mutex_unlock(&s_mx);
}

typedef struct {
    char url[640]; char type[8]; char level[16]; uint32_t br; uint64_t size; int code;
    bool replied;           /* the API answered (false: network error) */
    bool trial;             /* only a preview clip is available */
} song_url_t;

/* Some replies carry no "type" (or an odd one) and a URL ending in ".data":
   the file's first bytes tell what it is. Left as is (and then refused by the
   cache as an unsupported format) when neither MP3 nor FLAC. */
static void sniff_type(uint64_t id, song_url_t *u)
{
    http_opts_t opts = { .timeout_ms = 15000 };
    int err = 0;
    http_t *h = http_open("GET", u->url, "Range: bytes=0-15\r\n", NULL, 0, &opts, &err);
    uint8_t b[16];
    int n = 0;
    if (h && (h->status == 200 || h->status == 206)) {
        while (n < (int)sizeof b) {
            int r = http_read(h, b + n, sizeof b - (uint32_t)n);
            if (r <= 0) break;
            n += r;
        }
    }
    const char *t = NULL;
    if (n >= 4 && !memcmp(b, "fLaC", 4)) t = "flac";
    else if (n >= 3 && !memcmp(b, "ID3", 3)) t = "mp3";
    else if (n >= 2 && b[0] == 0xff && (b[1] & 0xe0) == 0xe0 && (b[1] & 0x06) != 0) t = "mp3";   /* MPEG audio, not ADTS */
    char hex[3 * 8 + 1] = "";
    for (int i = 0; i < n && i < 8; i++) snprintf(hex + 3 * i, 4, "%02x ", b[i]);
    nano_log("player: %llu type '%s' from the API, file starts %s(%s, http %d err %d) -> %s", (unsigned long long)id,
             u->type, hex, h ? h->content_type : "", h ? h->status : 0, err, t ? t : "unsupported");
    if (h) http_close(h);
    if (t) strlcpy(u->type, t, sizeof u->type);
    else if (n >= 4) strlcpy(u->type, "?", sizeof u->type);   /* read, and not MP3 / FLAC */
    /* else: unknown still (network); "" makes a download retry later */
}

static bool fetch_url(uint64_t id, const char *level, song_url_t *u)
{
    char params[160];
    snprintf(params, sizeof params, "{\"ids\":\"[%llu]\",\"level\":\"%s\",\"encodeType\":\"flac\"}",
             (unsigned long long)id, level);
    int st = 0, err = 0;
    uint32_t len = 0;
    memset(u, 0, sizeof *u);
    char *b = ncm_request_sync("/api/song/enhance/player/url/v1", params, NCM_EAPI, &st, &len, &err);
    if (!b) return false;
    u->replied = true;
    u->code = (int)js_int(js_get(b, "code"), 0);
    const char *d = js_path(b, "data.0");
    if (d && !js_is_null(js_get(d, "url"))) {
        js_str(js_get(d, "url"), u->url, sizeof u->url);
        js_str(js_get(d, "type"), u->type, sizeof u->type);
        js_str(js_get(d, "level"), u->level, sizeof u->level);
        u->br = (uint32_t)js_int(js_get(d, "br"), 0);
        u->size = (uint64_t)js_int(js_get(d, "size"), 0);
        u->code = (int)js_int(js_get(d, "code"), u->code);
        const char *ft = js_get(d, "freeTrialInfo");
        u->trial = ft && !js_is_null(ft);
    } else if (d) {
        u->code = (int)js_int(js_get(d, "code"), u->code);
    } else {
        nano_log("player: url reply %.200s", b);
    }
    free(b);
    for (char *p = u->type; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
    if (u->url[0] && strcmp(u->type, "mp3") && strcmp(u->type, "flac")) sniff_type(id, u);
    return u->url[0] != 0;
}

/* The URL of the track that plays now. A seek restarts the track with a Range
   request; reusing this URL (CDN links stay valid for well over 10 minutes)
   spares a player/url round trip per seek: faster, and dragging the slider
   back and forth no longer fires a burst of url requests at the API. */
static struct { uint64_t id; char level[16]; uint32_t ms; song_url_t u; } s_cur_url;
#define CUR_URL_MAX_AGE_MS (10u * 60u * 1000u)

/* ---- prefetch ----------------------------------------------------------------
   While a track plays, a helper thread looks up the next one's details and URL
   (two API round trips, ~3 s) so skipping ahead starts at once. When the current
   track plays from the cache the network is idle, so the helper also downloads
   the next track into the cache; it backs off as soon as the player needs the
   network. */

typedef struct {
    uint64_t id;
    char level[16];
    cache_meta_t meta;
    bool has_meta;
    song_url_t url;
    bool has_url;
    uint32_t fetched_ms;
} prefetch_t;

static nano_mutex_t s_pf_mx;
static nano_sem_t s_pf_wake;
static prefetch_t s_pf;                    /* result (guarded by s_pf_mx) */
static volatile uint64_t s_pf_want;        /* id requested */
static volatile bool s_pf_download;        /* also download it into the cache */
static volatile bool s_net_busy;           /* the player streams from the network */
static http_t *volatile s_pf_http;
static volatile uint32_t s_pause_ms;       /* when playback last entered the paused state */

/* Downloads give the network to the player only while it actually needs it:
   not once playback has been paused for 2 s, and not after the stream has
   been received completely (s_net_busy is cleared then). */
static bool net_contended(void)
{
    if (!s_net_busy) return false;
    if (s_paused && s_st.state == NCM_PLAY_PAUSED && nano_ms() - s_pause_ms >= 2000u) return false;
    return true;
}

static void pf_request(uint64_t id, bool download)
{
    if (!id) return;
    if (s_pf_want == id && (!download || s_pf_download)) return;
    s_pf_download = download;
    nano_dmb();
    s_pf_want = id;
    nano_sem_post(&s_pf_wake);
}

/* Take a prefetched result for `id` at `level` if it is fresh (URLs expire in 20 min). */
static bool pf_take(uint64_t id, const char *level, cache_meta_t *meta, bool *has_meta, song_url_t *u)
{
    bool got_url = false;
    nano_mutex_lock(&s_pf_mx);
    if (s_pf.id == id && s_pf.fetched_ms && nano_ms() - s_pf.fetched_ms < 15u * 60u * 1000u) {
        if (s_pf.has_meta) { *meta = s_pf.meta; *has_meta = true; }
        if (s_pf.has_url && !strcmp(s_pf.level, level)) { *u = s_pf.url; got_url = true; }
    }
    nano_mutex_unlock(&s_pf_mx);
    return got_url;
}

static void pf_download(uint64_t id, const song_url_t *u, const cache_meta_t *meta)
{
    if (!u->size || u->size > 0xffffffffu) return;
    cache_wr_t *w = cache_write_begin(id, u->level, u->type, (uint32_t)u->size, 1, false, meta, NULL);
    if (!w) return;
    http_opts_t opts = { .timeout_ms = 15000 };
    int err = 0;
    http_t *h = http_open("GET", u->url, NULL, NULL, 0, &opts, &err);
    if (!h || h->status != 200) { if (h) http_close(h); cache_write_end(w, NULL); return; }
    s_pf_http = h;
    uint8_t *buf = malloc(16384);
    bool ok = buf != NULL;
    uint32_t t0 = nano_ms();
    while (ok && !s_net_busy && s_pf_want == id) {
        int r = http_read(h, buf, 16384);
        if (r == 0) break;
        if (r < 0 || !cache_write(w, buf, (uint32_t)r)) ok = false;
    }
    s_pf_http = NULL;
    free(buf);
    http_close(h);
    bool complete = ok && cache_written(w) == (uint32_t)u->size;
    if (complete) nano_log("prefetch: %llu cached in %lu ms", (unsigned long long)id, (unsigned long)(nano_ms() - t0));
    else nano_log("prefetch: %llu download stopped at %lu/%llu", (unsigned long long)id,
                  (unsigned long)cache_written(w), (unsigned long long)u->size);
    cache_write_end(w, complete ? meta : NULL);
}

/* ---- downloads ---------------------------------------------------------------
   A queue of songs fetched one at a time into the cache as "kept" entries
   (never evicted). Finished items leave the queue (they are listed by
   dl_list); paused and failed ones stay until resumed or cancelled.

   Two ways to save a song:
   - the player's own stream: a song that plays from the network is written to
     the cache as it streams (the "tee"); when the song is in the queue the
     tee is stored as a download, so nothing is fetched twice and a song the
     player is streaming is never requested in parallel;
   - the download thread, for everything else. It gives the network to the
     player while it streams (net_contended) but keeps its file open, and
     carries on from the same byte with an HTTP Range request afterwards. */
#define DL_MAX 1000
#define DLF_META_TRIED 0x80      /* internal: title lookup attempted */
static nano_mutex_t s_dl_mx;
static nano_sem_t s_dl_wake;
static ncm_dl_item_t *s_dq;       /* guarded by s_dl_mx */
static int s_dq_n, s_dq_cap;
static volatile uint64_t s_dl_cur;
static volatile uint32_t s_dl_done, s_dl_gen;
static volatile uint32_t s_dl_started;
/* the player's tee */
static volatile uint64_t s_tee_id;
static volatile uint32_t s_tee_got, s_tee_total;

static int dq_find(uint64_t id)
{
    for (int i = 0; i < s_dq_n; i++) if (s_dq[i].id == id) return i;
    return -1;
}
static void dq_remove(int i)
{
    memmove(&s_dq[i], &s_dq[i + 1], (size_t)(s_dq_n - i - 1) * sizeof *s_dq);
    s_dq_n--;
    s_dl_gen++;
}

/* The song is queued (and not paused / failed). */
static bool dl_wanted(uint64_t id)
{
    if (!s_dl_started || !id) return false;
    nano_mutex_lock(&s_dl_mx);
    int i = dq_find(id);
    bool r = i >= 0 && (s_dq[i].state == NCM_DL_QUEUED || s_dq[i].state == NCM_DL_ACTIVE);
    nano_mutex_unlock(&s_dl_mx);
    return r;
}

/* The player's tee of `id` ended: done if it was stored as a download. */
static void dl_tee_finished(uint64_t id)
{
    if (!s_dl_started) return;
    bool kept = cache_is_kept(id);
    nano_mutex_lock(&s_dl_mx);
    int i = dq_find(id);
    if (i >= 0) {
        if (kept) {
            nano_log("download: %llu saved from the playback stream", (unsigned long long)id);
            dq_remove(i);
            s_dl_done++;
        } else {
            s_dq[i].flags &= (uint8_t)~NCM_DLF_VIA_PLAYER;
            s_dq[i].got = 0;
            s_dl_gen++;
        }
    }
    nano_mutex_unlock(&s_dl_mx);
    nano_sem_post(&s_dl_wake);
}

/* State of `id` as the thread sees it: -1 when it left the queue. */
static int dq_state(uint64_t id)
{
    nano_mutex_lock(&s_dl_mx);
    int i = dq_find(id);
    int st = i >= 0 ? s_dq[i].state : -1;
    nano_mutex_unlock(&s_dl_mx);
    return st;
}
static void dq_progress(uint64_t id, uint32_t got, uint32_t total, uint8_t set, uint8_t clear)
{
    nano_mutex_lock(&s_dl_mx);
    int i = dq_find(id);
    if (i >= 0) {
        s_dq[i].got = got;
        s_dq[i].total = total;
        uint8_t f = (uint8_t)((s_dq[i].flags | set) & ~clear);
        if (f != s_dq[i].flags) { s_dq[i].flags = f; s_dl_gen++; }
    }
    nano_mutex_unlock(&s_dl_mx);
}
static void dq_titles(uint64_t id, const char *title, const char *artist)
{
    nano_mutex_lock(&s_dl_mx);
    int i = dq_find(id);
    if (i >= 0 && !s_dq[i].title[0]) {
        strlcpy(s_dq[i].title, title, sizeof s_dq[i].title);
        strlcpy(s_dq[i].artist, artist, sizeof s_dq[i].artist);
        s_dl_gen++;
    }
    nano_mutex_unlock(&s_dl_mx);
}

/* Titles for queued songs that have none yet: one song/detail call for up to 50. */
static void dl_fill_titles(void)
{
    uint64_t ids[50];
    int n = 0;
    nano_mutex_lock(&s_dl_mx);
    for (int i = 0; i < s_dq_n && n < 50; i++)
        if (!s_dq[i].title[0] && !(s_dq[i].flags & DLF_META_TRIED)) { s_dq[i].flags |= DLF_META_TRIED; ids[n++] = s_dq[i].id; }
    nano_mutex_unlock(&s_dl_mx);
    if (!n) return;
    char *params = malloc(64 + (size_t)n * 32);
    if (!params) return;
    int k = snprintf(params, 32, "{\"c\":\"[");
    for (int i = 0; i < n; i++)
        k += snprintf(params + k, 32, "%s{\\\"id\\\":%llu}", i ? "," : "", (unsigned long long)ids[i]);
    snprintf(params + k, 32, "]\"}");
    int st = 0, err = 0;
    uint32_t len = 0;
    char *b = ncm_request_sync("/api/v3/song/detail", params, NCM_EAPI, &st, &len, &err);
    free(params);
    if (!b) return;
    js_iter_t it;
    const char *song;
    js_arr_begin(&it, js_get(b, "songs"));
    while ((song = js_arr_next(&it))) {
        char title[64], artist[48] = "";
        js_str(js_get(song, "name"), title, sizeof title);
        js_iter_t ai;
        const char *a;
        js_arr_begin(&ai, js_get(song, "ar"));
        while ((a = js_arr_next(&ai))) {
            size_t m = strlen(artist);
            if (m && m < sizeof artist - 4) { strcat(artist, " / "); m += 3; }
            if (m < sizeof artist - 1) js_str(js_get(a, "name"), artist + m, sizeof artist - m);
        }
        dq_titles((uint64_t)js_int(js_get(song, "id"), 0), title, artist);
    }
    free(b);
}

/* The thread's transfer in progress (kept across yields to the player). */
typedef struct {
    uint64_t id;
    cache_wr_t *w;
    song_url_t u;
    cache_meta_t meta;
    uint32_t url_ms;
} dl_part_t;
static dl_part_t *s_part;

static void part_drop(void)
{
    if (s_part->w) { cache_write_end(s_part->w, NULL); s_part->w = NULL; }
    s_part->id = 0;
}

/* 1 done, 0 not now (yielded / paused / cancelled; retry later), -1 failed (*reason) */
static int dl_run(uint64_t id, const char *level, int *reason, int *code)
{
    dl_part_t *p = s_part;
    if (p->w && p->id != id) part_drop();
    if (!p->w && cache_keep(id, cache_level_rank(level))) return 1;
    if (!p->w && cache_busy(id)) {          /* the player / prefetch has the file open: later */
        dq_progress(id, 0, 0, NCM_DLF_WAITING, 0);
        return 0;
    }
    *reason = NCM_DLR_NETWORK;
    if (!p->w) {
        memset(p, 0, sizeof *p);
        if (!fetch_meta(id, &p->meta)) return net_contended() ? 0 : -1;
        dq_titles(id, p->meta.title, p->meta.artist);
        if (!fetch_url(id, level, &p->u)) {
            if (net_contended()) return 0;
            if (p->u.replied) { *reason = NCM_DLR_UNAVAILABLE; *code = p->u.code; }
            nano_log("download: %llu no url (code %d)", (unsigned long long)id, p->u.code);
            return -1;
        }
        if (p->u.trial) { *reason = NCM_DLR_TRIAL; nano_log("download: %llu preview only", (unsigned long long)id); return -1; }
        if (!p->u.size || p->u.size > 0xffffffffu) { *reason = NCM_DLR_UNAVAILABLE; *code = p->u.code; return -1; }
        /* a lower-quality copy may already be enough if the server caps the level */
        if (cache_keep(id, cache_level_rank(p->u.level))) return 1;
        if (id == s_tee_id) return 0;                     /* the player is saving it */
        if (!p->u.type[0]) return -1;                     /* format unknown: the file could not be read (network) */
        int why = 0;
        p->w = cache_write_begin(id, p->u.level, p->u.type, (uint32_t)p->u.size, 2, true, &p->meta, &why);
        if (!p->w) {
            if (id == s_tee_id || why == CACHE_WR_BUSY) {     /* the player / prefetch has it open: wait */
                dq_progress(id, 0, 0, NCM_DLF_WAITING, 0);
                return 0;
            }
            nano_log("download: %llu cannot store (%d, type '%s')", (unsigned long long)id, why, p->u.type);
            *reason = why == CACHE_WR_FORMAT ? NCM_DLR_FORMAT : NCM_DLR_STORAGE;
            return -1;
        }
        p->id = id;
        p->url_ms = nano_ms();
    } else if (nano_ms() - p->url_ms > 10u * 60u * 1000u) {
        /* signed URLs expire: get a fresh one for the same file */
        song_url_t *nu = malloc(sizeof *nu);
        if (!nu) return -1;
        bool ok = fetch_url(id, p->u.level, nu);
        if (ok && nu->size == p->u.size && !strcmp(nu->type, p->u.type)) { p->u = *nu; p->url_ms = nano_ms(); }
        else if (ok) { part_drop(); ok = false; }       /* a different file now: start over */
        free(nu);
        if (!ok) return net_contended() || !p->w ? 0 : -1;
    }

    uint32_t have = cache_written(p->w), size = (uint32_t)p->u.size;
    http_opts_t opts = { .timeout_ms = 15000, .range_start = have };
    int err = 0;
    http_t *h = http_open("GET", p->u.url, NULL, NULL, 0, &opts, &err);
    if (!h || (h->status != 200 && h->status != 206)) {
        nano_log("download: %llu http %d err %d", (unsigned long long)id, h ? h->status : 0, err);
        if (h) { if (h->status == 403 || h->status == 404) p->url_ms = 0; http_close(h); }
        return net_contended() ? 0 : -1;
    }
    uint8_t *buf = malloc(16384);
    if (!buf) { http_close(h); return -1; }
    /* the server ignored the Range: skip what we have */
    uint32_t skip = h->status == 200 ? have : 0;
    int result = -1;
    uint32_t t0 = nano_ms(), from = have;
    dq_progress(id, have, size, 0, NCM_DLF_WAITING);
    for (;;) {
        if (net_contended()) {
            dq_progress(id, cache_written(p->w), size, NCM_DLF_WAITING, 0);
            result = 0;
            break;
        }
        int st = dq_state(id);
        if (st != NCM_DL_ACTIVE) { part_drop(); result = 0; break; }   /* paused / cancelled */
        int r = http_read(h, buf, 16384);
        if (r == 0) break;
        if (r < 0) { nano_log("download: %llu read error %d at %lu", (unsigned long long)id, r, (unsigned long)cache_written(p->w)); break; }
        uint32_t n = (uint32_t)r, off = 0;
        if (skip) { off = skip < n ? skip : n; skip -= off; }
        if (n > off && !cache_write(p->w, buf + off, n - off)) {
            *reason = NCM_DLR_STORAGE;
            part_drop();
            break;
        }
        dq_progress(id, cache_written(p->w), size, 0, 0);
    }
    free(buf);
    http_close(h);
    if (result == 0 || !p->w) return result;
    if (cache_written(p->w) == size) {
        cache_write_end(p->w, &p->meta);
        p->w = NULL;
        p->id = 0;
        nano_log("download: %llu %s %s done (%lu KB in %lu s)", (unsigned long long)id, p->meta.title, p->u.level,
                 (unsigned long)((size - from) >> 10), (unsigned long)((nano_ms() - t0) / 1000u));
        return 1;
    }
    return -1;      /* the partial file stays: the next try continues from there */
}

/* Next item to work on (marked active); 0 if none. *tee: some wait for the player's stream. */
static uint64_t dl_pick(bool *tee)
{
    uint64_t id = 0;
    *tee = false;
    nano_mutex_lock(&s_dl_mx);
    for (int i = 0; i < s_dq_n; i++) {
        ncm_dl_item_t *it = &s_dq[i];
        if (it->state != NCM_DL_QUEUED && it->state != NCM_DL_ACTIVE) continue;
        if (it->id == s_tee_id) {
            it->got = s_tee_got;
            it->total = s_tee_total;
            if (!(it->flags & NCM_DLF_VIA_PLAYER)) { it->flags |= NCM_DLF_VIA_PLAYER; s_dl_gen++; }
            *tee = true;
            continue;
        }
        if (it->flags & NCM_DLF_VIA_PLAYER) { it->flags &= (uint8_t)~NCM_DLF_VIA_PLAYER; s_dl_gen++; }
        if (!id) {
            id = it->id;
            if (it->state != NCM_DL_ACTIVE) { it->state = NCM_DL_ACTIVE; s_dl_gen++; }
        } else if (it->state == NCM_DL_ACTIVE) {
            it->state = NCM_DL_QUEUED;          /* only one item is active */
            it->flags &= (uint8_t)~NCM_DLF_WAITING;
            s_dl_gen++;
        }
    }
    nano_mutex_unlock(&s_dl_mx);
    return id;
}

static void dl_finish(uint64_t id, int result, int reason, int code)
{
    nano_mutex_lock(&s_dl_mx);
    int i = dq_find(id);
    if (i >= 0) {
        if (result > 0) { dq_remove(i); s_dl_done++; }
        else {
            s_dq[i].state = NCM_DL_FAILED;
            s_dq[i].reason = (uint8_t)reason;
            s_dq[i].code = code;
            s_dq[i].flags &= (uint8_t)~(NCM_DLF_WAITING | NCM_DLF_VIA_PLAYER);
            s_dl_gen++;
        }
    }
    nano_mutex_unlock(&s_dl_mx);
}

static void *dl_thread(void *arg)
{
    (void)arg;
    cache_init();
    uint64_t last = 0;
    int tries = 0;
    for (;;) {
        dl_fill_titles();
        bool tee;
        uint64_t id = dl_pick(&tee);
        if (!id) {
            if (s_part->w) part_drop();
            s_dl_cur = 0;
            if (tee) nano_sem_timedwait(&s_dl_wake, 500);   /* keep the player's progress fresh */
            else nano_sem_wait(&s_dl_wake);
            continue;
        }
        if (id != last) { last = id; tries = 0; }
        s_dl_cur = id;
        if (net_contended()) {
            dq_progress(id, s_part->id == id ? cache_written(s_part->w) : 0, s_part->id == id ? (uint32_t)s_part->u.size : 0,
                        NCM_DLF_WAITING, 0);
            nano_sem_timedwait(&s_dl_wake, 500);
            continue;
        }
        char level[16];
        nano_mutex_lock(&s_mx);
        strlcpy(level, s_level, sizeof level);
        nano_mutex_unlock(&s_mx);
        int reason = NCM_DLR_NONE, code = 0;
        int r = dl_run(id, level, &reason, &code);
        if (r > 0) { dl_finish(id, 1, 0, 0); last = 0; continue; }
        if (r == 0) { nano_sem_timedwait(&s_dl_wake, 200); continue; }
        if (reason == NCM_DLR_NETWORK && ++tries < 4) {
            /* wait a little, unless paused / cancelled meanwhile */
            for (int i = 0; i < 6 && dq_state(id) == NCM_DL_ACTIVE; i++) nano_sleep_ms(500);
            continue;
        }
        nano_log("download: %llu failed (reason %d, code %d)", (unsigned long long)id, reason, code);
        if (s_part->id == id) part_drop();
        dl_finish(id, -1, reason, code);
        last = 0;
    }
    return NULL;
}

static bool dl_start(void)
{
    if (nano_atomic_cas(&s_dl_started, 0, 1)) {
        s_part = malloc(sizeof *s_part);
        if (s_part) memset(s_part, 0, sizeof *s_part);
        if (!s_part || nano_thread_create_prio(dl_thread, NULL, 24 * 1024, NANO_PRIO_WORK) != 0) {
            nano_log("download: thread failed");
            free(s_part);
            s_part = NULL;
            return false;
        }
    }
    return s_part != NULL;
}

static int api_dl_add(const uint64_t *ids, int n)
{
    if (!dl_start()) return -1;
    int added = 0, revived = 0;
    nano_mutex_lock(&s_dl_mx);
    for (int i = 0; i < n; i++) {
        uint64_t id = ids[i];
        if (!id || cache_is_kept(id)) continue;
        int k = dq_find(id);
        if (k >= 0) {      /* adding again resumes a paused or failed item */
            if (s_dq[k].state == NCM_DL_PAUSED || s_dq[k].state == NCM_DL_FAILED) {
                s_dq[k].state = NCM_DL_QUEUED; s_dq[k].reason = 0; s_dl_gen++; revived++;
            }
            continue;
        }
        if (s_dq_n >= DL_MAX) break;
        if (s_dq_n == s_dq_cap) {
            int cap = s_dq_cap ? s_dq_cap * 2 : 32;
            if (cap > DL_MAX) cap = DL_MAX;
            ncm_dl_item_t *q = realloc(s_dq, (size_t)cap * sizeof *q);
            if (!q) break;
            s_dq = q;
            s_dq_cap = cap;
        }
        ncm_dl_item_t *it = &s_dq[s_dq_n++];
        memset(it, 0, sizeof *it);
        it->id = id;
        it->state = NCM_DL_QUEUED;
        /* the current song: title known already */
        nano_mutex_lock(&s_mx);
        if (s_st.song_id == id && s_st.title[0]) {
            strlcpy(it->title, s_st.title, sizeof it->title);
            strlcpy(it->artist, s_st.artist, sizeof it->artist);
        }
        nano_mutex_unlock(&s_mx);
        added++;
    }
    if (added) s_dl_gen++;
    int total = s_dq_n;
    nano_mutex_unlock(&s_dl_mx);
    /* a song the player is streaming right now: keep that stream as the download */
    for (int i = 0; i < n; i++) if (ids[i] && ids[i] == s_tee_id) nano_log("download: %llu will be saved from the playback stream", (unsigned long long)ids[i]);
    nano_sem_post(&s_dl_wake);
    nano_log("download: +%d queued, %d resumed (%d in queue)", added, revived, total);
    return added + revived;
}

static void api_dl_status(ncm_dl_status_t *o)
{
    memset(o, 0, sizeof *o);
    nano_mutex_lock(&s_dl_mx);
    for (int i = 0; i < s_dq_n; i++) {
        const ncm_dl_item_t *it = &s_dq[i];
        if (it->state == NCM_DL_PAUSED) o->paused++;
        else if (it->state == NCM_DL_FAILED) o->failed++;
        else o->pending++;
        if (it->state == NCM_DL_ACTIVE || (it->flags & NCM_DLF_VIA_PLAYER)) {
            if (!o->current_id || it->state == NCM_DL_ACTIVE) {
                o->current_id = it->id;
                o->current_got = it->got;
                o->current_size = it->total;
                o->waiting_for_player = (it->flags & NCM_DLF_WAITING) != 0;
            }
        }
    }
    o->gen = s_dl_gen;
    nano_mutex_unlock(&s_dl_mx);
    o->done = s_dl_done;
    o->kept_songs = cache_kept_count();
    o->kept_mb = (uint32_t)(cache_kept_bytes() >> 20);
}

static int api_dl_queue(ncm_dl_item_t *out, int start, int max)
{
    nano_mutex_lock(&s_dl_mx);
    int n = s_dq_n;
    for (int i = 0; out && i < max && start + i < n; i++) {
        out[i] = s_dq[start + i];
        out[i].flags &= (uint8_t)~DLF_META_TRIED;
        if (out[i].id == s_tee_id && (out[i].flags & NCM_DLF_VIA_PLAYER)) { out[i].got = s_tee_got; out[i].total = s_tee_total; }
    }
    nano_mutex_unlock(&s_dl_mx);
    return n;
}

static void api_dl_ctl(uint64_t id, int op)
{
    nano_mutex_lock(&s_dl_mx);
    for (int i = s_dq_n - 1; i >= 0; i--) {
        ncm_dl_item_t *it = &s_dq[i];
        if (id && it->id != id) continue;
        switch (op) {
        case NCM_DL_OP_PAUSE:
            if (it->state == NCM_DL_QUEUED || it->state == NCM_DL_ACTIVE) {
                it->state = NCM_DL_PAUSED;
                it->flags &= (uint8_t)~(NCM_DLF_WAITING | NCM_DLF_VIA_PLAYER);
                it->got = 0;
                s_dl_gen++;
            }
            break;
        case NCM_DL_OP_RESUME:
            if (it->state == NCM_DL_PAUSED || it->state == NCM_DL_FAILED) {
                it->state = NCM_DL_QUEUED; it->reason = 0; it->code = 0; s_dl_gen++;
            }
            break;
        case NCM_DL_OP_CANCEL:
            dq_remove(i);
            break;
        }
    }
    nano_mutex_unlock(&s_dl_mx);
    nano_sem_post(&s_dl_wake);
}

static void api_dl_cancel(void) { api_dl_ctl(0, NCM_DL_OP_CANCEL); }
static int api_dl_list(uint64_t *ids, int max) { return cache_kept_list(ids, max); }
static bool api_dl_is_kept(uint64_t id) { return cache_is_kept(id); }
static void api_dl_remove(uint64_t id) { cache_unkeep(id, true); }
static bool api_dl_meta(uint64_t id, char *title, int tn, char *artist, int an, uint32_t *duration_ms)
{
    cache_meta_t *m = malloc(sizeof *m);
    if (!m) return false;
    bool ok = cache_meta(id, m);
    if (title) strlcpy(title, m->title, (size_t)tn);
    if (artist) strlcpy(artist, m->artist, (size_t)an);
    if (duration_ms) *duration_ms = m->duration_ms;
    free(m);
    return ok;
}

static void *pf_thread(void *arg)
{
    (void)arg;
    nano_log("prefetch: thread up (prio %d)", nano_task_priority());
    for (;;) {
        nano_sem_wait(&s_pf_wake);
        uint64_t id = s_pf_want;
        bool download = s_pf_download;
        if (!id) continue;
        char level[16];
        nano_mutex_lock(&s_mx);
        strlcpy(level, s_level, sizeof level);
        nano_mutex_unlock(&s_mx);
        if (cache_has(id, cache_level_rank(level))) continue;

        prefetch_t *p = malloc(sizeof *p);
        if (!p) continue;
        memset(p, 0, sizeof *p);
        nano_mutex_lock(&s_pf_mx);
        bool have = s_pf.id == id && !strcmp(s_pf.level, level) && s_pf.has_url &&
                    nano_ms() - s_pf.fetched_ms < 10u * 60u * 1000u;
        if (have) *p = s_pf;
        nano_mutex_unlock(&s_pf_mx);
        if (!have) {
            p->id = id;
            strlcpy(p->level, level, sizeof p->level);
            p->has_meta = fetch_meta(id, &p->meta);
            if (s_pf_want == id) p->has_url = fetch_url(id, level, &p->url);
            p->fetched_ms = nano_ms();
            nano_mutex_lock(&s_pf_mx);
            s_pf = *p;
            nano_mutex_unlock(&s_pf_mx);
            nano_log("prefetch: %llu ready (%s)", (unsigned long long)id, p->has_url ? p->url.type : "no url");
        }
        if (download && p->has_url && !s_net_busy && s_pf_want == id)
            pf_download(id, &p->url, &p->meta);
        free(p);
    }
    return NULL;
}

/* ---- streaming ---- */

typedef struct {
    http_t *h;              /* network source, or */
    cache_rd_t *rd;         /* cached file */
    cache_wr_t *wr;         /* tee of the network stream into the cache */
    uint64_t got, total;
    uint64_t id;
    const cache_meta_t *meta;
} src_t;

/* Close the tee: stored (as a download if the song is queued for one) when
   `meta` is given and the whole file went through, discarded otherwise. */
#define TEE_HANDOFF_MS 10000u

static void tee_end(src_t *s, const cache_meta_t *meta)
{
    if (!s->wr) return;
    if (meta && dl_wanted(s->id)) cache_write_keep(s->wr, true);
    cache_write_end(s->wr, meta);
    s->wr = NULL;
    s_tee_id = 0;
    dl_tee_finished(s->id);
}

static int src_read(void *ctx, uint8_t *buf, uint32_t n)
{
    src_t *s = ctx;
    if (s_cmd != C_NONE) return -1;
    int r = s->rd ? cache_read(s->rd, buf, n) : http_read(s->h, buf, n);
    if (r > 0) {
        s->got += (uint32_t)r;
        if (s->wr && !cache_write(s->wr, buf, (uint32_t)r)) tee_end(s, NULL);
        if (s->wr) s_tee_got = cache_written(s->wr);
        if (s->h && s->total && s->got >= s->total) {
            s_net_busy = false;                     /* all received */
            tee_end(s, s->meta);                    /* store it now, not when the song ends */
        }
    }
    return r;
}

static int s_fail_streak;   /* consecutive tracks that failed before producing audio */

static uint64_t next_in_queue(void)
{
    nano_mutex_lock(&s_mx);
    int i = s_repeat == NCM_REPEAT_ONE ? s_qidx : s_qidx + 1;
    if (i >= s_qlen && s_repeat != NCM_REPEAT_OFF) i = 0;
    uint64_t id = s_qidx >= 0 && i >= 0 && i < s_qlen ? s_queue[i] : 0;
    nano_mutex_unlock(&s_mx);
    return id;
}

/* Returns the command that ended playback (C_NONE = finished normally). */
static int play_one(uint64_t id, uint32_t start_ms)
{
    nano_mutex_lock(&s_mx);
    s_st.song_id = id;
    s_st.position_ms = start_ms;
    s_st.buffered_pct = 0;
    s_st.bitrate = 0;
    s_st.codec[0] = 0;
    if (!start_ms) { s_st.title[0] = s_st.artist[0] = s_st.album[0] = 0; s_st.duration_ms = 0; }
    char level[16];
    strlcpy(level, s_level, sizeof level);
    nano_mutex_unlock(&s_mx);
    set_msg(NCM_PLAY_LOADING, "Loading...");

    cache_meta_t *meta = malloc(sizeof *meta);
    song_url_t *u = malloc(sizeof *u);
    cache_hit_t hit;
    if (!meta || !u) { free(meta); free(u); set_msg(NCM_PLAY_ERROR, "Out of memory"); return C_STOP; }
    memset(meta, 0, sizeof *meta);
    memset(u, 0, sizeof *u);

    src_t src = { 0 };
    http_t *h = NULL;
    int type;
    uint64_t total;
    bool cached = cache_lookup(id, cache_level_rank(level), &hit, meta);
    if (cached) {
        show_meta(meta);
        type = !strcmp(hit.ext, "flac") ? DEC_FLAC : DEC_MP3;
        total = hit.size;
        nano_mutex_lock(&s_mx);
        strlcpy(s_st.codec, hit.ext, sizeof s_st.codec);
        strlcpy(s_st.level, hit.level, sizeof s_st.level);
        s_st.bitrate = s_st.duration_ms ? (uint32_t)((uint64_t)hit.size * 8000u / s_st.duration_ms) : 0;
        s_st.buffered_pct = 100;
        nano_mutex_unlock(&s_mx);
        src.rd = cache_open_read(hit.path, 0);
        if (!src.rd) { nano_log("player: cached file unreadable, streaming"); cached = false; }
        else {
            nano_log("player: %llu from cache (%s %s, %lu KB)", (unsigned long long)id, hit.ext, hit.level,
                     (unsigned long)(hit.size >> 10));
            if (start_ms && type == DEC_MP3 && s_st.duration_ms) {
                cache_skip(src.rd, (uint32_t)((uint64_t)hit.size * start_ms / s_st.duration_ms));
            } else if (start_ms) {
                start_ms = 0;   /* FLAC seek needs the stream header first: restart */
                nano_mutex_lock(&s_mx); s_st.position_ms = 0; nano_mutex_unlock(&s_mx);
            }
        }
    }
    if (!cached) {
        bool has_meta = false;
        bool have_url = pf_take(id, level, meta, &has_meta, u);
        if (has_meta) show_meta(meta);
        else if (!start_ms) { has_meta = fetch_meta(id, meta); if (has_meta) show_meta(meta); }
        else { nano_mutex_lock(&s_mx); strlcpy(meta->title, s_st.title, sizeof meta->title);
               strlcpy(meta->artist, s_st.artist, sizeof meta->artist); strlcpy(meta->album, s_st.album, sizeof meta->album);
               meta->duration_ms = s_st.duration_ms; nano_mutex_unlock(&s_mx); }
        if (s_cmd != C_NONE) { free(meta); free(u); return s_cmd; }
        bool url_reused = false;
        if (!have_url && start_ms && s_cur_url.id == id && !strcmp(s_cur_url.level, level) &&
            nano_ms() - s_cur_url.ms < CUR_URL_MAX_AGE_MS) {
            *u = s_cur_url.u;
            have_url = url_reused = true;
            nano_log("player: seek reuses the url from %lu s ago", (unsigned long)((nano_ms() - s_cur_url.ms) / 1000u));
        }
        if (!have_url && !fetch_url(id, level, u)) {
            set_msg(NCM_PLAY_ERROR, "Unavailable (code %d): VIP, copyright or region", u->code);
            free(meta); free(u);
            for (int i = 0; i < 30 && s_cmd == C_NONE; i++) nano_sleep_ms(50);
            return s_cmd != C_NONE ? s_cmd : start_ms ? C_HALT : C_NEXT;
        }
        if (s_cur_url.id != id || strcmp(s_cur_url.level, level) || !start_ms) {
            s_cur_url.id = id;
            strlcpy(s_cur_url.level, level, sizeof s_cur_url.level);
            s_cur_url.ms = nano_ms();
            s_cur_url.u = *u;
        }
        type = !strcmp(u->type, "flac") ? DEC_FLAC : DEC_MP3;
        nano_mutex_lock(&s_mx);
        strlcpy(s_st.codec, type == DEC_FLAC ? "flac" : "mp3", sizeof s_st.codec);
        strlcpy(s_st.level, u->level[0] ? u->level : level, sizeof s_st.level);
        s_st.bitrate = u->br;
        nano_mutex_unlock(&s_mx);
        nano_log("player: %llu %s %s %lu bps %llu bytes%s", (unsigned long long)id, u->type, u->level,
                 (unsigned long)u->br, (unsigned long long)u->size,
                 url_reused ? " (reused)" : have_url ? " (prefetched)" : "");

        uint64_t range = 0;
        if (start_ms && type == DEC_MP3 && s_st.duration_ms && u->size)
            range = u->size * start_ms / s_st.duration_ms;
        else if (start_ms && type == DEC_FLAC) {
            start_ms = 0;      /* FLAC seek needs the stream header first: restart */
            nano_mutex_lock(&s_mx); s_st.position_ms = 0; nano_mutex_unlock(&s_mx);
        }
        /* the network is ours now: stop a background download */
        s_net_busy = true;
        http_t *ph = s_pf_http;
        if (ph) http_abort(ph);
        http_opts_t opts = { .timeout_ms = 15000, .range_start = range };
        int err = 0;
        h = http_open("GET", u->url, NULL, NULL, 0, &opts, &err);
        if (url_reused && (!h || h->status >= 400) && s_cmd == C_NONE) {
            /* the link may have expired: get a fresh one once */
            nano_log("player: reused url failed (%d / %d), fetching a new one", h ? h->status : 0, err);
            if (h) { http_close(h); h = NULL; }
            s_cur_url.id = 0;
            if (fetch_url(id, level, u)) {
                s_cur_url.id = id;
                s_cur_url.ms = nano_ms();
                s_cur_url.u = *u;
                err = 0;
                h = http_open("GET", u->url, NULL, NULL, 0, &opts, &err);
            }
        }
        total = u->size;
        if (!h || h->status >= 400) {
            set_msg(NCM_PLAY_ERROR, "%s failed (%d / %d)", start_ms ? "Seek" : "Stream", h ? h->status : 0, err);
            if (h) http_close(h);
            s_net_busy = false;
            free(meta); free(u);
            /* a failed seek stays on this track (play retries it); a failed start moves on */
            return s_cmd != C_NONE ? s_cmd : start_ms ? C_HALT : C_NEXT;
        }
        src.h = h;
        src.got = range;
        src.total = u->size;
        /* tee into the cache when we stream the whole file */
        src.id = id;
        src.meta = meta;
        if (!range && h->status == 200 && u->size && u->size < 0xffffffffu && !u->trial)
            src.wr = cache_write_begin(id, u->level[0] ? u->level : level, u->type, (uint32_t)u->size, 0,
                                       dl_wanted(id), meta->title[0] ? meta : NULL, NULL);
        if (src.wr) {
            s_tee_got = 0;
            s_tee_total = (uint32_t)u->size;
            nano_dmb();
            s_tee_id = id;
            if (s_dl_started) nano_sem_post(&s_dl_wake);
        }
        s_http = h;
    }

    dec_t *dec = dec_open(type, src_read, &src);
    if (!dec) {
        s_http = NULL;
        tee_end(&src, NULL);
        if (h) http_close(h);
        if (src.rd) cache_close_read(src.rd);
        s_net_busy = false;
        free(meta); free(u);
        if (s_cmd != C_NONE) return s_cmd;
        set_msg(NCM_PLAY_ERROR, "Cannot decode %s stream", type == DEC_FLAC ? "FLAC" : "MP3");
        return C_NEXT;
    }

    int16_t *pcm = malloc(4096 * 4);
    uint32_t rate = 0, out_rate = 0, pos_frames = 0;
    uint64_t pos_base_ms = start_ms;
    int result = C_NONE;
    bool started = false, prefetched = false;
    if (cached) { pf_request(next_in_queue(), true); prefetched = true; }
    while (pcm) {
        if (s_cmd != C_NONE) { result = s_cmd; break; }
        if (s_paused) {
            s_ao->pause(true);
            if (s_st.state != NCM_PLAY_PAUSED) { s_pause_ms = nano_ms(); set_msg(NCM_PLAY_PAUSED, "Paused"); }
            /* a queued download saved from this stream would wait for as long as
               playback stays paused: after a while the downloader fetches it itself
               (what the stream brought so far is dropped) */
            if (src.wr && nano_ms() - s_pause_ms >= TEE_HANDOFF_MS && dl_wanted(src.id)) {
                nano_log("player: paused, %llu is downloaded on its own", (unsigned long long)src.id);
                tee_end(&src, NULL);
                if (s_dl_started) nano_sem_post(&s_dl_wake);
            }
            nano_sleep_ms(30);
            continue;
        }
        int n = dec_read(dec, pcm, 4096);
        if (n < 0) { if (s_cmd != C_NONE) result = s_cmd; else { set_msg(NCM_PLAY_ERROR, "Stream error %d", n); result = C_NEXT; } break; }
        if (n == 0) break;
        if (!rate) {
            rate = dec_rate(dec);
            out_rate = rate;
            while (out_rate > 48000) out_rate /= 2;
            s_ao->open(out_rate);
            s_ao->set_volume(s_volume);
            nano_mutex_lock(&s_mx);
            s_st.sample_rate = rate;
            if (!cached && dec_bitrate(dec)) s_st.bitrate = dec_bitrate(dec);
            nano_mutex_unlock(&s_mx);
        }
        /* integer-ratio downsample (96k -> 48k, 88.2k -> 44.1k, 192k -> 48k) */
        uint32_t step = rate / out_rate, m = 0;
        for (uint32_t i = 0; i < (uint32_t)n; i += step, m++) {
            pcm[2 * m] = pcm[2 * i];
            pcm[2 * m + 1] = pcm[2 * i + 1];
        }
        s_ao->pause(false);
        if (!started || s_st.state != NCM_PLAY_PLAYING) { started = true; s_fail_streak = 0; set_msg(NCM_PLAY_PLAYING, "Playing"); }
        s_ao->write(pcm, m);
        pos_frames += (uint32_t)n;
        if (!prefetched && pos_frames > rate * 3) { pf_request(next_in_queue(), false); prefetched = true; }
        nano_mutex_lock(&s_mx);
        uint32_t q = s_ao->queued_ms();
        uint64_t p = pos_base_ms + (uint64_t)pos_frames * 1000u / rate;
        s_st.position_ms = (uint32_t)(p > q ? p - q : 0);
        if (total && !cached) s_st.buffered_pct = (uint32_t)(src.got * 100 / total);
        nano_mutex_unlock(&s_mx);
    }
    if (result == C_NONE && pcm)
        s_ao->close();          /* queue the tail; the next track continues the chain */
    if (result != C_NONE) s_ao->flush();
    free(pcm);
    s_http = NULL;
    dec_close(dec);
    if (src.wr) {
        /* the decoder may stop short of the file end (tags, padding): fetch the rest */
        if (result == C_NONE && h) {
            uint8_t *tmp = malloc(16384);
            uint32_t left = (uint32_t)(total - src.got);
            while (tmp && src.wr && left && left < (2u << 20) && s_cmd == C_NONE) {
                int r = http_read(h, tmp, left < 16384 ? left : 16384);
                if (r <= 0) break;
                if (!cache_write(src.wr, tmp, (uint32_t)r)) break;
                src.got += (uint32_t)r;
                left -= (uint32_t)r;
            }
            free(tmp);
        }
        tee_end(&src, result == C_NONE ? meta : NULL);
    }
    if (h) http_close(h);
    if (src.rd) cache_close_read(src.rd);
    s_net_busy = false;
    free(meta);
    free(u);
    return result == C_NONE ? C_END : result;
}

static void *player_thread(void *arg)
{
    (void)arg;
    nano_log("player: thread up (prio %d)", nano_task_priority());
    hb_fpu_status_t fs;
    hb_fpu_attach_current_task(&fs);
    s_ao = ao_sfx();
    cache_init();
    for (;;) {
        while (s_cmd == C_NONE) nano_sem_wait(&s_wake);
        int cmd = s_cmd, arg_ = s_cmd_arg;
        uint32_t seek = 0;
        for (;;) {
            s_cmd = C_NONE;
            int idx;
            nano_mutex_lock(&s_mx);
            int rp = s_repeat;
            if (cmd == C_PLAY) s_qidx = arg_;
            else if (cmd == C_END) { if (rp != NCM_REPEAT_ONE) s_qidx++; }
            else if (cmd == C_NEXT) s_qidx++;
            else if (cmd == C_PREV) s_qidx = s_st.position_ms > 3000 ? s_qidx : s_qidx - 1;
            else if (cmd == C_SEEK) seek = s_seek_ms;
            /* repeat all / one: the queue wraps around (one repeats only on natural ends) */
            if (rp != NCM_REPEAT_OFF && s_qlen > 0 && cmd != C_STOP) {
                if (s_qidx >= s_qlen) s_qidx = 0;
                if (s_qidx < 0) s_qidx = s_qlen - 1;
            }
            if (s_qidx < 0) s_qidx = 0;
            idx = s_qidx;
            bool ok = cmd != C_STOP && idx < s_qlen;
            uint64_t id = ok ? s_queue[idx] : 0;
            s_st.queue_index = idx;
            s_st.queue_len = s_qlen;
            nano_mutex_unlock(&s_mx);
            if (!ok) {
                if (cmd == C_STOP) s_ao->flush();
                set_msg(NCM_PLAY_STOPPED, cmd == C_STOP ? "Stopped" : "End of queue");
                break;
            }
            s_paused = false;
            int before = s_fail_streak;
            cmd = play_one(id, seek);
            seek = 0;
            if (cmd == C_HALT) { s_ao->flush(); break; }
            nano_mutex_lock(&s_mx);
            bool was_err = s_st.state == NCM_PLAY_ERROR;
            nano_mutex_unlock(&s_mx);
            if (cmd == C_NEXT && was_err) {
                s_fail_streak = before + 1;
                if (s_fail_streak >= 3) {
                    char last[96];
                    nano_mutex_lock(&s_mx);
                    strlcpy(last, s_st.message, sizeof last);
                    nano_mutex_unlock(&s_mx);
                    s_fail_streak = 0;
                    s_ao->flush();
                    set_msg(NCM_PLAY_ERROR, "Stopped after 3 failures: %s", last);
                    break;
                }
            }
            if (cmd == C_PLAY) arg_ = s_cmd_arg;
        }
    }
    return NULL;
}

/* ---- API ---- */

static volatile uint32_t s_started;
static bool on_key(int key);
/* powerhook.c: veto hibernation while a song plays or loads (screen locked) */
static bool power_busy(void)
{
    int st = s_st.state;
    return s_qlen && !s_paused && (st == NCM_PLAY_PLAYING || st == NCM_PLAY_LOADING);
}
static void ensure_thread(void)
{
    if (!nano_atomic_cas(&s_started, 0, 1)) return;
    if (nano_thread_create_prio(player_thread, NULL, 48 * 1024, NANO_PRIO_STREAM) != 0) nano_log("player: thread failed");
    if (nano_thread_create_prio(pf_thread, NULL, 24 * 1024, NANO_PRIO_WORK) != 0) nano_log("player: prefetch thread failed");
    keyhook_install(on_key);
    powerhook_install(power_busy);
}

static int api_set_queue(const uint64_t *ids, int count, int start)
{
    if (count < 0) return -22;
    if (count > MAX_QUEUE) count = MAX_QUEUE;
    uint64_t *q = count ? malloc((size_t)count * sizeof *q) : NULL;
    if (count && !q) return -12;
    if (count) memcpy(q, ids, (size_t)count * sizeof *q);
    ensure_thread();
    nano_mutex_lock(&s_mx);
    uint64_t *old = s_queue;
    s_queue = q;
    s_qlen = count;
    s_st.queue_len = count;
    nano_mutex_unlock(&s_mx);
    /* the thread may still read the old queue until it sees the command */
    post(start >= 0 && start < count ? C_PLAY : C_STOP, start);
    if (old) { nano_sleep_ms(5); free(old); }
    return 0;
}
static int api_play_index(int i) { ensure_thread(); post(C_PLAY, i); return 0; }
static void api_pause(bool p) { s_paused = p; }
static void api_stop(void) { post(C_STOP, 0); }
static void api_next(void) { post(C_NEXT, 0); }
static void api_prev(void) { post(C_PREV, 0); }
/* Hardware Play/Pause etc. (keyhook.c, on the OS UI task — the same task our
   app calls this API from). Claimed only while our queue is live, so the stock
   Music player keeps its keys otherwise. */
static bool on_key(int key)
{
    int st = s_st.state;
    if (!s_qlen || !(st == NCM_PLAY_PLAYING || st == NCM_PLAY_LOADING || st == NCM_PLAY_PAUSED || st == NCM_PLAY_ERROR))
        return false;
    switch (key) {
    case KEY_TOGGLE:
        if (st == NCM_PLAY_ERROR) post(C_PLAY, s_qidx);
        else s_paused = !s_paused;
        break;
    case KEY_PLAY: if (st == NCM_PLAY_ERROR) post(C_PLAY, s_qidx); else s_paused = false; break;
    case KEY_PAUSE: s_paused = true; break;
    case KEY_NEXT: post(C_NEXT, 0); break;
    case KEY_PREV: post(C_PREV, 0); break;
    }
    return true;
}
static void api_seek(uint32_t ms) { s_seek_ms = ms; post(C_SEEK, 0); }
static void api_repeat(int mode)
{
    s_repeat = mode == NCM_REPEAT_ALL || mode == NCM_REPEAT_ONE ? mode : NCM_REPEAT_OFF;
    nano_log("player: repeat %d", s_repeat);
}
static void api_level(const char *l)
{
    nano_mutex_lock(&s_mx);
    strlcpy(s_level, l && *l ? l : "exhigh", sizeof s_level);
    nano_mutex_unlock(&s_mx);
}
static void api_volume(int v)
{
    s_volume = v < 0 ? 0 : v > 100 ? 100 : v;
    if (s_ao) s_ao->set_volume(s_volume);
}
static void api_status(ncm_player_status_t *out)
{
    nano_mutex_lock(&s_mx);
    *out = s_st;
    out->queue_index = s_qidx;
    out->queue_len = s_qlen;
    out->repeat = s_repeat;
    nano_mutex_unlock(&s_mx);
    if (s_paused && out->state == NCM_PLAY_PLAYING) out->state = NCM_PLAY_PAUSED;
}

static void api_cache_info(uint32_t *limit_mb, uint32_t *used_mb, int *songs)
{
    cache_init();
    if (limit_mb) *limit_mb = cache_limit_mb();
    if (used_mb) *used_mb = (uint32_t)(cache_used_bytes() >> 20);
    if (songs) *songs = cache_count();
}
static void api_cache_limit(uint32_t mb) { cache_set_limit_mb(mb); }
static void api_cache_clear(void) { cache_clear(); }

void player_fill_api(nanoncm_api_t *a)
{
    nano_mutex_init(&s_mx);
    nano_mutex_init(&s_pf_mx);
    nano_mutex_init(&s_dl_mx);
    nano_sem_init(&s_dl_wake);
    nano_sem_init(&s_pf_wake);
    nano_sem_init(&s_wake);
    s_st.state = NCM_PLAY_STOPPED;
    strlcpy(s_st.message, "Idle", sizeof s_st.message);
    a->player_set_queue = api_set_queue;
    a->player_play_index = api_play_index;
    a->player_pause = api_pause;
    a->player_stop = api_stop;
    a->player_next = api_next;
    a->player_prev = api_prev;
    a->player_seek = api_seek;
    a->player_set_level = api_level;
    a->player_set_volume = api_volume;
    a->player_get_status = api_status;
    a->cache_info = api_cache_info;
    a->cache_set_limit = api_cache_limit;
    a->cache_clear = api_cache_clear;
    a->dl_add = api_dl_add;
    a->dl_status = api_dl_status;
    a->dl_cancel = api_dl_cancel;
    a->dl_list = api_dl_list;
    a->dl_is_kept = api_dl_is_kept;
    a->dl_remove = api_dl_remove;
    a->dl_meta = api_dl_meta;
    a->player_set_repeat = api_repeat;
    a->dl_queue = api_dl_queue;
    a->dl_ctl = api_dl_ctl;
}

/*
 * devscript.c — optional /Data/NetEase/dev.txt executed once per service load
 * (development/testing without touching the screen). One command per line:
 *   start | stop | scan SECS | connect AA:BB:CC:DD:EE:FF | auto | sleep MS
 *   wait-online SECS | log TEXT
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "nanoncm.h"
#include "svc.h"
#include "svc_fs.h"
#include "net.h"
#include "ncm.h"

#define DEV_PATH NANONCM_DATA_DIR "/dev.txt"
static nanoncm_api_t *s_api;

static int parse_addr(const char *s, uint8_t a[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return 0;
    for (int i = 0; i < 6; i++) a[i] = (uint8_t)v[i];
    return 1;
}

/* ---- OS sound-effect player probe (see player/ao_sfx.c) ---- */
#define SFX_CTOR      (0x08417efcu | 1u)
#define SFX_LOADFILE  (0x08417f78u | 1u)
#define SFX_INSTANCE  (0x08417eb8u | 1u)
#define SFX_PLAY      (0x0841828cu | 1u)
typedef void *(*sfx_ctor_t)(void *self);
typedef int   (*sfx_loadfile_t)(void *self, const char *path, int vol, uint32_t off, uint32_t size);
typedef void *(*sfx_instance_t)(void);
typedef void  (*sfx_play_t)(void *player, void *desc, void *cb, void *cbdata);

static uint32_t s_sfx_desc[0x78 / 4] __attribute__((aligned(8)));
static char s_sfx_path[96];
static volatile int s_sfx_done;
static volatile int s_sfx_play;

static void sfx_dump(const char *tag)
{
    const uint32_t *d = s_sfx_desc;
    for (int i = 0; i < 0x78 / 4; i += 6)
        nano_log("sfx %s +%02x: %08lx %08lx %08lx %08lx %08lx %08lx", tag, i * 4,
                 (unsigned long)d[i], (unsigned long)d[i + 1], (unsigned long)d[i + 2],
                 (unsigned long)d[i + 3], (unsigned long)d[i + 4], (unsigned long)d[i + 5]);
}

static void *sfx_probe(void *arg)
{
    (void)arg;
    ((sfx_ctor_t)SFX_CTOR)(s_sfx_desc);
    sfx_dump("ctor");
    int rc = ((sfx_loadfile_t)SFX_LOADFILE)(s_sfx_desc, s_sfx_path, 0, 0, 0);
    nano_log("sfx: loadfile %s -> %d", s_sfx_path, rc);
    sfx_dump("load");
    if (!rc && s_sfx_desc[1]) {
        const uint8_t *b = (const uint8_t *)s_sfx_desc[1];
        nano_log("sfx: buf %02x %02x %02x %02x %02x %02x %02x %02x", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    }
    if (!rc && s_sfx_play) {
        uint8_t *d = (uint8_t *)s_sfx_desc;
        *(volatile uint32_t *)(d + 0x24) = 0x4000;
        d[0x51] = 1;
        d[0x52] = 0;
        *(volatile uint32_t *)(d + 0x54) = 0;
        void *pl = ((sfx_instance_t)SFX_INSTANCE)();
        nano_log("sfx: player %p, play", pl);
        if (pl) ((sfx_play_t)SFX_PLAY)(pl, s_sfx_desc, NULL, NULL);
        nano_log("sfx: play returned");
        for (int i = 0; i < 6; i++) { nano_sleep_ms(500); sfx_dump(i ? "t" : "t0"); }
    }
    s_sfx_done = 1;
    return NULL;
}

/* sfxchain: four 0.5 s PCM descriptors built in memory (no file). Phase 1 chains them
   through +0x54 and plays the first; phase 2 plays each from the completion callback
   path (polling +0x64) and records callback arguments. */
#define CH_N 4
#define CH_FRAMES 22050
static uint32_t s_ch_desc[CH_N][0x78 / 4] __attribute__((aligned(8)));
static int16_t *s_ch_buf[CH_N];
typedef struct { uint32_t ms, a0, a1, a2, a3; } cbrec_t;
static volatile int s_cb_n;
static cbrec_t s_cb[16];

static void sfx_cb(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    int i = s_cb_n;
    if (i < 16) { s_cb[i] = (cbrec_t){ nano_ms(), a0, a1, a2, a3 }; s_cb_n = i + 1; }
}

static void ch_setup(int i, bool chain)
{
    uint8_t *d = (uint8_t *)s_ch_desc[i];
    ((sfx_ctor_t)SFX_CTOR)(d);
    *(void **)(d + 0x04) = s_ch_buf[i];
    *(void **)(d + 0x08) = s_ch_buf[i];
    *(uint32_t *)(d + 0x0c) = CH_FRAMES * 4;
    d[0x10] = 0;
    *(uint32_t *)(d + 0x14) = 44100;
    *(uint32_t *)(d + 0x18) = 2;
    *(uint32_t *)(d + 0x1c) = 16;
    *(uint32_t *)(d + 0x24) = 0x4000;
    d[0x51] = 1;
    d[0x52] = 0;
    *(void **)(d + 0x54) = chain && i + 1 < CH_N ? (void *)s_ch_desc[i + 1] : NULL;
}

static void ch_watch(const char *tag, int ms)
{
    uint32_t t0 = nano_ms(), last = 0xffffffff;
    while (nano_ms() - t0 < (uint32_t)ms) {
        uint32_t m = 0;
        for (int i = 0; i < CH_N; i++) m |= (uint32_t)((uint8_t *)s_ch_desc[i])[0x64] << i;
        if (m != last) { nano_log("sfx %s +%lu ms: playing mask %lx", tag, (unsigned long)(nano_ms() - t0), (unsigned long)m); last = m; }
        nano_sleep_ms(5);
    }
}

static void *sfx_chain(void *arg)
{
    (void)arg;
    static const int hz[CH_N] = { 330, 440, 550, 660 };
    for (int i = 0; i < CH_N; i++) {
        s_ch_buf[i] = malloc(CH_FRAMES * 4);
        if (!s_ch_buf[i]) { nano_log("sfx: oom"); s_sfx_done = 1; return NULL; }
        /* triangle wave, ~-20 dBFS */
        int period = 44100 / hz[i];
        for (int f = 0; f < CH_FRAMES; f++) {
            int ph = f % period, v = ph < period / 2 ? ph * 4 * 3000 / period - 3000 : 3000 - (ph - period / 2) * 4 * 3000 / period;
            s_ch_buf[i][2 * f] = s_ch_buf[i][2 * f + 1] = (int16_t)v;
        }
    }
    void *pl = ((sfx_instance_t)SFX_INSTANCE)();
    /* phase 1: chained */
    for (int i = 0; i < CH_N; i++) ch_setup(i, true);
    s_cb_n = 0;
    nano_log("sfx: phase1 chained play");
    ((sfx_play_t)SFX_PLAY)(pl, s_ch_desc[0], (void *)sfx_cb, (void *)0x1234);
    ch_watch("p1", 3000);
    for (int i = 0; i < s_cb_n; i++)
        nano_log("sfx p1 cb %d @%lu: %08lx %08lx %08lx %08lx", i, (unsigned long)s_cb[i].ms, (unsigned long)s_cb[i].a0,
                 (unsigned long)s_cb[i].a1, (unsigned long)s_cb[i].a2, (unsigned long)s_cb[i].a3);
    nano_sleep_ms(500);
    /* phase 2: play each when the previous one reports done */
    for (int i = 0; i < CH_N; i++) ch_setup(i, false);
    s_cb_n = 0;
    nano_log("sfx: phase2 sequential play");
    uint32_t t0 = nano_ms();
    for (int i = 0; i < CH_N; i++) {
        int seen = s_cb_n;
        ((sfx_play_t)SFX_PLAY)(pl, s_ch_desc[i], (void *)sfx_cb, (void *)(uintptr_t)(0x100 + i));
        uint32_t ts = nano_ms();
        while (((uint8_t *)s_ch_desc[i])[0x64] && nano_ms() - ts < 2000) nano_sleep_ms(1);
        nano_log("sfx p2 #%d started +%lu, done after %lu ms, cb %d", i, (unsigned long)(ts - t0),
                 (unsigned long)(nano_ms() - ts), s_cb_n - seen);
    }
    nano_sleep_ms(200);
    for (int i = 0; i < s_cb_n; i++)
        nano_log("sfx p2 cb %d @%lu: %08lx %08lx %08lx %08lx", i, (unsigned long)(s_cb[i].ms - t0), (unsigned long)s_cb[i].a0,
                 (unsigned long)s_cb[i].a1, (unsigned long)s_cb[i].a2, (unsigned long)s_cb[i].a3);
    s_sfx_done = 1;
    return NULL;
}

static void *run(void *arg)
{
    char *text = arg, *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        while (*line == ' ') line++;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
        if (!*line || *line == '#') continue;
        nano_log("dev: %s", line);
        if (!strcmp(line, "start")) g_net->bt_start();
        else if (!strcmp(line, "stop")) g_net->bt_stop();
        else if (!strcmp(line, "auto")) g_net->bt_auto_connect();
        else if (!strncmp(line, "scan", 4)) g_net->bt_scan((uint32_t)atoi(line + 4));
        else if (!strncmp(line, "sleep", 5)) nano_sleep_ms((uint32_t)atoi(line + 5));
        else if (!strncmp(line, "connect ", 8)) {
            uint8_t a[6];
            if (parse_addr(line + 8, a)) g_net->bt_connect(a);
        } else if (!strncmp(line, "wait-online", 11)) {
            uint32_t end = nano_ms() + 1000u * (uint32_t)atoi(line + 11);
            nn_bt_status_t st;
            do { nano_sleep_ms(200); g_net->bt_get_status(&st); } while (st.state != NN_BT_ONLINE && nano_ms() < end);
            nano_log("dev: state %d", (int)st.state);
        } else if (!strcmp(line, "devices")) {
            nn_bt_device_t d[16];
            int k = g_net->bt_get_devices(d, 16);
            for (int i = 0; i < k; i++)
                nano_log("dev:  %02x:%02x:%02x:%02x:%02x:%02x cod=%06lx rssi=%d %s%s", d[i].addr[0], d[i].addr[1],
                         d[i].addr[2], d[i].addr[3], d[i].addr[4], d[i].addr[5], (unsigned long)d[i].cod, d[i].rssi,
                         d[i].name, d[i].paired ? " (paired)" : "");
        } else if (!strncmp(line, "eapi ", 5) || !strncmp(line, "weapi ", 6)) {
            /* eapi /api/path {"json":1} — log status and the first 400 bytes */
            int crypto = line[0] == 'w' ? NCM_WEAPI : NCM_EAPI;
            char *path = strchr(line, ' ') + 1;
            char *json = strchr(path, ' ');
            if (json) *json++ = 0;
            int st = 0, err = 0;
            uint32_t len = 0;
            uint32_t t0 = nano_ms();
            char *body = ncm_request_sync(path, json ? json : "{}", crypto, &st, &len, &err);
            nano_log("dev: %s -> http %d err %d len %lu in %lu ms", path, st, err, (unsigned long)len,
                     (unsigned long)(nano_ms() - t0));
            if (body) { nano_log("dev: %.400s", body); free(body); }
        } else if (!strncmp(line, "sfxprobe ", 9) || !strncmp(line, "sfxplay ", 8)) {
            /* sfxprobe PATH: ctor + loadfile + dump; sfxplay PATH: also play it */
            s_sfx_play = line[3] == 'p' && line[4] == 'l';
            strlcpy(s_sfx_path, strchr(line, ' ') + 1, sizeof s_sfx_path);
            s_sfx_done = 0;
            if (nano_thread_create(sfx_probe, NULL, 64 * 1024) != 0) nano_log("dev: sfx thread failed");
            else for (int i = 0; i < 400 && !s_sfx_done; i++) nano_sleep_ms(25);
        } else if (!strncmp(line, "queue ", 6)) {
            uint64_t ids[16];
            int n = 0;
            for (char *q = line + 6; *q && n < 16;) {
                while (*q == ' ') q++;
                if (!*q) break;
                ids[n++] = strtoull(q, &q, 10);
            }
            s_api->player_set_queue(ids, n, 0);
        } else if (!strncmp(line, "play ", 5)) {
            uint64_t id = strtoull(line + 5, NULL, 10);
            s_api->player_set_queue(&id, 1, 0);
        } else if (!strncmp(line, "pstat", 5)) {
            /* pstat N: log player status every second for N seconds */
            int n = atoi(line + 5);
            for (int i = 0; i < (n ? n : 1); i++) {
                ncm_player_status_t ps;
                s_api->player_get_status(&ps);
                nano_log("dev: player st %d pos %lu/%lu buf %lu%% %s %lu bps %lu Hz '%s'", (int)ps.state,
                         (unsigned long)ps.position_ms, (unsigned long)ps.duration_ms, (unsigned long)ps.buffered_pct,
                         ps.codec, (unsigned long)ps.bitrate, (unsigned long)ps.sample_rate, ps.message);
                if (n) nano_sleep_ms(1000);
            }
        } else if (!strcmp(line, "stop-player")) {
            s_api->player_stop();
        } else if (!strncmp(line, "vol ", 4)) {
            s_api->player_set_volume(atoi(line + 4));
        } else if (!strncmp(line, "level ", 6)) {
            s_api->player_set_level(line + 6);
        } else if (!strcmp(line, "sfxchain")) {
            s_sfx_done = 0;
            if (nano_thread_create(sfx_chain, NULL, 64 * 1024) != 0) nano_log("dev: sfx thread failed");
            else for (int i = 0; i < 600 && !s_sfx_done; i++) nano_sleep_ms(25);
        } else if (!strncmp(line, "dl ", 3)) {
            uint64_t ids[16]; int n = 0;
            for (char *q = line + 3; *q && n < 16;) { ids[n++] = strtoull(q, &q, 10); while (*q == ' ') q++; }
            nano_log("dev: dl_add -> %d", s_api->dl_add(ids, n));
        } else if (!strncmp(line, "dlstat", 6)) {
            int times = atoi(line + 6); if (times <= 0) times = 1;
            for (int i = 0; i < times; i++) {
                ncm_dl_status_t st; s_api->dl_status(&st);
                nano_log("dev: dl pending %d cur %llu %lu/%lu done %lu failed %lu wait %d kept %d (%lu MB)", (int)st.pending,
                         (unsigned long long)st.current_id, (unsigned long)st.current_got, (unsigned long)st.current_size,
                         (unsigned long)st.done, (unsigned long)st.failed, st.waiting_for_player, (int)st.kept_songs, (unsigned long)st.kept_mb);
                if (i + 1 < times) nano_sleep_ms(5000);
            }
            uint64_t ids[8]; int n = s_api->dl_list(ids, 8);
            for (int i = 0; i < n; i++) {
                char t[64], a[64]; uint32_t d = 0;
                s_api->dl_meta(ids[i], t, sizeof t, a, sizeof a, &d);
                nano_log("dev: kept %llu %s / %s %lu ms", (unsigned long long)ids[i], t, a, (unsigned long)d);
            }
        } else if (!strncmp(line, "seek ", 5)) {
            s_api->player_seek((uint32_t)strtoul(line + 5, NULL, 10));
        } else if (!strncmp(line, "pause ", 6)) {
            s_api->player_pause(atoi(line + 6) != 0);
        } else if (!strncmp(line, "repeat ", 7)) {
            s_api->player_set_repeat(atoi(line + 7));
        } else if (!strncmp(line, "dlctl ", 6)) {
            /* dlctl ID OP  (1 pause, 2 resume, 3 cancel; ID 0 = all) */
            char *q;
            uint64_t id = strtoull(line + 6, &q, 10);
            s_api->dl_ctl(id, atoi(q));
        } else if (!strncmp(line, "dlq", 3)) {
            /* dlq N SECS: dump the queue every SECS seconds, N times (stops early when empty) */
            char *q;
            int times = (int)strtol(line + 3, &q, 10), secs = atoi(q);
            if (times <= 0) times = 1;
            if (secs <= 0) secs = 5;
            static ncm_dl_item_t it[8];
            for (int k = 0; k < times; k++) {
                ncm_dl_status_t st; s_api->dl_status(&st);
                int n = s_api->dl_queue(it, 0, 8);
                nano_log("dev: dlq %d items (pending %d paused %d failed %d done %lu kept %d gen %lu)", n, (int)st.pending,
                         (int)st.paused, (int)st.failed, (unsigned long)st.done, (int)st.kept_songs, (unsigned long)st.gen);
                for (int i = 0; i < n && i < 8; i++)
                    nano_log("dev:   %llu st %d fl %02x why %d code %ld %lu/%lu '%s'", (unsigned long long)it[i].id, it[i].state,
                             it[i].flags, it[i].reason, (long)it[i].code, (unsigned long)it[i].got, (unsigned long)it[i].total, it[i].title);
                if (!n) break;
                if (k + 1 < times) nano_sleep_ms((uint32_t)secs * 1000u);
            }
        } else if (!strncmp(line, "keytest", 7)) {
            /* probe mode (0xdeadbeef): runs hook -> trampoline -> stock strcmp
               chain and returns 1 without acting; "keytest live" sends a real
               HandlePlayPause, only safe while our player claims it (self=NULL) */
            typedef int (*disp_t)(void *, const char *, uint32_t, uint32_t);
            bool live = !strcmp(line + 7, " live");
            ncm_player_status_t st;
            s_api->player_get_status(&st);
            if (live && !(st.state == NCM_PLAY_PLAYING || st.state == NCM_PLAY_PAUSED)) nano_log("dev: keytest live needs playback");
            else {
                int r = ((disp_t)(0x0823e520u | 1u))(NULL, "HandlePlayPause", live ? 0u : 0xdeadbeefu, 0);
                nano_log("dev: keytest%s -> %d", live ? " live" : "", r);
            }
        } else if (!strcmp(line, "tasks")) {
            uint32_t *cur = *(uint32_t **)0x0890b950u;
            nano_log("dev: current tcb %p prio %ld", (void *)cur, (long)cur[0x24 / 4]);
            const uint32_t *t = (const uint32_t *)0x08aad6a0u;
            for (int i = 0; i < 96; i++, t += 15) {
                if (!t[0] && !t[1] && !t[9]) continue;
                char nm[24] = "";
                for (int k = 0; k < 15; k++) {   /* find a pointer to a printable name */
                    const char *c = (const char *)t[k];
                    if ((uint32_t)c >= 0x08000000u && (uint32_t)c < 0x0c000000u && c[0] >= 'A' && c[0] <= 'z' && c[1] >= ' ' && c[1] < 127 && c[2] >= ' ' && c[2] < 127) {
                        snprintf(nm, sizeof nm, "w%d:%.16s", k, c); break; }
                }
                nano_log("dev: task %2d %p prio %ld | %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %s", i, (void *)t, (long)t[9],
                         (unsigned long)t[0], (unsigned long)t[1], (unsigned long)t[2], (unsigned long)t[3], (unsigned long)t[4],
                         (unsigned long)t[5], (unsigned long)t[6], (unsigned long)t[7], (unsigned long)t[8], nm);
            }
        } else if (!strncmp(line, "cpuprobe", 8)) {
            /* Busy-loop for N ms and count iterations: compares CPU left over
               for a thread at our priority under different loads. */
            uint32_t ms = (uint32_t)atoi(line + 8); if (!ms) ms = 1000;
            uint32_t t0 = nano_ms(), n = 0, gaps = 0, last = t0, maxgap = 0;
            for (;;) {
                uint32_t t = nano_ms();
                if (t - last > 2) { gaps++; if (t - last > maxgap) maxgap = t - last; }
                last = t;
                if (t - t0 >= ms) break;
                for (volatile int i = 0; i < 100; i++) {}
                n++;
            }
            nano_log("dev: cpuprobe %lu ms: %lu iters (%lu/ms), %lu gaps >2ms, max gap %lu ms",
                     (unsigned long)ms, (unsigned long)n, (unsigned long)(n / ms), (unsigned long)gaps, (unsigned long)maxgap);
        } else if (!strncmp(line, "get ", 4) || !strncmp(line, "getfree ", 8)) {
            /* NanoNET async request API, as an app would use it;
               "getfree" cancels it after 300 ms */
            bool cancel = line[3] == 'f';
            const char *url = line + (cancel ? 8 : 4);
            uint32_t t0 = nano_ms();
            int id = g_net->req_http("GET", url, NULL, NULL, 0, NULL);
            if (id <= 0) { nano_log("dev: get %s -> %s", url, g_net->strerror(id)); continue; }
            if (cancel) { nano_sleep_ms(300); g_net->req_free(id); nano_log("dev: get %d cancelled", id); continue; }
            const char *body = NULL; uint32_t len = 0; int st = 0;
            nn_req_state_t rs;
            while ((rs = g_net->req_poll(id, &body, &len, &st)) == NN_REQ_PENDING && nano_ms() - t0 < 60000)
                nano_sleep_ms(100);
            char head[81] = "";
            if (rs == NN_REQ_DONE && body) { strlcpy(head, body, sizeof head); for (char *c = head; *c; c++) if (*c < ' ') *c = ' '; }
            nano_log("dev: get %s -> state %d status %d (%s) %lu bytes %lu ms | %s", url, (int)rs, st,
                     st < 0 ? g_net->strerror(st) : "http", (unsigned long)len, (unsigned long)(nano_ms() - t0), head);
            g_net->req_free(id);
        } else if (!strncmp(line, "log ", 4)) nano_log("dev: %s", line + 4);
        else nano_log("dev: unknown command");
    }
    free(text);
    nano_log("dev: script done");
    return NULL;
}

void devscript_start(nanoncm_api_t *api)
{
    uint32_t n;
    char *text = (char *)svc_fs_read_all(DEV_PATH, &n);
    if (!text) return;
    s_api = api;
    if (nano_thread_create_prio(run, text, 16 * 1024, NANO_PRIO_WORK) != 0) free(text);
}

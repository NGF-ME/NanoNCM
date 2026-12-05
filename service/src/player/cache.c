/*
 * cache.c — on-disk LRU cache of streamed songs.
 *
 *   /Data/NetEase/cache/<id>.<mp3|flac>   audio, exactly as downloaded
 *   /Data/NetEase/cache/<id>.txt          title / artist / album / duration
 *   /Data/NetEase/cache/index.txt         "<id> <rank> <ext> <size> <stamp> <kept>" per line
 *   /Data/NetEase/cache.cfg               "limit_mb N"
 *
 * Files are written while the song streams; one only enters the index when it
 * arrived complete, so anything else in the directory is debris from an
 * interrupted download and is removed at start-up. Least recently used songs
 * are evicted to stay under the limit. "Kept" songs (user downloads) are never
 * evicted or cleared and do not count against the limit.
 *
 * The OS file object (see NanoApps sdk/hb_fs.c) has no seek; readers are
 * sequential and skip forward by reading. Every OS call holds the service fs
 * lock (hb_fs' one-shot helpers share state).
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "svc_fs.h"
#include "cache.h"

#define DIR_PATH   "/Data/NetEase/cache"
#define INDEX_PATH DIR_PATH "/index.txt"
#define CFG_PATH   "/Data/NetEase/cache.cfg"
#define NSLOTS     3      /* 0 player, 1 prefetch, 2 downloads */

/* ---- OS file object (addresses from NanoApps sdk/hb_fs.c, retailos 1.1.2) ---- */
typedef void (*fobj_open_fn) (void *o, const char *path, int mode, int vol, uint32_t a4, uint32_t a5, void *cache);
typedef void (*fobj_close_fn)(void *o);
typedef int  (*fobj_ready_fn)(void *o);
typedef int  (*fobj_read_fn) (void *o, uint32_t n, void *buf, uint32_t *got);
typedef int  (*fobj_write_fn)(void *o, uint32_t n, const void *buf, uint32_t *put);
typedef int  (*fobj_trunc_fn)(void *o, uint32_t len);
typedef int  (*fobj_sync_fn) (void *o);
#define FOBJ_OPEN  ((fobj_open_fn) (0x084137a8u | 1u))
#define FOBJ_CLOSE ((fobj_close_fn)(0x08423be0u | 1u))
#define FOBJ_READY ((fobj_ready_fn)(0x08417e18u | 1u))
#define FOBJ_READ  ((fobj_read_fn) (0x0841cddcu | 1u))
#define FOBJ_WRITE ((fobj_write_fn)(0x0841ba42u | 1u))
#define FOBJ_TRUNC ((fobj_trunc_fn)(0x0841b09eu | 1u))
#define FOBJ_SYNC  ((fobj_sync_fn) (0x0840718cu | 1u))
#define FOBJ_SIZE  0x400
#define FCACHE     0x1010

typedef struct {
    uint8_t obj[FOBJ_SIZE] __attribute__((aligned(8)));
    uint8_t cache[FCACHE] __attribute__((aligned(32)));
} fslot_t;

static bool f_open(fslot_t *f, const char *path, bool write)
{
    memset(f->cache, 0, sizeof f->cache);
    nano_mutex_lock(svc_fs_lock());
    FOBJ_OPEN(f->obj, path, write ? 0 : 1, 0, 0x1000, 1, f->cache);
    bool ok = FOBJ_READY(f->obj) != 0;
    if (!ok) FOBJ_CLOSE(f->obj);
    nano_mutex_unlock(svc_fs_lock());
    return ok;
}

/* ---- index ---- */

typedef struct {
    uint64_t id;
    uint32_t size;
    uint32_t stamp;      /* LRU clock */
    uint8_t  rank;
    uint8_t  flac;
    uint8_t  kept;
} entry_t;

static nano_mutex_t s_mx;
static entry_t *s_ent;
static int s_n, s_cap;
static uint64_t s_used, s_kept_bytes;     /* evictable / kept */
static int s_kept_n;
static uint32_t s_clock;
static uint32_t s_limit_mb = CACHE_DEFAULT_MB;
static volatile uint32_t s_init_state;      /* 0 no, 1 running, 2 done */
static uint64_t s_pinned[NSLOTS * 2];       /* ids open for reading/writing */

static const char *const LEVELS[] = { "standard", "higher", "exhigh", "lossless", "hires" };

int cache_level_rank(const char *level)
{
    for (int i = 0; i < 5; i++) if (level && !strcmp(level, LEVELS[i])) return i;
    if (level && (!strcmp(level, "jyeffect") || !strcmp(level, "sky") || !strcmp(level, "jymaster"))) return 4;
    return 0;
}

static void path_audio(char *out, size_t n, uint64_t id, bool flac)
{
    snprintf(out, n, DIR_PATH "/%llu.%s", (unsigned long long)id, flac ? "flac" : "mp3");
}
static void path_meta(char *out, size_t n, uint64_t id)
{
    snprintf(out, n, DIR_PATH "/%llu.txt", (unsigned long long)id);
}

static int find(uint64_t id)
{
    for (int i = 0; i < s_n; i++) if (s_ent[i].id == id) return i;
    return -1;
}

static bool pinned(uint64_t id)
{
    for (int i = 0; i < NSLOTS * 2; i++) if (s_pinned[i] == id) return true;
    return false;
}

static void save_index(void)
{
    size_t cap = (size_t)s_n * 48 + 16;
    char *b = malloc(cap);
    if (!b) return;
    size_t k = 0;
    for (int i = 0; i < s_n; i++)
        k += (size_t)snprintf(b + k, cap - k, "%llu %u %s %lu %lu %u\n", (unsigned long long)s_ent[i].id,
                              s_ent[i].rank, s_ent[i].flac ? "flac" : "mp3",
                              (unsigned long)s_ent[i].size, (unsigned long)s_ent[i].stamp, s_ent[i].kept);
    svc_fs_write(INDEX_PATH, b, (uint32_t)k);
    free(b);
}

static void remove_files(uint64_t id, bool flac)
{
    char p[64];
    path_audio(p, sizeof p, id, flac);
    svc_fs_remove(p);
    path_meta(p, sizeof p, id);
    svc_fs_remove(p);
}

static void forget(int i)      /* index only */
{
    if (s_ent[i].kept) { s_kept_bytes -= s_ent[i].size; s_kept_n--; }
    else s_used -= s_ent[i].size;
    s_ent[i] = s_ent[--s_n];
}

static void drop(int i)
{
    remove_files(s_ent[i].id, s_ent[i].flac);
    forget(i);
}

/* Evict least recently used (unpinned) songs until `need` more bytes fit. */
static bool make_room(uint64_t need)
{
    uint64_t limit = (uint64_t)s_limit_mb << 20;
    if (need > limit) return false;
    bool changed = false;
    while (s_used + need > limit) {
        int victim = -1;
        for (int i = 0; i < s_n; i++)
            if (!s_ent[i].kept && !pinned(s_ent[i].id) && (victim < 0 || s_ent[i].stamp < s_ent[victim].stamp)) victim = i;
        if (victim < 0) break;
        nano_log("cache: evict %llu (%lu bytes)", (unsigned long long)s_ent[victim].id, (unsigned long)s_ent[victim].size);
        drop(victim);
        changed = true;
    }
    if (changed) save_index();
    return s_used + need <= limit;
}

static bool add_entry(uint64_t id, int rank, bool flac, uint32_t size, bool kept)
{
    if (s_n == s_cap) {
        int nc = s_cap ? s_cap * 2 : 128;
        entry_t *ne = realloc(s_ent, (size_t)nc * sizeof *ne);
        if (!ne) return false;
        s_ent = ne;
        s_cap = nc;
    }
    s_ent[s_n++] = (entry_t){ id, size, ++s_clock, (uint8_t)rank, flac, kept };
    if (kept) { s_kept_bytes += size; s_kept_n++; }
    else s_used += size;
    return true;
}

static uint64_t parse_id(const char *name, const char **ext)
{
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    uint64_t id = 0;
    const char *p = base;
    while (*p >= '0' && *p <= '9') id = id * 10 + (uint64_t)(*p++ - '0');
    *ext = *p == '.' ? p + 1 : NULL;
    return p == base ? 0 : id;
}

void cache_init(void)
{
    if (!nano_atomic_cas(&s_init_state, 0, 1)) {
        while (s_init_state != 2) nano_sleep_ms(10);
        return;
    }
    nano_mutex_init(&s_mx);
    svc_fs_mkdir("/Data/NetEase");
    svc_fs_mkdir(DIR_PATH);

    uint32_t len = 0;
    char *cfg = (char *)svc_fs_read_all(CFG_PATH, &len);
    if (cfg) {
        unsigned v;
        if (sscanf(cfg, "limit_mb %u", &v) == 1) s_limit_mb = v;
        free(cfg);
    }

    char *idx = (char *)svc_fs_read_all(INDEX_PATH, &len);
    int dropped = 0;
    if (idx) {
        for (char *line = idx, *nl; line && *line; line = nl) {
            nl = strchr(line, '\n');
            if (nl) *nl++ = 0;
            unsigned long long id;
            unsigned rank;
            char ext[8];
            unsigned long size, stamp;
            unsigned kept = 0;
            if (sscanf(line, "%llu %u %7s %lu %lu %u", &id, &rank, ext, &size, &stamp, &kept) < 5 || !id) continue;
            bool flac = !strcmp(ext, "flac");
            char p[64];
            path_audio(p, sizeof p, id, flac);
            nano_mutex_lock(svc_fs_lock());
            uint32_t real = hb_fs_exists(p) ? hb_fs_size(p) : 0;
            nano_mutex_unlock(svc_fs_lock());
            if (real != size || find(id) >= 0) { dropped++; continue; }
            if (add_entry(id, (int)rank, flac, (uint32_t)size, kept != 0)) s_ent[s_n - 1].stamp = (uint32_t)stamp;
            if (stamp > s_clock) s_clock = (uint32_t)stamp;
        }
        free(idx);
    }

    /* remove files no index line accounts for (interrupted downloads) */
    static hb_dir_t d;
    char name[160];
    bool is_dir = false;
    uint64_t junk[32];
    int nj = 0;
    char jext[32][6];
    nano_mutex_lock(svc_fs_lock());
    hb_fs_dir_open(&d, DIR_PATH, false);
    while (nj < 32 && hb_fs_dir_next(&d, name, sizeof name, &is_dir)) {
        if (is_dir) continue;
        const char *ext;
        uint64_t id = parse_id(name, &ext);
        if (!id || !ext) continue;
        if (find(id) >= 0) continue;
        junk[nj] = id;
        strlcpy(jext[nj], ext, sizeof jext[nj]);
        nj++;
    }
    hb_fs_dir_close(&d);
    nano_mutex_unlock(svc_fs_lock());
    for (int i = 0; i < nj; i++) {
        char p[64];
        snprintf(p, sizeof p, DIR_PATH "/%llu.%s", (unsigned long long)junk[i], jext[i]);
        svc_fs_remove(p);
    }
    if (dropped || nj) save_index();
    make_room(0);
    nano_log("cache: %d songs, %lu MB of %lu MB, %d downloads %lu MB (dropped %d, removed %d stray files)",
             s_n - s_kept_n, (unsigned long)(s_used >> 20), (unsigned long)s_limit_mb, s_kept_n,
             (unsigned long)(s_kept_bytes >> 20), dropped, nj);
    nano_dmb();
    s_init_state = 2;
}

void cache_set_limit_mb(uint32_t mb)
{
    cache_init();
    nano_mutex_lock(&s_mx);
    s_limit_mb = mb;
    char b[32];
    int n = snprintf(b, sizeof b, "limit_mb %lu\n", (unsigned long)mb);
    svc_fs_write(CFG_PATH, b, (uint32_t)n);
    make_room(0);
    nano_mutex_unlock(&s_mx);
}

uint32_t cache_limit_mb(void) { return s_limit_mb; }
uint64_t cache_used_bytes(void) { return s_used; }
int cache_count(void) { return s_n - s_kept_n; }
int cache_kept_count(void) { return s_kept_n; }
uint64_t cache_kept_bytes(void) { return s_kept_bytes; }

bool cache_is_kept(uint64_t id)
{
    if (s_init_state != 2) return false;
    nano_mutex_lock(&s_mx);
    int i = find(id);
    bool r = i >= 0 && s_ent[i].kept;
    nano_mutex_unlock(&s_mx);
    return r;
}

bool cache_keep(uint64_t id, int min_rank)
{
    cache_init();
    nano_mutex_lock(&s_mx);
    int i = find(id);
    bool ok = i >= 0 && s_ent[i].rank >= min_rank;
    if (ok && !s_ent[i].kept) {
        s_used -= s_ent[i].size;
        s_kept_bytes += s_ent[i].size;
        s_kept_n++;
        s_ent[i].kept = 1;
        save_index();
    }
    nano_mutex_unlock(&s_mx);
    return ok;
}

void cache_unkeep(uint64_t id, bool delete_file)
{
    cache_init();
    nano_mutex_lock(&s_mx);
    int i = find(id);
    if (i >= 0 && s_ent[i].kept) {
        if (delete_file && !pinned(id)) drop(i);
        else {
            s_kept_bytes -= s_ent[i].size; s_kept_n--;
            s_used += s_ent[i].size;
            s_ent[i].kept = 0;
            make_room(0);
        }
        save_index();
    }
    nano_mutex_unlock(&s_mx);
}

/* Kept ids, most recently downloaded/played first. */
int cache_kept_list(uint64_t *ids, int max)
{
    cache_init();
    nano_mutex_lock(&s_mx);
    int n = 0;
    for (int i = 0; i < s_n && n < max; i++) if (s_ent[i].kept) ids[n++] = s_ent[i].id;
    /* sort by stamp, newest first (n is small; insertion sort) */
    for (int a = 1; a < n; a++) {
        uint64_t v = ids[a];
        uint32_t sv = s_ent[find(v)].stamp;
        int b = a - 1;
        while (b >= 0 && s_ent[find(ids[b])].stamp < sv) { ids[b + 1] = ids[b]; b--; }
        ids[b + 1] = v;
    }
    nano_mutex_unlock(&s_mx);
    return n;
}

void cache_clear(void)
{
    cache_init();
    nano_mutex_lock(&s_mx);
    for (int i = s_n - 1; i >= 0; i--) if (!s_ent[i].kept && !pinned(s_ent[i].id)) drop(i);
    save_index();
    nano_mutex_unlock(&s_mx);
}

static void read_meta(uint64_t id, cache_meta_t *m)
{
    memset(m, 0, sizeof *m);
    char p[64];
    path_meta(p, sizeof p, id);
    uint32_t len = 0;
    char *t = (char *)svc_fs_read_all(p, &len);
    if (!t) return;
    char *f[4] = { 0 };
    char *s = t;
    for (int i = 0; i < 4 && s; i++) {
        f[i] = s;
        s = strchr(s, '\n');
        if (s) *s++ = 0;
    }
    if (f[0]) strlcpy(m->title, f[0], sizeof m->title);
    if (f[1]) strlcpy(m->artist, f[1], sizeof m->artist);
    if (f[2]) strlcpy(m->album, f[2], sizeof m->album);
    if (f[3]) m->duration_ms = (uint32_t)strtoul(f[3], NULL, 10);
    free(t);
}

bool cache_meta(uint64_t id, cache_meta_t *m)
{
    read_meta(id, m);
    return m->title[0] != 0;
}

bool cache_has(uint64_t id, int min_rank)
{
    if (s_init_state != 2) return false;
    nano_mutex_lock(&s_mx);
    int i = find(id);
    bool r = i >= 0 && s_ent[i].rank >= min_rank;
    nano_mutex_unlock(&s_mx);
    return r;
}

bool cache_lookup(uint64_t id, int min_rank, cache_hit_t *hit, cache_meta_t *meta)
{
    cache_init();
    nano_mutex_lock(&s_mx);
    int i = find(id);
    bool ok = i >= 0 && s_ent[i].rank >= min_rank;
    if (ok) {
        s_ent[i].stamp = ++s_clock;
        path_audio(hit->path, sizeof hit->path, id, s_ent[i].flac);
        strlcpy(hit->ext, s_ent[i].flac ? "flac" : "mp3", sizeof hit->ext);
        strlcpy(hit->level, LEVELS[s_ent[i].rank < 5 ? s_ent[i].rank : 4], sizeof hit->level);
        hit->size = s_ent[i].size;
        save_index();
    }
    nano_mutex_unlock(&s_mx);
    if (ok && meta) read_meta(id, meta);
    return ok;
}

/* ---- reader ---- */

struct cache_rd { fslot_t f; bool open; int slot; };
static cache_rd_t s_rd[NSLOTS];

cache_rd_t *cache_open_read(const char *path, int slot)
{
    cache_rd_t *r = &s_rd[slot];
    if (r->open) cache_close_read(r);
    if (!f_open(&r->f, path, false)) return NULL;
    r->open = true;
    r->slot = slot;
    const char *ext;
    s_pinned[slot] = parse_id(path, &ext);
    return r;
}

int cache_read(cache_rd_t *r, void *buf, uint32_t n)
{
    if (!r || !r->open) return -1;
    uint64_t got = 0;
    nano_mutex_lock(svc_fs_lock());
    int rc = FOBJ_READ(r->f.obj, n, buf, (uint32_t *)&got);
    nano_mutex_unlock(svc_fs_lock());
    return rc == 0 ? (int)(uint32_t)got : -1;
}

bool cache_skip(cache_rd_t *r, uint32_t n)
{
    uint8_t *tmp = malloc(32768);
    if (!tmp) return false;
    while (n) {
        int got = cache_read(r, tmp, n > 32768 ? 32768 : n);
        if (got <= 0) break;
        n -= (uint32_t)got;
    }
    free(tmp);
    return n == 0;
}

void cache_close_read(cache_rd_t *r)
{
    if (!r || !r->open) return;
    nano_mutex_lock(svc_fs_lock());
    FOBJ_CLOSE(r->f.obj);
    nano_mutex_unlock(svc_fs_lock());
    r->open = false;
    s_pinned[r->slot] = 0;
}

/* ---- writer ----------------------------------------------------------------
   The writer can rewrite the file's tags on the fly: an MP3 gets an ID3v2.4 tag
   with the song's title / artist / album / length in place of whatever ID3v2
   tag the stream starts with, a FLAC gets a VORBIS_COMMENT block in place of
   its own (and its PADDING). `size` and cache_written() count source bytes, the
   index records the file size. */

enum { TAG_PASS = 0, TAG_MP3_HEAD, TAG_MP3_SKIP, TAG_FLAC_MAGIC, TAG_FLAC_HDR, TAG_FLAC_COPY, TAG_FLAC_SKIP };

struct cache_wr {
    fslot_t f;
    bool open, failed;
    int slot;
    uint64_t id;
    int rank;
    bool flac;
    uint32_t size, src, put;     /* source size, source bytes taken, file bytes written */
    volatile bool keep;
    /* tag rewriting */
    int tstate;
    uint8_t hdr[10];
    uint32_t hn, left;           /* header bytes buffered, bytes left in the current skip/copy */
    bool last;                   /* the FLAC block being handled is the last one */
    char *tag;                   /* our tag, written when its place is reached */
    uint32_t tag_len;
};
static cache_wr_t s_wr[NSLOTS];

static bool raw_write(cache_wr_t *w, const void *data, uint32_t n)
{
    if (!n) return true;
    uint64_t put = 0;
    nano_mutex_lock(svc_fs_lock());
    int rc = FOBJ_WRITE(w->f.obj, n, data, (uint32_t *)&put);
    nano_mutex_unlock(svc_fs_lock());
    if (rc != 0 || (uint32_t)put != n) {
        nano_log("cache: write failed (%d), disk full?", rc);
        w->failed = true;
        return false;
    }
    w->put += n;
    return true;
}

static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put_syncsafe(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 21) & 0x7f); p[1] = (uint8_t)((v >> 14) & 0x7f);
    p[2] = (uint8_t)((v >> 7) & 0x7f);  p[3] = (uint8_t)(v & 0x7f);
}

static uint32_t id3_frame(uint8_t *o, const char *fid, const char *text)
{
    uint32_t n = (uint32_t)strlen(text);
    if (!n) return 0;
    memcpy(o, fid, 4);
    put_syncsafe(o + 4, n + 1);
    o[8] = o[9] = 0;
    o[10] = 3;                   /* UTF-8 */
    memcpy(o + 11, text, n);
    return 11 + n;
}

static char *make_id3(const cache_meta_t *m, uint32_t *len)
{
    uint32_t cap = 10 + 4 * 11 + (uint32_t)(strlen(m->title) + strlen(m->artist) + strlen(m->album)) + 16;
    uint8_t *t = malloc(cap);
    if (!t) return NULL;
    uint32_t n = 10;
    char ms[16];
    snprintf(ms, sizeof ms, "%lu", (unsigned long)m->duration_ms);
    n += id3_frame(t + n, "TIT2", m->title);
    n += id3_frame(t + n, "TPE1", m->artist);
    n += id3_frame(t + n, "TALB", m->album);
    if (m->duration_ms) n += id3_frame(t + n, "TLEN", ms);
    memcpy(t, "ID3\x04\x00\x00", 6);
    put_syncsafe(t + 6, n - 10);
    *len = n;
    return (char *)t;
}

static uint32_t vc_field(uint8_t *o, const char *key, const char *val)
{
    uint32_t k = (uint32_t)strlen(key), v = (uint32_t)strlen(val);
    if (!v) return 0;
    uint32_t n = k + 1 + v;
    o[0] = (uint8_t)n; o[1] = (uint8_t)(n >> 8); o[2] = (uint8_t)(n >> 16); o[3] = (uint8_t)(n >> 24);
    memcpy(o + 4, key, k);
    o[4 + k] = '=';
    memcpy(o + 5 + k, val, v);
    return 4 + n;
}

/* a complete METADATA_BLOCK (header included), flagged as the last one */
static char *make_vorbis(const cache_meta_t *m, uint32_t *len)
{
    static const char vendor[] = "NanoNCM";
    uint32_t cap = 4 + 4 + sizeof vendor + 4 + 3 * 4 + 32 +
                   (uint32_t)(strlen(m->title) + strlen(m->artist) + strlen(m->album));
    uint8_t *t = malloc(cap);
    if (!t) return NULL;
    uint32_t n = 4, v = sizeof vendor - 1, cnt = 0;
    t[n] = (uint8_t)v; t[n + 1] = t[n + 2] = t[n + 3] = 0;
    memcpy(t + n + 4, vendor, v);
    n += 4 + v;
    uint32_t cpos = n;
    n += 4;
    uint32_t k;
    if ((k = vc_field(t + n, "TITLE", m->title))) { n += k; cnt++; }
    if ((k = vc_field(t + n, "ARTIST", m->artist))) { n += k; cnt++; }
    if ((k = vc_field(t + n, "ALBUM", m->album))) { n += k; cnt++; }
    t[cpos] = (uint8_t)cnt; t[cpos + 1] = t[cpos + 2] = t[cpos + 3] = 0;
    uint32_t body = n - 4;
    t[0] = 0x80 | 4;
    t[1] = (uint8_t)(body >> 16); t[2] = (uint8_t)(body >> 8); t[3] = (uint8_t)body;
    *len = n;
    return (char *)t;
}

static bool write_tag(cache_wr_t *w)
{
    bool ok = !w->tag || raw_write(w, w->tag, w->tag_len);
    free(w->tag);
    w->tag = NULL;
    return ok;
}

cache_wr_t *cache_write_begin(uint64_t id, const char *level, const char *ext, uint32_t size, int slot, bool keep,
                              const cache_meta_t *tag)
{
    cache_init();
    if ((!s_limit_mb && !keep) || !size) return NULL;
    cache_wr_t *w = &s_wr[slot];
    if (w->open) cache_write_end(w, NULL);
    bool flac = !strcmp(ext, "flac");
    if (strcmp(ext, "mp3") && !flac) return NULL;
    nano_mutex_lock(&s_mx);
    for (int i = 0; i < NSLOTS; i++)
        if (s_wr[i].open && s_wr[i].id == id) { nano_mutex_unlock(&s_mx); return NULL; }   /* already being written */
    int old = find(id);
    if (old >= 0 && pinned(id)) { nano_mutex_unlock(&s_mx); return NULL; }
    if (old >= 0) { keep = keep || s_ent[old].kept; drop(old); save_index(); }
    bool room = keep || make_room(size);
    nano_mutex_unlock(&s_mx);
    if (!room) return NULL;
    char p[64];
    path_audio(p, sizeof p, id, flac);
    if (!f_open(&w->f, p, true)) { nano_log("cache: cannot create %s", p); return NULL; }
    w->open = true;
    w->failed = false;
    w->slot = slot;
    w->id = id;
    w->rank = cache_level_rank(level);
    w->flac = flac;
    w->size = size;
    w->src = w->put = 0;
    w->keep = keep;
    w->hn = w->left = 0;
    w->last = false;
    w->tag = NULL;
    w->tag_len = 0;
    w->tstate = TAG_PASS;
    if (tag && tag->title[0]) {
        w->tag = flac ? make_vorbis(tag, &w->tag_len) : make_id3(tag, &w->tag_len);
        if (w->tag) w->tstate = flac ? TAG_FLAC_MAGIC : TAG_MP3_HEAD;
    }
    s_pinned[NSLOTS + slot] = id;
    return w;
}

void cache_write_keep(cache_wr_t *w, bool keep) { if (w && w->open) w->keep = keep; }

/* Feed source bytes through the tag rewriter. */
static bool feed(cache_wr_t *w, const uint8_t *d, uint32_t n)
{
    while (n) {
        uint32_t k;
        switch (w->tstate) {
        case TAG_PASS:
            return raw_write(w, d, n);
        case TAG_MP3_HEAD:                       /* first 10 bytes: an ID3v2 header? */
            k = 10 - w->hn; if (k > n) k = n;
            memcpy(w->hdr + w->hn, d, k); w->hn += k; d += k; n -= k;
            if (w->hn < 10) break;
            if (!write_tag(w)) return false;
            if (!memcmp(w->hdr, "ID3", 3) && w->hdr[3] < 5 && !((w->hdr[6] | w->hdr[7] | w->hdr[8] | w->hdr[9]) & 0x80)) {
                w->left = ((uint32_t)w->hdr[6] << 21 | (uint32_t)w->hdr[7] << 14 | (uint32_t)w->hdr[8] << 7 | w->hdr[9])
                          + ((w->hdr[5] & 0x10) ? 10u : 0u);
                w->tstate = TAG_MP3_SKIP;
            } else {
                w->tstate = TAG_PASS;
                if (!raw_write(w, w->hdr, 10)) return false;
            }
            break;
        case TAG_MP3_SKIP:
        case TAG_FLAC_SKIP:
            k = w->left < n ? w->left : n;
            d += k; n -= k; w->left -= k;
            if (w->left) break;
            if (w->tstate == TAG_MP3_SKIP) w->tstate = TAG_PASS;
            else if (w->last) { if (!write_tag(w)) return false; w->tstate = TAG_PASS; }
            else { w->tstate = TAG_FLAC_HDR; w->hn = 0; }
            break;
        case TAG_FLAC_MAGIC:
            k = 4 - w->hn; if (k > n) k = n;
            memcpy(w->hdr + w->hn, d, k); w->hn += k; d += k; n -= k;
            if (w->hn < 4) break;
            if (!raw_write(w, w->hdr, 4)) return false;
            if (memcmp(w->hdr, "fLaC", 4)) { free(w->tag); w->tag = NULL; w->tstate = TAG_PASS; }
            else { w->tstate = TAG_FLAC_HDR; w->hn = 0; }
            break;
        case TAG_FLAC_HDR:
            k = 4 - w->hn; if (k > n) k = n;
            memcpy(w->hdr + w->hn, d, k); w->hn += k; d += k; n -= k;
            if (w->hn < 4) break;
            {
                int type = w->hdr[0] & 0x7f;
                w->last = (w->hdr[0] & 0x80) != 0;
                w->left = (uint32_t)w->hdr[1] << 16 | (uint32_t)w->hdr[2] << 8 | w->hdr[3];
                if (type == 4 || type == 1) w->tstate = TAG_FLAC_SKIP;      /* VORBIS_COMMENT / PADDING */
                else {
                    w->hdr[0] &= 0x7f;                                     /* ours comes last */
                    if (!raw_write(w, w->hdr, 4)) return false;
                    w->tstate = TAG_FLAC_COPY;
                }
                if (!w->left) {   /* empty block */
                    if (w->last) { if (!write_tag(w)) return false; w->tstate = TAG_PASS; }
                    else { w->tstate = TAG_FLAC_HDR; w->hn = 0; }
                }
            }
            break;
        case TAG_FLAC_COPY:
            k = w->left < n ? w->left : n;
            if (!raw_write(w, d, k)) return false;
            d += k; n -= k; w->left -= k;
            if (w->left) break;
            if (w->last) { if (!write_tag(w)) return false; w->tstate = TAG_PASS; }
            else { w->tstate = TAG_FLAC_HDR; w->hn = 0; }
            break;
        }
    }
    return true;
}

bool cache_write(cache_wr_t *w, const void *data, uint32_t n)
{
    if (!w || !w->open || w->failed) return false;
    if (w->src + n > w->size) { w->failed = true; return false; }
    if (!feed(w, data, n)) { w->failed = true; return false; }
    w->src += n;
    return true;
}

uint32_t cache_written(cache_wr_t *w) { return w && w->open ? w->src : 0; }

void cache_write_end(cache_wr_t *w, const cache_meta_t *meta)
{
    if (!w || !w->open) return;
    nano_mutex_lock(svc_fs_lock());
    FOBJ_TRUNC(w->f.obj, w->put);
    FOBJ_SYNC(w->f.obj);
    FOBJ_CLOSE(w->f.obj);
    nano_mutex_unlock(svc_fs_lock());
    w->open = false;
    free(w->tag);
    w->tag = NULL;
    s_pinned[NSLOTS + w->slot] = 0;
    bool complete = meta && !w->failed && w->src == w->size && w->tstate == TAG_PASS;
    if (!complete) {
        remove_files(w->id, w->flac);
        return;
    }
    char p[64];
    path_meta(p, sizeof p, w->id);
    char *t = malloc(512);
    if (t) {
        int n = snprintf(t, 512, "%s\n%s\n%s\n%lu\n", meta->title, meta->artist, meta->album,
                         (unsigned long)meta->duration_ms);
        svc_fs_write(p, t, (uint32_t)n);
        free(t);
    }
    nano_mutex_lock(&s_mx);
    int old = find(w->id);
    bool keep = w->keep;
    if (old >= 0) { keep = keep || s_ent[old].kept; forget(old); }
    add_entry(w->id, w->rank, w->flac, w->put, keep);
    save_index();
    nano_mutex_unlock(&s_mx);
    nano_log("cache: stored %llu %s (%lu KB)%s, %d songs %lu MB", (unsigned long long)w->id,
             w->flac ? "flac" : "mp3", (unsigned long)(w->put >> 10), keep ? " [download]" : "",
             s_n, (unsigned long)((s_used + s_kept_bytes) >> 20));
}

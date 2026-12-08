/* cache.h — on-disk LRU cache of streamed songs (/Data/NetEase/cache). */
#ifndef PLAYER_CACHE_H
#define PLAYER_CACHE_H
#include <stdint.h>
#include <stdbool.h>

#define CACHE_DEFAULT_MB 1024

typedef struct {
    char title[128], artist[128], album[128];
    uint32_t duration_ms;
} cache_meta_t;

typedef struct {
    char path[64];
    char ext[8];        /* "mp3" / "flac" */
    char level[16];
    uint32_t size;
} cache_hit_t;

/* Rank of a quality level name (standard < higher < exhigh < lossless < hires). */
int  cache_level_rank(const char *level);

void cache_init(void);                         /* load index, drop orphans; idempotent */
void cache_set_limit_mb(uint32_t mb);          /* 0 disables caching (and empties it) */
uint32_t cache_limit_mb(void);
uint64_t cache_used_bytes(void);
int  cache_count(void);                        /* evictable songs */

/* Downloads: cache entries flagged "kept" (never evicted or cleared). */
int  cache_kept_count(void);
uint64_t cache_kept_bytes(void);
bool cache_is_kept(uint64_t id);
bool cache_keep(uint64_t id, int min_rank);    /* flag an existing entry; false if absent */
void cache_unkeep(uint64_t id, bool delete_file);
int  cache_kept_list(uint64_t *ids, int max);  /* newest first */
bool cache_meta(uint64_t id, cache_meta_t *m);
void cache_clear(void);

/* A cached copy of `id` at `min_rank` or better; marks it most recently used. */
bool cache_lookup(uint64_t id, int min_rank, cache_hit_t *hit, cache_meta_t *meta);
bool cache_has(uint64_t id, int min_rank);

/* Sequential reader over a cached file (one slot per thread role). */
typedef struct cache_rd cache_rd_t;
cache_rd_t *cache_open_read(const char *path, int slot);
int  cache_read(cache_rd_t *r, void *buf, uint32_t n);      /* bytes, 0 = EOF, <0 error */
bool cache_skip(cache_rd_t *r, uint32_t n);                 /* forward seek by reading */
void cache_close_read(cache_rd_t *r);

/* Writer: begin evicts to make room for `size` bytes and opens the file; end
   adds it to the index only when exactly `size` bytes arrived. */
typedef struct cache_wr cache_wr_t;
/* `tag`: rewrite the file's tags with this metadata (NULL = store as received).
   On NULL, *why (if given) says why: */
enum { CACHE_WR_OFF = 1, CACHE_WR_FORMAT, CACHE_WR_BUSY, CACHE_WR_FULL, CACHE_WR_IO };
cache_wr_t *cache_write_begin(uint64_t id, const char *level, const char *ext, uint32_t size, int slot, bool keep,
                              const cache_meta_t *tag, int *why);
bool cache_busy(uint64_t id);                     /* open for writing, or for reading */
void cache_write_keep(cache_wr_t *w, bool keep);  /* store as a download (kept) when it completes */
bool cache_write(cache_wr_t *w, const void *data, uint32_t n);
uint32_t cache_written(cache_wr_t *w);            /* source bytes taken */
void cache_write_end(cache_wr_t *w, const cache_meta_t *meta);   /* meta NULL = abandon */

#endif

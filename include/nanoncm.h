/*
 * nanoncm.h — API of NanoNCM, the resident NetEase Cloud Music service
 * (API client, streaming player, song cache, downloads) for iPod nano 7.
 *
 * NanoNCM is a relocatable blob (/Library/NanoNCM/nanoncm.hbapp) loaded once
 * per boot, like NanoNET, on which it depends for all networking: the loader
 * passes the NanoNET API to its entry (ncm_connect in apps/common does this).
 * Apps find a running instance through /Data/NetEase/service.loc
 * ("<hex addr> <hex nonce>") and validate {magic, self, nonce, version}.
 *
 * Every call here is non-blocking or bounded (safe from the LVGL UI task).
 * Long operations are asynchronous requests polled by id.
 */
#ifndef NANONCM_H
#define NANONCM_H

#include <stdint.h>
#include <stdbool.h>
#include "nano_os.h"
#include "nanonet.h"

#define NANONCM_MAGIC    0x534d434eu   /* 'NCMS' */
#define NANONCM_VERSION  1u
#define NANONCM_PATH     "/Library/NanoNCM/nanoncm.hbapp"
#define NANONCM_LOC_PATH "/Data/NetEase/service.loc"
#define NANONCM_DATA_DIR "/Data/NetEase"

/* ---- HTTP / NetEase requests ---- */
typedef enum { NCM_REQ_FREE = 0, NCM_REQ_PENDING, NCM_REQ_DONE, NCM_REQ_FAILED } ncm_req_state_t;

/* ---- player ---- */
typedef enum { NCM_PLAY_STOPPED = 0, NCM_PLAY_LOADING, NCM_PLAY_PLAYING, NCM_PLAY_PAUSED, NCM_PLAY_ERROR } ncm_play_state_t;

typedef struct {
    ncm_play_state_t state;
    uint64_t song_id;
    char     title[128];
    char     artist[128];
    char     album[128];
    char     level[16];        /* standard / higher / exhigh / lossless / hires */
    char     codec[8];         /* mp3 / flac */
    uint32_t bitrate;          /* bits per second */
    uint32_t sample_rate;
    uint32_t duration_ms;
    uint32_t position_ms;
    uint32_t buffered_pct;
    int32_t  repeat;           /* NCM_REPEAT_* */
    int32_t  queue_index;
    int32_t  queue_len;
    int32_t  last_error;
    char     message[96];
} ncm_player_status_t;

/* repeat modes (player_set_repeat) */
enum { NCM_REPEAT_OFF = 0, NCM_REPEAT_ALL, NCM_REPEAT_ONE };

typedef struct {
    int32_t  pending;            /* queued + in progress (not paused / failed) */
    int32_t  paused, failed;     /* queue items in those states */
    uint64_t current_id;
    uint32_t current_got, current_size;
    uint32_t done;               /* completed since boot */
    bool     waiting_for_player; /* the current item waits while the player streams */
    int32_t  kept_songs;
    uint32_t kept_mb;
    uint32_t gen;                /* bumps whenever the queue or an item's state changes */
} ncm_dl_status_t;

/* one download-queue item (finished ones leave the queue and show up in dl_list) */
typedef enum { NCM_DL_QUEUED = 0, NCM_DL_ACTIVE, NCM_DL_PAUSED, NCM_DL_FAILED } ncm_dl_state_t;
typedef enum { NCM_DLR_NONE = 0, NCM_DLR_UNAVAILABLE, NCM_DLR_TRIAL, NCM_DLR_NETWORK, NCM_DLR_STORAGE, NCM_DLR_FORMAT } ncm_dl_reason_t;
#define NCM_DLF_VIA_PLAYER 0x01   /* being saved from the playback stream */
#define NCM_DLF_WAITING    0x02   /* yielded the network to the player */
typedef struct {
    uint64_t id;
    uint8_t  state;              /* ncm_dl_state_t */
    uint8_t  reason;             /* ncm_dl_reason_t, for NCM_DL_FAILED */
    uint8_t  flags;              /* NCM_DLF_* */
    uint8_t  _pad;
    int32_t  code;               /* NetEase code when unavailable */
    uint32_t got, total;         /* bytes */
    char     title[64];
    char     artist[48];
} ncm_dl_item_t;

enum { NCM_DL_OP_PAUSE = 1, NCM_DL_OP_RESUME, NCM_DL_OP_CANCEL };   /* RESUME also retries a failed item */

typedef struct nanoncm_api {
    uint32_t magic;
    uint32_t version;
    struct nanoncm_api *self;
    uint32_t nonce;
    volatile uint32_t alive_ms;       /* heartbeat: nano_ms() every 100 ms; RAM
                                         survives a reboot, so a stale image keeps
                                         a valid header but an old/new-boot time */
    uint32_t size;                    /* sizeof(nanoncm_api_t) in the service */
    nano_log_ring_t *log;

    /* service */
    void     (*heap_stats)(uint32_t *svc_used, uint32_t *svc_peak, uint32_t *os_free, uint32_t *os_largest);

    /* the NanoNET instance this service runs on (Bluetooth PAN, sockets) */
    nanonet_api_t *net;

    /* NetEase API: returns a request id (>0) or negative error. The response
       body (JSON, NUL-terminated) stays owned by the service until req_free. */
    int      (*ncm_call)(const char *api_path, const char *json_params, int crypto); /* 0 eapi, 1 weapi */
    ncm_req_state_t (*req_poll)(int id, const char **body, uint32_t *len, int *http_status);
    void     (*req_free)(int id);
    bool     (*ncm_logged_in)(void);
    void     (*ncm_logout)(void);
    const char *(*ncm_cookie)(void);

    /* player */
    int      (*player_set_queue)(const uint64_t *ids, int count, int start);
    int      (*player_play_index)(int index);
    void     (*player_pause)(bool pause);
    void     (*player_stop)(void);
    void     (*player_next)(void);
    void     (*player_prev)(void);
    void     (*player_seek)(uint32_t ms);
    void     (*player_set_level)(const char *level);
    void     (*player_set_volume)(int vol);           /* 0..100 */
    void     (*player_get_status)(ncm_player_status_t *out);

    /* shared assets loaded once per boot (fonts, IME dictionary) */
    const void *(*asset)(const char *name, uint32_t *len);

    /* song cache (/Data/NetEase/cache) */
    void     (*cache_info)(uint32_t *limit_mb, uint32_t *used_mb, int *songs);
    void     (*cache_set_limit)(uint32_t limit_mb);    /* 0 = off (empties it) */
    void     (*cache_clear)(void);                   /* keeps downloads */

    /* downloads: songs kept in the cache for good (played offline like cache hits) */
    int      (*dl_add)(const uint64_t *ids, int count);   /* returns how many were queued */
    void     (*dl_status)(ncm_dl_status_t *out);
    void     (*dl_cancel)(void);                          /* drop the whole queue */
    int      (*dl_list)(uint64_t *ids, int max);          /* downloaded ids, newest first */
    bool     (*dl_is_kept)(uint64_t id);
    void     (*dl_remove)(uint64_t id);                   /* delete the file */
    bool     (*dl_meta)(uint64_t id, char *title, int title_len, char *artist, int artist_len, uint32_t *duration_ms);

    /* v2 */
    void     (*player_set_repeat)(int mode);              /* NCM_REPEAT_* */
    int      (*dl_queue)(ncm_dl_item_t *out, int start, int max);   /* copies items, returns the queue length */
    void     (*dl_ctl)(uint64_t id, int op);              /* NCM_DL_OP_*; id 0 = every item */

    /* v3 */
    /* A shared asset in parts of *part_size bytes (the last one may be
       shorter), so no single large block is needed (the 1.4 MB CJK font often
       did not fit in one). NULL if it cannot be loaded; valid until reboot. */
    const void *const *(*asset_parts)(const char *name, uint32_t *len, uint32_t *part_size);
    /* downloads not yet in the iPod's own music library (NCM_LIBRARY_PATH) */
    int      (*dl_unsynced)(void);
    /* Music Sync (NanoSYNC) adds downloads to the music library on the iPod.
       NCM_MS_INSTALLED: 1 if it is installed. NCM_MS_REQUEST: ask it to sync
       when it next opens, and open it on the next return to the Home screen
       (/Apps/.autolaunch); 1 on success. NCM_MS_CANCEL: withdraw that. */
    int      (*musicsync)(int op);
} nanoncm_api_t;

enum { NCM_MS_INSTALLED = 0, NCM_MS_REQUEST, NCM_MS_CANCEL };
#define NCM_LIBRARY_PATH   NANONCM_DATA_DIR "/ipod_library.txt"     /* "<id> <pid> <location>" */
#define NCM_MS_REQ_PATH    NANONCM_DATA_DIR "/musicsync.request"
#define NCM_MS_APP_PATH    "/Apps/MusicSync.nanoapp/app.hbapp"
#define NCM_MS_SBID        "hb.musicsync"

/* Blob entry: op 0 = init (idempotent); arg = the running nanonet_api_t*. */
typedef nanoncm_api_t *(*nanoncm_entry_t)(int op, void *arg);

#endif

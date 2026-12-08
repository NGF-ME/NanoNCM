/* fobj.h — the OS file object (addresses from NanoApps sdk/hb_fs.c,
   retailos 1.1.2), for sequential reads/writes without loading whole files.
   Hold svc_fs_lock() around every call: hb_fs is not reentrant. */
#ifndef FOBJ_H
#define FOBJ_H
#include <stdint.h>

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

#endif

/* svc_fs.h — serialized file access for service threads (hb_fs is not reentrant). */
#ifndef SVC_FS_H
#define SVC_FS_H
#include <stdint.h>
#include <stdbool.h>
#include "nano_os.h"
void     svc_fs_init(void);
bool     svc_fs_write(const char *path, const void *data, uint32_t len);
uint8_t *svc_fs_read_all(const char *path, uint32_t *len);   /* malloc'd, NUL-terminated */
bool     svc_fs_mkdir(const char *path);
bool     svc_fs_remove(const char *path);
nano_mutex_t *svc_fs_lock(void);   /* hold around direct OS file-object calls */
#endif

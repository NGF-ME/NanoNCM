/* tls.h — only the DRBG is needed here (NetEase request crypto). */
#ifndef NCM_TLS_H
#define NCM_TLS_H
#include "net.h"
static inline void tls_random(void *out, uint32_t len) { g_net->random(out, len); }
#endif

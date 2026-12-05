/* net.h — NanoNCM reaches the network only through NanoNET's API table. */
#ifndef NCM_NET_H
#define NCM_NET_H
#include "nanonet.h"
extern nanonet_api_t *g_net;    /* set once by payload_entry, never NULL after */
#endif

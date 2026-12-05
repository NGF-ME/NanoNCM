/* ncm_client.h — find or load NanoNCM (and the NanoNET it runs on) from an app. */
#ifndef NCM_CLIENT_H
#define NCM_CLIENT_H
#include "nanoncm.h"
/* Returns the running NanoNCM, loading NanoNET and/or NanoNCM if this boot
   has none yet, or NULL with a short reason in *err. Call from the UI task. */
nanoncm_api_t *ncm_connect(const char **err);
#endif

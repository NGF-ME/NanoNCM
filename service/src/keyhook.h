#ifndef KEYHOOK_H
#define KEYHOOK_H
#include <stdbool.h>
enum { KEY_TOGGLE = 1, KEY_PLAY, KEY_PAUSE, KEY_NEXT, KEY_PREV };
/* Runs on the OS UI task; return true to swallow the key. */
typedef bool (*keyhook_handler_t)(int key);
bool keyhook_install(keyhook_handler_t handler);
#endif

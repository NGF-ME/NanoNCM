#ifndef POWERHOOK_H
#define POWERHOOK_H
#include <stdbool.h>
/* Called from OS power-management tasks: must be quick and lock-free. */
typedef bool (*powerhook_busy_t)(void);
bool powerhook_install(powerhook_busy_t busy);
#endif

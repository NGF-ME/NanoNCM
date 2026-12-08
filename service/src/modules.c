/* modules.c — fill the API table from each module. */
#include <string.h>
#include "svc.h"
#include "ncm.h"
#include "player.h"
void svc_asset_fill_api(nanoncm_api_t *a);
void svc_library_fill_api(nanoncm_api_t *a);

/* mbedTLS platform hook (MBEDTLS_PLATFORM_SETBUF_MACRO); no stdio here */
void mbedtls_ncm_setbuf(void *f, char *b) { (void)f; (void)b; }

void svc_fill_api(nanoncm_api_t *a)
{
    ncm_init(a);
    player_fill_api(a);
    svc_asset_fill_api(a);
    svc_library_fill_api(a);
}

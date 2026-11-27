/* The REAL main/http_svc.c, unmodified (see vx_media.c). Its handlers are
 * reached through the URI table whm_http_start() registers. */
#include "http_svc.c"
#include "hv.h"

const char *hv_http_live_page(void) { return k_live_page; }

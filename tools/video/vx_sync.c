/* The REAL main/sync.c, unmodified, plus accessors (see vx_media.c). Its
 * tasks (rx, fleet_exec, announce) run as the harness's coroutines. */
#include "sync.c"
#include "hv.h"

int  hv_sync_keyed(void) { return s_kf_have; }
uint32_t hv_sync_key_fp(void)          /* which key: equal on equal keys */
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 32; i++) h = (h ^ s_kf[i]) * 16777619u;
    return s_kf_have ? h : 0;
}
int  hv_sync_role(void) { return (int)s_role; }
void hv_sync_strict(int on) { sec_load(); s_sec_strict = on != 0; }
void hv_sync_t15(uint32_t *rx, uint32_t *door, uint32_t *tx, uint32_t *fail)
{
#if !HV_OLD
    *rx = s_t15_rx; *door = s_t15_door; *tx = s_t15_tx; *fail = s_t15_txfail;
#else
    *rx = *door = *tx = *fail = 0;      /* a pre-0.74.1 tree counts none */
#endif
}
/* a datagram sealed with this panel's fleet key (the forger's view of a
   keyed member) */
int hv_sync_seal(uint8_t *buf, int len) { return seal_tx(buf, len); }

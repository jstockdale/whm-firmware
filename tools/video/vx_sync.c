#define _GNU_SOURCE                  /* fopencookie (rc6) */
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
/* (rc9) m: 1 strict, 0 grace (rc9: 'secure strict off'), -1 the default
   (rc9: auto, strict once keyed; an older tree: grace) */
void hv_sync_strict(int m)
{
    sec_load();
#if defined(WHM_SEC_MODES)
    s_sec_mode = m < 0 ? 0 : m == 0 ? 2 : 1;
    s_sec_strict = s_sec_mode == 1;
#else
    s_sec_strict = m == 1;
#endif
}
/* (rc9) the fleet key itself - what an attacker recovering a keywrap must
   match - and whom this panel follows */
int hv_sync_key(uint8_t out[32])
{
    if (s_kf_have) memcpy(out, s_kf, 32);
    return s_kf_have;
}
void hv_sync_anchor(char out[16])
{
    memcpy(out, s_anchor_name, 16);
    out[15] = 0;
}
void hv_sync_t15(uint32_t *rx, uint32_t *door, uint32_t *tx, uint32_t *fail)
{
#if !HV_OLD
    *rx = s_t15_rx; *door = s_t15_door; *tx = s_t15_tx; *fail = s_t15_txfail;
#else
    *rx = *door = *tx = *fail = 0;      /* a pre-0.74.1 tree counts none */
#endif
}
/* (rc4) the sound's type-20 counters */
void hv_sync_t20(uint32_t *rx, uint32_t *door, uint32_t *tx, uint32_t *fail, uint32_t *qdrop)
{
#if HV_SND
    *rx = s_t20_rx; *door = s_t20_door; *tx = s_t20_tx; *fail = s_t20_txfail; *qdrop = s_t20_qdrop;
#else
    *rx = *door = *tx = *fail = *qdrop = 0;
#endif
}
/* a datagram sealed with this panel's fleet key (the forger's view of a
   keyed member) */
int hv_sync_seal(uint8_t *buf, int len) { return seal_tx(buf, len); }
/* the announce copy's tag for a given address (0.74.2; a forger who holds
   the key - i.e. a replay of a real copy - checks the address binding) */
void hv_sync_ann_tag(const uint8_t *p, int n, uint32_t ip, uint8_t tag[16])
{
#if !HV_OLD && defined(WHM_ANN_VERIFIED)
    memset(tag, 0, 16);                /* rc8: no key, no tag written */
    ann_tag(p, n, ip, tag);
#else
    (void)p; (void)n; (void)ip;
    memset(tag, 0, 16);
#endif
}

/* the adaptive fleet lead (0.74.2), and why */
uint32_t hv_sync_lead_eff(char *why, int wn)
{
#if !HV_OLD && defined(WHM_ANN_VERIFIED)
    return lead_eff_us(why, (size_t)wn);
#else
    if (why && wn) why[0] = 0;
    return fleet_lead_us();
#endif
}

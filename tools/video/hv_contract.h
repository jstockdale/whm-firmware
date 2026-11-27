/* What the video harness holds the firmware to - the limits and codes of
 * docs/MEDIA.md. Built against a tree that defines them (0.74.1 on),
 * scen.c asserts each equals the firmware's own; against an older tree
 * they are the specification it is measured by. */
#pragma once
#include <stdint.h>

#define HV_LIVE_FRAG_PAY   1400      /* WHM_LIVE_FRAG_PAY */
#define HV_LIVE_DUE_MS     400       /* WHM_LIVE_DUE_MS */
#define HV_LIVE_IDLE_MS    3000      /* WHM_LIVE_IDLE_MS */
#define HV_LIVE_MAX_FPS    30        /* WHM_LIVE_MAX_FPS */
#define HV_MEDIA_SLOT_US   500000LL  /* WHM_MEDIA_SLOT_US */
#define HV_UPEER_TTL_MS    20000     /* WHM_SYNC_UPEER_TTL_MS */
enum {                               /* whm_lv_rc_t */
    HV_LV_E_SHAPE = -1, HV_LV_E_CLOCK = -2, HV_LV_E_LATE = -3,
    HV_LV_E_AHEAD = -4, HV_LV_E_SENDER = -5, HV_LV_E_MUTED = -6,
    HV_LV_E_NORING = -7, HV_LV_E_FULL = -8, HV_LV_E_DUP = -9,
    HV_LV_E_MISMATCH = -10, HV_LV_E_OTHER = -11,
};
typedef struct {                     /* whm_sync_upeer_t */
    char     name[16];
    uint32_t ip;
    uint32_t age_ms;
} hv_upeer_t;

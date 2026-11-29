/* Walker two-panel harness - the interface between the driver and each
 * panel (tools/walker/unit.c = the real main/ui.c + these accessors). */
#pragma once
#include <stdint.h>

typedef struct {
    double cam;              /* s_cam_acc: the camera, exact            */
    int icam;                /* lroundf((float)cam): what is DRAWN      */
    float x, y, vx, vy, tgt, spd;
    int st, dir, sdir, phase, timer, turn_cd, fresh;
    uint32_t steps;          /* s_wk_steps                              */
    int64_t anchor;
    int owner, own;          /* s_wko.owner, wk_i_own()                 */
    uint32_t kf_ok, kf_snap, kf_stale, or_ok;
    int wlx;                 /* walker sprite column on this panel      */
    int64_t org;             /* the window's world origin (0.74.2; 0 old) */
    uint32_t rollbacks, resyncs, wld_ok, wld_defer, wld_stale;
    int mx;                  /* (0.75.0) the Matrix palette's mode (s_mx) */
} hx_state_t;

/* driver services the per-unit stubs call (tools/walker/stubs.c) */
int64_t hx_tsf(int unit);
int64_t hx_uptime(int unit);
int64_t hx_wall_us(int unit);
void    hx_net_send(int unit, int type, const void *p, int len);
void    hx_log(int unit, const char *line);
void    hx_unexpected(int unit, const char *sym);
void    hx_pixel(int unit, int x, int y, uint8_t r, uint8_t g, uint8_t b);
int     hx_is_conductor(int unit);
void    hx_delay(int unit, int64_t us);      /* a task spinning: time moves */
void    hx_sleep(int unit, int64_t us);      /* a task blocked: time moves,
                                                the core is free (FLIPLINE) */
/* the direct write's bit planes (HX_DIRECT, 0.74.2-rc5) */
int     hx_direct_on(void);
uint16_t *hx_direct_buf(int unit);
const uint32_t *hx_direct_spread(void);
/* a fleet line running on this unit's fleet_exec task (0 = none) */
int64_t hx_exec_deadline(int unit);
int     hx_exec_every(int unit);
/* (0.75.0) 'walk lat': an input applied at its step (whm_sync_lat_apply) */
void    hx_lat_apply(int unit);

/* packet payloads on the simulated wire (what sync.c would carry) */
typedef struct {
    uint8_t owner; float x; int8_t y; uint8_t st; int8_t dir;
    uint16_t timer; uint32_t step; int64_t tsf; float tgt, vx, vy, spd;
    int8_t sdir; uint8_t phase, turn_cd, fresh;
} hx_kf_t;                                   /* type 9  */
typedef struct { int64_t anchor; uint32_t step; float cam; } hx_cam_t;  /* 10 */
typedef struct { uint8_t act; uint32_t exec_step; float arg;
                 int64_t anchor; } hx_in_t;   /* 11 (anchor -1: the v2 wire) */
typedef struct { int64_t anchor; uint8_t owner; uint16_t n_in; uint16_t len;
                 uint8_t w[1024]; } hx_wld_t;                 /* 18: WORLD */
typedef struct { uint8_t a8; uint32_t step; uint64_t h; uint16_t hs; } hx_or_t; /* 16 */
typedef struct { char tz[8]; uint16_t year; int64_t start_tsf; } hx_nye_t;     /* 7 */

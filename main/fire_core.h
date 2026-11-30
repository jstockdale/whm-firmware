/* SPDX-License-Identifier: GPL-3.0-or-later AND MIT
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 * The fire model is Naomi Most's fireplace, ported - see fire_core.c for
 * her copyright and the MIT permission notice.
 */
/* fire_core.h - THE FIREPLACE, PURE (0.76.0). Everything a panel needs to
 * draw the fire from the numbers - and nothing else: no ESP-IDF, no clock,
 * no network, no allocation. main/fire.c is the panel's glue (the pattern's
 * frame, the console verb, the poller, the fleet beacon); tools/fire builds
 * this file unchanged for the host and checks what it draws.
 *
 * DETERMINISM. Every pixel is a pure function of (the fleet-clock line t,
 * the settings, the snapshots the panel holds). Two panels holding the same
 * snapshots draw the same picture to the bit - one fire across a strip of
 * panels is the panels drawing adjacent slices of it - so: no libm in the
 * picture (fire_core's own sin/exp/log use + - * only), no float
 * contraction (-ffp-contract=off), no state carried from frame to frame,
 * particles computed from their spawn time. docs/FIRE.md has the model,
 * the deviations from Naomi's page and the wire format. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FIRE_W 64                /* a panel */
#define FIRE_H 64
#define FIRE_MAX_TOR 16          /* torrents in a snapshot */
#define FIRE_NAME_LEN 24         /* a name, its NUL included */
#define FIRE_RING 16             /* snapshots a panel keeps (16 s at 1 Hz) */
#define FIRE_MAX_STRIP 8         /* 'wander' allows strips of 1-8 */

/* the snapshot's torrent: what the source decided, in fixed point. *0 are
   the values the numbers ease FROM (the previous snapshot's targets), so
   one snapshot alone says everything about its second */
typedef struct __attribute__((packed)) {
    uint32_t id;                 /* the server's torrent id */
    uint16_t frac, frac0;        /* fraction complete, q16 (65535 = 1) */
    uint16_t vigor, vigor0;      /* flame height 0.16..1 (0 done), q16 */
    uint16_t heat, heat0;        /* 1 - exp(-peers/12), q16 */
    uint16_t peak;               /* the width ratchet AT t, q16 */
    uint8_t  up;                 /* peers downloading from us (smoke) */
    uint8_t  fl;                 /* FIRE_TF_* */
    float    phase;              /* the flicker phase AT t, [0, 20 pi) */
} fire_tor_t;
#define FIRE_TF_DONE 0x01        /* complete: no flame, the coals hot */
_Static_assert(sizeof(fire_tor_t) == 24, "fire torrent wire");

typedef struct __attribute__((packed)) {
    int64_t  t;                  /* when it takes effect: fleet clock, us */
    int64_t  order_t;            /* when the live set or its order changed */
    uint32_t seq;                /* the source's snapshot number */
    uint8_t  n;                  /* torrents, rank order (liveliest first) */
    uint8_t  fl;                 /* FIRE_SF_* */
    uint16_t rsv;
    fire_tor_t tor[FIRE_MAX_TOR];
} fire_snap_t;
#define FIRE_SF_STALE 0x01       /* the source can't reach its server */
#define FIRE_SF_NAMES 0x02       /* names travel with it */
#define FIRE_SF_DEMO  0x04       /* made up (fire demo) */
#define FIRE_SF_OLDAPI 0x08      /* the server has no /api/torrents */
_Static_assert(sizeof(fire_snap_t) == 24 + 16 * 24, "fire snapshot wire");

/* THE BEACON (fleet type 34): the newest snapshot, the one before it (a
   lost beacon is recovered from the next) and the names */
typedef struct __attribute__((packed)) {
    char magic[4];               /* "WHML" */
    uint8_t ver, type;           /* 2, 34 */
    uint16_t rsv;
    char from[16];               /* the source panel */
    fire_snap_t cur, prev;       /* prev.seq == 0: none */
    char names[FIRE_MAX_TOR][FIRE_NAME_LEN];   /* cur.tor[i]'s */
} fire_wire_t;
_Static_assert(sizeof(fire_wire_t) == 24 + 2 * 408 + 16 * 24, "fire beacon");

/* what a panel holds: one source's snapshots, oldest first */
typedef struct {
    fire_snap_t s[FIRE_RING];
    int n;
    uint32_t name_id[FIRE_MAX_TOR];
    char name[FIRE_MAX_TOR][FIRE_NAME_LEN];
} fire_ring_t;

enum { FIRE_ONE = 0, FIRE_EACH = 1 };
typedef struct {
    uint8_t mode;                /* FIRE_ONE, FIRE_EACH */
    uint8_t span, frame, names;  /* booleans */
    uint16_t rotate_s;           /* 0: off */
    uint8_t idx, n;              /* this panel's place on the strip, of n */
} fire_cfg_t;

/* a 5x8 glyph for the names: its 8 row bytes (MSB-first), its ink's first
   column and width; NULL for none (gfx5x7.c's, on a panel) */
typedef const uint8_t *(*fire_glyph_fn)(char c, uint8_t *ink_l, uint8_t *ink_w);

/* ---- the picture ------------------------------------------------------ */
/* one panel's 64x64 RGB888 for the line t: the panel cfg->idx of a strip
   of cfg->n. With FIRE_W * cfg->n wide 'out' and 'wide' set, the whole
   strip at once (the harness's reference - each panel's slice of it must
   be what that panel draws) */
void fire_render(const fire_cfg_t *cfg, const fire_ring_t *ring, int64_t t,
                 fire_glyph_fn glyph, uint8_t *out, bool wide);

/* what cfg's panel shows at t: the torrent's index in the snapshot in
   effect (-1: embers) and the region on the strip, in px */
typedef struct {
    int x0, w;                   /* the region on the strip, px */
    int tor;                     /* the snapshot's index; -1: embers */
    uint32_t seed;               /* 0: the one fire; else a copy's own */
    int panels;                  /* panels it spans */
} fire_region_t;
const fire_snap_t *fire_snap_at(const fire_ring_t *ring, int64_t t);
/* a beacon into the ring: its prev (when not held) and cur, ordered by t,
   exact duplicates dropped, the oldest evicted; the names follow the
   newest snapshot. Returns how many snapshots it added */
int fire_ring_add(fire_ring_t *ring, const fire_wire_t *w);
void fire_layout(const fire_cfg_t *cfg, const fire_snap_t *s, int64_t t,
                 fire_region_t *r);

/* ---- a torrent's numbers at a moment ------------------------------------ */
typedef struct {
    float frac, vigor, heat, peak;
    float phase;                 /* [0, 20 pi) */
    bool done;
    uint8_t up;
} fire_ts_t;
void fire_tor_at(const fire_tor_t *tr, int64_t t_k, int64_t t, fire_ts_t *o);
/* the source's next record for a torrent: the targets now, continuing
   'prev' (in effect from prev_t) at t; prev NULL: first sight */
void fire_tor_next(const fire_tor_t *prev, int64_t prev_t, int64_t t,
                   uint32_t id, float frac, float vigor, float heat,
                   uint8_t up, bool done, fire_tor_t *o);
uint16_t fire_q16(float v);      /* [0, 1] -> q16, rounded */
float fire_uq16(uint16_t q);

/* ---- the source's side: server rows -> a snapshot ----------------------- */
typedef struct {
    uint32_t id;
    char name[FIRE_NAME_LEN];    /* ASCII, '?' for anything else */
    float fraction, rate_bps, up_rate_bps, active_s;   /* active_s < 0: never */
    int peers, up_peers;
    bool done, moving, live;
} fire_row_t;
#define FIRE_ROWS_MAX 32
/* /api/torrents (or an older server's /api/progress: one row) -> rows;
   returns how many (-1: not JSON of either shape) */
int fire_parse(const char *json, int len, fire_row_t *rows, int max,
               bool *old_api);

typedef struct {                 /* the source's memory between polls */
    fire_snap_t last;            /* the snapshot it last made (seq 0: none) */
    char last_names[FIRE_MAX_TOR][FIRE_NAME_LEN];
    uint32_t order[FIRE_MAX_TOR];/* the rank order it keeps */
    int order_n;
    int64_t order_t;             /* when it last changed */
    int64_t differ_since;        /* the ideal order differing since (0: not) */
    struct { uint32_t id; uint16_t peak; float phase; int64_t at; uint16_t frac; }
        gone[32];                /* torrents that left: their width, phase */
    int gone_n;
    uint32_t seq0;               /* (rc2) the numbering before a restart: the
                                    next snapshot is seq0 + 1 while none is
                                    made since (a panel's ring never sees the
                                    numbers go back) */
} fire_src_t;
#define FIRE_RERANK_US 30000000LL   /* a better order must hold 30 s */
#define FIRE_LIVE_S 60.0f           /* moved data within a minute */
/* the next snapshot from this poll's rows, in effect at t */
void fire_src_step(fire_src_t *src, const fire_row_t *rows, int nrows,
                   float max_rate_bps, int64_t t, bool stale, bool old_api,
                   bool names, fire_snap_t *out,
                   char names_out[FIRE_MAX_TOR][FIRE_NAME_LEN]);

/* ---- the demo: Naomi's scenarios, made up the same on every panel ------ */
#define FIRE_DEMO_N 7
const char *fire_demo_key(int i);        /* "epic", "healthy", ... */
const char *fire_demo_label(int i);      /* "Slow burn", ... */
int fire_demo_find(const char *key);     /* -1: none */
/* the demo's snapshot for the second containing t (all: every scenario,
   else the one); deterministic in t alone */
void fire_demo_snap(int which, bool all, int64_t t, fire_snap_t *out,
                    char names_out[FIRE_MAX_TOR][FIRE_NAME_LEN]);
void fire_demo_forget(void);             /* drop the memo (the harness) */

/* the fidelity check's view (tools/fire): her flame and coal cells for
   given numbers, no particles; 0xRRGGBB, bit 24 a tip cell, 0 empty */
void fire_test_cells(int fw, int fh, float vigor, float heat, float frac,
                     float peak, float phase, uint32_t bucket, bool done,
                     uint32_t *flame, uint32_t *coal);

/* ---- where a frame's time goes (0.76.0-rc2; the panel's 'fire time') --- */
enum { FIRE_ST_BODY, FIRE_ST_FLAMES, FIRE_ST_SPARKS, FIRE_ST_COALS, FIRE_ST_SMOKE,
       FIRE_ST_NAME, FIRE_ST_N };
typedef int64_t (*fire_clock_fn)(void);  /* microseconds */
/* the clock fire_render reads between its stages (NULL, the default: none
   read - the harness); fire_core_stages: the last fire_render's time in
   each stage, us, all its regions. Neither touches a pixel */
void fire_core_clock(fire_clock_fn fn);
void fire_core_stages(uint32_t us[FIRE_ST_N]);

/* ---- shared ------------------------------------------------------------- */
void fire_core_init(void);               /* the wander tables (once) */
float fire_sinf(float x);
float fire_expf(float x);                /* x <= 0 */
float fire_heat(float peers);            /* 1 - exp(-peers / 12) */

#ifdef __cplusplus
}
#endif

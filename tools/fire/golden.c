/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* golden.c - THE DRAW IS rc1'S (0.76.0-rc2; the owner: "try to cut the
 * expensive parts but remain identical on the draw"). rc2 made the frame
 * cheaper - the body drawn once, each particle's spawn computed once per
 * slot rather than every frame, floor and ceil without libm - and every
 * pixel must stay what 0.76.0-rc1 drew. This builds against rc1's own
 * fire_core.c (from git: its public names prefixed rc1_, by the gate) and
 * draws every frame both ways from the same snapshots:
 *   - a panel's life: 60 Hz on the fleet clock, a beacon a second, every
 *     scene, mode and setting, strips of 1 to 4, each panel (the caches
 *     warm, as on the glass);
 *   - the harness's way: every panel of the strip in turn each frame, and
 *     the whole strip at once (the caches thrashed);
 *   - the clock jumping back and forth, late, lost and doubled beacons, a
 *     source that restarts, another source at the same moments (and two
 *     at once, a frame from each by turns), a source silent past the
 *     ratchet's 20 s (the caches' keys tested).
 * Exit 0: not one byte apart.   usage: golden [seconds-a-run] [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fire_core.h"
#include "gfx5x7.h"

void whm_display_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           uint8_t r, uint8_t g, uint8_t b)
{
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)g; (void)b;
}

/* rc1's, prefixed */
void rc1_fire_render(const fire_cfg_t *cfg, const fire_ring_t *ring, int64_t t,
                     fire_glyph_fn glyph, uint8_t *out, bool wide);
void rc1_fire_core_init(void);

static uint64_t rs = 0x243F6A8885A308D3ull;
static uint32_t rnd(void)
{
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return (uint32_t)(rs >> 11);
}

/* the scenes: the demo, each scenario, and the three live series (the
   poller over the recorded answers, a snapshot a second) */
#define NSER 400
typedef struct {
    int demo;                    /* -1 all, 0.. one, -2 a series */
    fire_snap_t snap[NSER];
    char names[NSER][FIRE_MAX_TOR][FIRE_NAME_LEN];
    int n;
} scene_t;
static scene_t g_sc;

static int load_series(const char *dir)
{
    static fire_src_t src;
    static char buf[1 << 16];
    memset(&src, 0, sizeof(src));
    g_sc.demo = -2;
    g_sc.n = 0;
    for (int i = 1; i < NSER; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/t-%03d.json", dir, i);
        FILE *f = fopen(p, "rb");
        if (!f) break;
        int len = (int)fread(buf, 1, sizeof(buf), f);
        fclose(f);
        fire_row_t rows[FIRE_ROWS_MAX];
        bool old = false;
        int n = fire_parse(buf, len, rows, FIRE_ROWS_MAX, &old);
        fire_src_step(&src, rows, n < 0 ? 0 : n, 5.0f * 1024 * 1024,
                      100000000LL + (int64_t)(i - 1) * 1000000, n < 0, old, true,
                      &g_sc.snap[g_sc.n], g_sc.names[g_sc.n]);
        g_sc.n++;
    }
    return g_sc.n;
}

/* another source at the same moments: the same snapshot times, other
   numbers (0: the scene's own) - a spawn kept for one must not be drawn
   for the other */
static int g_var;
static void vary(fire_snap_t *s)
{
    for (int i = 0; i < FIRE_MAX_TOR; i++) {
        fire_tor_t *r = &s->tor[i];
        r->frac = (uint16_t)(r->frac + g_var * 7919);
        r->frac0 = (uint16_t)(r->frac0 + g_var * 7919);
        r->heat ^= (uint16_t)(g_var * 0x0F0F);
        r->up ^= (uint8_t)g_var;
    }
}

/* the beacon for second k of the scene (cur and the one before) */
static void beacon(int64_t k, fire_wire_t *w)
{
    memset(w, 0, sizeof(*w));
    memcpy(w->magic, "WHML", 4);
    w->ver = 2;
    w->type = 34;
    if (g_sc.demo == -2) {
        int64_t i = k - 100;
        if (i < 0) i = 0;
        if (i >= g_sc.n) i = g_sc.n - 1;
        w->cur = g_sc.snap[i];
        memcpy(w->names, g_sc.names[i], sizeof(w->names));
        if (i > 0) w->prev = g_sc.snap[i - 1];
    } else {
        char nm[FIRE_MAX_TOR][FIRE_NAME_LEN];
        if (k > 0) fire_demo_snap(g_sc.demo < 0 ? 0 : g_sc.demo, g_sc.demo < 0,
                                  (k - 1) * 1000000, &w->prev, nm);
        fire_demo_snap(g_sc.demo < 0 ? 0 : g_sc.demo, g_sc.demo < 0, k * 1000000,
                       &w->cur, w->names);
    }
    if (g_var) {
        vary(&w->cur);
        if (w->prev.seq) vary(&w->prev);
    }
}

static long g_frames, g_bad;
static uint8_t g_a[8 * 64 * 64 * 3], g_b[8 * 64 * 64 * 3];

static void compare(const fire_cfg_t *c, const fire_ring_t *r, int64_t t, bool wide,
                    const char *what)
{
    size_t sz = (size_t)(wide ? c->n : 1) * 64 * 64 * 3;
    memset(g_a, 0x5A, sz);
    memset(g_b, 0xA5, sz);
    fire_render(c, r, t, gfx_glyph, g_a, wide);
    rc1_fire_render(c, r, t, gfx_glyph, g_b, wide);
    g_frames++;
    if (memcmp(g_a, g_b, sz)) {
        if (g_bad < 8) {
            size_t k = 0;
            while (g_a[k] == g_b[k]) k++;
            printf("GOLDEN: %s - t %lld mode %d span %d frame %d names %d rot %d panel %d/%d "
                   "%s: byte %zu (px %zu) %u != rc1 %u\n", what, (long long)t, c->mode, c->span,
                   c->frame, c->names, c->rotate_s, c->idx, c->n, wide ? "wide" : "alone",
                   k, k / 3, g_a[k], g_b[k]);
        }
        g_bad++;
    }
}

static void cfg_of(int k, uint8_t n, uint8_t idx, fire_cfg_t *c)
{
    static const uint16_t rots[3] = { 0, 7, 20 };
    c->mode = (uint8_t)(k & 1);
    c->span = (uint8_t)((k >> 1) & 1);
    c->frame = (uint8_t)((k >> 2) & 1);
    c->names = (uint8_t)((k >> 3) & 1);
    c->rotate_s = rots[(k >> 4) % 3];
    c->n = n;
    c->idx = idx;
}

/* A PANEL'S LIFE: one panel, 60 Hz, a beacon a second, its lead ahead */
static void life(int64_t s0, int secs, const fire_cfg_t *c, const char *what)
{
    static fire_ring_t ring;
    memset(&ring, 0, sizeof(ring));
    int64_t next = s0 - 16;
    for (int f = 0; f < secs * 60; f++) {
        int64_t t = s0 * 1000000 + (int64_t)f * 16667;
        while (next * 1000000 <= t + 300000) {
            fire_wire_t w;
            beacon(next++, &w);
            fire_ring_add(&ring, &w);
        }
        compare(c, &ring, t, false, what);
    }
}

/* THE HARNESS'S WAY, AND WORSE: every panel in turn, the strip at once,
   the clock jumping, beacons lost, late, doubled; a source restarting,
   another source at the same moments; the source silent 21-31 s (its
   last snapshot old, past the ratchet's 20 s) */
static void thrash(int64_t s0, int secs, uint8_t n, const char *what)
{
    static fire_ring_t ring;
    memset(&ring, 0, sizeof(ring));
    g_var = 0;
    int64_t next = s0 - 16, quiet = 0;
    int64_t t = s0 * 1000000;
    for (int f = 0; f < secs * 60; f++) {
        uint32_t r = rnd() % 100;
        if (r < 3) t -= (int64_t)(rnd() % 3000000);            /* back */
        else if (r < 6) t += (int64_t)(rnd() % 4000000);       /* ahead */
        else t += 16667 + (int64_t)(rnd() % 3);
        if (rnd() % 600 == 0) {                                /* silence */
            t += 21000000 + (int64_t)(rnd() % 10000000);
            quiet = t + 1500000;
        }
        while (next * 1000000 <= t + 300000) {
            fire_wire_t w;
            int64_t k = next++;
            if (k * 1000000 < quiet) continue;                 /* unheard */
            beacon(k, &w);
            uint32_t q = rnd() % 100;
            if (q < 12) continue;                              /* lost */
            fire_ring_add(&ring, &w);
            if (q > 94) fire_ring_add(&ring, &w);             /* twice */
        }
        if (rnd() % 900 == 0) {                                /* a restart */
            memset(&ring, 0, sizeof(ring));
            if (rnd() % 2) g_var = (int)(rnd() % 4);           /* another source */
        }
        fire_cfg_t c;
        cfg_of((int)(rnd() % 48), n, 0, &c);
        if (rnd() % 4 == 0) {
            compare(&c, &ring, t, true, what);
        } else {
            for (uint8_t p = 0; p < n; p++) {
                c.idx = p;
                compare(&c, &ring, t, false, what);
            }
        }
    }
}

/* TWO SOURCES, ONE PANEL: the same moments with other numbers, or the
   same numbers at other moments - each frame drawn from one or the other
   (a spawn kept for one must not be drawn for the other) */
static void twin(int64_t s0, int secs, const fire_cfg_t *c, int var, int64_t shift,
                 const char *what)
{
    static fire_ring_t ra, rb;
    memset(&ra, 0, sizeof(ra));
    memset(&rb, 0, sizeof(rb));
    int64_t next = s0 - 16;
    for (int f = 0; f < secs * 60; f++) {
        int64_t t = s0 * 1000000 + (int64_t)f * 16667;
        while (next * 1000000 <= t + 300000) {
            fire_wire_t w;
            g_var = 0;
            beacon(next, &w);
            fire_ring_add(&ra, &w);
            g_var = var;
            beacon(next++, &w);
            w.cur.t += shift;            /* another lead: the same records, */
            if (w.prev.seq) w.prev.t += shift;   /* other moments */
            fire_ring_add(&rb, &w);
        }
        g_var = 0;
        compare(c, rnd() % 2 ? &rb : &ra, t, false, what);
    }
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 20;
    if (argc > 2) rs ^= strtoull(argv[2], NULL, 10) * 0x9E3779B97F4A7C15ull;
    const char *series = getenv("SERIES") ? getenv("SERIES") : "tools/fire/series";
    fire_core_init();
    rc1_fire_core_init();
    char what[64];
    /* the scenes */
    int scenes = FIRE_DEMO_N + 1 + 3;
    for (int sc = 0; sc < scenes; sc++) {
        int64_t s0;
        if (sc <= FIRE_DEMO_N) {
            g_sc.demo = sc == 0 ? -1 : sc - 1;
            s0 = 4000 + (int64_t)sc * 977;
            snprintf(what, sizeof(what), "demo %s", sc == 0 ? "all" : fire_demo_key(sc - 1));
        } else {
            const char *nm[3] = { "one", "two", "three" };
            char d[400];
            snprintf(d, sizeof(d), "%s/%s", series, nm[sc - FIRE_DEMO_N - 1]);
            if (load_series(d) < 10) { printf("GOLDEN: no series in %s\n", d); return 2; }
            s0 = 100 + 16;
            snprintf(what, sizeof(what), "series %s", nm[sc - FIRE_DEMO_N - 1]);
        }
        /* where the runs start: anywhere in a demo's hours; inside a
           series (its seconds 100.. on the clock) */
        int64_t room = sc <= FIRE_DEMO_N ? 100000 : (g_sc.n > secs + 2 ? g_sc.n - secs - 2 : 1);
        /* a panel's life: every setting, strips of 1 and 3, each panel */
        for (int k = 0; k < 48; k++) {
            for (uint8_t n = 1; n <= 3; n += 2) {
                for (uint8_t p = 0; p < n; p++) {
                    if (k % 6 != (p + n) % 6 && !(k < 2)) continue;   /* a sample of the 48 x 4 */
                    fire_cfg_t c;
                    cfg_of(k, n, p, &c);
                    life(s0 + (k * 37) % room, secs, &c, what);
                }
            }
        }
        for (uint8_t n = 1; n <= 4; n++) thrash(s0 + (11 * n) % room, secs, n, what);
        g_var = 0;
        for (int k = 0; k < 4; k++) {
            fire_cfg_t c;
            cfg_of(k * 5, (uint8_t)(1 + 2 * (k & 1)), (uint8_t)(k & 1), &c);
            twin(s0 + (5 * k) % room, secs, &c, 1 + k % 3, 0, what);
            twin(s0 + (7 * k) % room, secs, &c, 0, 250000 + 83333 * k, what);
        }
    }
    printf("golden: %ld frames drawn both ways (rc1's fire_core.c and this one): %ld apart\n",
           g_frames, g_bad);
    return g_bad ? 1 : 0;
}

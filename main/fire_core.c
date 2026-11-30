/* SPDX-License-Identifier: GPL-3.0-or-later AND MIT
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * The fire model below is a port of Naomi Most's fireplace
 * (https://github.com/nthmost/fireplace - web/js/furnace.js, the canvas
 * furnace, and web/js/sources.js, its sources and demo scenarios), under
 * this notice:
 *
 *   MIT License
 *
 *   Copyright (c) 2026 Naomi Most
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a
 *   copy of this software and associated documentation files (the
 *   "Software"), to deal in the Software without restriction, including
 *   without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to
 *   the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included
 *   in all copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 *   OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 *   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 *   IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 *   CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 *   TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 *   SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
/* fire_core.c - THE FIREPLACE, PURE (0.76.0): fire_core.h says what and
 * why; docs/FIRE.md has the model, the deviations from her page and the
 * wire format. Her model, axis by axis (furnace.js draw()):
 *   flame height = download speed     vigor = clamp(rate / MAX, 0.16, 1)
 *   flame width  = the fastest so far a ratchet that eases out, never in
 *   coal bed     = % complete         two rows, hot after it finishes
 *   heat         = the peers feeding  1 - exp(-peers / 12): colour, flicker
 *   smoke        = the peers we feed  up_peers > 0
 *   sparks off the tips, rare blue/green/violet licks in the flame.
 * Her grid is in cells (72 across on her default page); here one cell is
 * one LED. Her per-frame constants are for her page's 24 frames a second:
 * the time base here is that frame, on the fleet clock, drawn at 60 Hz. */
#include "fire_core.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#define FIRE_BSS EXT_RAM_BSS_ATTR
#else
#define FIRE_BSS
#endif

/* ===================================================================== */
/* maths: + - * / only, so a panel and the host harness agree to the bit */

#define FPI 3.14159265358979f
static const float k_wrap = 62.8318530717959f;        /* 20 pi: the wave's
                                    three frequencies 1, 1.7, 0.4 repeat */

float fire_sinf(float x)
{
    float q = x * 0.159154943091895f;                  /* 1 / (2 pi) */
    float k = (float)(int32_t)(q + (q >= 0.0f ? 0.5f : -0.5f));
    x = (x - k * 6.28125f) - k * 0.0019353071795864769f;   /* Cody-Waite */
    if (x > 1.5707963267949f) x = 3.14159265358979f - x;
    else if (x < -1.5707963267949f) x = -3.14159265358979f - x;
    float x2 = x * x;
    float p = -2.5052108385441718775e-8f;
    p = p * x2 + 2.7557319223985890653e-6f;
    p = p * x2 - 1.9841269841269841270e-4f;
    p = p * x2 + 8.3333333333333333333e-3f;
    p = p * x2 - 1.6666666666666666667e-1f;
    return x + x * x2 * p;
}

float fire_expf(float x)                               /* x <= 0 */
{
    if (x > 0.0f) x = 0.0f;
    if (x < -87.0f) return 0.0f;
    int32_t k = (int32_t)(x * 1.4426950408889634f - 0.5f);
    float r = (x - (float)k * 0.693145751953125f) -
              (float)k * 1.428606765330187e-06f;
    float p = 1.0f / 5040.0f;
    p = p * r + 1.0f / 720.0f;
    p = p * r + 1.0f / 120.0f;
    p = p * r + 1.0f / 24.0f;
    p = p * r + 1.0f / 6.0f;
    p = p * r + 0.5f;
    p = p * r + 1.0f;
    p = p * r + 1.0f;
    if (k < -126) return 0.0f;
    union { uint32_t u; float f; } s = { .u = (uint32_t)(k + 127) << 23 };
    return p * s.f;
}

static float fire_logf(float x)                        /* x > 0 */
{
    union { float f; uint32_t u; } v = { .f = x };
    int e = (int)((v.u >> 23) & 0xffu) - 127;
    v.u = (v.u & 0x007fffffu) | 0x3f800000u;           /* m in [1, 2) */
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; e++; }
    float z = (m - 1.0f) / (m + 1.0f);
    float z2 = z * z;
    float p = 1.0f / 9.0f;
    p = p * z2 + 1.0f / 7.0f;
    p = p * z2 + 1.0f / 5.0f;
    p = p * z2 + 1.0f / 3.0f;
    p = p * z2 + 1.0f;
    return 2.0f * z * p + (float)e * 0.6931471805599453f;
}

/* her taper: 1 - (d / half)^1.6 */
static float pow16(float u)
{
    if (u <= 0.0f) return 0.0f;
    if (u >= 1.0f) return 1.0f;
    return fire_expf(1.6f * fire_logf(u));
}

float fire_heat(float peers)            /* sources.js seedersToHeat */
{
    if (peers < 0.0f) peers = 0.0f;
    return 1.0f - fire_expf(-peers / 12.0f);
}

static float smooth01(float u) { return u * u * (3.0f - 2.0f * u); }
static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}
/* (0.76.0-rc2) floor and ceil without libm: the same ints as (int)floorf
   and (int)ceilf for every float an int holds (truncate, then step
   toward the floor or the ceiling); a libm call on the panel otherwise -
   three of them in every blended pixel */
static int floori(float v) { int i = (int)v; return (float)i > v ? i - 1 : i; }
static int ceili(float v) { int i = (int)v; return (float)i < v ? i + 1 : i; }
static int jsround(float v) { return floori(v + 0.5f); }       /* Math.round */

uint16_t fire_q16(float v)
{
    v = clampf(v, 0.0f, 1.0f);
    return (uint16_t)(v * 65535.0f + 0.5f);
}
float fire_uq16(uint16_t q) { return (float)q * (1.0f / 65535.0f); }

/* ===================================================================== */
/* her hash01 (furnace.js), on uint32: the same bits as her int32 ops     */

static uint32_t h32(uint32_t a)
{
    a = a + 0x7ed55d16u + (a << 12);
    a = a ^ 0xc761c23cu ^ (a >> 19);
    a = a + 0x165667b1u + (a << 5);
    a = (a + 0xd3a2646cu) ^ (a << 9);
    a = a + 0xfd7046c5u + (a << 3);
    a = a ^ 0xb55a4f09u ^ (a >> 16);
    return a;
}
static float u01(uint32_t a) { return (float)(a >> 8) * (1.0f / 16777216.0f); }
/* a/2^32 < c, exactly as her doubles compare (c * 2^32 is never whole here) */
#define BELOW(a, c) ((uint32_t)(a) <= (uint32_t)((c) * 4294967296.0))
/* floor(k * a / 2^32): an exact index from a hash */
static uint32_t hidx(uint32_t a, uint32_t k)
{
    return (uint32_t)(((uint64_t)a * k) >> 32);
}

/* a particle's own stream: slot, number, draw */
static uint32_t hs(uint32_t seed, uint32_t slot, uint32_t i, uint32_t k)
{
    return h32(seed ^ h32(slot * 0x9E3779B1u ^ h32(i * 0x85EBCA77u + k)));
}

/* ===================================================================== */
/* her colours                                                            */

typedef struct { uint8_t r, g, b; } rgb_t;
#define HEX(v) { (uint8_t)((v) >> 16), (uint8_t)(((v) >> 8) & 255), (uint8_t)((v) & 255) }
static const rgb_t k_fire[12] = {
    HEX(0x5f0000), HEX(0x870000), HEX(0xaf0000), HEX(0xd70000), HEX(0xff0000),
    HEX(0xff5f00), HEX(0xff8700), HEX(0xffaf00), HEX(0xffd700), HEX(0xffff00),
    HEX(0xffffaf), HEX(0xffffff) };
static const rgb_t k_ember[6] = {
    HEX(0x3a0000), HEX(0x5f0000), HEX(0x870000), HEX(0xaf0000), HEX(0xd75f00),
    HEX(0xff8700) };
static const rgb_t k_blue[7] = {
    HEX(0x0000af), HEX(0x0000d7), HEX(0x0000ff), HEX(0x005fff), HEX(0x0087ff),
    HEX(0x00afff), HEX(0x00d7ff) };
static const rgb_t k_green[6] = {
    HEX(0x005f00), HEX(0x008700), HEX(0x00af00), HEX(0x00d700), HEX(0x5fd700),
    HEX(0x87ff00) };
static const rgb_t k_purple[7] = {
    HEX(0x5f005f), HEX(0x5f0087), HEX(0x5f00ff), HEX(0x8700ff), HEX(0x875fff),
    HEX(0xaf5fff), HEX(0xd75fff) };
static const rgb_t k_stone_dark = HEX(0x2a2522);
static const rgb_t k_stone_light = HEX(0x6b625c);
static const rgb_t k_chamber = HEX(0x140b06);
static const rgb_t k_backdrop = HEX(0x0a0604);

/* her pick(arr, r): arr[clamp(floor(r * len))] */
static rgb_t pick(const rgb_t *a, int len, float r)
{
    int i = floori(r * (float)len);
    return a[i < 0 ? 0 : i >= len ? len - 1 : i];
}

/* ===================================================================== */
/* the fleet-clock frame: her page's 24 frames a second                   */

#define SLOT_HZ 24
static int64_t slot_of(int64_t t) { return t < 0 ? -1 : (t * SLOT_HZ) / 1000000; }
static int64_t slot_t(int64_t j) { return (j * 1000000 + (SLOT_HZ - 1)) / SLOT_HZ; }
#define EASE_US 500000LL         /* a snapshot's numbers ease in over 0.5 s */
#define REF_CELL 5.38f           /* her default page's cell, px: her
                                    particle speeds are in px a frame */
#define SPARK_LIFE 100           /* frames: decay >= 0.01 */
#define SMOKE_LIFE 250           /* frames: decay >= 0.004 */
#define REF_COLS 72.0f           /* her grid: densities are per 72 columns */

/* ===================================================================== */
/* a torrent's numbers at a moment                                        */

static float lerp_q(uint16_t a, uint16_t b, float s)
{
    float x = fire_uq16(a), y = fire_uq16(b);
    return x + (y - x) * s;
}

static float vigor_at(const fire_tor_t *tr, int64_t e)
{
    float u = e >= EASE_US ? 1.0f : e <= 0 ? 0.0f : (float)e / (float)EASE_US;
    return lerp_q(tr->vigor0, tr->vigor, smooth01(u));
}

/* the flicker phase: her t = frame * (0.07 + 0.2 heat), integrated - the
   heat eases in, so the phase is the integral of the eased heat */
static float phase_at(const fire_tor_t *tr, int64_t e)
{
    if (e < 0) e = 0;
    float es = (float)e * 1e-6f;                       /* seconds */
    float d = (float)EASE_US * 1e-6f;
    float h0 = fire_uq16(tr->heat0), h1 = fire_uq16(tr->heat);
    float H;                                           /* heat * seconds */
    if (es <= d) {
        float x = es / d;
        H = h0 * es + (h1 - h0) * d * (x * x * x - 0.5f * x * x * x * x);
    } else {
        H = h1 * es - (h1 - h0) * d * 0.5f;
    }
    float ph = tr->phase + (0.07f * es + 0.2f * H) * (float)SLOT_HZ;
    ph = fmodf(ph, k_wrap);
    if (ph < 0.0f) ph += k_wrap;
    return ph;
}

/* the width ratchet: her peak = max(peak, peak + (vigor - peak) * 0.03),
   once a frame while not done - here once per 24 Hz slot after t_k */
static float peak_at(const fire_tor_t *tr, int64_t t_k, int64_t t)
{
    float peak = fire_uq16(tr->peak);
    if (tr->fl & FIRE_TF_DONE) return peak;
    int64_t j0 = slot_of(t_k) + 1, j1 = slot_of(t);
    if (j1 - j0 > 20 * SLOT_HZ) j0 = j1 - 20 * SLOT_HZ;   /* 20 s at most */
    for (int64_t j = j0; j <= j1; j++) {
        float v = vigor_at(tr, slot_t(j) - t_k);
        float nx = peak + (v - peak) * 0.03f;
        if (nx > peak) peak = nx;
    }
    return peak;
}

void fire_tor_at(const fire_tor_t *tr, int64_t t_k, int64_t t, fire_ts_t *o)
{
    int64_t e = t - t_k;
    if (e < 0) e = 0;
    float u = e >= EASE_US ? 1.0f : (float)e / (float)EASE_US;
    float s = smooth01(u);
    o->frac = lerp_q(tr->frac0, tr->frac, s);
    o->vigor = lerp_q(tr->vigor0, tr->vigor, s);
    o->heat = lerp_q(tr->heat0, tr->heat, s);
    o->done = (tr->fl & FIRE_TF_DONE) != 0;
    o->up = tr->up;
    o->phase = phase_at(tr, e);
    o->peak = peak_at(tr, t_k, t);
}

void fire_tor_next(const fire_tor_t *prev, int64_t prev_t, int64_t t,
                   uint32_t id, float frac, float vigor, float heat,
                   uint8_t up, bool done, fire_tor_t *o)
{
    memset(o, 0, sizeof(*o));
    o->id = id;
    o->frac = fire_q16(frac);
    o->vigor = fire_q16(vigor);
    o->heat = fire_q16(heat);
    o->up = up;
    o->fl = done ? FIRE_TF_DONE : 0;
    if (prev) {
        fire_ts_t s;
        fire_tor_at(prev, prev_t, t, &s);
        o->frac0 = fire_q16(s.frac);
        o->vigor0 = fire_q16(s.vigor);
        o->heat0 = fire_q16(s.heat);
        o->peak = fire_q16(s.peak);
        o->phase = s.phase;
        if (frac < s.frac - 0.05f) o->peak = 0;     /* her restart reset */
    } else {                       /* first sight: her spread = {peak: 0} */
        o->frac0 = o->frac;
        o->vigor0 = o->vigor;
        o->heat0 = o->heat;
        o->peak = 0;
        o->phase = u01(h32(id * 2654435761u + 1u)) * k_wrap;
    }
}

/* ===================================================================== */
/* the layout: which torrent, which panels                                */

const fire_snap_t *fire_snap_at(const fire_ring_t *ring, int64_t t)
{
    if (!ring || ring->n <= 0) return NULL;
    for (int i = ring->n - 1; i >= 0; i--)
        if (ring->s[i].t <= t) return &ring->s[i];
    return &ring->s[0];              /* older than all: the oldest held */
}

static int ring_insert(fire_ring_t *r, const fire_snap_t *s)
{
    for (int i = 0; i < r->n; i++)
        if (r->s[i].seq == s->seq && r->s[i].t == s->t) return 0;   /* held */
    if (r->n == FIRE_RING) {
        if (s->t <= r->s[0].t) return 0;              /* older than all kept */
        memmove(&r->s[0], &r->s[1], sizeof(r->s[0]) * (FIRE_RING - 1));
        r->n--;
    }
    int at = r->n;
    while (at > 0 && r->s[at - 1].t > s->t) at--;
    memmove(&r->s[at + 1], &r->s[at], sizeof(r->s[0]) * (size_t)(r->n - at));
    r->s[at] = *s;
    r->n++;
    return 1;
}

int fire_ring_add(fire_ring_t *ring, const fire_wire_t *w)
{
    int added = 0;
    if (w->prev.seq) added += ring_insert(ring, &w->prev);
    added += ring_insert(ring, &w->cur);
    if (ring->n && ring->s[ring->n - 1].seq == w->cur.seq &&
        ring->s[ring->n - 1].t == w->cur.t) {         /* cur is the newest */
        for (int i = 0; i < FIRE_MAX_TOR; i++) {
            ring->name_id[i] = i < w->cur.n ? w->cur.tor[i].id : 0;
            memcpy(ring->name[i], w->names[i], FIRE_NAME_LEN);
            ring->name[i][FIRE_NAME_LEN - 1] = 0;
        }
    }
    return added;
}

/* the snapshot's indices in id order (the strip's left-to-right order) */
static int by_id(const fire_snap_t *s, int *ix)
{
    int m = s ? s->n : 0;
    if (m > FIRE_MAX_TOR) m = FIRE_MAX_TOR;
    for (int i = 0; i < m; i++) ix[i] = i;
    for (int i = 1; i < m; i++) {                      /* insertion sort */
        int v = ix[i], j = i - 1;
        while (j >= 0 && s->tor[ix[j]].id > s->tor[v].id) { ix[j + 1] = ix[j]; j--; }
        ix[j + 1] = v;
    }
    return m;
}

void fire_layout(const fire_cfg_t *cfg, const fire_snap_t *s, int64_t t,
                 fire_region_t *r)
{
    int n = cfg->n < 1 ? 1 : cfg->n > FIRE_MAX_STRIP ? FIRE_MAX_STRIP : cfg->n;
    int idx = cfg->idx < n ? cfg->idx : 0;
    int m = (s && !(s->fl & FIRE_SF_STALE)) ? s->n : 0;
    if (m > FIRE_MAX_TOR) m = FIRE_MAX_TOR;
    if (t < 0) t = 0;
    int ix[FIRE_MAX_TOR];
    r->tor = -1;
    r->seed = 0;
    r->panels = 1;
    if (m == 0 || cfg->mode != FIRE_EACH) {
        if (m > 0) {
            if (cfg->rotate_s) {
                by_id(s, ix);
                r->tor = ix[(t / ((int64_t)cfg->rotate_s * 1000000)) % m];
            } else {
                r->tor = 0;                            /* the liveliest */
            }
        }
        if (cfg->span) {
            r->x0 = 0;
            r->w = n * FIRE_W;
            r->panels = n;
        } else {
            r->x0 = idx * FIRE_W;
            r->w = FIRE_W;
            r->seed = n > 1 ? (uint32_t)idx + 1 : 0;   /* copies differ */
        }
        return;
    }
    by_id(s, ix);
    if (m >= n) {                    /* a fire a panel; pages if more */
        int pages = (m + n - 1) / n;
        int64_t per = (int64_t)(cfg->rotate_s ? cfg->rotate_s : 20) * 1000000;
        int page = pages > 1 ? (int)((t / per) % pages) : 0;
        r->tor = ix[(page * n + idx) % m];
        r->x0 = idx * FIRE_W;
        r->w = FIRE_W;
        return;
    }
    /* fewer than panels: shared out, the liveliest get the extra panels;
       left to right in id order */
    int base = n / m, extra = n % m, start = 0;
    for (int i = 0; i < m; i++) {
        int k = ix[i];
        int sz = base + (k < extra ? 1 : 0);           /* k: its rank */
        if (idx < start + sz) {
            r->tor = k;
            if (cfg->span) {
                r->x0 = start * FIRE_W;
                r->w = sz * FIRE_W;
                r->panels = sz;
            } else {
                r->x0 = idx * FIRE_W;
                r->w = FIRE_W;
                r->seed = sz > 1 ? (uint32_t)(idx - start) + 1 : 0;
            }
            return;
        }
        start += sz;
    }
    r->x0 = idx * FIRE_W;            /* unreachable: the runs cover n */
    r->w = FIRE_W;
}

/* ===================================================================== */
/* the picture                                                            */

typedef struct {                 /* a region's furnace, region-local px */
    int rx0, rw;
    int cx0, cw, cy0, ch;        /* the chamber */
    int fx0, fw;                 /* the flame grid's first column, columns */
    int base;                    /* the top coal row */
    int fh;                      /* flame rows above it */
    bool frame;
} geo_t;

static void geo_make(geo_t *g, int rx0, int rw, bool frame)
{
    g->rx0 = rx0;
    g->rw = rw;
    g->frame = frame;
    int b = frame ? 3 : 0;       /* her stone body: a 3 px border here */
    g->cx0 = b;
    g->cw = rw - 2 * b;
    g->cy0 = b;
    g->ch = FIRE_H - 2 * b;
    g->fw = (int)(0.84f * (float)g->cw);               /* her areaW */
    g->fx0 = g->cx0 + (g->cw - g->fw) / 2;
    g->base = g->cy0 + g->ch - (frame ? 1 : 0) - 2;    /* two coal rows at
                                    the chamber's foot (her 84 %: no rows
                                    to spare on 64) */
    g->fh = g->base - (g->cy0 + 2);
}

typedef struct {                 /* the output window */
    uint8_t *buf;
    int x0, w;                   /* strip px it covers */
    int stride;                  /* bytes a row */
} win_t;

static void px_set(const win_t *w, int gx, int y, rgb_t c)
{
    if (gx < w->x0 || gx >= w->x0 + w->w || y < 0 || y >= FIRE_H) return;
    uint8_t *p = w->buf + y * w->stride + (gx - w->x0) * 3;
    p[0] = c.r; p[1] = c.g; p[2] = c.b;
}

static void px_blend(const win_t *w, int gx, int y, rgb_t c, float a)
{
    if (gx < w->x0 || gx >= w->x0 + w->w || y < 0 || y >= FIRE_H) return;
    if (a <= 0.0f) return;
    if (a > 1.0f) a = 1.0f;
    uint8_t *p = w->buf + y * w->stride + (gx - w->x0) * 3;
    p[0] = (uint8_t)jsround((float)p[0] + ((float)c.r - (float)p[0]) * a);
    p[1] = (uint8_t)jsround((float)p[1] + ((float)c.g - (float)p[1]) * a);
    p[2] = (uint8_t)jsround((float)p[2] + ((float)c.b - (float)p[2]) * a);
}

/* inside a rounded rect (integer corner circles) */
static bool in_rr(int x, int y, int x0, int y0, int w, int h, int r)
{
    if (x < x0 || y < y0 || x >= x0 + w || y >= y0 + h) return false;
    int cx = x < x0 + r ? x0 + r : x >= x0 + w - r ? x0 + w - r - 1 : x;
    int cy = y < y0 + r ? y0 + r : y >= y0 + h - r ? y0 + h - r - 1 : y;
    int dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

/* the furnace body and its chamber, clipped to the window */
static rgb_t body_px(const geo_t *g, int x, int y)
{
    if (!g->frame) return k_chamber;
    /* away from the corners the rings are plain bands (FIRE_REF: the
       harness's reference build tests every pixel, and must agree) */
#ifdef FIRE_REF
    bool corner = true;
#else
    bool corner = (x < 4 || x >= g->rw - 4) && (y < 4 || y >= FIRE_H - 4);
#endif
    if (!corner) {
        int d = x < y ? x : y;
        int dx = g->rw - 1 - x, dy = FIRE_H - 1 - y;
        if (dx < d) d = dx;
        if (dy < d) d = dy;
        return d == 0 ? k_stone_light : d < 3 ? k_stone_dark : k_chamber;
    }
    if (!in_rr(x, y, 0, 0, g->rw, FIRE_H, 2)) return k_backdrop;
    if (!in_rr(x, y, 1, 1, g->rw - 2, FIRE_H - 2, 1)) return k_stone_light;
    if (!in_rr(x, y, g->cx0, g->cy0, g->cw, g->ch, 1)) return k_stone_dark;
    return k_chamber;
}
#ifndef FIRE_REF
/* (0.76.0-rc2) THE BODY, ONCE: it depends on the region's width, the
   frame and the columns the window takes of it - drawn into this tile when
   one of those changes, copied every frame after (a panel's 4,096 pixels
   were each worked out every frame: a fifth of a frame's work) */
FIRE_BSS static uint8_t s_body[FIRE_H][FIRE_W * 3];
static struct { int rw, off, n; bool frame, ok; } s_body_k;
#endif
static void draw_body(const geo_t *g, const win_t *w)
{
    int a = g->rx0 > w->x0 ? g->rx0 : w->x0;
    int b = g->rx0 + g->rw < w->x0 + w->w ? g->rx0 + g->rw : w->x0 + w->w;
#ifndef FIRE_REF
    if (b > a && b - a <= FIRE_W) {
        int off = a - g->rx0, n = b - a;
        if (!s_body_k.ok || s_body_k.rw != g->rw || s_body_k.frame != g->frame ||
            s_body_k.off != off || s_body_k.n != n) {
            for (int y = 0; y < FIRE_H; y++)
                for (int i = 0; i < n; i++) {
                    rgb_t c = body_px(g, off + i, y);
                    s_body[y][i * 3] = c.r;
                    s_body[y][i * 3 + 1] = c.g;
                    s_body[y][i * 3 + 2] = c.b;
                }
            s_body_k.rw = g->rw;
            s_body_k.frame = g->frame;
            s_body_k.off = off;
            s_body_k.n = n;
            s_body_k.ok = true;
        }
        for (int y = 0; y < FIRE_H; y++)
            memcpy(w->buf + y * w->stride + (a - w->x0) * 3, s_body[y], (size_t)n * 3);
        return;
    }
#endif
    for (int gx = a; gx < b; gx++) {
        int x = gx - g->rx0;
        for (int y = 0; y < FIRE_H; y++) px_set(w, gx, y, body_px(g, x, y));
    }
}

typedef struct {                 /* a fire's numbers for one frame */
    float vigor, heat, frac, peak, phase;
    bool done;
    uint8_t up;
    float half, center, phoff, xoff;
    int fw, fh;
} fstate_t;

static void fstate_make(fstate_t *f, const geo_t *g, const fire_ts_t *s,
                        uint32_t seed)
{
    f->vigor = s->done ? 0.0f : s->vigor;   /* her vigor: 0 when done */
    if (s->done && s->vigor > 0.0f) f->vigor = s->vigor;   /* easing out */
    f->heat = s->heat;
    f->frac = s->frac;
    f->peak = s->peak;
    f->phase = s->phase;
    f->done = s->done;
    f->up = s->up;
    f->fw = g->fw;
    f->fh = g->fh;
    float active = s->peak * (float)g->fw;
    if (active < 2.0f) active = 2.0f;
    f->half = active * 0.5f;
    f->center = (float)(g->fw - 1) * 0.5f;
    /* a copy (seed != 0) flickers on its own: the phase and the wave's
       columns moved; the one fire (0) is her wave exactly */
    f->phoff = seed ? (float)(seed % 32u) * 2.3999632f : 0.0f;
    f->xoff = seed ? (float)(seed % 32u) * 13.0f : 0.0f;
}

/* her per-column flame height in rows */
static float col_rows(const fstate_t *f, int x)
{
    float d = fabsf((float)x - f->center);
    if (d > f->half) return 0.0f;
    float taper = 1.0f - pow16(d / f->half);
    float t = f->phase + f->phoff;
    float xx = (float)x + f->xoff;
    float wave = (fire_sinf(t + xx * 0.55f) +
                  0.5f * fire_sinf(t * 1.7f + xx * 0.9f) +
                  0.3f * fire_sinf(t * 0.4f + xx * 0.23f)) / 1.8f;
    float flick = 0.85f + 0.15f * wave;
    float v = f->vigor * (float)f->fh * taper * flick;
    return v > 0.0f ? v : 0.0f;
}

/* one flame cell's colour (her "Fire grid" loop body): ph = the column's
   rows, fill = ph - rfb > 0 */
static rgb_t flame_cell(const fstate_t *f, int x, int rfb, float ph,
                        uint32_t bucket, uint32_t hseed)
{
    float fill = ph - (float)rfb;
    float depth = (ph - (float)rfb) / (ph > 1e-6f ? ph : 1e-6f);
    float inten = 0.35f + 0.65f * depth;
    uint32_t roll = h32(((uint32_t)x * 73856093u) ^ ((uint32_t)rfb * 19349663u) ^
                        (bucket * 83492791u) ^ hseed);
    if (rfb == 0) {
        if (BELOW(roll, 0.1)) return k_green[3];       /* pick(.., 0.5 + r) */
        if (BELOW(roll, 0.13)) return k_blue[5];       /* len - 2 */
    } else if (fill < 1.0f) {
        if (BELOW(roll, 0.08)) return k_blue[4];       /* pick(.., 0.6 + r) */
        if (BELOW(roll, 0.11)) return k_purple[4];
    }
    return pick(k_fire, 12, inten * (0.3f + 0.7f * f->heat));
}

static void draw_flames(const geo_t *g, const win_t *w, const fstate_t *f,
                        uint32_t bucket, uint32_t hseed)
{
    for (int x = 0; x < g->fw; x++) {
        int gx = g->rx0 + g->fx0 + x;
        if (gx < w->x0 || gx >= w->x0 + w->w) continue;
        float ph = col_rows(f, x);
        if (ph <= 0.0f) continue;
        for (int rfb = 0; rfb < g->fh; rfb++) {
            float fill = ph - (float)rfb;
            if (fill <= 0.0f) break;
            rgb_t c = flame_cell(f, x, rfb, ph, bucket, hseed);
            int y = g->base - 1 - rfb;
            if (fill >= 1.0f) px_set(w, gx, y, c);
            else px_blend(w, gx, y, c, fill);  /* her partial cell: here
                                                  its coverage */
        }
    }
}

/* one coal cell (her coal bed loop body): row 0 the top, 1 the front */
static rgb_t coal_cell(int fw, int x, int row, float frac, float coal_heat,
                       uint32_t bucket, uint32_t hseed)
{
    float active = frac * (float)fw;
    float left = ((float)fw - active) * 0.5f;
    if (!((float)x >= left && (float)x < left + active)) return k_stone_dark;
    bool top = row == 0;
    float lit = 0.35f + 0.55f * coal_heat;
    float base_idx = coal_heat * 5.0f;
    float bias = top ? 0.5f : -1.6f;
    uint32_t hl = h32(((uint32_t)x * 2654435761u) ^ ((uint32_t)row * 668265263u) ^
                      (bucket * 40503u) ^ hseed);
    uint32_t hsh = h32(((uint32_t)x * 40503u) ^ ((uint32_t)row * 19349663u) ^
                       (bucket * 2246822519u) ^ hseed);
    int jit = top ? (int)hidx(hsh, 3) - 1 : (int)hidx(hsh, 2) - 1;
    int ci = jsround(base_idx + bias + (float)jit);
    ci = ci < 0 ? 0 : ci > 5 ? 5 : ci;
    return (float)hl * (1.0f / 4294967296.0f) < lit ? k_ember[ci] : k_ember[0];
}

/* her coal bed: two rows, each its own hashes; front row darker */
static void draw_coals(const geo_t *g, const win_t *w, float frac,
                       float coal_heat, uint32_t bucket, uint32_t hseed)
{
    for (int row = 0; row < 2; row++) {
        for (int x = 0; x < g->fw; x++) {
            int gx = g->rx0 + g->fx0 + x;
            if (gx < w->x0 || gx >= w->x0 + w->w) continue;
            px_set(w, gx, g->base + row,
                   coal_cell(g->fw, x, row, frac, coal_heat, bucket, hseed));
        }
    }
}

/* THE CELLS, FOR THE FIDELITY CHECK: her flame grid and coal bed for given
   numbers, no particles - each cell 0xRRGGBB, bit 24 a partial (tip) cell,
   0 empty. flame[rfb * fw + x], coal[row * fw + x] */
void fire_test_cells(int fw, int fh, float vigor, float heat, float frac,
                     float peak, float phase, uint32_t bucket, bool done,
                     uint32_t *flame, uint32_t *coal)
{
    geo_t g;
    memset(&g, 0, sizeof(g));
    g.fw = fw;
    g.fh = fh;
    fire_ts_t s = { frac, done ? 0.0f : vigor, heat, peak, phase, done, 0 };
    fstate_t f;
    fstate_make(&f, &g, &s, 0);
    for (int x = 0; x < fw; x++) {
        float ph = col_rows(&f, x);
        for (int rfb = 0; rfb < fh; rfb++) {
            uint32_t v = 0;
            if (ph - (float)rfb > 0.0f) {
                rgb_t c = flame_cell(&f, x, rfb, ph, bucket, 0);
                v = ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b;
                if (ph - (float)rfb < 1.0f) v |= 1u << 24;
            }
            flame[rfb * fw + x] = v;
        }
        float ch = done ? (heat > 0.45f ? heat : 0.45f) : heat;
        for (int row = 0; row < 2; row++) {
            rgb_t c = coal_cell(fw, x, row, frac, ch, bucket, 0);
            coal[row * fw + x] = ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b;
        }
    }
}

/* ---- particles: computed from their spawn slot, never carried --------- */

#define NPATH 32
#define PSTEPS 257
FIRE_BSS static float s_walk[NPATH][PSTEPS];  /* sum_{m<a} sum_{i<m} w_i */
static bool s_walk_ok;

void fire_core_init(void)
{
    if (s_walk_ok) return;
    for (int p = 0; p < NPATH; p++) {
        float v = 0.0f, x = 0.0f;
        s_walk[p][0] = 0.0f;
        for (int m = 1; m < PSTEPS; m++) {
            x += v;                                    /* x += vx */
            float wi = u01(h32((uint32_t)p * 7919u + (uint32_t)m * 104729u + 17u)) - 0.5f;
            v += wi;                                   /* vx += wander */
            s_walk[p][m] = x;
        }
    }
    s_walk_ok = true;
}

static float walk(uint32_t h, float a)          /* a: updates applied */
{
    int p = (int)(h % NPATH);
    float sg = (h & 0x10000u) ? -1.0f : 1.0f;
    if (a <= 0.0f) return 0.0f;
    if (a >= (float)(PSTEPS - 1)) a = (float)(PSTEPS - 1) - 0.001f;
    int i = (int)a;
    float fr = a - (float)i;
    return sg * (s_walk[p][i] + (s_walk[p][i + 1] - s_walk[p][i]) * fr);
}

typedef struct {                 /* the snapshots, for a spawn slot */
    const fire_ring_t *ring;
    uint32_t id;
} hist_t;

#ifdef FIRE_REF  /* rc1's path: every particle's spawn every frame */
/* the torrent's record in the snapshot in effect at tau (NULL: none) */
static const fire_tor_t *hist_rec(const hist_t *h, int64_t tau,
                                  const fire_snap_t **sp)
{
    const fire_snap_t *s = fire_snap_at(h->ring, tau);
    *sp = s;
    if (!s || (s->fl & FIRE_SF_STALE)) return NULL;
    for (int i = 0; i < s->n && i < FIRE_MAX_TOR; i++)
        if (s->tor[i].id == h->id) return &s->tor[i];
    return NULL;
}


static void draw_sparks(const geo_t *g, const win_t *w, const hist_t *hi,
                        int64_t t, uint32_t seed, uint32_t hseed)
{
    int64_t jn = slot_of(t);
    float top = (float)(g->base - g->cy0) - 2.0f / REF_CELL;   /* fy + 2 */
    float scale = (float)g->fw / REF_COLS;
    const fire_tor_t *run_tr = NULL;     /* the ratchet, run on slot by slot */
    int64_t run_j = 0, run_tk = 0;
    float run_peak = 0.0f;
    for (int64_t j = jn - SPARK_LIFE; j <= jn; j++) {
        if (j < 0) continue;
        int64_t tau = slot_t(j);
        const fire_snap_t *sn;
        const fire_tor_t *tr = hist_rec(hi, tau, &sn);
        if (!tr) { run_tr = NULL; continue; }
        fire_ts_t s;
        {
            int64_t e = tau - sn->t;
            if (e < 0) e = 0;
            float u = e >= EASE_US ? 1.0f : (float)e / (float)EASE_US;
            float sm = smooth01(u);
            s.frac = lerp_q(tr->frac0, tr->frac, sm);
            s.vigor = lerp_q(tr->vigor0, tr->vigor, sm);
            s.heat = lerp_q(tr->heat0, tr->heat, sm);
            s.done = (tr->fl & FIRE_TF_DONE) != 0;
            s.up = tr->up;
            s.phase = phase_at(tr, e);
            /* peak_at(tr, t_k, tau), the same steps: on from the slot
               before within one snapshot, afresh at a new one (or past
               peak_at's 20 s cap) */
#ifdef FIRE_REF
            if (0) {
#else
            if (tr == run_tr && sn->t == run_tk && run_j == j - 1 &&
                j - slot_of(sn->t) <= 20 * SLOT_HZ) {
#endif
                /* peak_at steps only the slots after t_k: one held before
                   it (the oldest snapshot, standing in for older ones)
                   keeps the snapshot's peak */
                if (!s.done && j > slot_of(sn->t)) {
                    float v = vigor_at(tr, tau - sn->t);
                    float nx = run_peak + (v - run_peak) * 0.03f;
                    if (nx > run_peak) run_peak = nx;
                }
            } else {
                run_peak = peak_at(tr, sn->t, tau);
            }
            run_tr = tr;
            run_tk = sn->t;
            run_j = j;
            (void)run_tr; (void)run_tk; (void)run_j;   /* FIRE_REF reads none */
            s.peak = run_peak;
        }
        if (s.done) continue;
        fstate_t f;
        fstate_make(&f, g, &s, seed);
        if (f.vigor <= 0.0f) continue;
        float rate = f.vigor * (0.4f + 0.6f * f.heat) * 2.4f * scale;
        int n = floori(rate);
        float fr = rate - (float)n;
        uint32_t sl = (uint32_t)j;
        if (u01(hs(hseed, sl, 0xFFFFu, 0)) < fr) n++;
        float a = (float)(t - tau) * ((float)SLOT_HZ * 1e-6f) + 1.0f;
        int lo = ceili(f.center - f.half), hi2 = floori(f.center + f.half);
        if (lo < 0) lo = 0;
        if (hi2 > g->fw - 1) hi2 = g->fw - 1;
        if (hi2 < lo) continue;
        uint32_t span = (uint32_t)(hi2 - lo + 1);
        for (int i = 0; i < n; i++) {
            /* a lit column (her litCols: rows > 0.6), by rejection */
            int cx = -1;
            float rows = 0.0f;
            for (uint32_t k = 0; k < 4; k++) {
                int x = lo + (int)hidx(hs(hseed, sl, (uint32_t)i, 10 + k), span);
                float r = col_rows(&f, x);
                if (r > 0.6f) { cx = x; rows = r; break; }
            }
            if (cx < 0) continue;
            float vx0 = (u01(hs(hseed, sl, (uint32_t)i, 1)) - 0.5f) * 0.5f / REF_CELL;
            float vy0 = (0.5f + u01(hs(hseed, sl, (uint32_t)i, 2)) * 1.3f) / REF_CELL;
            float decay = 0.010f + u01(hs(hseed, sl, (uint32_t)i, 3)) * 0.02f;
            bool big = u01(hs(hseed, sl, (uint32_t)i, 4)) < 0.22f;
            float hue = u01(hs(hseed, sl, (uint32_t)i, 5));
            uint32_t wp = hs(hseed, sl, (uint32_t)i, 6);
            float life = 1.0f - decay * a;
            if (life <= 0.0f) continue;
            /* y += vy; vy *= 0.985, a times: a geometric sum */
            float ra = fire_expf(a * -0.015113637810048184f);   /* 0.985^a */
            float y = rows + 0.5f + vy0 * (1.0f - ra) / 0.015f;
            if (y > top) continue;                     /* her s.y < fy + 2 */
            float x = (float)cx + 0.5f + vx0 * a + walk(wp, a) * (0.06f / REF_CELL);
            rgb_t c;
            if (hue < 0.04f) c = pick(k_blue, 7, 0.4f + life * 0.5f);
            else if (hue < 0.06f) c = pick(k_green, 6, 0.4f + life * 0.5f);
            else c = pick(k_fire, 12, 0.45f + 0.55f * life);
            float al = life * 1.3f;
            if (al > 1.0f) al = 1.0f;
            if (!big) al *= 0.6f;                      /* her 1 px spark is
                                                         a fifth of a cell */
            int px = floori(x);
            if (px < 0 || px >= g->fw) continue;       /* her chamber clip */
            int py = g->base - 1 - floori(y);
            if (py < g->cy0) continue;
            px_blend(w, g->rx0 + g->fx0 + px, py, c, al);
        }
    }
}

static void draw_smoke(const geo_t *g, const win_t *w, const hist_t *hi,
                       int64_t t, uint32_t hseed)
{
    int64_t jn = slot_of(t);
    float top = (float)(g->base - g->cy0) - 2.0f / REF_CELL;
    float scale = (float)g->fw / REF_COLS;
    int xmin = g->rx0 + g->cx0, xmax = g->rx0 + g->cx0 + g->cw - 1;
    for (int64_t j = jn - SMOKE_LIFE; j <= jn; j++) {
        if (j < 0) continue;
        int64_t tau = slot_t(j);
        const fire_snap_t *sn;
        const fire_tor_t *tr = hist_rec(hi, tau, &sn);
        if (!tr || tr->up == 0) continue;
        fire_ts_t s;                     /* what smoke reads: frac and up */
#ifdef FIRE_REF
        fire_tor_at(tr, sn->t, tau, &s);
#else
        int64_t e = tau - sn->t;
        float u = e >= EASE_US ? 1.0f : e <= 0 ? 0.0f : (float)e / (float)EASE_US;
        s.frac = lerp_q(tr->frac0, tr->frac, smooth01(u));
        s.up = tr->up;
#endif
        float up6 = (float)s.up / 6.0f;
        float rate = (up6 < 1.0f ? up6 : 1.0f) * 0.9f * scale;
        int n = floori(rate);
        float fr = rate - (float)n;
        uint32_t sl = (uint32_t)j ^ 0x5A5A0000u;
        if (u01(hs(hseed, sl, 0xFFFFu, 0)) < fr) n++;
        float active = s.frac * (float)g->fw;
        float cleft = ((float)g->fw - active) * 0.5f;
        float left = cleft + active * 0.15f;
        float wspan = active * 0.7f;
        if (wspan < 1.0f) wspan = 1.0f;
        float a = (float)(t - tau) * ((float)SLOT_HZ * 1e-6f) + 1.0f;
        for (int i = 0; i < n; i++) {
            float x0 = left + u01(hs(hseed, sl, (uint32_t)i, 1)) * wspan;
            float vx0 = (u01(hs(hseed, sl, (uint32_t)i, 2)) - 0.5f) * 0.3f / REF_CELL;
            float vy0 = (0.15f + u01(hs(hseed, sl, (uint32_t)i, 3)) * 0.4f) / REF_CELL;
            float decay = 0.004f + u01(hs(hseed, sl, (uint32_t)i, 4)) * 0.006f;
            float size0 = 0.6f + u01(hs(hseed, sl, (uint32_t)i, 5)) * 0.6f;
            float grow = 0.01f + u01(hs(hseed, sl, (uint32_t)i, 6)) * 0.02f;
            uint32_t wp = hs(hseed, sl, (uint32_t)i, 7);
            float life = 1.0f - decay * a;
            if (life <= 0.0f) continue;
            float ra = fire_expf(a * -0.006018072325648f);    /* 0.994^a */
            float y = vy0 * (1.0f - ra) / 0.006f;     /* above the coals */
            if (y > top) continue;
            float x = x0 + vx0 * a + walk(wp, a) * (0.03f / REF_CELL);
            float size = size0 + grow * a;
            int side = jsround(size);
            if (side < 1) side = 1;
            int gv = jsround(70.0f + 80.0f * life);
            rgb_t c = { (uint8_t)gv, (uint8_t)(gv - 6), (uint8_t)(gv - 14) };
            float al = life * 0.3f;
            if (al > 0.26f) al = 0.26f;
            int px0 = g->rx0 + g->fx0 + floori(x);
            int py0 = g->base - ceili(y);            /* the square's top row */
            for (int dy = 0; dy < side; dy++) {
                int py = py0 + dy;
                if (py < g->cy0 || py >= g->cy0 + g->ch) continue;
                for (int dx = 0; dx < side; dx++) {
                    int gx = px0 + dx;
                    if (gx < xmin || gx > xmax) continue;   /* the chamber */
                    px_blend(w, gx, py, c, al);
                }
            }
        }
    }
}

#else  /* the panels' path */

/* THE SPAWN, ONCE A SLOT (0.76.0-rc2; the owner: "try to cut the expensive
   parts but remain identical on the draw"). A particle is a pure function
   of its spawn slot and the snapshot in effect then; only its age moves
   from frame to frame. rc1 worked every live particle's spawn out again
   every frame - each slot ~2.5 times a second for its 100 (sparks) or 250
   (smoke) slots: the hashes, and for a spark the lit-column search with
   its sines. Now a slot's spawn is worked out once and kept under a key of
   everything it reads - the slot, the snapshot's time and record, the
   seeds, the furnace's size - and a frame only ages it, in the same float
   operations as rc1: the same pixels (tools/fire/golden.c draws rc1's own
   fire_core.c against this one, frame for frame; the gates run it). */

/* the snapshots in effect at rising taus: the walk a slot loop takes
   through the ring - fire_snap_at's answer (the last held at or before
   tau, else the oldest), without its search from the newest each time */
static const fire_tor_t *hist_walk(const hist_t *h, int64_t tau, int *k,
                                   const fire_snap_t **sp)
{
    const fire_ring_t *r = h->ring;
    *sp = NULL;
    if (!r || r->n <= 0) return NULL;
    while (*k + 1 < r->n && r->s[*k + 1].t <= tau) (*k)++;
    const fire_snap_t *s = *k >= 0 ? &r->s[*k] : &r->s[0];
    *sp = s;
    if (s->fl & FIRE_SF_STALE) return NULL;
    for (int i = 0; i < s->n && i < FIRE_MAX_TOR; i++)
        if (s->tor[i].id == h->id) return &s->tor[i];
    return NULL;
}

#define SPK_MAX 16               /* a slot's sparks: 2.4 x 430 / 72 < 15 at
                                    8 panels (vigor, heat <= 1) */
typedef struct {
    float rows, vx0, vy0, decay, hue;
    uint32_t wp;
    int16_t cx;
    uint8_t big;
} spk_t;
typedef struct {
    int64_t j, sn_t;             /* the key: the slot, the snapshot's t, */
    fire_tor_t rec;              /* its record of the torrent, */
    uint32_t seed, hseed;        /* the seeds, */
    int32_t fw, fh;              /* the furnace */
    float peak;                  /* the ratchet at the slot */
    uint8_t ok, n;
    spk_t p[SPK_MAX];
} spk_slot_t;
#define SPK_SLOTS (SPARK_LIFE + 1)
FIRE_BSS static spk_slot_t s_spk[SPK_SLOTS];

static void spk_fill(spk_slot_t *e, const geo_t *g, const fire_snap_t *sn,
                     const fire_tor_t *tr, int64_t j, uint32_t seed, uint32_t hseed)
{
    int64_t tau = slot_t(j);
    e->ok = 1;
    e->j = j;
    e->sn_t = sn->t;
    e->rec = *tr;
    e->seed = seed;
    e->hseed = hseed;
    e->fw = g->fw;
    e->fh = g->fh;
    e->n = 0;
    fire_ts_t s;
    int64_t ee = tau - sn->t;
    if (ee < 0) ee = 0;
    float u = ee >= EASE_US ? 1.0f : (float)ee / (float)EASE_US;
    float sm = smooth01(u);
    s.frac = lerp_q(tr->frac0, tr->frac, sm);
    s.vigor = lerp_q(tr->vigor0, tr->vigor, sm);
    s.heat = lerp_q(tr->heat0, tr->heat, sm);
    s.done = (tr->fl & FIRE_TF_DONE) != 0;
    s.up = tr->up;
    s.phase = phase_at(tr, ee);
    /* the ratchet: on from the slot before when it is kept for the same
       snapshot - peak_at's own steps - within peak_at's 20 s cap; else
       peak_at (the same float either way) */
    const spk_slot_t *pv = &s_spk[(j + SPK_SLOTS - 1) % SPK_SLOTS];
    if (j >= 1 && pv->ok && pv->j == j - 1 && pv->sn_t == sn->t &&
        !memcmp(&pv->rec, tr, sizeof(*tr)) && j - slot_of(sn->t) <= 20 * SLOT_HZ) {
        float pk = pv->peak;
        if (!s.done && j > slot_of(sn->t)) {
            float v = vigor_at(tr, tau - sn->t);
            float nx = pk + (v - pk) * 0.03f;
            if (nx > pk) pk = nx;
        }
        e->peak = pk;
    } else {
        e->peak = peak_at(tr, sn->t, tau);
    }
    s.peak = e->peak;
    if (s.done) return;
    fstate_t f;
    fstate_make(&f, g, &s, seed);
    if (f.vigor <= 0.0f) return;
    float scale = (float)g->fw / REF_COLS;
    float rate = f.vigor * (0.4f + 0.6f * f.heat) * 2.4f * scale;
    int n = floori(rate);
    float fr = rate - (float)n;
    uint32_t sl = (uint32_t)j;
    if (u01(hs(hseed, sl, 0xFFFFu, 0)) < fr) n++;
    int lo = ceili(f.center - f.half), hi2 = floori(f.center + f.half);
    if (lo < 0) lo = 0;
    if (hi2 > g->fw - 1) hi2 = g->fw - 1;
    if (hi2 < lo) return;
    uint32_t span = (uint32_t)(hi2 - lo + 1);
    for (int i = 0; i < n && e->n < SPK_MAX; i++) {
        /* a lit column (her litCols: rows > 0.6), by rejection */
        int cx = -1;
        float rows = 0.0f;
        for (uint32_t k = 0; k < 4; k++) {
            int x = lo + (int)hidx(hs(hseed, sl, (uint32_t)i, 10 + k), span);
            float r = col_rows(&f, x);
            if (r > 0.6f) { cx = x; rows = r; break; }
        }
        if (cx < 0) continue;
        spk_t *p = &e->p[e->n++];
        p->cx = (int16_t)cx;
        p->rows = rows;
        p->vx0 = (u01(hs(hseed, sl, (uint32_t)i, 1)) - 0.5f) * 0.5f / REF_CELL;
        p->vy0 = (0.5f + u01(hs(hseed, sl, (uint32_t)i, 2)) * 1.3f) / REF_CELL;
        p->decay = 0.010f + u01(hs(hseed, sl, (uint32_t)i, 3)) * 0.02f;
        p->big = u01(hs(hseed, sl, (uint32_t)i, 4)) < 0.22f;
        p->hue = u01(hs(hseed, sl, (uint32_t)i, 5));
        p->wp = hs(hseed, sl, (uint32_t)i, 6);
    }
}

static void draw_sparks(const geo_t *g, const win_t *w, const hist_t *hi,
                        int64_t t, uint32_t seed, uint32_t hseed)
{
    int64_t jn = slot_of(t);
    float top = (float)(g->base - g->cy0) - 2.0f / REF_CELL;   /* fy + 2 */
    int x0 = g->rx0 + g->fx0;
    int k = -1;
    for (int64_t j = jn - SPARK_LIFE; j <= jn; j++) {
        if (j < 0) continue;
        int64_t tau = slot_t(j);
        const fire_snap_t *sn;
        const fire_tor_t *tr = hist_walk(hi, tau, &k, &sn);
        if (!tr) continue;
        spk_slot_t *e = &s_spk[j % SPK_SLOTS];
        if (!(e->ok && e->j == j && e->sn_t == sn->t && e->seed == seed &&
              e->hseed == hseed && e->fw == g->fw && e->fh == g->fh &&
              !memcmp(&e->rec, tr, sizeof(*tr))))
            spk_fill(e, g, sn, tr, j, seed, hseed);
        if (!e->n) continue;
        float a = (float)(t - tau) * ((float)SLOT_HZ * 1e-6f) + 1.0f;
        for (int i = 0; i < e->n; i++) {
            const spk_t *p = &e->p[i];
            float life = 1.0f - p->decay * a;
            if (life <= 0.0f) continue;
            /* where it is first - a spark off this panel's columns is
               drawn by another (px_blend would drop it: the same pixels) */
            float x = (float)p->cx + 0.5f + p->vx0 * a + walk(p->wp, a) * (0.06f / REF_CELL);
            int px = floori(x);
            if (px < 0 || px >= g->fw) continue;       /* her chamber clip */
            if (x0 + px < w->x0 || x0 + px >= w->x0 + w->w) continue;
            /* y += vy; vy *= 0.985, a times: a geometric sum */
            float ra = fire_expf(a * -0.015113637810048184f);   /* 0.985^a */
            float y = p->rows + 0.5f + p->vy0 * (1.0f - ra) / 0.015f;
            if (y > top) continue;                     /* her s.y < fy + 2 */
            int py = g->base - 1 - floori(y);
            if (py < g->cy0) continue;
            rgb_t c;
            if (p->hue < 0.04f) c = pick(k_blue, 7, 0.4f + life * 0.5f);
            else if (p->hue < 0.06f) c = pick(k_green, 6, 0.4f + life * 0.5f);
            else c = pick(k_fire, 12, 0.45f + 0.55f * life);
            float al = life * 1.3f;
            if (al > 1.0f) al = 1.0f;
            if (!p->big) al *= 0.6f;                   /* her 1 px spark is
                                                         a fifth of a cell */
            px_blend(w, x0 + px, py, c, al);
        }
    }
}

#define SMK_MAX 8                /* a slot's puffs: 0.9 x 430 / 72 < 6 */
typedef struct {
    float x0, vx0, vy0, decay, size0, grow;
    uint32_t wp;
} smk_t;
typedef struct {
    int64_t j, sn_t;             /* the key: the slot, the snapshot's t, */
    fire_tor_t rec;              /* its record, */
    uint32_t hseed;              /* the seed, */
    int32_t fw;                  /* the furnace */
    uint8_t ok, n;
    smk_t p[SMK_MAX];
} smk_slot_t;
#define SMK_SLOTS (SMOKE_LIFE + 1)
FIRE_BSS static smk_slot_t s_smk[SMK_SLOTS];

static void smk_fill(smk_slot_t *e, const geo_t *g, const fire_snap_t *sn,
                     const fire_tor_t *tr, int64_t j, uint32_t hseed)
{
    int64_t tau = slot_t(j);
    e->ok = 1;
    e->j = j;
    e->sn_t = sn->t;
    e->rec = *tr;
    e->hseed = hseed;
    e->fw = g->fw;
    e->n = 0;
    if (tr->up == 0) return;
    int64_t ee = tau - sn->t;
    float u = ee >= EASE_US ? 1.0f : ee <= 0 ? 0.0f : (float)ee / (float)EASE_US;
    float frac = lerp_q(tr->frac0, tr->frac, smooth01(u));
    float up6 = (float)tr->up / 6.0f;
    float scale = (float)g->fw / REF_COLS;
    float rate = (up6 < 1.0f ? up6 : 1.0f) * 0.9f * scale;
    int n = floori(rate);
    float fr = rate - (float)n;
    uint32_t sl = (uint32_t)j ^ 0x5A5A0000u;
    if (u01(hs(hseed, sl, 0xFFFFu, 0)) < fr) n++;
    float active = frac * (float)g->fw;
    float cleft = ((float)g->fw - active) * 0.5f;
    float left = cleft + active * 0.15f;
    float wspan = active * 0.7f;
    if (wspan < 1.0f) wspan = 1.0f;
    for (int i = 0; i < n && e->n < SMK_MAX; i++) {
        smk_t *p = &e->p[e->n++];
        p->x0 = left + u01(hs(hseed, sl, (uint32_t)i, 1)) * wspan;
        p->vx0 = (u01(hs(hseed, sl, (uint32_t)i, 2)) - 0.5f) * 0.3f / REF_CELL;
        p->vy0 = (0.15f + u01(hs(hseed, sl, (uint32_t)i, 3)) * 0.4f) / REF_CELL;
        p->decay = 0.004f + u01(hs(hseed, sl, (uint32_t)i, 4)) * 0.006f;
        p->size0 = 0.6f + u01(hs(hseed, sl, (uint32_t)i, 5)) * 0.6f;
        p->grow = 0.01f + u01(hs(hseed, sl, (uint32_t)i, 6)) * 0.02f;
        p->wp = hs(hseed, sl, (uint32_t)i, 7);
    }
}

static void draw_smoke(const geo_t *g, const win_t *w, const hist_t *hi,
                       int64_t t, uint32_t hseed)
{
    int64_t jn = slot_of(t);
    float top = (float)(g->base - g->cy0) - 2.0f / REF_CELL;
    int xmin = g->rx0 + g->cx0, xmax = g->rx0 + g->cx0 + g->cw - 1;
    if (xmin < w->x0) xmin = w->x0;            /* the chamber, in the window */
    if (xmax > w->x0 + w->w - 1) xmax = w->x0 + w->w - 1;
    int k = -1;
    for (int64_t j = jn - SMOKE_LIFE; j <= jn; j++) {
        if (j < 0) continue;
        int64_t tau = slot_t(j);
        const fire_snap_t *sn;
        const fire_tor_t *tr = hist_walk(hi, tau, &k, &sn);
        if (!tr || tr->up == 0) continue;
        smk_slot_t *e = &s_smk[j % SMK_SLOTS];
        if (!(e->ok && e->j == j && e->sn_t == sn->t && e->hseed == hseed &&
              e->fw == g->fw && !memcmp(&e->rec, tr, sizeof(*tr))))
            smk_fill(e, g, sn, tr, j, hseed);
        float a = (float)(t - tau) * ((float)SLOT_HZ * 1e-6f) + 1.0f;
        for (int i = 0; i < e->n; i++) {
            const smk_t *p = &e->p[i];
            float life = 1.0f - p->decay * a;
            if (life <= 0.0f) continue;
            float ra = fire_expf(a * -0.006018072325648f);    /* 0.994^a */
            float y = p->vy0 * (1.0f - ra) / 0.006f;   /* above the coals */
            if (y > top) continue;
            float x = p->x0 + p->vx0 * a + walk(p->wp, a) * (0.03f / REF_CELL);
            float size = p->size0 + p->grow * a;
            int side = jsround(size);
            if (side < 1) side = 1;
            int px0 = g->rx0 + g->fx0 + floori(x);
            if (px0 > xmax || px0 + side - 1 < xmin) continue;   /* none of
                                                   it in this window */
            int gv = jsround(70.0f + 80.0f * life);
            rgb_t c = { (uint8_t)gv, (uint8_t)(gv - 6), (uint8_t)(gv - 14) };
            float al = life * 0.3f;
            if (al > 0.26f) al = 0.26f;
            int py0 = g->base - ceili(y);              /* the square's top row */
            for (int dy = 0; dy < side; dy++) {
                int py = py0 + dy;
                if (py < g->cy0 || py >= g->cy0 + g->ch) continue;
                for (int dx = 0; dx < side; dx++) {
                    int gx = px0 + dx;
                    if (gx < xmin || gx > xmax) continue;   /* the chamber */
                    px_blend(w, gx, py, c, al);
                }
            }
        }
    }
}
#endif  /* FIRE_REF */

/* ---- the name: once across its fire at each change -------------------- */

#define NAME_PX_S 20                 /* scroll speed */
static void draw_name(const geo_t *g, const win_t *w, const char *name,
                      int64_t since, int64_t t, fire_glyph_fn glyph)
{
    if (!name || !name[0] || !glyph || since == INT64_MIN || t < since) return;
    int tw = 0;
    for (const char *p = name; *p; p++) {
        uint8_t l, iw;
        if (glyph(*p, &l, &iw)) tw += iw + 1;
    }
    int64_t moved = ((t - since) * NAME_PX_S) / 1000000;
    if (moved > g->rw + tw + 2) return;              /* gone by */
    int x = g->rx0 + g->rw - (int)moved;             /* enters at the right */
    int y = g->cy0 + 1;
    for (const char *p = name; *p; p++) {
        uint8_t l, iw;
        const uint8_t *rows = glyph(*p, &l, &iw);
        if (!rows) continue;
        for (int ry = 0; ry < 8; ry++) {
            uint8_t bits = rows[ry];
            for (int cx = 0; cx < iw; cx++) {
                if (!(bits & (0x80u >> (l + cx)))) continue;
                int gx = x + cx, yy = y + ry;
                if (gx < g->rx0 + g->cx0 || gx >= g->rx0 + g->cx0 + g->cw) continue;
                rgb_t sh = k_chamber, fg = { 255, 214, 150 };
                px_set(w, gx + 1, yy + 1, sh);           /* a shadow */
                px_set(w, gx, yy, fg);
            }
        }
        x += iw + 1;
    }
}

/* when this region's name began to scroll: the latest of its rotation's
   turn, the live set's change, and every five minutes (staggered) */
static int64_t name_since(const fire_cfg_t *cfg, const fire_snap_t *s,
                          const fire_region_t *rg, int64_t t)
{
    int64_t best = INT64_MIN;
    if (cfg->rotate_s) {
        int64_t per = (int64_t)cfg->rotate_s * 1000000;
        best = (t / per) * per;
    }
    if (s && s->order_t <= t && s->order_t > best) best = s->order_t;
    int64_t per5 = 300000000LL, off = (int64_t)(rg->x0 / FIRE_W) * 17000000LL;
    int64_t p5 = ((t - off) / per5) * per5 + off;
    if (p5 <= t && p5 > best) best = p5;
    return best;
}

static const char *name_of(const fire_ring_t *ring, uint32_t id)
{
    for (int i = 0; i < FIRE_MAX_TOR; i++)
        if (ring->name_id[i] == id && ring->name[i][0]) return ring->name[i];
    return NULL;
}

/* where the time goes: the clock read between the stages (none: no reads) */
static fire_clock_fn s_clk;
static uint32_t s_st[FIRE_ST_N];
static int64_t s_tk;
void fire_core_clock(fire_clock_fn fn) { s_clk = fn; }
void fire_core_stages(uint32_t us[FIRE_ST_N]) { memcpy(us, s_st, sizeof(s_st)); }
static void stage(int k)
{
    if (!s_clk) return;
    int64_t n = s_clk();
    if (k >= 0) s_st[k] += (uint32_t)(n - s_tk);
    s_tk = n;
}

/* a region, drawn into the window (it may cover part of the region) */
static void draw_region(const fire_cfg_t *cfg, const fire_ring_t *ring,
                        const fire_snap_t *s, const fire_region_t *rg,
                        int64_t t, fire_glyph_fn glyph, const win_t *w)
{
    geo_t g;
    stage(-1);
    geo_make(&g, rg->x0, rg->w, cfg->frame != 0);
    draw_body(&g, w);
    stage(FIRE_ST_BODY);
    uint32_t bucket = (uint32_t)(slot_of(t) / 3);     /* her frame / 3 */
    if (rg->tor < 0 || !s) {                           /* embers */
        draw_coals(&g, w, 1.0f, 0.08f, bucket, h32(0xE3BE5u ^ rg->seed));
        stage(FIRE_ST_COALS);
        return;
    }
    const fire_tor_t *tr = &s->tor[rg->tor];
    uint32_t hseed = (tr->id == 0 && rg->seed == 0) ? 0u
                   : h32(tr->id * 0x9E3779B1u ^ rg->seed * 0x85EBCA77u ^ 0x7Fu);
    fire_ts_t now;
    fire_tor_at(tr, s->t, t, &now);
    fstate_t f;
    fstate_make(&f, &g, &now, rg->seed);
    draw_flames(&g, w, &f, bucket, hseed);
    stage(FIRE_ST_FLAMES);
    hist_t hi = { ring, tr->id };
    draw_sparks(&g, w, &hi, t, rg->seed, hseed);
    stage(FIRE_ST_SPARKS);
    float coal_heat = now.done ? (now.heat > 0.45f ? now.heat : 0.45f) : now.heat;
    draw_coals(&g, w, now.frac, coal_heat, bucket, hseed);
    stage(FIRE_ST_COALS);
    draw_smoke(&g, w, &hi, t, hseed);
    stage(FIRE_ST_SMOKE);
    if (cfg->names && (s->fl & FIRE_SF_NAMES))
        draw_name(&g, w, name_of(ring, tr->id), name_since(cfg, s, rg, t), t,
                  glyph);
    stage(FIRE_ST_NAME);
}

void fire_render(const fire_cfg_t *cfg, const fire_ring_t *ring, int64_t t,
                 fire_glyph_fn glyph, uint8_t *out, bool wide)
{
    fire_core_init();
    memset(s_st, 0, sizeof(s_st));
    const fire_snap_t *s = fire_snap_at(ring, t);
    int n = cfg->n < 1 ? 1 : cfg->n > FIRE_MAX_STRIP ? FIRE_MAX_STRIP : cfg->n;
    if (!wide) {
        win_t w = { out, (cfg->idx < n ? cfg->idx : 0) * FIRE_W, FIRE_W, FIRE_W * 3 };
        fire_region_t rg;
        fire_layout(cfg, s, t, &rg);
        draw_region(cfg, ring, s, &rg, t, glyph, &w);
        return;
    }
    /* the whole strip: each region once, over all of its width */
    win_t w = { out, 0, n * FIRE_W, n * FIRE_W * 3 };
    int done_x = 0;
    for (int p = 0; p < n; p++) {
        fire_cfg_t c = *cfg;
        c.idx = (uint8_t)p;
        fire_region_t rg;
        fire_layout(&c, s, t, &rg);
        if (p * FIRE_W < done_x) continue;             /* drawn with its region */
        win_t rw = w;
        draw_region(&c, ring, s, &rg, t, glyph, &rw);
        done_x = rg.x0 + rg.w;
    }
}

/* ===================================================================== */
/* the source's side                                                      */

/* ---- a small JSON reader: no allocation, depth-bounded ---------------- */

typedef struct { const char *p, *e; int depth; bool bad; } js_t;

static void js_ws(js_t *j)
{
    while (j->p < j->e && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' ||
                           *j->p == '\r')) j->p++;
}
static bool js_lit(js_t *j, const char *s)
{
    size_t n = strlen(s);
    if ((size_t)(j->e - j->p) < n || memcmp(j->p, s, n) != 0) return false;
    j->p += n;
    return true;
}
/* a string: into out (ASCII, '?' for the rest; may be NULL), truncated */
static bool js_str(js_t *j, char *out, int cap)
{
    int n = 0;
    js_ws(j);
    if (j->p >= j->e || *j->p != '"') return false;
    j->p++;
    while (j->p < j->e) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') {
            if (out && cap > 0) out[n < cap ? n : cap - 1] = 0;
            return true;
        }
        char o = 0;
        if (c == '\\') {
            if (j->p >= j->e) return false;
            char e = *j->p++;
            switch (e) {
            case '"': o = '"'; break;
            case '\\': o = '\\'; break;
            case '/': o = '/'; break;
            case 'b': case 'f': case 'n': case 'r': case 't': o = ' '; break;
            case 'u': {
                unsigned v = 0;
                for (int k = 0; k < 4; k++) {
                    if (j->p >= j->e) return false;
                    char h = *j->p++;
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    else return false;
                }
                if (v >= 0xDC00 && v <= 0xDFFF) continue;   /* a low surrogate:
                                                   its high one gave the '?' */
                o = (v >= 0x20 && v < 0x7F) ? (char)v : '?';
                break;
            }
            default: return false;
            }
        } else if (c < 0x20) {
            return false;                              /* raw control */
        } else if (c >= 0x80 && c < 0xC0) {
            continue;                                  /* a continuation */
        } else if (c >= 0x7F) {
            o = '?';                                   /* DEL, a lead byte */
        } else {
            o = (char)c;
        }
        if (out && n < cap - 1) out[n++] = o;
    }
    return false;
}
/* a number, as a double from its digits (no strtod: the same everywhere) */
static bool js_num(js_t *j, double *out)
{
    js_ws(j);
    const char *p = j->p;
    bool neg = false;
    if (p < j->e && *p == '-') { neg = true; p++; }
    if (p >= j->e || *p < '0' || *p > '9') return false;
    double v = 0.0;
    int digits = 0;
    while (p < j->e && *p >= '0' && *p <= '9') {
        if (digits < 18) v = v * 10.0 + (double)(*p - '0');
        else v *= 10.0;
        digits++;
        p++;
    }
    int ex = 0;
    if (p < j->e && *p == '.') {
        p++;
        if (p >= j->e || *p < '0' || *p > '9') return false;
        while (p < j->e && *p >= '0' && *p <= '9') {
            if (digits < 18) { v = v * 10.0 + (double)(*p - '0'); ex--; digits++; }
            p++;
        }
    }
    if (p < j->e && (*p == 'e' || *p == 'E')) {
        p++;
        bool en = false;
        if (p < j->e && (*p == '+' || *p == '-')) { en = *p == '-'; p++; }
        if (p >= j->e || *p < '0' || *p > '9') return false;
        int e = 0;
        while (p < j->e && *p >= '0' && *p <= '9') {
            if (e < 1000) e = e * 10 + (*p - '0');
            p++;
        }
        ex += en ? -e : e;
    }
    if (ex > 300) ex = 300;
    if (ex < -300) ex = -300;
    while (ex > 0) { v *= 10.0; ex--; }
    while (ex < 0) { v /= 10.0; ex++; }
    j->p = p;
    *out = neg ? -v : v;
    return true;
}
static bool js_skip(js_t *j);
static bool js_skip_obj(js_t *j, char open, char close)
{
    if (++j->depth > 16) return false;
    j->p++;                                            /* the open */
    js_ws(j);
    if (j->p < j->e && *j->p == close) { j->p++; j->depth--; return true; }
    for (;;) {
        if (open == '{') {
            if (!js_str(j, NULL, 0)) return false;
            js_ws(j);
            if (j->p >= j->e || *j->p != ':') return false;
            j->p++;
        }
        if (!js_skip(j)) return false;
        js_ws(j);
        if (j->p >= j->e) return false;
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == close) { j->p++; j->depth--; return true; }
        return false;
    }
}
static bool js_skip(js_t *j)                           /* any one value */
{
    js_ws(j);
    if (j->p >= j->e) return false;
    char c = *j->p;
    if (c == '{') return js_skip_obj(j, '{', '}');
    if (c == '[') return js_skip_obj(j, '[', ']');
    if (c == '"') return js_str(j, NULL, 0);
    if (c == 't') return js_lit(j, "true");
    if (c == 'f') return js_lit(j, "false");
    if (c == 'n') return js_lit(j, "null");
    double d;
    return js_num(j, &d);
}

typedef struct {                 /* what one object said */
    bool has_frac, has_torrents;
    fire_row_t row;
    const char *tor_at;          /* the "torrents" array */
    bool error;
    char state[16];
} jobj_t;

/* one torrent object's fields into r (unknown keys skipped) */
static bool js_row(js_t *j, jobj_t *o, bool top)
{
    js_ws(j);
    if (j->p >= j->e || *j->p != '{') return false;
    if (++j->depth > 16) return false;
    j->p++;
    js_ws(j);
    if (j->p < j->e && *j->p == '}') { j->p++; j->depth--; return true; }
    for (;;) {
        char key[24];
        if (!js_str(j, key, sizeof(key))) return false;
        js_ws(j);
        if (j->p >= j->e || *j->p != ':') return false;
        j->p++;
        js_ws(j);
        if (j->p >= j->e) return false;
        double d;
        fire_row_t *r = &o->row;
        if (!strcmp(key, "torrents") && top) {
            o->has_torrents = true;
            o->tor_at = j->p;
            if (!js_skip(j)) return false;
        } else if (!strcmp(key, "error") && top) {
            o->error = true;
            if (!js_skip(j)) return false;
        } else if (!strcmp(key, "name")) {
            if (*j->p == '"') { if (!js_str(j, r->name, sizeof(r->name))) return false; }
            else if (!js_skip(j)) return false;
        } else if (!strcmp(key, "state")) {
            if (*j->p == '"') { if (!js_str(j, o->state, sizeof(o->state))) return false; }
            else if (!js_skip(j)) return false;
        } else if (!strcmp(key, "done") || !strcmp(key, "moving")) {
            bool v;
            if (js_lit(j, "true")) v = true;
            else if (js_lit(j, "false")) v = false;
            else if (js_lit(j, "null")) v = false;
            else return false;
            if (key[0] == 'd') r->done = v; else r->moving = v;
        } else if (*j->p == '-' || (*j->p >= '0' && *j->p <= '9')) {
            if (!js_num(j, &d)) return false;
            if (!(d == d)) d = 0.0;
            if (!strcmp(key, "id")) r->id = d >= 0 && d < 4294967295.0 ? (uint32_t)d : 0;
            else if (!strcmp(key, "fraction")) { r->fraction = (float)d; o->has_frac = true; }
            else if (!strcmp(key, "rate_bps")) r->rate_bps = (float)d;
            else if (!strcmp(key, "up_rate_bps")) r->up_rate_bps = (float)d;
            else if (!strcmp(key, "active_s")) r->active_s = (float)d;
            else if (!strcmp(key, "peers")) r->peers = d > 1e6 ? 1000000 : d < 0 ? 0 : (int)d;
            else if (!strcmp(key, "up_peers")) r->up_peers = d > 1e6 ? 1000000 : d < 0 ? 0 : (int)d;
        } else if (!strcmp(key, "active_s") && js_lit(j, "null")) {
            r->active_s = -1.0f;
        } else {
            if (!js_skip(j)) return false;
        }
        js_ws(j);
        if (j->p >= j->e) return false;
        if (*j->p == ',') { j->p++; js_ws(j); continue; }
        if (*j->p == '}') { j->p++; j->depth--; return true; }
        return false;
    }
}

static void row_finish(fire_row_t *r, const char *state, bool old_api)
{
    if (!(r->fraction >= 0.0f)) r->fraction = 0.0f;
    if (r->fraction > 1.0f) r->fraction = 1.0f;
    if (!(r->rate_bps >= 0.0f)) r->rate_bps = 0.0f;
    if (!(r->up_rate_bps >= 0.0f)) r->up_rate_bps = 0.0f;
    if (!strcmp(state, "done")) r->done = true;
    if (old_api) {               /* no activity field: what it shows */
        r->live = !strcmp(state, "active") || r->rate_bps > 0.0f ||
                  r->up_peers > 0;
    } else {
        r->live = r->moving ||
                  (r->active_s >= 0.0f && r->active_s <= FIRE_LIVE_S);
    }
}

int fire_parse(const char *json, int len, fire_row_t *rows, int max,
               bool *old_api)
{
    js_t j = { json, json + (len > 0 ? len : 0), 0, false };
    jobj_t top;
    memset(&top, 0, sizeof(top));
    top.row.active_s = -1.0f;
    if (old_api) *old_api = false;
    if (!js_row(&j, &top, true)) return -1;
    js_ws(&j);
    if (j.p != j.e) return -1;                         /* trailing junk */
    if (top.error) return -1;
    if (top.has_frac) {                                /* /api/progress */
        if (old_api) *old_api = true;
        if (max < 1) return 0;
        /* her poll()'s stand-ins (the name holds 23 of their chars) */
        if (!strncmp(top.row.name, "(transmission unreachable)", FIRE_NAME_LEN - 1))
            return -1;                                 /* the daemon is down */
        if (!strcmp(top.row.name, "(no torrents)")) return 0;
        rows[0] = top.row;
        row_finish(&rows[0], top.state, true);
        return 1;
    }
    if (!top.has_torrents || !top.tor_at) return -1;
    js_t a = { top.tor_at, json + len, 0, false };
    js_ws(&a);
    if (a.p >= a.e || *a.p != '[') return -1;
    a.p++;
    js_ws(&a);
    int n = 0;
    if (a.p < a.e && *a.p == ']') return 0;
    for (;;) {
        jobj_t o;
        memset(&o, 0, sizeof(o));
        o.row.active_s = -1.0f;
        if (!js_row(&a, &o, false)) return -1;
        if (n < max) {
            rows[n] = o.row;
            row_finish(&rows[n], o.state, false);
            n++;
        }
        js_ws(&a);
        if (a.p >= a.e) return -1;
        if (*a.p == ',') { a.p++; continue; }
        if (*a.p == ']') break;
        return -1;
    }
    return n;
}

/* ---- rows -> the next snapshot ----------------------------------------- */

static int rank_cmp(const fire_row_t *a, const fire_row_t *b)
{
    /* her auto-pick: downloads first, the fastest first; then seeding, the
       busiest first; ids break ties */
    int ca = a->done ? 0 : 1, cb = b->done ? 0 : 1;
    if (ca != cb) return cb - ca;
    float va = a->done ? a->up_rate_bps : a->rate_bps;
    float vb = b->done ? b->up_rate_bps : b->rate_bps;
    if (va != vb) return va > vb ? -1 : 1;
    return a->id < b->id ? -1 : a->id > b->id ? 1 : 0;
}

void fire_src_step(fire_src_t *src, const fire_row_t *rows, int nrows,
                   float max_rate_bps, int64_t t, bool stale, bool old_api,
                   bool names, fire_snap_t *out,
                   char names_out[FIRE_MAX_TOR][FIRE_NAME_LEN])
{
    /* the live rows, in ideal rank order */
    const fire_row_t *live[FIRE_ROWS_MAX];
    int m = 0;
    for (int i = 0; i < nrows && m < FIRE_ROWS_MAX; i++)
        if (rows[i].live) live[m++] = &rows[i];
    for (int i = 1; i < m; i++) {
        const fire_row_t *v = live[i];
        int k = i - 1;
        while (k >= 0 && rank_cmp(live[k], v) > 0) { live[k + 1] = live[k]; k--; }
        live[k + 1] = v;
    }
    if (m > FIRE_MAX_TOR) m = FIRE_MAX_TOR;
    /* the order kept: members still live in their old places, newcomers
       after them in rank order; a different ideal order must hold 30 s */
    uint32_t kept[FIRE_MAX_TOR];
    int kn = 0;
    bool changed = false;
    for (int i = 0; i < src->order_n; i++) {
        bool in = false;
        for (int k = 0; k < m; k++) in |= live[k]->id == src->order[i];
        if (in) kept[kn++] = src->order[i];
        else changed = true;                           /* one left */
    }
    for (int k = 0; k < m && kn < FIRE_MAX_TOR; k++) {
        bool in = false;
        for (int i = 0; i < kn; i++) in |= kept[i] == live[k]->id;
        if (!in) { kept[kn++] = live[k]->id; changed = true; }   /* new */
    }
    bool ideal = true;
    for (int k = 0; k < m; k++) ideal &= kept[k] == live[k]->id;
    if (ideal) {
        src->differ_since = 0;
    } else if (!src->differ_since) {
        src->differ_since = t;
    } else if (t - src->differ_since >= FIRE_RERANK_US) {
        for (int k = 0; k < m; k++) kept[k] = live[k]->id;
        src->differ_since = 0;
        changed = true;
    }
    if (changed || !src->last.seq) src->order_t = t;
    memcpy(src->order, kept, sizeof(kept));
    src->order_n = kn;

    memset(out, 0, sizeof(*out));
    out->t = t;
    out->order_t = src->order_t;
    out->seq = (src->last.seq ? src->last.seq : src->seq0) + 1;
    out->n = (uint8_t)kn;
    out->fl = (stale ? FIRE_SF_STALE : 0) | (old_api ? FIRE_SF_OLDAPI : 0) |
              (names ? FIRE_SF_NAMES : 0);
    if (names_out) memset(names_out, 0, FIRE_MAX_TOR * FIRE_NAME_LEN);
    if (max_rate_bps < 1.0f) max_rate_bps = 1.0f;
    for (int i = 0; i < kn; i++) {
        const fire_row_t *r = NULL;
        for (int k = 0; k < m; k++) if (live[k]->id == kept[i]) r = live[k];
        if (!r) continue;
        const fire_tor_t *prev = NULL;
        for (int k = 0; k < src->last.n; k++)
            if (src->last.tor[k].id == r->id) prev = &src->last.tor[k];
        float vigor = r->done ? 0.0f : clampf(r->rate_bps / max_rate_bps, 0.16f, 1.0f);
        float heat = fire_heat((float)r->peers);
        uint8_t up = r->up_peers > 255 ? 255 : (uint8_t)r->up_peers;
        fire_tor_t back;
        if (!prev) {             /* came back: its width and phase resume */
            for (int k = 0; k < src->gone_n; k++) {
                if (src->gone[k].id != r->id) continue;
                memset(&back, 0, sizeof(back));
                back.id = r->id;
                back.frac = back.frac0 = src->gone[k].frac;
                back.vigor = back.vigor0 = fire_q16(vigor);
                back.heat = back.heat0 = fire_q16(heat);
                back.peak = src->gone[k].peak;
                back.phase = src->gone[k].phase;
                back.fl = FIRE_TF_DONE;            /* frozen while away */
                prev = &back;
                src->gone[k] = src->gone[--src->gone_n];
                break;
            }
        }
        fire_tor_next(prev, prev == &back ? t : src->last.t, t, r->id,
                      r->fraction, vigor, heat, up, r->done, &out->tor[i]);
        if (names_out && names) {
            memcpy(names_out[i], r->name, FIRE_NAME_LEN);
            names_out[i][FIRE_NAME_LEN - 1] = 0;
        }
    }
    /* those that left: kept a while, so a return resumes */
    for (int k = 0; k < src->last.n; k++) {
        const fire_tor_t *o = &src->last.tor[k];
        bool in = false;
        for (int i = 0; i < kn; i++) in |= out->tor[i].id == o->id;
        if (in) continue;
        fire_ts_t s;
        fire_tor_at(o, src->last.t, t, &s);
        if (src->gone_n == 32) {
            memmove(&src->gone[0], &src->gone[1], sizeof(src->gone[0]) * 31);
            src->gone_n = 31;
        }
        src->gone[src->gone_n].id = o->id;
        src->gone[src->gone_n].peak = fire_q16(s.peak);
        src->gone[src->gone_n].phase = s.phase;
        src->gone[src->gone_n].frac = fire_q16(s.frac);
        src->gone[src->gone_n].at = t;
        src->gone_n++;
    }
    src->last = *out;
    if (names_out) memcpy(src->last_names, names_out, sizeof(src->last_names));
}

/* ===================================================================== */
/* the demo: Naomi's scenarios (app.js SCENARIOS, sources.js
   SimulatedSource), every frame of hers simulated - with hashes for her
   Math.random - from each loop's start on the fleet clock               */

typedef struct {
    const char *key, *label, *name;
    float size_gb, duration, max_rate;          /* GB, s, MB/s */
    float r_lo, r_hi;                           /* rateBand, MB/s */
    float s_lo, s_hi, bias;                     /* seedBand, seedBias */
    float u_lo, u_hi;                           /* upBand */
    uint8_t band, sband, uband, arc, flameout;
} demo_t;
static const demo_t k_demo[FIRE_DEMO_N] = {   /* the fire's order: brightest first */
    { "healthy", "Healthy", "ubuntu-25.10-desktop-amd64.iso", 1.4f, 45, 5,
      0, 0, 0, 0, 0.3f, 0, 0, 0, 0, 0, 0, 0 },
    { "flash", "Flash crowd", "big-buck-bunny-4k-remaster.mkv", 4.2f, 60, 10,
      2, 9, 50, 180, 0.3f, 15, 45, 1, 1, 1, 0, 0 },
    { "big", "12 GB, seeding", "planet-earth-II-2016-2160p.mkv", 12, 150, 3,
      0.5f, 2.4f, 8, 20, 0.4f, 2, 10, 1, 1, 1, 0, 0 },
    { "epic", "Slow burn", "the-complete-archive-4k-remaster.mkv", 6, 3600, 4,
      0.03f, 3.5f, 1, 22, 0.5f, 0, 0, 1, 1, 0, 1, 0 },
    { "flashpan", "Flash in the Pan", "winter-cabin-timelapse-4k.mkv", 1.2f, 300, 5,
      0.04f, 4, 1, 14, 0.4f, 1, 3, 1, 1, 1, 0, 1 },
    { "dyinglight", "Dying of the Light", "the-long-dark-restoration-2025.mkv", 3.6f, 720, 5,
      0.04f, 4, 1, 14, 0.4f, 1, 3, 1, 1, 1, 0, 1 },
    { "rare", "Rare", "lost-pilot-1983-telecine.avi", 1.1f, 180, 1.2f,
      0.02f, 0.35f, 1, 3, 0.82f, 0, 0, 1, 1, 1, 0, 0 },
};

const char *fire_demo_key(int i) { return i >= 0 && i < FIRE_DEMO_N ? k_demo[i].key : NULL; }
const char *fire_demo_label(int i) { return i >= 0 && i < FIRE_DEMO_N ? k_demo[i].label : NULL; }
int fire_demo_find(const char *key)
{
    for (int i = 0; i < FIRE_DEMO_N; i++)
        if (key && !strcmp(key, k_demo[i].key)) return i;
    return -1;
}

static float flameout_shape(float x)            /* sources.js flameoutShape */
{
    const float ramp = 0.15f, cliff = 0.9f;
    if (x < ramp) {
        float u = x / ramp;
        return 0.08f + 0.92f * (u * u * (3.0f - 2.0f * u));
    }
    if (x < cliff) return 1.0f;
    float u = (x - cliff) / (1.0f - cliff);
    float v = 1.0f - u;
    return v * v * v * v;
}

static float curve(const demo_t *d, int64_t f)  /* her _curve: smoothstep */
{
    float x = (float)f / ((float)SLOT_HZ * d->duration);
    if (x > 1.0f) x = 1.0f;
    return x * x * (3.0f - 2.0f * x);
}

typedef struct {                 /* her SimulatedSource's state */
    float rate_ema, peers, up, last_frac;
} dsim_t;
typedef struct {                 /* what one of her polls returned */
    float frac, rate, peers, up;
    bool done;
} dout_t;

/* her frames to done (frac >= 0.999) and the loop: done + 3.5 s */
static int64_t demo_done_f(const demo_t *d)
{
    int64_t f = 0;
    while (curve(d, f) < 0.999f) f++;
    return f;
}

static float drand(uint32_t sc, int64_t loop, int64_t f, uint32_t k)
{
    return u01(h32((uint32_t)loop * 0x632BE5ABu ^ h32((uint32_t)f * 0x9E3779B1u ^
               h32(sc * 0x85EBCA77u + k))));
}

/* one of her polls, at the frame f of a loop (state carried in s) */
static void demo_poll(int sc, int64_t loop, int64_t f, dsim_t *s, dout_t *o)
{
    const demo_t *d = &k_demo[sc];
    float frac = curve(d, f);
    bool done = frac >= 0.999f;
    float fr1 = frac < 1.0f ? frac : 1.0f;
    float bell = fire_sinf(FPI * fr1);
    float momentum = 0.35f + 0.65f * bell;
    float shape = d->flameout ? flameout_shape(fr1) : d->arc ? bell : momentum;
    bool shaped = d->arc || d->flameout;
    if (d->band) {
        float target = (d->r_lo + (d->r_hi - d->r_lo) * shape) *
                       (1.0f + (drand(sc, loop, f, 1) * 0.5f - 0.25f)) * 1e6f;
        s->rate_ema = 0.92f * s->rate_ema + 0.08f * target;
    } else {                     /* her: from the fraction moved a frame */
        float dfrac = frac - s->last_frac;
        if (dfrac < 0.0f) dfrac = 0.0f;
        float base = dfrac * d->size_gb * 1e9f * (float)SLOT_HZ;
        float jitter = 1.0f + (drand(sc, loop, f, 1) * 0.6f - 0.25f);
        s->rate_ema = 0.75f * s->rate_ema + 0.25f * base * jitter;
    }
    s->last_frac = frac;
    if (d->sband) {
        float mean = shaped ? d->s_lo + (d->s_hi - d->s_lo) * shape
                            : d->s_lo + (d->s_hi - d->s_lo) * (1.0f - d->bias) * 0.5f;
        s->peers += 0.08f * (mean - s->peers) + (drand(sc, loop, f, 2) - 0.5f) * 1.5f;
        s->peers = clampf(s->peers, d->s_lo, d->s_hi);
    } else {
        float target = 3.0f + 34.0f * bell;
        s->peers += 0.12f * (target - s->peers) + (drand(sc, loop, f, 2) * 2.0f - 1.0f);
        s->peers = clampf(s->peers, 1.0f, 60.0f);
    }
    float up_t = d->uband ? (d->u_lo + d->u_hi) * 0.5f : (done ? 5.0f : 0.0f);
    float noise = up_t > 0.0f ? drand(sc, loop, f, 3) * 1.6f - 0.8f : 0.0f;
    s->up += 0.1f * (up_t - s->up) + noise;
    float up_hi = d->uband ? d->u_hi : 12.0f;
    s->up = clampf(s->up, 0.0f, up_hi);
    o->frac = fr1;
    o->done = done;
    o->rate = done ? 0.0f : s->rate_ema;
    float pr = (float)jsround(s->peers);
    o->peers = done ? 0.0f : (pr > 1.0f ? pr : 1.0f);
    o->up = s->up > 0.5f ? (float)jsround(s->up) : 0.0f;
}

/* each scenario's memo: where its simulation got to (a cache only - the
   same numbers whether it ran on from here or from the loop's start) */
typedef struct {
    int64_t loop, f;             /* the frame simulated last (-1: none) */
    dsim_t s;
    dout_t o;
    int64_t sec;                 /* the snapshot second made last */
    fire_tor_t rec;
} dmemo_t;
FIRE_BSS static dmemo_t s_dm[FIRE_DEMO_N];      /* PSRAM on a panel */
static bool s_dm_ok;
static int64_t s_dloop[FIRE_DEMO_N];             /* frames a loop */

static void dm_init(void)
{
    if (s_dm_ok) return;
    for (int i = 0; i < FIRE_DEMO_N; i++) {
        memset(&s_dm[i], 0, sizeof(s_dm[i]));
        s_dm[i].loop = -1;
        s_dm[i].f = -1;
        s_dm[i].sec = -1;
    }
    s_dm_ok = true;
}

static void demo_frame(int sc, int64_t loop, int64_t f, dout_t *o)
{
    dmemo_t *m = &s_dm[sc];
    if (m->loop != loop || m->f < 0 || m->f > f) {     /* from the start */
        m->loop = loop;
        m->f = -1;
        memset(&m->s, 0, sizeof(m->s));
        const demo_t *d = &k_demo[sc];
        m->s.peers = d->sband ? d->s_lo : 2.0f;        /* her reset() */
    }
    while (m->f < f) {
        m->f++;
        demo_poll(sc, loop, m->f, &m->s, &m->o);
    }
    *o = m->o;
}

/* the record for scenario sc at second sec (t = sec s): her poll at that
   frame, continuing the record of the second before when it is the same
   loop - each loop starts its fire afresh, as her page restarts */
static void demo_rec(int sc, int64_t sec, fire_tor_t *out)
{
    const demo_t *d = &k_demo[sc];
    dm_init();
    if (!s_dloop[sc]) s_dloop[sc] = demo_done_f(d) + (int64_t)(3.5f * SLOT_HZ);
    dmemo_t *m = &s_dm[sc];
    if (m->sec == sec) { *out = m->rec; return; }
    /* the loop and frame of each second from the loop's first second on */
    int64_t L = s_dloop[sc];
    int64_t f_now = slot_of(sec * 1000000);
    int64_t loop = f_now / L;
    int64_t sec0 = (loop * L * 1000000 + (SLOT_HZ * 1000000 - 1) / SLOT_HZ * 0) ;
    (void)sec0;
    /* the first whole second at or after the loop's start */
    int64_t start_us = slot_t(loop * L);
    int64_t first = (start_us + 999999) / 1000000;
    int64_t from = (m->sec >= first && m->sec < sec) ? m->sec + 1 : first;
    if (from == first) m->rec.id = 0;              /* afresh */
    for (int64_t k = from; k <= sec; k++) {
        dout_t o;
        demo_frame(sc, loop, slot_of(k * 1000000) - loop * L, &o);
        float max = d->max_rate * 1024.0f * 1024.0f;   /* furnace.js MAX_RATE */
        float vigor = o.done ? 0.0f : clampf(o.rate / max, 0.16f, 1.0f);
        fire_tor_t nx;
        fire_tor_next(k == first ? NULL : &m->rec, (k - 1) * 1000000,
                      k * 1000000, 9000u + (uint32_t)sc, o.frac, vigor,
                      fire_heat(o.peers), (uint8_t)(o.up > 255 ? 255 : o.up),
                      o.done, &nx);
        m->rec = nx;
        m->sec = k;
    }
    *out = m->rec;
}

void fire_demo_forget(void) { s_dm_ok = false; dm_init(); }

void fire_demo_snap(int which, bool all, int64_t t, fire_snap_t *out,
                    char names_out[FIRE_MAX_TOR][FIRE_NAME_LEN])
{
    if (t < 0) t = 0;
    int64_t sec = t / 1000000;
    memset(out, 0, sizeof(*out));
    out->t = sec * 1000000;
    out->order_t = 0;
    out->seq = (uint32_t)sec + 1;
    out->fl = FIRE_SF_DEMO | FIRE_SF_NAMES;
    if (names_out) memset(names_out, 0, FIRE_MAX_TOR * FIRE_NAME_LEN);
    int n = 0;
    for (int i = 0; i < FIRE_DEMO_N; i++) {
        if (!all && i != which) continue;
        demo_rec(i, sec, &out->tor[n]);
        if (names_out) {
            strncpy(names_out[n], k_demo[i].name, FIRE_NAME_LEN - 1);
            names_out[n][FIRE_NAME_LEN - 1] = 0;
        }
        n++;
    }
    out->n = (uint8_t)n;
}

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* whm_color.c - video's colour on the panels (0.76.0-rc3); whm_color.h. */
#include "whm_color.h"

#include <stdlib.h>

/* the tables in PSRAM (0.76.0-rc4; whm_jpeg.c says why); on a computer
   plain BSS */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define WHM_COLOR_PSRAM EXT_RAM_BSS_ATTR
#else
#define WHM_COLOR_PSRAM
#endif

#define LEVELS 127                       /* (1 << 7) - 1: 7 bit planes */

/* the driver's curve, as color_lut.h computes it (generate_cie1931_lut):
   lightness L = v / 255 x 100; Y = L / 902.3 up to L 8, else
   ((L + 16) / 116)^3; level = (int)(Y x 127 + 0.5) */
static double cie(int v)
{
    const double l = (v / 255.0) * 100.0;
    if (l <= 8.0) return l / 902.3;
    const double t = (l + 16.0) / 116.0;
    return t * t * t;
}

WHM_COLOR_PSRAM static uint8_t s_lvl[256];     /* the level of each input */
WHM_COLOR_PSRAM static uint8_t s_tab[16][256]; /* threshold -> input -> input */
static bool s_built;

static const uint8_t k_bayer[4][4] = {   /* thresholds (k + 0.5) / 16 */
    { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 },
};

/* the input value nearest v that shows level l (there is one: l is a
   level some input shows) */
static uint8_t input_for(int l, int v)
{
    int best = -1;
    for (int d = 0; d < 256 && best < 0; d++) {
        if (v - d >= 0 && s_lvl[v - d] == l) best = v - d;
        else if (v + d <= 255 && s_lvl[v + d] == l) best = v + d;
    }
    return (uint8_t)(best < 0 ? v : best);
}

static void build(void)
{
    for (int v = 0; v < 256; v++) {
        const int r = (int)(cie(v) * LEVELS + 0.5);
        s_lvl[v] = (uint8_t)(r < 0 ? 0 : r > LEVELS ? LEVELS : r);
    }
    for (int v = 0; v < 256; v++) {
        const double t = cie(v) * LEVELS;  /* the light asked for */
        int lo = -1, hi = -1;              /* the levels shown either side */
        for (int u = 0; u < 256; u++) {
            const int l = s_lvl[u];
            if (l <= t && (lo < 0 || l > lo)) lo = l;
            if (l >= t && (hi < 0 || l < hi)) hi = l;
        }
        if (lo < 0) lo = hi;
        if (hi < 0) hi = lo;
        const double frac = hi > lo ? (t - lo) / (double)(hi - lo) : 0.0;
        const uint8_t vlo = input_for(lo, v), vhi = input_for(hi, v);
        for (int k = 0; k < 16; k++)
            s_tab[k][v] = frac > (k + 0.5) / 16.0 ? vhi : vlo;
    }
    s_built = true;
}

const uint8_t *whm_color_levels(void)
{
    if (!s_built) build();
    return s_lvl;
}

void whm_color_dither64(uint8_t *rgb, int32_t x_phase)
{
    if (!s_built) build();
    for (int y = 0; y < 64; y++) {
        const uint8_t *row = k_bayer[y & 3];
        uint8_t *p = rgb + (size_t)y * 64 * 3;
        for (int x = 0; x < 64; x++, p += 3) {
            const uint8_t *t = s_tab[row[(x + x_phase) & 3]];
            p[0] = t[p[0]];
            p[1] = t[p[1]];
            p[2] = t[p[2]];
        }
    }
}

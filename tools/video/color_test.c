/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* color_test.c - main/whm_color.c on this computer (0.76.0-rc3).
 *
 * Built as C++ beside the panel driver's own gamma table
 * (components/esp-hub75/src/color/color_lut.h, at the panels' 7 bits and
 * CIE 1931 - the sdkconfig's), it checks:
 *   - whm_color's levels are the driver's table, input for input;
 *   - the dither only ever shows the two levels either side of the light
 *     asked for, and an input whose level is the light asked for to within
 *     1/32 of a level is left as it is;
 *   - over each 4 x 4 cell the light averages what the curve asks for: the
 *     worst error over the 256 inputs, against the plain table's;
 *   - the pattern continues across panels (x_phase), and the same frame
 *     dithers to the same bytes every time.
 * Exit 0: all pass. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONFIG_HUB75_BIT_DEPTH 7
#define CONFIG_HUB75_GAMMA_MODE 1
#include "color/color_lut.h"

extern "C" {
#include "whm_color.h"
}

static int fails;
static void check(bool ok, const char *what)
{
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

static double asked(int v)
{
    const double l = (v / 255.0) * 100.0;
    const double y = l <= 8.0 ? l / 902.3 : ((l + 16.0) / 116.0) * ((l + 16.0) / 116.0) *
                                            ((l + 16.0) / 116.0);
    return y * 127.0;
}

int main(void)
{
    char msg[200];
    const uint16_t *drv = hub75::get_lut();
    const uint8_t *lv = whm_color_levels();
    int diff = 0;
    for (int v = 0; v < 256; v++) diff += drv[v] != lv[v];
    snprintf(msg, sizeof(msg), "the levels are the driver's own CIE 1931 table at 7 bits "
             "(%d of 256 inputs differ)", diff);
    check(diff == 0, msg);

    static uint8_t px[64 * 64 * 3], again[64 * 64 * 3];
    double worst_plain = 0, worst = 0;
    bool only_two = true, kept = true, same = true;
    for (int v = 0; v < 256; v++) {
        const double t = asked(v);
        int lo = -1, hi = -1;                 /* the levels shown either side */
        for (int u = 0; u < 256; u++) {
            if (lv[u] <= t && (lo < 0 || lv[u] > lo)) lo = lv[u];
            if (lv[u] >= t && (hi < 0 || lv[u] < hi)) hi = lv[u];
        }
        if (lo < 0) lo = hi;
        if (hi < 0) hi = lo;
        for (int i = 0; i < 64 * 64 * 3; i++) px[i] = (uint8_t)v;
        whm_color_dither64(px, 0);
        double s = 0;
        for (int i = 0; i < 64 * 64; i++) {
            const int l = lv[px[3 * i]];
            if (l != lo && l != hi) only_two = false;
            s += l;
        }
        const double avg = s / 4096.0;
        if (fabs(avg - t) > worst) worst = fabs(avg - t);
        if (fabs(lv[v] - t) > worst_plain) worst_plain = fabs(lv[v] - t);
        if (fabs(lv[v] - t) < 1.0 / 32.0)
            for (int i = 0; i < 64 * 64 * 3; i++) kept &= px[i] == v;
        memcpy(again, px, sizeof(px));
        for (int i = 0; i < 64 * 64 * 3; i++) px[i] = (uint8_t)v;
        whm_color_dither64(px, 0);
        same &= !memcmp(again, px, sizeof(px));
    }
    check(only_two, "each pixel shows one of the two levels either side of the light asked for");
    check(kept, "an input already at its light (within 1/32 of a level) is left as it is");
    snprintf(msg, sizeof(msg), "over a 4 x 4 cell the light averages the curve's: the worst "
             "error over 256 inputs %.3f levels, the plain table's %.3f", worst, worst_plain);
    check(worst < 0.07 && worst_plain > 0.45, msg);
    check(same, "the same frame dithers to the same bytes");

    /* across panels: panel p's crop starts at strip column 64p, a multiple
       of the pattern's 4 - so its phase is the strip's; and the phase
       matters (a crop off the 4-column grid would shift the pattern) */
    static uint8_t a[64 * 64 * 3], b[64 * 64 * 3], c[64 * 64 * 3];
    srand(7);
    for (int i = 0; i < (int)sizeof(a); i++) a[i] = (uint8_t)(rand() % 60);
    memcpy(b, a, sizeof(a));
    memcpy(c, a, sizeof(a));
    whm_color_dither64(a, 0);
    whm_color_dither64(b, 128);
    whm_color_dither64(c, 1);
    check(!memcmp(a, b, sizeof(a)) && memcmp(a, c, sizeof(a)),
          "the pattern runs on across the strip's panels (64 columns each), and its phase "
          "is the strip's column");

    /* a dark blue-green: the example in whm_color.h */
    const double t20 = asked(20), t30 = asked(30), t45 = asked(45);
    snprintf(msg, sizeof(msg), "(20, 30, 45) asks for (%.2f, %.2f, %.2f), the table shows "
             "(%d, %d, %d)", t20, t30, t45, lv[20], lv[30], lv[45]);
    check(lv[20] == 1 && lv[30] == 2 && lv[45] == 3, msg);
    printf("COLOR: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails ? 1 : 0;
}

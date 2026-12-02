/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * spread_test.c - main/whm_spread.h on the host (0.76.0-rc15): the law for
 * every count of panels, and the mix sample by sample.
 *   cc -O2 -Wall -Wextra -Imain -o spread_test tools/audio/spread_test.c -lm
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "whm_spread.h"

static int fails;
static void check(int ok, const char *what)
{
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

/* the amplitude of f Hz in one slot of n interleaved frames at 44100 Hz */
static double amp(const int16_t *pcm, int n, int slot, double f)
{
    double w = 2 * cos(2 * M_PI * f / 44100.0), s1 = 0, s2 = 0;
    for (int i = 0; i < n; i++) {
        double s0 = pcm[2 * i + slot] + w * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return 2.0 * sqrt(fabs(s1 * s1 + s2 * s2 - w * s1 * s2)) / n;
}

int main(void)
{
    int32_t a, b;
    char msg[200];
    /* the law */
    int sum_ok = 1, ends_ok = 1, even_ok = 1, mid_ok = 1;
    for (unsigned n = 2; n <= 32; n++) {
        int32_t prev = 32769;
        for (unsigned i = 0; i < n; i++) {
            whm_spread_gains(true, i, n, &a, &b);
            if (a + b != 32768 || a < 0 || b < 0) sum_ok = 0;
            if (a >= prev) even_ok = 0;            /* the left's share falls panel by panel */
            if (i && abs((prev - a) - (int32_t)(32768 / (n - 1))) > 1) even_ok = 0;   /* by even steps */
            prev = a;
            if ((i == 0 && (a != 32768 || b != 0)) || (i == n - 1 && (a != 0 || b != 32768))) ends_ok = 0;
            if (n % 2 == 1 && i == n / 2 && (a != 16384 || b != 16384)) mid_ok = 0;
        }
    }
    check(sum_ok, "2..32 panels: the two gains are never negative and sum to 32768 (1.0) exactly");
    check(ends_ok, "...the left end is the left channel alone, the right end the right alone");
    check(even_ok, "...between them the left's share falls by even steps, panel by panel");
    check(mid_ok, "...an odd count's middle panel is half of each - the mix every panel plays when it is off");
    int off_ok = 1;
    for (unsigned n = 0; n <= 8; n++)
        for (unsigned i = 0; i <= 9; i++) {
            whm_spread_gains(false, i, n, &a, &b);
            if (a != 16384 || b != 16384) off_ok = 0;
        }
    whm_spread_gains(true, 0, 1, &a, &b);
    int one_ok = a == 16384 && b == 16384;
    whm_spread_gains(true, 0, 0, &a, &b);
    one_ok = one_ok && a == 16384 && b == 16384;
    whm_spread_gains(true, 3, 3, &a, &b);
    one_ok = one_ok && a == 16384 && b == 16384;
    whm_spread_gains(true, 200, 3, &a, &b);
    one_ok = one_ok && a == 16384 && b == 16384;
    check(off_ok, "off: half of each for any index and count");
    check(one_ok, "on with one panel, no panel, or an index past the count: half of each");
    whm_spread_gains(true, 1, 4, &a, &b);
    int32_t a2, b2;
    whm_spread_gains(true, 2, 4, &a2, &b2);
    snprintf(msg, sizeof(msg), "4 panels: 100, 67, 33, 0%% of the left (the second %d, the third %d of 32768)",
             (int)a, (int)a2);
    check(a == 21845 && b == 10923 && a2 == 10923 && b2 == 21845, msg);

    /* the mix: 440 Hz on the left, 880 Hz on the right, each at 8000 */
    enum { N = 44100 };
    static int16_t src[2 * N], out[2 * N];
    for (int i = 0; i < N; i++) {
        src[2 * i] = (int16_t)lrint(8000 * sin(2 * M_PI * 440 * i / 44100.0));
        src[2 * i + 1] = (int16_t)lrint(8000 * sin(2 * M_PI * 880 * i / 44100.0));
    }
    double want[3][2] = { { 8000, 0 }, { 4000, 4000 }, { 0, 8000 } };
    int tone_ok = 1, slots_ok = 1;
    char got[120] = "";
    for (unsigned p = 0; p < 3; p++) {
        memcpy(out, src, sizeof(src));
        whm_spread_gains(true, p, 3, &a, &b);
        whm_spread_mix(out, N, a, b);
        double l = amp(out, N, 0, 440), r = amp(out, N, 0, 880);
        if (fabs(l - want[p][0]) > 3 || fabs(r - want[p][1]) > 3) tone_ok = 0;
        for (int i = 0; i < N; i++)
            if (out[2 * i] != out[2 * i + 1]) slots_ok = 0;
        snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s%.0f/%.0f", p ? ", " : "", l, r);
    }
    snprintf(msg, sizeof(msg), "3 panels, 440 Hz left and 880 Hz right at 8000: left panel, middle, right panel "
             "play %s", got);
    check(tone_ok, msg);
    check(slots_ok, "...the mix is in both slots (the codec plays one of them: either is the mix)");
    memcpy(out, src, sizeof(src));
    whm_spread_gains(false, 0, 3, &a, &b);
    whm_spread_mix(out, N, a, b);
    snprintf(msg, sizeof(msg), "off: every panel plays both at half (%.0f/%.0f) - until rc15 the music went to "
             "the codec as two channels, of which it plays one", amp(out, N, 0, 440), amp(out, N, 0, 880));
    check(fabs(amp(out, N, 0, 440) - 4000) < 3 && fabs(amp(out, N, 0, 880) - 4000) < 3, msg);
    /* a one-channel track (the same in both): untouched by any gains */
    int mono_ok = 1;
    for (unsigned p = 0; p < 5 && mono_ok; p++) {
        for (int i = 0; i < N; i++) out[2 * i] = out[2 * i + 1] = src[2 * i];
        whm_spread_gains(true, p, 5, &a, &b);
        whm_spread_mix(out, N, a, b);
        for (int i = 0; i < N; i++)
            if (out[2 * i] != src[2 * i] || out[2 * i + 1] != src[2 * i]) { mono_ok = 0; break; }
    }
    check(mono_ok, "a one-channel track (the same in both slots) is bit for bit what it was, on every panel");
    /* the extremes: no overflow */
    int ext_ok = 1;
    static const int16_t ex[4][2] = { { 32767, 32767 }, { -32768, -32768 }, { 32767, -32768 }, { -32768, 32767 } };
    for (unsigned n = 1; n <= 9; n++)
        for (unsigned i = 0; i < n; i++)
            for (int k = 0; k < 4; k++) {
                int16_t s[2] = { ex[k][0], ex[k][1] };
                whm_spread_gains(true, i, n, &a, &b);
                whm_spread_mix(s, 1, a, b);
                long long exact = ((long long)a * ex[k][0] + (long long)b * ex[k][1] + 16384) >> 15;
                if (s[0] != exact || s[1] != exact || exact > 32767 || exact < -32768) ext_ok = 0;
            }
    check(ext_ok, "full-scale samples of either sign, alike or opposed: the mix is exact and inside 16 bits");
    printf("SPREAD TEST: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails ? 1 : 0;
}

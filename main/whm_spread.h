/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * whm_spread.h - THE STEREO ACROSS THE PANELS, a panel's own part of it
 * (0.76.0-rc15). Pure C, no ESP-IDF: the host test builds it as it is
 * (tools/audio/spread_test.c).
 *
 * Every panel has one speaker behind a one-channel codec (ES8311), which
 * plays ONE of the two slots it is sent. A panel's place in the strip, p in
 * -1..+1 - evenly spaced, by its strip index of the strips there are
 * ('wander <i> <n>') - plays
 *     out = (1 - p)/2 * L + (1 + p)/2 * R
 * the middle, (L+R)/2, and p times the side: the left end the left channel
 * alone, the right end the right alone, a panel in the middle both
 * (docs/MEDIA.md, "The stereo across the panels": the cast's sound has it
 * from the sender since rc14; the music the panels decode themselves has it
 * here). OFF, or one panel, or an index past the count: the middle - both
 * channels mixed, on every panel.
 *
 * The gains are Q15 and sum to 32768 exactly, so the mix of two 16-bit
 * samples is a 16-bit sample: nothing clips that did not clip in L or R.
 * The mix goes to BOTH slots: the speaker gets it whichever the codec reads.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline void whm_spread_gains(bool on, unsigned idx, unsigned n,
                                    int32_t *a_q15, int32_t *b_q15)
{
    if (!on || n < 2 || idx >= n) {
        *a_q15 = *b_q15 = 16384;
        return;
    }
    *b_q15 = (int32_t)((32768u * idx + (n - 1) / 2) / (n - 1));
    *a_q15 = 32768 - *b_q15;
}

/* frames of interleaved L, R -> the mix in both slots, in place */
static inline void whm_spread_mix(int16_t *pcm, int frames,
                                  int32_t a_q15, int32_t b_q15)
{
    for (int i = 0; i < frames; i++) {
        const int32_t m = (a_q15 * pcm[2 * i] + b_q15 * pcm[2 * i + 1] +
                           16384) >> 15;
        pcm[2 * i] = pcm[2 * i + 1] = (int16_t)m;
    }
}

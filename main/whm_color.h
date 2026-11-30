/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* whm_color - video's colour on the panels (0.76.0-rc3).
 *
 * The panels show 7 bits a channel through the driver's CIE 1931 curve
 * (esp-hub75, CONFIG_HUB75_BIT_DEPTH 7, CONFIG_HUB75_GAMMA_CIE1931): 256
 * input values onto the 123 light levels any of them reaches, and at the
 * dark end many onto one: 0-9 all off, 10-26 all level 1 (the light the
 * curve asks for runs from 0.55 to 1.46 levels across them). A dark scene
 * loses its gradients, and its hues where the channels round apart: a dark
 * blue-green (20, 30, 45) asks for (1.10, 1.74, 3.10) and shows (1, 2, 3).
 *
 * whm_color_dither64 gives each pixel of a 64 x 64 frame the input value
 * whose light level, over a 4 x 4 ordered (Bayer) pattern, averages the
 * light the curve asks for: the worst error over the 256 inputs goes from
 * 0.50 levels to 0.06 (tools/video/color_test.c). Spatial only: the same frame is the
 * same pixels on every line and every panel (no flicker, no drift). It
 * works on the RGB888 the panel then draws through the driver as before,
 * so a simulation that sees the RGB888 sees exactly this.
 * Pure C, a 4 KB table built once (in PSRAM on the panel, rc4). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the driver's level for each input value (0-127) - the curve this file
   assumes; the panel checks it against the driver's own table at boot */
const uint8_t *whm_color_levels(void);
/* a 64 x 64 RGB888 frame, in place; x_phase: the frame's first column on
   the strip (the pattern continues across panels) */
void whm_color_dither64(uint8_t *rgb, int32_t x_phase);

#ifdef __cplusplus
}
#endif

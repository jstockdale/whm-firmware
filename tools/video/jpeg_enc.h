/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* jpeg_enc - the live lane's JPEG encoder, as the /live page runs it
 * (0.76.0-rc3).
 *
 * Baseline, 4:4:4, the standard (Annex K) Huffman tables, the quality
 * scaling of libjpeg's jpeg_set_quality, its accurate integer forward DCT
 * (jfdctint.c), libjpeg-turbo's reciprocal quantization (jcdctmgr.c) and
 * its RGB->YCbCr arithmetic (jccolor.c), and libjpeg's markers in its
 * order: so a frame comes out the same bytes as libjpeg-turbo's (Pillow's
 * save(quality=q, subsampling=0)) - tools/video/jpeg_test.py checks it -
 * and the page's JavaScript port (main/live_page.html, jpegEnc) the same
 * bytes again - tools/video/browser_test.py checks that. Integers only.
 *
 * The video harness casts JPEG frames made here; jpeg_test.c's 'enc' mode
 * makes them for the tests. Pure C, no allocation. */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* rgb: w x h RGB888, rows top to bottom; quality 1..100. The JPEG's
   length, or 0 when it would not fit in cap bytes (or w/h is 0 or over
   65535) */
uint32_t jpeg_enc(const uint8_t *rgb, int w, int h, int quality, uint8_t *out,
                  uint32_t cap);

#ifdef __cplusplus
}
#endif

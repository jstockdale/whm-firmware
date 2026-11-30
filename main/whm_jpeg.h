/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* whm_jpeg - the live lane's JPEG frames (0.76.0-rc3).
 *
 * A baseline JPEG decoder of our own: Huffman, 8-bit, one scan, 1 or 3
 * components, 4:4:4, 4:2:2 or 4:2:0, restart markers. libjpeg's accurate
 * integer IDCT (islow) and its YCbCr->RGB arithmetic, so a 4:4:4 frame
 * decodes to the same bytes as libjpeg-turbo's (tools/video/jpeg_test.c
 * checks it), and to the same bytes on every panel and on this computer -
 * integers only. Subsampled chroma is replicated (libjpeg smooths it).
 *
 * The input is from the network: every read and write is bounded, any
 * malformed stream ends in an error (fuzzed under ASan + UBSan). Pure C,
 * no allocation; of ESP-IDF only the attribute that puts its 8 KB of
 * tables in PSRAM on the panel (rc4). One caller at a time (its state is
 * static): the UI task. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the headers only: SOI, a baseline (SOF0/SOF1) 8-bit frame of exactly
   w x h with 1 or 3 components and a sampling this decoder takes, tables
   it needs, one scan - what the ingest panel checks before it takes a
   frame. Reentrant (no state) */
bool whm_jpeg_check(const uint8_t *p, uint32_t len, uint16_t w, uint16_t h);

/* the frame's columns [x0, x0 + 64) and rows [0, 64) into dst (64 x 64
   RGB888); what lies outside the frame is black. 0 ok, < 0 an error (dst
   then holds what was decoded before it, the rest black) */
int whm_jpeg_crop(const uint8_t *p, uint32_t len, uint16_t w, uint16_t h,
                  int32_t x0, uint8_t *dst);

#ifdef __cplusplus
}
#endif

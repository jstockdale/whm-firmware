/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* display_hal.h - thin C API over the esp-hub75 C++ driver */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool     whm_display_init(uint8_t initial_brightness);
void     whm_display_clear(void);
void     whm_display_fill(uint8_t r, uint8_t g, uint8_t b);
void     whm_display_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                               uint8_t r, uint8_t g, uint8_t b);
void     whm_display_set_pixel(uint16_t x, uint16_t y,
                               uint8_t r, uint8_t g, uint8_t b);
/* buf: tightly packed RGB888, w*h*3 bytes */
void     whm_display_blit_rgb888(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                 const uint8_t *buf);
void     whm_display_flip(void);
void     whm_display_set_brightness(uint8_t b);
uint16_t whm_display_width(void);
uint16_t whm_display_height(void);
bool     whm_display_running(void);
/* (0.76.0-rc3) the driver's light level (0-127 at 7 bits) for each input
   value, from its own table; false when there is no driver to ask */
bool     whm_display_levels(uint8_t out[256]);

/* THE DIRECT WRITE (0.74.2-rc5): the driver's draw buffer, for a caller
   that sets many pixels a frame (the walker: ~2,000). Through the driver a
   pixel was four calls and a general loop - 2.1 us on the panel; here it
   is one table lookup per channel and one word per bit plane.
   whm_display_direct() points whm_direct_now at the buffer being drawn;
   whm_display_flip() clears .ok - the buffer is the panel's then - so ask
   again after every flip. False / .ok == 0: no direct path (a rotation, a
   layout or scan remap, more planes than WHM_DIRECT_PLANES, a host
   harness): use whm_display_set_pixel. The words it writes are the ones
   the driver's set_pixel writes (tools/hub75, gate HUB75 FAST PATHS). */
typedef struct {
    uint16_t *base;          /* row 0, plane 0 */
    uint32_t row_words;      /* row to row */
    uint16_t plane_words;    /* plane to plane */
    uint16_t rows;           /* y < rows: bits 0-2 of row y; else bits 3-5
                                of row y - rows */
    uint16_t w, h;
    uint8_t planes;
    uint8_t ok;
    const uint32_t *spread;  /* [256]: bit k of the corrected value at 4k */
} whm_direct_t;
extern whm_direct_t whm_direct_now;
bool     whm_display_direct(void);

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif
#if defined(CONFIG_HUB75_BIT_DEPTH) && CONFIG_HUB75_BIT_DEPTH <= 8
#define WHM_DIRECT_PLANES CONFIG_HUB75_BIT_DEPTH
#else
#define WHM_DIRECT_PLANES 0      /* no direct path in this build */
#endif

/* one pixel into the planes: (x, y) on the glass, checked by the caller;
   d->ok checked by the caller */
static inline void whm_direct_px(const whm_direct_t *d, int x, int y,
                                 uint8_t r, uint8_t g, uint8_t b)
{
#if WHM_DIRECT_PLANES
    const uint32_t *sp = d->spread;
    const uint32_t c = sp[r] | (sp[g] << 1) | (sp[b] << 2);
    const uint32_t pw = d->plane_words;   /* locals: the stores below */
    const int rows = (int)d->rows;        /* may not alias them        */
    if (y < rows) {
        uint16_t *p = d->base + (uint32_t)y * d->row_words + (uint32_t)x;
#pragma GCC unroll 8
        for (int k = 0; k < WHM_DIRECT_PLANES; k++)
            p[k * pw] = (uint16_t)((p[k * pw] & 0xFFF8u) |
                                   ((c >> (4 * k)) & 7u));
    } else {
        uint16_t *p = d->base + (uint32_t)(y - rows) * d->row_words +
                      (uint32_t)x;
#pragma GCC unroll 8
        for (int k = 0; k < WHM_DIRECT_PLANES; k++)
            p[k * pw] = (uint16_t)((p[k * pw] & 0xFFC7u) |
                                   (((c >> (4 * k)) & 7u) << 3));
    }
#else
    (void)d; (void)x; (void)y; (void)r; (void)g; (void)b;
#endif
}

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the panel's glass (main/display_hal.h on the host).
 *
 * As the HUB75 driver on the board (components/esp-hub75, GDMA, double
 * buffered): two buffers; the firmware draws into one while the other is
 * shown; whm_display_flip() swaps them - the buffer drawn next holds the
 * frame shown before the last, not a copy of the last (gdma_dma.cpp
 * flip_buffer). Colours are kept as the firmware gives them (RGB888,
 * before the driver's CIE table and brightness). No direct bit-plane path:
 * whm_display_direct() says no, and the walker draws through set_pixel, as
 * it does in every host harness (tools/hub75 proves the two paths draw the
 * same).
 *
 * The shown buffer is published at every flip to <dir>/glass.bin, mapped
 * shared, for the runner's snapshots and the viewer:
 *    0  "VFGLASS1"        24  u64 uptime us at the flip
 *    8  u32 seq (odd while  32  u64 TSF us at the flip (0: none)
 *       being written)    40  u8 brightness, u8 running
 *   12  u32 width         48  u64 the host's monotonic ns at the flip
 *   16  u32 height        64  width x height x RGB888, row-major
 *   20  u32 flips */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "display_hal.h"
#include "esp_log.h"
#include "vf.h"
#include "vf_sys.h"
#include "vf_net.h"

#define W 64
#define H 64
#define HDR 64

whm_direct_t whm_direct_now;

static uint8_t s_buf[2][W * H * 3];
static int s_draw;                    /* the buffer the firmware draws into */
static uint8_t *s_glass;
static bool s_running;
static uint8_t s_bright;

static void hdr_u32(size_t off, uint32_t v) { memcpy(s_glass + off, &v, 4); }
static void hdr_u64(size_t off, uint64_t v) { memcpy(s_glass + off, &v, 8); }

bool whm_display_init(uint8_t initial_brightness)
{
    if (s_running) return true;
    static char p[620];
    int fd = open(vf_path("glass.bin", p, sizeof(p)), O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, HDR + W * H * 3)) vf_fatal("glass.bin: cannot create");
    s_glass = mmap(NULL, HDR + W * H * 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s_glass == MAP_FAILED) vf_fatal("glass.bin: mmap");
    memset(s_glass, 0, HDR + W * H * 3);
    memcpy(s_glass, "VFGLASS1", 8);
    hdr_u32(12, W);
    hdr_u32(16, H);
    memset(s_buf, 0, sizeof(s_buf));
    s_draw = 1;
    s_bright = initial_brightness;
    s_glass[40] = s_bright;
    s_glass[41] = 1;
    /* the driver's two 28 KB row buffers and two 24 KB descriptor chains,
       internal DMA RAM (the bench log's GdmaDma lines) */
    vf_heap_reserve("hub75 dma", 2 * 28672 + 2 * 24576, 0);
    ESP_LOGI("HUB75", "Panel: %dx%d, Layout: 1x1, Virtual: %dx%d (the glass: %s)", W, H, W, H, p);
    ESP_LOGI("whm_disp", "HUB75 up: %ux%u, FM6126A init, 20MHz, double-buffered, depth=%d", W, H,
             CONFIG_HUB75_BIT_DEPTH);
    s_running = true;
    return true;
}

static inline uint8_t *px(int x, int y) { return &s_buf[s_draw][(y * W + x) * 3]; }

void whm_display_clear(void)
{
    if (s_running) memset(s_buf[s_draw], 0, sizeof(s_buf[0]));
}

void whm_display_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_running) return;
    int x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    for (int yy = y; yy < y1; yy++)
        for (int xx = x; xx < x1; xx++) {
            uint8_t *d = px(xx, yy);
            d[0] = r;
            d[1] = g;
            d[2] = b;
        }
}

void whm_display_fill(uint8_t r, uint8_t g, uint8_t b) { whm_display_fill_rect(0, 0, W, H, r, g, b); }

void whm_display_set_pixel(uint16_t x, uint16_t y, uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_running || x >= W || y >= H) return;
    uint8_t *d = px(x, y);
    d[0] = r;
    d[1] = g;
    d[2] = b;
}

void whm_display_blit_rgb888(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf)
{
    if (!s_running || !buf) return;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int xx = x + i, yy = y + j;
            if (xx >= W || yy >= H) continue;
            const uint8_t *s = buf + ((size_t)j * w + i) * 3;
            uint8_t *d = px(xx, yy);
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
        }
}

void whm_display_flip(void)
{
    whm_direct_now.ok = 0;
    if (!s_running) return;
    int shown = s_draw;
    s_draw ^= 1;
    uint32_t seq;
    memcpy(&seq, s_glass + 8, 4);
    __atomic_store_n((uint32_t *)(s_glass + 8), seq + 1, __ATOMIC_RELEASE);
    memcpy(s_glass + HDR, s_buf[shown], sizeof(s_buf[0]));
    uint32_t flips;
    memcpy(&flips, s_glass + 20, 4);
    hdr_u32(20, flips + 1);
    hdr_u64(24, (uint64_t)vf_uptime_us());
    hdr_u64(32, (uint64_t)vf_wifi_tsf_raw(WIFI_IF_STA));
    s_glass[40] = s_bright;
    hdr_u64(48, (uint64_t)vf_mono_ns());
    __atomic_store_n((uint32_t *)(s_glass + 8), seq + 2, __ATOMIC_RELEASE);
}

void whm_display_set_brightness(uint8_t b) { s_bright = b; }
uint16_t whm_display_width(void) { return W; }
uint16_t whm_display_height(void) { return H; }
bool whm_display_running(void) { return s_running; }
bool whm_display_direct(void)
{
    whm_direct_now.ok = 0;
    return false;
}

/* (0.76.0-rc3) no driver: the dither takes the table it assumes */
bool whm_display_levels(uint8_t out[256])
{
    (void)out;
    return false;
}

void vf_display_off(void)
{
    if (s_glass) s_glass[41] = 0;
}

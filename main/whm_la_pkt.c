/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * whm_la_pkt.c - the live sound's packet checks (0.76.0-rc4;
 * whm_live_audio.h). Pure C, no ESP-IDF: the video harness and the host
 * tests build this file as it is.
 *
 * Why not libopus's own opus_packet_parse: the ingest (httpd) and the sync
 * receive task check every packet before it is stored, and neither links
 * the decoder in the video harness; the check is small and is held to
 * libopus's verdict by tools/audio/opus_test.c (a million random packets,
 * every verdict and every length the same).
 */
#include "whm_live_audio.h"
#include <stddef.h>

/* RFC 6716 3.2.1: a frame length, one byte (< 252) or two; -1 if short */
static int frame_len(const uint8_t *d, int n, int *size)
{
    if (n < 1) { *size = -1; return -1; }
    if (d[0] < 252) { *size = d[0]; return 1; }
    if (n < 2) { *size = -1; return -1; }
    *size = 4 * d[1] + d[0];
    return 2;
}

int whm_la_pkt_samples(const uint8_t *d, int len)
{
    if (!d || len < 1) return -1;
    const uint8_t toc = d[0];
    int fs;                                /* one frame, samples at 48 kHz */
    if (toc & 0x80)                        /* CELT: 2.5, 5, 10, 20 ms */
        fs = (48000 << ((toc >> 3) & 3)) / 400;
    else if ((toc & 0x60) == 0x60)         /* hybrid: 10, 20 ms */
        fs = (toc & 0x08) ? 960 : 480;
    else {                                 /* SILK: 10, 20, 40, 60 ms */
        int a = (toc >> 3) & 3;
        fs = a == 3 ? 2880 : (48000 << a) / 100;
    }
    const uint8_t *p = d + 1;
    int n = len - 1, count, last, s, b;
    switch (toc & 3) {
    case 0:                                /* one frame */
        count = 1;
        last = n;
        break;
    case 1:                                /* two, the same length */
        if (n & 1) return -1;
        count = 2;
        last = n / 2;
        break;
    case 2:                                /* two, the first's length said */
        count = 2;
        b = frame_len(p, n, &s);
        n -= b;
        if (s < 0 || s > n) return -1;
        p += b;
        last = n - s;
        break;
    default: {                             /* 3: 1..48 frames, <= 120 ms */
        if (n < 1) return -1;
        uint8_t ch = *p++;
        n--;
        count = ch & 0x3F;
        if (count <= 0 || fs * count > 5760) return -1;
        if (ch & 0x40) {                   /* padding */
            int q;
            do {
                if (n <= 0) return -1;
                q = *p++;
                n--;
                n -= q == 255 ? 254 : q;
            } while (q == 255);
        }
        if (n < 0) return -1;
        if (ch & 0x80) {                   /* VBR: count-1 lengths said */
            last = n;
            for (int i = 0; i < count - 1; i++) {
                b = frame_len(p, n, &s);
                n -= b;
                if (s < 0 || s > n) return -1;
                p += b;
                last -= b + s;
            }
            if (last < 0) return -1;
        } else {                           /* CBR: equal shares */
            last = n / count;
            if (last * count != n) return -1;
        }
        break;
    }
    }
    if (last > 1275) return -1;            /* RFC 6716 R2 */
    return fs * count;
}

bool whm_la_bundle_ok(const uint8_t *b, int len, int npk)
{
    if (!b || len <= 0 || npk < 1 || npk > WHM_LA_POST_MAX) return false;
    int off = 0;
    for (int i = 0; i < npk; i++) {
        if (len - off < 2) return false;
        int pl = b[off] | b[off + 1] << 8;
        off += 2;
        if (pl < 1 || pl > WHM_LA_PKT_MAX || pl > len - off) return false;
        if (whm_la_pkt_samples(b + off, pl) != WHM_LA_PKT_SAMPLES)
            return false;
        off += pl;
    }
    return off == len;
}

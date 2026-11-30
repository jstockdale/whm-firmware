/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* jpeg_enc.c - the live lane's JPEG encoder (0.76.0-rc3); jpeg_enc.h.
 * Every step below is named for the libjpeg(-turbo) routine it does the
 * same arithmetic as; main/live_page.html's jpegEnc is this file in
 * JavaScript, line for line. */
#include "jpeg_enc.h"

#include <string.h>

/* ---- the tables: Annex K, natural order --------------------------- */
static const uint8_t k_zz[64] = {          /* jpeg_natural_order */
    0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
   12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
   58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};
static const uint16_t k_qlum[64] = {
   16, 11, 10, 16, 24, 40, 51, 61,  12, 12, 14, 19, 26, 58, 60, 55,
   14, 13, 16, 24, 40, 57, 69, 56,  14, 17, 22, 29, 51, 87, 80, 62,
   18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
   49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
};
static const uint16_t k_qchr[64] = {
   17, 18, 24, 47, 99, 99, 99, 99,  18, 21, 26, 66, 99, 99, 99, 99,
   24, 26, 56, 99, 99, 99, 99, 99,  47, 66, 99, 99, 99, 99, 99, 99,
   99, 99, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99,
   99, 99, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99,
};
/* std_huff_tables: bits[1..16], then the values */
static const uint8_t k_dc_lum_bits[17] = { 0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_lum_val[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t k_dc_chr_bits[17] = { 0, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_chr_val[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t k_ac_lum_bits[17] = { 0, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t k_ac_lum_val[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};
static const uint8_t k_ac_chr_bits[17] = { 0, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t k_ac_chr_val[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

typedef struct { uint16_t code[256]; uint8_t len[256]; } huff_t;

/* jchuff.c jpeg_make_c_derived_tbl: codes in order of length */
static void huff_make(huff_t *t, const uint8_t bits[17], const uint8_t *val)
{
    memset(t, 0, sizeof(*t));
    uint32_t code = 0;
    int k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l]; i++, k++) {
            t->code[val[k]] = (uint16_t)code;
            t->len[val[k]] = (uint8_t)l;
            code++;
        }
        code <<= 1;
    }
}

/* ---- the output ---------------------------------------------------- */
typedef struct {
    uint8_t *p;
    uint32_t n, cap;
    uint32_t acc;                  /* bits not yet out, left-aligned at 'nb' */
    int nb;
    int bad;
} bw_t;

static void put8(bw_t *b, int v)
{
    if (b->n >= b->cap) { b->bad = 1; return; }
    b->p[b->n++] = (uint8_t)v;
}
static void put16(bw_t *b, int v) { put8(b, v >> 8); put8(b, v & 0xFF); }
/* jchuff.c emit_bits: MSB first, 0xFF stuffed with 0x00 */
static void bits(bw_t *b, uint32_t code, int size)
{
    for (int i = size - 1; i >= 0; i--) {
        b->acc = (b->acc << 1) | ((code >> i) & 1u);
        if (++b->nb == 8) {
            put8(b, (int)b->acc);
            if ((b->acc & 0xFF) == 0xFF) put8(b, 0);
            b->acc = 0;
            b->nb = 0;
        }
    }
}

static void marker_dqt(bw_t *b, int id, const uint16_t q[64])
{
    put16(b, 0xFFDB);
    put16(b, 67);
    put8(b, id);
    for (int i = 0; i < 64; i++) put8(b, q[k_zz[i]]);
}
static void marker_dht(bw_t *b, int cls_id, const uint8_t bits_[17], const uint8_t *val)
{
    int n = 0;
    for (int l = 1; l <= 16; l++) n += bits_[l];
    put16(b, 0xFFC4);
    put16(b, 2 + 1 + 16 + n);
    put8(b, cls_id);
    for (int l = 1; l <= 16; l++) put8(b, bits_[l]);
    for (int i = 0; i < n; i++) put8(b, val[i]);
}

/* ---- jcparam.c jpeg_set_quality (force_baseline) ------------------- */
static void quant_tables(int quality, uint16_t ql[64], uint16_t qc[64])
{
    if (quality <= 0) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    for (int i = 0; i < 64; i++) {
        long t = ((long)k_qlum[i] * scale + 50L) / 100L;
        ql[i] = (uint16_t)(t <= 0 ? 1 : t > 255 ? 255 : t);
        t = ((long)k_qchr[i] * scale + 50L) / 100L;
        qc[i] = (uint16_t)(t <= 0 ? 1 : t > 255 ? 255 : t);
    }
}

/* ---- jcdctmgr.c compute_reciprocal (16-bit DCTELEM, the SIMD build's) */
typedef struct { uint16_t recip[64], corr[64]; uint8_t shift[64]; } qdiv_t;
static void reciprocals(const uint16_t q[64], qdiv_t *d)
{
    for (int i = 0; i < 64; i++) {
        uint32_t div = (uint32_t)q[i] << 3;   /* islow: the DCT's x8 */
        int b = 31 - __builtin_clz(div);      /* flss(div) - 1 */
        int r = 16 + b;
        uint32_t fq = (uint32_t)((1ull << r) / div), fr = (uint32_t)((1ull << r) % div);
        uint32_t c = div / 2;
        if (fr == 0) { fq >>= 1; r--; }
        else if (fr <= div / 2u) c++;
        else fq++;
        d->recip[i] = (uint16_t)fq;
        d->corr[i] = (uint16_t)c;
        d->shift[i] = (uint8_t)r;             /* the total: shift + 16 */
    }
}
/* jcdctmgr.c quantize */
static int quant1(int v, const qdiv_t *d, int i)
{
    if (v < 0) {
        uint32_t p = (uint32_t)(-v + d->corr[i]) * d->recip[i];
        return -(int)(int16_t)(p >> d->shift[i]);
    }
    uint32_t p = (uint32_t)(v + d->corr[i]) * d->recip[i];
    return (int)(int16_t)(p >> d->shift[i]);
}

/* ---- jfdctint.c jpeg_fdct_islow ------------------------------------ */
#define CONST_BITS 13
#define PASS1_BITS 2
#define DESCALE(x, n) (((x) + (1 << ((n) - 1))) >> (n))
static void fdct(int32_t *d)
{
    for (int pass = 0; pass < 2; pass++) {
        for (int c = 0; c < 8; c++) {
            int32_t *p = pass == 0 ? d + c * 8 : d + c;
            const int st = pass == 0 ? 1 : 8;
            int32_t t0 = p[0 * st] + p[7 * st], t7 = p[0 * st] - p[7 * st];
            int32_t t1 = p[1 * st] + p[6 * st], t6 = p[1 * st] - p[6 * st];
            int32_t t2 = p[2 * st] + p[5 * st], t5 = p[2 * st] - p[5 * st];
            int32_t t3 = p[3 * st] + p[4 * st], t4 = p[3 * st] - p[4 * st];
            int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
            int32_t z1 = (t12 + t13) * 4433;
            if (pass == 0) {
                p[0] = (t10 + t11) << PASS1_BITS;
                p[4 * st] = (t10 - t11) << PASS1_BITS;
                p[2 * st] = DESCALE(z1 + t13 * 6270, CONST_BITS - PASS1_BITS);
                p[6 * st] = DESCALE(z1 + t12 * -15137, CONST_BITS - PASS1_BITS);
            } else {
                p[0] = DESCALE(t10 + t11, PASS1_BITS);
                p[4 * st] = DESCALE(t10 - t11, PASS1_BITS);
                p[2 * st] = DESCALE(z1 + t13 * 6270, CONST_BITS + PASS1_BITS);
                p[6 * st] = DESCALE(z1 + t12 * -15137, CONST_BITS + PASS1_BITS);
            }
            z1 = t4 + t7;
            int32_t z2 = t5 + t6, z3 = t4 + t6, z4 = t5 + t7;
            int32_t z5 = (z3 + z4) * 9633;
            t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299;
            z1 *= -7373; z2 *= -20995; z3 *= -16069; z4 *= -3196;
            z3 += z5; z4 += z5;
            const int sh = pass == 0 ? CONST_BITS - PASS1_BITS : CONST_BITS + PASS1_BITS;
            p[7 * st] = DESCALE(t4 + z1 + z3, sh);
            p[5 * st] = DESCALE(t5 + z2 + z4, sh);
            p[3 * st] = DESCALE(t6 + z2 + z3, sh);
            p[1 * st] = DESCALE(t7 + z1 + z4, sh);
        }
    }
}

/* ---- jchuff.c encode_one_block ------------------------------------- */
static int nbits_of(int v)
{
    int n = 0;
    while (v) { n++; v >>= 1; }
    return n;
}
static void block_out(bw_t *b, const int *q, int *last_dc, const huff_t *dc,
                      const huff_t *ac)
{
    int t = q[0] - *last_dc, t2 = t;
    *last_dc = q[0];
    if (t < 0) { t = -t; t2--; }
    int nb = nbits_of(t);
    bits(b, dc->code[nb], dc->len[nb]);
    if (nb) bits(b, (uint32_t)t2 & ((1u << nb) - 1), nb);
    int r = 0;
    for (int k = 1; k < 64; k++) {
        t = q[k_zz[k]];
        if (!t) { r++; continue; }
        while (r > 15) { bits(b, ac->code[0xF0], ac->len[0xF0]); r -= 16; }
        t2 = t;
        if (t < 0) { t = -t; t2--; }
        nb = nbits_of(t);
        int s = (r << 4) + nb;
        bits(b, ac->code[s], ac->len[s]);
        bits(b, (uint32_t)t2 & ((1u << nb) - 1), nb);
        r = 0;
    }
    if (r > 0) bits(b, ac->code[0], ac->len[0]);
}

uint32_t jpeg_enc(const uint8_t *rgb, int w, int h, int quality, uint8_t *out,
                  uint32_t cap)
{
    if (!rgb || !out || w < 1 || h < 1 || w > 65535 || h > 65535) return 0;
    uint16_t ql[64], qc[64];
    quant_tables(quality, ql, qc);
    static qdiv_t dl, dc;
    reciprocals(ql, &dl);
    reciprocals(qc, &dc);
    static huff_t hdl, hdc, hal, hac;
    huff_make(&hdl, k_dc_lum_bits, k_dc_lum_val);
    huff_make(&hdc, k_dc_chr_bits, k_dc_chr_val);
    huff_make(&hal, k_ac_lum_bits, k_ac_lum_val);
    huff_make(&hac, k_ac_chr_bits, k_ac_chr_val);
    bw_t b = { out, 0, cap, 0, 0, 0 };
    /* jcmarker.c write_file_header / write_frame_header / write_scan_header */
    put16(&b, 0xFFD8);
    static const uint8_t jfif[18] = { 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
    for (int i = 0; i < 18; i++) put8(&b, jfif[i]);
    marker_dqt(&b, 0, ql);
    marker_dqt(&b, 1, qc);
    put16(&b, 0xFFC0);
    put16(&b, 17);
    put8(&b, 8);
    put16(&b, h);
    put16(&b, w);
    put8(&b, 3);
    for (int c = 0; c < 3; c++) { put8(&b, c + 1); put8(&b, 0x11); put8(&b, c ? 1 : 0); }
    marker_dht(&b, 0x00, k_dc_lum_bits, k_dc_lum_val);
    marker_dht(&b, 0x10, k_ac_lum_bits, k_ac_lum_val);
    marker_dht(&b, 0x01, k_dc_chr_bits, k_dc_chr_val);
    marker_dht(&b, 0x11, k_ac_chr_bits, k_ac_chr_val);
    put16(&b, 0xFFDA);
    put16(&b, 12);
    put8(&b, 3);
    put8(&b, 1); put8(&b, 0x00);
    put8(&b, 2); put8(&b, 0x11);
    put8(&b, 3); put8(&b, 0x11);
    put8(&b, 0); put8(&b, 63); put8(&b, 0);
    /* the scan: MCU = one 8 x 8 block of Y, Cb, Cr; the right and bottom
       edges replicate the last column and row (jcsample.c expand_right_edge,
       jcprepct.c expand_bottom_edge) */
    int last[3] = { 0, 0, 0 };
    for (int by = 0; by < h && !b.bad; by += 8) {
        for (int bx = 0; bx < w && !b.bad; bx += 8) {
            int32_t blk[3][64];
            for (int y = 0; y < 8; y++) {
                const int sy = by + y < h ? by + y : h - 1;
                for (int x = 0; x < 8; x++) {
                    const int sx = bx + x < w ? bx + x : w - 1;
                    const uint8_t *p = rgb + ((size_t)sy * w + sx) * 3;
                    const int32_t r = p[0], g = p[1], bl = p[2];
                    /* jccolor.c rgb_ycc_convert, SCALEBITS 16 */
                    int32_t Y = (19595 * r + 38470 * g + 7471 * bl + 32768) >> 16;
                    int32_t Cb = (-11059 * r - 21709 * g + 32768 * bl + (128 << 16) + 32767) >> 16;
                    int32_t Cr = (32768 * r - 27439 * g - 5329 * bl + (128 << 16) + 32767) >> 16;
                    blk[0][y * 8 + x] = Y - 128;      /* jcdctmgr.c convsamp */
                    blk[1][y * 8 + x] = Cb - 128;
                    blk[2][y * 8 + x] = Cr - 128;
                }
            }
            for (int c = 0; c < 3; c++) {
                fdct(blk[c]);
                int q[64];
                const qdiv_t *d = c ? &dc : &dl;
                for (int i = 0; i < 64; i++) q[i] = quant1(blk[c][i], d, i);
                block_out(&b, q, &last[c], c ? &hdc : &hdl, c ? &hac : &hal);
            }
        }
    }
    if (b.nb) bits(&b, 0x7F, 8 - b.nb);    /* jchuff.c flush_bits: 1s */
    put16(&b, 0xFFD9);
    return b.bad ? 0 : b.n;
}

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* whm_jpeg.c - the live lane's JPEG frames (0.76.0-rc3); whm_jpeg.h says
   what it takes. The IDCT and the colour conversion are libjpeg's
   (jidctint.c "islow", jdcolor.c), written again here from their
   published arithmetic; the parser is this file's own. */
#include "whm_jpeg.h"

#include <string.h>

/* THE TABLES IN PSRAM (0.76.0-rc4). rc3 kept them in internal RAM - 8 KB
   of BSS, with whm_color.c's 4 KB: the panels' free internal heap fell
   ~13 KB from rc2 (the members 47 -> 34 KB, One 37-41 -> 28 KB, the
   update logs), and an SSH handshake failed in wolfSSH's ECC step
   (WS_ECC_E, -1033: One's log; the cast test's ssh to Two was closed too).
   They are read through the cache like the frame itself, which is in
   PSRAM too. On a computer (the tests) plain BSS. */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define WHM_JPEG_PSRAM EXT_RAM_BSS_ATTR
#else
#define WHM_JPEG_PSRAM
#endif

/* ---- the stream's tables -------------------------------------------- */
typedef struct {
    uint8_t vals[256];
    int32_t maxcode[18];          /* -1: no code of that length */
    int32_t mincode[17];
    uint16_t valptr[17];
    uint16_t nvals;
    /* (as libjpeg's HUFF_LOOKAHEAD) the next 8 bits -> the code's length
       (0: longer than 8) and its value: most symbols in one look */
    uint8_t look_len[256], look_sym[256];
} huff_t;

typedef struct {
    uint8_t id, h, v, tq, td, ta;
} comp_t;

typedef struct {
    int w, h, nc, hmax, vmax, ri;
    comp_t c[3];
    int order[3];                 /* the scan's components, in its order */
    uint8_t has_q, has_dc, has_ac;
    uint32_t scan;                /* the entropy-coded data's offset */
} hdr_t;

typedef struct {
    uint16_t q[4][64];            /* natural order */
    huff_t dc[4], ac[4];
} tab_t;

static const uint8_t k_zz[64] = {   /* zigzag index -> natural position */
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* a DHT table's counts and values: valid (libjpeg's rule: within each
   length the next code still fits - no all-ones code), built when t */
static bool huff_build(const uint8_t *bits16, const uint8_t *vals, int nv,
                       huff_t *t)
{
    int32_t code = 0;
    int k = 0, last = 0;
    for (int l = 1; l <= 16; l++)
        if (bits16[l - 1]) last = l;
    if (!last) return false;
    for (int l = 1; l <= 16; l++) {
        int n = bits16[l - 1];
        if (t) {
            t->valptr[l] = (uint16_t)k;
            t->mincode[l] = code;
            t->maxcode[l] = n ? code + n - 1 : -1;
        }
        code += n;
        k += n;
        if (l <= last && code >= (1 << l)) return false;
        code <<= 1;
    }
    if (k != nv) return false;
    if (t) {
        memcpy(t->vals, vals, (size_t)nv);
        t->maxcode[17] = 0x7FFFFFFF;
        t->nvals = (uint16_t)nv;
        /* the lookahead: every 8-bit pattern that starts with a code of
           1..8 bits (each fits its length: checked above) */
        memset(t->look_len, 0, sizeof(t->look_len));
        code = 0;
        k = 0;
        for (int l = 1; l <= 8; l++) {
            for (int i = 0; i < bits16[l - 1]; i++, k++, code++) {
                const int base = code << (8 - l);
                for (int j = 0; j < (1 << (8 - l)); j++) {
                    t->look_len[base + j] = (uint8_t)l;
                    t->look_sym[base + j] = vals[k];
                }
            }
            code <<= 1;
        }
    }
    return true;
}

/* the headers up to the scan; tables into t when t (else only checked) */
static int parse(const uint8_t *p, uint32_t len, uint16_t w, uint16_t h,
                 hdr_t *d, tab_t *t)
{
    memset(d, 0, sizeof(*d));
    if (!p || len < 4 || p[0] != 0xFF || p[1] != 0xD8) return -1;
    uint32_t i = 2;
    bool sof = false;
    for (;;) {
        if (i >= len || p[i] != 0xFF) return -2;
        while (i < len && p[i] == 0xFF) i++;            /* fill bytes */
        if (i >= len) return -2;
        uint8_t m = p[i++];
        if (m == 0xD9 || m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7))
            return -3;                                 /* not before a scan */
        if (len - i < 2) return -4;
        uint32_t L = ((uint32_t)p[i] << 8) | p[i + 1];
        if (L < 2 || L > len - i) return -4;
        const uint8_t *s = p + i + 2;
        uint32_t n = L - 2;
        if (m == 0xDB) {                               /* DQT */
            while (n) {
                if (n < 65) return -5;
                uint8_t pq = s[0] >> 4, tq = s[0] & 15;
                if (pq != 0 || tq > 3) return -5;      /* 8-bit tables only */
                for (int k = 0; k < 64; k++) {
                    if (!s[1 + k]) return -5;
                    if (t) t->q[tq][k_zz[k]] = s[1 + k];
                }
                d->has_q |= (uint8_t)(1u << tq);
                s += 65;
                n -= 65;
            }
        } else if (m == 0xC4) {                        /* DHT */
            while (n) {
                if (n < 17) return -6;
                uint8_t tc = s[0] >> 4, th = s[0] & 15;
                if (tc > 1 || th > 3) return -6;
                int nv = 0;
                for (int k = 0; k < 16; k++) nv += s[1 + k];
                if (nv > 256 || n < 17u + (uint32_t)nv) return -6;
                if (tc == 0) {                         /* DC: categories <= 11 */
                    for (int k = 0; k < nv; k++)
                        if (s[17 + k] > 11) return -6;
                }
                huff_t *ht = t ? (tc ? &t->ac[th] : &t->dc[th]) : NULL;
                if (!huff_build(s + 1, s + 17, nv, ht)) return -6;
                if (tc) d->has_ac |= (uint8_t)(1u << th);
                else d->has_dc |= (uint8_t)(1u << th);
                s += 17 + nv;
                n -= 17u + (uint32_t)nv;
            }
        } else if (m == 0xC0 || m == 0xC1) {           /* SOF, baseline */
            if (sof || n < 6) return -7;
            if (s[0] != 8) return -7;                  /* 8-bit samples */
            int fh = (s[1] << 8) | s[2], fw = (s[3] << 8) | s[4], nf = s[5];
            if (fw != w || fh != h || !w || !h) return -7;
            if ((nf != 1 && nf != 3) || n != 6u + 3u * (uint32_t)nf) return -7;
            d->w = fw;
            d->h = fh;
            d->nc = nf;
            for (int k = 0; k < nf; k++) {
                comp_t *c = &d->c[k];
                c->id = s[6 + 3 * k];
                c->h = s[7 + 3 * k] >> 4;
                c->v = s[7 + 3 * k] & 15;
                c->tq = s[8 + 3 * k];
                if (c->tq > 3) return -7;
                for (int j = 0; j < k; j++)
                    if (d->c[j].id == c->id) return -7;
            }
            if (nf == 1) {
                d->c[0].h = d->c[0].v = 1;             /* one block an MCU */
            } else {
                comp_t *y = &d->c[0];
                bool ok = ((y->h == 1 && y->v == 1) || (y->h == 2 && y->v == 1) ||
                           (y->h == 2 && y->v == 2)) &&
                          d->c[1].h == 1 && d->c[1].v == 1 &&
                          d->c[2].h == 1 && d->c[2].v == 1;
                if (!ok) return -7;                    /* 4:4:4, 4:2:2, 4:2:0 */
            }
            d->hmax = d->c[0].h;
            d->vmax = d->c[0].v;
            sof = true;
        } else if ((m >= 0xC2 && m <= 0xCF) && m != 0xC4 && m != 0xC8 &&
                   m != 0xCC) {
            return -8;                                 /* progressive, ... */
        } else if (m == 0xDD) {                        /* DRI */
            if (n != 2) return -9;
            d->ri = (s[0] << 8) | s[1];
        } else if (m == 0xDA) {                        /* SOS */
            if (!sof || n < 1) return -10;
            int ns = s[0];
            if (ns != d->nc || n != 1u + 2u * (uint32_t)ns + 3u) return -10;
            uint8_t used = 0;
            for (int k = 0; k < ns; k++) {
                int ci = -1;
                for (int j = 0; j < d->nc; j++)
                    if (d->c[j].id == s[1 + 2 * k]) ci = j;
                if (ci < 0 || (used & (1u << ci))) return -10;
                used |= (uint8_t)(1u << ci);
                d->c[ci].td = s[2 + 2 * k] >> 4;
                d->c[ci].ta = s[2 + 2 * k] & 15;
                if (d->c[ci].td > 3 || d->c[ci].ta > 3) return -10;
                d->order[k] = ci;
            }
            const uint8_t *e = s + 1 + 2 * ns;
            if (e[0] != 0 || e[1] != 63 || e[2] != 0) return -10;   /* one scan */
            for (int j = 0; j < d->nc; j++) {
                const comp_t *c = &d->c[j];
                if (!(d->has_q & (1u << c->tq)) || !(d->has_dc & (1u << c->td)) ||
                    !(d->has_ac & (1u << c->ta)))
                    return -11;                        /* a table missing */
            }
            d->scan = i + L;
            return d->scan < len ? 0 : -12;
        }
        /* APPn, COM, others: skipped */
        i += L;
    }
}

bool whm_jpeg_check(const uint8_t *p, uint32_t len, uint16_t w, uint16_t h)
{
    hdr_t d;
    return parse(p, len, w, h, &d, NULL) == 0;
}

/* ---- the entropy-coded data ----------------------------------------- */
typedef struct {
    const uint8_t *p, *e;
    uint32_t acc;                 /* MSB first */
    int n;                        /* bits in acc */
    int pad;                      /* zero bits supplied past the data */
    bool marker;                  /* stopped at a marker */
} br_t;

static void br_fill(br_t *b)
{
    while (b->n <= 24) {
        uint32_t c = 0;
        if (!b->marker && b->p < b->e) {
            c = *b->p;
            if (c == 0xFF) {
                if (b->e - b->p >= 2 && b->p[1] == 0x00) {
                    b->p += 2;                         /* a stuffed FF */
                } else {
                    b->marker = true;                  /* left for restart */
                    c = 0;
                    b->pad += 8;
                }
            } else {
                b->p++;
            }
        } else {
            b->pad += 8;
        }
        b->acc |= c << (24 - b->n);
        b->n += 8;
    }
}

static uint32_t br_get(br_t *b, int k)              /* k 1..16 */
{
    br_fill(b);
    uint32_t v = b->acc >> (32 - k);
    b->acc <<= k;
    b->n -= k;
    return v;
}

/* the next symbol: a code of up to 8 bits in one look (its length from
   the lookahead), a longer one bit by bit from the 9th (libjpeg's
   jpeg_huff_decode) - a canonical table's codes of 1..8 bits are exactly
   the lookahead's, so both find the same code */
static int huff_dec(br_t *b, const huff_t *t)
{
    br_fill(b);                                        /* >= 25 bits */
    const uint32_t pk = b->acc >> 24;
    int l = t->look_len[pk];
    if (l) {
        b->acc <<= l;
        b->n -= l;
        return t->look_sym[pk];
    }
    int32_t code = (int32_t)pk;
    b->acc <<= 8;
    b->n -= 8;
    for (l = 9; l <= 16; l++) {
        code = (code << 1) | (int32_t)(b->acc >> 31);
        b->acc <<= 1;
        b->n--;
        if (t->maxcode[l] >= 0 && code <= t->maxcode[l]) {
            int32_t ix = t->valptr[l] + code - t->mincode[l];
            if (ix < 0 || ix >= t->nvals) return -1;
            return t->vals[ix];
        }
    }
    return -1;                                         /* no such code */
}

static int32_t extend(uint32_t v, int s)
{
    return v < (1u << (s - 1)) ? (int32_t)v - (1 << s) + 1 : (int32_t)v;
}

/* one 8x8 block's coefficients, dequantised, natural order - into co
   when co (a block the crop shows), else only read past */
static int block(br_t *b, const huff_t *dc, const huff_t *ac, const uint16_t *q,
                 int32_t *pred, int32_t *co)
{
    if (co) memset(co, 0, 64 * sizeof(*co));
    int s = huff_dec(b, dc);
    if (s < 0 || s > 11) return -20;
    int32_t diff = s ? extend(br_get(b, s), s) : 0;
    *pred += diff;
    if (*pred > 2047 * 8 || *pred < -2048 * 8) return -21;   /* runaway DC */
    if (co) co[0] = *pred * q[0];       /* |pred| <= 16376, q <= 255 */
    for (int k = 1; k < 64;) {
        int rs = huff_dec(b, ac);
        if (rs < 0) return -22;
        int r = rs >> 4;
        s = rs & 15;
        if (!s) {
            if (r != 15) break;                        /* EOB */
            k += 16;                                   /* ZRL */
            continue;
        }
        if (s > 10) return -23;
        k += r;
        if (k > 63) return -24;
        const uint32_t v = br_get(b, s);
        if (co) {
            const int pos = k_zz[k];
            co[pos] = extend(v, s) * q[pos];           /* <= 1023 x 255 */
        }
        k++;
    }
    return b->pad > 64 ? -25 : 0;                      /* far past the data */
}

/* ---- libjpeg's accurate integer IDCT (jidctint.c, "islow") ------------ */
#define CONST_BITS 13
#define PASS1_BITS 2
#define FIX_0_298631336 2446
#define FIX_0_390180644 3196
#define FIX_0_541196100 4433
#define FIX_0_765366865 6270
#define FIX_0_899976223 7373
#define FIX_1_175875602 9633
#define FIX_1_501321110 12299
#define FIX_1_847759065 15137
#define FIX_1_961570560 16069
#define FIX_2_053119869 16819
#define FIX_2_562915447 20995
#define FIX_3_072711026 25172
/* 32 bits, as libjpeg computes it (JLONG; a valid stream - one an encoder
   wrote from 8-bit samples - stays inside them), but in unsigned
   arithmetic: a hostile stream's coefficients wrap instead of overflowing
   (no undefined behaviour - the fuzzer runs under UBSan), and give garbage
   pixels, clamped. A valid stream's result is the signed one, bit for bit
   (tools/video/jpeg_test.py: libjpeg-turbo's bytes). 0.76.0-rc3 computed
   in 64 bits at first: the same pixels, twice the multiplies on the
   panel's 32-bit core. */
typedef uint32_t u32;
#define DESCALE(x, n) ((int32_t)((u32)(x) + (1u << ((n) - 1))) >> (n))

static uint8_t clamp8(int32_t v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

static void idct(const int32_t *in, uint8_t *out, int stride)
{
    int32_t ws[64];
    for (int c = 0; c < 8; c++) {                      /* columns */
        const int32_t *i = in + c;
        int32_t *o = ws + c;
        u32 z1, z2, z3, z4, z5, t0, t1, t2, t3, t10, t11, t12, t13;
        z2 = (u32)i[16]; z3 = (u32)i[48];
        z1 = (z2 + z3) * FIX_0_541196100;
        t2 = z1 + z3 * (u32)-FIX_1_847759065;
        t3 = z1 + z2 * FIX_0_765366865;
        z2 = (u32)i[0]; z3 = (u32)i[32];
        t0 = (z2 + z3) << CONST_BITS;
        t1 = (z2 - z3) << CONST_BITS;
        t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
        t0 = (u32)i[56]; t1 = (u32)i[40]; t2 = (u32)i[24]; t3 = (u32)i[8];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2; z4 = t1 + t3;
        z5 = (z3 + z4) * FIX_1_175875602;
        t0 *= FIX_0_298631336; t1 *= FIX_2_053119869;
        t2 *= FIX_3_072711026; t3 *= FIX_1_501321110;
        z1 *= (u32)-FIX_0_899976223; z2 *= (u32)-FIX_2_562915447;
        z3 *= (u32)-FIX_1_961570560; z4 *= (u32)-FIX_0_390180644;
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
        o[0] = DESCALE(t10 + t3, CONST_BITS - PASS1_BITS);
        o[56] = DESCALE(t10 - t3, CONST_BITS - PASS1_BITS);
        o[8] = DESCALE(t11 + t2, CONST_BITS - PASS1_BITS);
        o[48] = DESCALE(t11 - t2, CONST_BITS - PASS1_BITS);
        o[16] = DESCALE(t12 + t1, CONST_BITS - PASS1_BITS);
        o[40] = DESCALE(t12 - t1, CONST_BITS - PASS1_BITS);
        o[24] = DESCALE(t13 + t0, CONST_BITS - PASS1_BITS);
        o[32] = DESCALE(t13 - t0, CONST_BITS - PASS1_BITS);
    }
    for (int r = 0; r < 8; r++) {                      /* rows */
        const int32_t *i = ws + 8 * r;
        uint8_t *o = out + r * stride;
        u32 z1, z2, z3, z4, z5, t0, t1, t2, t3, t10, t11, t12, t13;
        z2 = (u32)i[2]; z3 = (u32)i[6];
        z1 = (z2 + z3) * FIX_0_541196100;
        t2 = z1 + z3 * (u32)-FIX_1_847759065;
        t3 = z1 + z2 * FIX_0_765366865;
        t0 = ((u32)i[0] + (u32)i[4]) << CONST_BITS;
        t1 = ((u32)i[0] - (u32)i[4]) << CONST_BITS;
        t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
        t0 = (u32)i[7]; t1 = (u32)i[5]; t2 = (u32)i[3]; t3 = (u32)i[1];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2; z4 = t1 + t3;
        z5 = (z3 + z4) * FIX_1_175875602;
        t0 *= FIX_0_298631336; t1 *= FIX_2_053119869;
        t2 *= FIX_3_072711026; t3 *= FIX_1_501321110;
        z1 *= (u32)-FIX_0_899976223; z2 *= (u32)-FIX_2_562915447;
        z3 *= (u32)-FIX_1_961570560; z4 *= (u32)-FIX_0_390180644;
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
        const int sh = CONST_BITS + PASS1_BITS + 3;
        o[0] = clamp8(DESCALE(t10 + t3, sh) + 128);
        o[7] = clamp8(DESCALE(t10 - t3, sh) + 128);
        o[1] = clamp8(DESCALE(t11 + t2, sh) + 128);
        o[6] = clamp8(DESCALE(t11 - t2, sh) + 128);
        o[2] = clamp8(DESCALE(t12 + t1, sh) + 128);
        o[5] = clamp8(DESCALE(t12 - t1, sh) + 128);
        o[3] = clamp8(DESCALE(t13 + t0, sh) + 128);
        o[4] = clamp8(DESCALE(t13 - t0, sh) + 128);
    }
}

/* ---- libjpeg's YCbCr -> RGB (jdcolor.c, 16 fraction bits) ----------- */
#define SCALEBITS 16
#define ONE_HALF ((int32_t)1 << (SCALEBITS - 1))
#define FIX_1_40200 91881
#define FIX_1_77200 116130
#define FIX_0_71414 46802
#define FIX_0_34414 22554

static void ycc(int y, int cb, int cr, uint8_t *o)
{
    int32_t x = cr - 128, z = cb - 128;
    int32_t r = (FIX_1_40200 * x + ONE_HALF) >> SCALEBITS;
    int32_t b = (FIX_1_77200 * z + ONE_HALF) >> SCALEBITS;
    int32_t g = ((-FIX_0_34414) * z + ONE_HALF + (-FIX_0_71414) * x) >> SCALEBITS;
    o[0] = clamp8(y + r);
    o[1] = clamp8(y + g);
    o[2] = clamp8(y + b);
}

/* ---- the decode ------------------------------------------------------ */
WHM_JPEG_PSRAM static tab_t s_t;  /* the UI task's (whm_jpeg.h); PSRAM */

int whm_jpeg_crop(const uint8_t *p, uint32_t len, uint16_t w, uint16_t h,
                  int32_t x0, uint8_t *dst)
{
    memset(dst, 0, 64 * 64 * 3);
    hdr_t d;
    int rc = parse(p, len, w, h, &d, &s_t);
    if (rc) return rc;
    const int mw = 8 * d.hmax, mh = 8 * d.vmax;
    const int mcux = (d.w + mw - 1) / mw, mcuy = (d.h + mh - 1) / mh;
    br_t b = { p + d.scan, p + len, 0, 0, 0, false };
    int32_t pred[3] = { 0, 0, 0 };
    int32_t co[64];
    uint8_t pl[3][16 * 16];                            /* the MCU's planes */
    int left = d.ri;
    for (int my = 0; my < mcuy; my++) {
        for (int mx = 0; mx < mcux; mx++) {
            if (d.ri) {
                if (!left) {                           /* a restart marker */
                    /* the reader may not have reached it: what lies
                       between is the interval's padding (a byte at most,
                       read ahead or not) - a few bytes allowed, no more */
                    b.acc = 0;
                    b.n = 0;
                    b.marker = false;
                    b.pad = 0;
                    int skip = 0;
                    while (b.e - b.p >= 2 && !(b.p[0] == 0xFF && (b.p[1] & 0xF8) == 0xD0)) {
                        if (++skip > 4) return -30;
                        b.p += (b.p[0] == 0xFF && b.p[1] == 0x00) ? 2 : 1;
                    }
                    if (b.e - b.p < 2) return -30;
                    b.p += 2;
                    pred[0] = pred[1] = pred[2] = 0;
                    left = d.ri;
                }
                left--;
            }
            const int px0 = mx * mw, py0 = my * mh;
            const bool show = px0 < x0 + 64 && px0 + mw > x0 && py0 < 64;
            for (int k = 0; k < d.nc; k++) {
                const int ci = d.order[k];
                const comp_t *c = &d.c[ci];
                for (int v = 0; v < c->v; v++) {
                    for (int u = 0; u < c->h; u++) {
                        rc = block(&b, &s_t.dc[c->td], &s_t.ac[c->ta], s_t.q[c->tq],
                                   &pred[ci], show ? co : NULL);
                        if (rc) return rc;
                        if (show) idct(co, pl[ci] + v * 8 * 16 + u * 8, 16);
                    }
                }
            }
            if (!show) continue;
            for (int yy = 0; yy < mh; yy++) {
                const int y = py0 + yy;
                if (y >= d.h || y >= 64) break;
                for (int xx = 0; xx < mw; xx++) {
                    const int x = px0 + xx;
                    if (x >= d.w) break;
                    if (x < x0 || x >= x0 + 64) continue;
                    uint8_t *o = dst + ((size_t)y * 64 + (size_t)(x - x0)) * 3;
                    const int yv = pl[0][yy * 16 + xx];
                    if (d.nc == 1) {
                        o[0] = o[1] = o[2] = (uint8_t)yv;
                    } else {
                        const int cix = (yy / d.vmax) * 16 + xx / d.hmax;
                        ycc(yv, pl[1][cix], pl[2][cix], o);
                    }
                }
            }
        }
    }
    return 0;
}

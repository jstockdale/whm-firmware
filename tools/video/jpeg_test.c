/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* jpeg_test.c - main/whm_jpeg.c on this computer (0.76.0-rc3).
 *
 *   jpeg_test cmp <frame.jpg> <expected.rgb> <w> <h>
 *       every 64-column window the panels crop (x0 = 0, 64, ...; and two
 *       off the grid) against libjpeg-turbo's decode of the same file
 *       (expected.rgb: w*h*3, from Pillow): prints "max <d> mean <m>"
 *   jpeg_test fuzz <seed> <iterations> <file.jpg>...
 *       the files mutated (bytes and bits flipped, runs cut out, doubled,
 *       spliced, lengths changed, cut short), each in a buffer exactly its
 *       length, decoded at random windows and checked: built under ASan
 *       and UBSan this is the door's fuzzer
 *   jpeg_test enc <in.rgb> <w> <h> <quality> <out.jpg>
 *       tools/video/jpeg_enc.c, the page's encoder in C: the frame a
 *       quality-q cast sends
 * Exit 0 ok; 1 a check failed; 2 usage. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "whm_jpeg.h"
#include "jpeg_enc.h"

static uint8_t *slurp(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)*n ? (size_t)*n : 1);
    if (b && fread(b, 1, (size_t)*n, f) != (size_t)*n) { free(b); b = NULL; }
    fclose(f);
    return b;
}

static int cmp(int argc, char **argv)
{
    if (argc < 6) return 2;
    long nj, nr;
    uint8_t *j = slurp(argv[2], &nj), *r = slurp(argv[3], &nr);
    int w = atoi(argv[4]), h = atoi(argv[5]);
    if (!j || !r || nr != (long)w * h * 3) { printf("bad input\n"); return 1; }
    if (!whm_jpeg_check(j, (uint32_t)nj, (uint16_t)w, (uint16_t)h)) {
        printf("check refused it\n");
        return 1;
    }
    if (whm_jpeg_check(j, (uint32_t)nj, (uint16_t)(w + 1), (uint16_t)h)) {
        printf("check took the wrong width\n");
        return 1;
    }
    static uint8_t dst[64 * 64 * 3];
    int maxd = 0;
    double sum = 0;
    long cnt = 0;
    int xs[64], nx = 0;
    for (int x0 = 0; x0 < w; x0 += 64) xs[nx++] = x0;
    xs[nx++] = 13;                                     /* off the grid */
    xs[nx++] = w - 7;
    for (int k = 0; k < nx; k++) {
        int x0 = xs[k];
        int rc = whm_jpeg_crop(j, (uint32_t)nj, (uint16_t)w, (uint16_t)h, x0, dst);
        if (rc) { printf("decode failed: %d (x0 %d)\n", rc, x0); return 1; }
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 64; x++) {
                for (int c = 0; c < 3; c++) {
                    int got = dst[(y * 64 + x) * 3 + c];
                    int gx = x0 + x;
                    int want = (y < h && gx >= 0 && gx < w) ? r[((long)y * w + gx) * 3 + c] : 0;
                    int d = abs(got - want);
                    if (d > maxd) maxd = d;
                    sum += d;
                    cnt++;
                }
            }
        }
    }
    printf("max %d mean %.4f\n", maxd, sum / (double)cnt);
    free(j);
    free(r);
    return 0;
}

static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void)
{
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return (uint32_t)(rs >> 16);
}

static int fuzz(int argc, char **argv)
{
    if (argc < 5) return 2;
    rs ^= strtoull(argv[2], NULL, 10) * 0x9E3779B97F4A7C15ull;
    long iters = atol(argv[3]);
    int nf = argc - 4;
    uint8_t *src[64];
    long sn[64];
    for (int i = 0; i < nf && i < 64; i++) {
        src[i] = slurp(argv[4 + i], &sn[i]);
        if (!src[i]) { printf("cannot read %s\n", argv[4 + i]); return 1; }
    }
    if (nf > 64) nf = 64;
    static uint8_t dst[64 * 64 * 3];
    long ok = 0, bad = 0;
    for (long it = 0; it < iters; it++) {
        int f = (int)(rnd() % (uint32_t)nf);
        long n = sn[f];
        uint8_t *b = malloc((size_t)n * 2 + 64);
        memcpy(b, src[f], (size_t)n);
        int muts = 1 + (int)(rnd() % 6);
        for (int m = 0; m < muts && n > 4; m++) {
            long at = (long)(rnd() % (uint32_t)n);
            switch (rnd() % 8) {
            case 0: b[at] = (uint8_t)rnd(); break;                     /* a byte */
            case 1: b[at] ^= (uint8_t)(1u << (rnd() % 8)); break;      /* a bit */
            case 2: {                                                  /* cut out */
                long k = 1 + (long)(rnd() % 64);
                if (at + k > n) k = n - at;
                memmove(b + at, b + at + k, (size_t)(n - at - k));
                n -= k;
                break;
            }
            case 3: {                                                  /* doubled */
                long k = 1 + (long)(rnd() % 64);
                if (at + k > n) k = n - at;
                if (n + k > sn[f] * 2 + 64) break;
                memmove(b + at + k, b + at, (size_t)(n - at));
                n += k;
                break;
            }
            case 4: n = at + 1; break;                                 /* cut short */
            case 5: b[at] = 0xFF; break;                               /* a marker */
            case 6: if (at + 1 < n) { b[at] = 0xFF; b[at + 1] = (uint8_t)(0xC0 + rnd() % 64); } break;
            case 7: {                                                  /* a length */
                if (at + 1 < n) { b[at] = (uint8_t)rnd(); b[at + 1] = (uint8_t)rnd(); }
                break;
            }
            }
        }
        uint8_t *x = malloc((size_t)n ? (size_t)n : 1);              /* exactly n */
        memcpy(x, b, (size_t)n);
        uint16_t w = (uint16_t)(rnd() % 4 ? 192 : 1 + rnd() % 520);
        uint16_t h = (uint16_t)(rnd() % 4 ? 64 : 1 + rnd() % 70);
        if (rnd() % 2) {                                               /* its own size */
            for (long i = 2; i + 8 < n; i++)
                if (x[i] == 0xFF && (x[i + 1] == 0xC0 || x[i + 1] == 0xC1)) {
                    h = (uint16_t)((x[i + 5] << 8) | x[i + 6]);
                    w = (uint16_t)((x[i + 7] << 8) | x[i + 8]);
                    break;
                }
        }
        (void)whm_jpeg_check(x, (uint32_t)n, w, h);
        int32_t x0 = (int32_t)(rnd() % 600) - 40;
        int rc = whm_jpeg_crop(x, (uint32_t)n, w, h, x0, dst);
        if (rc) bad++; else ok++;
        free(x);
        free(b);
    }
    for (int i = 0; i < nf; i++) free(src[i]);
    printf("fuzz: %ld inputs - %ld decoded, %ld refused; problems 0\n", iters, ok, bad);
    return 0;
}

static int enc(int argc, char **argv)
{
    if (argc < 7) return 2;
    long n;
    uint8_t *rgb = slurp(argv[2], &n);
    int w = atoi(argv[3]), h = atoi(argv[4]), q = atoi(argv[5]);
    if (!rgb || w < 1 || h < 1 || n != (long)w * h * 3) {
        printf("enc: %s is not %d x %d RGB\n", argv[2], w, h);
        free(rgb);
        return 1;
    }
    uint32_t cap = (uint32_t)w * h * 8 + 4096;
    uint8_t *out = malloc(cap);
    uint32_t len = out ? jpeg_enc(rgb, w, h, q, out, cap) : 0;
    FILE *f = len ? fopen(argv[6], "wb") : NULL;
    int ok = f && fwrite(out, 1, len, f) == len;
    if (f) fclose(f);
    free(rgb);
    free(out);
    if (!ok) { printf("enc: failed\n"); return 1; }
    printf("enc: %u B\n", (unsigned)len);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "cmp")) return cmp(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "fuzz")) return fuzz(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "enc")) return enc(argc, argv);
    fprintf(stderr, "usage: jpeg_test cmp <jpg> <rgb> <w> <h> | fuzz <seed> <n> <jpg>... | "
            "enc <rgb> <w> <h> <q> <out.jpg>\n");
    return 2;
}

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * opus_test.c - the live sound's decoder and packet checks on a computer
 * (0.76.0-rc4; run_opus_test.sh builds it from the firmware's own sources:
 * components/opus as the panel compiles it - fixed point, pseudo-stack,
 * hardening - and main/whm_la_pkt.c).
 *
 *   opus_test frame <n>          the framing check against libopus's own
 *                                parser, n random packets: every verdict and
 *                                every length the same
 *   opus_test decode <f.ogg> <ref.s16> <name>
 *                                an Ogg Opus stream (ffmpeg's libopus): every
 *                                packet through the door and the decoder, the
 *                                PCM against ffmpeg's decode of the same
 *                                stream (SNR), the pseudo-stack's high water,
 *                                the decode time; then again with packets
 *                                lost (concealment)
 *   opus_test raw <in> <out.s16> packets as the sound's bundles carry them
 *                                (u16 little-endian length, packet; any number)
 *                                decoded as a panel decodes them - the first
 *                                pre-skip samples dropped - to 48 kHz stereo
 *                                s16 (tools/video/browser_test.py: what the
 *                                page sent, heard)
 *   opus_test fuzz <n>           n packets the door passes, of random bytes:
 *                                the decoder never fails or overruns (run it
 *                                under AddressSanitizer)
 * Exit 0 = pass, 1 = a check failed, 2 = bad input.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "opus.h"
#include "whm_live_audio.h"

int opus_packet_parse(const unsigned char *data, opus_int32 len,
                      unsigned char *out_toc, const unsigned char *frames[48],
                      opus_int16 size[48], int *payload_offset);

static int g_fail;
#define CHECK(c, ...) do { printf((c) ? "  ok    " : "  FAIL  "); printf(__VA_ARGS__); \
                           printf("\n"); if (!(c)) g_fail = 1; } while (0)

/* ---- the pseudo-stack, supplied here to measure it (custom_support.h) */
#define SCRATCH_GUARD 0xA5
static uint8_t *g_scr;
static size_t g_scr_n;
void *whm_opus_scratch(size_t size)
{
    g_scr = malloc(size);
    memset(g_scr, SCRATCH_GUARD, size);
    g_scr_n = size;
    return g_scr;
}
static size_t scratch_high(void)          /* bytes ever written, from 0 */
{
    if (!g_scr) return 0;
    size_t i = g_scr_n;
    while (i > 0 && g_scr[i - 1] == SCRATCH_GUARD) i--;
    return i;
}

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 11);
}

/* ---- 1. the framing check against libopus ---------------------------- */
static int mk_packet(uint8_t *p)          /* random, but often well-formed */
{
    int len = 1 + (int)(rnd() % (rnd() % 4 ? 64 : 1600));
    for (int i = 0; i < len; i++) p[i] = (uint8_t)rnd();
    int code = p[0] & 3;
    if (code == 3 && len > 1 && rnd() % 2) {     /* a plausible count byte */
        p[1] = (uint8_t)((p[1] & 0xC0) | (1 + rnd() % 6));
        if (rnd() % 3 == 0) p[1] &= 0xBF;        /* no padding */
    }
    if (code == 2 && len > 1 && rnd() % 2) p[1] = (uint8_t)(rnd() % len);
    if (code == 1 && rnd() % 2) len |= 1;        /* odd: two equal halves */
    return len;
}
static int ref_samples(const uint8_t *p, int len)
{
    const unsigned char *fr[48];
    opus_int16 sz[48];
    unsigned char toc;
    int nf = opus_packet_parse(p, len, &toc, fr, sz, NULL);
    if (nf < 0) return -1;
    return nf * opus_packet_get_samples_per_frame(p, 48000);
}
static int t_frame(long n)
{
    static uint8_t p[1700];
    long agree = 0, valid = 0, is960 = 0, bad = 0;
    for (long i = 0; i < n; i++) {
        int len = mk_packet(p);
        int a = whm_la_pkt_samples(p, len), b = ref_samples(p, len);
        if (a == b) agree++;
        else if (bad++ < 5) {
            printf("    disagree: len %d toc %02x b1 %02x: ours %d, libopus %d\n", len, p[0],
                   len > 1 ? p[1] : 0, a, b);
        }
        valid += b >= 0;
        is960 += b == 960;
    }
    CHECK(agree == n, "framing: %ld of %ld random packets judged as libopus judges them "
          "(%ld valid, %ld of 20 ms)", agree, n, valid, is960);
    /* bundles: a well-formed one, then every one-byte change of it */
    uint8_t bd[3 * (2 + 400)];
    int off = 0;
    for (int k = 0; k < 3; k++) {
        int pl = 300 + k;
        bd[off] = (uint8_t)pl; bd[off + 1] = (uint8_t)(pl >> 8);
        bd[off + 2] = 0xFC;                        /* CELT FB 20 ms stereo, one frame */
        for (int i = 1; i < pl; i++) bd[off + 2 + i] = (uint8_t)rnd();
        off += 2 + pl;
    }
    CHECK(whm_la_bundle_ok(bd, off, 3), "a bundle of three 20 ms packets passes");
    CHECK(!whm_la_bundle_ok(bd, off, 2) && !whm_la_bundle_ok(bd, off, 4) &&
          !whm_la_bundle_ok(bd, off - 1, 3) && !whm_la_bundle_ok(bd, 0, 3) &&
          !whm_la_bundle_ok(bd, off, 0) && !whm_la_bundle_ok(bd, off, 11),
          "...and fails with the wrong count, a byte short, empty, n 0 or 11");
    uint8_t b2[sizeof(bd)];
    memcpy(b2, bd, (size_t)off);
    b2[2] = (uint8_t)(31 << 3);                    /* config 31, mono: still 20 ms */
    CHECK(whm_la_bundle_ok(b2, off, 3), "...a mono packet of 20 ms passes too");
    b2[2] = (uint8_t)((30 << 3) | 4);              /* config 30: 10 ms */
    CHECK(!whm_la_bundle_ok(b2, off, 3), "...a packet of 10 ms does not (the lane's are 20 ms)");
    memcpy(b2, bd, (size_t)off);
    b2[0] = 0xFF; b2[1] = 0x04;                    /* a length of 1279 */
    CHECK(!whm_la_bundle_ok(b2, off, 3), "...a length over 1275 does not");
    return 0;
}

/* ---- 2. a real stream ------------------------------------------------- */
typedef struct { uint8_t **p; int *n; int count, cap; int preskip; } pkts_t;
static int ogg_read(const char *fn, pkts_t *o)
{
    FILE *f = fopen(fn, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)sz);
    if (fread(d, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);
    memset(o, 0, sizeof(*o));
    uint8_t *cur = malloc(70000);
    int cn = 0, idx = 0;
    long pos = 0;
    while (pos + 27 <= sz) {
        if (memcmp(d + pos, "OggS", 4)) { free(d); free(cur); return -1; }
        int ns = d[pos + 26];
        const uint8_t *seg = d + pos + 27, *body = seg + ns;
        long b = 0;
        for (int i = 0; i < ns; i++) {
            memcpy(cur + cn, body + b, seg[i]);
            cn += seg[i];
            b += seg[i];
            if (seg[i] < 255) {                    /* a packet ends */
                if (idx == 0) {                    /* OpusHead */
                    if (cn < 19 || memcmp(cur, "OpusHead", 8)) { free(d); free(cur); return -1; }
                    o->preskip = cur[10] | cur[11] << 8;
                } else if (idx > 1) {              /* not OpusTags */
                    if (o->count == o->cap) {
                        o->cap = o->cap ? o->cap * 2 : 256;
                        o->p = realloc(o->p, sizeof(*o->p) * (size_t)o->cap);
                        o->n = realloc(o->n, sizeof(*o->n) * (size_t)o->cap);
                    }
                    o->p[o->count] = malloc((size_t)cn);
                    memcpy(o->p[o->count], cur, (size_t)cn);
                    o->n[o->count++] = cn;
                }
                idx++;
                cn = 0;
            }
        }
        pos += 27 + ns + b;
    }
    free(d);
    free(cur);
    return 0;
}
static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}
static int t_decode(const char *ogg, const char *ref, const char *name)
{
    pkts_t P;
    if (ogg_read(ogg, &P) || !P.count) { printf("  cannot read %s\n", ogg); return 2; }
    FILE *rf = fopen(ref, "rb");
    if (!rf) return 2;
    fseek(rf, 0, SEEK_END);
    long rn = ftell(rf) / 4;                       /* stereo s16 frames */
    fseek(rf, 0, SEEK_SET);
    int16_t *R = malloc((size_t)rn * 4);
    if (fread(R, 4, (size_t)rn, rf) != (size_t)rn) return 2;
    fclose(rf);
    int door = 0;
    for (int i = 0; i < P.count; i++)
        door += whm_la_pkt_samples(P.p[i], P.n[i]) == WHM_LA_PKT_SAMPLES &&
                P.n[i] <= WHM_LA_PKT_MAX;
    CHECK(door == P.count, "%s: %d of %d packets pass the door (20 ms, <= 1275 B)", name,
          door, P.count);
    int e;
    OpusDecoder *dec = opus_decoder_create(48000, 2, &e);
    if (e != OPUS_OK) return 2;
    long tot = (long)P.count * 960;
    int16_t *O = malloc((size_t)tot * 4);
    double t0 = now_us(), worst = 0;
    int bad = 0;
    for (int i = 0; i < P.count; i++) {
        double a = now_us();
        int n = opus_decode(dec, P.p[i], P.n[i], O + (long)i * 1920, 960, 0);
        double dt = now_us() - a;
        if (dt > worst) worst = dt;
        bad += n != 960;
    }
    double per = (now_us() - t0) / P.count;
    /* ffmpeg dropped the pre-skip; so do we, for the comparison */
    long m = tot - P.preskip < rn ? tot - P.preskip : rn;
    double se = 0, ss = 0, maxd = 0;
    for (long i = 0; i < m * 2; i++) {
        double x = R[i], y = O[P.preskip * 2 + i], d = x - y;
        se += d * d;
        ss += x * x;
        if (fabs(d) > maxd) maxd = fabs(d);
    }
    double snr = se > 0 ? 10 * log10(ss / se) : 200;
    CHECK(!bad, "%s: every packet decodes to 960 samples (%d did not)", name, bad);
    CHECK(snr >= 60.0 && m > rn - 2000,
          "%s: the panel's decode against ffmpeg's libopus: SNR %.1f dB (needs 60), the largest "
          "difference %.0f of 32768, %ld of %ld frames compared", name, snr, maxd, m, rn);
    size_t hw = scratch_high();
    CHECK(hw > 0 && hw < 32768, "%s: the pseudo-stack's high water %zu B of its %zu", name, hw,
          g_scr_n);
    printf("        decode on this computer: %.0f us a packet (worst %.0f)\n", per, worst);
    /* concealment: every 7th packet lost, and a run of 10 */
    opus_decoder_ctl(dec, OPUS_RESET_STATE);
    int pbad = 0;
    for (int i = 0; i < P.count; i++) {
        bool lost = i % 7 == 3 || (i >= 100 && i < 110);
        int n = lost ? opus_decode(dec, NULL, 0, O, 960, 0)
                     : opus_decode(dec, P.p[i], P.n[i], O, 960, 0);
        pbad += n != 960;
    }
    CHECK(!pbad, "%s: with every 7th packet and a run of 10 lost, the concealment gives 960 "
          "samples each time (%d did not); high water %zu B", name, pbad, scratch_high());
    opus_decoder_destroy(dec);
    return 0;
}

/* ---- 3. fuzz: what the door passes, the decoder survives ------------- */
static int t_fuzz(long n)
{
    int e;
    OpusDecoder *dec = opus_decoder_create(48000, 2, &e);
    static uint8_t p[1400];
    static int16_t O[5760 * 2];
    long passed = 0, err = 0;
    for (long i = 0; i < n; i++) {
        int len = 2 + (int)(rnd() % 600);
        for (int k = 0; k < len; k++) p[k] = (uint8_t)rnd();
        if (whm_la_pkt_samples(p, len) != 960) {   /* steer to the door: a 20 ms
                                                      config (CELT, hybrid, SILK
                                                      WB/NB), one frame */
            static const uint8_t cfg[4] = { 31, 15, 9, 1 };
            p[0] = (uint8_t)(cfg[rnd() % 4] << 3 | (p[0] & 4));
        }
        if (whm_la_pkt_samples(p, len) != 960) continue;
        passed++;
        int r = opus_decode(dec, p, len, O, 960, 0);
        if (r != 960) err++;
        if (rnd() % 50 == 0 && opus_decode(dec, NULL, 0, O, 960, 0) != 960) err++;
    }
    CHECK(passed > n / 2, "fuzz: %ld random packets through the door and the decoder (%ld "
          "decoder errors, each concealed on the panel); high water %zu B", passed, err,
          scratch_high());
    opus_decoder_destroy(dec);
    return 0;
}

static int t_raw(const char *in, const char *out, int skip)
{
    FILE *f = fopen(in, "rb"), *o = fopen(out, "wb");
    if (!f || !o) return 2;
    int e;
    OpusDecoder *dec = opus_decoder_create(48000, 2, &e);
    static uint8_t p[1300];
    static int16_t pcm[960 * 2];
    long n = 0, bad = 0, drop = skip;
    for (;;) {
        uint8_t h[2];
        if (fread(h, 1, 2, f) != 2) break;
        int len = h[0] | h[1] << 8;
        if (len < 1 || len > 1275 || fread(p, 1, (size_t)len, f) != (size_t)len) { bad++; break; }
        if (whm_la_pkt_samples(p, len) != 960) bad++;
        int r = opus_decode(dec, p, len, pcm, 960, 0);
        if (r != 960) { bad++; continue; }
        int k = drop > 960 ? 960 : (int)drop;
        drop -= k;
        fwrite(pcm + 2 * k, 4, (size_t)(960 - k), o);
        n++;
    }
    fclose(f);
    fclose(o);
    opus_decoder_destroy(dec);
    printf("raw: %ld packets decoded, %ld bad\n", n, bad);
    return bad ? 1 : 0;
}

/* ---- (0.76.0-rc8) one channel, as MODE L now decodes (LA_DEC_CH 1) ---
   The same stream decoded in stereo and asked for one channel: libopus's
   mix (CELT: in the frequency domain, one inverse MDCT) against the mean
   of its own two channels - the transforms are linear, so they differ by
   rounding only - and the time each takes on this computer (the panel's
   own figure is 'media sound's decode) */
static int t_mono(const char *ogg, const char *name)
{
    pkts_t P;
    if (ogg_read(ogg, &P) || !P.count) { printf("  cannot read %s\n", ogg); return 2; }
    long tot = (long)P.count * 960;
    int16_t *S = malloc((size_t)tot * 4), *M = malloc((size_t)tot * 2);
    double ts = 1e30, tm = 1e30;
    for (int run = 0; run < 3; run++) {          /* the best of three, each */
        int e;
        OpusDecoder *d2 = opus_decoder_create(48000, 2, &e);
        OpusDecoder *d1 = opus_decoder_create(48000, 1, &e);
        double a = now_us();
        for (int i = 0; i < P.count; i++)
            opus_decode(d2, P.p[i], P.n[i], S + (long)i * 1920, 960, 0);
        double b = now_us();
        for (int i = 0; i < P.count; i++)
            opus_decode(d1, P.p[i], P.n[i], M + (long)i * 960, 960, 0);
        double c = now_us();
        if (b - a < ts) ts = b - a;
        if (c - b < tm) tm = c - b;
        opus_decoder_destroy(d2);
        opus_decoder_destroy(d1);
    }
    double se = 0, ss = 0, ld = 0;
    for (long i = 0; i < tot; i++) {
        double mix = (S[2 * i] + S[2 * i + 1]) / 2.0, d = M[i] - mix;
        se += d * d;
        ss += mix * mix;
        ld += fabs((double)S[2 * i] - S[2 * i + 1]);
    }
    double snr = se > 0 ? 10 * log10(ss / se) : 200;
    CHECK(ld / tot > 100, "%s: the stream's two channels differ (mean |L-R| %.0f)", name, ld / tot);
    /* fixed point: the decoder halves each channel's bands before the one
       transform (HALF32), the reference averages two rounded outputs -
       ~48-73 dB apart on these streams; 40 dB is 1% of the signal */
    CHECK(snr >= 40.0, "%s: one channel decoded is the mean of the two, to %.1f dB (needs 40)",
          name, snr);
    CHECK(tm < ts, "%s: one channel takes %.0f%% of the stereo decode's time here (%.1f vs %.1f "
          "us a packet; the panel's own: 'media sound')", name, 100.0 * tm / ts,
          tm / P.count, ts / P.count);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "raw")) return t_raw(argv[2], argv[3], argc >= 5 ? atoi(argv[4]) : 312);
    if (argc >= 3 && !strcmp(argv[1], "frame")) t_frame(atol(argv[2]));
    else if (argc >= 5 && !strcmp(argv[1], "decode")) { if (t_decode(argv[2], argv[3], argv[4])) return 2; }
    else if (argc >= 4 && !strcmp(argv[1], "mono")) { if (t_mono(argv[2], argv[3])) return 2; }
    else if (argc >= 3 && !strcmp(argv[1], "fuzz")) t_fuzz(atol(argv[2]));
    else { fprintf(stderr, "usage: see the head of opus_test.c\n"); return 2; }
    return g_fail;
}

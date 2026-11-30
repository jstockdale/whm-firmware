/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* fuzz_parse.c - THE PARSER, FUZZED (0.76.0): fire_parse() reads what
 * the network says (her server's JSON, or anything that answers on that
 * port), so it gets everything: the recorded answers and hand-made edge
 * cases, mutated - bytes flipped, tokens dropped in, ranges cut, doubled,
 * spliced - each in a buffer exactly its length (no NUL: a read past the
 * end is AddressSanitizer's), then fire_src_step() over the rows, and a
 * frame drawn now and then. Built with ASan + UBSan (float-cast-overflow
 * too: a double too big for a float is undefined in C).
 *
 *   fuzz_parse [iterations] [seed-file ...]     exit 0: nothing found
 *   (FUZZ_SEED=<n> in the environment: another run of mutations)
 *
 * Checks besides the sanitizers: the count in -1..max; every row's name
 * NUL-ended printable ASCII; fraction in 0..1; rates >= 0, not NaN;
 * peers in 0..1e6; the snapshot's torrents at most FIRE_MAX_TOR. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fire_core.h"
#include "gfx5x7.h"

void whm_display_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           uint8_t r, uint8_t g, uint8_t b)
{
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)g; (void)b;
}

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return (uint32_t)(rs >> 11);
}

static const char *k_seed[] = {
    "{\"torrents\": [], \"count\": 0}",
    "{\"torrents\": [{\"id\": 1, \"name\": \"alpha.iso\", \"fraction\": 0.25, "
    "\"rate_bps\": 1000.0, \"downloaded\": 1000000, \"total\": 4000000, \"peers\": 7, "
    "\"state\": \"active\", \"done\": false, \"up_peers\": 2, \"up_rate_bps\": 300.0, "
    "\"piece_bytes\": 262144, \"active_s\": 1.4, \"moving\": true}, {\"id\": 2, "
    "\"name\": \"beta\", \"fraction\": 1.0, \"rate_bps\": 0.0, \"peers\": 0, "
    "\"state\": \"done\", \"done\": true, \"up_peers\": 3, \"up_rate_bps\": 5000.0, "
    "\"active_s\": null, \"moving\": false}], \"count\": 2}",
    "{\"fraction\": 0.5, \"rate_bps\": 12345.6, \"downloaded\": 5, \"total\": 10, "
    "\"name\": \"x\", \"peers\": 3, \"state\": \"active\", \"up_peers\": 0, "
    "\"up_rate_bps\": 0.0, \"piece_bytes\": 16384, \"id\": 7, "
    "\"torrents\": [{\"id\": 7, \"name\": \"x\"}, {\"id\": 9, \"name\": \"y\"}]}",
    "{\"fraction\": 0.0, \"name\": \"(transmission unreachable)\", \"state\": \"stalled\"}",
    "{\"fraction\": 0.0, \"name\": \"(no torrents)\", \"state\": \"stalled\"}",
    "{\"error\": \"transmission: [Errno 111] Connection refused\"}",
    "{\"torrents\": [{\"id\": 4294967296, \"fraction\": -1e999, \"rate_bps\": 1e999, "
    "\"peers\": -5, \"up_peers\": 1e300, \"active_s\": 1e-999, \"name\": "
    "\"\\u00e9\\ud83d\\ude00\\\"\\\\\\/\\b\\f\\n\\r\\t\\u0000\"}]}",
    "{\"torrents\": [{\"name\": \"\xc3\xa9\xe2\x82\xac\xf0\x9f\x94\xa5 "
    "a name well over twenty-four characters long\"}]}",
    "{\"a\": [[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]], \"torrents\": []}",
    "  {\"torrents\"  :  [ { } , { } ]  }  ",
};

static const char *k_tok[] = {
    "{", "}", "[", "]", "\"", "\\", "\\u", "\\u00", "\\ud800", ":", ",", " ",
    "true", "false", "null", "-", "0", "1e999", "-1e999", "1e-999", ".5", "1.",
    "\"torrents\"", "\"fraction\"", "\"rate_bps\"", "\"name\"", "\"id\"",
    "\"active_s\"", "\"moving\"", "\"done\"", "\"state\"", "\"error\"",
    "\"peers\"", "\"up_peers\"", "\"up_rate_bps\"", "\"done\"",
    "99999999999999999999999", "4294967295", "-0", "\x00", "\xff", "\xc3",
    "{\"id\":1}", "[]", "{}",
};
#define NTOK (sizeof(k_tok) / sizeof(k_tok[0]))

#define CAP 8192
static char *g_seed[256];
static int g_seed_len[256];
static int g_nseed;

static void add_seed(const char *b, int n)
{
    if (g_nseed >= 256 || n <= 0) return;
    if (n > CAP) n = CAP;
    g_seed[g_nseed] = malloc((size_t)n);
    memcpy(g_seed[g_nseed], b, (size_t)n);
    g_seed_len[g_nseed++] = n;
}

static int mutate(char *b, int n)
{
    int k = 1 + (int)(rnd() % 6);
    while (k--) {
        int op = (int)(rnd() % 8);
        int at = n ? (int)(rnd() % (uint32_t)(n + 1)) : 0;
        switch (op) {
        case 0:                                  /* a byte, any */
            if (n) b[rnd() % (uint32_t)n] = (char)(rnd() & 0xff);
            break;
        case 1:                                  /* a bit */
            if (n) b[rnd() % (uint32_t)n] ^= (char)(1u << (rnd() % 8));
            break;
        case 2: {                                /* a token in */
            const char *t = k_tok[rnd() % NTOK];
            int tl = t[0] ? (int)strlen(t) : 1;
            if (n + tl > CAP) break;
            memmove(b + at + tl, b + at, (size_t)(n - at));
            memcpy(b + at, t, (size_t)tl);
            n += tl;
            break;
        }
        case 3: {                                /* a range out */
            if (!n) break;
            int l = 1 + (int)(rnd() % 16);
            if (at + l > n) l = n - at;
            memmove(b + at, b + at + l, (size_t)(n - at - l));
            n -= l;
            break;
        }
        case 4: {                                /* a range doubled */
            if (!n) break;
            int from = (int)(rnd() % (uint32_t)n);
            int l = 1 + (int)(rnd() % 64);
            if (from + l > n) l = n - from;
            if (n + l > CAP) break;
            char tmp[64];
            memcpy(tmp, b + from, (size_t)l);
            memmove(b + at + l, b + at, (size_t)(n - at));
            memcpy(b + at, tmp, (size_t)l);
            n += l;
            break;
        }
        case 5:                                  /* cut short */
            n = at;
            break;
        case 6: {                                /* another seed's tail */
            int s = (int)(rnd() % (uint32_t)g_nseed);
            int from = g_seed_len[s] ? (int)(rnd() % (uint32_t)g_seed_len[s]) : 0;
            int l = g_seed_len[s] - from;
            if (at + l > CAP) l = CAP - at;
            memcpy(b + at, g_seed[s] + from, (size_t)l);
            n = at + l;
            break;
        }
        default: {                               /* a digit run */
            if (n + 40 > CAP) break;
            int l = 1 + (int)(rnd() % 40);
            memmove(b + at + l, b + at, (size_t)(n - at));
            for (int i = 0; i < l; i++) b[at + i] = (char)('0' + rnd() % 10);
            n += l;
            break;
        }
        }
    }
    return n;
}

static long g_bad;
static void bad(const char *what, const char *b, int n)
{
    if (g_bad++ < 5) {
        printf("FUZZ: %s - input (%d bytes): ", what, n);
        for (int i = 0; i < n && i < 200; i++)
            putchar(b[i] >= 32 && b[i] < 127 ? b[i] : '.');
        putchar('\n');
    }
}

int main(int argc, char **argv)
{
    long iters = argc > 1 ? atol(argv[1]) : 2000000;
    const char *fs = getenv("FUZZ_SEED");
    if (fs && *fs) rs ^= (uint64_t)strtoull(fs, NULL, 10) * 0xD1B54A32D192ED03ull;
    if (!rs) rs = 1;
    for (size_t i = 0; i < sizeof(k_seed) / sizeof(k_seed[0]); i++)
        add_seed(k_seed[i], (int)strlen(k_seed[i]));
    static char fb[1 << 16];
    for (int a = 2; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { perror(argv[a]); return 2; }
        int n = (int)fread(fb, 1, sizeof(fb), f);
        fclose(f);
        add_seed(fb, n);
    }
    static char work[CAP + 64];
    static fire_row_t rows[FIRE_ROWS_MAX];
    static fire_src_t src;
    static fire_wire_t w;
    static fire_ring_t ring;
    static uint8_t px[FIRE_W * FIRE_H * 3];
    long parsed = 0, rowsn = 0;
    int64_t t = 100000000;
    for (long it = 0; it < iters; it++) {
        int s = (int)(rnd() % (uint32_t)g_nseed);
        int n = g_seed_len[s];
        memcpy(work, g_seed[s], (size_t)n);
        if (it % 16) n = mutate(work, n);        /* every 16th: as recorded */
        char *buf = malloc(n ? (size_t)n : 1);   /* exactly n: no NUL */
        memcpy(buf, work, (size_t)n);
        int max = (it & 7) == 0 ? (int)(rnd() % 4) : FIRE_ROWS_MAX;
        bool old = true;
        int r = fire_parse(buf, n, rows, max, &old);
        if (r < -1 || r > max) bad("count out of range", buf, n);
        if (r >= 0) parsed++;
        for (int i = 0; i < r; i++) {
            const fire_row_t *q = &rows[i];
            int l = (int)strnlen(q->name, FIRE_NAME_LEN);
            if (l >= FIRE_NAME_LEN) bad("name not NUL-ended", buf, n);
            for (int c = 0; c < l; c++)
                if (q->name[c] < 32 || q->name[c] > 126) { bad("name not printable", buf, n); break; }
            if (!(q->fraction >= 0.0f && q->fraction <= 1.0f)) bad("fraction", buf, n);
            if (!(q->rate_bps >= 0.0f) || !(q->up_rate_bps >= 0.0f)) bad("rate", buf, n);
            if (q->peers < 0 || q->peers > 1000000 || q->up_peers < 0 || q->up_peers > 1000000)
                bad("peers", buf, n);
            if (q->active_s != q->active_s) bad("active_s NaN", buf, n);
        }
        rowsn += r > 0 ? r : 0;
        /* downstream: the snapshot from these rows, a beacon, a frame */
        t += 1000000;
        if (it % 50000 == 0) memset(&src, 0, sizeof(src));
        memset(&w, 0, sizeof(w));
        fire_src_step(&src, rows, r > 0 ? r : 0, 5.0f * 1024 * 1024, t, r < 0 && (it & 1),
                      old, (it & 2) != 0, &w.cur, w.names);
        if (w.cur.n > FIRE_MAX_TOR) bad("snapshot over FIRE_MAX_TOR", buf, n);
        for (int i = 0; i < FIRE_MAX_TOR; i++)
            if (strnlen(w.names[i], FIRE_NAME_LEN) >= FIRE_NAME_LEN) bad("beacon name", buf, n);
        if (it % 64 == 0) {
            memcpy(w.magic, "WHML", 4);
            w.ver = 2;
            w.type = 34;
            fire_ring_add(&ring, &w);
            fire_cfg_t c = { (uint8_t)(it & 1), (uint8_t)((it >> 1) & 1),
                             (uint8_t)((it >> 2) & 1), 1, (uint16_t)((it >> 3) & 1 ? 7 : 0),
                             (uint8_t)(rnd() % 3), 3 };
            fire_render(&c, &ring, t + (int64_t)(rnd() % 1000000), gfx_glyph, px, false);
        }
        free(buf);
    }
    printf("fuzz: %ld inputs (%d seeds, mutated), %ld parsed, %ld rows; problems %ld\n",
           iters, g_nseed, parsed, rowsn, g_bad);
    return g_bad ? 1 : 0;
}

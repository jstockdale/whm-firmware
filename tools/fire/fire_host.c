/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* fire_host.c - THE FIRE HARNESS (0.76.0): main/fire_core.c, unchanged,
 * on the host. What a panel draws is fire_render(); this drives it.
 *   render <dir> <scene> <n> <t0_s> <secs> <fps> [opts]  PPM frames of the strip
 *   seams <scene> <nmax> <t0_s> <secs> [fps]  each panel's slice == the
 *          strip's, strips of 1..nmax, every setting
 *   same  <scene> <n> <s0> <secs> <loss> [join_s|-1] [opts]  two panels'
 *          rings: the same snapshots draw the same pixels; with join_s,
 *          the second joins then and must draw the first's within 11 s
 *   memo  [s0 secs]                           the demo the same run on or afresh
 *   parse <file.json>                         the rows the poller would read
 *   fidelity                                  her furnace.js's cells (stdin,
 *          tools/fire/fidelity.mjs) against fire_core.c's
 * scene: demo (all of Naomi's scenarios) | demo:<key> | series:<dir> (the
 *        poller over recorded answers, t-*.json, one a second)
 * opts: one|each, span|nospan, frame|noframe, names|nonames, rot=<s>  */
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "fire_core.h"
#include "gfx5x7.h"

/* gfx5x7.c draws through the display; the harness only reads its glyphs */
void whm_display_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           uint8_t r, uint8_t g, uint8_t b)
{
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)g; (void)b;
}

static fire_cfg_t g_cfg = { FIRE_EACH, 1, 1, 1, 0, 0, 1 };

static void opts(int argc, char **argv, int from)
{
    for (int i = from; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "one")) g_cfg.mode = FIRE_ONE;
        else if (!strcmp(a, "each")) g_cfg.mode = FIRE_EACH;
        else if (!strcmp(a, "span")) g_cfg.span = 1;
        else if (!strcmp(a, "nospan")) g_cfg.span = 0;
        else if (!strcmp(a, "frame")) g_cfg.frame = 1;
        else if (!strcmp(a, "noframe")) g_cfg.frame = 0;
        else if (!strcmp(a, "names")) g_cfg.names = 1;
        else if (!strcmp(a, "nonames")) g_cfg.names = 0;
        else if (!strncmp(a, "rot=", 4)) g_cfg.rotate_s = (uint16_t)atoi(a + 4);
        else { fprintf(stderr, "unknown option '%s'\n", a); exit(2); }
    }
}

/* ---- the scenes: a ring of snapshots as a panel would hold at t ------- */

typedef struct {
    int kind;                    /* 0 demo all, 1 demo one, 2 series */
    int which;
    /* series: snapshots made by the poller from recorded answers */
    fire_snap_t *snaps;
    char (*names)[FIRE_MAX_TOR][FIRE_NAME_LEN];
    int nsnaps;
    int64_t t0;                  /* the series' first snapshot time */
} scene_t;

static void ring_put(fire_ring_t *r, const fire_snap_t *s,
                     char names[FIRE_MAX_TOR][FIRE_NAME_LEN])
{
    if (r->n == FIRE_RING) {
        memmove(&r->s[0], &r->s[1], sizeof(r->s[0]) * (FIRE_RING - 1));
        r->n--;
    }
    r->s[r->n++] = *s;
    for (int i = 0; i < FIRE_MAX_TOR; i++) {
        r->name_id[i] = i < s->n ? s->tor[i].id : 0;
        memcpy(r->name[i], names[i], FIRE_NAME_LEN);
    }
}

/* the ring at t: the snapshots of the last FIRE_RING seconds, as a panel
   that has heard every beacon holds them; 'from' > 0: heard only since */
static void ring_at(const scene_t *sc, int64_t t, int64_t from, fire_ring_t *r)
{
    memset(r, 0, sizeof(*r));
    char names[FIRE_MAX_TOR][FIRE_NAME_LEN];
    if (sc->kind == 2) {
        for (int k = 0; k < sc->nsnaps; k++) {
            if (sc->snaps[k].t > t) break;
            if (from > 0 && sc->snaps[k].t < from) continue;
            ring_put(r, &sc->snaps[k], sc->names[k]);
        }
        return;
    }
    int64_t sec = t / 1000000;
    for (int64_t k = sec - (FIRE_RING - 1); k <= sec; k++) {
        if (k < 0) continue;
        if (from > 0 && k * 1000000 < from) continue;
        fire_snap_t s;
        fire_demo_snap(sc->which, sc->kind == 0, k * 1000000, &s, names);
        ring_put(r, &s, names);
    }
}

static int scene_parse(const char *a, scene_t *sc);

/* ---- PPM -------------------------------------------------------------- */
static int ppm(const char *path, const uint8_t *rgb, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb, 1, (size_t)(w * h * 3), f);
    fclose(f);
    return 0;
}

static int cmd_render(int argc, char **argv)
{
    if (argc < 8) return 2;
    const char *dir = argv[2];
    scene_t sc;
    if (scene_parse(argv[3], &sc)) return 2;
    g_cfg.n = (uint8_t)atoi(argv[4]);
    double t0 = atof(argv[5]), secs = atof(argv[6]), fps = atof(argv[7]);
    opts(argc, argv, 8);
    if (sc.kind == 2) t0 += (double)sc.t0 * 1e-6;
    int n = g_cfg.n, w = n * FIRE_W;
    uint8_t *buf = malloc((size_t)(w * FIRE_H * 3));
    mkdir(dir, 0755);
    int frames = (int)(secs * fps);
    for (int k = 0; k < frames; k++) {
        int64_t t = (int64_t)((t0 + (double)k / fps) * 1e6);
        fire_ring_t ring;
        ring_at(&sc, t, 0, &ring);
        memset(buf, 0, (size_t)(w * FIRE_H * 3));
        fire_render(&g_cfg, &ring, t, gfx_glyph, buf, true);
        char p[512];
        snprintf(p, sizeof(p), "%s/f%05d.ppm", dir, k);
        if (ppm(p, buf, w, FIRE_H)) { perror(p); return 1; }
    }
    free(buf);
    printf("render: %d frames of %dx%d in %s\n", frames, w, FIRE_H, dir);
    return 0;
}

static int cmd_parse(int argc, char **argv)
{
    if (argc < 3) return 2;
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 1; }
    static char buf[1 << 20];
    int len = (int)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    fire_row_t rows[FIRE_ROWS_MAX];
    bool old = false;
    int n = fire_parse(buf, len, rows, FIRE_ROWS_MAX, &old);
    printf("parse: %d rows%s\n", n, old ? " (an /api/progress answer)" : "");
    for (int i = 0; i < n; i++)
        printf("  id %u frac %.4f rate %.0f up_rate %.0f peers %d up %d active_s %.1f "
               "done %d moving %d live %d name_len %zu\n", rows[i].id,
               (double)rows[i].fraction, (double)rows[i].rate_bps,
               (double)rows[i].up_rate_bps, rows[i].peers, rows[i].up_peers,
               (double)rows[i].active_s, rows[i].done, rows[i].moving,
               rows[i].live, strlen(rows[i].name));
    return n < 0 ? 1 : 0;
}

/* ---- the poller over recorded answers: series:<dir> -------------------- */
static int load_series(const char *dir, scene_t *sc)
{
    DIR *d = opendir(dir);
    if (!d) { perror(dir); return -1; }
    char *files[4096];
    int nf = 0;
    struct dirent *e;
    while ((e = readdir(d)) && nf < 4096) {
        if (!strncmp(e->d_name, "t-", 2) && strstr(e->d_name, ".json"))
            files[nf++] = strdup(e->d_name);
    }
    closedir(d);
    for (int i = 1; i < nf; i++) {               /* sort by name */
        char *v = files[i];
        int j = i - 1;
        while (j >= 0 && strcmp(files[j], v) > 0) { files[j + 1] = files[j]; j--; }
        files[j + 1] = v;
    }
    sc->kind = 2;
    sc->snaps = calloc((size_t)(nf + 1), sizeof(fire_snap_t));
    sc->names = calloc((size_t)(nf + 1), sizeof(*sc->names));
    sc->nsnaps = 0;
    sc->t0 = 100000000;                          /* 100 s on the clock */
    static fire_src_t src;
    memset(&src, 0, sizeof(src));
    static char buf[1 << 20];
    for (int i = 0; i < nf; i++) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", dir, files[i]);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        int len = (int)fread(buf, 1, sizeof(buf), f);
        fclose(f);
        fire_row_t rows[FIRE_ROWS_MAX];
        bool old = false;
        int n = fire_parse(buf, len, rows, FIRE_ROWS_MAX, &old);
        int64_t t = sc->t0 + (int64_t)i * 1000000;
        fire_src_step(&src, rows, n < 0 ? 0 : n, 5.0f * 1024 * 1024, t, n < 0, old,
                      true, &sc->snaps[sc->nsnaps], sc->names[sc->nsnaps]);
        sc->nsnaps++;
        free(files[i]);
    }
    return 0;
}

static int scene_parse(const char *a, scene_t *sc)
{
    memset(sc, 0, sizeof(*sc));
    if (!strcmp(a, "demo")) { sc->kind = 0; return 0; }
    if (!strncmp(a, "demo:", 5)) {
        sc->kind = 1;
        sc->which = fire_demo_find(a + 5);
        if (sc->which < 0) { fprintf(stderr, "no demo '%s'\n", a + 5); return 2; }
        return 0;
    }
    if (!strncmp(a, "series:", 7)) return load_series(a + 7, sc) ? 2 : 0;
    fprintf(stderr, "scene: demo | demo:<key> | series:<dir>\n");
    return 2;
}

/* ---- the checks --------------------------------------------------------- */

/* every combination the settings allow */
static int combo(int k, fire_cfg_t *c, uint8_t n)
{
    static const uint16_t rots[3] = { 0, 7, 20 };
    if (k >= 2 * 2 * 2 * 2 * 3) return 0;
    c->mode = (uint8_t)(k & 1);
    c->span = (uint8_t)((k >> 1) & 1);
    c->frame = (uint8_t)((k >> 2) & 1);
    c->names = (uint8_t)((k >> 3) & 1);
    c->rotate_s = rots[(k >> 4) % 3];
    c->n = n;
    c->idx = 0;
    return 1;
}

/* SEAMS: each panel's slice of the whole strip (each region drawn once, over
   all its width) is what that panel draws alone */
static int cmd_seams(int argc, char **argv)
{
    if (argc < 6) return 2;
    scene_t sc;
    if (scene_parse(argv[2], &sc)) return 2;
    int nmax = atoi(argv[3]);
    double t0 = atof(argv[4]), secs = atof(argv[5]);
    double fps = argc > 6 ? atof(argv[6]) : 24.0;
    if (sc.kind == 2) t0 += (double)sc.t0 * 1e-6;
    long frames = 0, bad = 0, regions_multi = 0;
    uint8_t *wide = malloc((size_t)(FIRE_MAX_STRIP * FIRE_W * FIRE_H * 3));
    uint8_t one[FIRE_W * FIRE_H * 3];
    for (int n = 1; n <= nmax; n++) {
        for (int k = 0;; k++) {
            fire_cfg_t c;
            if (!combo(k, &c, (uint8_t)n)) break;
            int nf = (int)(secs * fps);
            for (int f = 0; f < nf; f++) {
                int64_t t = (int64_t)((t0 + (double)f / fps) * 1e6) + f * 7919;   /* off the grid */
                fire_ring_t ring;
                ring_at(&sc, t, 0, &ring);
                memset(wide, 0x55, (size_t)(n * FIRE_W * FIRE_H * 3));
                fire_render(&c, &ring, t, gfx_glyph, wide, true);
                for (int p = 0; p < n; p++) {
                    fire_cfg_t cp = c;
                    cp.idx = (uint8_t)p;
                    fire_region_t rg;
                    fire_layout(&cp, fire_snap_at(&ring, t), t, &rg);
                    if (rg.panels > 1) regions_multi++;
                    memset(one, 0xAA, sizeof(one));
                    fire_render(&cp, &ring, t, gfx_glyph, one, false);
                    for (int y = 0; y < FIRE_H; y++) {
                        if (memcmp(one + y * FIRE_W * 3,
                                   wide + (y * n * FIRE_W + p * FIRE_W) * 3,
                                   FIRE_W * 3)) {
                            if (bad < 5)
                                printf("SEAM: n %d combo %d panel %d t %lld row %d differs\n",
                                       n, k, p, (long long)t, y);
                            bad++;
                            break;
                        }
                    }
                }
                frames++;
            }
        }
    }
    free(wide);
    printf("seams: %ld strip frames, n 1-%d, every setting; panels inside a "
           "multi-panel fire %ld; slices apart %ld\n", frames, nmax,
           regions_multi, bad);
    return bad ? 1 : 0;
}

/* the beacons a source sends for a scene: one a second, cur + prev */
static void beacon(const scene_t *sc, int64_t sec, fire_wire_t *w)
{
    memset(w, 0, sizeof(*w));
    memcpy(w->magic, "WHML", 4);
    w->ver = 2;
    w->type = 34;
    if (sc->kind == 2) {
        int k = (int)sec;
        w->cur = sc->snaps[k];
        memcpy(w->names, sc->names[k], sizeof(w->names));
        if (k > 0) w->prev = sc->snaps[k - 1];
        return;
    }
    char names[FIRE_MAX_TOR][FIRE_NAME_LEN], nm2[FIRE_MAX_TOR][FIRE_NAME_LEN];
    if (sec > 0)                 /* the second before first: the memo runs on */
        fire_demo_snap(sc->which, sc->kind == 0, (sec - 1) * 1000000, &w->prev, nm2);
    fire_demo_snap(sc->which, sc->kind == 0, sec * 1000000, &w->cur, names);
    memcpy(w->names, names, sizeof(w->names));
}

static uint32_t rng_s = 12345;
static uint32_t rnd(void) { rng_s = rng_s * 1664525u + 1013904223u; return rng_s >> 8; }

/* SAME: two panels hold the same snapshots -> the same pixels. A hears every
   beacon 300 ms before it takes effect; B loses some (both copies), hears
   some twice, some late, some out of order. Wherever B holds what A holds
   for the last 16 s, its glass must be A's; it must catch up as beacons
   come; and a late joiner draws A's glass within 11 s */
static bool ring_same(const fire_ring_t *a, const fire_ring_t *b)
{
    if (a->n != b->n) return false;
    for (int i = 0; i < a->n; i++)
        if (memcmp(&a->s[i], &b->s[i], sizeof(a->s[i]))) return false;
    return !memcmp(a->name_id, b->name_id, sizeof(a->name_id)) &&
           !memcmp(a->name, b->name, sizeof(a->name));
}

static int cmd_same(int argc, char **argv)
{
    if (argc < 7) return 2;
    scene_t sc;
    if (scene_parse(argv[2], &sc)) return 2;
    uint8_t n = (uint8_t)atoi(argv[3]);
    int64_t s0 = atoll(argv[4]), secs = atoll(argv[5]);
    double loss = atof(argv[6]);
    int64_t join = argc > 7 ? atoll(argv[7]) : -1;    /* B joins then (s) */
    opts(argc, argv, 8);
    g_cfg.n = n;
    if (sc.kind == 2) { s0 = 0; if (secs > sc.nsnaps) secs = sc.nsnaps; }
    int64_t tbase = sc.kind == 2 ? sc.t0 : 0;
    /* each beacon's arrival at A and at B */
    typedef struct { int64_t at; int64_t sec; } ev_t;
    int nev = 0;
    ev_t *ea = calloc((size_t)secs * 3 + 8, sizeof(ev_t));
    ev_t *eb = calloc((size_t)secs * 3 + 8, sizeof(ev_t));
    int na = 0, nb = 0, lost = 0, dup = 0, late = 0;
    int64_t t_first = tbase + (sc.kind == 2 ? 0 : s0) * 1000000;
    int64_t tjoin = join >= 0 ? t_first + join * 1000000 : INT64_MIN;
    double late_p = join >= 0 ? 0.0 : 0.05;      /* a join is tested alone */
    for (int64_t k = 0; k < secs; k++) {
        int64_t sec = s0 + k;
        int64_t teff = tbase + (sc.kind == 2 ? k : sec) * 1000000;
        ea[na].at = teff - 300000; ea[na].sec = sec; na++;
        if (teff < tjoin) continue;
        double r = (double)(rnd() % 10000) / 10000.0;
        if (r < loss) { lost++; continue; }
        int64_t at = teff - 300000 + (int64_t)(rnd() % 250000);   /* within the lead */
        if (r < loss + late_p) { at = teff + 120000; late++; }    /* past it */
        eb[nb].at = at; eb[nb].sec = sec; nb++;
        if (r > 0.9) { eb[nb].at = at + 30000; eb[nb].sec = sec; nb++; dup++; }
    }
    (void)nev;
    /* B's arrivals in time order (late ones land among the next) */
    for (int i = 1; i < nb; i++) {
        ev_t v = eb[i];
        int j = i - 1;
        while (j >= 0 && eb[j].at > v.at) { eb[j + 1] = eb[j]; j--; }
        eb[j + 1] = v;
    }
    fire_ring_t ra, rb;
    memset(&ra, 0, sizeof(ra));
    memset(&rb, 0, sizeof(rb));
    int ia = 0, ib = 0;
    long frames = 0, held_same = 0, glass_bad = 0, held_diff = 0, joined_bad = 0;
    int64_t tj_ok = join >= 0 ? tjoin + 11000000 : INT64_MIN;
    uint8_t ga[FIRE_W * FIRE_H * 3], gb[FIRE_W * FIRE_H * 3];
    int64_t t_end = tbase + (sc.kind == 2 ? secs : s0 + secs) * 1000000;
    int64_t t_start = tbase + (sc.kind == 2 ? 0 : s0) * 1000000;
    for (int64_t t = t_start + 41667; t < t_end; t += 41667 + (t % 5)) {
        while (ia < na && ea[ia].at <= t) {
            fire_wire_t w;
            beacon(&sc, ea[ia].sec, &w);
            fire_ring_add(&ra, &w);
            ia++;
        }
        while (ib < nb && eb[ib].at <= t) {
            fire_wire_t w;
            beacon(&sc, eb[ib].sec, &w);
            fire_ring_add(&rb, &w);
            ib++;
        }
        for (uint8_t p = 0; p < n; p++) {
            fire_cfg_t c = g_cfg;
            c.idx = p;
            fire_render(&c, &ra, t, gfx_glyph, ga, false);
            fire_render(&c, &rb, t, gfx_glyph, gb, false);
            bool same_ring = ring_same(&ra, &rb);
            bool same_glass = !memcmp(ga, gb, sizeof(ga));
            if (same_ring) {
                held_same++;
                if (!same_glass) {
                    if (glass_bad < 5)
                        printf("SAME: t %lld panel %d - the same snapshots, other pixels\n",
                               (long long)t, p);
                    glass_bad++;
                }
            } else if (!same_glass) {
                held_diff++;
            }
            if (join >= 0 && t >= tj_ok && !same_glass) {
                if (joined_bad < 5)
                    printf("JOIN: t %lld panel %d - 11 s after joining, still apart\n",
                           (long long)t, p);
                joined_bad++;
            }
        }
        frames++;
    }
    printf("same: %ld frames x %d panels; B lost %d beacons, heard %d twice, %d late; "
           "frames holding A's snapshots %ld - glass apart %ld; frames apart while "
           "B lacked one %ld%s",
           frames, n, lost, dup, late, held_same, glass_bad, held_diff,
           join >= 0 ? "" : "\n");
    if (join >= 0) printf("; joined at %llds: apart after 11 s %ld\n", (long long)join, joined_bad);
    free(ea);
    free(eb);
    return glass_bad || joined_bad ? 1 : 0;
}

/* MEMO: the demo's numbers are the same whether its memo ran on or started
   afresh (a panel entering the pattern late computes them from scratch) */
static int cmd_memo(int argc, char **argv)
{
    int64_t s0 = argc > 2 ? atoll(argv[2]) : 5000, secs = argc > 3 ? atoll(argv[3]) : 400;
    long bad = 0;
    static fire_snap_t a[4096];
    char nm[FIRE_MAX_TOR][FIRE_NAME_LEN];
    if (secs > 4096) secs = 4096;
    fire_demo_forget();
    for (int64_t k = 0; k < secs; k++) fire_demo_snap(0, true, (s0 + k) * 1000000, &a[k], nm);
    for (int64_t k = 0; k < secs; k += 7) {
        fire_snap_t b;
        fire_demo_forget();
        fire_demo_snap(0, true, (s0 + k) * 1000000, &b, nm);
        if (memcmp(&a[k], &b, sizeof(b))) {
            if (bad < 5) printf("MEMO: second %lld differs afresh\n", (long long)(s0 + k));
            bad++;
        }
    }
    printf("memo: %lld seconds of the demo (7 scenarios) run on; every 7th made "
           "afresh: %ld differ\n", (long long)secs, bad);
    return bad ? 1 : 0;
}

/* FIDELITY: her furnace.js's flame and coal cells (tools/fire/fidelity.mjs,
   on stdin) against fire_core.c's for the same numbers. Her maths is in
   doubles and libm, fire_core's in floats and its own sin/exp/log: a cell
   may differ where a value sits within float precision of a boundary (a
   row's edge, a palette step) - counted, and allowed at the rate float
   precision explains; anything else is a FAIL */
static int fire_idx(uint32_t c)
{
    static const uint32_t k[12] = { 0x5f0000, 0x870000, 0xaf0000, 0xd70000,
        0xff0000, 0xff5f00, 0xff8700, 0xffaf00, 0xffd700, 0xffff00,
        0xffffaf, 0xffffff };
    for (int i = 0; i < 12; i++) if (k[i] == c) return i;
    return -1;
}
static int ember_idx(uint32_t c)
{
    static const uint32_t k[6] = { 0x3a0000, 0x5f0000, 0x870000, 0xaf0000,
        0xd75f00, 0xff8700 };
    for (int i = 0; i < 6; i++) if (k[i] == c) return i;
    return -1;
}
static uint32_t hexv(const char *p, int *tip)
{
    if (*p == '-') { *tip = 0; return 0; }
    uint32_t v = (uint32_t)strtoul(p, NULL, 16);
    *tip = p[6] == 't';
    return v | 0x80000000u;               /* present */
}

static int cmd_fidelity(void)
{
    static char line[1 << 17];
    enum { FW = 48, FH = 53 };
    long cases = 0, cells = 0, lit = 0, same = 0, edge = 0, step = 0,
         coal_cells = 0, coal_same = 0, coal_step = 0, other = 0;
    while (fgets(line, sizeof(line), stdin)) {
        double vigor, heat, frac, peak, t;
        long bucket;
        int done, off = 0;
        if (sscanf(line, "%lf %lf %lf %lf %lf %ld %d %n", &vigor, &heat, &frac,
                   &peak, &t, &bucket, &done, &off) != 7) continue;
        char *fl = line + off, *co = strchr(fl, ' ');
        if (!co) continue;
        *co++ = 0;
        uint32_t mf[FW * FH], mc[FW * 2];
        double tw = fmod(t, 20.0 * 3.14159265358979323846);   /* as a panel holds it */
        fire_test_cells(FW, FH, (float)vigor, (float)heat, (float)frac, (float)peak,
                        (float)tw, (uint32_t)bucket, done != 0, mf, mc);
        char *q = fl;
        for (int i = 0; i < FW * FH; i++) {
            int tip;
            uint32_t h = hexv(q, &tip);
            uint32_t m = mf[i] ? (mf[i] & 0xFFFFFFu) | 0x80000000u : 0;
            cells++;
            if (h || m) lit++;
            if (h == m) same++;
            else if (!h || !m) edge++;                        /* a row's edge */
            else {
                int a = fire_idx(h & 0xFFFFFFu), b = fire_idx(m & 0xFFFFFFu);
                if (a >= 0 && b >= 0 && (a - b == 1 || b - a == 1)) step++;
                else {
                    if (other < 8)
                        printf("FIDELITY: case %ld cell x %d rfb %d: hers %06x, ours %06x\n",
                               cases, i % FW, i / FW, h & 0xFFFFFFu, m & 0xFFFFFFu);
                    other++;
                }
            }
            q = strchr(q, ',');
            if (!q) break;
            q++;
        }
        q = co;
        for (int i = 0; i < FW * 2; i++) {
            int tip;
            uint32_t h = hexv(q, &tip) & 0xFFFFFFu;
            uint32_t m = mc[i];
            coal_cells++;
            if (h == m) coal_same++;
            else {
                int a = ember_idx(h), b = ember_idx(m);
                if (a >= 0 && b >= 0 && (a - b == 1 || b - a == 1)) coal_step++;
                else {
                    if (other < 8)
                        printf("FIDELITY: case %ld coal x %d row %d: hers %06x, ours %06x\n",
                               cases, i % FW, i / FW, h, m);
                    other++;
                }
            }
            q = strchr(q, ',');
            if (!q) break;
            q++;
        }
        cases++;
    }
    double r_edge = lit ? (double)edge / (double)lit : 0, r_step = lit ? (double)step / (double)lit : 0;
    printf("fidelity: %ld cases of her furnace.js; flame cells %ld (%ld lit): the "
           "same %ld, a row's edge %ld (%.4f%%), one palette step %ld (%.4f%%); "
           "coal cells %ld: the same %ld, one step %ld; other %ld\n",
           cases, cells, lit, same, edge, 100 * r_edge, step, 100 * r_step,
           coal_cells, coal_same, coal_step, other);
    /* float precision explains a boundary case now and then; more than one
       lit cell in a thousand, or any other difference, is not that */
    bool ok = cases > 0 && other == 0 && r_edge + r_step < 0.001 &&
              coal_step * 1000 < coal_cells;
    printf("FIDELITY: %s\n", ok ? "HER FLAMES AND COALS" : "NOT HERS");
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    fire_core_init();
    if (argc < 2) {
        fprintf(stderr, "usage: fire_host render|seams|same|memo|parse|fidelity ...\n");
        return 2;
    }
    if (!strcmp(argv[1], "render")) return cmd_render(argc, argv);
    if (!strcmp(argv[1], "parse")) return cmd_parse(argc, argv);
    if (!strcmp(argv[1], "seams")) return cmd_seams(argc, argv);
    if (!strcmp(argv[1], "same")) return cmd_same(argc, argv);
    if (!strcmp(argv[1], "memo")) return cmd_memo(argc, argv);
    if (!strcmp(argv[1], "fidelity")) return cmd_fidelity();
    fprintf(stderr, "unknown command '%s'\n", argv[1]);
    return 2;
}

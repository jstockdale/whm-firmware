/* Video harness - the scenarios. Each runs in its own forked child, from
 * pristine statics, against the real firmware; every verdict comes from
 * what the panels DREW (the front buffer after every flip, classified by
 * hash against the frames the scenario generated), the wire, the HTTP
 * replies and the panels' own console text. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <signal.h>
#include <dirent.h>
#include <arpa/inet.h>
#include "sim.h"
#include "monocypher.h"     /* (rc9) the harness signs and seals as a forger */
#include <math.h>
#if HV_LVL
#include "jpeg_enc.h"        /* (rc3) the page's encoder, and the panels' */
#include "whm_jpeg.h"        /* decoder: the JPEG movies and their crops */
#endif
#if !HV_OLD          /* a tree that has the contract: it must be OURS */
#include "whm_media.h"
#include "sync.h"
_Static_assert(HV_LIVE_FRAG_PAY == WHM_LIVE_FRAG_PAY, "contract: fragment payload");
_Static_assert(HV_LIVE_DUE_MS == WHM_LIVE_DUE_MS, "contract: due budget");
_Static_assert(HV_LIVE_IDLE_MS == WHM_LIVE_IDLE_MS, "contract: idle");
_Static_assert(HV_LIVE_MAX_FPS == WHM_LIVE_MAX_FPS, "contract: max fps");
_Static_assert(HV_MEDIA_SLOT_US == WHM_MEDIA_SLOT_US, "contract: play slot");
_Static_assert(HV_UPEER_TTL_MS == WHM_SYNC_UPEER_TTL_MS, "contract: peer ttl");
_Static_assert(HV_LV_E_SHAPE == WHM_LV_E_SHAPE && HV_LV_E_LATE == WHM_LV_E_LATE &&
               HV_LV_E_AHEAD == WHM_LV_E_AHEAD && HV_LV_E_SENDER == WHM_LV_E_SENDER &&
               HV_LV_E_DUP == WHM_LV_E_DUP && HV_LV_E_MISMATCH == WHM_LV_E_MISMATCH,
               "contract: drop codes");
_Static_assert(sizeof(hv_upeer_t) == sizeof(whm_sync_upeer_t), "contract: peer type");
#if HV_LVL
_Static_assert(HV_LV_E_DECODE == WHM_LV_E_DECODE && HV_ENC_RLE == WHM_LIVE_ENC_RLE &&
               HV_ENC_JPEG == WHM_LIVE_ENC_JPEG, "contract: rc3's codings");
#endif
#endif

#define GRID 16667LL
#define METHOD_GET 1
#define METHOD_POST 3
#define METHOD_PUT 4
static int g_fail;
#define CHECK(c, ...) do { if (c) printf("  ok    " __VA_ARGS__); \
                           else { printf("  FAIL  " __VA_ARGS__); g_fail = 1; } \
                           printf("\n"); } while (0)

/* ------------------------------------------------------------ content */
typedef struct {
    int W, n, id_base;
    uint8_t **rle;                 /* each frame, coded: RLE, or (enc 1) JPEG */
    uint32_t *len;
    int enc;                       /* (rc3) 0 RLE, 1 JPEG (?e=jpeg) */
    /* (0.76.0-rc8) each frame's strips, coded alone: strip s of frame f at
       [f * ns + s] - columns 64s..64s+63, as whmcast sends a panel its own */
    int ns;
    uint8_t **srle;
    uint32_t *slen;
} movie_t;
static uint32_t rle_enc(const uint8_t *rgb, int W, uint8_t *o);
/* (rc8) the strips of frame f, each coded alone as the frame is (RLE, or
   JPEG at q): crop the canvas's columns, code 64 wide */
static void strips_add(movie_t *m, int f, const uint8_t *rgb, int W, int enc, int q, uint8_t *tmp,
                       uint32_t cap)
{
    if (!m->srle) {
        m->ns = (W + 63) / 64;
        m->srle = calloc((size_t)m->n * m->ns, sizeof(*m->srle));
        m->slen = calloc((size_t)m->n * m->ns, sizeof(*m->slen));
    }
    uint8_t *c = malloc(64 * 64 * 3);
    for (int s = 0; s < m->ns; s++) {
        const int sw = W - 64 * s < 64 ? W - 64 * s : 64;
        for (int y = 0; y < 64; y++)
            memcpy(c + (size_t)y * sw * 3, rgb + ((size_t)y * W + 64 * s) * 3, (size_t)sw * 3);
        uint32_t n = 0;
#if HV_LVL
        n = enc ? jpeg_enc(c, sw, 64, q, tmp, cap) : rle_enc(c, sw, tmp);
#else
        (void)q; (void)cap;
        n = enc ? 0 : rle_enc(c, sw, tmp);
#endif
        m->slen[f * m->ns + s] = n;
        m->srle[f * m->ns + s] = malloc(n ? n : 1);
        memcpy(m->srle[f * m->ns + s], tmp, n);
    }
    free(c);
}
static uint32_t h32(uint32_t x) { x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16; return x; }
static uint32_t rle_enc(const uint8_t *rgb, int W, uint8_t *o)
{
    uint32_t n = 0;
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < W;) {
            const uint8_t *p = rgb + ((size_t)y * W + x) * 3;
            int r = 1;
            while (x + r < W && r < 255 && !memcmp(p, p + (size_t)r * 3, 3)) r++;
            o[n++] = (uint8_t)r; o[n++] = p[0]; o[n++] = p[1]; o[n++] = p[2];
            x += r;
        }
    return n;
}
/* frame f: 'noise' rows of per-pixel colour (4 B/px of RLE), the rest in
   8 px runs; every pixel depends on f, so every crop of every frame is
   unique. cx(f) = noise rows (0..64): sizes from ~1 KB to w*h*4. */
static void movie_make(movie_t *m, int W, int n, int id_base, int (*cx)(int))
{
    m->W = W; m->n = n; m->id_base = id_base; m->enc = 0;
    m->ns = 0; m->srle = NULL; m->slen = NULL;        /* (rc8) strips_add fills them */
    m->rle = calloc((size_t)n, sizeof(*m->rle));
    m->len = calloc((size_t)n, sizeof(*m->len));
    uint8_t *rgb = malloc((size_t)W * 64 * 3), *crop = malloc(12288);
    uint8_t *tmp = malloc((size_t)W * 64 * 4);
    for (int f = 0; f < n; f++) {
        int nr = cx(f), run = nr < 0 ? 32 : 8;
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < W; x++) {
                uint32_t v = y < nr ? h32((uint32_t)(x * 131 + y * 7919 + (f + id_base) * 104729))
                                    : h32((uint32_t)((x / run) * 31 + y * 977 + (f + id_base) * 7121)) | 0x010101;
                uint8_t *p = rgb + ((size_t)y * W + x) * 3;
                p[0] = (uint8_t)v | 1; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16);
            }
        m->len[f] = rle_enc(rgb, W, tmp);
        m->rle[f] = malloc(m->len[f]);
        memcpy(m->rle[f], tmp, m->len[f]);
        strips_add(m, f, rgb, W, 0, 0, tmp, (uint32_t)W * 64 * 4);   /* (rc8) */
        for (int s = 0; s < 8 && s * 64 < W + 64; s++) {
            memset(crop, 0, 12288);
            for (int y = 0; y < 64; y++)
                for (int x = 0; x < 64; x++)
                    if (s * 64 + x < W)
                        memcpy(crop + (y * 64 + x) * 3, rgb + ((size_t)y * W + s * 64 + x) * 3, 3);
            cls_add(crop, id_base + f, s);
        }
    }
    free(rgb); free(crop); free(tmp);
}
/* (rc3) frame f of a scene like video: gradients that drift, soft discs
   that move, a hard edge, film grain - every pixel depends on f. Coded as
   the /live page codes it: enc 1 JPEG (jpeg_enc.c: libjpeg-turbo's bytes,
   4:4:4, quality q), and the crop each panel must draw is the panels' own
   decode of the frame at its strip's columns (whm_jpeg_crop - jpeg_test.py
   holds it to libjpeg-turbo's); enc 0 RLE, the 'lossless' choice (natural
   video: ~4 B a pixel). cls_add adds the dither */
static void movie_make_scene_g(movie_t *m, int W, int n, int id_base, int enc, int q, int grain)
{
    m->W = W; m->n = n; m->id_base = id_base; m->enc = enc;
    m->ns = 0; m->srle = NULL; m->slen = NULL;        /* (rc8) strips_add fills them */
    m->rle = calloc((size_t)n, sizeof(*m->rle));
    m->len = calloc((size_t)n, sizeof(*m->len));
    uint8_t *rgb = malloc((size_t)W * 64 * 3), *crop = malloc(12288);
    const uint32_t cap = (uint32_t)W * 64 * 4 + 2048;      /* the panel's bound */
    uint8_t *tmp = malloc(cap);
    for (int f = 0; f < n; f++) {
        const int g = f + id_base;
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < W; x++) {
                double v[3];
                for (int c = 0; c < 3; c++)
                    v[c] = 128 + 90 * sin((x + 3.0 * g) / (23.0 + 7 * c) + c) * cos((y - g) / 17.0 + c);
                for (int k = 0; k < 3; k++) {                  /* the discs */
                    double cx = fmod(37.0 * k + g * (1.5 + k), W + 40) - 20, cy = 32 + 20 * sin(g / (9.0 + k));
                    double d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
                    double a = exp(-d2 / (60.0 + 40 * k));
                    v[k] = v[k] * (1 - a) + (k == 1 ? 30 : 240) * a;
                }
                if ((x + g) % W > W - 6) v[0] = v[1] = v[2] = 250;   /* a hard edge */
                uint32_t gr = h32((uint32_t)(x * 131 + y * 7919 + g * 104729));
                uint8_t *p = rgb + ((size_t)y * W + x) * 3;
                for (int c = 0; c < 3; c++) {
                    int t = (int)lround(v[c]) + (int)((gr >> (8 * c)) % (2 * grain + 1)) - grain;
                    p[c] = (uint8_t)(t < 0 ? 0 : t > 255 ? 255 : t);
                }
            }
#if HV_LVL
        m->len[f] = enc ? jpeg_enc(rgb, W, 64, q, tmp, cap) : rle_enc(rgb, W, tmp);
#else
        (void)q;                       /* a tree before rc3 takes RLE only */
        m->len[f] = enc ? 0 : rle_enc(rgb, W, tmp);
#endif
        if (!m->len[f]) { printf("  test bug: frame %d does not fit %u B\n", f, cap); g_fail = 1; }
        m->rle[f] = malloc(m->len[f] ? m->len[f] : 1);
        memcpy(m->rle[f], tmp, m->len[f]);
        strips_add(m, f, rgb, W, enc, q, tmp, cap);                  /* (rc8) */
        for (int s = 0; s < 8 && s * 64 < W + 64; s++) {
            memset(crop, 0, 12288);
            if (!enc) {
                for (int y = 0; y < 64; y++)
                    for (int x = 0; x < 64; x++)
                        if (s * 64 + x < W)
                            memcpy(crop + (y * 64 + x) * 3, rgb + ((size_t)y * W + s * 64 + x) * 3, 3);
            }
#if HV_LVL
            else if (whm_jpeg_crop(m->rle[f], m->len[f], (uint16_t)W, 64, s * 64, crop) != 0) {
                printf("  test bug: frame %d strip %d does not decode\n", f, s);
                g_fail = 1;
            }
#endif
            cls_add(crop, id_base + f, s);
        }
    }
    free(rgb); free(crop); free(tmp);
}
/* the scene with film grain of +-3 */
static void movie_make_scene(movie_t *m, int W, int n, int id_base, int enc, int q)
{
    movie_make_scene_g(m, W, n, id_base, enc, q, 3);
}
static int cx_mixed(int f) { return f % 17 == 5 ? 64 : (f * 7) % 9 * 4; }
static int cx_light(int f) { return (f * 5) % 7; }
static int cx_heavy(int f) { return 24 + (f * 3) % 40; }
static int cx_flat(int f) { (void)f; return -1; }

static void write_whm(const char *path, movie_t *m, double fps, int loop)
{
    FILE *f = fopen(path, "wb");
    uint8_t h[32] = { 'W', 'H', 'M', 'V', 1, 0 };
    uint16_t w = (uint16_t)m->W, hh = 64, q = (uint16_t)(fps * 256);
    uint32_t n = (uint32_t)m->n, l = (uint32_t)loop;
    memcpy(h + 6, &w, 2); memcpy(h + 8, &hh, 2); memcpy(h + 10, &q, 2);
    memcpy(h + 12, &n, 4); memcpy(h + 16, &l, 4);
    fwrite(h, 1, 32, f);
    for (int i = 0; i < m->n; i++) { fwrite(&m->len[i], 4, 1, f); fwrite(m->rle[i], 1, m->len[i], f); }
    fclose(f);
}
static void whm_everywhere(const char *name, movie_t *m, double fps, int loop)
{
    for (int u = 0; u < g_nunits; u++) {
        char p[700];
        snprintf(p, sizeof(p), "%s/media/%s", hv_sd_root(u), name);
        write_whm(p, m, fps, loop);
    }
}

/* ------------------------------------------------------------ the fleet */
static bool all_ready(void)
{
    int nc = 0;
    for (int u = 0; u < g_nunits; u++) {
        if (!U[u].hv_sync_keyed || !U[u].hv_sync_keyed()) return false;
        if (U[u].hv_sync_key_fp() != U[0].hv_sync_key_fp()) return false;   /* ONE key */
        nc += U[u].hv_sync_role() == 1;
        hv_upeer_t pe[8];
        if (U[u].whm_sync_upeers && !hv_mask_host &&
            U[u].whm_sync_upeers(pe, 8) < g_nunits - 1) return false;
    }
    return nc == 1;
}
static int conductor(void)
{
    for (int u = 0; u < g_nunits; u++) if (U[u].hv_sync_role && U[u].hv_sync_role() == 1) return u;
    return 0;
}
/* ready: wait until every panel holds the one fleet key and knows its
   peers (a fleet whose panels approved each other - the default, seeded
   pins); false: a fleet that trusts nobody yet (g_hv_seed_pins = 0) */
static void boot_ex(int n, bool ready)
{
    char d[600];
    snprintf(d, sizeof(d), "%s/%d", getenv("HV_SD") ? getenv("HV_SD") : "/tmp/hv", (int)getpid());
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "mkdir -p %s", d);
    if (system(cmd)) {}
    sim_reset(n, d);
    sim_boot_units();
    if (!ready) {
        sim_run_for(2000000);
        printf("  fleet: %d panels up (not waiting for a key)\n", n);
        return;
    }
    bool ok = sim_run_until(all_ready, 40000000);
    printf("  fleet: %d panels up, keyed + peers known: %s (t+%.1f s), conductor %s\n",
           n, ok ? "yes" : "NO", (g_now - 7960187LL * 1000000LL) / 1e6, k_names[conductor()]);
    if (!ok) g_fail = 1;
}
static void boot(int n) { boot_ex(n, true); }

/* --------------------------------------------------------- the caster */
typedef struct {
    int unit; movie_t *m; double fps; int n, first;
    uint32_t client_ip; uint32_t pts0; int64_t pts_jump_at_frame, pts_jump_ms;
    int ok, refused, codes[600];
    uint32_t *seq; int64_t *post_t; int *code;
    char last[200];
    bool done;
    int64_t t_end;
    /* (0.76.0-rc7) the direct lane: &direct=1 to the ingest, its reply's
       due (a TSF) kept per frame; on_ok(ctx, k) for every frame it took */
    int direct;
    int64_t *due;
    void (*on_ok)(void *ctx, int k);
    void *ctx;
    int strips;                   /* (rc8) each panel its own strip (x=) */
} cast_t;
/* (0.76.0-rc9) A STALL ON ONE PANEL'S UPLOADS: its requests held from
   `from` to `to` (sim time) - the bench's 0.3-1.3 s stalls of One - in the
   ingest's own requests (cast_task, la_snd_task) and, stamped, in that
   panel's member queue */
static struct { int u; int64_t from, to; } g_stall = { -1, 0, 0 };
static void stall_wait(int u)
{
    if (u == g_stall.u && g_now >= g_stall.from && g_now < g_stall.to) sim_sleep(g_stall.to - g_now);
}
static void cast_task(void *arg)
{
    cast_t *c = arg;
    int64_t t0 = g_now;
    int k = 0;
    while (k < c->n) {
        int f = c->first + k;
        movie_t *m = c->m;
        char uri[128], resp[200];
        uint32_t pts = c->pts0 + (uint32_t)(k * 1000.0 / c->fps);
        if (c->pts_jump_ms && k >= c->pts_jump_at_frame) pts += (uint32_t)c->pts_jump_ms;
        const uint8_t *body = m->rle[f % m->n];
        uint32_t blen = m->len[f % m->n];
        if (c->strips) {               /* (rc8) the ingest's own strip: its unit's */
            const int sx = 64 * c->unit, sw = m->W - sx < 64 ? m->W - sx : 64;
            snprintf(uri, sizeof(uri), "/stream/frame?w=%d&h=64&pts=%u%s&x=%d%s", sw, pts,
                     m->enc ? "&e=jpeg" : "", sx, c->direct ? "&direct=1" : "");
            body = m->srle[(f % m->n) * m->ns + c->unit];
            blen = m->slen[(f % m->n) * m->ns + c->unit];
        } else
        snprintf(uri, sizeof(uri), "/stream/frame?w=%d&h=64&pts=%u%s%s", m->W, pts,
                 m->enc ? "&e=jpeg" : "", c->direct ? "&direct=1" : "");
        c->post_t[k] = g_now;
        stall_wait(c->unit);                  /* (rc9) */
        int st = sim_http(c->unit, METHOD_POST, uri, body, blen, c->client_ip, resp, sizeof(resp));
        c->code[k] = st;
        if (st >= 0 && st < 600) c->codes[st]++;
        if (st == 200) {
            c->ok++;
            const char *q = strstr(resp, "seq ");
            c->seq[k] = q ? (uint32_t)strtoul(q + 4, NULL, 10) : 0;
            if (c->direct) {                  /* (rc7) the ingest's due, a TSF */
                const char *t = strstr(resp, ", tsf ");
                c->due[k] = t ? strtoll(t + 6, NULL, 10) : 0;
            }
            if (c->on_ok) c->on_ok(c->ctx, k);
        } else {
            c->refused++;
            snprintf(c->last, sizeof(c->last), "%d %s", st, resp);
        }
        k++;
        /* the page's clock: frame k at t0 + k/fps; late ones are skipped */
        int64_t due = t0 + (int64_t)(k * 1e6 / c->fps);
        if (due < g_now) {
            int kk = (int)((g_now - t0) * c->fps / 1e6) + 1;
            for (; k < kk && k < c->n; k++) c->code[k] = -9;   /* skipped */
            due = t0 + (int64_t)(k * 1e6 / c->fps);
        }
        if (due > g_now) sim_sleep(due - g_now);
    }
    c->t_end = g_now;
    c->done = true;
}
static cast_t *cast_make(int unit, movie_t *m, double fps, int first, int n, uint32_t ip)
{
    cast_t *c = calloc(1, sizeof(*c));
    c->unit = unit; c->m = m; c->fps = fps; c->first = first; c->n = n;
    c->client_ip = ip ? ip : htonl(0xC0A80132u);              /* .1.50 */
    c->seq = calloc((size_t)n, 4); c->post_t = calloc((size_t)n, 8); c->code = calloc((size_t)n, sizeof(int));
    c->due = calloc((size_t)n, 8);
    return c;
}
static cast_t *cast_start(int unit, movie_t *m, double fps, int first, int n, uint32_t ip)
{
    cast_t *c = cast_make(unit, m, fps, first, n, ip);
    sim_spawn("cast", cast_task, c);
    return c;
}
static cast_t *g_wait_cast;
static bool cast_done(void) { return g_wait_cast->done; }
static void cast_wait(cast_t *c) { g_wait_cast = c; sim_run_until(cast_done, 600000000LL); }

/* ---------------------------------------------------------- the verdicts */
static int64_t due_of(uint32_t seq)
{
    for (int i = g_nt15 - 1; i >= 0; i--) if (g_t15[i].seq == seq) return g_t15[i].due;
    return 0;
}
typedef struct {
    int posted, wired;
    int shown[HV_UNITS], ondue[HV_UNITS], offdue[HV_UNITS], garbage[HV_UNITS],
        regress[HV_UNITS], wrongstrip[HV_UNITS], flicker[HV_UNITS];
    int skew_frames, max_skew;
} live_rep_t;
/* every frame of cast c: on which grid line did each panel first draw it,
   and was that the grid line of its due TSF? Plus: nothing but frames of
   this cast (in order, from this panel's strip) between the first and
   the last, and no stale buffer in between (the 30 Hz flicker). */
static void live_check(cast_t *c, int64_t from, int64_t to, live_rep_t *r)
{
    memset(r, 0, sizeof(*r));
    int base = c->m->id_base + c->first;
    int n = c->n;
    int64_t *first = calloc((size_t)n * HV_UNITS, 8);
    for (int k = 0; k < n; k++) if (c->code[k] == 200) r->posted++;
    for (int u = 0; u < g_nunits; u++) {
        shown_log_t *L = &g_shown[u];
        int last = -1;
        bool in = false;
        for (int i = 0; i < L->n; i++) {
            shown_t *s = &L->v[i];
            if (s->tsf < from || s->tsf > to) continue;
            int k = s->cls - base;
            bool mine = s->cls >= base && k < n;
            if (s->cls == CL_GARBAGE) r->garbage[u]++;
            if (mine) {
                if (s->strip != u) r->wrongstrip[u]++;
                if (k < last) r->regress[u]++;
                if (!first[(size_t)k * HV_UNITS + u]) {
                    first[(size_t)k * HV_UNITS + u] = s->tsf / GRID;
                    r->shown[u]++;
                }
                if (k > last) last = k;
                in = true;
            } else if (in && last < n - 1 && s->cls != CL_GARBAGE) {
                /* between two frames of the cast: anything else is the stale
                   buffer or a screen showing through */
                int j = i + 1;
                while (j < L->n && L->v[j].cls == s->cls) j++;
                if (j < L->n && L->v[j].cls >= base && L->v[j].cls - base < n) r->flicker[u]++;
            }
        }
    }
    for (int k = 0; k < n; k++) {
        if (c->code[k] != 200) continue;
        /* (rc7) on the direct lane, the due the ingest replied (no type-15) */
        int64_t due = c->direct ? c->due[k] : due_of(c->seq[k]);
        if (due) r->wired++;
        int64_t g_due = due ? (due + GRID - 1) / GRID : 0;
        int64_t mn = INT64_MAX, mx = 0;
        for (int u = 0; u < g_nunits; u++) {
            int64_t g = first[(size_t)k * HV_UNITS + u];
            if (!g) continue;
            if (g < mn) mn = g;
            if (g > mx) mx = g;
            if (due && g == g_due) r->ondue[u]++;
            else r->offdue[u]++;
        }
        if (mx && mx != mn) { r->skew_frames++; if (mx - mn > r->max_skew) r->max_skew = (int)(mx - mn); }
    }
    free(first);
}
static void live_print(const char *tag, live_rep_t *r)
{
    printf("  %s: %d frames accepted by the ingest (%d with a due on the wire)\n", tag, r->posted, r->wired);
    for (int u = 0; u < g_nunits; u++)
        printf("    %-5s shown %3d (on their due line %3d, off %d) garbage %d regress %d "
               "wrong-strip %d stale-between %d\n", k_names[u], r->shown[u], r->ondue[u],
               r->offdue[u], r->garbage[u], r->regress[u], r->wrongstrip[u], r->flicker[u]);
    printf("    frames whose first grid line differs between panels: %d (max %d lines)\n",
           r->skew_frames, r->max_skew);
}
static void drops_print(void)
{
    static const char *k[] = { "", "shape", "clock", "late", "ahead", "sender", "muted",
                               "noring", "full", "dup", "mismatch" };
    for (int u = 0; u < g_nunits; u++) {
        if (!U[u].hv_media_drop) return;
        printf("    %-5s drops:", k_names[u]);
        for (int i = 1; i <= 10; i++) {
            uint32_t d = U[u].hv_media_drop(-i);
            if (d) printf(" %s %u", k[i], d);
        }
        uint32_t rx = 0, door = 0, tx = 0, fl = 0;
        if (U[u].hv_sync_t15) U[u].hv_sync_t15(&rx, &door, &tx, &fl);
        printf(" | t15 rx %u door %u tx %u txfail %u\n", rx, door, tx, fl);
    }
}
static bool live_clean(live_rep_t *r)
{
    bool ok = r->skew_frames == 0;
    for (int u = 0; u < g_nunits; u++)
        ok = ok && !r->garbage[u] && !r->regress[u] && !r->wrongstrip[u] && !r->offdue[u] && !r->flicker[u];
    return ok;
}
static int screen_now(int u)
{
    shown_log_t *L = &g_shown[u];
    return L->n ? L->v[L->n - 1].cls : 0;
}
static const char *cls_name(int c, char *b)
{
    if (c <= CL_PATTERN) sprintf(b, "pattern %d", CL_PATTERN - c);
    else if (c <= CL_SCREEN) sprintf(b, "screen %d", CL_SCREEN - c);
    else if (c == CL_BLACK) sprintf(b, "black");
    else if (c == CL_GARBAGE) sprintf(b, "GARBAGE");
    else sprintf(b, "frame %d", c);
    return b;
}

/* ===================================================== E2E: live video */
/* (rc3) the ingest's own numbers, from its 'media status' */
static void ingest_print(void)
{
    sim_log_clear(0);
    sim_console(0, "media status");
    for (const char *k = sim_log(0); k && *k;) {
        const char *e = strchr(k, '\n');
        int len = e ? (int)(e - k) : (int)strlen(k);
        if (!strncmp(k, "ingest:", 7) || !strncmp(k, "fan-out:", 8) || !strncmp(k, "frames:", 7))
            printf("    %.*s\n", len, k);
        k = e ? e + 1 : NULL;
    }
}
typedef struct { int posted, ok; double taken_fps; double cov[HV_UNITS]; bool clean;
                 uint32_t stalls; } e2e_res_t;   /* (rc4) replies the reply stall held */
/* cast movie m from One at fps; judge: the verdicts (every frame accepted,
   drawn on its due line everywhere, the coverage loss allows), else only
   the numbers, in r */
static void e2e_movie(int n, int dtim, double lb, double lu, double fps, int unicast, movie_t *m,
                      bool judge, e2e_res_t *res)
{
    g_net.dtim = dtim; g_net.loss_b = lb; g_net.loss_u = lu;
    hv_mask_host = !unicast;
    boot(n);
    uint32_t big = 0, tot = 0;
    for (int i = 0; i < m->n; i++) { tot += m->len[i]; if (m->len[i] > big) big = m->len[i]; }
    printf("  %d frames %dx64 @ %.0f fps, %s mean %u B, max %u B (%u fragments)%s\n", m->n,
           m->W, fps, m->enc ? "JPEG" : "RLE", tot / (uint32_t)m->n, big,
           (big + HV_LIVE_FRAG_PAY - 1) / HV_LIVE_FRAG_PAY,
           g_net.air_us ? ", the bench's air" : "");
    int64_t t0 = g_now;
    uint32_t st0 = g_delack_n;
    cast_t *c = cast_start(0, m, fps, 0, m->n, 0);
    cast_wait(c);
    uint32_t stalls = g_delack_n - st0;
    int64_t t_last = g_now;
    sim_run_for(HV_LIVE_DUE_MS * 1000LL + 500000);
    live_rep_t r;
    live_check(c, t0, g_now, &r);
    live_print("live", &r);
    drops_print();
    printf("    wire: %llu type-15 datagrams (%llu broadcast), ENOMEM %llu, lost %llu, mailbox drops %llu\n",
           (unsigned long long)g_ns.t15, (unsigned long long)g_ns.t15_bcast,
           (unsigned long long)g_ns.enomem, (unsigned long long)g_ns.lost,
           (unsigned long long)g_ns.mbox_drop);
#if HV_LVL
    ingest_print();
#endif
    if (stalls)                       /* (rc4) sim.c's reply stall */
        printf("    REPLY STALL: %u of the cast's replies waited %.0f ms for the client's "
               "delayed ACK (no TCP_NODELAY on its socket)\n", stalls, g_delack_us / 1000.0);
    if (res) {
        memset(res, 0, sizeof(*res));
        res->stalls = stalls;
        res->posted = r.posted;
        res->ok = c->ok;
        res->taken_fps = c->t_end > t0 ? c->ok / ((c->t_end - t0) / 1e6) : 0;
        for (int u = 0; u < n; u++) res->cov[u] = r.posted ? (double)r.shown[u] / r.posted : 0;
        res->clean = live_clean(&r);
    }
    if (!judge) return;
    CHECK(c->ok == m->n, "ingest accepted every frame (%d of %d; last refusal: %s)", c->ok, m->n,
          c->refused ? c->last : "-");
    CHECK(live_clean(&r), "every frame drawn appeared on its due grid line on every panel, in "
          "order, from the right strip, never garbage, never a stale buffer between frames");
    for (int u = 0; u < n; u++) {
        double cov = r.posted ? (double)r.shown[u] / r.posted : 0;
        /* a frame of k fragments survives loss p with (1-p)^k; allow half
           the expected misses again for chance */
        double p = unicast ? lu : lb, fr = (double)tot / m->n / HV_LIVE_FRAG_PAY + 1;
        double expect = 1.0, mn = 1.0;
        for (int i = 0; i < (int)fr; i++) expect *= (1 - p);
        mn = u == 0 ? 1.0 : 1.0 - 1.5 * (1.0 - expect);
        CHECK(cov >= mn - 1e-9, "%s drew %.1f%% of the frames (needs >= %.1f%%)", k_names[u],
              100 * cov, 100 * mn);
    }
    if (unicast) CHECK(g_ns.t15_bcast == 0, "fan-out was unicast (%llu broadcast type-15)",
                       (unsigned long long)g_ns.t15_bcast);
    else CHECK(g_ns.t15_bcast == g_ns.t15, "no peer known: every type-15 went by broadcast");
    sim_run(t_last + (HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 600) * 1000LL);
    for (int u = 0; u < n; u++) {
        char b[32];
        CHECK(screen_now(u) == CL_SCREEN - 0, "%s back on its home screen after the lane idled "
              "(shows %s)", k_names[u], cls_name(screen_now(u), b));
    }
}
static void e2e(int n, int dtim, double lb, double lu, double fps, double secs, int unicast,
                int (*cx)(int))
{
    movie_t m;
    memset(&m, 0, sizeof(m));
    movie_make(&m, 64 * n, (int)(fps * secs), 1000, cx);
    e2e_movie(n, dtim, lb, lu, fps, unicast, &m, true, NULL);
}
static void s_e2e_lan2(void) { e2e(2, 0, 0, 0, 10, 12, 1, cx_mixed); }
static void s_e2e_lan3(void) { e2e(3, 0, 0, 0, 10, 12, 1, cx_mixed); }
static void s_e2e_dtim2(void) { e2e(2, 1, 0, 0, 10, 12, 1, cx_mixed); }
static void s_e2e_dtim3_30(void) { e2e(3, 1, 0, 0, 30, 8, 1, cx_light); }
static void s_e2e_bcast_dtim(void) { e2e(2, 1, 0, 0, 10, 12, 0, cx_light); }
static void s_e2e_loss3(void) { e2e(3, 1, 0.05, 0.01, 10, 12, 1, cx_mixed); }
static void s_e2e_heavy(void) { e2e(3, 0, 0, 0, 15, 6, 1, cx_heavy); }
#if HV_LVL
/* (rc3) JPEG frames, quality 90 (the page's and whmcast's default): three
   panels, the AP's DTIM, 30 fps - every frame on every panel, on its line,
   in the colour the panels dither it to */
static void s_e2e_jpeg(void)
{
    movie_t m;
    movie_make_scene(&m, 192, 240, 5000, 1, 90);
    e2e_movie(3, 1, 0, 0, 30, 1, &m, true, NULL);
}
#endif
/* (rc3) THE OWNER'S 2 FPS (21:59), on the bench's air (HV_BENCH_AIR_US):
   the same natural video, 192 x 64, asked at 15 fps - as RLE (rc2's only
   coding, ~4 B a pixel) and, from rc3, as JPEG q90. Each in its own child
   (a fresh fleet). The verdict is on the tree's best coding: the 15 fps
   kept on all three panels, every frame on its line - JPEG from rc3 (RLE
   is the numbers only: it cannot); RLE on a tree before rc3, which fails
   (rc2: ~2 fps, the other panels drop the frames late) */
static void s_bench_air(void)
{
    /* the rows: RLE; JPEG q90 of the scene (grain +-3, ~3.6 KB a frame);
       JPEG q90 of a busier one (grain +-12, ~7 KB - the page's test clip's
       size: 12 datagrams to two peers, 68 ms of this air - 14.6 fps the
       most it carries). Judged: every JPEG row from rc3 (the 15 fps, or
       for the busier one the air's 14.6 less a frame's pacing; every frame
       taken drawn on every panel on its line), the RLE row before it */
    static const struct { int enc, grain; double fps_min; const char *what; } k_rows[3] = {
        { 0, 3, 14.5, "RLE (lossless)" }, { 1, 3, 14.5, "JPEG q90" },
        { 1, 12, 14.0, "JPEG q90, a busier picture" } };
    const int nrow = HV_LVL ? 3 : 1;
    e2e_res_t res[3];
    double kb[3] = { 0, 0, 0 };
    memset(res, 0, sizeof(res));
    for (int k = 0; k < nrow; k++) {
        int fd[2];
        if (pipe(fd)) { g_fail = 1; return; }
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            close(fd[0]);
            g_fail = 0;
            g_net.air_us = HV_BENCH_AIR_US;
            printf("  --- %s\n", k_rows[k].what);
            movie_t m;
            movie_make_scene_g(&m, 192, 150, 6000 + k * 1000, k_rows[k].enc, 90, k_rows[k].grain);
            e2e_res_t r;
            e2e_movie(3, 1, 0, 0, 15, 1, &m, false, &r);
            double tot = 0;
            for (int i = 0; i < m.n; i++) tot += m.len[i];
            if (write(fd[1], &r, sizeof(r)) != (ssize_t)sizeof(r)) g_fail = 1;
            double mk = tot / m.n / 1024;
            if (write(fd[1], &mk, sizeof(mk)) != (ssize_t)sizeof(mk)) g_fail = 1;
            fflush(stdout);
            _exit(g_fail ? 1 : 0);
        }
        close(fd[1]);
        if (read(fd[0], &res[k], sizeof(res[k])) != (ssize_t)sizeof(res[k]) ||
            read(fd[0], &kb[k], sizeof(kb[k])) != (ssize_t)sizeof(kb[k])) g_fail = 1;
        close(fd[0]);
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) g_fail = 1;
    }
    printf("  the bench's air, 15 fps asked:\n");
    for (int k = 0; k < nrow; k++)
        printf("    %-28s %5.1f KB a frame: taken at %4.1f fps, drawn One %3.0f%% Two %3.0f%% Three %3.0f%%\n",
               k_rows[k].what, kb[k], res[k].taken_fps, 100 * res[k].cov[0], 100 * res[k].cov[1],
               100 * res[k].cov[2]);
    for (int k = nrow == 1 ? 0 : 1; k < nrow; k++) {
        const e2e_res_t *b = &res[k];
        CHECK(b->taken_fps >= k_rows[k].fps_min && b->cov[0] >= 1.0 && b->cov[1] >= 1.0 &&
              b->cov[2] >= 1.0 && b->clean,
              "%s: %.1f fps taken of the 15 asked (needs %.1f), every frame taken on every panel on "
              "its line (Two %.0f%%, Three %.0f%%)", k_rows[k].what, b->taken_fps,
              k_rows[k].fps_min, 100 * b->cov[1], 100 * b->cov[2]);
    }
    /* (rc4) the RLE row: what it takes (~2 fps) reaches the other panels in
       time - rc4's TCP_NODELAY took away the reply stall that had let the
       Wi-Fi queue's tail drain before the next frame's fan-out: 95% -> 16%
       until http_svc.c's rle_air_tail */
    if (nrow == 3)
        CHECK(res[0].cov[1] >= 0.9 && res[0].cov[2] >= 0.9, "RLE (lossless): the frames taken "
              "reach the other panels in time (Two %.0f%%, Three %.0f%%; needs 90%%)",
              100 * res[0].cov[1], 100 * res[0].cov[2]);
}

#if HV_LVL
/* (rc4) THE REPLY STALL (http_svc.c's stream_nodelay): esp_http_server
   writes a reply in pieces, and without TCP_NODELAY Nagle holds the tail
   for the client's delayed ACK (sim.c: 40 ms, Linux's floor) - the owner's
   rc3 bench cast ~6 fps at any frame size. Small JPEG frames at the 30 fps
   ceiling, two panels, a plain LAN: every frame taken, none of the replies
   held. rc3's tree: 15 fps taken, every reply held */
static void s_reply_stall(void)
{
    movie_t m;
    movie_make_scene(&m, 128, 60, 7000, 1, 90);
    e2e_res_t r;
    e2e_movie(2, 0, 0, 0, 30, 1, &m, false, &r);
    printf("  30 fps asked: %.1f fps taken, %u of %d replies held by the stall\n", r.taken_fps,
           r.stalls, r.ok);
    CHECK(r.stalls == 0, "no reply waited for the client's delayed ACK (%u did)", r.stalls);
    CHECK(r.taken_fps >= 29.0 && r.cov[0] >= 1.0 && r.cov[1] >= 1.0 && r.clean,
          "30 fps asked, %.1f taken (needs 29), every frame on both panels on its line "
          "(One %.0f%%, Two %.0f%%)", r.taken_fps, 100 * r.cov[0], 100 * r.cov[1]);
}
#endif

#if HV_SND
/* ====================================== (rc4) THE LIVE LANE'S SOUND
   POST /stream/audio on the ingest, the type-20 fan-out, the door, the
   gate - each panel's player is a stub that records what it was handed
   (stubs.c; the player itself: tools/modea/run_live_harness.sh). */
/* a bundle of npk packets framed as Opus - TOC 0xFC: CELT, 20 ms, stereo,
   one frame - len bytes each, the bytes from its index */
static int snd_bundle(uint8_t *b, int64_t idx, int npk, int len)
{
    int off = 0;
    for (int k = 0; k < npk; k++) {
        b[off] = (uint8_t)len; b[off + 1] = (uint8_t)(len >> 8);
        b[off + 2] = 0xFC;
        for (int i = 1; i < len; i++) b[off + 2 + i] = (uint8_t)((idx / 960 + k) * 31 + i * 7);
        off += 2 + len;
    }
    return off;
}
/* (rc7) x: more of the query - "&direct=1", or a direct bundle's
   "&due=<tsf>&via=<ingest>" */
static int snd_post_x(int u, uint32_t ip, uint32_t sid, int64_t s0, int64_t pts_us, int npk,
                      const uint8_t *b, int len, const char *x, char *resp, size_t rn)
{
    char uri[224];
    snprintf(uri, sizeof(uri), "/stream/audio?sid=%u&s=%lld&pts=%lld&n=%d&skip=312%s", sid,
             (long long)s0, (long long)pts_us, npk, x);
    return sim_http(u, METHOD_POST, uri, b, (size_t)len, ip, resp, rn);
}
static int snd_post(int u, uint32_t ip, uint32_t sid, int64_t s0, int64_t pts_us, int npk,
                    const uint8_t *b, int len, char *resp, size_t rn)
{
    return snd_post_x(u, ip, sid, s0, pts_us, npk, b, len, "", resp, rn);
}
/* the page's sound: bundle j (5 packets, 100 ms) carries pts j * 100 ms on
   the cast's clock (t0: its first frame's post), and goes 20 ms after its
   last sample (the encoder) */
typedef struct {
    int unit; uint32_t ip, sid; int nb, plen; cast_t *c; int64_t t0;
    int ok, late, codes[600]; char last[200]; bool done;
    /* (rc7) the direct lane: &direct=1, each bundle's due (the reply's
       TSF), on_ok(ctx, j) for each one taken */
    int direct;
    int64_t *due;
    void (*on_ok)(void *ctx, int j);
    void *ctx;
    int npk;                              /* (rc7) packets a bundle (0: 5) */
} lasnd_t;
static void la_snd_task(void *arg)
{
    lasnd_t *a = arg;
    while (a->c && !a->c->post_t[0]) sim_sleep(1000);
    a->t0 = a->c ? a->c->post_t[0] : g_now;
    static uint8_t b[10 * 1300];
    const int np = a->npk ? a->npk : 5;      /* (rc7) rc6's page packs 8 at 128 kbps */
    for (int j = 0; j < a->nb; j++) {
        int64_t at = a->t0 + (int64_t)(j + 1) * np * 20000 + 20000;
        if (at > g_now) sim_sleep(at - g_now);
        int n = snd_bundle(b, (int64_t)j * np * 960, np, a->plen);
        char r[220];
        stall_wait(a->unit);                  /* (rc9) */
        int st = snd_post_x(a->unit, a->ip, a->sid, (int64_t)j * np * 960, (int64_t)j * np * 20000,
                            np, b, n, a->direct ? "&direct=1" : "", r, sizeof(r));
        if (st >= 0 && st < 600) a->codes[st]++;
        if (st == 200 && a->direct) {         /* (rc7) the ingest's due, a TSF */
            const char *t = strstr(r, "; tsf ");
            a->due[j] = t ? strtoll(t + 6, NULL, 10) : 0;
        }
        if (st == 200 && a->on_ok) a->on_ok(a->ctx, j);
        if (st == 200) a->ok++;
        else { if (strstr(r, "late")) a->late++; snprintf(a->last, sizeof(a->last), "%d %s", st, r); }
    }
    a->done = true;
}
static lasnd_t *g_wait_lasnd;
static bool la_snd_done(void) { return g_wait_lasnd->done; }
/* the sound's due for input time pts_us, from what panel u was handed: the
   packet holding it, plus the samples into it */
static bool la_due_at(int u, int64_t pts_us, int64_t *due)
{
    int64_t idx = pts_us * 48 / 1000;
    for (int i = 0; i < g_nla[u]; i++) {
        la_rec_t *r = &g_la[u][i];
        if (r->gate == 0 && idx >= r->idx && idx < r->idx + 960) {
            *due = r->due + (idx - r->idx) * 1000000LL / 48000;
            return true;
        }
    }
    return false;
}
/* a cast of frames with the sound beside it, on air_us (0: plain LAN) */
static void snd_cast(int enc, int64_t air_us, int fps, int secs, const char *what, int judge)
{
    g_net.air_us = air_us;
    g_net.dtim = 1;
    boot(3);
    sim_la_clear();
    movie_t m;
    if (enc) movie_make_scene(&m, 192, fps * secs, 7000, 1, 90);
    else movie_make(&m, 192, fps * secs, 7000, cx_heavy);
    uint32_t tx0[3], rx0[3], d0[3], f0[3], q0[3];
    for (int u = 0; u < 3; u++) U[u].hv_sync_t20(&rx0[u], &d0[u], &tx0[u], &f0[u], &q0[u]);
    int64_t tc0 = g_now;
    cast_t *c = cast_start(0, &m, fps, 0, m.n, 0);
    lasnd_t *a = calloc(1, sizeof(*a));
    a->unit = 0; a->ip = c->client_ip; a->sid = 0xC0FFEE; a->nb = secs * 10 - 1; a->plen = 320;
    a->c = c;
    sim_spawn("sound", la_snd_task, a);
    cast_wait(c);
    g_wait_lasnd = a;
    sim_run_until(la_snd_done, 60000000LL);
    sim_run_for(HV_LIVE_DUE_MS * 1000LL + 400000);
    int npk = a->ok * 5;
    printf("  --- %s: %d frames %s at %d fps, %d bundles of sound (5 x 20 ms, %d B packets)\n", what,
           c->ok, enc ? "JPEG q90" : "RLE", fps, a->nb, a->plen);
    printf("    the sound: %d taken, %d refused late (last refusal: %s)\n", a->ok, a->late,
           a->ok == a->nb ? "-" : a->last);
    int got[3] = { 0, 0, 0 }, same = 0, nsame = 0;
    int64_t lead_min[3] = { INT64_MAX, INT64_MAX, INT64_MAX }, hop_max = 0;
    for (int u = 0; u < 3; u++)
        for (int i = 0; i < g_nla[u]; i++) {
            la_rec_t *r = &g_la[u][i];
            if (r->gate || r->sid != a->sid) continue;
            got[u]++;
            int64_t lead = r->due - sim_tsf(u) + (g_now - r->t);   /* due - arrival (TSF ~ sim) */
            if (lead < lead_min[u]) lead_min[u] = lead;
            if (u) {                                  /* the same packet on One */
                for (int k = 0; k < g_nla[0]; k++) {
                    la_rec_t *o = &g_la[0][k];
                    if (o->idx != r->idx || o->sid != r->sid) continue;
                    nsame++;
                    same += o->due == r->due && o->h == r->h;
                    if (r->t - o->t > hop_max) hop_max = r->t - o->t;
                    break;
                }
            }
        }
    uint32_t tx1 = 0, rx1[3], d1[3], f1, q1 = 0, txu, qu;
    for (int u = 0; u < 3; u++) {
        U[u].hv_sync_t20(&rx1[u], &d1[u], &txu, &f1, &qu);
        if (!u) { tx1 = txu; q1 = qu; }
    }
    printf("    handed to the players: One %d, Two %d, Three %d packets; the same bytes and due as "
           "One's: %d of %d; One -> the others: at most %.1f ms\n", got[0], got[1], got[2], same,
           nsame, hop_max / 1000.0);
    printf("    due - arrival, the least: One %.0f ms, Two %.0f ms, Three %.0f ms; type-20 on the "
           "wire: %u sent, %u door drops (Two %u, Three %u), %u not queued\n",
           lead_min[0] / 1000.0, lead_min[1] / 1000.0, lead_min[2] / 1000.0, tx1 - tx0[0],
           (d1[1] - d0[1]) + (d1[2] - d0[2]), d1[1] - d0[1], d1[2] - d0[2], q1 - q0[0]);
    /* the frames and the sound on one clock: the frame with pts P and the
       sound's sample at P are due at one instant */
    int nav = 0, avok = 0;
    int64_t avw = 0;
    for (int k = 0; k < c->n; k++) {
        if (c->code[k] != 200 || !c->seq[k]) continue;
        int64_t fd = 0;
        for (int i = 0; i < g_nt15; i++) if (g_t15[i].seq == c->seq[k]) { fd = g_t15[i].due; break; }
        int64_t ad;
        uint32_t pts = (uint32_t)(k * 1000.0 / fps);
        if (!fd || !la_due_at(1, (int64_t)pts * 1000, &ad)) continue;
        nav++;
        int64_t d = ad > fd ? ad - fd : fd - ad;
        if (d > avw) avw = d;
        avok += d <= 1;
    }
    printf("    a frame and the sound of its instant: %d of %d due together (the widest gap %lld us)\n",
           avok, nav, (long long)avw);
    live_rep_t lr;
    live_check(c, tc0, g_now, &lr);
    live_print("the frames, with the sound beside them", &lr);
    double fps_taken = c->t_end > tc0 ? c->ok / ((c->t_end - tc0) / 1e6) : 0;
    if (!judge) return;
    CHECK(a->ok == a->nb && a->late == 0, "%s: every bundle of sound taken (%d of %d)", what, a->ok, a->nb);
    CHECK(fps_taken >= fps - 0.5 && live_clean(&lr) && lr.shown[1] == lr.posted &&
          lr.shown[2] == lr.posted, "%s: the frames unharmed - %.1f fps taken of %d, every one on "
          "every panel on its line (%d, %d of %d)", what, fps_taken, fps, lr.shown[1], lr.shown[2],
          lr.posted);
    CHECK(got[0] == npk && got[1] == npk && got[2] == npk && same == nsame && nsame == 2 * npk,
          "%s: every packet handed to every panel's player, the same bytes and due everywhere",
          what);
    CHECK(lead_min[1] >= 150000 && lead_min[2] >= 150000 && hop_max <= 50000,
          "%s: the sound reaches the other panels at least 150 ms before it is due, at most 50 ms "
          "after One has it (%.0f / %.0f ms ahead; %.1f ms)", what, lead_min[1] / 1000.0,
          lead_min[2] / 1000.0, hop_max / 1000.0);
    CHECK(nav > c->ok / 2 && avok == nav, "%s: a frame and the sound of its instant due at one "
          "instant (%d of %d)", what, avok, nav);
    CHECK(d1[1] == d0[1] && d1[2] == d0[2], "%s: no type-20 refused at a door", what);
}
static void s_sound(void) { snd_cast(1, 0, 15, 6, "JPEG frames + sound, plain LAN", 1); }
static void s_sound_air(void)
{
    snd_cast(1, HV_BENCH_AIR_US, 15, 6, "JPEG frames + sound, the bench's air", 1);
}
/* the refusals at the ingest, the door and the gate */
static void s_sound_refuse(void)
{
    boot(3);
    sim_run_for(6000000);
    sim_la_clear();
    const uint32_t ip = htonl(0xC0A80132u), ip2 = htonl(0xC0A80144u);
    static uint8_t b[12 * 1300];
    char r[240];
    int n = snd_bundle(b, 0, 5, 300);
    /* sound alone anchors the lane */
    int st = snd_post(0, ip, 7, 0, 0, 5, b, n, r, sizeof(r));
    CHECK(st == 200 && strstr(r, "ok sound 5 packets, due +4"), "sound alone: taken, due ~400 ms "
          "out ('%s')", r);
    sim_run_for(100000);
    n = snd_bundle(b, 4800, 5, 300);
    st = snd_post(0, ip, 7, 4800, 100000, 5, b, n, r, sizeof(r));
    CHECK(st == 200, "...the next bundle too ('%s')", r);
    struct { const char *what, *q; int npk, len, auth, want; } c[] = {
        { "no token",                    "sid=7&s=9600&pts=200000&n=5&skip=312", 5, 300, 0, 401 },
        { "sid missing",                 "s=9600&pts=200000&n=5&skip=312",       5, 300, 1, 400 },
        { "s missing",                   "sid=7&pts=200000&n=5&skip=312",        5, 300, 1, 400 },
        { "pts missing",                 "sid=7&s=9600&n=5&skip=312",            5, 300, 1, 400 },
        { "n 0",                         "sid=7&s=9600&pts=200000&n=0",          5, 300, 1, 400 },
        { "n 11",                        "sid=7&s=9600&pts=200000&n=11",        11, 100, 1, 400 },
        { "skip 2001",                   "sid=7&s=9600&pts=200000&n=5&skip=2001", 5, 300, 1, 400 },
        { "n says 4, the body holds 5",  "sid=7&s=9600&pts=200000&n=4&skip=312", 5, 300, 1, 400 },
        { "over the size bound",         "sid=7&s=9600&pts=200000&n=10&skip=312", 10, 1290, 1, 413 },
    };
    for (unsigned k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
        int bn = snd_bundle(b, 9600, c[k].npk, c[k].len);
        char uri[200];
        snprintf(uri, sizeof(uri), "/stream/audio?%s", c[k].q);
        sim_http_auth(c[k].auth ? "auto" : "");
        st = sim_http(0, METHOD_POST, uri, b, (size_t)bn, ip, r, sizeof(r));
        sim_http_auth("auto");
        CHECK(st == c[k].want, "%-28s -> %d (want %d): '%.70s'", c[k].what, st, c[k].want, r);
    }
    /* a 10 ms packet in the bundle: not the lane's */
    n = snd_bundle(b, 9600, 5, 300);
    b[2 + 302 * 2] = (uint8_t)((30 << 3) | 4);       /* packet 3: CELT 10 ms */
    st = snd_post(0, ip, 7, 9600, 200000, 5, b, n, r, sizeof(r));
    CHECK(st == 400 && strstr(r, "20 ms"), "a 10 ms packet in the bundle -> 400 ('%.60s')", r);
    /* another client while this one casts */
    n = snd_bundle(b, 9600, 5, 300);
    st = snd_post(0, ip2, 9, 9600, 200000, 5, b, n, r, sizeof(r));
    CHECK(st == 409 && strstr(r, "another client"), "another client meanwhile -> 409 ('%.60s')", r);
    /* the sound's pts 1.9 s past its last (100 ms): a jump - re-anchored */
    n = snd_bundle(b, 96000, 5, 300);
    st = snd_post(0, ip, 7, 96000, 2000000, 5, b, n, r, sizeof(r));
    CHECK(st == 200 && strstr(r, "due +4"), "a pts 1.9 s ahead re-anchors (a jump), taken, due "
          "~400 ms out ('%.60s')", r);
    /* LATE: a frame anchors a fresh lane at pts 1000 ms; while frames come
       the sound is not held to the window, so a first bundle captured
       350 ms before that frame is due ~50 ms out - under the 60 ms floor,
       it would be concealed everywhere: 503 */
    sim_run_for((HV_LIVE_IDLE_MS + 500) * 1000LL);
    {
        movie_t mf;
        movie_make(&mf, 192, 2, 7300, cx_light);
        char fu[96];
        snprintf(fu, sizeof(fu), "/stream/frame?w=192&h=64&pts=1000");
        st = sim_http(0, METHOD_POST, fu, mf.rle[0], mf.len[0], ip, r, sizeof(r));
        CHECK(st == 200, "a frame at pts 1000 ms anchors the lane ('%.50s')", r);
        n = snd_bundle(b, 0, 5, 300);
        st = snd_post(0, ip, 0x1A7E, 0, 650000, 5, b, n, r, sizeof(r));
        CHECK(st == 503 && strstr(r, "late") && strstr(r, "under 60 ms"),
              "sound due under 60 ms out (captured 350 ms before the frame) -> 503 late ('%.80s')", r);
        n = snd_bundle(b, 4800, 5, 300);
        st = snd_post(0, ip, 0x1A7E, 4800, 1000000, 5, b, n, r, sizeof(r));
        CHECK(st == 200 && strstr(r, "due +3"), "...the bundle of the frame's own instant: due with "
              "it, ~390 ms out ('%.60s')", r);
    }
    /* the door on Two: sealed and not, every shape */
    sim_run_for((HV_LIVE_IDLE_MS + 500) * 1000LL);
    uint32_t evil = htonl(0xC0A80163u);
    struct { const char *what; int lver, npk, plen_d, cut, seal, badpkt; } d[] = {
        { "unsealed (keyed: refused)",          1, 3, 0, 0, 0, 0 },
        { "layout 2",                           2, 3, 0, 0, 1, 0 },
        { "npk 0",                              1, 0, 0, 0, 1, 0 },
        { "npk 11",                             1, 11, 0, 0, 1, 0 },
        { "plen says 4 B more than it carries", 1, 3, 4, 0, 1, 0 },
        { "3 B cut off the end",                1, 3, 0, 3, 1, 0 },
        { "a 10 ms packet inside",              1, 3, 0, 0, 1, 1 },
        { "bad seal tag",                       1, 3, 0, 0, 2, 0 },
    };
    for (unsigned k = 0; k < sizeof(d) / sizeof(d[0]); k++) {
        uint8_t g[1600];
        memset(g, 0, 48);
        memcpy(g, "WHML", 4); g[4] = 2; g[5] = 20; g[6] = (uint8_t)d[k].lver; g[7] = (uint8_t)d[k].npk;
        strncpy((char *)g + 8, "Mallory", 16);
        uint32_t sid = 0xBAD; uint16_t skip = 312;
        int pn = snd_bundle(g + 48, 0, d[k].npk > 0 && d[k].npk <= 3 ? d[k].npk : 3, 200);
        if (d[k].badpkt) g[48 + 2] = (uint8_t)((30 << 3) | 4);
        uint16_t plen = (uint16_t)(pn + d[k].plen_d);
        int64_t idx = 0, due = sim_tsf(1) + 300000;
        memcpy(g + 24, &sid, 4); memcpy(g + 28, &skip, 2); memcpy(g + 30, &plen, 2);
        memcpy(g + 32, &idx, 8); memcpy(g + 40, &due, 8);
        int nn = 48 + pn;
        if (d[k].seal == 1) nn = U[0].hv_sync_seal(g, nn);
        if (d[k].seal == 2) { memset(g + nn, 0xA5, 16); nn += 16; }
        nn -= d[k].cut;
        uint32_t rx0, d0, t0, f0, q0, rx1, d1;
        U[1].hv_sync_t20(&rx0, &d0, &t0, &f0, &q0);
        int la0 = g_nla[1];
        sim_inject(1, evil, g, nn);
        sim_run_for(50000);
        U[1].hv_sync_t20(&rx1, &d1, &t0, &f0, &q0);
        CHECK(d1 == d0 + 1 && rx1 == rx0 && g_nla[1] == la0, "type-20 %-34s refused at the door", d[k].what);
    }
    /* control: the same sealed and whole is handed to Two's player */
    {
        uint8_t g[1600];
        memset(g, 0, 48);
        memcpy(g, "WHML", 4); g[4] = 2; g[5] = 20; g[6] = 1; g[7] = 3;
        strncpy((char *)g + 8, "Mallory", 16);
        uint32_t sid = 0xBAD; uint16_t skip = 312;
        int pn = snd_bundle(g + 48, 0, 3, 200);
        uint16_t plen = (uint16_t)pn;
        int64_t idx = 0, due = sim_tsf(1) + 300000;
        memcpy(g + 24, &sid, 4); memcpy(g + 28, &skip, 2); memcpy(g + 30, &plen, 2);
        memcpy(g + 32, &idx, 8); memcpy(g + 40, &due, 8);
        int nn = U[0].hv_sync_seal(g, 48 + pn);
        int la0 = g_nla[1];
        sim_inject(1, evil, g, nn);
        sim_run_for(50000);
        CHECK(g_nla[1] == la0 + 3 && g_la[1][la0].gate == 0,
              "control: the same, sealed and whole, is handed to Two's player (the lane idle: taken)");
    }
    /* the gate: One casts; a sealed bundle from another sender (higher
       name) is refused on Two; 'media stop' on Two refuses One's too */
    movie_t m;
    movie_make_scene(&m, 192, 45, 7100, 1, 90);
    cast_t *cc = cast_start(0, &m, 15, 0, m.n, 0);
    lasnd_t *a = calloc(1, sizeof(*a));
    a->unit = 0; a->ip = cc->client_ip; a->sid = 0x51; a->nb = 25; a->plen = 300; a->c = cc;
    sim_spawn("sound", la_snd_task, a);
    sim_run_for(1000000);
    {
        uint8_t g[1600];
        memset(g, 0, 48);
        memcpy(g, "WHML", 4); g[4] = 2; g[5] = 20; g[6] = 1; g[7] = 3;
        strncpy((char *)g + 8, "Zed", 16);
        uint32_t sid = 0x2ED; uint16_t skip = 312;
        int pn = snd_bundle(g + 48, 0, 3, 200);
        uint16_t plen = (uint16_t)pn;
        int64_t idx = 0, due = sim_tsf(1) + 300000;
        memcpy(g + 24, &sid, 4); memcpy(g + 28, &skip, 2); memcpy(g + 30, &plen, 2);
        memcpy(g + 32, &idx, 8); memcpy(g + 40, &due, 8);
        int nn = U[0].hv_sync_seal(g, 48 + pn);
        int la0 = g_nla[1];
        sim_inject(1, evil, g, nn);
        sim_run_for(50000);
        int zed = 0, zgate = 99;
        for (int i = la0; i < g_nla[1]; i++)
            if (!strcmp(g_la[1][i].from, "Zed")) { zed++; zgate = g_la[1][i].gate; }
        CHECK(zed == 3 && zgate == HV_LV_E_SENDER,
              "while One casts, another sender's sound is refused on Two by the lane's rule "
              "(%d packets, gate %d)", zed, zgate);
    }
    sim_console(1, "media stop");
    int la1 = g_nla[1];
    sim_run_for(800000);
    int muted = 0, taken = 0;
    for (int i = la1; i < g_nla[1]; i++) { muted += g_la[1][i].gate == HV_LV_E_MUTED; taken += g_la[1][i].gate == 0; }
    CHECK(muted > 0 && taken == 0, "'media stop' on Two: One's sound refused there too (%d muted, %d taken)",
          muted, taken);
    cast_wait(cc);
    g_wait_lasnd = a;
    sim_run_until(la_snd_done, 30000000LL);
}

/* ==================================== (0.76.0-rc7) THE DIRECT LANE
   The owner: "Can we do the fan-out ourselves and send each frame data
   directly to each panel rather than relaying it through the anchor?"
   whmcast's way (tools/whmcast.py, Member/Fleet): each frame to the ingest
   with &direct=1 - it stamps the due, takes its own copy, sends nothing on
   and replies the due as a TSF and the seq - then to Two and Three with
   &due=<tsf>&via=One&seq=<seq>, a connection and a queue each, at most 2
   frames behind (FRAMES_BEHIND; the sound 8 bundles, SOUND_BEHIND) - the
   oldest dropped past that. On the bench's measured air (a panel's
   datagram 5.7 ms) with the upload the bench measured (rc5's 'media
   status': a 9.6 KB frame in 20-26 ms - here 3 ms a 1460 B piece at the
   panel, 0.4 ms of it on the AP's air, which the datagrams share): rc6's
   relay and rc7's direct lane, 20 fps asked of JPEG frames heavier than the
   bench's (11.3 KB), the sound beside (rc6's packing: 8 packets, 160 ms, a
   POST); and the direct lane at 30, the panels' ceiling. Each in its own
   child; the direct lane judged at 20 (30: the numbers). */
#define DL_FB 2                          /* whmcast's FRAMES_BEHIND */
#define DL_SB 8                          /* and SOUND_BEHIND */
typedef struct {
    int u; cast_t *c; lasnd_t *a;
    int fq[DL_FB], fqn, sq[DL_SB], sqn;
    int f_ok, f_late, f_bad, f_drop, s_ok, s_late, s_bad, s_drop;
    char last[200];
    bool f_done, s_done;
} dl_mb_t;
static dl_mb_t g_dl[HV_UNITS];
static int g_ndl;
static void dl_frame_ok(void *ctx, int k)
{
    (void)ctx;
    for (int i = 0; i < g_ndl; i++) {
        dl_mb_t *b = &g_dl[i];
        if (b->fqn == DL_FB) { memmove(b->fq, b->fq + 1, sizeof(int) * (DL_FB - 1)); b->fqn--; b->f_drop++; }
        b->fq[b->fqn++] = k;
    }
}
static void dl_sound_ok(void *ctx, int j)
{
    (void)ctx;
    for (int i = 0; i < g_ndl; i++) {
        dl_mb_t *b = &g_dl[i];
        if (b->sqn == DL_SB) { memmove(b->sq, b->sq + 1, sizeof(int) * (DL_SB - 1)); b->sqn--; b->s_drop++; }
        b->sq[b->sqn++] = j;
    }
}
static void dl_count(dl_mb_t *b, int st, const char *r, int *ok, int *late, int *bad)
{
    if (st == 200) { (*ok)++; return; }
    if (st == 503 && !strncmp(r, "late", 4)) (*late)++;
    else (*bad)++;
    snprintf(b->last, sizeof(b->last), "%d %s", st, r);
}
static void dl_frames_task(void *arg)               /* whmcast's Member.run("frame") */
{
    dl_mb_t *b = arg;
    cast_t *c = b->c;
    for (;;) {
        if (!b->fqn) {
            if (c->done) break;
            sim_sleep(200);
            continue;
        }
        int k = b->fq[0];
        memmove(b->fq, b->fq + 1, sizeof(int) * (DL_FB - 1));
        b->fqn--;
        movie_t *m = c->m;
        int f = c->first + k;
        uint32_t pts = c->pts0 + (uint32_t)(k * 1000.0 / c->fps);
        char uri[224], r[200];
        const uint8_t *body = m->rle[f % m->n];
        uint32_t blen = m->len[f % m->n];
        int sw = m->W;
        char sx[24] = "";
        if (c->strips) {               /* (rc8) this panel's own strip */
            sw = m->W - 64 * b->u < 64 ? m->W - 64 * b->u : 64;
            snprintf(sx, sizeof(sx), "&x=%d", 64 * b->u);
            body = m->srle[(f % m->n) * m->ns + b->u];
            blen = m->slen[(f % m->n) * m->ns + b->u];
        }
        snprintf(uri, sizeof(uri), "/stream/frame?w=%d&h=64&pts=%u%s%s&due=%lld&via=%s&seq=%u", sw,
                 pts, m->enc ? "&e=jpeg" : "", sx, (long long)c->due[k], k_names[c->unit], c->seq[k]);
        int st = sim_http(b->u, METHOD_POST, uri, body, blen, c->client_ip, r, sizeof(r));
        dl_count(b, st, r, &b->f_ok, &b->f_late, &b->f_bad);
    }
    b->f_done = true;
}
static void dl_sound_task(void *arg)                /* and Member.run("sound") */
{
    dl_mb_t *b = arg;
    lasnd_t *a = b->a;
    static uint8_t bb[HV_UNITS][10 * 1300];
    const int np = a->npk ? a->npk : 5;
    for (;;) {
        if (!b->sqn) {
            if (a->done) break;
            sim_sleep(200);
            continue;
        }
        int j = b->sq[0];
        memmove(b->sq, b->sq + 1, sizeof(int) * (DL_SB - 1));
        b->sqn--;
        int n = snd_bundle(bb[b->u], (int64_t)j * np * 960, np, a->plen);
        char x[64], r[220];
        snprintf(x, sizeof(x), "&due=%lld&via=%s", (long long)a->due[j], k_names[a->unit]);
        int st = snd_post_x(b->u, a->ip, a->sid, (int64_t)j * np * 960, (int64_t)j * np * 20000, np,
                            bb[b->u], n, x, r, sizeof(r));
        dl_count(b, st, r, &b->s_ok, &b->s_late, &b->s_bad);
    }
    b->s_done = true;
}
static bool dl_all_done(void)
{
    for (int i = 0; i < g_ndl; i++) if (!g_dl[i].f_done || !g_dl[i].s_done) return false;
    return g_wait_lasnd->done;
}
typedef struct {
    double kb, taken_fps;
    int posted, shown[HV_UNITS], clean, peers_ok;
    uint32_t t15, t20;
    int snd_nb, snd_ok, got[HV_UNITS], same, nsame, nav, avok;
    int f_late, f_bad, f_drop, s_late, s_bad, s_drop;
    int dir_in[HV_UNITS], dir_n, fan_line, refusals_ok, refusals_n;
    double skb;                   /* (rc8) a strip's mean KB */
    int http_status;              /* (rc8) GET /stream/status: Two's counters */
} dl_res_t;
static int dl_status_has(int u, const char *w)
{
    sim_log_clear(u);
    sim_console(u, "media status");
    return strstr(sim_log(u), w) != NULL;
}
/* direct: 0 relayed, 1 the direct lane (whole frames), (rc8) 2 the direct
   lane with each panel its own strip */
static void dl_row(int direct, double fps, int secs, dl_res_t *res)
{
    const int strips = direct == 2;
    memset(res, 0, sizeof(*res));
    g_net.air_us = HV_BENCH_AIR_US;
    g_net.dtim = 1;
    hv_recv_us = 3000;
    hv_recv_air_us = 400;
    boot(3);
    sim_la_clear();
    if (direct) {                        /* whmcast's probe: GET /stream/peers */
        static char pr[1024];
        int st = sim_http(0, METHOD_GET, "/stream/peers", NULL, 0, htonl(0xC0A80132u), pr, sizeof(pr));
        char want[64];
        int has = 0;
        for (int u = 1; u < 3; u++) {
            uint32_t ip = ntohl(hv_ip(u));
            snprintf(want, sizeof(want), "peer %s %u.%u.%u.%u ", k_names[u], ip >> 24, (ip >> 16) & 255,
                     (ip >> 8) & 255, ip & 255);
            has += strstr(pr, want) != NULL;
        }
        res->peers_ok = st == 200 && !strncmp(pr, "me One\nfw ", 10) && has == 2;
        if (!res->peers_ok) printf("    GET /stream/peers on One: %d\n%s\n", st, pr);
        /* what a member refuses: a via that is no panel it hears, a frame
           without its seq, direct=1 beside a due. (rc9) Its own name it
           takes: a sender that stamps the dues names the lane after a
           panel, and that panel takes its own frames that way too */
        static const struct { const char *q; int code; const char *say; } k_bad[] = {
            { "&due=%lld&via=Zed&seq=7", 409, "via names no panel" },
            { "&due=%lld&via=Two&seq=7", 200, "direct, via Two" },
            { "&due=%lld&via=One", 400, "takes due" },
            { "&due=%lld&via=One&seq=7&direct=1", 400, "takes due" },
            { "&due=%lld&via=O%%20ne&seq=7", 400, "takes due" } };
        static uint8_t px[64 * 64 * 4];
        int pl = 0;
        for (int i = 0; i < 64 * 64; i++) { px[pl++] = 1; px[pl++] = 0; px[pl++] = 0; px[pl++] = 0; }
        for (size_t i = 0; i < sizeof(k_bad) / sizeof(k_bad[0]); i++) {
            char uri[224], x[96], r[200];
            snprintf(x, sizeof(x), k_bad[i].q, (long long)(sim_tsf(1) + 300000));
            snprintf(uri, sizeof(uri), "/stream/frame?w=64&h=64&pts=0%s", x);
            int c = sim_http(1, METHOD_POST, uri, px, (size_t)pl, htonl(0xC0A80132u), r, sizeof(r));
            bool ok = c == k_bad[i].code && strstr(r, k_bad[i].say);
            res->refusals_ok += ok;
            if (!ok) printf("    Two, %s: %d %s\n", x, c, r);
        }
        res->refusals_n = (int)(sizeof(k_bad) / sizeof(k_bad[0]));
        if (strips) {   /* (rc8) the strips' refusals, at One and at Two */
            static const struct { int u; const char *q; int code; const char *say; } k_sb[] = {
                { 0, "&x=64&direct=1", 409, "strip mismatch" },          /* Two's columns, to One */
                { 1, "&x=0&due=%lld&via=One&seq=9", 409, "strip mismatch" },
                { 0, "&x=0", 400, "only on the direct lane" },           /* a strip on the relay */
                { 0, "&x=480&direct=1", 400, "must be 0.." },            /* past the widest canvas */
                { 0, "&x=z&direct=1", 400, "must be 0.." } };
            for (size_t i = 0; i < sizeof(k_sb) / sizeof(k_sb[0]); i++) {
                char uri[224], x[96], r[200];
                snprintf(x, sizeof(x), k_sb[i].q, (long long)(sim_tsf(1) + 300000));
                snprintf(uri, sizeof(uri), "/stream/frame?w=64&h=64&pts=0%s", x);
                int c = sim_http(k_sb[i].u, METHOD_POST, uri, px, (size_t)pl, htonl(0xC0A80132u), r,
                                 sizeof(r));
                bool ok = c == k_sb[i].code && strstr(r, k_sb[i].say);
                res->refusals_ok += ok;
                if (!ok) printf("    %s, %s: %d %s\n", k_names[k_sb[i].u], x, c, r);
            }
            res->refusals_n += (int)(sizeof(k_sb) / sizeof(k_sb[0]));
        }
    }
    movie_t m;
    movie_make_scene_g(&m, 192, (int)(fps * secs), 9000, 1, 90, 24);
    double tot = 0;
    for (int i = 0; i < m.n; i++) tot += m.len[i];
    res->kb = tot / m.n / 1024;
    if (m.ns) {                   /* (rc8) */
        double st = 0;
        for (int i = 0; i < m.n * m.ns; i++) st += m.slen[i];
        res->skb = st / (m.n * m.ns) / 1024;
    }
    uint32_t tx0[3], rx0[3], d0[3], f0[3], q0[3];
    for (int u = 0; u < 3; u++) U[u].hv_sync_t20(&rx0[u], &d0[u], &tx0[u], &f0[u], &q0[u]);
    uint64_t t15_0 = g_ns.t15;
    int64_t tc0 = g_now;
    cast_t *c = cast_make(0, &m, fps, 0, m.n, 0);
    lasnd_t *a = calloc(1, sizeof(*a));
    a->unit = 0; a->ip = c->client_ip; a->sid = 0xD1EC7; a->plen = 320;
    a->npk = 8;                          /* rc6's packing at 128 kbps: 160 ms a POST */
    a->nb = secs * 1000 / (a->npk * 20) - 1;
    a->c = c;
    a->due = calloc((size_t)a->nb, 8);
    g_ndl = 0;
    if (direct) {
        c->direct = a->direct = 1;
        c->strips = strips;
        c->on_ok = dl_frame_ok;
        a->on_ok = dl_sound_ok;
        for (int u = 1; u < 3; u++) {
            dl_mb_t *b = &g_dl[g_ndl++];
            memset(b, 0, sizeof(*b));
            b->u = u; b->c = c; b->a = a;
        }
    }
    sim_spawn("cast", cast_task, c);
    sim_spawn("sound", la_snd_task, a);
    for (int i = 0; i < g_ndl; i++) {
        sim_spawn("to-frames", dl_frames_task, &g_dl[i]);
        sim_spawn("to-sound", dl_sound_task, &g_dl[i]);
    }
    cast_wait(c);
    g_wait_lasnd = a;
    sim_run_until(dl_all_done, 60000000LL);
    sim_run_for(HV_LIVE_DUE_MS * 1000LL + 400000);
    res->taken_fps = c->t_end > tc0 ? c->ok / ((c->t_end - tc0) / 1e6) : 0;
    live_rep_t lr;
    live_check(c, tc0, g_now, &lr);
    live_print(direct ? "the direct lane" : "rc6's relay", &lr);
    drops_print();
    res->posted = lr.posted;
    for (int u = 0; u < 3; u++) res->shown[u] = lr.shown[u];
    res->clean = live_clean(&lr);
    res->t15 = (uint32_t)(g_ns.t15 - t15_0);
    for (int u = 0; u < 3; u++) {
        uint32_t rx, d, tx, f, q;
        U[u].hv_sync_t20(&rx, &d, &tx, &f, &q);
        res->t20 += tx - tx0[u];
    }
    res->snd_nb = a->nb;
    res->snd_ok = a->ok;
    for (int u = 0; u < 3; u++)
        for (int i = 0; i < g_nla[u]; i++) {
            la_rec_t *r = &g_la[u][i];
            if (r->gate || r->sid != a->sid) continue;
            res->got[u]++;
            if (!u) continue;
            for (int k = 0; k < g_nla[0]; k++) {
                la_rec_t *o = &g_la[0][k];
                if (o->idx != r->idx || o->sid != r->sid || o->gate) continue;
                res->nsame++;
                res->same += o->due == r->due && o->h == r->h;
                break;
            }
        }
    /* a frame and the sound of its instant, due at one instant (on Two) */
    for (int k = 0; k < c->n; k++) {
        if (c->code[k] != 200 || !c->seq[k]) continue;
        int64_t fd = 0, ad;
        if (direct) fd = c->due[k];
        else for (int i = 0; i < g_nt15; i++) if (g_t15[i].seq == c->seq[k]) { fd = g_t15[i].due; break; }
        uint32_t pts = (uint32_t)(k * 1000.0 / fps);
        if (!fd || !la_due_at(1, (int64_t)pts * 1000, &ad)) continue;
        res->nav++;
        res->avok += (ad > fd ? ad - fd : fd - ad) <= 1;
    }
    for (int i = 0; i < g_ndl; i++) {
        dl_mb_t *b = &g_dl[i];
        res->f_late += b->f_late; res->f_bad += b->f_bad; res->f_drop += b->f_drop;
        res->s_late += b->s_late; res->s_bad += b->s_bad; res->s_drop += b->s_drop;
        if (b->f_bad || b->s_bad || b->f_late || b->s_late)
            printf("    to %s: the last refusal %s\n", k_names[b->u], b->last);
    }
    printf("    the sound: %d of %d bundles taken by One (the last refusal: %s); handed to the "
           "players: One %d, Two %d, Three %d packets, %d of %d the same bytes and due as One's\n",
           a->ok, a->nb, a->ok == a->nb ? "-" : a->last, res->got[0], res->got[1], res->got[2],
           res->same, res->nsame);
    printf("    on the wire: %u type-15, %u type-20; a frame and the sound of its instant due "
           "together: %d of %d\n", res->t15, res->t20, res->avok, res->nav);
    if (direct)
        printf("    to Two and Three: frames %d late, %d refused, %d dropped behind; sound %d late, "
               "%d refused, %d dropped behind\n", res->f_late, res->f_bad, res->f_drop, res->s_late,
               res->s_bad, res->s_drop);
    res->dir_n = dl_status_has(0, "stamped here and sent to every panel by the sender");
    res->fan_line = strstr(sim_log(0), "fan-out:") != NULL;
    for (int u = 1; u < 3; u++) res->dir_in[u] = dl_status_has(u, "sent here by the sender, stamped by the ingest");
    {   /* (rc8) the same counters over HTTP, with the token - and not without */
        static char hs[8192];
        int st = sim_http(1, METHOD_GET, "/stream/status", NULL, 0, htonl(0xC0A80132u), hs, sizeof(hs));
        /* ('media sound' is the player's: a stub here, printing to the
           harness's own output - its line is checked on the live harness) */
        res->http_status = st == 200 && strstr(hs, "sent here by the sender, stamped by the ingest") &&
                           strstr(hs, "ingest: ") && strstr(hs, "\nlive:  sender ") &&
                           strstr(hs, "\nframes: ");
        if (!res->http_status) printf("    GET /stream/status on Two: %d %.300s\n", st, hs);
        sim_http_auth("");
        int s2 = sim_http(1, METHOD_GET, "/stream/status", NULL, 0, htonl(0xC0A80132u), hs, sizeof(hs));
        sim_http_auth("auto");
        if (s2 != 401) { res->http_status = 0; printf("    ...without the token: %d\n", s2); }
    }
}
static void s_direct(void)
{
    const double fps = 20;
    const int secs = 8;
    static const struct { int direct; double fps; const char *what; } k_rows[3] = {
        { 0, 20, "rc6's relay: One sends every frame and bundle on" },
        { 1, 20, "rc7's direct lane: whmcast sends to every panel" },
        { 1, 30, "the direct lane at 30 fps" } };
    dl_res_t res[3];
    for (int k = 0; k < 3; k++) {
        int fd[2];
        if (pipe(fd)) { g_fail = 1; return; }
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            close(fd[0]);
            g_fail = 0;
            printf("  --- %s\n", k_rows[k].what);
            dl_res_t r;
            dl_row(k_rows[k].direct, k_rows[k].fps, secs, &r);
            if (write(fd[1], &r, sizeof(r)) != (ssize_t)sizeof(r)) g_fail = 1;
            fflush(stdout);
            _exit(g_fail ? 1 : 0);
        }
        close(fd[1]);
        if (read(fd[0], &res[k], sizeof(res[k])) != (ssize_t)sizeof(res[k])) g_fail = 1;
        close(fd[0]);
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) g_fail = 1;
    }
    printf("  the bench's air and upload, %.1f KB frames, the sound beside:\n", res[1].kb);
    for (int k = 0; k < 3; k++)
        printf("    %-12s %2.0f fps asked, taken at %4.1f; drawn on its line One %3d Two %3d Three %3d "
               "of %d; %u type-15, %u type-20 sent\n", k ? "direct" : "relay (rc6)", k_rows[k].fps,
               res[k].taken_fps, res[k].shown[0], res[k].shown[1], res[k].shown[2], res[k].posted,
               res[k].t15, res[k].t20);
    const dl_res_t *d = &res[1];
    int npk = d->snd_ok * 8;
    CHECK(d->peers_ok, "GET /stream/peers on One: its name, its firmware, Two and Three at their "
          "addresses (whmcast's list)");
    CHECK(d->refusals_ok == d->refusals_n, "Two refuses a direct frame whose via is no panel it "
          "hears (409, so whmcast relays), or names Two itself; without its seq, beside direct=1, "
          "or a via no panel's name can be (400) - %d of %d", d->refusals_ok, d->refusals_n);
    CHECK(d->taken_fps >= fps - 0.5 && d->clean && d->shown[0] == d->posted &&
          d->shown[1] == d->posted && d->shown[2] == d->posted,
          "the direct lane: %.1f fps taken of %.0f, every frame on every panel on its line "
          "(%d, %d, %d of %d)", d->taken_fps, fps, d->shown[0], d->shown[1], d->shown[2], d->posted);
    CHECK(d->t15 == 0 && d->t20 == 0, "the direct lane: no panel sent a frame or a bundle on "
          "(%u type-15, %u type-20)", d->t15, d->t20);
    CHECK(d->snd_ok == d->snd_nb && d->got[0] == npk && d->got[1] == npk && d->got[2] == npk &&
          d->same == d->nsame && d->nsame == 2 * npk, "the direct lane: every bundle taken, every "
          "packet handed to every panel's player with One's bytes and due (%d, %d, %d of %d; "
          "%d of %d the same)", d->got[0], d->got[1], d->got[2], npk, d->same, d->nsame);
    CHECK(d->nav > d->posted / 2 && d->avok == d->nav, "the direct lane: a frame and the sound of "
          "its instant due at one instant (%d of %d)", d->avok, d->nav);
    CHECK(!d->f_late && !d->f_bad && !d->f_drop && !d->s_late && !d->s_bad && !d->s_drop,
          "the direct lane: nothing late, refused or dropped behind on the way to Two and Three");
    CHECK(d->dir_n && !d->fan_line && d->dir_in[1] && d->dir_in[2], "'media status': One says "
          "it stamped them and sent nothing on (no fan-out line); Two and Three that the sender "
          "sent them");
    CHECK(res[1].taken_fps > res[0].taken_fps + 3, "the direct lane takes more frames than rc6's "
          "relay on the same air (%.1f vs %.1f fps)", res[1].taken_fps, res[0].taken_fps);
}

/* (0.76.0-rc8) THE STRIPS: the direct lane, each panel sent only its own 64
   columns (x=) - the ingest its own too, stamped as ever. The owner's rc7
   bench: One, the ingest, set the pace (a 9.6 KB frame took it 34-44 ms to
   take in) and every panel decoded the whole frame's entropy for its third
   of it. The same rows as 'direct' on the bench's air and upload: rc7's
   whole frames at 20 fps, strips at 20 and 30; the strips judged - and the
   strips' refusals (another panel's columns, a strip on the relay, x out
   of range). The harness has no CPU model: the decode's third is the
   panel's own figure ('media status': decoded in ...) */
static void s_strips(void)
{
    const int secs = 8;
    static const struct { int mode; double fps; const char *what; } k_rows[3] = {
        { 1, 20, "rc7: every panel the whole frame" },
        { 2, 20, "rc8: each panel its own strip" },
        { 2, 30, "rc8's strips at 30 fps" } };
    dl_res_t res[3];
    for (int k = 0; k < 3; k++) {
        int fd[2];
        if (pipe(fd)) { g_fail = 1; return; }
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            close(fd[0]);
            g_fail = 0;
            printf("  --- %s\n", k_rows[k].what);
            dl_res_t r;
            dl_row(k_rows[k].mode, k_rows[k].fps, secs, &r);
            if (write(fd[1], &r, sizeof(r)) != (ssize_t)sizeof(r)) g_fail = 1;
            fflush(stdout);
            _exit(g_fail ? 1 : 0);
        }
        close(fd[1]);
        if (read(fd[0], &res[k], sizeof(res[k])) != (ssize_t)sizeof(res[k])) g_fail = 1;
        close(fd[0]);
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            g_fail = 1;
            if (WIFSIGNALED(st)) printf("  FAIL  the row died with signal %d\n", WTERMSIG(st));
        }
    }
    printf("  the bench's air and upload; a whole frame %.1f KB, a strip %.1f KB:\n", res[1].kb,
           res[1].skb);
    for (int k = 0; k < 3; k++)
        printf("    %-8s %2.0f fps asked, taken at %4.1f; drawn on its line One %3d Two %3d Three %3d "
               "of %d\n", k ? "strips" : "whole", k_rows[k].fps, res[k].taken_fps, res[k].shown[0],
               res[k].shown[1], res[k].shown[2], res[k].posted);
    for (int k = 1; k < 3; k++) {
        const dl_res_t *d = &res[k];
        const double fps = k_rows[k].fps;
        const int npk = d->snd_ok * 8;
        CHECK(d->refusals_ok == d->refusals_n, "%.0f fps: the refusals - every rc7 one, and a strip "
              "of another panel's columns (409, at One and at Two), a strip on the relay, x out of "
              "range (400): %d of %d", fps, d->refusals_ok, d->refusals_n);
        CHECK(d->taken_fps >= fps - 0.5 && d->clean && d->shown[0] == d->posted &&
              d->shown[1] == d->posted && d->shown[2] == d->posted,
              "%.0f fps of strips: %.1f taken, every frame on every panel on its line, each panel "
              "its own columns (%d, %d, %d of %d)", fps, d->taken_fps, d->shown[0], d->shown[1],
              d->shown[2], d->posted);
        CHECK(d->t15 == 0 && d->t20 == 0 && d->snd_ok == d->snd_nb && d->got[1] == npk &&
              d->got[2] == npk && d->same == d->nsame && d->avok == d->nav && d->nav > d->posted / 2,
              "%.0f fps of strips: nothing sent on; every packet of sound to every player with One's "
              "due; a frame and the sound of its instant due together (%d of %d)", fps, d->avok, d->nav);
        CHECK(!d->f_late && !d->f_bad && !d->f_drop && d->dir_n && !d->fan_line && d->dir_in[1] &&
              d->dir_in[2], "%.0f fps of strips: nothing late, refused or dropped; One stamped, Two "
              "and Three were sent theirs", fps);
    }
    CHECK(res[1].skb * 2.5 < res[1].kb, "a strip is about a third of the frame (%.1f of %.1f KB)",
          res[1].skb, res[1].kb);
    CHECK(res[1].http_status, "GET /stream/status: Two's 'media status' over HTTP with the token "
          "(its live, frames, ingest and direct lines), 401 without");
}

/* ============================ (0.76.0-rc9) THE SENDER KEEPS THE CLOCK
   whmcast stamps every frame's and bundle's due itself - the anchor (a lead
   after the first) plus its pts, on the panels' shared TSF (GET
   /stream/clock) - and sends every panel, One too, its own strip and the
   sound on a queue of its own: One takes them like the others, its own
   name as the lane (via=One). Against rc8's direct lane, where every frame
   first waits for One to stamp it: One's uploads stalled 1 s (the bench's
   stalls were 0.3-1.3 s), the bench's air and upload, 20 fps of strips and
   the sound. rc8: the stall stops the cast for every panel (the sender
   waits on One), its frames are skipped, One re-anchors; rc9: Two and Three
   draw every frame and play every packet, One loses what passed its due
   while it stalled, nothing re-anchors. And rc9 at 30 fps, no stall. */
#define ST_Q 64
#define ST_MARGIN_US 30000                /* whmcast's DUE_MARGIN */
typedef struct {
    int u; cast_t *c; lasnd_t *a;
    int fq[ST_Q], fh, fn, sq[ST_Q], sh, sn;
    int f_ok, f_late, f_bad, f_drop, s_ok, s_late, s_bad, s_drop;
    char last[200];
    bool f_done, s_done;
} st_mb_t;
static st_mb_t g_st[HV_UNITS];
static int64_t g_st_anchor, g_st_lead;
static bool g_st_frames_done, g_st_sound_done;
static void st_push(int *q, int *h, int *n, int *drop, int v)
{
    if (*n == ST_Q) { *h = (*h + 1) % ST_Q; (*n)--; (*drop)++; }
    q[(*h + *n) % ST_Q] = v;
    (*n)++;
}
static int st_pop(int *q, int *h, int *n)
{
    int v = q[*h];
    *h = (*h + 1) % ST_Q;
    (*n)--;
    return v;
}
static void st_wait_tsf(int64_t tsf)       /* until One's TSF reads tsf */
{
    int64_t now = sim_tsf(0);
    if (tsf > now) sim_sleep(tsf - now);
}
static void st_stamp_task(void *arg)        /* cast_stamped(): stamp, queue */
{
    cast_t *c = arg;
    for (int k = 0; k < c->n; k++) {
        uint32_t pts = (uint32_t)(k * 1000.0 / c->fps);
        int64_t due = g_st_anchor + (int64_t)pts * 1000;
        st_wait_tsf(due - g_st_lead);
        c->post_t[k] = g_now;
        c->due[k] = due;
        c->seq[k] = 7000 + (uint32_t)k;
        c->code[k] = 200;
        c->ok++;
        for (int u = 0; u < 3; u++) st_push(g_st[u].fq, &g_st[u].fh, &g_st[u].fn, &g_st[u].f_drop, k);
    }
    c->t_end = g_now;
    c->done = true;
    g_st_frames_done = true;
}
static void st_sound_task(void *arg)        /* Sound.run_stamped() */
{
    lasnd_t *a = arg;
    const int np = a->npk;
    for (int j = 0; j < a->nb; j++) {
        int64_t due = g_st_anchor + (int64_t)j * np * 20000;
        st_wait_tsf(due - g_st_lead);
        a->due[j] = due;
        a->ok++;
        for (int u = 0; u < 3; u++) st_push(g_st[u].sq, &g_st[u].sh, &g_st[u].sn, &g_st[u].s_drop, j);
    }
    a->done = true;
    g_st_sound_done = true;
}
static void st_frames_task(void *arg)       /* Member.run("frame"), One too */
{
    st_mb_t *b = arg;
    cast_t *c = b->c;
    for (;;) {
        if (!b->fn) {
            if (g_st_frames_done) break;
            sim_sleep(200);
            continue;
        }
        int k = st_pop(b->fq, &b->fh, &b->fn);
        if (sim_tsf(b->u) > c->due[k] - ST_MARGIN_US) { b->f_drop++; continue; }   /* past due */
        stall_wait(b->u);
        movie_t *m = c->m;
        int f = c->first + k;
        uint32_t pts = (uint32_t)(k * 1000.0 / c->fps);
        int sw = m->W - 64 * b->u < 64 ? m->W - 64 * b->u : 64;
        char uri[224], r[200];
        snprintf(uri, sizeof(uri), "/stream/frame?w=%d&h=64&pts=%u%s&x=%d&due=%lld&via=One&seq=%u",
                 sw, pts, m->enc ? "&e=jpeg" : "", 64 * b->u, (long long)c->due[k], c->seq[k]);
        int st = sim_http(b->u, METHOD_POST, uri, m->srle[(f % m->n) * m->ns + b->u],
                          m->slen[(f % m->n) * m->ns + b->u], c->client_ip, r, sizeof(r));
        if (st == 200) b->f_ok++;
        else {
            if (st == 503 && !strncmp(r, "late", 4)) b->f_late++;
            else b->f_bad++;
            snprintf(b->last, sizeof(b->last), "%d %s", st, r);
        }
    }
    b->f_done = true;
}
static void st_sound_task_mb(void *arg)     /* Member.run("sound"), One too */
{
    st_mb_t *b = arg;
    lasnd_t *a = b->a;
    static uint8_t bb[HV_UNITS][10 * 1300];
    const int np = a->npk;
    for (;;) {
        if (!b->sn) {
            if (g_st_sound_done) break;
            sim_sleep(200);
            continue;
        }
        int j = st_pop(b->sq, &b->sh, &b->sn);
        if (sim_tsf(b->u) > a->due[j] - ST_MARGIN_US) { b->s_drop++; continue; }
        stall_wait(b->u);
        int n = snd_bundle(bb[b->u], (int64_t)j * np * 960, np, a->plen);
        char x[64], r[220];
        snprintf(x, sizeof(x), "&due=%lld&via=One", (long long)a->due[j]);
        int st = snd_post_x(b->u, a->ip, a->sid, (int64_t)j * np * 960, (int64_t)j * np * 20000, np,
                            bb[b->u], n, x, r, sizeof(r));
        if (st == 200) b->s_ok++;
        else {
            if (st == 503 && strstr(r, "late")) b->s_late++;
            else b->s_bad++;
            snprintf(b->last, sizeof(b->last), "%d %s", st, r);
        }
    }
    b->s_done = true;
}
static bool st_all_done(void)
{
    for (int u = 0; u < 3; u++) if (!g_st[u].f_done || !g_st[u].s_done) return false;
    return g_st_frames_done && g_st_sound_done;
}
typedef struct {
    int posted, shown[HV_UNITS], snd_nb, got[HV_UNITS], reanchors, clean23;
    int sent_frames, skipped;
    int clock_ok, ahead_ok, self_ok;
    int late_kept, jump_kept;            /* (rc9) One's late stamps ridden out, jumps kept */
    double taken_fps;
} st_res_t;
static int st_reanchors(int u)
{
    sim_log_clear(u);
    sim_console(u, "media status");
    const char *t = strstr(sim_log(u), "re-anchors ");
    return t ? atoi(t + 11) : -1;
}
/* mode 0: rc8's direct lane (One stamps; strips); 1: rc9 stamped (strips) */
static void st_row(int mode, double fps, int secs, int stall_ms, st_res_t *res)
{
    memset(res, 0, sizeof(*res));
    g_net.air_us = HV_BENCH_AIR_US;
    g_net.dtim = 1;
    hv_recv_us = 3000;
    hv_recv_air_us = 400;
    boot(3);
    sim_la_clear();
    movie_t m;
    movie_make_scene_g(&m, 192, (int)(fps * secs), 9000, 1, 90, 24);
    int re0 = st_reanchors(0);
    g_stall.u = stall_ms ? 0 : -1;
    g_stall.from = g_now + 3000000;
    g_stall.to = g_stall.from + (int64_t)stall_ms * 1000;
    int64_t tc0 = g_now;
    cast_t *c = cast_make(0, &m, fps, 0, m.n, 0);
    lasnd_t *a = calloc(1, sizeof(*a));
    a->unit = 0; a->ip = c->client_ip; a->sid = 0x5A9C; a->plen = 320;
    a->npk = mode ? 10 : 8;              /* rc9 stamped: 10 a POST (no datagram to fill) */
    a->nb = secs * 1000 / (a->npk * 20) - 1;
    a->c = c;
    a->due = calloc((size_t)a->nb, 8);
    if (mode == 0) {                     /* rc8: dl_row's machinery, strips */
        c->direct = a->direct = 1;
        c->strips = 1;
        c->on_ok = dl_frame_ok;
        a->on_ok = dl_sound_ok;
        g_ndl = 0;
        for (int u = 1; u < 3; u++) {
            dl_mb_t *b = &g_dl[g_ndl++];
            memset(b, 0, sizeof(*b));
            b->u = u; b->c = c; b->a = a;
        }
        sim_spawn("cast", cast_task, c);
        sim_spawn("sound", la_snd_task, a);
        for (int i = 0; i < g_ndl; i++) {
            sim_spawn("to-frames", dl_frames_task, &g_dl[i]);
            sim_spawn("to-sound", dl_sound_task, &g_dl[i]);
        }
        cast_wait(c);
        g_wait_lasnd = a;
        sim_run_until(dl_all_done, 60000000LL);
    } else {                             /* rc9: stamped here, every panel a member */
        static char ck[128];
        int64_t t_a = sim_tsf(0);
        int st = sim_http(0, METHOD_GET, "/stream/clock", NULL, 0, htonl(0xC0A80132u), ck, sizeof(ck));
        int64_t t_b = sim_tsf(0);
        const char *t = strstr(ck, "tsf ");
        int64_t tsf = t ? strtoll(t + 4, NULL, 10) : 0;
        res->clock_ok = st == 200 && tsf >= t_a && tsf <= t_b;
        if (!res->clock_ok) printf("    GET /stream/clock on One: %d %s\n", st, ck);
        g_st_lead = 800000;
        g_st_anchor = (tsf ? tsf : sim_tsf(0)) + g_st_lead + 20000;
        g_st_frames_done = g_st_sound_done = false;
        c->direct = 1;                   /* live_check: the due is c->due[k] */
        c->strips = 1;
        for (int u = 0; u < 3; u++) {
            memset(&g_st[u], 0, sizeof(g_st[u]));
            g_st[u].u = u; g_st[u].c = c; g_st[u].a = a;
        }
        sim_spawn("stamp", st_stamp_task, c);
        sim_spawn("stamp-sound", st_sound_task, a);
        for (int u = 0; u < 3; u++) {
            sim_spawn("mb-frames", st_frames_task, &g_st[u]);
            sim_spawn("mb-sound", st_sound_task_mb, &g_st[u]);
        }
        sim_run_until(st_all_done, 60000000LL);
    }
    sim_run_for(1200000LL);
    res->taken_fps = c->t_end > tc0 ? c->ok / ((c->t_end - tc0) / 1e6) : 0;
    for (int k = 0; k < c->n; k++) res->skipped += c->code[k] == -9;
    live_rep_t lr;
    live_check(c, tc0, g_now, &lr);
    live_print(mode ? "rc9, stamped by the sender" : "rc8's direct lane, One stamps", &lr);
    res->posted = lr.posted;
    for (int u = 0; u < 3; u++) res->shown[u] = lr.ondue[u];
    res->clean23 = lr.garbage[1] + lr.garbage[2] + lr.regress[1] + lr.regress[2] +
                   lr.wrongstrip[1] + lr.wrongstrip[2] == 0;
    res->snd_nb = a->nb * a->npk;
    for (int u = 0; u < 3; u++)
        for (int i = 0; i < g_nla[u]; i++)
            if (!g_la[u][i].gate && g_la[u][i].sid == a->sid) res->got[u]++;
    res->reanchors = st_reanchors(0) - re0;
    if (mode) {
        sim_log_clear(0);
        sim_console(0, "media status");
        res->self_ok = strstr(sim_log(0), "of them sent here by the sender") != NULL;
        /* a bundle further ahead than the sound's slots reach: refused */
        static uint8_t bb[10 * 1300];
        int n = snd_bundle(bb, 0, 2, 320);
        char x[64], r[220];
        snprintf(x, sizeof(x), "&due=%lld&via=One", (long long)(sim_tsf(1) + 2000000));
        int st = snd_post_x(1, a->ip, 0x5A9D, 0, 0, 2, bb, n, x, r, sizeof(r));
        res->ahead_ok = st == 503 && strstr(r, "too far ahead") != NULL;
        if (!res->ahead_ok) printf("    a bundle 2 s ahead, to Two: %d %s\n", st, r);
        for (int u = 0; u < 3; u++)
            printf("    to %s: frames %d taken, %d late, %d refused, %d past due in the queue; sound "
                   "%d, %d late, %d refused, %d past due%s%s\n", k_names[u], g_st[u].f_ok,
                   g_st[u].f_late, g_st[u].f_bad, g_st[u].f_drop, g_st[u].s_ok, g_st[u].s_late,
                   g_st[u].s_bad, g_st[u].s_drop, g_st[u].last[0] ? "; the last refusal: " : "",
                   g_st[u].last);
    }
    printf("    the sound handed to the players: One %d, Two %d, Three %d packets of %d; One "
           "re-anchored %d time(s); the sender skipped %d frames\n", res->got[0], res->got[1],
           res->got[2], res->snd_nb, res->reanchors, res->skipped);
    sim_log_clear(0);                    /* (rc9) why One re-anchored, what it rode out */
    sim_console(0, "media status");
    const char *rw = strstr(sim_log(0), "re-anchored: start ");
    if (rw) {
        const char *e = strchr(rw, '\n');
        printf("    One's media status: %.*s\n", e ? (int)(e - rw) : 200, rw);
        const char *lk = strstr(rw, "late stamps ridden out ");
        res->late_kept = lk && (!e || lk < e) ? atoi(lk + 23) : 0;
        const char *jk = strstr(rw, "pts jumps kept ");
        res->jump_kept = jk && (!e || jk < e) ? atoi(jk + 15) : 0;
    }
    g_stall.u = -1;
}
static void s_stamped(void)
{
    const int secs = 8;
    static const struct { int mode; double fps; int stall_ms; const char *what; } k_rows[4] = {
        { 0, 20, 1000, "rc8: One stamps every frame first - One's uploads stall 1 s" },
        { 1, 20, 1000, "rc9: the sender stamps; One's uploads stall 1 s" },
        { 1, 30, 0, "rc9 at 30 fps, no stall" },
        { 0, 20, 300, "rc8's way (One stamps, --clock ingest) - One's uploads stall 300 ms" } };
    st_res_t res[4];
    for (int k = 0; k < 4; k++) {
        int fd[2];
        if (pipe(fd)) { g_fail = 1; return; }
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            close(fd[0]);
            g_fail = 0;
            printf("  --- %s\n", k_rows[k].what);
            st_res_t r;
            st_row(k_rows[k].mode, k_rows[k].fps, secs, k_rows[k].stall_ms, &r);
            if (write(fd[1], &r, sizeof(r)) != (ssize_t)sizeof(r)) g_fail = 1;
            fflush(stdout);
            _exit(g_fail ? 1 : 0);
        }
        close(fd[1]);
        if (read(fd[0], &res[k], sizeof(res[k])) != (ssize_t)sizeof(res[k])) g_fail = 1;
        close(fd[0]);
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            g_fail = 1;
            if (WIFSIGNALED(st)) printf("  FAIL  the row died with signal %d\n", WTERMSIG(st));
        }
    }
    printf("  the bench's air and upload; One's uploads stalled 1 s (the last row 300 ms), 3 s in:\n");
    for (int k = 0; k < 4; k++)
        printf("    %-4s %2.0f fps: %3d frames stamped; drawn on their line One %3d Two %3d Three %3d; "
               "sound to the players One %3d Two %3d Three %3d of %d; One re-anchored %d\n",
               k_rows[k].mode ? "rc9" : "rc8", k_rows[k].fps, res[k].posted, res[k].shown[0],
               res[k].shown[1], res[k].shown[2], res[k].got[0], res[k].got[1], res[k].got[2],
               res[k].snd_nb, res[k].reanchors);
    const st_res_t *a = &res[0], *b = &res[1], *c = &res[2], *d = &res[3];
    const int asked = 20 * secs;
    CHECK(b->clock_ok && c->clock_ok, "GET /stream/clock: One's TSF, between the request's two ends");
    CHECK(b->posted >= asked - 1 && b->shown[1] == b->posted && b->shown[2] == b->posted &&
          b->clean23, "rc9, One stalled 1 s: the sender kept its pace (%d of %d stamped) and Two and "
          "Three drew every frame on its line (%d, %d)", b->posted, asked, b->shown[1], b->shown[2]);
    CHECK(b->got[1] == b->snd_nb && b->got[2] == b->snd_nb, "rc9, One stalled 1 s: every packet of "
          "sound to Two's and Three's players (%d, %d of %d)", b->got[1], b->got[2], b->snd_nb);
    CHECK(b->shown[0] >= b->posted - 20 * 2 && b->shown[0] < b->posted && b->self_ok,
          "rc9: One a member like the others (its own name the lane): it drew all but the frames "
          "its stall made late (%d of %d)", b->shown[0], b->posted);
    CHECK(b->reanchors == 0 && c->reanchors == 0, "rc9: nothing re-anchors - the sender's timeline "
          "is the only one (One: %d, %d)", b->reanchors, c->reanchors);
    CHECK(b->ahead_ok, "a bundle further ahead than the sound's slots reach is refused (503)");
    CHECK(c->posted >= 30 * secs - 1 && c->shown[0] == c->posted && c->shown[1] == c->posted &&
          c->shown[2] == c->posted && c->got[0] == c->snd_nb && c->got[1] == c->snd_nb &&
          c->got[2] == c->snd_nb, "rc9 at 30 fps: every frame on every panel on its line (%d, %d, "
          "%d of %d), every packet to every player", c->shown[0], c->shown[1], c->shown[2], c->posted);
    CHECK(a->shown[1] < b->shown[1] && a->shown[2] < b->shown[2],
          "the same stall on rc8's direct lane cost Two and Three frames too (%d, %d of rc9's %d): "
          "every frame waited for One", a->shown[1], a->shown[2], b->shown[1]);
    /* (rc9) THE INGEST RIDES OUT A STALL: when One stamps (--clock ingest,
       the page straight to One), a stall's late frame keeps the line (a run
       of LIVE_LATE_RUN re-anchors, not one) and the frames the sender then
       skipped (a pts jump on the line) keep it too: One anchors once, at
       the start. rc8 re-anchored on each - the sound started over on every
       panel, the picture's line moved */
    CHECK(a->reanchors == 1 && a->late_kept >= 1 && a->jump_kept >= 1,
          "One stamping, its uploads stalled 1 s: anchored once, at the start (%d); the late "
          "frame ridden out (%d), the skipped frames' jump kept (%d)", a->reanchors,
          a->late_kept, a->jump_kept);
    CHECK(d->reanchors == 1 && d->late_kept >= 1 && d->shown[1] >= d->posted - 8 &&
          d->shown[2] >= d->posted - 8, "One stamping, its uploads stalled 300 ms: anchored once "
          "(%d), %d late stamp(s) ridden out; Two and Three drew %d and %d of %d on the line",
          d->reanchors, d->late_kept, d->shown[1], d->shown[2], d->posted);
}
#endif

/* ================================================ fps sweep (the ring) */
static void s_fps(void)
{
    double rates[] = { 5, 10, 15, 20, 25, 30, 45, 60 };
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            double fps = rates[i];
            g_fail = 0;
            boot(2);
            movie_t m;
            movie_make(&m, 128, (int)(fps * 6), 2000, cx_light);
            int64_t t0 = g_now;
            cast_t *c = cast_start(0, &m, fps, 0, m.n, 0);
            cast_wait(c);
            sim_run_for(800000);
            live_rep_t r;
            live_check(c, t0, g_now, &r);
            int changes[2] = { 0, 0 };
            for (int u = 0; u < 2; u++) {
                int prev = -999;
                for (int k = 0; k < g_shown[u].n; k++) {
                    int cl = g_shown[u].v[k].cls;
                    if (g_shown[u].v[k].tsf < t0 || cl < 2000) continue;
                    if (cl != prev) changes[u]++;
                    prev = cl;
                }
            }
            bool clean = live_clean(&r);
            printf("  fps %4.0f: posted %3d, accepted %3d; drawn One %3d Two %3d; "
                   "blit-target changes One %3d Two %3d; %s\n", fps, c->n, c->ok,
                   r.shown[0], r.shown[1], changes[0], changes[1], clean ? "in step" : "OUT OF STEP");
            bool ok = clean && changes[0] == r.shown[0] && changes[1] == r.shown[1];
            if (fps <= HV_LIVE_MAX_FPS)
                ok = ok && r.shown[0] == c->ok && r.shown[1] == c->ok && c->ok == c->n;
            if (!ok) printf("  FAIL  fps %.0f\n", fps);
            _exit(ok && !g_fail ? 0 : 1);
        }
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) g_fail = 1;
    }
    CHECK(!g_fail, "every rate up to %d fps: every frame drawn once, on its line, both panels; "
          "above it: the ring holds (no garbage, no N-1/N alternation)", HV_LIVE_MAX_FPS);
}

/* ============================== the timeline: restarts, jumps, hostile pts */
static void s_restart(void)
{
    boot(2);
    movie_t m;
    movie_make(&m, 128, 200, 3000, cx_light);
    /* 1: pts runs, then jumps BACK to 0 (a new clip in the page) */
    int64_t t0 = g_now;
    cast_t *a = cast_start(0, &m, 10, 0, 30, 0);
    cast_wait(a);
    cast_t *b = cast_start(0, &m, 10, 30, 30, 0);        /* pts restarts at 0 */
    cast_wait(b);
    sim_run_for(1000000);
    live_rep_t r1, r2;
    live_check(a, t0, g_now, &r1);
    live_check(b, t0, g_now, &r2);
    CHECK(live_clean(&r1) && live_clean(&r2) && r2.shown[1] == 30,
          "pts back to 0 mid-lane: re-anchored, both clips on their due lines (clip 2: %d/30 on Two)",
          r2.shown[1]);
    /* 2: after the lane idled, a fresh stream gets the full budget again */
    sim_run_for(4000000);
    cast_t *c = cast_start(0, &m, 10, 60, 20, 0);
    cast_wait(c);
    int64_t lead_min = INT64_MAX, lead_max = 0;
    for (int k = 0; k < 20; k++) {
        int64_t d = due_of(c->seq[k]) - c->post_t[k];
        if (d < lead_min) lead_min = d;
        if (d > lead_max) lead_max = d;
    }
    CHECK(lead_min >= (HV_LIVE_DUE_MS - 20) * 1000LL && lead_max <= (HV_LIVE_DUE_MS + 150) * 1000LL,
          "a new stream after idle: due - arrival %lld..%lld ms (budget %d)",
          (long long)(lead_min / 1000), (long long)(lead_max / 1000), HV_LIVE_DUE_MS);
    /* 3: a pts jump forward of 10 s mid-stream, and one hostile 0x7FFFFFFF */
    sim_run_for(4000000);
    int64_t t3 = g_now;
    cast_t *d = cast_start(0, &m, 10, 80, 30, 0);
    d->pts_jump_at_frame = 10; d->pts_jump_ms = 10000;
    cast_wait(d);
    sim_run_for(1000000);
    live_rep_t r3;
    live_check(d, t3, g_now, &r3);
    int64_t worst = 0;
    for (int k = 0; k < 30; k++) {
        int64_t l = due_of(d->seq[k]) - d->post_t[k];
        if (l > worst) worst = l;
    }
    CHECK(live_clean(&r3) && r3.shown[1] == 30 && worst <= (HV_LIVE_DUE_MS + 150) * 1000LL,
          "pts +10 s mid-stream: re-anchored (worst lead %lld ms), all 30 drawn in step",
          (long long)(worst / 1000));
    char resp[200];
    char uri[96];
    snprintf(uri, sizeof(uri), "/stream/frame?w=128&h=64&pts=%u", 0x7FFFFFFFu);
    int64_t tp = g_now;
    int st = sim_http(0, METHOD_POST, uri, m.rle[150], m.len[150], htonl(0xC0A80132u), resp, sizeof(resp));
    int64_t ld = g_nt15 ? g_t15[g_nt15 - 1].due - tp : -1;
    CHECK(st == 200 && ld >= (HV_LIVE_DUE_MS - 20) * 1000LL && ld <= (HV_LIVE_DUE_MS + 150) * 1000LL,
          "H3 pts 0x7FFFFFFF: frame due %lld ms ahead, not 24.8 days (HTTP %d)",
          (long long)(ld / 1000), st);
}

/* ========================= one sender at a time: the lane, and the HTTP door */
static void s_takeover(void)
{
    boot(3);
    movie_t m;
    movie_make(&m, 192, 200, 4000, cx_light);
    cast_t *a = cast_start(0, &m, 10, 0, 40, htonl(0xC0A80132u));
    sim_run_for(1500000);
    char resp[200];
    char uri[96];
    snprintf(uri, sizeof(uri), "/stream/frame?w=192&h=64&pts=%u", 100u);
    int st1 = sim_http(1, METHOD_POST, uri, m.rle[100], m.len[100], htonl(0xC0A80133u), resp, sizeof(resp));
    CHECK(st1 == 409 && strstr(resp, "One"), "a second ingest panel while One streams: HTTP %d '%s'", st1, resp);
    int st2 = sim_http(0, METHOD_POST, uri, m.rle[100], m.len[100], htonl(0xC0A80133u), resp, sizeof(resp));
    CHECK(st2 == 409, "a second client on the same panel: HTTP %d '%s'", st2, resp);
    cast_wait(a);
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 300) * 1000LL);
    int64_t t1 = g_now;
    cast_t *b = cast_start(1, &m, 10, 50, 30, htonl(0xC0A80133u));
    cast_wait(b);
    sim_run_for(800000);
    live_rep_t r;
    live_check(b, t1, g_now, &r);
    live_print("Two takes the lane after One idled", &r);
    CHECK(b->ok == 30 && live_clean(&r) && r.shown[0] == 30 && r.shown[2] == 30,
          "after One idled, Two's stream reaches every panel in step");
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 300) * 1000LL);
    /* 0.74.1 review #5 (A): One streams; Two is 'media stop'ped; a client
       casts to Two - one lane: refused, with the sender's name */
    cast_t *c = cast_start(0, &m, 10, 0, 40, htonl(0xC0A80132u));
    sim_run_for(1200000);
    sim_console(1, "media stop");
    sim_run_for(300000);
    movie_t m2;
    movie_make(&m2, 192, 60, 9000, cx_light);
    cast_t *d = cast_start(1, &m2, 10, 0, 15, htonl(0xC0A80134u));
    cast_wait(d);
    cast_wait(c);
    CHECK(d->ok == 0 && d->codes[409] == 15 && strstr(d->last, "One"),
          "a cast to a panel that stopped One's stream: 409 every frame, naming One (%d ok, last '%s')",
          d->ok, d->last);
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 300) * 1000LL);
    /* (B): two clients start casting to One and Two at the same instant -
       the lower name (One) takes the lane on all three; Two's client hears
       409 once One's frames reach Two */
    int64_t t2 = g_now;
    cast_t *e = cast_start(0, &m, 10, 100, 40, htonl(0xC0A80132u));
    cast_t *f = cast_start(1, &m2, 10, 20, 40, htonl(0xC0A80134u));
    cast_wait(e);
    cast_wait(f);
    sim_run_for(800000);
    live_rep_t re, rf;
    live_check(e, t2, g_now, &re);
    live_check(f, t2, g_now, &rf);
    int late409 = 0;
    for (int k = 10; k < 40; k++) late409 += f->code[k] == 409;
    CHECK(re.shown[0] >= 35 && re.shown[1] >= 35 && re.shown[2] >= 35 && rf.shown[1] <= 5 &&
          rf.shown[2] == 0 && late409 == 30,
          "simultaneous casts to One and Two: all three show One's (%d %d %d frames), Two's shows on "
          "Two at most at the start (%d) and nowhere else; Two's client hears 409 from frame 10 on (%d/30)",
          re.shown[0], re.shown[1], re.shown[2], rf.shown[1], late409);
}

/* ==================== pattern routing: engage, return, stop, the viewer leaves */
static void s_routing(void)
{
    boot(3);
    sim_console(1, "screen clock");
    sim_console(2, "pattern walker");
    sim_run_for(200000);
    int clock = U[1].hv_ui_scr_idx("clock"), walker = U[2].hv_ui_pat_idx("walker");
    movie_t m;
    movie_make(&m, 192, 400, 5000, cx_light);
    cast_t *a = cast_start(0, &m, 10, 0, 30, 0);
    sim_run_for(1000000);
    CHECK(U[0].hv_ui_pat_media() && U[1].hv_ui_pat_media() && U[2].hv_ui_pat_media(),
          "an accepted stream engaged the media pattern on all three (from home, clock, walker)");
    cast_wait(a);
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 400) * 1000LL);
    char b0[32], b1[32], b2[32];
    CHECK(screen_now(0) == CL_SCREEN - 0 && screen_now(1) == CL_SCREEN - clock &&
          screen_now(2) == CL_PATTERN - walker,
          "idle: each went back where it was (One %s, Two %s, Three %s)", cls_name(screen_now(0), b0),
          cls_name(screen_now(1), b1), cls_name(screen_now(2), b2));
    /* 'media stop' on Two mid-stream: it leaves and stays out of THIS stream */
    cast_t *c = cast_start(0, &m, 10, 40, 60, 0);
    sim_run_for(2000000);
    sim_console(1, "media stop");
    sim_run_for(100000);
    int after_stop = screen_now(1);
    sim_console(2, "pattern off");                  /* the viewer leaves */
    sim_run_for(1500000);
    int later1 = screen_now(1), later2 = screen_now(2);
    CHECK(after_stop == CL_SCREEN - clock && later1 == CL_SCREEN - clock,
          "'media stop' on Two mid-stream: back on clock at once and stays there (%s, %s)",
          cls_name(after_stop, b0), cls_name(later1, b1));
    CHECK(later2 <= CL_SCREEN && later2 > CL_PATTERN, "'pattern off' on Three: it left the stream "
          "for its saved screen and stayed (%s)", cls_name(later2, b2));
    CHECK(U[0].hv_ui_pat_media(), "One (the ingest) still shows the stream");
    cast_wait(c);
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 400) * 1000LL);
    cast_t *d = cast_start(0, &m, 10, 120, 20, 0);
    sim_run_for(1200000);
    CHECK(U[1].hv_ui_pat_media(), "the next stream (after the idle) engages Two again");
    cast_wait(d);
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 400) * 1000LL);
    /* 0.74.1 review #10: a text banner survives a stream */
    if (!ufn_have(1, "whm_ui_show_text", (void *)U[1].whm_ui_show_text)) { g_fail = 1; return; }
    U[1].whm_ui_show_text("HELLO");
    U[2].whm_ui_show_text("WORLD");
    sim_run_for(200000);
    int txt1 = U[1].hv_ui_mode(), txt2 = U[2].hv_ui_mode();
    cast_t *e = cast_start(0, &m, 10, 150, 20, 0);
    sim_run_for(1200000);
    bool eng = U[1].hv_ui_pat_media() && U[2].hv_ui_pat_media();
    cast_wait(e);
    sim_run_for((HV_LIVE_DUE_MS + HV_LIVE_IDLE_MS + 400) * 1000LL);
    CHECK(eng && U[1].hv_ui_mode() == txt1 && U[2].hv_ui_mode() == txt2 && txt1 == 4,
          "a stream over text messages: engaged, then back to the text on both (mode %d %d, was %d %d)",
          U[1].hv_ui_mode(), U[2].hv_ui_mode(), txt1, txt2);
}

/* =========================== .whm from the card: fleet play, flicker, end */
static int64_t g_start[HV_UNITS];
#define ENGAGE_LEAD_LINES 12      /* 150 ms lead + a screen-rate poll, in lines */
static bool all_started(void)
{
    for (int u = 0; u < g_nunits; u++) if (!U[u].hv_media_file_open()) return false;
    return true;
}
/* every grid line from the downbeat to the end: the frame the clock says */
static int file_frames_check(int u, movie_t *m, double fps, int64_t start, int64_t to,
                             int *black_before, int *wrong, int *old_screen)
{
    shown_log_t *L = &g_shown[u];
    int good = 0;
    for (int i = 0; i < L->n; i++) {
        shown_t *s = &L->v[i];
        if (s->tsf > to) break;
        int64_t g = s->tsf / GRID * GRID;
        if (g < start - 600000) continue;
        if (g < start) {
            if (s->cls <= CL_SCREEN) (*old_screen)++;
            else if (s->cls == CL_BLACK) (*black_before)++;
            continue;
        }
        int64_t fi = (g - start) * (int64_t)(fps * 256) / (256LL * 1000000LL);
        if (fi >= m->n) break;
        if (s->cls == m->id_base + fi && s->strip == u) good++;
        else (*wrong)++;
    }
    return good;
}
static int g_rd_in, g_rd_all;
static void count_reads(int u, const char *op)
{
    if (u != 0 || strcmp(op, "fread") || strcmp(sim_cur_name(), "One/ui")) return;
    g_rd_all++;
    if (hv_in_draw[0]) g_rd_in++;
}
static void s_file(void)
{
    boot(2);
    movie_t a, b;
    movie_make(&a, 128, 30, 6000, cx_mixed);              /* 2.5 s @ 12 fps */
    movie_make(&b, 128, 12, 7000, cx_light);
    whm_everywhere("a.whm", &a, 12, 0);
    whm_everywhere("b.whm", &b, 6, 1);
    sim_run_for(300000);
    int cnd = conductor();
    sim_log_clear(0); sim_log_clear(1);
    int rc = sim_console(cnd, "fleet media play a.whm");
    bool st = sim_run_until(all_started, 3000000);
    CHECK(rc == 0 && st, "'fleet media play a.whm' from %s (signed fleet line) opened it on both",
          k_names[cnd]);
    for (int u = 0; u < 2; u++) g_start[u] = U[u].hv_media_start();
    CHECK(g_start[0] == g_start[1] && g_start[0] % HV_MEDIA_SLOT_US == 0,
          "same downbeat slot on both: %lld / %lld", (long long)g_start[0], (long long)g_start[1]);
    sim_run(g_start[0] + 3500000);
    for (int u = 0; u < 2; u++) {
        int bb = 0, wr = 0, os = 0;
        int good = file_frames_check(u, &a, 12, g_start[u], g_start[u] + (int64_t)(30 / 12.0 * 1e6) - GRID,
                                     &bb, &wr, &os);
        CHECK(wr == 0 && good > 140, "%s: %d grid lines from the downbeat, each the frame f(TSF), "
              "%d wrong (before it: the old screen %d lines, then black %d)", k_names[u], good, wr, os, bb);
        CHECK(bb <= ENGAGE_LEAD_LINES, "%s: the screen stayed up until just before the downbeat "
              "(black %d lines <= %d)", k_names[u], bb, ENGAGE_LEAD_LINES);
        CHECK(U[u].hv_ui_is_screens() && screen_now(u) == CL_SCREEN - 0,
              "%s: the non-looping file ended and the panel is back on home", k_names[u]);
    }
    /* local loop, then stop */
    sim_console(0, "media play b.whm loop");
    sim_run_for(4000000);
    CHECK(U[0].hv_media_file_open() && U[0].hv_ui_pat_media(), "'media play b.whm loop' still looping after 4 s");
    sim_console(0, "media stop");
    sim_run_for(200000);
    CHECK(!U[0].hv_media_file_open() && screen_now(0) == CL_SCREEN - 0, "'media stop': file closed, home again");
    /* a second play while one is running: no crash, the new one wins */
    sim_console(0, "media play a.whm");
    sim_run_for(700000);
    sim_console(0, "media play b.whm");
    sim_run_for(1500000);
    CHECK(U[0].hv_media_file_open() && U[0].hv_media_nframes() == 12,
          "a second 'media play' mid-file: the new file plays (%u frames)", U[0].hv_media_nframes());
    sim_console(0, "pattern off");
    sim_run_for(200000);
    CHECK(!U[0].hv_media_file_open(), "'pattern off' closes the file (no stuck open handle)");
    /* 0.74.1 review #4: no card read between the frame wait and the flip,
       at 30 and at 60 fps (the read belongs after the flip) */
    static const double fpsv[] = { 30, 60 };
    for (int k = 0; k < 2; k++) {
        movie_t c;
        movie_make(&c, 128, 90, 8000 + k * 100, cx_mixed);
        char nm[16];
        snprintf(nm, sizeof(nm), "r%d.whm", (int)fpsv[k]);
        whm_everywhere(nm, &c, fpsv[k], 0);
        g_rd_in = g_rd_all = 0;
        sim_set_hook(count_reads);
        char ln[48];
        snprintf(ln, sizeof(ln), "media play %s", nm);
        sim_console(0, ln);
        sim_run_for(1000000 + (int64_t)(90 / fpsv[k] * 1e6) + 500000);
        sim_set_hook(NULL);
        CHECK(g_rd_all > 60 && g_rd_in == 0, "%.0f fps .whm: %d card reads, %d of them inside the draw",
              fpsv[k], g_rd_all, g_rd_in);
    }
}

/* 0.74.1 review #7: a 300 ms TSF dropout on one panel holds the show
   there - it does not end it */
static void s_blip(void)
{
    boot(2);
    movie_t a;
    movie_make(&a, 128, 120, 6500, cx_mixed);              /* 10 s @ 12 fps */
    whm_everywhere("blip.whm", &a, 12, 0);
    int cnd = conductor();
    sim_console(cnd, "fleet media play blip.whm");
    sim_run_until(all_started, 3000000);
    int64_t st0 = U[0].hv_media_start();
    g_net.tsf_drop_u = 1;
    g_net.tsf_drop_at = st0 + 3000000;
    g_net.tsf_drop_len = 300000;
    sim_log_clear(1);
    sim_run(st0 + 9500000);
    int bb = 0, wr0 = 0, os0 = 0, wr1 = 0, os1 = 0;
    int64_t from = g_net.tsf_drop_at + g_net.tsf_drop_len + 200000, to = st0 + 9000000;
    int g0 = file_frames_check(0, &a, 12, st0, to, &bb, &wr0, &os0);
    int g1 = file_frames_check(1, &a, 12, st0, to, &bb, &wr1, &os1);
    (void)from;
    if (getenv("HV_DEBUG")) {
        shown_log_t *L = &g_shown[1];
        for (int i = 0; i < L->n; i++) {
            shown_t *q = &L->v[i];
            int64_t rel = q->tsf - g_net.tsf_drop_at;
            if (rel < -100000 || rel > 900000) continue;
            int64_t g = q->tsf / GRID * GRID;
            int64_t fi = (g - st0) * (int64_t)(12 * 256) / (256LL * 1000000LL);
            printf("    Two flip %+7lld us  cls %d  want %lld %s\n", (long long)rel, q->cls,
                   (long long)(a.id_base + fi), q->cls == a.id_base + fi ? "" : "WRONG");
        }
    }
    CHECK(!strstr(sim_log(1), "stopped") && U[1].hv_media_file_open(),
          "Two's 300 ms dropout did not end the show there (still open, nothing stopped)");
    CHECK(g1 >= g0 - 20 && wr1 - wr0 <= 19 && g0 > 500, "after it, Two draws the frame f(TSF) again: One "
          "%d good lines (%d wrong), Two %d (%d wrong - the held frame for the 18 lines of the dropout)",
          g0, wr0, g1, wr1);
    /* a router reboot (a new timeline) still ends it, on every panel */
    g_net.tsf_drop_len = 0;
}

/* the fleet line runs late on one panel: the slot comes from exec_at */
static void s_fleet_late(void)
{
    int64_t delays[] = { 0, 60000, 150000, 250000, 330000, 700000 };
    int bad = 0;
    for (unsigned i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            g_fail = 0;
            g_net.seed = 77 + i;
            boot(2);
            movie_t a;
            movie_make(&a, 128, 30, 6000, cx_light);
            whm_everywhere("a.whm", &a, 12, 0);
            int cnd = conductor(), oth = cnd ^ 1;
            g_net.cmd_delay_us[oth] = delays[i];
            /* land the issue time just before a 500 ms boundary: the old
               per-unit clock split exactly here */
            int64_t t = g_now, slot = HV_MEDIA_SLOT_US;
            int64_t target = ((t / slot) + 2) * slot - 333000 - 4000;
            sim_run(target);
            sim_console(cnd, "fleet media play a.whm");
            sim_run_until(all_started, 3000000);
            int64_t s0 = U[0].hv_media_start(), s1 = U[1].hv_media_start();
            printf("  type-3 to %s delayed %3lld ms: slots %lld / %lld %s\n", k_names[oth],
                   (long long)(delays[i] / 1000), (long long)s0, (long long)s1, s0 == s1 ? "same" : "SPLIT");
            _exit(s0 == s1 && s0 ? 0 : 1);
        }
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) bad++;
    }
    CHECK(!bad, "'fleet media play': one start slot however late a panel runs the line (FS-12)");
}

/* ===================================== upload + the write token (0.74.2) */
static uint8_t *slurp(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { *n = 0; return NULL; }
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)*n + 1);
    if (fread(b, 1, (size_t)*n, f) != (size_t)*n) {}
    fclose(f);
    return b;
}
static int manifest_hash(int u, const char *name, char *out, size_t on)
{
    char *resp = malloc(65536);
    int st = sim_http(u, METHOD_GET, "/manifest", NULL, 0, htonl(0xC0A80132u), resp, 65536);
    out[0] = 0;
    char key[96];
    snprintf(key, sizeof(key), "\"n\":\"%s\"", name);
    const char *q = st == 200 ? strstr(resp, key) : NULL;
    const char *h = q ? strstr(q, "\"h\":\"") : NULL;
    if (h) {
        h += 5;
        size_t l = strcspn(h, "\"");
        if (l >= on) l = on - 1;
        memcpy(out, h, l);
        out[l] = 0;
    }
    free(resp);
    return st;
}
static void s_upload(void)
{
    boot(2);
    if (!ufn_have(0, "whm_sync_http_token (the write token)", (void *)U[0].whm_sync_http_token)) {
        g_fail = 1;
        return;
    }
    sim_run_for(8000000);                     /* the fleet key reaches Two */
    char t0[40] = "", t1[40] = "";
    U[0].whm_sync_http_token(t0, sizeof(t0));
    U[1].whm_sync_http_token(t1, sizeof(t1));
    CHECK(U[0].hv_sync_keyed() && U[1].hv_sync_keyed() && strlen(t0) == 24 && !strcmp(t0, t1),
          "a keyed fleet shares one 24-hex token (One %s, Two %s)", t0, t1);
    movie_t a;
    movie_make(&a, 128, 10, 8000, cx_light);
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s/../up.whm", hv_sd_root(0));
    write_whm(tmp, &a, 10, 0);
    long n;
    uint8_t *body = slurp(tmp, &n);
    const uint32_t ip = htonl(0xC0A80132u);
    char resp[300], uri[300], p[700];
    struct stat sb;
    /* no token, a wrong one: refused with the way to get it */
    sim_http_auth("");
    int st = sim_http(0, METHOD_PUT, "/media/up.whm", body, (size_t)n, ip, resp, sizeof(resp));
    CHECK(st == 401 && strstr(resp, "http token"), "PUT without the token: %d '%.60s'", st, resp);
    sim_http_auth("Bearer 0123456789abcdef01234567");
    st = sim_http(0, METHOD_PUT, "/media/up.whm", body, (size_t)n, ip, resp, sizeof(resp));
    CHECK(st == 401, "PUT with a wrong token: %d", st);
    sim_http_auth("Bearer 0123");
    st = sim_http(0, METHOD_PUT, "/media/up.whm", body, (size_t)n, ip, resp, sizeof(resp));
    CHECK(st == 401, "PUT with a short token: %d", st);
    snprintf(p, sizeof(p), "%s/media/up.whm", hv_sd_root(0));
    CHECK(stat(p, &sb) != 0, "...and nothing of them on the card");
    /* a refused BIG body: the reason still arrives (0.74.1 drained 1 MiB,
       then closed - lwIP's reset ate the reply) */
    size_t bn = 2600000;
    uint8_t *big = calloc(1, bn);
    sim_http_auth("");
    st = sim_http(0, METHOD_PUT, "/media/big.mp3", big, bn, ip, resp, sizeof(resp));
    CHECK(st == 401 && strstr(resp, "token"), "a refused 2.6 MB PUT gets its 401 and reason, not a reset: %d", st);
    /* the token: as a header, and in the query */
    sim_http_auth("auto");
    st = sim_http(0, METHOD_PUT, "/media/up.whm", body, (size_t)n, ip, resp, sizeof(resp));
    CHECK(st == 201 && !stat(p, &sb) && sb.st_size == n, "PUT with 'Authorization: Bearer': %d '%s', %ld B",
          st, resp, (long)n);
    sim_http_auth("");
    snprintf(uri, sizeof(uri), "/media/q.whm?t=%s", t0);
    st = sim_http(0, METHOD_PUT, uri, body, (size_t)n, ip, resp, sizeof(resp));
    snprintf(p, sizeof(p), "%s/media/q.whm", hv_sd_root(0));
    CHECK(st == 201 && !stat(p, &sb), "PUT with ?t=<token>: %d (stored as q.whm, the query is not the name)", st);
    sim_http_auth("auto");
    /* names: spaces are fine, paths and FAT's reserved characters are not */
    st = sim_http(0, METHOD_PUT, "/media/My%20Clip.whm", body, (size_t)n, ip, resp, sizeof(resp));
    snprintf(p, sizeof(p), "%s/media/My Clip.whm", hv_sd_root(0));
    CHECK(st == 201 && !stat(p, &sb), "'My Clip.whm' (a space): %d", st);
    const char *bad[] = { "/media/..%2Fx.whm", "/media/.h.whm", "/media/x.txt", "/media/%2E%2E%2Fevil.mp3",
                          "/media/a%3Ab.whm", "/media/a%22b.mp3", "/media/a%20.whm", "/media/%20ab.whm",
                          "/media/a%5Cb.whm",
                          "/media/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.whm" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        st = sim_http(0, METHOD_PUT, bad[i], body, (size_t)n, ip, resp, sizeof(resp));
        CHECK(st == 400, "bad name %-26.26s -> %d", bad[i] + 7, st);
    }
    st = sim_http(0, METHOD_PUT, "/media/notwhm.whm", (const uint8_t *)"hello world, not a movie!......"
                  "..........", 40, ip, resp, sizeof(resp));
    CHECK(st == 400, "a .whm without a WHMV header: %d '%s'", st, resp);
    snprintf(p, sizeof(p), "%s/media/notwhm.whm", hv_sd_root(0));
    CHECK(stat(p, &sb) != 0, "...and nothing of it left on the card (temp removed)");
    /* the preflight: every refusal, no body */
    struct { const char *q; int want; const char *auth; } pf[] = {
        { "/upload?n=up.whm&s=1000", 200, "auto" },
        { "/upload?n=My%20Song.mp3&s=5000000", 200, "auto" },
        { "/upload?n=up.whm&s=1000", 401, "" },
        { "/upload?n=a%2Fb.whm&s=1000", 400, "auto" },
        { "/upload?n=up.whm&s=0", 411, "auto" },
        { "/upload?n=up.whm", 411, "auto" },
        { "/upload?n=up.whm&s=70000000", 413, "auto" },
        { "/upload?s=10", 400, "auto" },
    };
    for (unsigned i = 0; i < sizeof(pf) / sizeof(pf[0]); i++) {
        sim_http_auth(pf[i].auth);
        st = sim_http(0, METHOD_GET, pf[i].q, NULL, 0, ip, resp, sizeof(resp));
        CHECK(st == pf[i].want, "preflight %-38s -> %d (want %d)", pf[i].q, st, pf[i].want);
    }
    sim_http_auth("auto");
    hv_card_free_mb[0] = 3;
    st = sim_http(0, METHOD_GET, "/upload?n=film.whm&s=4000000", NULL, 0, ip, resp, sizeof(resp));
    CHECK(st == 507, "preflight: 4 MB with 3 MB free -> %d '%s'", st, resp);
    st = sim_http(0, METHOD_PUT, "/media/film.mp3", big, bn, ip, resp, sizeof(resp));
    CHECK(st == 507, "...and the PUT itself (2.6 MB, 3 MB free, 1 MiB slack): %d, reason heard", st);
    hv_card_free_mb[0] = 900;
    /* the card fills mid-write: the body is still read, the 507 arrives,
       nothing is left behind */
    pid_t pp = fork();
    if (!pp) {
        signal(SIGXFSZ, SIG_IGN);
        struct rlimit rl = { 256 * 1024, 256 * 1024 };
        setrlimit(RLIMIT_FSIZE, &rl);
        char r2[300];
        int s2 = sim_http(0, METHOD_PUT, "/media/full.mp3", big, 900000, ip, r2, sizeof(r2));
        char p2[700];
        struct stat s2b;
        snprintf(p2, sizeof(p2), "%s/media/full.mp3", hv_sd_root(0));
        bool gone = stat(p2, &s2b) != 0;
        snprintf(p2, sizeof(p2), "%s/media/full.mp3.up", hv_sd_root(0));
        gone = gone && stat(p2, &s2b) != 0;
        printf("  card full mid-write: %d '%s', temp %s\n", s2, r2, gone ? "removed" : "LEFT");
        _exit(s2 == 507 && gone ? 0 : 1);
    }
    int cst;
    waitpid(pp, &cst, 0);
    CHECK(WIFEXITED(cst) && !WEXITSTATUS(cst), "the card fills mid-upload: 507 with the reason, no reset, no temp");
    /* a same-size replacement gets its own hash (0.74.1 review #6) */
    char h1[80], h2[80];
    manifest_hash(0, "up.whm", h1, sizeof(h1));
    movie_t b2;
    movie_make(&b2, 128, 10, 9000, cx_light);
    snprintf(tmp, sizeof(tmp), "%s/../up2.whm", hv_sd_root(0));
    write_whm(tmp, &b2, 10, 0);
    long n2;
    uint8_t *body2 = slurp(tmp, &n2);
    if (n2 == n) {
        st = sim_http(0, METHOD_PUT, "/media/up.whm", body2, (size_t)n2, ip, resp, sizeof(resp));
        manifest_hash(0, "up.whm", h2, sizeof(h2));
        CHECK(st == 201 && h1[0] && h2[0] && strcmp(h1, h2), "a same-size replacement: manifest hash %.12s -> %.12s",
              h1, h2);
        st = sim_http(0, METHOD_PUT, "/media/up.whm", body, (size_t)n, ip, resp, sizeof(resp));
        manifest_hash(0, "up.whm", h2, sizeof(h2));
        CHECK(st == 201 && !strcmp(h1, h2), "...and back again: %.12s", h2);
    } else {
        CHECK(0, "test setup: the two movies differ in size (%ld vs %ld)", n, n2);
    }
    /* Two takes the same token; a fleet line keeps a quoted name whole */
    st = sim_http(1, METHOD_PUT, "/media/My%20Clip.whm", body, (size_t)n, ip, resp, sizeof(resp));
    CHECK(st == 201, "upload to Two with the fleet's token: %d", st);
    int cnd = conductor();
    sim_log_clear(0);
    sim_log_clear(1);
    sim_console(cnd, "fleet media play \"My Clip.whm\"");
    sim_run_for(2500000);
    CHECK(strstr(sim_log(0), "'My Clip.whm' 128x64 @10.00 fps, 10 frames") &&
          strstr(sim_log(1), "'My Clip.whm' 128x64 @10.00 fps, 10 frames"),
          "'fleet media play \"My Clip.whm\"' plays it on both (the fleet line keeps the quotes)");
    sim_console(cnd, "fleet media stop");
    sim_run_for(1500000);
    /* the token never travels the fleet link; 'media recv' is a pointer */
    sim_log_clear(0);
    sim_log_clear(1);
    sim_console(cnd, "fleet http token");
    sim_run_for(1500000);
    CHECK(strstr(sim_log(0), "not over the fleet link") && strstr(sim_log(1), "not over the fleet link") &&
          !strstr(sim_log(0), t0) && !strstr(sim_log(1), t0),
          "'fleet http token' is refused on every panel (and prints no token)");
    sim_log_clear(0);
    int rc = sim_console(0, "http token");
    CHECK(rc == 0 && strstr(sim_log(0), t0), "'http token' at the console prints it");
    rc = sim_console(0, "http token new");
    char t2[40] = "";
    U[0].whm_sync_http_token(t2, sizeof(t2));
    CHECK(rc == 1 && !strcmp(t2, t0), "'http token new' on a keyed panel: refused (the key decides), token kept");
    sim_log_clear(0);
    rc = sim_console(0, "media recv 60");
    CHECK(rc == 0 && strstr(sim_log(0), "http token"), "'media recv' points at the token");
    /* the cast endpoint: the same token */
    sim_http_auth("");
    snprintf(uri, sizeof(uri), "/stream/frame?w=128&h=64&pts=10");
    st = sim_http(0, METHOD_POST, uri, a.rle[0], a.len[0], ip, resp, sizeof(resp));
    CHECK(st == 401 && strstr(resp, "http token"), "POST /stream/frame without the token: %d", st);
    snprintf(uri, sizeof(uri), "/stream/frame?w=128&h=64&pts=20&t=%s", t0);
    st = sim_http(0, METHOD_POST, uri, a.rle[0], a.len[0], ip, resp, sizeof(resp));
    CHECK(st == 200, "...with &t=<token> in the query: %d '%s'", st, resp);
    sim_http_auth("auto");
    free(big);
    free(body);
    free(body2);
}

/* ============================== 'sync media' from a hostile manifest */
static void s_sanitize(void)
{
    boot(2);
    const char *man =
        "[{\"n\":\"../../escape.whm\",\"s\":4,\"h\":\"x\"},{\"n\":\"a/b.whm\",\"s\":4,\"h\":\"x\"},"
        "{\"n\":\"ok.whm\",\"s\":4,\"h\":\"x\"},{\"n\":\"notes.txt\",\"s\":4,\"h\":\"x\"},"
        "{\"n\":\"My Song.mp3\",\"s\":4,\"h\":\"x\"},{\"n\":\"good.mp3\",\"s\":4,\"h\":\"x\"},"
        "{\"n\":\"..\\/up.mp3\",\"s\":4,\"h\":\"x\"},{\"n\":\"big.whm\",\"s\":1e12,\"h\":\"x\"}]";
    sim_fake_server("evil", "/manifest", (const uint8_t *)man, strlen(man));
    const char *names[] = { "/media/..%2F..%2Fescape.whm", "/media/a%2Fb.whm", "/media/ok.whm",
                            "/media/notes.txt", "/media/My%20Song.mp3", "/media/good.mp3",
                            "/media/..%2Fup.mp3", "/media/big.whm" };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        sim_fake_server("evil", names[i], (const uint8_t *)"DATA", 4);
    sim_console(1, "sync media evil");
    char p[700];
    struct stat sb;
    snprintf(p, sizeof(p), "%s/media/ok.whm", hv_sd_root(1));
    bool ok1 = !stat(p, &sb);
    snprintf(p, sizeof(p), "%s/media/good.mp3", hv_sd_root(1));
    bool ok2 = !stat(p, &sb);
    snprintf(p, sizeof(p), "%s/media/My Song.mp3", hv_sd_root(1));
    bool ok3 = !stat(p, &sb);
    snprintf(p, sizeof(p), "%s/../escape.whm", hv_sd_root(1));
    bool e1 = !stat(p, &sb);
    snprintf(p, sizeof(p), "%s/escape.whm", hv_sd_root(1));
    bool e2 = !stat(p, &sb);
    snprintf(p, sizeof(p), "%s/up.mp3", hv_sd_root(1));
    bool e3 = !stat(p, &sb);
    snprintf(p, sizeof(p), "%s/media/notes.txt", hv_sd_root(1));
    bool e4 = !stat(p, &sb);
    CHECK(ok1 && ok2, ".whm and .mp3 with safe names were pulled (ok.whm %d, good.mp3 %d)", ok1, ok2);
    CHECK(ok3, "a name with a space is pulled too ('My Song.mp3' %d, 0.74.2)", ok3);
    CHECK(!e1 && !e2 && !e3 && !e4, "nothing written outside /sdcard/media, nothing but .whm/.mp3");
    CHECK(strstr(sim_log(1), "refused") != NULL, "the refusals are printed, with the name");
}

/* ======================================== hostile datagrams at the door */
static int mk15f(uint8_t *b, const char *from, uint32_t seq, int fi, int fn, int plen, int w, int h,
                 uint32_t total, int64_t due, const uint8_t *pl, int lver, int flags)
{
    memset(b, 0, 52);
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 15; b[6] = (uint8_t)lver; b[7] = (uint8_t)flags;
    strncpy((char *)b + 8, from, 16);
    memcpy(b + 24, &seq, 4); b[28] = (uint8_t)fi; b[29] = (uint8_t)fn;
    uint16_t pl16 = (uint16_t)plen, w16 = (uint16_t)w, h16 = (uint16_t)h;
    memcpy(b + 30, &pl16, 2); memcpy(b + 32, &w16, 2); memcpy(b + 34, &h16, 2);
    memcpy(b + 36, &total, 4); memcpy(b + 40, &due, 8);
    if (pl && plen > 0) memcpy(b + 52, pl, (size_t)plen);
    return 52 + (plen > 0 ? plen : 0);
}
/* an RLE fragment (flags 0) in the given layout */
static int mk15(uint8_t *b, const char *from, uint32_t seq, int fi, int fn, int plen, int w, int h,
                uint32_t total, int64_t due, const uint8_t *pl, int lver)
{
    return mk15f(b, from, seq, fi, fn, plen, w, h, total, due, pl, lver, 0);
}
static int lit_frames(int u, int64_t from)
{
    int n = 0;
    for (int i = 0; i < g_shown[u].n; i++)
        if (g_shown[u].v[i].tsf >= from && (g_shown[u].v[i].cls >= 0 || g_shown[u].v[i].cls == CL_GARBAGE)) n++;
    return n;
}
static void s_hostile(void)
{
    boot(2);
    movie_t m;
    movie_make(&m, 128, 4, 9000, cx_flat);                 /* one-fragment frames */
    for (int i = 0; i < 4; i++) if (m.len[i] > HV_LIVE_FRAG_PAY) { printf("  test bug: frame > 1 fragment\n"); g_fail = 1; return; }
    uint8_t b[1700];
    uint32_t evil = htonl(0xC0A80163u);                    /* 192.168.1.99 */
    /* (rc9) strict is auto: on once keyed (the fleet here is) - an unsealed
       fragment is drawn only after 'secure strict off' */
    struct { const char *what; int strict, seal, lit; } pol[] = {
        { "H1a unsealed, 'secure strict off' (grace: honoured with a SEAL warning)", 0, 0, 1 },
        { "H1a unsealed, 'secure strict on'", 1, 0, 0 },
        { "H1a unsealed, the default (rc9: strict once keyed)", -1, 0, 0 },
        { "bad seal tag", 0, 2, 0 } };
    for (int k = 0; k < 4; k++) {
        U[1].hv_sync_strict(pol[k].strict);
        sim_log_clear(1);
        int64_t t = g_now;
        int64_t due = sim_tsf(1) + 300000;
        int n = mk15(b, "Mallory", 77 + k, 0, 1, (int)m.len[k], 128, 64, m.len[k], due, m.rle[k], HV_T15_LVER);
        if (pol[k].seal == 2) { memset(b + n, 0xA5, 16); n += 16; }
        sim_inject(1, evil, b, n);
        sim_run_for(HV_LIVE_DUE_MS * 1000LL + 600000);
        int lit = lit_frames(1, t);
        bool expect_lit = pol[k].lit;
        CHECK(expect_lit ? lit > 0 : lit == 0, "%s: %s", pol[k].what, lit ? "drawn" : "never drawn");
        sim_run_for((HV_LIVE_IDLE_MS + 500) * 1000LL);
    }
    U[1].hv_sync_strict(-1);
    /* the door and the frame law, sealed with the fleet's own key (a keyed
       member can do this; the shape checks must hold anyway) */
    struct { const char *what; int fi, fn, plen, w, h; int64_t dd; uint32_t tot; int lver, flags; int cut; int rc; } c[] = {
        { "H1b frag_n 0, plen 0",                0, 0, 0,    128, 64, 300000, 0,    HV_T15_LVER, 0, 0, -1 },
        { "H2 0.74.0 layout (lver 0)",           0, 1, 100,  128, 64, 300000, 100,  0, 0, 0, 0 },
        { "H3 due 24.8 days ahead",              0, 1, 256,  128, 64, 2147483647LL * 1000, 256, HV_T15_LVER, 0, 0, HV_LV_E_AHEAD },
        { "frag_i >= frag_n",                    3, 2, 1400, 128, 64, 300000, 2000, HV_T15_LVER, 0, 0, HV_LV_E_SHAPE },
        { "total > w*h*4",                       0, 30, 1400, 64, 64, 300000, 40000, HV_T15_LVER, 0, 0, HV_LV_E_SHAPE },
        { "h = 65",                              0, 1, 256,  128, 65, 300000, 256, HV_T15_LVER, 0, 0, HV_LV_E_SHAPE },
        { "plen != the frame's last share",      0, 1, 200,  128, 64, 300000, 256, HV_T15_LVER, 0, 0, HV_LV_E_SHAPE },
        { "datagram 7 B short of its plen",      0, 1, 256,  128, 64, 300000, 256, HV_T15_LVER, 0, 7, 0 },
        { "plen 1401 (> one fragment)",          0, 2, 1401, 128, 64, 300000, 2000, HV_T15_LVER, 0, 0, 0 },
        { "due already past",                    0, 1, 256,  128, 64, -100000, 256, HV_T15_LVER, 0, 0, HV_LV_E_LATE },
#if HV_LVL
        /* 0.76.0-rc3: layout 4 - rc2's layout and an unknown flag at the
           door; a JPEG-flagged frame that is no JPEG past it (a member
           checks a frame only whole, as it draws it) */
        { "rc2's layout 3 (lver 3)",             0, 1, 256,  128, 64, 300000, 256, 3, 0, 0, 0 },
        { "an unknown flag (0x02)",              0, 1, 256,  128, 64, 300000, 256, HV_T15_LVER, 2, 0, 0 },
        { "JPEG flag on bytes that are no JPEG", 0, 1, 256,  128, 64, 300000, 256, HV_T15_LVER, 1, 0, HV_LV_E_DECODE },
#endif
    };
    for (unsigned k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
        uint32_t rx0, door0, tx0, f0, rx1, door1;
        U[1].hv_sync_t15(&rx0, &door0, &tx0, &f0);
        uint32_t d0 = c[k].rc ? U[1].hv_media_drop(c[k].rc) : 0;
        int64_t t = g_now;
        uint8_t pay[1500];
        memset(pay, 1, sizeof(pay));
        int n = mk15f(b, "Two-ish", 500 + k, c[k].fi, c[k].fn, c[k].plen, c[k].w, c[k].h, c[k].tot,
                      sim_tsf(1) + c[k].dd, pay, c[k].lver, c[k].flags);
        n = U[0].hv_sync_seal(b, n);
        n -= c[k].cut;
        sim_inject(1, evil, b, n);
        sim_run_for(HV_LIVE_DUE_MS * 1000LL + 400000);
        U[1].hv_sync_t15(&rx1, &door1, &tx0, &f0);
        uint32_t d1 = c[k].rc ? U[1].hv_media_drop(c[k].rc) : 0;
        bool caught = c[k].rc > 0 ? true : c[k].rc ? d1 > d0 : door1 > door0;
        if (c[k].rc == -1) caught = door1 > door0 || U[1].hv_media_drop(HV_LV_E_SHAPE) > 0;
        CHECK(caught && lit_frames(1, t) == 0, "%-32s refused (%s)", c[k].what,
              c[k].rc == 0 || c[k].rc == -1 ? "at the door" :
              c[k].rc == HV_LV_E_DECODE ? "by the decoder, as it was due" : "by the frame law");
        sim_run_for((HV_LIVE_IDLE_MS + 300) * 1000LL);
    }
    /* H4: 11-fragment frame, fragment 9 twice, fragment 10 never */
    movie_t big;
    movie_make(&big, 128, 2, 9500, cx_heavy);
    uint32_t tot = big.len[0];
    int fn = (int)((tot + 1399) / 1400);
    int64_t due = sim_tsf(1) + 350000;
    int64_t t = g_now;
    uint32_t dup0 = U[1].hv_media_drop(HV_LV_E_DUP);
    for (int i = 0; i < fn; i++) {
        if (i == fn - 1) continue;
        int pl = i < fn - 1 ? 1400 : (int)(tot - (uint32_t)(fn - 1) * 1400);
        int n = mk15(b, "Two-ish", 900, i, fn, pl, 128, 64, tot, due, big.rle[0] + i * 1400, HV_T15_LVER);
        n = U[0].hv_sync_seal(b, n);
        sim_inject(1, evil, b, n);
        if (i == fn - 2) sim_inject(1, evil, b, n);           /* the duplicate */
        sim_run_for(2000);
    }
    sim_run_for(HV_LIVE_DUE_MS * 1000LL + 300000);
    CHECK(lit_frames(1, t) == 0 && U[1].hv_media_drop(HV_LV_E_DUP) > dup0,
          "H4 %d-fragment frame, a duplicate and a hole: deduped, never complete, never drawn", fn);
    /* H5/complete control: all fragments + a duplicate -> drawn exactly once, right */
    sim_run_for((HV_LIVE_IDLE_MS + 300) * 1000LL);
    due = sim_tsf(1) + 350000;
    t = g_now;
    for (int i = 0; i < fn; i++) {
        int pl = i < fn - 1 ? 1400 : (int)(tot - (uint32_t)(fn - 1) * 1400);
        int n = mk15(b, "Two-ish", 901, i, fn, pl, 128, 64, tot, due, big.rle[0] + i * 1400, HV_T15_LVER);
        n = U[0].hv_sync_seal(b, n);
        sim_inject(1, evil, b, n);
        if (i == 3) sim_inject(1, evil, b, n);
        sim_run_for(2000);
    }
    sim_run_for(HV_LIVE_DUE_MS * 1000LL + 100000);
    int good = 0, other = 0;
    for (int i = 0; i < g_shown[1].n; i++) {
        shown_t *s = &g_shown[1].v[i];
        if (s->tsf < t) continue;
        if (s->cls == 9500 && s->strip == 1) good++;
        else if (s->cls >= 0 || s->cls == CL_GARBAGE) other++;
    }
    CHECK(good > 0 && other == 0, "H5 control: the same frame complete (a duplicate of fragment 3 "
          "too) is drawn, correctly, and nothing else");
    /* the lane is One's while it streams: Mallory (even keyed) is ignored */
    sim_run_for((HV_LIVE_IDLE_MS + 300) * 1000LL);
    cast_t *cs = cast_start(0, &m, 10, 0, 30, 0);
    sim_run_for(1000000);
    uint32_t s0 = U[1].hv_media_drop(HV_LV_E_SENDER);
    int n = mk15(b, "Mallory", 4242, 0, 1, (int)m.len[3], 128, 64, m.len[3], sim_tsf(1) + 300000, m.rle[3], HV_T15_LVER);
    n = U[0].hv_sync_seal(b, n);
    sim_inject(1, evil, b, n);
    sim_run_for(100000);
    CHECK(U[1].hv_media_drop(HV_LV_E_SENDER) == s0 + 1, "a keyed stranger's frame while One holds "
          "the lane: dropped (sender)");
    cast_wait(cs);
    sim_run_for((HV_LIVE_IDLE_MS + 500) * 1000LL);
    /* own echo (a broadcast the AP hands back to its sender) */
    uint32_t rx0, d0, tx0, f0, rx1;
    U[1].hv_sync_t15(&rx0, &d0, &tx0, &f0);
    t = g_now;
    n = mk15(b, "Two", 4243, 0, 1, (int)m.len[2], 128, 64, m.len[2], sim_tsf(1) + 300000, m.rle[2], HV_T15_LVER);
    n = U[0].hv_sync_seal(b, n);
    sim_inject(1, evil, b, n);
    sim_run_for(HV_LIVE_DUE_MS * 1000LL + 200000);
    U[1].hv_sync_t15(&rx1, &d0, &tx0, &f0);
    CHECK(rx1 == rx0 && lit_frames(1, t) == 0, "a fragment carrying the panel's own name is "
          "ignored (self-echo)");
    /* a datagram larger than the rx buffer: truncated by recvfrom, refused */
    uint8_t huge[1600], hp[1548];
    memset(hp, 7, sizeof(hp));
    n = mk15(huge, "Two-ish", 999, 0, 2, 1548, 128, 64, 3000, sim_tsf(1) + 300000, hp, 3);
    U[1].hv_sync_t15(&rx0, &d0, &tx0, &f0);
    sim_inject(1, evil, huge, 1600);
    sim_run_for(100000);
    uint32_t d1;
    U[1].hv_sync_t15(&rx1, &d1, &tx0, &f0);
    CHECK(d1 == d0 + 1, "a 1600 B datagram (cut to the 1536 B buffer) is refused at the door");
}

/* ============================================== the peer table (sync.c) */
static void s_peers(void)
{
    boot(3);
    if (!ufn_have(0, "whm_sync_upeers (unicast peer table)", (void *)U[0].whm_sync_upeers)) { g_fail = 1; return; }
    hv_upeer_t pe[8];
    int n = U[0].whm_sync_upeers(pe, 8);
    bool right = n == 2;
    for (int i = 0; i < n; i++) {
        int v = !strcmp(pe[i].name, "Two") ? 1 : !strcmp(pe[i].name, "Three") ? 2 : -1;
        right = right && v > 0 && pe[i].ip == sim_ip(v);
    }
    CHECK(right, "One learned Two and Three at their own addresses from their announces");
    /* spoofed announces: off-subnet, and a second name on Three's address */
    uint8_t a[62];
    memset(a, 0, sizeof(a));
    memcpy(a, "WHML", 4); a[4] = 1; a[5] = 1; a[6] = 2;
    strcpy((char *)a + 10, "Ghost");
    sim_inject(0, htonl(0x0A000005u), a, sizeof(a));        /* 10.0.0.5 */
    strcpy((char *)a + 10, "Phantom");
    sim_inject(0, sim_ip(2), a, sizeof(a));                 /* Three's address */
    sim_run_for(50000);
    n = U[0].whm_sync_upeers(pe, 8);
    int ghost = 0, at3 = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(pe[i].name, "Ghost")) ghost++;
        if (pe[i].ip == sim_ip(2)) at3++;
    }
    CHECK(!ghost && at3 == 1 && n == 2, "an off-subnet announce is ignored; two names never get two "
          "copies at one address (%d entries)", n);
    /* 0.74.1 review #3: a LAN host announcing as "Two" from .99, every
       second - Two is verified, so it never moves and gains no second
       address */
    const uint32_t evil = htonl(0xC0A80163u);
    strcpy((char *)a + 10, "Two");
    for (int k = 0; k < 10; k++) {
        sim_inject(0, evil, a, sizeof(a));
        sim_run_for(1000000);
    }
    n = U[0].whm_sync_upeers(pe, 8);
    int two_real = 0, two_evil = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(pe[i].name, "Two") && pe[i].ip == sim_ip(1)) two_real++;
        if (pe[i].ip == evil) two_evil++;
    }
    CHECK(two_real == 1 && !two_evil, "10 s of unsealed announces as 'Two' from .99: Two stays at its own "
          "address, .99 gets nothing (%d real, %d at .99)", two_real, two_evil);
    /* a REPLAY of Two's verified copy (a valid tag for Two's address),
       sent from .99: the address binding fails it; from Two's own
       address it is the real thing */
    uint8_t vc[62 + 4 + 16];            /* announce + extension + tag */
    memcpy(vc, a, 62);
    memset(vc + 62, 0, 4);
    U[1].hv_sync_ann_tag(vc, 66, sim_ip(1), vc + 66);
    sim_inject(0, evil, vc, sizeof(vc));
    sim_run_for(50000);
    n = U[0].whm_sync_upeers(pe, 8);
    two_evil = 0;
    for (int i = 0; i < n; i++) if (pe[i].ip == evil) two_evil++;
    CHECK(!two_evil && strstr(sim_log(0), "fails its tag"),
          "Two's verified copy replayed from .99 fails the address binding (and says so)");
    /* (rc8, the rc7 audit's M-7) a copy replayed from Two's own address -
       its tag good - is not used, and the line says why, with the TSFs */
    sim_log_clear(0);
    int64_t tz0 = sim_tsf(0);
    memcpy(vc + 46, &tz0, 8);                 /* whm_ann_t.tsf_us */
    U[1].hv_sync_ann_tag(vc, 66, sim_ip(1), vc + 66);
    sim_inject(0, sim_ip(1), vc, sizeof(vc));
    sim_run_for(20000);
    sim_inject(0, sim_ip(1), vc, sizeof(vc));  /* the same copy again */
    sim_run_for(20000);
    char rw[120];
    snprintf(rw, sizeof(rw), "not used: its TSF %lld is not after the last copy's %lld",
             (long long)tz0, (long long)tz0);
    CHECK(strstr(sim_log(0), rw) != NULL, "(rc8) Two's copy sent twice from its own address: the "
          "second is not used, and the line says why (its TSF, the last copy's)");
    /* names the fleet has not verified (a 0.74.1 panel, say) keep working:
       a second address is kept beside the first, never more than two */
    strcpy((char *)a + 10, "Legacy");
    uint32_t lg[3] = { htonl(0xC0A80132u), htonl(0xC0A80133u), htonl(0xC0A80134u) };
    for (int k = 0; k < 3; k++) {
        sim_inject(0, lg[k], a, sizeof(a));
        sim_run_for(300000);
    }
    n = U[0].whm_sync_upeers(pe, 8);
    int nleg = 0, leg_last2 = 0;
    for (int i = 0; i < n; i++)
        if (!strcmp(pe[i].name, "Legacy")) {
            nleg++;
            if (pe[i].ip == lg[1] || pe[i].ip == lg[2]) leg_last2++;
        }
    CHECK(nleg == 2 && leg_last2 == 2, "an unverified name keeps its two newest addresses (%d entries)", nleg);
    /* expiry: Three goes silent - its entry ages out, the fan-out shrinks */
    sim_run_for(6000000);           /* Three's own announce re-claims its address */
    extern int hv_unit_down[];
    hv_unit_down[2] = 1;
    sim_run_for((HV_UPEER_TTL_MS + 6000) * 1000LL);
    n = U[0].whm_sync_upeers(pe, 8);
    bool gone = true;
    for (int i = 0; i < n; i++) if (pe[i].ip == sim_ip(2)) gone = false;
    CHECK(gone && n == 1, "a silent peer expires after %d s (%d left)", HV_UPEER_TTL_MS / 1000, n);
}

/* ======================= the adaptive fleet lead (0.74.2, W10) */
static void s_lead(void)
{
    g_net.dtim = 1;                       /* the owner's AP */
    boot(2);
    char why[80];
    uint32_t l0 = U[0].hv_sync_lead_eff(why, sizeof(why));
    CHECK(l0 == 333000, "no delay reports yet: the configured lead (%u ms, '%s')", l0 / 1000, why);
    int cnd = conductor();
    for (int k = 0; k < 12; k++) {        /* fleet lines: each a delay sample */
        sim_console(cnd, "fleet media stop");
        sim_run_for(400000);
    }
    sim_run_for(12000000);                /* two announce rounds carry them */
    uint32_t l1 = U[cnd].hv_sync_lead_eff(why, sizeof(why));
    CHECK(l1 >= 120000 && l1 < 200000 && strstr(why, "adaptive"),
          "with every peer's report the lead adapts: %u ms ('%s')", l1 / 1000, why);
    /* a 0.74.1 peer (announces, never a verified copy): back to the
       configured lead */
    uint8_t a[62];
    memset(a, 0, sizeof(a));
    memcpy(a, "WHML", 4); a[4] = 1; a[5] = 1; a[6] = 2;
    strcpy((char *)a + 10, "Legacy");
    strcpy((char *)a + 26, "0.74.1");
    sim_inject(cnd, htonl(0xC0A80150u), a, sizeof(a));
    sim_run_for(100000);
    uint32_t l2 = U[cnd].hv_sync_lead_eff(why, sizeof(why));
    CHECK(l2 == 333000 && strstr(why, "Legacy"), "a peer without a report: the configured lead again "
          "(%u ms, '%s')", l2 / 1000, why);
    /* and a fleet line still lands on time everywhere at the adapted lead:
       the media start slot is the same on both */
    sim_run_for(35000000);                /* Legacy ages out */
    uint32_t l3 = U[cnd].hv_sync_lead_eff(why, sizeof(why));
    movie_t m;
    movie_make(&m, 128, 30, 4000, cx_light);
    whm_everywhere("l.whm", &m, 12, 0);
    sim_log_clear(0);
    sim_log_clear(1);
    sim_console(cnd, "fleet media play l.whm");
    sim_run_until(all_started, 3000000);
    int64_t s0 = U[0].hv_media_start(), s1 = U[1].hv_media_start();
    int oth = cnd ^ 1;
    const char *ex = strstr(sim_log(oth), "fleet: exec 'media play l.whm' (");
    int lag = ex ? atoi(ex + strlen("fleet: exec 'media play l.whm' (")) : 9999;
    CHECK(l3 < 200000 && s0 == s1 && s0 && lag < 30, "at the adapted lead (%u ms) a fleet line runs on "
          "time on %s (%+d ms vs deadline), one start slot", l3 / 1000, k_names[oth], lag);
}

/* ===================================== the races (#4, #9): forced interleaving
   (every scenario also aborts if file I/O or a yield ever happens inside a
   critical section - sim.c checks it on every call) */
static int lit_frames(int u, int64_t from);
static int g_hk_unit = -1, g_hk_nth, g_hk_count, g_hk_did;
static void (*g_hk_act)(int u);
static void hook(int u, const char *op)
{
    if (u != g_hk_unit || strcmp(op, "fread")) return;
    if (g_hk_did || ++g_hk_count != g_hk_nth) return;
    g_hk_did = 1;
    g_hk_act(u);        /* ANOTHER TASK runs at exactly this instant */
}
static int g_hk_live;
static void act_rx_and_requests(int u)
{
    /* while the UI task is inside fread: either the rx task completes a
       live frame (B-9's case), or the console posts stop, play, live, play */
    if (g_hk_live) {
        uint8_t pl[256];
        memset(pl, 3, sizeof(pl));
        for (int y = 0; y < 64; y++) pl[y * 4] = 128;
        if (U[u].whm_media_live_frag)
#if HV_LVL
            U[u].whm_media_live_frag("Ghost", 1, 0, 0, 1, 128, 64, 256, sim_tsf(u) + 300000, pl, 256);
#else
            U[u].whm_media_live_frag("Ghost", 1, 0, 1, 128, 64, 256, sim_tsf(u) + 300000, pl, 256);
#endif
        else if (U[u].whm_media_live_rx)        /* a 0.74.0 tree: its rx entry */
            U[u].whm_media_live_rx(1, 0, 1, 128, 64, 0, pl, 256, sim_tsf(u));
        return;
    }
    sim_console(u, "media stop");
    sim_console(u, "media play b.whm");
    sim_console(u, "media live");
    sim_console(u, "media play a.whm");
}
/* #4: a second play lands inside the first one's open + index. Whoever is
   reading, ANOTHER task acts now: on 0.74.1 the UI task indexes, so the
   console posts play/stop/play; on 0.74.0 the console task indexed, so the
   UI task draws a grid line in the middle of it (the review's case). */
static void act_play_b(int u)
{
    if (strstr(sim_cur_name(), "/ui")) {
        sim_console(u, "media play b.whm");
        sim_console(u, "media stop");
        sim_console(u, "media play b.whm");
    } else if (U[u].whm_media_tick) {
        U[u].whm_media_tick(sim_tsf(u) + 6000000);
    }
}
static void s_races(void)
{
    boot(2);
    movie_t a, b;
    movie_make(&a, 128, 300, 11000, cx_light);
    movie_make(&b, 128, 40, 12000, cx_light);
    whm_everywhere("a.whm", &a, 30, 1);
    whm_everywhere("b.whm", &b, 10, 1);
    sim_set_hook(hook);
    /* the media pattern held first ('pattern media'), the natural flow the
       review used: on 0.74.0 that is what put the UI task in the file */
    sim_console(0, "pattern media");
    sim_run_for(200000);
    /* #9: during the UI task's frame read, the rx task and the console act */
    int crashes = 0, sig = 0;
    for (int live = 0; live < 2; live++)
        for (int nth = 1; nth <= 40; nth += 3) {
            fflush(stdout);
            pid_t p = fork();
            if (!p) {
                sim_console(0, "media play a.whm");
                sim_run_for(1200000);
                g_hk_unit = 0; g_hk_nth = nth; g_hk_count = 0; g_hk_did = 0;
                g_hk_act = act_rx_and_requests; g_hk_live = live;
                int64_t th = g_now;
                while (!g_hk_did && g_now < th + 4000000) sim_run_for(5000);
                sim_run_for(250000);
                /* without the live frame the last request (play a.whm) wins;
                   with it, the complete live frame preempts the file */
                bool ok = g_hk_did &&
                          (live ? U[0].hv_media_state() == 2 && !U[0].hv_media_file_open()
                                : U[0].hv_media_file_open() && U[0].hv_media_nframes() == 300 &&
                                  U[0].hv_media_nidx() > 0 && U[0].hv_media_state() == 1);
                if (!ok || getenv("HV_DEBUG"))
                    printf("    race nth %d live %d: hooked %d state %d open %d nframes %u nidx %u\n",
                           nth, live, g_hk_did, U[0].hv_media_state(), U[0].hv_media_file_open(),
                           U[0].hv_media_nframes(), U[0].hv_media_nidx());
                int64_t tl = g_now - 250000;
                sim_run_for(1500000);
                if (live) ok = ok && lit_frames(0, tl) > 0;
                _exit(ok ? 0 : 1);
            }
            int st;
            waitpid(p, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st)) crashes++;
            if (WIFSIGNALED(st)) sig++;
            else if (WIFEXITED(st) && WEXITSTATUS(st) > 1) sig++;   /* ASan abort */
        }
    if (crashes) printf("  %d of 28 interleavings failed: %d crashed, %d ended in the wrong state\n",
                        crashes, sig, crashes - sig);
    CHECK(!crashes, "#9 INSIDE the UI task's file reads (14 interleavings each): a live frame "
          "completing there preempts the file and is drawn; stop/play/live/play posted there: "
          "the last request wins, a.whm indexed whole; no crash");
    /* #4: a second play lands inside the first one's open + index */
    crashes = 0;
    sig = 0;
    for (int nth = 1; nth <= 20; nth += 2) {
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            g_hk_unit = 0; g_hk_nth = nth; g_hk_count = 0; g_hk_did = 0; g_hk_act = act_play_b;
            sim_console(0, "media play a.whm");
            sim_run_for(2500000);
            bool ok = g_hk_did && U[0].hv_media_file_open() && U[0].hv_media_nframes() == 40;
            _exit(ok ? 0 : 1);
        }
        int st;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) crashes++;
        if (WIFSIGNALED(st) || (WIFEXITED(st) && WEXITSTATUS(st) > 1)) sig++;
    }
    if (crashes) printf("  %d of 10 interleavings failed: %d crashed, %d ended in the wrong state\n",
                        crashes, sig, crashes - sig);
    CHECK(!crashes, "#4 another task acts inside a.whm's open/index (10 interleavings): no "
          "crash, the index whole, the last play wins (b.whm, 40 frames)");
}

/* ========================================= the .whm parser (run under ASan) */
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void s_parser(void)
{
    boot(1);
    movie_t a;
    movie_make(&a, 128, 8, 13000, cx_light);
    char p[700];
    snprintf(p, sizeof(p), "%s/media/good.whm", hv_sd_root(0));
    write_whm(p, &a, 10, 1);
    FILE *f = fopen(p, "rb");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *good = malloc((size_t)n);
    if (fread(good, 1, (size_t)n, f) != (size_t)n) {}
    fclose(f);
    /* evil1: nframes so large nframes*4 wraps; evil2: a frame size near 4 G */
    uint8_t *e = malloc((size_t)n);
    memcpy(e, good, (size_t)n);
    put32(e + 12, 0x40000001u);
    snprintf(p, sizeof(p), "%s/media/evil1.whm", hv_sd_root(0));
    f = fopen(p, "wb"); fwrite(e, 1, (size_t)n, f); fclose(f);
    memcpy(e, good, (size_t)n);
    put32(e + 32, 0xFFFFFFF4u);
    snprintf(p, sizeof(p), "%s/media/evil2.whm", hv_sd_root(0));
    f = fopen(p, "wb"); fwrite(e, 1, (size_t)n, f); fclose(f);
    sim_log_clear(0);
    sim_console(0, "media play evil1.whm");
    sim_run_for(1000000);
    bool r1 = !U[0].hv_media_file_open() && strstr(sim_log(0), "evil1.whm");
    sim_console(0, "media play evil2.whm");
    sim_run_for(1000000);
    bool r2 = !U[0].hv_media_file_open();
    CHECK(r1 && r2, "evil1 (nframes*4 wraps) and evil2 (frame size 0xFFFFFFF4) refused, no overflow");
    /* truncations and random mutations, each played through */
    uint32_t seed = 12345;
    int played = 0, refused = 0;
    for (int it = 0; it < 160; it++) {
        long len = n;
        memcpy(e, good, (size_t)n);
        if (it < 40) len = 1 + (long)((uint32_t)it * 37u % (uint32_t)n);
        else {
            int k = 1 + (int)(h32(seed++) % 6);
            for (int j = 0; j < k; j++) {
                uint32_t pos = h32(seed++) % (uint32_t)(it < 100 ? 64 : n);
                e[pos] = (uint8_t)h32(seed++);
            }
        }
        snprintf(p, sizeof(p), "%s/media/fz%d.whm", hv_sd_root(0), it);
        f = fopen(p, "wb"); fwrite(e, 1, (size_t)len, f); fclose(f);
        char line[64];
        snprintf(line, sizeof(line), "media play fz%d.whm", it);
        sim_console(0, line);
        sim_run_for(900000);
        if (U[0].hv_media_file_open()) played++; else refused++;
        sim_console(0, "media stop");
        sim_run_for(50000);
        unlink(p);
    }
    CHECK(1, "160 truncated/mutated files played through: %d opened, %d refused, no memory error "
          "(ASan build aborts on one)", played, refused);
}

/* ============================== TSF reset (router reboot) mid-stream / mid-file */
static void s_tsf_reset(void)
{
    boot(2);
    movie_t m;
    movie_make(&m, 128, 200, 14000, cx_light);
    cast_t *c = cast_start(0, &m, 10, 0, 80, 0);
    sim_run_for(3000000);
    g_net.tsf_jump_at = g_now;
    g_net.tsf_jump_by = 10LL * 86400 * 1000000;            /* 10 days back */
    sim_run_for(300000);
    bool stopped = strstr(sim_log(1), "jumped") != NULL;   /* 0.74.1: "jumped back" */
    cast_wait(c);
    sim_run_for(800000);
    /* frames after the jump: shown again, in step */
    int64_t from = g_net.tsf_jump_at - g_net.tsf_jump_by + 1500000;
    live_rep_t r;
    live_check(c, from, sim_tsf(0) + 1, &r);
    live_print("after the jump", &r);
    CHECK(stopped, "the followers noticed the clock jump and said so");
    CHECK(live_clean(&r) && r.shown[0] > 20 && r.shown[1] > 20, "the stream resumed on the new "
          "timeline, in step (One %d, Two %d frames)", r.shown[0], r.shown[1]);
}

/* WALKER INPUTS AT THE DOOR (0.74.2 review #5): an input is read by its
   exact size - v2 36 B (a 0.74.1 panel), 52 B sealed (a keyed 0.74.1
   panel), v3 44 B, 60 B sealed. ">= 44 is v3" took a sealed v2 for v3 and
   dropped it without a word: a keyed 0.74.1 panel's inputs never reached
   the walker. (From the 0.74.2 adversarial review's harness.) */
static void s_walker_in(void)
{
    boot(2);
    if (!U[1].hv_ui_wkq_n) { CHECK(0, "this tree has no walker input queue to watch"); return; }
    /* (rc9) a keyed panel takes sealed inputs only (strict once keyed); the
       unsealed forms reach it again with 'secure strict off' (rows 4-5) */
    static const struct { int len, sealed, reach, grace; const char *what; } t[6] = {
        { 36, 0, 0, 0, "v2 (36 B, unsealed) is refused by a keyed panel" },
        { 36, 1, 1, 0, "v2 sealed (52 B, a keyed 0.74.1 panel) reaches the walker" },
        { 44, 0, 0, 0, "v3 (44 B, unsealed) is refused by a keyed panel" },
        { 44, 1, 1, 0, "v3 sealed (60 B) reaches the walker" },
        { 36, 0, 1, 1, "v2 unsealed reaches it after 'secure strict off'" },
        { 44, 0, 1, 1, "v3 unsealed reaches it after 'secure strict off'" },
    };
    for (int k = 0; k < 6; k++) {
        U[1].hv_sync_strict(t[k].grace ? 0 : -1);
        uint8_t b[44 + 16];
        memset(b, 0, sizeof(b));
        memcpy(b, "WHML", 4); b[4] = 2; b[5] = 11; b[6] = 4;    /* jump */
        uint32_t ex = 100 + k, seq = 7000 + k;
        memcpy(b + 8, &ex, 4); memcpy(b + 12, &seq, 4);
        strcpy((char *)b + 16, "Legacy");
        int64_t an = 5;
        if (t[k].len == 44) memcpy(b + 36, &an, 8);
        int n = t[k].sealed ? U[0].hv_sync_seal(b, t[k].len) : t[k].len;
        int q0 = U[1].hv_ui_wkq_n();
        sim_inject(1, sim_ip(0), b, n);
        sim_run_for(50000);
        int q1 = U[1].hv_ui_wkq_n();
        CHECK(n == t[k].len + 16 * t[k].sealed && (t[k].reach ? q1 > q0 : q1 == q0),
              "%s (%d B on the wire)", t[k].what, n);
    }
    U[1].hv_sync_strict(-1);
}

/* SIGNED LINES AFTER A ROUTER REBOOT (0.74.2 review #4): the TSF restarts
   lower, and the replay window kept the old timeline's nonces - every
   signed line was REPLAY/EXPIRED until each panel rebooted. (From the
   0.74.2 adversarial review's harness.) */
static void s_tsf_cmd(void)
{
    boot(2);
    int cnd = conductor(), oth = cnd ^ 1;
    sim_console(cnd, "fleet media stop");
    sim_run_for(2000000);
    int before = strstr(sim_log(oth), "fleet: exec 'media stop'") != NULL;
    g_net.tsf_jump_at = g_now;
    g_net.tsf_jump_by = 10LL * 86400 * 1000000;            /* 10 days back */
    sim_run_for(15000000);                                 /* re-settle */
    sim_log_clear(oth);
    sim_console(cnd, "fleet media stop");
    sim_run_for(3000000);
    const char *l = sim_log(oth);
    int ran = strstr(l, "fleet: exec 'media stop'") != NULL;
    int rep = strstr(l, "REPLAY/EXPIRED") != NULL;
    CHECK(before, "before the reboot a signed line runs on %s", k_names[oth]);
    CHECK(ran && !rep, "after the router reboots (TSF 10 days back) a "
          "signed line still runs on %s (ran %d, dropped as a replay %d)",
          k_names[oth], ran, rep);
}

/* THE LEAD WHEN A UNICAST COPY IS LOST (0.74.2 review #8): the adapted
   lead (~120 ms) covers the unicast path only; a fleet line whose unicast
   copy the MAC gave up on reached the other panel through the broadcast
   net, held for the DTIM - up to 307 ms, past its deadline. Each line's
   unicast copy now goes again at +60 ms. Five lines, the DTIM phase walked
   across one period. (From the 0.74.2 adversarial review's harness.) */
static void s_lead_loss(void)
{
    g_net.dtim = 1;
    boot(2);
    char why[80];
    int cnd = conductor(), oth = cnd ^ 1;
    for (int k = 0; k < 12; k++) { sim_console(cnd, "fleet media stop"); sim_run_for(400000); }
    sim_run_for(12000000);
    movie_t m;
    movie_make(&m, 128, 30, 4000, cx_light);
    whm_everywhere("l.whm", &m, 12, 0);
    int worst = -9999, nlate = 0, diff = 0, tries = 5;
    for (int k = 0; k < tries; k++) {
        for (int j = 0; j < 34; j++) {     /* fast samples refill the delay
                                              ring (on a panel, the walker's
                                              30 Hz keyframes do) */
            sim_console(cnd, "fleet media stop"); sim_run_for(150000);
        }
        sim_run_for(12000000 + 61000 * k);         /* reports; walk the DTIM */
        sim_console(cnd, "media stop"); sim_console(oth, "media stop");
        sim_run_for(500000);
        sim_log_clear(0); sim_log_clear(1);
        uint64_t lost0 = g_ns.lost;
        g_net.drop_u_type = 3;                     /* the line's first */
        g_net.drop_u_n = 1;                        /* unicast copy only */
        sim_console(cnd, "fleet media play l.whm");
        g_net.drop_u_n = 0;
        sim_run_until(all_started, 3000000);
        sim_run_for(500000);
        const char *key = "fleet: exec 'media play l.whm' (";
        const char *ex = strstr(sim_log(oth), key);
        int lag = ex ? atoi(ex + strlen(key)) : 9999;
        int64_t s0 = U[0].hv_media_start(), s1 = U[1].hv_media_start();
        printf("  line %d: lead %u ms, %llu datagram(s) lost; %s ran it %+d ms "
               "vs its deadline; start slots %s\n", k,
               U[cnd].hv_sync_lead_eff(why, sizeof(why)) / 1000,
               (unsigned long long)(g_ns.lost - lost0), k_names[oth], lag,
               s0 == s1 ? "the same" : "DIFFER");
        if (lag > worst) worst = lag;
        if (lag > 30) nlate++;
        if (s0 != s1) diff++;
    }
    CHECK(nlate == 0 && diff == 0, "at the adapted lead, a line whose "
          "unicast copy is lost still runs on time on both panels (%d of %d "
          "late, worst %+d ms; %d started apart)", nlate, tries, worst, diff);
}

/* THE FLEET'S FIRMWARE (0.74.2-rc6; the owner, 19:06: "when we run the
   ota against just one unit in the fleet it works but when we run two one
   of them times out"). One's /fw streamed the whole slot on the HTTP
   server's one task: a second panel waited behind the first stream and
   gave up. Here the slot is 3 MB, the image in it 2,024,832 B (rc5's), the
   rest stale bytes; one chunk takes 1 ms on the link (~0.5 s an image).
   rc6: the image alone to a panel that asks, the whole slot (0xFF past
   the image) to one that doesn't; four panels at once - three stream
   together, the fourth is told 503 + Retry-After and gets it on its next
   try; and while they stream the server still answers at once. */
#define FW_SLOT (3u << 20)
#define FW_IMG 2024832u
static uint8_t *g_fw_slot;
static sim_fw_rx_t g_fwr[5];
static int g_fwd;
static void fw_pull_task(void *arg)
{
    int i = (int)(intptr_t)arg;
    sim_http_fw(0, "/fw", i == 4 ? NULL : "image", &g_fwr[i]);
    g_fwd++;
}
static bool fw_all_done(void) { return g_fwd >= 5; }
static void s_fw_serve(void)
{
    boot(2);
    g_fw_slot = malloc(FW_SLOT);
    for (uint32_t i = 0; i < FW_SLOT; i++)
        g_fw_slot[i] = i < FW_IMG ? (uint8_t)h32(i * 2654435761u + 7) : 0xA5;
    g_fw_slot[0] = 0xE9;                     /* an image starts like one */
    hv_fw.b = g_fw_slot; hv_fw.size = FW_SLOT; hv_fw.image_len = FW_IMG;
    hv_send_us = 1000;
    g_fw_client_ip = htonl(0xC0A80164u);     /* the pulling panel: .1.100 */
    sim_fw_rx_t a, b;
    /* the image will not map: the old way, on the server's task, still
       serves it (and the image alone when asked) */
    hv_fw.no_map = 1;
    sim_http_fw(0, "/fw", "image", &a);
    CHECK(a.status == 200 && a.n == FW_IMG && !memcmp(a.body, g_fw_slot, FW_IMG) &&
          atol(a.x_len) == (long)FW_IMG && strstr(sim_log(0), "the old way"),
          "no map: served the old way, the image alone (%d, %zu B)", a.status, a.n);
    free(a.body);
    hv_fw.no_map = 0;
    sim_http_fw(0, "/fw", "image", &a);
    bool img_ok = a.status == 200 && a.n == FW_IMG &&
                  !memcmp(a.body, g_fw_slot, FW_IMG) && atol(a.x_len) == (long)FW_IMG;
    CHECK(img_ok, "a panel that asks gets the image alone, its length said (%d, %zu B, "
          "X-WHM-FW-Len '%s')", a.status, a.n, a.x_len);
    sim_http_fw(0, "/fw", NULL, &b);
    bool ff = b.n == FW_SLOT;
    for (uint32_t i = FW_IMG; ff && i < FW_SLOT; i++) ff = b.body[i] == 0xFF;
    bool slot_ok = b.status == 200 && b.n == FW_SLOT && !b.x_len[0] &&
                   !memcmp(b.body, g_fw_slot, FW_IMG) && ff;
    CHECK(slot_ok, "a panel up to rc5 (no ask) gets the whole slot: the image, then 0xFF "
          "(%d, %zu B)", b.status, b.n);
    free(a.body); free(b.body);
    /* four panels at once (their erase ended together), and a fifth, an
       old one, a moment later; then the server's page while they stream */
    g_fwd = 0;
    for (int i = 0; i < 5; i++) {
        sim_spawn("fw_pull", fw_pull_task, (void *)(intptr_t)i);
        if (i == 3) sim_run_for(30000);
    }
    sim_run_for(100000);
    char page[256];
    int64_t tq = g_now;
    int ps = sim_http(0, METHOD_GET, "/", NULL, 0, 0, page, sizeof(page));
    int64_t pw = g_now - tq;
    sim_run_until(fw_all_done, 60000000);
    int ok200 = 0, busy = 0, first_busy = -1;
    int64_t first_end = INT64_MAX, last_start = 0;
    for (int i = 0; i < 5; i++) {
        bool whole = g_fwr[i].status == 200 &&
                     (i == 4 ? g_fwr[i].n == FW_SLOT : g_fwr[i].n == FW_IMG) &&
                     !memcmp(g_fwr[i].body, g_fw_slot, FW_IMG);
        if (whole) {
            ok200++;
            if (g_fwr[i].t_last < first_end) first_end = g_fwr[i].t_last;
            if (g_fwr[i].t_first > last_start) last_start = g_fwr[i].t_first;
        }
        if (g_fwr[i].status == 503 && atoi(g_fwr[i].x_retry) == 5) {
            busy++;
            if (first_busy < 0) first_busy = i;
        }
        if (getenv("HV_DEBUG"))
            printf("    pull %d: %d, %zu B, retry '%s', first %+.3f s, last %+.3f s\n", i,
                   g_fwr[i].status, g_fwr[i].n, g_fwr[i].x_retry,
                   (g_fwr[i].t_first - g_fwr[i].t_ask) / 1e6,
                   (g_fwr[i].t_last - g_fwr[i].t_ask) / 1e6);
    }
    CHECK(ok200 == 3 && busy == 2, "five panels at once: three stream together (%d whole), "
          "the two past them told 503 + Retry-After 5 (%d)", ok200, busy);
    CHECK(ok200 >= 2 && last_start < first_end, "the three overlap - each began before any "
          "ended (the last began %+.3f s, the first ended %+.3f s)",
          (last_start - tq) / 1e6, (first_end - tq) / 1e6);
    CHECK(ps == 200 && pw < 50000, "while they stream the server answers its page at once "
          "(%d in %.1f ms)", ps, pw / 1000.0);
    /* the told-to-wait panels come back: they get it now */
    int again = 0;
    for (int k = 0; k < 2; k++) {
        sim_fw_rx_t c;
        sim_http_fw(0, "/fw", "image", &c);
        again += c.status == 200 && c.n == FW_IMG && !memcmp(c.body, g_fw_slot, FW_IMG);
        free(c.body);
    }
    CHECK(again == 2, "the two that were told to wait get the image on their next try (%d)",
          again);
    /* (rc7) the source names who it fed: the server's socket is IPv6, an
       IPv4 panel ::ffff:a.b.c.d - rc6 logged every one of them as "?" */
    const char *lg = sim_log(0);
    int named = 0;
    for (const char *q = lg; (q = strstr(q, "fw: served ")); q++) {
        char ln[160];
        size_t k = strcspn(q, "\n");
        snprintf(ln, sizeof(ln), "%.*s ", (int)(k < 150 ? k : 150), q);
        named += strstr(ln, ") to 192.168.1.100 ") != NULL;
    }
    CHECK(named == 8 && !strstr(lg, ") to ?"), "the source's log names the panel it fed "
          "('fw: served ... to 192.168.1.100': %d of 8 lines, none 'to ?')", named);
    for (int i = 0; i < 5; i++) free(g_fwr[i].body);
    hv_send_us = 0;
    g_fw_client_ip = 0;
}

/* SYNC MEDIA, PANEL TO PANEL (0.74.2-rc6; the owner, 19:20: "I hadn't
   tested it in a while and just tried to copy the media from unit one to
   three and nothing seems to have happened"). One holds five files - mp3s
   and clips, a name with a space, up to 600 KB; 'fleet @Three sync media
   @one.local' typed on One; then 'sync media one.local' on Two's own
   console. Every file arrives byte for byte, and the run is reported. */
static void s_media_pull(void)
{
    boot(3);
    static const struct { const char *n; size_t sz; } f[5] = {
        { "track1.mp3", 600000 }, { "Night Ride.mp3", 250000 }, { "clip.whm", 90000 },
        { "a.whm", 4096 }, { "tiny.mp3", 17 },
    };
    for (int i = 0; i < 5; i++) {
        char p[700];
        snprintf(p, sizeof(p), "%s/media/%s", hv_sd_root(0), f[i].n);
        FILE *fp = fopen(p, "wb");
        for (size_t k = 0; fp && k < f[i].sz; k++) fputc((int)(h32((uint32_t)(k * 31 + i)) & 255), fp);
        if (fp) fclose(fp);
    }
    sim_run_for(500000);
    /* the fleet line goes from the conductor (on the bench: One) to a panel
       that isn't One; the console line runs on the third */
    int cnd = conductor();
    int tgt = cnd == 2 ? 1 : 2, con = 3 - tgt;
    char fl[96];
    snprintf(fl, sizeof(fl), "fleet @%s sync media @one.local", k_names[tgt]);
    for (int pass = 0; pass < 2; pass++) {
        int u = pass ? con : tgt;
        sim_log_clear(u);
        int rc = pass ? sim_console(con, "sync media one.local")
                      : sim_console(cnd, fl);
        sim_run_for(8000000);
        int same = 0;
        for (int i = 0; i < 5; i++) {
            char p0[700], p1[700];
            snprintf(p0, sizeof(p0), "%s/media/%s", hv_sd_root(0), f[i].n);
            snprintf(p1, sizeof(p1), "%s/media/%s", hv_sd_root(u), f[i].n);
            long n0 = 0, n1 = 0;
            uint8_t *a = slurp(p0, &n0), *b = slurp(p1, &n1);
            if (a && b && n0 == n1 && !memcmp(a, b, (size_t)n0)) same++;
            else if (getenv("HV_DEBUG")) printf("    %s on %s: %ld vs %ld B\n", f[i].n,
                                                k_names[u], n1, n0);
            free(a); free(b);
        }
        const char *res = strstr(sim_log(u), "sync media: ");
        char line[96] = "";
        if (res) { strlcpy(line, res, sizeof(line)); char *nl = strchr(line, '\n'); if (nl) *nl = 0; }
        if (getenv("HV_DEBUG")) printf("    %s's log:\n%s\n", k_names[u], sim_log(u));
        CHECK(rc == 0 && same == 5, "%s: all five files on %s, byte for byte (%d of 5; it said "
              "'%s')", pass ? "'sync media one.local' typed there" : fl, k_names[u], same, line);
        if (!pass) {
            /* THE RESULT LINE (rc6): the console that sent it hears it */
            char want[96];
            snprintf(want, sizeof(want), "[%s] sync media @one.local -> sync media: 5 pulled",
                     k_names[tgt]);
            CHECK(strstr(sim_log(cnd), want) != NULL, "the sender's console prints %s's "
                  "result line ('%s...')", k_names[tgt], want);
            /* (rc7) One names who pulled each file (rc6: "to ?") */
            char ipw[40];
            uint32_t ip = ntohl(sim_ip(tgt));
            snprintf(ipw, sizeof(ipw), ") to %u.%u.%u.%u in ", ip >> 24, (ip >> 16) & 255,
                     (ip >> 8) & 255, ip & 255);
            int sent = 0;
            for (const char *q = sim_log(0); (q = strstr(q, "media: sent ")); q++) {
                const char *e = strchr(q, '\n');
                const char *w = strstr(q, ipw);
                sent += w && (!e || w < e);
            }
            CHECK(sent == 5, "One's log names the panel that pulled each file ('media: sent "
                  "... %s...': %d of 5)", ipw + 2, sent);
        }
    }
    /* (rc7) a result line's number starts somewhere new each boot: rc6
       counted from 1, so after a reboot the sender's duplicate filter took
       the new answers for the old ones (on the bench: Three's 'sync media'
       and Two's 'pattern walker' after the OTA) */
    CHECK(g_fres_n[tgt] >= 1 && g_fres_seq0[tgt] > 8 &&
          (!g_fres_n[con] || g_fres_seq0[con] != g_fres_seq0[tgt]),
          "a panel's result lines are numbered from a new start each boot (%s's first: %u)",
          k_names[tgt], (unsigned)g_fres_seq0[tgt]);
    /* every panel answers a line to all, a failed one with its code */
    sim_log_clear(cnd);
    sim_console(cnd, "fleet nosuchverb now");
    sim_run_for(3000000);
    int heard = 0;
    for (int u = 0; u < 3; u++) {
        if (u == cnd) continue;
        char want[96];
        snprintf(want, sizeof(want), "[%s] nosuchverb now -> rc ", k_names[u]);
        heard += strstr(sim_log(cnd), want) != NULL;
    }
    if (getenv("HV_DEBUG")) printf("    %s's log:\n%s\n", k_names[cnd], sim_log(cnd));
    CHECK(heard == 2, "a line to every panel: both others answer, a failed line with its "
          "code (%d of 2; the harness's console fails an unknown verb with 1, the panel's "
          "with 127)", heard);
}

/* UNSIGNED FLEET LINES (0.74.2-rc7; B-2, interim). A 212-byte fleet line
   carries no signature - one datagram from anywhere on the LAN. Until rc7
   every verb ran from one: a 'sync media' from a host of its choosing, a
   'secure strict off', a 'fleet ...' the panel then SIGNED and sent on.
   Now only what shows, plays or reads runs unsigned; a signed line from a
   panel's own console still runs anything. */
static int count(const char *s, const char *w)
{
    int n = 0;
    for (const char *q = s; (q = strstr(q, w)); q++) n++;
    return n;
}
static int mk_cmd(uint8_t *b, const char *from, const char *target, int64_t at,
                  const char *line, uint32_t seq)
{
    memset(b, 0, 212);
    memcpy(b, "WHML", 4);
    b[4] = 2; b[5] = 3;
    memcpy(b + 8, &seq, 4);
    strncpy((char *)b + 12, from, 15);
    strncpy((char *)b + 28, target, 15);
    memcpy(b + 44, &at, 8);
    strncpy((char *)b + 52, line, 159);
    return 212;
}
static int media_files(int u)
{
    char d[700];
    snprintf(d, sizeof(d), "%s/media", hv_sd_root(u));
    DIR *dp = opendir(d);
    int n = 0;
    if (!dp) return 0;
    for (struct dirent *e; (e = readdir(dp)); ) n += e->d_name[0] != '.';
    closedir(dp);
    return n;
}
/* (rc9) a fleet line signed with a key the harness holds: a panel's own
   (g_hv_sk, the seeded identities) or a forger's. nonce: the send TSF, as a
   panel stamps it - distinct per line (a copy of an accepted nonce is a
   silent duplicate) */
static int mk_signed(uint8_t *b, const char *from, const uint8_t sk[64],
                     const char *target, int64_t at, const char *line,
                     uint32_t seq, int64_t nonce)
{
    mk_cmd(b, from, target, at, line, seq);
    memcpy(b + 212, &nonce, 8);
    crypto_eddsa_sign(b + 220, sk, b, 220);
    return 284;
}
/* SIGNED OR NOTHING (0.74.2-rc9; the owner: "make sure we sign all of the
   fleet commands and yes we absolutely should not let just any udp packet
   change settings"). rc7 ran an unsigned line when it only showed, played
   or read (B-2, interim) - 'pattern walker', 'sync', 'mp3 vol 0' from any
   host on the LAN. Now no unsigned line runs: each is refused at the door,
   counted, said once per 10 s, and answered with nothing (its sender is
   whoever it claims to be). A signed line from a panel's console still
   runs anything; a captured one replayed later is a replay. */
static void s_unsigned(void)
{
    boot(3);
    for (int i = 0; i < 3; i++) {             /* One holds three files */
        char p[700];
        snprintf(p, sizeof(p), "%s/media/u%d.whm", hv_sd_root(0), i);
        FILE *fp = fopen(p, "wb");
        for (int k = 0; fp && k < 3000; k++) fputc(k * 7 + i, fp);
        if (fp) fclose(fp);
    }
    sim_run_for(500000);
    uint32_t evil = htonl(0xC0A80163u);       /* 192.168.1.99, nobody's panel */
    uint8_t b[284];
    int base1 = media_files(1);
    static const char *const ln[] = {
        "pattern walker", "sync", "mp3 vol 0", "sync media @one.local",
        "secure strict off", "fleet ota @evil.local force", "Wifi join evil pass",
        "screen bootmode clock", "keys approve Mallory 0123456789abcdef" };
    const int nl = (int)(sizeof(ln) / sizeof(ln[0]));
    uint32_t seq = 0x5eed0000u;
    sim_log_clear(1);
    int snd = conductor() == 1 ? 0 : conductor();
    for (int k = 0; k < nl; k++) {
        /* from a stranger's address, and as a panel from that panel's own */
        mk_cmd(b, k % 2 ? k_names[snd] : "Ghost", "Two", sim_tsf(1) + 300000, ln[k], ++seq);
        sim_inject(1, k % 2 ? sim_ip(snd) : evil, b, 212);
        sim_run_for(600000);
    }
    sim_run_for(2000000);
    const char *lg = sim_log(1);
    int ran = 0, queued = 0;
    for (int k = 0; k < nl; k++) {
        char ex[200], q[200];
        snprintf(ex, sizeof(ex), "fleet: exec '%s'", ln[k]);
        snprintf(q, sizeof(q), "fleet: queued '%s'", ln[k]);
        ran += strstr(lg, ex) != NULL;
        queued += strstr(lg, q) != NULL;
    }
    if (getenv("HV_DEBUG") || ran || queued) printf("    Two's log:\n%s\n", lg);
    CHECK(!ran && !queued, "%d unsigned lines - shows, reads and settings, from a stranger "
          "and as a panel - none queued, none run (%d queued, %d ran)", nl, queued, ran);
    CHECK(media_files(1) == base1 && !strstr(lg, "fleet: tx "), "nothing came of them: no "
          "file pulled, nothing signed and sent on");
    CHECK(strstr(lg, "fleet: REFUSED an unsigned line from 'Ghost' at 192.168.1.99") != NULL &&
          strstr(lg, "every fleet line runs signed") != NULL,
          "the refusal says who and where it came from");
    CHECK(count(lg, "fleet: REFUSED an unsigned line") <= 1, "said at most once in the 10 s "
          "(%d; a forger sets no rate here)", count(lg, "fleet: REFUSED an unsigned line"));
    char w[64];
    snprintf(w, sizeof(w), "[Two] ");
    CHECK(!strstr(sim_log(snd), w), "no answer goes back to the panel it named (%s heard "
          "nothing from Two)", k_names[snd]);
    sim_log_clear(1);
    if (U[1].whm_sync_status_print) U[1].whm_sync_status_print();
    char rw[48];
    snprintf(rw, sizeof(rw), "refused unsigned=%d\n", nl);
    CHECK(strstr(sim_log(1), rw) != NULL, "'sync status' on Two counts every one ('%.*s')",
          (int)strlen(rw) - 1, rw);
    char rw2[48];
    snprintf(rw2, sizeof(rw2), "trust:  unsigned=%d ", nl);
    CHECK(strstr(sim_log(1), rw2) != NULL, "and its last line says it too - the line a fleet "
          "query brings back ('%s')", rw2);
    /* the same verb, signed: a panel's own console signs its fleet lines */
    int cnd = conductor();
    if (cnd == 1) cnd = 0;
    sim_log_clear(1);
    sim_console(cnd, "fleet @Two sync media @one.local");
    sim_run_for(8000000);
    CHECK(media_files(1) == base1 + 3 && strstr(sim_log(1), "fleet: exec 'sync media @one.local'"),
          "a signed line from %s's console runs it: three files on Two (%d of 3)",
          k_names[cnd], media_files(1) - base1);
    /* (rc9) the bench's view: the anchor asks Two, and Two's trust line
       comes back as its answer (the last line 'sync status' prints) */
    sim_log_clear(cnd);
    sim_console(cnd, "fleet @Two sync status");
    sim_run_for(3000000);
    snprintf(w, sizeof(w), "[Two] sync status -> trust:  unsigned=%d ", nl);
    CHECK(strstr(sim_log(cnd), w) != NULL, "'fleet @Two sync status' on %s: Two's trust line "
          "comes back ('%s')", k_names[cnd], w);
    /* a line its sender signed 12.5 s ago - a copy kept and sent again -
       is outside the 10 s window: a replay, dropped and counted */
    sim_log_clear(1);
    uint8_t rp[284];
    mk_signed(rp, k_names[cnd], g_hv_sk[cnd], "Two", sim_tsf(1) + 300000,
              "pattern life", 0x77770001u, sim_tsf(1) - 12500000);
    sim_inject(1, sim_ip(cnd), rp, 284);
    sim_run_for(2000000);
    CHECK(!strstr(sim_log(1), "fleet: exec 'pattern life'") &&
          strstr(sim_log(1), "REPLAY/EXPIRED") != NULL,
          "a line signed 12.5 s ago (its nonce outside the 10 s window) is dropped as a "
          "replay");
}

/* THE WALKER API TAKES THE TOKEN (0.74.2-rc7). GET /walk/<verb> steered
   the fleet's walker for anyone on the LAN; now it takes the write token,
   as casts and uploads do - in the header or ?t=; the page carries it. */
static void s_walk_token(void)
{
    boot(2);
    char resp[256], tok[40] = "", uri[96];
    CHECK(U[0].whm_sync_http_token && U[0].whm_sync_http_token(tok, sizeof(tok)) &&
          strlen(tok) == 24, "the panel has a write token");
    sim_http_auth("");
    int a = sim_http(0, METHOD_GET, "/walk/jump", NULL, 0, 0, resp, sizeof(resp));
    CHECK(a == 401 && strstr(resp, "token required"), "no token: 401, and it says why (%d '%.40s')",
          a, resp);
    sim_http_auth("Bearer 0123456789abcdef01234567");
    a = sim_http(0, METHOD_GET, "/walk/left", NULL, 0, 0, resp, sizeof(resp));
    CHECK(a == 401, "a wrong token: 401 (%d)", a);
    sim_http_auth("auto");
    a = sim_http(0, METHOD_GET, "/walk/jump", NULL, 0, 0, resp, sizeof(resp));
    CHECK(a == 200 && strstr(resp, "\"ok\":1"), "the token in the header: the walker jumps "
          "(%d '%s')", a, resp);
    sim_http_auth("");
    snprintf(uri, sizeof(uri), "/walk/stop?t=%s", tok);
    a = sim_http(0, METHOD_GET, uri, NULL, 0, 0, resp, sizeof(resp));
    CHECK(a == 200 && strstr(resp, "\"act\":3"), "the token in the query: 'stop' (%d '%s')", a, resp);
    sim_http_auth("auto");
    a = sim_http(0, METHOD_GET, "/walk/sideways", NULL, 0, 0, resp, sizeof(resp));
    CHECK(a == 400, "with the token, a verb it doesn't know: 400 (%d)", a);
    sim_http_auth("");
    static char page[4096];
    a = sim_http(0, METHOD_GET, "/walk", NULL, 0, 0, page, sizeof(page));
    CHECK(a == 200 && strstr(page, "id=it") && strstr(page, "'Bearer '+tok") &&
          strstr(page, "whm_tok"), "the page itself is open, and carries the token "
          "(asked once, kept with /live's)");
    sim_http_auth("auto");
}

/* THE ELECTION WAITS FOR THE NETWORK (0.74.2-rc7). On the rc6 bench One
   (prio 200 since 'sync anchor') was flashed, booted, and 8 s later - its
   Wi-Fi not up yet - made itself anchor and minted a fleet key; when it
   joined it outranked the anchor it found, which threw its key away, and
   the fleet logged BAD TAG for seconds. */
static void s_boot_net(void)
{
    hv_boot_prio[2] = 200;                    /* Three, as One on the bench */
    hv_net_down_until[2] = HV_T0 + 25000000;  /* its Wi-Fi up 25 s late */
    boot(3);
    int a = conductor(), bad = 0;
    for (int u = 0; u < 3; u++) bad += count(sim_log(u), "BAD TAG");
    if (getenv("HV_DEBUG")) printf("    Three's log:\n%s\n", sim_log(2));
    CHECK(!strstr(sim_log(2), "promoted to anchor") && !strstr(sim_log(2), "key minted"),
          "a panel whose Wi-Fi is down at boot neither elects itself nor mints a key");
    CHECK(a != 2 && strstr(sim_log(2), "fleet key received from"), "on the network it hears "
          "the anchor there (%s) and takes the fleet's key", k_names[a]);
    CHECK(bad == 0, "no BAD TAG anywhere (%d)", bad);
    /* the bench's next step: 'sync anchor' on it - the anchor hands over
       and nobody is left without the key (rc6 wiped it on the step-down) */
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    int tg = a == 2 ? 0 : 2;                  /* a member takes the anchor */
    sim_console(tg, "sync anchor");
    int nokey = 0;                            /* sampled every 50 ms */
    for (int k = 0; k < 120; k++) {
        sim_run_for(50000);
        for (int u = 0; u < 3; u++) nokey += U[u].hv_sync_keyed && !U[u].hv_sync_keyed();
    }
    bad = 0;
    for (int u = 0; u < 3; u++) bad += count(sim_log(u), "BAD TAG");
    CHECK(conductor() == tg && !strstr(sim_log(tg), "key minted") &&
          !strstr(sim_log(a), "discarded") && bad == 0 && nokey == 0,
          "'sync anchor' on %s: %s hands over, keeping the fleet's key - no new key, no BAD "
          "TAG (%d), every panel keyed throughout (%d samples without)", k_names[tg],
          k_names[a], bad, nokey);
}
/* CROSSING CLAIMS: two panels on the network, no anchor, every broadcast
   between them lost until BOTH have elected themselves - the claims cross.
   One must step down before either mints (rc6 minted at once: two keys) */
static int promoted2(void)
{
    return count(sim_log(0), "promoted to anchor") + count(sim_log(1), "promoted to anchor");
}
static bool both_promoted(void) { return promoted2() >= 2; }
static void s_boot_cross(void)
{
    char d[600];
    snprintf(d, sizeof(d), "%s/%d", getenv("HV_SD") ? getenv("HV_SD") : "/tmp/hv", (int)getpid());
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "mkdir -p %s", d);
    if (system(cmd)) {}
    sim_reset(2, d);
    double lb = g_net.loss_b;
    g_net.loss_b = 1.0;                       /* the AP passes no broadcast */
    sim_boot_units();
    bool crossed = sim_run_until(both_promoted, 20000000);
    int64_t tx = g_now;
    g_net.loss_b = lb;                        /* ... and now it does */
    bool ok = sim_run_until(all_ready, 30000000);
    int mint = 0, bad = 0, down = 0;
    for (int u = 0; u < 2; u++) {
        mint += count(sim_log(u), "key minted");
        bad += count(sim_log(u), "BAD TAG");
        down += count(sim_log(u), "stepping down");
    }
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n    Two:\n%s\n", sim_log(0), sim_log(1));
    CHECK(crossed && down >= 1 && mint == 1 && bad == 0 && ok,
          "both elected themselves unheard (%s, healed at t+%.1f s); one stepped down (%d), one "
          "key minted (%d), no BAD TAG (%d), one fleet (%s)", crossed ? "yes" : "NO",
          (tx - HV_T0) / 1e6, down, mint, bad, ok ? "yes" : "NO");
}
/* two panels whose Wi-Fi comes up in the same instant, no anchor yet: one
   key for the fleet, not two (a new anchor mints only once its claim has
   stood 3 s - crossing claims step one down first) */
static void s_boot_same(void)
{
    hv_net_down_until[0] = hv_net_down_until[1] = HV_T0 + 12000000;
    g_net.dtim = 1;                           /* the house AP: DTIM 3 */
    boot(2);
    int mint = 0, prom = 0, bad = 0;
    for (int u = 0; u < 2; u++) {
        mint += count(sim_log(u), "key minted");
        prom += count(sim_log(u), "promoted to anchor");
        bad += count(sim_log(u), "BAD TAG");
    }
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n    Two:\n%s\n", sim_log(0), sim_log(1));
    CHECK(mint == 1 && bad == 0, "one key minted for the fleet (%d), no BAD TAG (%d); %d "
          "panel%s promoted", mint, bad, prom, prom == 1 ? "" : "s");
    int upd = 0, fails = 0;
    for (int u = 0; u < 2; u++) {
        upd += count(sim_log(u), "fleet key updated");
        fails += count(sim_log(u), "fails its tag");
    }
    CHECK(upd == 0 && fails == 0, "(rc8) the member took one key, the minted one: no 'fleet key "
          "updated' (%d), no announce copy failing its tag (%d)", upd, fails);
}

/* NEVER ON THE NETWORK (rc7's rule; its test is rc8's - the rc7 audit's
   gap): a panel whose Wi-Fi never comes up is a panel on its own - it
   elects itself after 60 s of uptime, not before (rc6: 3-6 s after boot,
   the bench's BAD TAG), and mints once its claim has stood 3 s */
static void s_boot_alone(void)
{
    char d[600];
    snprintf(d, sizeof(d), "%s/%d", getenv("HV_SD") ? getenv("HV_SD") : "/tmp/hv", (int)getpid());
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "mkdir -p %s", d);
    if (system(cmd)) {}
    sim_reset(1, d);
    hv_net_down_until[0] = INT64_MAX;         /* its Wi-Fi never up */
    sim_boot_units();
    int64_t t_prom = -1, t_key = -1;
    for (int k = 0; k < 900 && (t_prom < 0 || t_key < 0); k++) {   /* 90 s */
        sim_run_for(100000);
        if (t_prom < 0 && U[0].hv_sync_role() == 1) t_prom = hv_uptime(0);
        if (t_key < 0 && U[0].hv_sync_keyed()) t_key = hv_uptime(0);
    }
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n", sim_log(0));
    CHECK(t_prom >= 60000000 && t_prom <= 68000000, "never on the network, it elects itself after "
          "60 s of uptime and not before (at %.1f s)", t_prom / 1e6);
    CHECK(t_key >= t_prom + 3000000 && t_key <= t_prom + 5000000 &&
          count(sim_log(0), "key minted") == 1, "it mints once its claim has stood 3 s (%.1f s "
          "after; %d key%s)", (t_key - t_prom) / 1e6, count(sim_log(0), "key minted"),
          count(sim_log(0), "key minted") == 1 ? "" : "s");
}
/* THE HIGHER PRIO IS THE ANCHOR (0.74.2-rc12). The virtual fleet, rc11: One
   made the anchor with 'sync anchor' (prio 200), the fleet powered up
   together, and Three was the anchor - its name hashed to the shortest wait
   (4.6 s; One's 5.8 s) and a member never took over a live anchor. rc12:
   the wait falls 20 ms for every step of prio, and a member whose prio is
   above the anchor's, holding the fleet key, takes over after a hold. */
static int sum_logs(const char *w)
{
    int n = 0;
    for (int u = 0; u < g_nunits; u++) n += count(sim_log(u), w);
    return n;
}
static void s_elect_prio(void)
{
    hv_boot_prio[0] = 200;                    /* One, after 'sync anchor' */
    hv_net_down_until[0] = HV_T0 + 1000000;   /* ... its Wi-Fi a second late */
    boot(3);
    int a = conductor();
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n    Three:\n%s\n", sim_log(0), sim_log(2));
    CHECK(a == 0 && strstr(sim_log(0), "promoted to anchor (prio 200)") &&
          sum_logs("key minted") == 1 && sum_logs("taking over") == 0,
          "powered up together, One (prio 200, its Wi-Fi a second late) elects itself first: the "
          "anchor is %s, %d key minted, %d takeovers", k_names[a], sum_logs("key minted"),
          sum_logs("taking over"));
}
/* ... and when its Wi-Fi is so late that another panel elects first, it
   takes the anchor back once it holds the fleet key: one key throughout */
static void s_elect_prio_late(void)
{
    hv_boot_prio[0] = 200;
    hv_net_down_until[0] = HV_T0 + 6000000;   /* One's Wi-Fi 6 s late */
    boot(3);
    int first = -1, nokey_end = 0;
    for (int u = 1; u < 3; u++) if (strstr(sim_log(u), "promoted to anchor")) first = u;
    for (int k = 0; k < 600 && conductor() != 0; k++) sim_run_for(50000);   /* 30 s */
    sim_run_for(3000000);                     /* the old anchor's step-down */
    int nc = 0;
    for (int u = 0; u < 3; u++) {
        nokey_end += !U[u].hv_sync_keyed();
        nc += U[u].hv_sync_role() == 1;
    }
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n", sim_log(0));
    CHECK(first > 0 && !strstr(sim_log(0), "promoted to anchor"), "One's Wi-Fi 6 s late: %s "
          "elected first (One promoted itself %d times)", first > 0 ? k_names[first] : "no one",
          count(sim_log(0), "promoted to anchor"));
    CHECK(conductor() == 0 && strstr(sim_log(0), "taking over from") &&
          (first < 0 || strstr(sim_log(first), "stepping down")) && nc == 1,
          "One (prio 200) takes the anchor back once keyed, and %s steps down (the anchor %s, "
          "%d anchors)", first > 0 ? k_names[first] : "?", k_names[conductor()], nc);
    CHECK(sum_logs("key minted") == 1 && sum_logs("BAD TAG") == 0 && !nokey_end && all_ready(),
          "one key, minted once by the first anchor (%d), no BAD TAG (%d), every panel on it "
          "(%s)", sum_logs("key minted"), sum_logs("BAD TAG"), all_ready() ? "yes" : "NO");
}
static void s_prio_takeover(void)
{
    boot(3);                                  /* every panel at prio 100 */
    /* a member's first second with the key has no verified claim to weigh
       (rc9, B-4: verified copies alone, and the next is up to a tick away) */
    sim_run_for(2000000);
    int a = conductor(), m = (a + 1) % 3;
    uint32_t fp = U[a].hv_sync_key_fp();
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    sim_console(m, "sync prio 200");          /* a member, now above the anchor */
    int64_t t0 = g_now, t_claim = -1, t_down = -1;
    int nokey = 0, both = 0;                  /* sampled every 50 ms */
    for (int k = 0; k < 400; k++) {           /* 20 s */
        sim_run_for(50000);
        for (int u = 0; u < 3; u++) nokey += !U[u].hv_sync_keyed();
        bool mc = U[m].hv_sync_role() == 1, ac = U[a].hv_sync_role() == 1;
        if (t_claim < 0 && mc) t_claim = g_now;
        if (t_claim >= 0 && t_down < 0 && !ac) t_down = g_now;
        both += mc && ac;
    }
    if (getenv("HV_DEBUG")) printf("    %s:\n%s\n    %s:\n%s\n", k_names[m], sim_log(m),
                                   k_names[a], sim_log(a));
    CHECK(conductor() == m && strstr(sim_log(m), "taking over from") &&
          strstr(sim_log(a), "stepping down"), "%s given prio 200 takes over from %s (the "
          "anchor now %s) and %s steps down", k_names[m], k_names[a], k_names[conductor()],
          k_names[a]);
    /* the hold starts at its first election tick after the prio (within
       1 s) and is counted on 1 s ticks: 11.1 s is reached on the 12th */
    CHECK(t_claim >= t0 + 11100000 && t_claim <= t0 + 13100000, "it claims after its hold - "
          "10 s, and 20 ms for each of its 55 steps below 255, on 1 s election ticks (at %.1f s)",
          t_claim < 0 ? -1.0 : (t_claim - t0) / 1e6);
    CHECK(t_down > t_claim && t_down - t_claim <= 1100000 && both <= 22, "%s steps down at its "
          "next tick: two anchors for %.2f s (%d samples)", k_names[a],
          t_down < 0 ? -1.0 : (t_down - t_claim) / 1e6, both);
    CHECK(sum_logs("key minted") == 0 && sum_logs("BAD TAG") == 0 && nokey == 0 && all_ready() &&
          U[0].hv_sync_key_fp() == fp, "the fleet's own key throughout: none minted (%d), no BAD "
          "TAG (%d), every panel keyed (%d samples without), one key, the one it had (%s)",
          sum_logs("key minted"), sum_logs("BAD TAG"), nokey,
          U[0].hv_sync_key_fp() == fp && all_ready() ? "yes" : "NO");
}
/* ... in turn, and back: Two from One at 200, One from Two at 250, Two
   from One at 255 - each typed a second later than the last, so the old
   anchor steps down at a different point of its 5-tick member announce
   (until that, its claim stands in the others' tables). A taker never
   steps down for the anchor it followed: (rc12) the pin is 'sync follow's
   alone, not the anchor followed - which, read as the pin, outranked the
   taker's own claim. The third panel follows each new anchor. */
static void s_prio_relay(void)
{
    boot(3);
    sim_run_for(2000000);
    CHECK(conductor() == 0, "the fleet's anchor at boot: One, booted first (%s)",
          k_names[conductor()]);
    static const struct { int u; const char *cmd; } R[] = {
        { 1, "sync prio 200" }, { 0, "sync prio 250" }, { 1, "sync prio 255" } };
    for (int r = 0; r < 3; r++) {
        int old = conductor(), m = R[r].u;
        sim_run_for(1000000 * (int64_t)(r + 1));
        for (int u = 0; u < 3; u++) sim_log_clear(u);
        sim_console(m, R[r].cmd);
        int64_t t_claim = -1, t_third = -1;
        int both = 0;
        for (int k = 0; k < 400; k++) {       /* 20 s */
            sim_run_for(50000);
            bool mc = U[m].hv_sync_role() == 1, oc = U[old].hv_sync_role() == 1;
            if (t_claim < 0 && mc) t_claim = g_now;
            both += mc && oc;
            char an[16];
            U[2].hv_sync_anchor(an);
            if (t_claim >= 0 && t_third < 0 && !strcmp(an, k_names[m])) t_third = g_now;
        }
        if (getenv("HV_DEBUG")) printf("    round %d, %s:\n%s\n", r + 1, k_names[m], sim_log(m));
        CHECK(conductor() == m && count(sim_log(m), "taking over from") == 1 &&
              !strstr(sim_log(m), "outranks me") && count(sim_log(old), "outranks me") == 1 &&
              both <= 22, "'%s' on %s: it takes over from %s and holds the anchor (%d takeover, "
              "%d step-downs of its own, %s's %d; two anchors %d samples)", R[r].cmd, k_names[m],
              k_names[old], count(sim_log(m), "taking over from"),
              count(sim_log(m), "outranks me"), k_names[old], count(sim_log(old), "outranks me"),
              both);
        CHECK(t_third >= 0 && t_third - t_claim <= 1100000, "Three follows %s at its next tick "
              "(%.2f s after the claim)", k_names[m], t_third < 0 ? -1.0 : (t_third - t_claim) / 1e6);
    }
    CHECK(sum_logs("key minted") == 0 && sum_logs("BAD TAG") == 0 && all_ready(), "three anchors "
          "in turn on the fleet's one key (%d minted, %d BAD TAG, one key: %s)",
          sum_logs("key minted"), sum_logs("BAD TAG"), all_ready() ? "yes" : "NO");
}
/* ... and not off the network: a member mid-hold whose Wi-Fi drops makes
   no claim while off it (the anchor's claim, heard before, is fresh there
   for up to 8 s more); back on, it holds again and takes over then */
static void s_prio_netdrop(void)
{
    boot(3);
    sim_run_for(2000000);
    int a = conductor(), m = (a + 1) % 3;
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    sim_console(m, "sync prio 200");
    sim_run_for(9000000);                     /* 9 s into its 11.1 s hold */
    hv_net_down_until[m] = g_now + 20000000;  /* its Wi-Fi gone for 20 s */
    int64_t back = hv_net_down_until[m], t_take = -1;
    int off = 0;
    for (int k = 0; k < 400; k++) {           /* the 20 s off */
        sim_run_for(50000);
        off += U[m].hv_sync_role() == 1;
    }
    for (int k = 0; k < 400 && t_take < 0; k++) {   /* back on: 20 s */
        sim_run_for(50000);
        if (U[m].hv_sync_role() == 1) t_take = g_now;
    }
    sim_run_for(3000000);
    if (getenv("HV_DEBUG")) printf("    %s:\n%s\n", k_names[m], sim_log(m));
    CHECK(strstr(sim_log(m), "above anchor") && off == 0, "%s (prio 200), its Wi-Fi gone 9 s "
          "into its hold, makes no claim while off the network (%d samples as anchor)",
          k_names[m], off);
    CHECK(t_take >= back + 11100000 && t_take <= back + 15000000 && conductor() == m &&
          sum_logs("key minted") == 0 && sum_logs("BAD TAG") == 0 && all_ready(),
          "back on, it holds again and takes over %.1f s later, on the fleet's key (%d minted, "
          "%d BAD TAG, one key: %s)", t_take < 0 ? -1.0 : (t_take - back) / 1e6,
          sum_logs("key minted"), sum_logs("BAD TAG"), all_ready() ? "yes" : "NO");
}
static void s_prio_equal(void)
{
    boot(3);
    sim_console(0, "sync anchor");            /* One the anchor, at 200 ... */
    sim_run_for(5000000);
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    sim_console(0, "sync prio 100");          /* ... then at everyone's 100 */
    sim_run_for(25000000);
    CHECK(strstr(sim_log(0), "sync prio: 100 (saved)") && conductor() == 0 &&
          sum_logs("taking over") == 0 && sum_logs("stepping down") == 0 &&
          sum_logs("above anchor") == 0, "at equal prios the anchor stays: One (100), though "
          "Two's and Three's names rank above it (the anchor %s; %d takeovers, %d step-downs, %d "
          "holds begun in 25 s)", k_names[conductor()], sum_logs("taking over"),
          sum_logs("stepping down"), sum_logs("above anchor"));
}
static void s_prio_pin(void)
{
    boot(3);
    sim_console(0, "sync anchor");
    sim_run_for(5000000);
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    sim_console(0, "sync prio 100");          /* One: the anchor at 100 */
    sim_console(2, "sync follow One");        /* Three: pinned to One ... */
    sim_console(2, "sync prio 250");          /* ... and above it */
    sim_run_for(25000000);
    CHECK(strstr(sim_log(2), "following 'One'") && strstr(sim_log(2), "sync prio: 250 (saved)") &&
          conductor() == 0 && !strstr(sim_log(2), "taking over") &&
          !strstr(sim_log(2), "above anchor"), "'sync follow One' holds: Three at prio 250 "
          "leaves One (100) the anchor (the anchor %s)", k_names[conductor()]);
}
static void s_prio_keyless(void)
{
    g_hv_seed_pins = 0;                       /* nobody approved: no wraps */
    boot_ex(3, false);
    sim_run_for(15000000);                    /* an anchor, keyed alone */
    int a = conductor(), m = (a + 1) % 3;
    int mint0 = sum_logs("key minted");
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    sim_console(m, "sync prio 200");
    sim_run_for(25000000);
    CHECK(strstr(sim_log(m), "sync prio: 200 (saved)") && !U[m].hv_sync_keyed() &&
          conductor() == a && !strstr(sim_log(m), "taking over") && sum_logs("key minted") == 0,
          "a member without the fleet key never takes over (it would mint a key of its own): "
          "%s (prio 200, no key) leaves %s the anchor (%s; %d minted before, %d since)",
          k_names[m], k_names[a], k_names[conductor()], mint0, sum_logs("key minted"));
    g_hv_seed_pins = 1;
}

/* A PANEL WITHOUT THE KEY WAITS FOR ITS FLEET'S (rc13). The race of an
   anchor that reboots alone - back without the key, its members keyed - as
   the harness can stage it (a panel here cannot lose its RAM): One (prio
   200) off the network from boot, so without the key, while Two and Three
   elect and key the fleet; then the anchor unplugged, and One onto the
   network 3 s later - keyless, hearing the member's verified copies and no
   claim. rc12: One elected itself and minted while the member's election
   ran; the member then claimed on the fleet's key and took no wrap from a
   panel that was not its anchor - two anchors, two keys, for good. rc13:
   One waits; the member elects and wraps it the fleet's key; One, at 200,
   takes over (the virtual fleet reboots the anchor itself: vfleet.py
   reboot) */
static void s_keyless_join(void)
{
    hv_boot_prio[0] = 200;
    hv_net_down_until[0] = INT64_MAX;         /* One: off the network */
    boot_ex(3, false);
    bool ok = false;
    for (int k = 0; k < 300 && !ok; k++) {     /* Two and Three: 30 s */
        sim_run_for(100000);
        ok = U[1].hv_sync_keyed() && U[2].hv_sync_keyed() &&
             U[1].hv_sync_key_fp() == U[2].hv_sync_key_fp() &&
             (U[1].hv_sync_role() == 1) != (U[2].hv_sync_role() == 1);
    }
    sim_run_for(5000000);                     /* the member's copies, verified */
    int a = U[1].hv_sync_role() == 1 ? 1 : 2, m = 3 - a;
    uint32_t fp = U[m].hv_sync_key_fp();
    CHECK(ok && !U[0].hv_sync_keyed(), "Two and Three key the fleet (the anchor %s), One off "
          "the network has no key", k_names[a]);
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    extern int hv_unit_down[];
    hv_unit_down[a] = 1;                      /* the anchor gone */
    sim_run_for(3000000);
    hv_net_down_until[0] = g_now;             /* One onto the network, keyless */
    int split = 0;                            /* samples: two anchors, two keys */
    for (int k = 0; k < 900; k++) {           /* 45 s, every 50 ms */
        sim_run_for(50000);
        split += U[0].hv_sync_role() == 1 && U[m].hv_sync_role() == 1 &&
                 U[0].hv_sync_keyed() && U[0].hv_sync_key_fp() != U[m].hv_sync_key_fp();
    }
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n    %s:\n%s\n", sim_log(0), k_names[m], sim_log(m));
    const char *got = strstr(sim_log(0), "fleet key received");
    const char *prom = strstr(sim_log(0), "promoted to anchor");
    CHECK(strstr(sim_log(0), "a keyed fleet is here") && count(sim_log(0), "key minted") == 0 &&
          !split && (!prom || (got && prom > got)), "One, keyless and hearing a keyed fleet, "
          "waits for its keywrap: no claim while keyless (%s), %d key minted, %d samples with two "
          "anchors on two keys", prom && (!got || prom < got) ? "it CLAIMED" : "none",
          count(sim_log(0), "key minted"), split);
    CHECK(U[0].hv_sync_role() == 1 && U[m].hv_sync_role() != 1 && strstr(sim_log(m),
          "promoted to anchor") && strstr(sim_log(0), "taking over from") &&
          U[0].hv_sync_key_fp() == fp && U[m].hv_sync_key_fp() == fp, "%s elects and wraps One "
          "the fleet's key; One (200) takes over - one anchor, One, on the key the fleet had (%s)",
          k_names[m], U[0].hv_sync_key_fp() == fp && U[m].hv_sync_key_fp() == fp ? "yes" : "NO");
}
/* ... and told 'sync anchor' at once (rc13; the bench's A03 claims One so):
   the same stage as keyless-join, 'sync anchor' typed on One as it comes
   onto the network, just after the member's verified copy. rc12: it
   claimed at once and minted 3 s later - before it heard the fleet, the
   member's next copy (every 5 s) not come yet - and the member then
   claimed on the fleet's key: two anchors, two keys.
   rc13: an anchor mints only once it has listened 6 s on the network;
   hearing the keyed fleet there it steps down, waits for the key, and at
   'sync anchor''s 200 takes over */
static void s_keyless_anchor(void)
{
    hv_net_down_until[0] = INT64_MAX;
    boot_ex(3, false);
    bool ok = false;
    for (int k = 0; k < 300 && !ok; k++) {
        sim_run_for(100000);
        ok = U[1].hv_sync_keyed() && U[2].hv_sync_keyed() &&
             U[1].hv_sync_key_fp() == U[2].hv_sync_key_fp() &&
             (U[1].hv_sync_role() == 1) != (U[2].hv_sync_role() == 1);
    }
    sim_run_for(5000000);
    int a = U[1].hv_sync_role() == 1 ? 1 : 2, m = 3 - a;
    uint32_t fp = U[m].hv_sync_key_fp();
    for (int u = 0; u < 3; u++) sim_log_clear(u);
    extern int hv_unit_down[];
    hv_unit_down[a] = 1;                      /* the anchor gone */
    sim_run_for(3000000);
    /* onto the network just after the member's verified copy: its next is
       5 s away, so a mint 3 s after the claim comes first */
    g_ntxrec = 0; g_txrec_on = 1;
    bool copy = false;
    for (int k = 0; k < 700 && !copy; k++) {
        sim_run_for(10000);
        for (int i = 0; i < g_ntxrec && !copy; i++)
            copy = g_txrec[i].u == m && g_txrec[i].type == 1 && g_txrec[i].n == 82;
    }
    g_txrec_on = 0;
    hv_net_down_until[0] = g_now;
    sim_console(0, "sync anchor");            /* keyless: claims at once */
    int split = 0;
    for (int k = 0; k < 900; k++) {           /* 45 s */
        sim_run_for(50000);
        split += U[0].hv_sync_role() == 1 && U[m].hv_sync_role() == 1 &&
                 U[0].hv_sync_keyed() && U[0].hv_sync_key_fp() != U[m].hv_sync_key_fp();
    }
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n    %s:\n%s\n", sim_log(0), k_names[m], sim_log(m));
    CHECK(ok && copy && strstr(sim_log(0), "stepping down: a keyed fleet is here") &&
          count(sim_log(0), "key minted") == 0 && !split, "'sync anchor' on One without the key: "
          "it steps down hearing the keyed fleet, mints nothing (%d), no two keys (%d samples)",
          count(sim_log(0), "key minted"), split);
    CHECK(U[0].hv_sync_role() == 1 && U[m].hv_sync_role() != 1 && U[0].hv_sync_key_fp() == fp &&
          U[m].hv_sync_key_fp() == fp && strstr(sim_log(0), "taking over from"), "%s elects and "
          "wraps it the fleet's key; at 200 it takes over: one anchor, One, on the key the fleet "
          "had (%s)", k_names[m], U[0].hv_sync_key_fp() == fp && U[m].hv_sync_key_fp() == fp ?
          "yes" : "NO");
}
/* A NEW KEY'S FIRST TICKS DO NOT ELECT (rc13): a member's first tick with
   the key found no verified claim yet - its anchor's next copy is up to a
   tick away - and said 'no anchor heard - election in ...' (rc9-rc12, as
   each member took the key) */
static void s_key_settle(void)
{
    boot(3);
    sim_run_for(5000000);
    int said = 0;
    for (int u = 0; u < 3; u++) {
        const char *k = strstr(sim_log(u), "fleet key received");
        if (k && strstr(k, "no anchor heard")) said++;
    }
    CHECK(said == 0, "no member counts down an election as it takes the key (%d did)", said);
}

/* THE ROUTER REBOOTS (rc7's rule; rc8's test): the whole fleet off the
   network for 90 s. A panel that has been on it holds its election while
   off it - the anchor's claim long stale - so no member makes itself anchor
   (rc6: each did, 3-6 s after the claim went stale, and minted); back on,
   the fleet is the one it was: the same anchor, the same key */
static void s_router_off(void)
{
    boot(2);
    int a = conductor(), m = a == 0 ? 1 : 0;
    uint32_t fp = U[a].hv_sync_key_fp();
    int prom0 = count(sim_log(m), "promoted to anchor");
    int mint0 = count(sim_log(0), "key minted") + count(sim_log(1), "key minted");
    int64_t back = g_now + 90000000;
    hv_net_down_until[0] = hv_net_down_until[1] = back;
    int two = 0;                              /* samples with two anchors */
    while (g_now < back + 15000000) {
        sim_run_for(100000);
        two += U[0].hv_sync_role() == 1 && U[1].hv_sync_role() == 1;
    }
    int prom = count(sim_log(m), "promoted to anchor") - prom0;
    int mint = count(sim_log(0), "key minted") + count(sim_log(1), "key minted") - mint0;
    int bad = count(sim_log(0), "BAD TAG") + count(sim_log(1), "BAD TAG");
    if (getenv("HV_DEBUG")) printf("    One:\n%s\n    Two:\n%s\n", sim_log(0), sim_log(1));
    CHECK(prom == 0 && two == 0, "90 s off the network: %s, whose anchor's claim went stale, "
          "made itself anchor %d times (%d samples with two anchors)", k_names[m], prom, two);
    CHECK(conductor() == a && mint == 0 && U[0].hv_sync_key_fp() == fp &&
          U[1].hv_sync_key_fp() == fp && bad == 0, "back on: the same anchor (%s), no new key "
          "(%d), both panels on the fleet's key (%s), no BAD TAG (%d)", k_names[conductor()], mint,
          U[0].hv_sync_key_fp() == fp && U[1].hv_sync_key_fp() == fp ? "yes" : "NO", bad);
}

/* A FLEET WITH NO KEY (0.74.2-rc8): three panels boot together, none with a
   key (a power cut). rc7's new anchor sent its keywraps before its mint
   hold was over - wrapping s_kf as it stood, all zeros - and the members
   took that: "fleet key received", then "updated" when the minted key
   came, sealing with the zero key in between */
static void s_fresh_keys(void)
{
    boot(3);
    int a = conductor(), mint = 0, recv = 0, upd = 0, fails = 0, bad = 0;
    for (int u = 0; u < 3; u++) {
        mint += count(sim_log(u), "key minted");
        upd += count(sim_log(u), "fleet key updated");
        fails += count(sim_log(u), "fails its tag");
        bad += count(sim_log(u), "BAD TAG");
        if (u != a) recv += count(sim_log(u), "fleet key received from");
    }
    if (getenv("HV_DEBUG"))
        for (int u = 0; u < 3; u++) printf("    %s:\n%s\n", k_names[u], sim_log(u));
    CHECK(mint == 1 && recv == 2 && upd == 0, "one key minted (%d); each member received a key "
          "once (%d of 2) and never another (%d 'updated'): no wrap before the mint", mint, recv,
          upd);
    CHECK(fails == 0 && bad == 0, "no announce copy fails its tag (%d), no BAD TAG (%d)", fails,
          bad);
}

/* THE SENDER (0.74.2-rc7; the owner, 20:51). The display task registers
   (whm_sync_tx_here) and its packets - the walker's keyframes, params,
   oracle rungs, WORLD, the dayclock, NYE, life edges - leave from whm_net_tx,
   sealed and in order; a full ring drops the newest and counts it; any
   other task sends itself. Here a driver task stands in for the display
   task (this harness draws no walker: its UI loop is the media one). */
static int g_snd_phase;
static void snd_task(void *arg)
{
    (void)arg;
    U[0].whm_sync_tx_here();                   /* "I am the display task" */
    static uint8_t world[600];
    for (int i = 0; i < 600; i++) world[i] = (uint8_t)(i * 7);
    U[0].whm_sync_dayclock_send(200, 1234);
    U[0].whm_sync_world_send(77, 0, 3, world, 600);
    U[0].whm_sync_nye_send("PST8PDT", 2026, 123456789);
    U[0].whm_sync_oracle_send(5, 100, 0x1122334455667788ull, 9);   /* (rc8) behind it */
    g_snd_phase = 1;
    sim_sleep(500000);                         /* the sender runs; NYE's gaps */
    for (uint32_t k = 1; k <= 11; k++)         /* eleven at once: 8 fit */
        U[0].whm_sync_oracle_send(5, k, 0x1122334455667788ull, 9);
    g_snd_phase = 2;
    sim_sleep(500000);
    g_snd_phase = 3;
}
static void snd_other(void *arg)
{
    (void)arg;
    U[0].whm_sync_dayclock_send(100, 99);      /* not registered: itself */
}
static bool snd_done(void) { return g_snd_phase == 3; }
static void s_sender(void)
{
    boot(2);
    if (!U[0].whm_sync_tx_here || !U[0].whm_sync_tx_stats) {
        CHECK(0, "this tree has no sender task (whm_sync_tx_here)");
        return;
    }
    g_ntxrec = 0; g_txrec_on = 1;
    sim_spawn("display", snd_task, NULL);
    sim_run_until(snd_done, 5000000);
    sim_spawn("other", snd_other, NULL);
    sim_run_for(200000);
    g_txrec_on = 0;
    int by_snd[40] = { 0 }, by_disp[40] = { 0 }, other = 0, sealed_ok = 0, nsealed = 0;
    uint32_t steps[16];
    int ns = 0;
    for (int i = 0; i < g_ntxrec; i++) {
        txrec_t *r = &g_txrec[i];
        if (r->u != 0 || r->type >= 40) continue;
        if (strstr(r->task, "/whm_net_tx")) by_snd[r->type]++;
        else if (strstr(r->task, "display")) by_disp[r->type]++;
        else if (strstr(r->task, "other") && r->type == 17) other++;
        if (strstr(r->task, "/whm_net_tx") && r->type == 16 && r->step <= 11 && ns < 16)
            steps[ns++] = r->step;
        if (strstr(r->task, "/whm_net_tx") && (r->type == 16 || r->type == 17)) {
            /* sealed as the direct path seals: the same 16 bytes */
            uint8_t b[64];
            int un = r->n - 16;
            if (un > 0 && un <= 48) {
                memcpy(b, r->b, (size_t)un);
                nsealed++;
                sealed_ok += U[0].hv_sync_seal(b, un) == r->n && !memcmp(b, r->b, (size_t)r->n);
            }
        }
    }
    int disp_total = 0;
    for (int t = 0; t < 40; t++) disp_total += by_disp[t];
    CHECK(disp_total == 0 && by_snd[17] >= 1 && by_snd[18] >= 1 && by_snd[7] == 3,
          "the registered task's packets leave from the sender, none from it (dayclock %d, "
          "WORLD %d, NYE %d of 3; %d from the task itself)", by_snd[17], by_snd[18], by_snd[7],
          disp_total);
    bool order = ns == 8;
    for (int i = 0; order && i < 8; i++) order = steps[i] == (uint32_t)(i + 1);
    uint32_t sent = 0, drop = 0, worst = 0;
    uint8_t q = 0;
    U[0].whm_sync_tx_stats(&sent, &drop, &worst, &q);
    CHECK(order && drop == 3 && q == 0, "eleven at once: the ring's 8 go out in order (steps 1-8: "
          "%s), the 3 past it are dropped and counted (%u), none left (%u)", order ? "yes" : "NO",
          (unsigned)drop, (unsigned)q);
    CHECK(nsealed >= 9 && sealed_ok == nsealed, "sealed as the panel seals them itself "
          "(%d of %d byte for byte)", sealed_ok, nsealed);
    CHECK(other >= 1, "a task that did not register sends for itself (%d)", other);
    /* (rc8, the rc7 audit's M-10) the NYE beacon's later copies wait beside
       the ring: the rung queued right behind it leaves at once, not after
       the beacon's 80 ms of gaps; the beacon's copies stay 40 ms apart */
    int64_t ty[3] = { 0 }, tk = -1;
    int ny = 0;
    for (int i = 0; i < g_ntxrec; i++) {
        txrec_t *r = &g_txrec[i];
        if (r->u != 0 || !strstr(r->task, "/whm_net_tx")) continue;
        if (r->type == 7 && ny < 3) ty[ny++] = r->t;
        if (r->type == 16 && r->step == 100 && tk < 0) tk = r->t;
    }
    CHECK(ny == 3 && tk >= 0 && tk - ty[0] < 10000 && ty[1] - ty[0] >= 40000 &&
          ty[2] - ty[1] >= 40000, "(rc8) a packet queued behind the NYE beacon leaves %.1f ms "
          "after its first copy, not after its gaps; its 3 copies stay 40 ms apart (%.1f, %.1f ms)",
          tk >= 0 && ny ? (tk - ty[0]) / 1000.0 : -1.0, ny > 1 ? (ty[1] - ty[0]) / 1000.0 : -1.0,
          ny > 2 ? (ty[2] - ty[1]) / 1000.0 : -1.0);
}

/* A FULL QUEUE SAYS SO (0.74.2-rc7). A panel holds 4 fleet lines waiting
   for their deadline; one more used to vanish - the console said nothing,
   and its sender waited for a result line that never came. Now it is
   DROPPED, said and counted on the panel, and its sender hears rc 75 at
   once. */
static void s_dropped(void)
{
    boot(2);
    int cnd = conductor(), tgt = cnd == 0 ? 1 : 0;
    static const char *const ln[5] = { "screen clock", "screen sysinfo",
        "pattern walker", "screen timer", "pattern life" };
    sim_log_clear(tgt);
    sim_log_clear(cnd);
    /* five lines from the conductor, due 2 s on, on the wire at once (a
       console line takes the harness 120 ms - five would not fit in one
       lead) */
    uint8_t b[284];                       /* (rc9) signed, as a panel sends */
    uint32_t seq = 0xd7090000u;
    int64_t due = sim_tsf(tgt) + 2000000;
    for (int i = 0; i < 5; i++) {
        mk_signed(b, k_names[cnd], g_hv_sk[cnd], k_names[tgt], due, ln[i], ++seq,
                  sim_tsf(tgt) + i);
        sim_inject(tgt, sim_ip(cnd), b, 284);
    }
    sim_run_for(4000000);
    const char *lt = sim_log(tgt), *lc = sim_log(cnd);
    int dropped = -1, ndrop = 0, nexec = 0;
    for (int i = 0; i < 5; i++) {
        char d[120], e[120];
        snprintf(d, sizeof(d), "fleet: DROPPED '%s' - 4 lines were already "
                 "waiting to run here", ln[i]);
        snprintf(e, sizeof(e), "fleet: exec '%s'", ln[i]);
        if (strstr(lt, d)) { dropped = i; ndrop++; }
        if (strstr(lt, e)) nexec++;
    }
    if (getenv("HV_DEBUG") || ndrop != 1)
        printf("    %s's log:\n%s\n", k_names[tgt], lt);
    CHECK(ndrop == 1 && dropped == 4 && nexec == 4, "five lines due together: four queued and "
          "run, the fifth DROPPED and said so (%d dropped, %d run)", ndrop, nexec);
    char want[200] = "-";
    if (dropped >= 0)
        snprintf(want, sizeof(want), "[%s] %s -> rc 75: dropped - 4 lines were already "
                 "waiting here; it did not run", k_names[tgt], ln[dropped]);
    if (getenv("HV_DEBUG") || !strstr(lc, want))
        printf("    %s's log:\n%s\n", k_names[cnd], lc);
    CHECK(dropped >= 0 && strstr(lc, want), "its sender hears it at once: '%s'", want);
    /* (rc7) a result line carries what the line printed, not the panel's
       own timestamp in front of it (rc6: '-> [16:00:09.007] walker: ...') */
    char w2[96];
    snprintf(w2, sizeof(w2), "[%s] pattern walker -> walker: ", k_names[tgt]);
    CHECK(strstr(lc, w2) != NULL, "a result line carries no timestamp of the panel's: '%s...'",
          w2);
    sim_log_clear(tgt);
    if (U[tgt].whm_sync_status_print) U[tgt].whm_sync_status_print();
    CHECK(strstr(sim_log(tgt), "full=1 |") != NULL, "'sync status' counts it (full=1)");
}

/* WHAT 'status' SAYS (0.74.2-rc7). Its fleet line read each peer's version
   cut to 7 characters - every 0.74.2 rc read "0.74.2-", and a panel on
   another rc was never told apart - and a panel that took the anchor with
   'sync anchor' said 'anchor -'. */
static void s_status(void)
{
    boot(2);
    uint8_t a[62];                            /* a third panel, on rc10 */
    memset(a, 0, sizeof(a));
    memcpy(a, "WHML", 4); a[4] = 1; a[5] = 1; a[6] = 2;
    strcpy((char *)a + 10, "Four");
    strcpy((char *)a + 26, "0.74.2-rc10");    /* 11 characters */
    sim_inject(0, htonl(0xC0A80132u), a, sizeof(a));    /* 192.168.1.50 */
    sim_run_for(50000);
    char n16[16], f12[12], got[16] = "(not heard)";
    uint32_t age = 0;
    uint8_t role = 0;
    for (int i = 0; U[0].whm_sync_peer_iter &&
                    U[0].whm_sync_peer_iter(i, n16, f12, &age, &role); i++)
        if (!strcmp(n16, "Four")) {
            memcpy(got, f12, sizeof(f12));
            got[sizeof(f12)] = 0;
        }
    CHECK(!strcmp(got, "0.74.2-rc10"), "a peer's version, whole: 'Four' on '%s'", got);
    int u = conductor() == 0 ? 1 : 0;         /* a member takes the anchor */
    sim_console(u, "sync anchor");
    sim_run_for(5000000);
    char mo[16] = "", ro[16] = "", an[16] = "";
    uint8_t pr = 0;
    if (U[u].whm_sync_status_brief) U[u].whm_sync_status_brief(mo, ro, &pr, an);
    CHECK(U[u].hv_sync_role() == 1 && !strcmp(an, k_names[u]), "'sync anchor' on %s: it "
          "conducts (%s) and its status names the anchor - itself ('anchor %s')",
          k_names[u], ro, an);
}

/* ===================== rc9: trust - approved identities, the sealed state
   plane, the fleet's firmware, the watch's bridge. Each scenario plays one
   attack against a fleet the harness boots as an upgraded one (each panel
   has the others pinned in rc8's form: rc9 keeps them approved); each fails
   on rc8 (93bacd3) and passes on rc9. The forger is the harness: it holds
   the panels' public keys (anyone on the LAN hears them) and keys of its
   own, never a panel's secret or the fleet key. */
static uint32_t g_evil = 0;
static uint32_t evil_ip(void) { return htonl(0xC0A80163u); }   /* .1.99 */
static void forger_keys(uint32_t tag, uint8_t sk[64], uint8_t pk[32],
                        uint8_t xsk[32], uint8_t xpk[32])
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(tag * 131 + i * 17 + 3);
    crypto_eddsa_key_pair(sk, pk, seed);
    for (int i = 0; i < 32; i++) xsk[i] = (uint8_t)(tag * 71 + i * 29 + 1);
    crypto_x25519_public_key(xpk, xsk);
}
/* an IDENT: rc8's 88 B (sk NULL), or rc9's 152 B signed by sk */
static int mk_ident(uint8_t *b, const char *name, const uint8_t pk[32],
                    const uint8_t xpk[32], const uint8_t *sk)
{
    memset(b, 0, 152);
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 13;
    strncpy((char *)b + 8, name, 15);
    memcpy(b + 24, pk, 32);
    memcpy(b + 56, xpk, 32);
    if (!sk) return 88;
    crypto_eddsa_sign(b + 88, sk, b, 88);
    return 152;
}
/* a bare announce (62 B): role byte, prio, the clock pair */
static int mk_ann(uint8_t *a, const char *name, uint8_t role, uint8_t prio,
                  int64_t epoch_us, int64_t tsf_us, uint16_t seq)
{
    memset(a, 0, 62);
    memcpy(a, "WHML", 4); a[4] = 1; a[5] = 1; a[6] = role; a[7] = prio;
    memcpy(a + 8, &seq, 2);
    strncpy((char *)a + 10, name, 15);
    strcpy((char *)a + 26, "0.74.2-rc9");
    memcpy(a + 38, &epoch_us, 8);
    memcpy(a + 46, &tsf_us, 8);
    return 62;
}
static void inject_all(const void *b, int n, uint32_t ip)
{
    for (int u = 0; u < g_nunits; u++) sim_inject(u, ip, b, n);
}
/* every keywrap one panel sent to a name since the recorder started, and
   how many of them open with the exchange key a forger holds */
static void wraps_to(int from, const char *to, const uint8_t xsk[32],
                     const uint8_t their_xpk[32], const uint8_t key[32],
                     int *nw, int *opened)
{
    *nw = *opened = 0;
    uint8_t kp[32], out[32];
    crypto_x25519(kp, xsk, their_xpk);
    for (int i = 0; i < g_ntxrec; i++) {
        txrec_t *r = &g_txrec[i];
        if (r->u != from || r->type != 14 || r->n != 112 ||
            strncmp((char *)r->b + 24, to, 16)) continue;
        (*nw)++;
        if (crypto_aead_unlock(out, r->b + 96, kp, r->b + 40, NULL, 0, r->b + 64, 32) == 0 &&
            !memcmp(out, key, 32))
            (*opened)++;
    }
}

/* THE EXCHANGE KEY, SWAPPED (rc8's hole, found writing rc9). rc8 took any
   IDENT carrying a pinned name's Ed25519 key - public, on the air every few
   seconds - as that name's, and replaced its X25519 key with the one it
   carried. So: (1) the forger's key under Two's name at the anchor, and the
   anchor's next keywrap to Two opened with the forger's key - the fleet
   key; (2) the forger's key under the anchor's name at Two, and a wrap
   "from the anchor" made with it was adopted - every seal Two made after
   was the forger's. rc9: an approved pin's exchange key changes only by a
   signed IDENT from its own key. */
static void s_xpk_swap(void)
{
    boot(3);
    int cnd = conductor(), vic = cnd == 1 ? 2 : 1;
    uint8_t fsk[64], fpk[32], fxsk[32], fxpk[32], b[160];
    forger_keys(1, fsk, fpk, fxsk, fxpk);
    int n = mk_ident(b, k_names[vic], g_hv_pk[vic], fxpk, NULL);
    g_ntxrec = 0;
    g_txrec_on = 1;
    for (int k = 0; k < 8; k++) {
        sim_inject(cnd, evil_ip(), b, n);
        sim_run_for(1000000);
    }
    g_txrec_on = 0;
    uint8_t key[32];
    int keyed = U[cnd].hv_sync_key(key), nw, op;
    wraps_to(cnd, k_names[vic], fxsk, g_hv_xpk[cnd], key, &nw, &op);
    CHECK(keyed && nw > 0, "the anchor (%s) went on wrapping the fleet key to %s (%d wraps in 8 s)",
          k_names[cnd], k_names[vic], nw);
    CHECK(op == 0, "an unsigned IDENT with %s's key and the forger's exchange key: none of "
          "the anchor's wraps to %s opens with the forger's (%d of %d did - the fleet key)",
          k_names[vic], k_names[vic], op, nw);
    if (getenv("HV_DEBUG") || op) printf("    %s's log:\n%s\n", k_names[cnd], sim_log(cnd));
    CHECK(strstr(sim_log(cnd), "carries an exchange key") != NULL ||
          strstr(sim_log(cnd), "carries another exchange key") != NULL,
          "and the anchor says it ignored it");
    /* (2) the anchor's exchange key, swapped at the victim; then a wrap
       "from the anchor" with the forger's key */
    n = mk_ident(b, k_names[cnd], g_hv_pk[cnd], fxpk, NULL);
    sim_inject(vic, evil_ip(), b, n);
    sim_run_for(200000);
    uint8_t w[112], kp[32], evilk[32];
    memset(w, 0, sizeof(w));
    memcpy(w, "WHML", 4); w[4] = 2; w[5] = 14;
    strncpy((char *)w + 8, k_names[cnd], 15);
    strncpy((char *)w + 24, k_names[vic], 15);
    for (int i = 0; i < 24; i++) w[40 + i] = (uint8_t)(i * 13 + 7);
    for (int i = 0; i < 32; i++) evilk[i] = (uint8_t)(0xE0 ^ i);
    crypto_x25519(kp, fxsk, g_hv_xpk[vic]);
    crypto_aead_lock(w + 64, w + 96, kp, w + 40, NULL, 0, evilk, 32);
    sim_inject(vic, evil_ip(), w, sizeof(w));
    sim_run_for(200000);
    uint8_t vk[32];
    U[vic].hv_sync_key(vk);
    CHECK(memcmp(vk, evilk, 32) != 0, "a wrap 'from the anchor' made with the forger's key, "
          "after an unsigned IDENT gave the anchor's name the forger's exchange key: %s "
          "keeps the fleet's key", k_names[vic]);
    CHECK(U[vic].hv_sync_key_fp() == U[cnd].hv_sync_key_fp(), "and %s still shares the "
          "anchor's key", k_names[vic]);
}

/* A NEW NAME, TRUSTED ON SIGHT (B-3). rc8 pinned the first IDENT heard for
   any name: one IDENT and one announce as "Mallory", and within 3 s the
   anchor wrapped the fleet key to it, and a line Mallory signed ran on every
   panel. rc9: Mallory is pending until a person approves it; nothing is
   wrapped to it, and its signed line is dropped. */
static void s_tofu_name(void)
{
    boot(3);
    int cnd = conductor(), m = (cnd + 1) % 3;
    uint8_t msk[64], mpk[32], mxsk[32], mxpk[32], b[160], a[62];
    forger_keys(2, msk, mpk, mxsk, mxpk);
    g_ntxrec = 0;
    g_txrec_on = 1;
    for (int k = 0; k < 8; k++) {
        int n = mk_ident(b, "Mallory", mpk, mxpk, NULL);
        inject_all(b, n, evil_ip());
        n = mk_ident(b, "Mallory", mpk, mxpk, msk);
        inject_all(b, n, evil_ip());
        mk_ann(a, "Mallory", WHM_SYNC_MEMBER, 100, 0, sim_tsf(0), (uint16_t)k);
        inject_all(a, 62, evil_ip());
        sim_run_for(1000000);
    }
    g_txrec_on = 0;
    uint8_t key[32];
    U[cnd].hv_sync_key(key);
    int nw, op;
    wraps_to(cnd, "Mallory", mxsk, g_hv_xpk[cnd], key, &nw, &op);
    CHECK(op == 0 && nw == 0, "IDENTs and announces as 'Mallory' for 8 s: the anchor wraps "
          "the fleet key to it %d times (%d opened by Mallory)", nw, op);
    CHECK(U[cnd].whm_pin_approved && !U[cnd].whm_pin_approved("Mallory") &&
          U[cnd].whm_pend_count && U[cnd].whm_pend_count() >= 1,
          "Mallory is pending on the anchor, not approved");
    sim_log_clear(m);
    uint8_t c[284];
    mk_signed(c, "Mallory", msk, "", sim_tsf(m) + 300000, "pattern life", 0x4d410001u,
              sim_tsf(m));
    sim_inject(m, evil_ip(), c, 284);
    sim_run_for(2000000);
    CHECK(!strstr(sim_log(m), "fleet: exec 'pattern life'") &&
          strstr(sim_log(m), "Mallory is not approved here") != NULL,
          "a line Mallory signed is dropped on %s, which says why", k_names[m]);
}

/* WHO IS THE ANCHOR (B-4). rc8 elected from bare announces: one naming a
   panel that does not exist "anchor", prio 255, made every member follow
   it - and the real anchor step down. rc9: a keyed panel takes claims from
   verified copies alone (sealed over the announce and its sender's
   address). */
static void s_claim_spoof(void)
{
    boot(3);
    int cnd = conductor();
    uint8_t a[62];
    for (int k = 0; k < 12; k++) {
        mk_ann(a, "Zed", 0x80 | WHM_SYNC_CONDUCTOR, 255, 0, sim_tsf(0), (uint16_t)(900 + k));
        inject_all(a, 62, evil_ip());
        sim_run_for(1000000);
    }
    int follow = 0, still = U[cnd].hv_sync_role() == WHM_SYNC_CONDUCTOR;
    for (int u = 0; u < 3; u++) {
        if (u == cnd) continue;
        char an[16];
        U[u].hv_sync_anchor(an);
        follow += !strcmp(an, k_names[cnd]);
        if (getenv("HV_DEBUG")) printf("    %s follows '%s'\n", k_names[u], an);
    }
    CHECK(still, "12 s of announces from 'Zed' claiming the anchor at prio 255: %s is still "
          "the anchor", k_names[cnd]);
    CHECK(follow == 2, "and both members still follow it (%d of 2)", follow);
}

/* THE FLEET'S CLOCK (B-4, and an rc8 defect found writing rc9). A member
   takes the sky clock - the walker's world time - from its anchor's
   announce. rc8 took it from any bare announce in the anchor's name with
   the plain conductor role byte: an hour-off epoch moved it. And it never
   took it from the anchor itself: an elected anchor's role byte carries
   bit 7, and rc8 compared the whole byte. rc9: from the anchor's verified
   copy, the role's low bits. */
static void s_clock_spoof(void)
{
    boot(2);
    int cnd = conductor(), m = cnd ^ 1;
    sim_run_for(3000000);
    int64_t mine = U[m].hv_ui_sky_off(), anch = U[cnd].hv_ui_sky_off();
    CHECK(mine != INT64_MIN && mine == anch, "the member takes its anchor's sky clock "
          "(member %lld s, anchor %lld s)", (long long)mine, (long long)anch);
    uint8_t a[62];
    int64_t tsf = sim_tsf(m);
    int64_t epoch = hv_wall_us(m) + 3600LL * 1000000;           /* an hour on */
    for (int k = 0; k < 3; k++) {
        mk_ann(a, k_names[cnd], WHM_SYNC_CONDUCTOR, 200, epoch, tsf, (uint16_t)(700 + k));
        sim_inject(m, evil_ip(), a, 62);
        sim_run_for(300000);
    }
    int64_t after = U[m].hv_ui_sky_off();
    CHECK(after == mine, "a bare announce in the anchor's name, an hour off: the member's sky "
          "clock does not move (%lld s -> %lld s)", (long long)mine, (long long)after);
}

/* THE STATE PLANE, SEALED (S3, S4). rc8 took unsealed state packets
   unless 'secure strict on' was set, and four types were never sealed: a
   life edge (another panel's cells written into this one's board), the DJ
   announce (every panel tunes in), the NYE takeover (every panel's
   display). rc9: strict once keyed; all four sealed by their senders. */
static void s_state_sealed(void)
{
    boot(2);
    int cnd = conductor(), m = cnd ^ 1;
    uint8_t b[160];
    /* a walk input, v3 */
    int q0 = U[m].hv_ui_wkq_n ? U[m].hv_ui_wkq_n() : 0;
    memset(b, 0, sizeof(b));
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 11; b[6] = 4;
    uint32_t ex = 50, sq = 0x6000;
    memcpy(b + 8, &ex, 4); memcpy(b + 12, &sq, 4);
    strcpy((char *)b + 16, "Ghost");
    int64_t an = 5;
    memcpy(b + 36, &an, 8);
    sim_inject(m, evil_ip(), b, 44);
    sim_run_for(100000);
    int q1 = U[m].hv_ui_wkq_n ? U[m].hv_ui_wkq_n() : 0;
    CHECK(q1 == q0, "an unsealed walk input from a stranger: refused (queue %d -> %d)", q0, q1);
    /* a life edge into strip 6 */
    memset(b, 0, sizeof(b));
    memcpy(b, "WHML", 4); b[4] = 1; b[5] = 2; b[6] = 6; b[7] = 1;
    uint32_t gen = 777;
    memcpy(b + 8, &gen, 4);
    memset(b + 12, 9, 64);                 /* whm_life_edge_t: 76 B */
    sim_inject(m, evil_ip(), b, 76);
    sim_run_for(100000);
    uint8_t cells[64];
    uint32_t g2 = 0;
    bool got = U[m].whm_sync_life_edge && U[m].whm_sync_life_edge(6, 1, cells, &g2);
    CHECK(!got, "an unsealed life edge: not stored (rc8 wrote it into the board)");
    int n = U[cnd].hv_sync_seal(b, 76);
    sim_log_clear(m);
    sim_inject(m, sim_ip(cnd), b, n);
    sim_run_for(100000);
    got = U[m].whm_sync_life_edge && U[m].whm_sync_life_edge(6, 1, cells, &g2);
    if (getenv("HV_DEBUG") || !got) printf("    %s's log:\n%s\n", k_names[m], sim_log(m));
    CHECK(n == 92 && got && g2 == 777, "the same edge sealed with the fleet key: stored (%d B)", n);
    /* the NYE takeover */
    uint32_t y0 = U[m].hv_ui_nye_seq();
    memset(b, 0, sizeof(b));
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 7;
    uint16_t yr = 2027;
    memcpy(b + 6, &yr, 2);
    uint32_t nsq = 0x7000;
    memcpy(b + 8, &nsq, 4);
    strcpy((char *)b + 12, "Ghost");
    strcpy((char *)b + 28, "UTC");
    int64_t st = sim_tsf(m) + 1000000;
    memcpy(b + 36, &st, 8);
    sim_inject(m, evil_ip(), b, 44);
    sim_run_for(100000);
    uint32_t y1 = U[m].hv_ui_nye_seq();
    CHECK(y1 == y0, "an unsealed NYE takeover: refused (joins %u -> %u)", y0, y1);
    /* the DJ announce */
    int d0 = U[m].hv_dj_rx();
    memset(b, 0, sizeof(b));
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 6; b[6] = 1; b[7] = 2;
    uint32_t dsq = 0x8000, rate = 44100;
    memcpy(b + 8, &dsq, 4); memcpy(b + 12, &rate, 4);
    strcpy((char *)b + 16, "Ghost");
    strcpy((char *)b + 32, "tune in");
    sim_inject(m, evil_ip(), b, 96);
    sim_run_for(100000);
    int d1 = U[m].hv_dj_rx();
    CHECK(d1 == d0, "an unsealed DJ announce: refused (the player took %d)", d1 - d0);
    /* the senders seal their own: the anchor's NYE and life edge on the air */
    g_ntxrec = 0;
    g_txrec_on = 1;
    if (U[cnd].whm_sync_nye_send) U[cnd].whm_sync_nye_send("UTC", 2027, sim_tsf(cnd) + 5000000);
    sim_run_for(300000);
    g_txrec_on = 0;
    int nye_n = 0, nye_sealed = 0;
    for (int i = 0; i < g_ntxrec; i++)
        if (g_txrec[i].u == cnd && g_txrec[i].type == 7) {
            nye_n++;
            nye_sealed += g_txrec[i].n == 44 + 16;
        }
    CHECK(nye_n > 0 && nye_sealed == nye_n, "the anchor's own NYE beacon goes out sealed "
          "(%d of %d copies)", nye_sealed, nye_n);
    CHECK(U[m].hv_ui_nye_seq() != y1, "and the member takes it");
}

/* THE FLEET'S FIRMWARE (B-16b). /fw served the panel's image to anyone on
   the LAN - and the image holds what was compiled into it (the SoftAP's
   password among it). rc9: to an approved panel whose verified copy came
   from the asking address, or to the write token. */
static void s_fw_auth(void)
{
    boot(2);
    static uint8_t img[65536];
    for (int i = 0; i < (int)sizeof(img); i++) img[i] = (uint8_t)(i * 7 + 1);
    img[0] = 0xE9;
    hv_fw.b = img; hv_fw.size = sizeof(img); hv_fw.image_len = sizeof(img);
    sim_fw_rx_t r;
    sim_http_auth("");
    g_fw_client_ip = evil_ip();
    sim_http_fw(0, "/fw", "image", &r);
    CHECK(r.status == 401, "a LAN host without the token asks for /fw: %d (%zu B; rc8 "
          "served it the image)", r.status, r.n);
    free(r.body);
    sim_http_auth("Bearer 0123456789abcdef01234567");
    sim_http_fw(0, "/fw", "image", &r);
    CHECK(r.status == 401, "with a wrong token: %d", r.status);
    free(r.body);
    sim_http_auth("auto");
    sim_http_fw(0, "/fw", "image", &r);
    CHECK(r.status == 200 && r.n == sizeof(img), "with the write token: %d (%zu B)", r.status, r.n);
    free(r.body);
    sim_run_for(6000000);                    /* Two's next verified copy (5 s) */
    sim_http_auth("");
    g_fw_client_ip = sim_ip(1);              /* Two: approved, verified */
    if (getenv("HV_DEBUG")) {
        printf("    peer_ok(Two) = %d, approved(Two) = %d\n",
               U[0].whm_sync_peer_ok(sim_ip(1)), U[0].whm_pin_approved("Two"));
        U[0].whm_sync_status_print();
        printf("%s\n", sim_log(0));
    }
    sim_http_fw(0, "/fw", "image", &r);
    CHECK(r.status == 200 && r.n == sizeof(img), "from Two's own address, no token (an rc8 "
          "panel pulling during the upgrade sends none): %d (%zu B)", r.status, r.n);
    free(r.body);
    sim_http_auth("auto");
    g_fw_client_ip = 0;
    hv_fw.b = NULL; hv_fw.size = 0;
}

/* THE WATCH'S BRIDGE (S6). The paired watch reaches the fleet through its
   panel; rc8 put its datagrams on the LAN as they came - an unsealed walk
   input, an unsigned line - the forms rc9 refuses everywhere. rc9: the
   panel seals the watch's inputs with the fleet key and signs its lines
   (the verbs they could always run). */
static void s_bridge(void)
{
    boot(3);
    int cnd = conductor(), br = cnd == 1 ? 2 : 1, o = 3 - cnd - br;
    uint8_t b[64];
    memset(b, 0, sizeof(b));
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 11; b[6] = 5;    /* SEEK */
    uint32_t ex = 0, sq = 7;
    memcpy(b + 8, &ex, 4); memcpy(b + 12, &sq, 4);
    strcpy((char *)b + 16, "watch");
    float x = 144.0f;
    memcpy(b + 32, &x, 4);
    int q0 = U[o].hv_ui_wkq_n ? U[o].hv_ui_wkq_n() : 0;
    g_ntxrec = 0;
    g_txrec_on = 1;
    /* the tunnel's door (whm_sync_tunnel_rx, what whlink_glue.c hands each
       WHMCAST datagram to); an older tree: what its glue did */
    char tg[16] = "", ln9[160] = "";
    int tr = 99;
    if (U[br].whm_sync_tunnel_rx) tr = U[br].whm_sync_tunnel_rx(b, 36, tg, ln9);
    else if (U[br].whm_sync_tunnel_state) U[br].whm_sync_tunnel_state(b, 36);
    else U[br].whm_sync_inject(b, 36, true);      /* what rc8's bridge did */
    sim_run_for(200000);
    g_txrec_on = 0;
    int on_air = 0, sealed = 0;
    for (int i = 0; i < g_ntxrec; i++)
        if (g_txrec[i].u == br && g_txrec[i].type == 11) {
            on_air++;
            sealed += g_txrec[i].n == 36 + 16;
        }
    int q1 = U[o].hv_ui_wkq_n ? U[o].hv_ui_wkq_n() : 0;
    CHECK(on_air > 0 && sealed == on_air && tr == 1, "the watch's walk input, through the "
          "tunnel's door, goes on the LAN sealed by its panel (%d of %d datagrams; door %d)",
          sealed, on_air, tr);
    CHECK(q1 > q0, "and reaches another panel's walker (queue %d -> %d)", q0, q1);
    bool fn = U[br].whm_sync_tunnel_line != NULL;
    CHECK(fn, "the bridge signs the watch's lines (whm_sync_tunnel_line)");
    if (!fn) return;
    sim_log_clear(o);
    U[br].whm_sync_tunnel_line(NULL, "pattern walker");
    sim_run_for(2000000);
    CHECK(strstr(sim_log(o), "fleet: exec 'pattern walker'") != NULL, "the watch's "
          "'pattern walker', signed by %s, runs on %s", k_names[br], k_names[o]);
    sim_log_clear(o);
    int rc = U[br].whm_sync_tunnel_line(NULL, "secure strict off");
    sim_run_for(2000000);
    CHECK(rc != 0 && !strstr(sim_log(o), "fleet: exec 'secure strict off'"), "its 'secure "
          "strict off' is refused at the bridge - over the tunnel it shows, plays or reads");
    if (!U[br].whm_sync_tunnel_rx) {
        CHECK(0, "the tunnel's door sorts what the watch sends (whm_sync_tunnel_rx)");
        return;
    }
    /* the door, each kind: an unsigned line comes back to be signed; a
       walk input of another size, an IDENT, anything else: not sent on */
    uint8_t c[212];
    memset(c, 0, sizeof(c));
    memcpy(c, "WHML", 4); c[4] = 2; c[5] = 3;
    strcpy((char *)c + 12, "watch");
    strcpy((char *)c + 28, k_names[o]);
    strcpy((char *)c + 52, "pattern walker");
    memset(tg, 0, sizeof(tg)); memset(ln9, 0, sizeof(ln9));
    int t1 = U[br].whm_sync_tunnel_rx(c, 212, tg, ln9);
    CHECK(t1 == 2 && !strcmp(tg, k_names[o]) && !strcmp(ln9, "pattern walker"), "an unsigned "
          "line comes back from the door to be signed, its target and line whole (door %d, "
          "'%s' '%s')", t1, tg, ln9);
    uint8_t id[152];
    memset(id, 0, sizeof(id));
    memcpy(id, "WHML", 4); id[4] = 2; id[5] = 13;
    strcpy((char *)id + 8, "watch");
    g_ntxrec = 0;
    g_txrec_on = 1;
    int t2 = U[br].whm_sync_tunnel_rx(id, 152, tg, ln9);
    int t3 = U[br].whm_sync_tunnel_rx(b, 40, tg, ln9);
    int t4 = U[br].whm_sync_tunnel_rx(c, 100, tg, ln9);
    sim_run_for(200000);
    g_txrec_on = 0;
    int sent = 0;
    for (int i = 0; i < g_ntxrec; i++) sent += g_txrec[i].u == br;
    CHECK(t2 == -1 && t3 == 3 && t4 == -1 && sent == 0, "an IDENT, a 40 B walk input, a 100 B "
          "line: none sent on (door %d %d %d; %d datagrams)", t2, t3, t4, sent);
}

/* THE PINS A PERSON APPROVES (S2), end to end on a fleet that trusts
   nobody yet: each member approves its anchor; the anchor approves each
   member, tells the fleet, and hands each the rest of the list; keywraps
   follow. A member's 'keys forget' over the fleet is refused; the anchor's
   'keys forget' tells the fleet and gives the others a new key, which the
   forgotten panel does not get. */
static void s_keys(void)
{
    g_hv_seed_pins = 0;
    boot_ex(3, false);
    if (!ufn_have(0, "whm_pin_approved (approved pins)", (void *)U[0].whm_pin_approved)) {
        g_fail = 1;
        g_hv_seed_pins = 1;
        return;
    }
    sim_run_for(17000000);                 /* every IDENT heard (15 s) */
    int cnd = conductor(), m1 = (cnd + 1) % 3, m2 = (cnd + 2) % 3;
    CHECK(!U[m1].hv_sync_keyed() && !U[m2].hv_sync_keyed(), "nobody approved: the members "
          "have no fleet key (%d %d)", U[m1].hv_sync_keyed(), U[m2].hv_sync_keyed());
    char ln[96];
    snprintf(ln, sizeof(ln), "keys approve %s", k_names[cnd]);
    int r1 = sim_console(m1, ln), r2 = sim_console(m2, ln);
    CHECK(r1 == 0 && r2 == 0, "each member approves its anchor ('%s': rc %d, %d)", ln, r1, r2);
    sim_log_clear(cnd);
    snprintf(ln, sizeof(ln), "keys approve %s", k_names[m1]);
    int r3 = sim_console(cnd, ln);
    sim_run_for(3000000);
    snprintf(ln, sizeof(ln), "keys approve %s", k_names[m2]);
    int r4 = sim_console(cnd, ln);
    sim_run_for(6000000);
    CHECK(r3 == 0 && r4 == 0 && strstr(sim_log(cnd), "telling the fleet"), "the anchor "
          "approves each member and tells the fleet (rc %d, %d)", r3, r4);
    bool ready = sim_run_until(all_ready, 10000000);
    CHECK(ready, "then every panel holds the one fleet key");
    bool m1m2 = U[m1].whm_pin_approved && U[m1].whm_pin_approved(k_names[m2]) &&
                U[m2].whm_pin_approved(k_names[m1]);
    CHECK(m1m2, "and the members approved each other from their anchor's lines (the list "
          "it handed out)");
    /* a member's 'keys forget' over the fleet: refused */
    uint8_t c[284];
    snprintf(ln, sizeof(ln), "keys forget %s", k_names[cnd]);
    sim_log_clear(m2);
    mk_signed(c, k_names[m1], g_hv_sk[m1], k_names[m2], sim_tsf(m2) + 300000, ln,
              0x6b650001u, sim_tsf(m2));
    sim_inject(m2, sim_ip(m1), c, 284);
    sim_run_for(2000000);
    CHECK(U[m2].whm_pin_approved(k_names[cnd]) &&
          strstr(sim_log(m2), "runs only from this panel's anchor") != NULL,
          "%s's signed '%s' is refused on %s: only the anchor's lines change the pins",
          k_names[m1], ln, k_names[m2]);
    /* (rc9) a name the anchor only heard - pending, never approved, never
       given the key: 'keys forget' drops it and mints NO new key (a new
       key changes the fleet's HTTP token too) */
    {
        uint8_t ssk[64], spk[32], sxsk[32], sxpk[32], ib[160];
        forger_keys(77, ssk, spk, sxsk, sxpk);
        int ni = mk_ident(ib, "Stray", spk, sxpk, ssk);
        sim_inject(cnd, evil_ip(), ib, ni);
        sim_run_for(300000);
        uint32_t f0 = U[cnd].hv_sync_key_fp();
        int pc0 = U[cnd].whm_pend_count();
        sim_log_clear(cnd);
        int rs = sim_console(cnd, "keys forget Stray");
        sim_run_for(3000000);
        CHECK(pc0 >= 1 && rs == 0 && U[cnd].whm_pend_count() == pc0 - 1 &&
              U[cnd].hv_sync_key_fp() == f0 && U[m1].hv_sync_key_fp() == f0 &&
              !strstr(sim_log(cnd), "a new fleet key"),
              "'keys forget Stray' (only pending) on the anchor: dropped (pending %d -> %d), "
              "the fleet key unchanged (%s)", pc0, U[cnd].whm_pend_count(),
              U[cnd].hv_sync_key_fp() == f0 ? "same" : "NEW");
    }
    /* the anchor forgets m2 */
    uint32_t fp0 = U[cnd].hv_sync_key_fp();
    snprintf(ln, sizeof(ln), "keys forget %s", k_names[m2]);
    int r5 = sim_console(cnd, ln);
    sim_run_for(4000000);
    uint32_t fpa = U[cnd].hv_sync_key_fp(), fp1 = U[m1].hv_sync_key_fp(),
             fp2 = U[m2].hv_sync_key_fp();
    CHECK(r5 == 0 && fpa != fp0 && fp1 == fpa && fp2 == fp0, "'%s' on the anchor: a new key, "
          "%s has it, %s keeps the old one", ln, k_names[m1], k_names[m2]);
    CHECK(!U[m1].whm_pin_approved(k_names[m2]), "and %s forgot %s too (the anchor's line)",
          k_names[m1], k_names[m2]);
    /* the forgotten panel's sealed input: the members' tags fail */
    uint8_t b[64];
    memset(b, 0, sizeof(b));
    memcpy(b, "WHML", 4); b[4] = 2; b[5] = 11; b[6] = 4;
    uint32_t ex = 9, sq = 0x6600;
    memcpy(b + 8, &ex, 4); memcpy(b + 12, &sq, 4);
    strcpy((char *)b + 16, k_names[m2]);
    int64_t an = 5;
    memcpy(b + 36, &an, 8);
    int n = U[m2].hv_sync_seal(b, 44);
    int q0 = U[m1].hv_ui_wkq_n ? U[m1].hv_ui_wkq_n() : 0;
    sim_inject(m1, sim_ip(m2), b, n);
    sim_run_for(100000);
    int q1 = U[m1].hv_ui_wkq_n ? U[m1].hv_ui_wkq_n() : 0;
    CHECK(q1 == q0, "a walk input %s seals with the old key: refused on %s (BAD TAG)",
          k_names[m2], k_names[m1]);
    g_hv_seed_pins = 1;
}

/* AN IDENT FLOOD (B-7), AND A FLOOD OF SIGNATURES. rc8 pinned every new
   name it heard - in NVS: 60 IDENTs, 120 flash writes, and the registry
   grew until it no longer fit the broker. rc9 keeps pending identities in
   RAM, 8 at most. And a check of each signature costs the receiver
   milliseconds: 10 a second, 20 at once - past that a datagram that needs
   one is dropped and counted, and a real line still runs after. */
static void s_flood(void)
{
    boot(2);
    int cnd = conductor(), m = cnd ^ 1;
    int kv0 = U[m].hv_kv_count("pin") + U[m].hv_kv_count("p#") + U[m].hv_kv_count("x#");
    uint8_t b[160];
    for (int k = 0; k < 60; k++) {
        uint8_t sk[64], pk[32], xsk[32], xpk[32];
        forger_keys(100 + (uint32_t)k, sk, pk, xsk, xpk);
        char nm[16];
        snprintf(nm, sizeof(nm), "Bot%02d", k);
        int n = mk_ident(b, nm, pk, xpk, NULL);
        sim_inject(m, evil_ip(), b, n);
        if (k % 5 == 4) sim_run_for(50000);
    }
    sim_run_for(500000);
    int kv1 = U[m].hv_kv_count("pin") + U[m].hv_kv_count("p#") + U[m].hv_kv_count("x#");
    CHECK(kv1 == kv0, "60 IDENTs from new names write nothing to the panel's NVS (%d keys "
          "before, %d after)", kv0, kv1);
    int pend = U[m].whm_pend_count ? U[m].whm_pend_count() : -1;
    CHECK(pend == 8, "8 of them are pending, in RAM (%d)", pend);
    /* 100 lines in the anchor's name, garbage signatures, at once */
    sim_run_for(3000000);
    sim_log_clear(m);
    uint8_t c[284];
    for (int k = 0; k < 100; k++) {        /* 10 ms apart: the sim's UDP */
        mk_cmd(c, k_names[cnd], "", sim_tsf(m) + 300000,   /* mailbox is 6 */
               "pattern life", 0x666600u + (uint32_t)k);    /* deep, as lwIP's */
        int64_t nonce = sim_tsf(m) + k;
        memcpy(c + 212, &nonce, 8);
        memset(c + 220, 0x5a ^ k, 64);
        sim_inject(m, evil_ip(), c, 284);
        sim_run_for(10000);
    }
    sim_run_for(100000);
    if (U[m].whm_sync_status_print) U[m].whm_sync_status_print();
    const char *lg = sim_log(m);
    const char *t = strstr(lg, "trust:  unsigned=");
    int us = -1, na = -1, bad = -1, rep = -1, unc = -1;
    if (t) sscanf(t, "trust:  unsigned=%d not approved=%d bad signature=%d replay=%d "
                  "unchecked (flood)=%d", &us, &na, &bad, &rep, &unc);
    CHECK(t && bad + unc == 100 && bad >= 20 && bad <= 35 && unc >= 65, "100 forged "
          "signatures in 1 s: %d checked (and refused), %d dropped unchecked", bad, unc);
    sim_run_for(3000000);
    sim_log_clear(m);
    mk_signed(c, k_names[cnd], g_hv_sk[cnd], "", sim_tsf(m) + 300000, "pattern life",
              0x77880001u, sim_tsf(m));
    sim_inject(m, sim_ip(cnd), c, 284);
    sim_run_for(2000000);
    CHECK(strstr(sim_log(m), "fleet: exec 'pattern life'") != NULL, "3 s later the anchor's "
          "real line runs");
}

/* LONG NAMES (B-8). An NVS key is 15 characters, and rc8 kept a pin at
   "pin." + its name - cut to 15 by the broker. Two panels named
   "Livingroom-12" and "Livingroom-13" shared one key: the second's key
   replaced the first's, and the second could sign as the first. rc9 keeps
   each pin at a key of its own (a hash of the name). */
static void s_long_names(void)
{
    boot(2);
    int cnd = conductor(), m = cnd ^ 1;
    uint8_t ska[64], pka[32], xska[32], xpka[32], skb[64], pkb[32], xskb[32], xpkb[32];
    forger_keys(41, ska, pka, xska, xpka);
    forger_keys(42, skb, pkb, xskb, xpkb);
    const char *na = "Livingroom-12", *nb = "Livingroom-13";
    uint8_t b[160];
    /* their IDENTs (rc8 pins on sight); then a person approves both (rc9) */
    int n = mk_ident(b, na, pka, xpka, NULL);
    sim_inject(m, htonl(0xC0A80170u), b, n);
    sim_run_for(100000);
    n = mk_ident(b, nb, pkb, xpkb, NULL);
    sim_inject(m, htonl(0xC0A80171u), b, n);
    sim_run_for(100000);
    char hx[65], ln[120];
    for (int i = 0; i < 32; i++) sprintf(hx + 2 * i, "%02x", pka[i]);
    snprintf(ln, sizeof(ln), "keys approve %s %s", na, hx);
    sim_console(m, ln);
    for (int i = 0; i < 32; i++) sprintf(hx + 2 * i, "%02x", pkb[i]);
    snprintf(ln, sizeof(ln), "keys approve %s %s", nb, hx);
    sim_console(m, ln);
    /* rc8 pinned the first at the shared key and refused the second as a
       MISMATCH: the first's key then stood for both names */
    sim_log_clear(m);
    uint8_t c[284];
    mk_signed(c, nb, ska, "", sim_tsf(m) + 300000, "pattern life", 0x4c420001u, sim_tsf(m));
    sim_inject(m, htonl(0xC0A80170u), c, 284);
    sim_run_for(2000000);
    CHECK(!strstr(sim_log(m), "fleet: exec 'pattern life'"), "a line signed by '%s' but "
          "sent as '%s': it does not run", na, nb);
    sim_log_clear(m);
    mk_signed(c, nb, skb, "", sim_tsf(m) + 300000, "pattern clock", 0x4c410001u, sim_tsf(m));
    sim_inject(m, htonl(0xC0A80171u), c, 284);
    sim_run_for(2000000);
    CHECK(strstr(sim_log(m), "fleet: exec 'pattern clock'") != NULL, "'%s''s own line runs",
          nb);
    sim_log_clear(m);
    mk_signed(c, na, ska, "", sim_tsf(m) + 300000, "pattern rain", 0x4c410002u, sim_tsf(m) + 1);
    sim_inject(m, htonl(0xC0A80170u), c, 284);
    sim_run_for(2000000);
    CHECK(strstr(sim_log(m), "fleet: exec 'pattern rain'") != NULL, "and '%s''s own line "
          "runs", na);
    (void)cnd;
}

/* A NEW FLEET KEY ON DEMAND (rc9: 'secure rekey'). On the anchor: every
   approved panel has the new key within a second or two, and the write
   token changes with it. On a member: refused. */
static void s_rekey(void)
{
    boot(3);
    int cnd = conductor(), m = (cnd + 1) % 3;
    uint32_t fp0 = U[cnd].hv_sync_key_fp();
    char t0[40] = "", t1[40] = "";
    U[cnd].whm_sync_http_token(t0, sizeof(t0));
    int rm = sim_console(m, "secure rekey");
    int rc = sim_console(cnd, "secure rekey");
    bool ok = sim_run_until(all_ready, 5000000);
    U[cnd].whm_sync_http_token(t1, sizeof(t1));
    CHECK(rm != 0, "'secure rekey' on a member is refused (rc %d)", rm);
    CHECK(rc == 0 && ok && U[cnd].hv_sync_key_fp() != fp0, "on the anchor: a new key, every "
          "panel has it (rc %d, one key: %s)", rc, ok ? "yes" : "NO");
    CHECK(t0[0] && t1[0] && strcmp(t0, t1), "the write token changed with it");
}

/* EVERY ANSWER GOES TWICE (0.75.0; the owner approved it after the
   rc13 bench, where Two's answer to the first 'fleet status brief' after
   One's reboot never reached One - Two ran the next line and answered
   that). A panel's answer went once, one datagram. Now the same bytes go
   again 30 ms later from the exec task's loop, and the sender prints the
   first copy that comes. Three panels: (1) a line to all - each member's
   answer twice, one number, 25-60 ms apart, printed once; (2) the MAC
   gives up on the next answer's unicast copy - every answer still printed,
   once; (3) five lines due together on a member - the four that run do
   not wait for their answers' second copies (each within 20 ms of the
   deadline), each answer twice; the fifth's 'dropped' answer twice at
   once, from the receive task; all five printed once. */
typedef struct { uint32_t s; int n; int64_t t0, t1; int16_t rc; } fres_grp_t;
static int fres_groups(int u, fres_grp_t *g, int max)  /* g_txrec, by number */
{
    int ng = 0;
    for (int k = 0; k < g_ntxrec; k++) {
        const txrec_t *r = &g_txrec[k];
        if (r->u != u || r->type != 19 || r->n < 12) continue;
        uint32_t s;
        int16_t rc;
        memcpy(&s, r->b + 8, 4);
        memcpy(&rc, r->b + 6, 2);
        int j = 0;
        while (j < ng && g[j].s != s) j++;
        if (j == ng) {
            if (ng == max) continue;
            g[ng] = (fres_grp_t){ s, 0, r->t, r->t, rc };
            ng++;
        }
        if (g[j].n++) g[j].t1 = r->t;
    }
    return ng;
}
static void s_answer_twice(void)
{
    boot(3);
    int cnd = conductor(), mem[2], nm = 0;
    for (int u = 0; u < 3; u++) if (u != cnd) mem[nm++] = u;
    sim_run_for(3000000);
    fres_grp_t g[8];
    /* 1: a line to all */
    sim_log_clear(cnd);
    g_ntxrec = 0;
    g_txrec_on = 1;
    sim_console(cnd, "fleet sync status");
    sim_run_for(2000000);
    g_txrec_on = 0;
    for (int i = 0; i < nm; i++) {
        int u = mem[i], ng = fres_groups(u, g, 8);
        char w[64];
        snprintf(w, sizeof(w), "[%s] sync status -> ", k_names[u]);
        int pr = count(sim_log(cnd), w);
        int64_t gap = ng ? g[0].t1 - g[0].t0 : -1;
        CHECK(ng == 1 && g[0].n == 2 && gap >= 25000 && gap <= 60000 && pr == 1,
              "a line to all: %s's answer goes twice, one number, %.1f ms apart (%d "
              "number(s), %d copies); %s's console prints it once (%d)", k_names[u],
              ng && g[0].n > 1 ? gap / 1000.0 : -1.0, ng, ng ? g[0].n : 0, k_names[cnd], pr);
    }
    /* 2: the MAC gives up on an answer's unicast copy */
    sim_log_clear(cnd);
    uint64_t lost0 = g_ns.lost;
    g_net.drop_u_type = 19;
    g_net.drop_u_n = 1;
    sim_console(cnd, "fleet screen clock");
    sim_run_for(2000000);
    int left = g_net.drop_u_n;
    g_net.drop_u_n = 0;
    int got = 0;
    for (int i = 0; i < nm; i++) {
        char w[64];
        snprintf(w, sizeof(w), "[%s] screen clock -> ", k_names[mem[i]]);
        got += count(sim_log(cnd), w) == 1;
    }
    if (getenv("HV_DEBUG") || got != nm) printf("    %s's log:\n%s\n", k_names[cnd], sim_log(cnd));
    CHECK(left == 0 && g_ns.lost > lost0 && got == nm, "the MAC gives up on the first "
          "answer's unicast copy: every member's answer is still printed, once (%d of %d)",
          got, nm);
    /* 3: five lines due together on one member */
    int tgt = mem[0];
    static const char *const ln[5] = { "screen timer", "screen stopwatch", "screen home",
                                       "screen clock", "screen env" };
    sim_log_clear(tgt);
    sim_log_clear(cnd);
    uint8_t b[284];
    uint32_t sq = 0xd7140000u;
    int64_t due = sim_tsf(tgt) + 2000000;
    g_ntxrec = 0;
    g_txrec_on = 1;
    for (int i = 0; i < 5; i++) {
        mk_signed(b, k_names[cnd], g_hv_sk[cnd], k_names[tgt], due, ln[i], ++sq,
                  sim_tsf(tgt) + i);
        sim_inject(tgt, sim_ip(cnd), b, 284);
    }
    sim_run_for(4000000);
    g_txrec_on = 0;
    int worst = -9999, nrun = 0;
    for (int i = 0; i < 4; i++) {
        char key[96];
        snprintf(key, sizeof(key), "fleet: exec '%s' (", ln[i]);
        const char *ex = strstr(sim_log(tgt), key);
        if (!ex) continue;
        nrun++;
        int lag = atoi(ex + strlen(key));
        if (lag > worst) worst = lag;
    }
    if (getenv("HV_DEBUG") || nrun != 4 || worst > 20)
        printf("    %s's log:\n%s\n", k_names[tgt], sim_log(tgt));
    CHECK(nrun == 4 && worst <= 20, "four lines due together on %s: none waits for an "
          "answer's second copy (%d run, the latest %+d ms vs its deadline)", k_names[tgt], nrun,
          worst);
    int ng = fres_groups(tgt, g, 8), later = 0, now2 = 0, printed = 0;
    for (int j = 0; j < ng; j++) {
        int64_t gap = g[j].t1 - g[j].t0;
        if (g[j].rc == 75) now2 += g[j].n == 2 && gap < 5000;
        else later += g[j].n == 2 && gap >= 25000 && gap <= 60000;
    }
    for (int i = 0; i < 5; i++) {
        char w[64];
        snprintf(w, sizeof(w), "[%s] %s -> ", k_names[tgt], ln[i]);
        printed += count(sim_log(cnd), w) == 1;
    }
    if (getenv("HV_DEBUG") || printed != 5) printf("    %s's log:\n%s\n", k_names[cnd], sim_log(cnd));
    CHECK(ng == 5 && later == 4 && now2 == 1 && printed == 5, "each of the four answers twice, "
          "25-60 ms apart (%d of 4); the dropped fifth's twice at once, from the receive task "
          "(%d of 1); %s prints each of the five once (%d of 5)", later, now2, k_names[cnd],
          printed);
}

/* ================================================== the scenario table */
typedef struct { const char *name, *group; void (*fn)(void); const char *what; } scen_t;
static const scen_t k_scen[] = {
    { "e2e-lan-2",   "e2e", s_e2e_lan2,   "browser/whmcast -> One -> type-15 unicast -> Two, plain LAN" },
    { "e2e-lan-3",   "e2e", s_e2e_lan3,   "the same, three panels, 192x64 canvas" },
    { "e2e-dtim-2",  "e2e", s_e2e_dtim2,  "AP holds broadcasts for DTIM (307 ms); video goes unicast" },
    { "e2e-dtim-3-30fps", "e2e", s_e2e_dtim3_30, "three panels at the 30 fps ceiling, DTIM AP" },
    { "e2e-bcast-dtim", "e2e", s_e2e_bcast_dtim, "no peer known: broadcast fallback through DTIM" },
    { "e2e-loss-3",  "e2e", s_e2e_loss3,  "three panels, DTIM, 5% broadcast / 1% unicast loss" },
    { "e2e-heavy-3", "e2e", s_e2e_heavy,  "three panels, worst-case RLE (up to w*h*4), 15 fps" },
#if HV_LVL
    { "e2e-jpeg-3",  "e2e", s_e2e_jpeg,   "(rc3) JPEG q90 frames, 3 panels, DTIM, 30 fps: every frame, every panel, on its line" },
#endif
    { "bench-air",   "e2e", s_bench_air,  "(rc3) the owner's 2 fps: RLE vs JPEG q90 at 15 fps on the bench's measured air" },
#if HV_LVL
    { "reply-stall", "e2e", s_reply_stall, "(rc4) 30 fps of small JPEG frames: no reply waits for the client's delayed ACK" },
#endif
#if HV_SND
    { "sound",       "e2e", s_sound,      "(rc4) frames + sound: every packet to every panel, due with its frame" },
    { "sound-air",   "e2e", s_sound_air,  "(rc4) the same on the bench's measured air" },
    { "sound-refuse","e2e", s_sound_refuse, "(rc4) the sound's refusals: the ingest, the type-20 door, the lane's gate" },
    { "stamped",     "e2e", s_stamped,    "(0.76.0-rc9) the sender keeps the clock: every panel its strip and sound, One a member; One's uploads stalled 1 s" },
    { "strips",      "e2e", s_strips,     "(0.76.0-rc8) the direct lane, each panel its own 64 columns: drawn right, the refusals" },
    { "direct",      "e2e", s_direct,     "(0.76.0-rc7) the direct lane: whmcast sends every frame and bundle to every panel, One only stamps" },
#endif
    { "fps-sweep",   "e2e", s_fps,        "5..60 fps through the ring (#7, #8)" },
    { "restart",     "e2e", s_restart,    "re-anchor: pts back, idle, +10 s jump, hostile pts (#6, H3)" },
    { "takeover",    "e2e", s_takeover,   "one sender per lane, one client per ingest (#10)" },
    { "routing",     "e2e", s_routing,    "engage from screens/patterns, return, stop, viewer leaves (#2, #5)" },
    { "file",        "e2e", s_file,       ".whm: fleet play, every grid line, end, loop, stop, replay (#3-#5, #18)" },
    { "fleet-late",  "e2e", s_fleet_late, "fleet media play run late on one panel (#15)" },
    { "blip",        "e2e", s_blip,       "a 300 ms TSF dropout on one panel holds, never ends, the show" },
    { "upload",      "e2e", s_upload,     "PUT /media + /stream/frame take the write token; preflight, names, card full (#16)" },
    { "sanitize",    "e2e", s_sanitize,   "'sync media' from a hostile manifest (#16)" },
    { "peers",       "e2e", s_peers,      "unicast peer table: learn, spoof, expire" },
    { "lead",        "e2e", s_lead,       "adaptive fleet lead from measured one-way delay (W10)" },
    { "tsf-reset",   "e2e", s_tsf_reset,  "router reboot mid-stream (#18)" },
    { "walker-in",   "e2e", s_walker_in,  "walker inputs v2/v3, sealed or not, reach the walker (0.74.2 review #5)" },
    { "tsf-cmd",     "e2e", s_tsf_cmd,    "signed fleet lines after a router reboot (0.74.2 review #4)" },
    { "lead-loss",   "e2e", s_lead_loss,  "a lost unicast copy at the adapted lead (0.74.2 review #8)" },
    { "fw-serve",    "e2e", s_fw_serve,   "the fleet's firmware: the image or the slot, three panels at once, busy past them (rc6)" },
    { "media-pull",  "e2e", s_media_pull, "sync media panel to panel; each fleet line's result line back to its sender (rc6)" },
    { "unsigned",    "e2e", s_unsigned,   "an unsigned fleet line runs only what shows, plays or reads (rc7, B-2 interim)" },
    { "walk-token",  "e2e", s_walk_token, "the walker API takes the write token (rc7)" },
    { "boot-net",    "e2e", s_boot_net,   "a panel booting before its Wi-Fi elects no one, mints nothing (rc7)" },
    { "boot-same",   "e2e", s_boot_same,  "two panels' Wi-Fi up in the same instant: one key (rc7)" },
    { "boot-cross",  "e2e", s_boot_cross, "crossing claims: one steps down before either mints (rc7)" },
    { "fresh-keys",  "e2e", s_fresh_keys, "a fleet booting with no key: no keywrap before the mint (rc8)" },
    { "boot-alone",  "e2e", s_boot_alone, "never on the network: elects after 60 s, not before (rc7 rule, rc8 test)" },
    { "elect-prio",  "e2e", s_elect_prio, "powered up together, the higher prio is the anchor (rc12)" },
    { "elect-prio-late", "e2e", s_elect_prio_late, "the higher prio's Wi-Fi late: it takes the anchor back, keyed (rc12)" },
    { "prio-takeover", "e2e", s_prio_takeover, "a member above the anchor's prio takes over, on the fleet's key (rc12)" },
    { "prio-relay",  "e2e", s_prio_relay, "takeovers in turn: a taker holds the anchor it took, the third follows (rc12)" },
    { "keyless-join", "e2e", s_keyless_join, "a panel without the key waits for its keyed fleet's: no second key (rc13)" },
    { "keyless-anchor", "e2e", s_keyless_anchor, "'sync anchor' at once, without the key, a keyed fleet heard: no second key (rc13)" },
    { "key-settle",  "e2e", s_key_settle, "a member's first ticks with a new key elect no one (rc13)" },
    { "answer-twice", "e2e", s_answer_twice, "every fleet answer goes twice, one number, printed once; a lost copy loses nothing (0.75.0)" },
    { "prio-netdrop", "e2e", s_prio_netdrop, "a member mid-hold off the network makes no claim; back on, it takes over (rc12)" },
    { "prio-equal",  "e2e", s_prio_equal, "equal prios keep the anchor they have (rc12)" },
    { "prio-pin",    "e2e", s_prio_pin,   "a 'sync follow' pin holds against a higher prio (rc12)" },
    { "prio-keyless", "e2e", s_prio_keyless, "a member without the fleet key never takes over (rc12)" },
    { "router-off",  "e2e", s_router_off, "90 s off the network: no one elects; back on, the same anchor and key (rc8 test)" },
    { "sender",      "e2e", s_sender,     "the display task's packets leave from a sender task (rc7)" },
    { "dropped",     "e2e", s_dropped,    "a full fleet queue drops the line, says so, tells its sender (rc7)" },
    { "status",      "e2e", s_status,     "'status': a peer's whole version; the anchor names itself (rc7)" },
    { "xpk-swap",    "e2e", s_xpk_swap,   "an unsigned IDENT swaps a pinned name's exchange key (rc9)" },
    { "tofu-name",   "e2e", s_tofu_name,  "a new name is trusted on sight: keywrap, signed lines (rc9, B-3)" },
    { "claim-spoof", "e2e", s_claim_spoof, "a bare announce claims the anchor (rc9, B-4)" },
    { "clock-spoof", "e2e", s_clock_spoof, "a bare announce moves the fleet's clock; the anchor's verified one does (rc9)" },
    { "state-sealed", "e2e", s_state_sealed, "unsealed walk input, life edge, NYE, DJ refused once keyed (rc9)" },
    { "fw-auth",     "e2e", s_fw_auth,    "/fw: an approved panel's address or the token (rc9, B-16b)" },
    { "bridge",      "e2e", s_bridge,     "the watch's input sealed, its line signed, by its panel (rc9)" },
    { "keys",        "e2e", s_keys,       "approve, propagate, forget and rekey on a fleet that trusts nobody (rc9)" },
    { "flood",       "e2e", s_flood,      "60 IDENTs write no flash; 100 forged signatures checked at 10/s (rc9, B-7)" },
    { "long-names",  "e2e", s_long_names, "two 13-character names on one rc8 key (rc9, B-8)" },
    { "rekey",       "e2e", s_rekey,      "'secure rekey' on the anchor; refused on a member (rc9)" },
    { "hostile",     "asan", s_hostile,   "crafted type-15 at the door (#1, #10, #14, H1-H5)" },
    { "races",       "asan", s_races,     "forced interleavings of #4 and #9" },
    { "parser",      "asan", s_parser,    ".whm header/size validation, fuzz (#17)" },
};
extern int hv_unit_down[];

int scen_main(int argc, char **argv)
{
    int nsc = (int)(sizeof(k_scen) / sizeof(k_scen[0]));
    if (argc > 1 && !strcmp(argv[1], "list")) {
        for (int i = 0; i < nsc; i++) printf("  %-16s [%s] %s\n", k_scen[i].name, k_scen[i].group, k_scen[i].what);
        return 0;
    }
    int failed = 0, ran = 0;
    for (int i = 0; i < nsc; i++) {
        bool want = argc < 2;
        for (int a = 1; a < argc; a++)
            if (!strcmp(argv[a], k_scen[i].name) || !strcmp(argv[a], k_scen[i].group) ||
                !strcmp(argv[a], "all")) want = true;
        if (!want) continue;
        ran++;
        printf("=== %s: %s\n", k_scen[i].name, k_scen[i].what);
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            g_fail = 0;
            k_scen[i].fn();
            for (int u = 0; u < g_nunits; u++)    /* (rc3) the colour, every scenario */
                if (g_dith_bad[u] || (g_dith_ok[u] && HV_LVL))
                    CHECK(!g_dith_bad[u], "%s drew frames on %d grid lines, each in the colour it was set to (dither %s): %d not",
                          k_names[u], g_dith_ok[u] + g_dith_bad[u], g_dith_want[u] ? "on" : "off", g_dith_bad[u]);
            if (sim_unexpected()) printf("  note  %llu calls to unstubbed functions\n",
                                         (unsigned long long)sim_unexpected());
            fflush(stdout);
            _exit(g_fail ? 1 : 0);
        }
        int st;
        waitpid(p, &st, 0);
        bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (WIFSIGNALED(st)) printf("  FAIL  died with signal %d\n", WTERMSIG(st));
        else if (WIFEXITED(st) && WEXITSTATUS(st) > 1) printf("  FAIL  aborted (exit %d)\n", WEXITSTATUS(st));
        printf("%s %s\n", ok ? "PASS" : "FAIL", k_scen[i].name);
        if (!ok) failed++;
    }
    printf("scenarios: %d run, %d failed\n", ran, failed);
    return failed ? 1 : 0;
}

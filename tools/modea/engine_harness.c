/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * engine_harness.c - runs the REAL Mode A v4 follower engine (extracted
 * verbatim from main/mp3_player.c by extract_engine.py) on the host,
 * against:
 *   - an I2S DAC model with the shipped DMA geometry (6 descriptors x
 *     240 frames): writes block until whole descriptors free, a write
 *     after an underrun lands in the NEXT descriptor (so every board
 *     starts at a random 0-5 ms DMA phase), each DAC runs on its own
 *     crystal relative to TSF;
 *   - a simulated conductor (passthrough writer + the same phase EMA
 *     and 2 Hz beacon as eng_master_measure), beacons delivered 2 ms
 *     late;
 *   - an INDEPENDENT ground truth: the source sample each DAC is
 *     emitting right now, from the harness's own (outputs -> source)
 *     bookkeeping - never from the engine's counters.
 * It checks the two things the owner's bug report was about: the
 * follower stays in sync, and its on-screen error tells the truth.
 * Run: sh tools/modea/run_engine_harness.sh
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>

typedef int esp_err_t;
#define ESP_OK 0
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define MALLOC_CAP_SPIRAM 0
#define heap_caps_malloc(n, c) malloc(n)
#define MINIMP3_MAX_SAMPLES_PER_FRAME (1152 * 2)
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms) / 10u)     /* FREERTOS_HZ=100 */

static int s_hz = 44100;
static int64_t T;                     /* the shared TSF, us */

/* ---- console capture --------------------------------------------- */
static bool g_verbose;
static int g_catchups, g_steps_logged, g_locks;
static int hprintf(const char *fmt, ...)
{
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (strstr(b, "catching up")) g_catchups++;
    if (strstr(b, "[modeA] step:")) g_steps_logged++;
    if (strstr(b, "locked to")) g_locks++;
    if (g_verbose) fputs(b, stdout);
    return n;
}
static void whm_ltsf(const char *fmt, ...)        /* (rc12) */
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    hprintf("%s", b);
}

/* ---- DAC model --------------------------------------------------- */
#define DESC  240
#define DEPTH (6 * DESC)
typedef struct {
    double  r;              /* DAC rate / nominal, vs TSF */
    int64_t t0;             /* DMA free-running since (spk open) */
    int64_t O0;             /* DMA count at which our output #0 plays */
    int64_t W;              /* outputs written */
    bool    started;
} dac_t;
typedef struct { int64_t *w, *s; int n, cap; } curve_t;   /* out -> src */

static int64_t dac_consumed(const dac_t *d, int64_t t)
{
    return (int64_t)floor((double)(t - d->t0) * d->r * s_hz / 1e6);
}
static int64_t dac_time_of(const dac_t *d, int64_t c)
{
    return d->t0 + (int64_t)ceil((double)c * 1e6 / (d->r * s_hz));
}
static void dac_write(dac_t *d, int64_t *t, int64_t n)
{
    int64_t c = dac_consumed(d, *t);
    if (!d->started || c >= d->O0 + d->W) {   /* first write / underrun */
        d->O0 = (c / DESC + 1) * DESC - d->W;
        d->started = true;
    }
    int64_t need = d->O0 + d->W + n - DEPTH;
    if (need > 0) {
        int64_t k = (need + DESC - 1) / DESC;
        int64_t tk = dac_time_of(d, k * DESC);
        if (tk > *t) *t = tk;
    }
    d->W += n;
}
static void curve_add(curve_t *c, int64_t w, int64_t s)
{
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 4096;
        c->w = realloc(c->w, sizeof(int64_t) * c->cap);
        c->s = realloc(c->s, sizeof(int64_t) * c->cap);
    }
    c->w[c->n] = w; c->s[c->n] = s; c->n++;
}
/* the source sample this DAC is emitting at time t */
static double audible_src(const dac_t *d, const curve_t *c, int64_t t)
{
    double o = (double)(dac_consumed(d, t) - d->O0);
    if (c->n == 0) return 0;
    int lo = 0, hi = c->n - 1;
    if (o >= c->w[hi]) return (double)c->s[hi];
    while (lo < hi) {                     /* first point with w > o */
        int mid = (lo + hi) / 2;
        if (c->w[mid] > o) hi = mid; else lo = mid + 1;
    }
    double w0 = lo ? (double)c->w[lo - 1] : 0, s0 = lo ? (double)c->s[lo - 1] : 0;
    double w1 = (double)c->w[lo], s1 = (double)c->s[lo];
    if (o < w0) return s0;
    return w1 > w0 ? s0 + (o - w0) * (s1 - s0) / (w1 - w0) : s1;
}

/* ---- units --------------------------------------------------------- */
static dac_t F, M;
static curve_t FC, MC;

/* forward: the engine (extract) needs these */
static void master_advance(int64_t upto);
static esp_err_t whm_audio_spk_write(const void *data, size_t len)
{
    (void)data;
    dac_write(&F, &T, (int64_t)(len / 4));
    master_advance(T);
    return ESP_OK;
}
static uint32_t whm_audio_dma_frames(void) { return DESC; }
static void vTaskDelay(uint32_t ticks) { T += (int64_t)(ticks ? ticks : 1) * 10000; master_advance(T); }
static void esp_rom_delay_us(uint32_t us) { T += us; master_advance(T); }
static int64_t whm_wifi_tsf_now(void) { return T; }
static int64_t esp_timer_get_time(void) { return T; }
static esp_err_t whm_sync_mab_send(int64_t e, int64_t t, int32_t p) { (void)e; (void)t; (void)p; return ESP_OK; }
static esp_err_t whm_sync_play_send(uint8_t f, int64_t a, int64_t b, const char *n, const char *s, int k)
{ (void)f; (void)a; (void)b; (void)n; (void)s; (void)k; return ESP_OK; }

#define printf hprintf
#include "engine_extract.inc"

/* (0.76.0-rc6) MODE L's hooks in the engine: MODE L is not built here (the
   live harness tests it) - the engine's Mode A/B paths never reach them */
static void dk_wrote(int k) { (void)k; }
static void la_measure(void) {}
static void la_dry_check(void) {}
#undef printf

/* ---- the conductor (mirrors eng_master_measure) ------------------- */
static int64_t m_t, m_content, m_last_meas, m_last_bcn, m_stage;
static double m_ema;
static bool m_ema_ok;
static int64_t g_epoch, g_base;
#define BQ 64
static struct { int64_t at, tsf; int32_t ph; } bq[BQ];
static int bq_n;

static void master_advance(int64_t upto)
{
    for (;;) {                       /* mirrors the engine's conductor:
                                        decode 1152, stage, write WHOLE
                                        descriptors, measure at return */
        int64_t t = m_t < g_epoch ? g_epoch : m_t;
        int64_t st = m_stage + 1152;
        int64_t whole = st - st % DESC;
        dac_t tmp = M;
        int64_t tt = t;
        if (whole > 0) dac_write(&tmp, &tt, whole);
        if (tt > upto) break;
        M = tmp;
        m_t = tt;
        m_content += 1152;
        m_stage = st - whole;
        curve_add(&MC, M.W, m_content - m_stage);
        if (whole > 0 && tt >= g_epoch + 400000) {
            double ph = (double)((m_content - m_stage - g_base) * 1000000LL /
                                 s_hz - (tt - g_epoch));
            if (!m_ema_ok) { m_ema = ph; m_ema_ok = true; }
            else {
                double dt = (tt - m_last_meas) * 1e-6;
                if (dt > 1) dt = 1;
                if (dt > 0) m_ema += dt / (1.0 + dt) * (ph - m_ema);
            }
            m_last_meas = tt;
            if (tt - m_last_bcn >= 500000 && bq_n < BQ) {
                m_last_bcn = tt;
                bq[bq_n].at = tt + 2000;          /* 2 ms network */
                bq[bq_n].tsf = tt;
                bq[bq_n].ph = (int32_t)m_ema;
                bq_n++;
            }
        }
    }
    int k = 0;                                /* deliver due beacons */
    for (int i = 0; i < bq_n; i++) {
        if (bq[i].at <= upto) {
            s_bcn.epoch = g_epoch;
            s_bcn.tsf = bq[i].tsf;
            s_bcn.phase_us = bq[i].ph;
            s_bcn.rx_us = bq[i].at;
            s_bcn.n++;
        } else {
            bq[k++] = bq[i];
        }
    }
    bq_n = k;
}

/* ---- one scenario --------------------------------------------------- */
typedef struct {
    const char *name;
    double rf, rm;          /* follower / conductor DAC rate vs TSF */
    int64_t join_late_us;   /* follower opens + starts this late */
    int64_t start_us;       /* resume position */
    int64_t minutes;
} scen_t;

static int run(const scen_t *sc, unsigned seed)
{
    srand(seed);
    memset(&F, 0, sizeof(F)); memset(&M, 0, sizeof(M));
    FC.n = MC.n = 0;
    m_t = m_content = m_last_meas = m_last_bcn = m_stage = 0;
    m_ema = 0; m_ema_ok = false; bq_n = 0;
    g_catchups = g_steps_logged = g_locks = 0;

    int64_t t_open = 10000000;                    /* speakers open */
    g_epoch = t_open + 750000;                    /* the downbeat */
    F.r = sc->rf; M.r = sc->rm;
    M.t0 = t_open - (rand() % 5000);              /* random DMA phases */
    F.t0 = t_open + sc->join_late_us - (rand() % 5000);
    s_hz = 44100;
    g_base = sc->start_us * s_hz / 1000000LL;
    m_content = g_base;                            /* conductor pre-rolled */
    m_t = g_epoch;

    memset(&s_ma, 0, sizeof(s_ma));
    s_ma.active = true;
    strcpy(s_ma.master_name, "One");
    strcpy(s_ma.name, "track.mp3");
    s_ma.epoch = g_epoch;
    s_ma.start_us = sc->start_us;
    memset(&s_bcn, 0, sizeof(s_bcn));
    eng_reset(ENG_FOLLOW_A);
    T = t_open + sc->join_late_us;

    static int16_t frame[1152 * 2];
    int64_t fed = 0, end = g_epoch + sc->minutes * 60000000LL;
    int64_t next = g_epoch + 1000000;
    double maxoff = 0, maxlie = 0, sumsq = 0, maxppm = 0;
    int nsq = 0;
    while (T < end) {
        if (s_eng_mode != ENG_OFF && s_e.armed && s_e.drop > MA_FAST_SKIP) {
            s_e.content += 1152;                  /* mirrors pump() */
            s_e.drop -= 1152;
            fed += 1152;
            T += 60;                              /* header-only skip */
            master_advance(T);
            continue;
        }
        eng_write(frame, 1152);
        fed += 1152;
        curve_add(&FC, F.W, fed - s_stage_n);   /* staged = not yet at the DAC */
        if (T >= next) {
            next += 1000000;
            if (T > g_epoch + 60000000LL + sc->join_late_us) {   /* settled */
                double off = (audible_src(&F, &FC, T) -
                              audible_src(&M, &MC, T)) * 1e6 / s_hz;
                double lie = fabs((double)s_err_us - off);
                if (fabs(off) > maxoff) maxoff = fabs(off);
                if (lie > maxlie) maxlie = lie;
                if (fabs(s_rs_ppm) > maxppm) maxppm = fabs(s_rs_ppm);
                sumsq += off * off; nsq++;
            }
        }
    }
    double rms = nsq ? sqrt(sumsq / nsq) : 0;
    bool pass = nsq > 0 && maxoff < 1000.0 && maxlie < 1000.0 && g_locks == 1;
    if (sc->join_late_us > 200000) pass = pass && g_catchups >= 1;
    printf("%-34s off_max %7.1fus rms %6.1fus | readout-vs-truth max %6.1fus "
           "| ppm_max %4.0f integ %+5.0f | steps %u catchups %d | %s\n",
           sc->name, maxoff, rms, maxlie, maxppm, (double)s_e.integ,
           (unsigned)s_e.steps, g_catchups, pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    g_verbose = argc > 1 && !strcmp(argv[1], "-v");
    s_ma_diag = false;
    const scen_t S[] = {
        { "on-time, follower +50ppm",       1 + 50e-6, 1.0,       0,        0, 20 },
        { "on-time, follower -50ppm",       1 - 50e-6, 1.0,       0,        0, 20 },
        { "on-time, both off (+30/-30)",    1 + 30e-6, 1 - 30e-6, 0,        0, 20 },
        { "late join 3 s, +40ppm",          1 + 40e-6, 1.0,       3000000,  0, 10 },
        { "late join 45 s (reboot), -20ppm",1 - 20e-6, 1.0,       45000000, 0, 10 },
        { "resume at 1:30, +25ppm",         1 + 25e-6, 1.0,       0, 90000000, 10 },
    };
    int fails = 0;
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++)
        for (unsigned seed = 1; seed <= 3; seed++)
            fails += run(&S[i], seed * 7919u + i);
    printf(fails ? "HARNESS: %d FAILURE(S)\n" : "HARNESS: ALL PASS\n", fails);
    return fails ? 1 : 0;
}

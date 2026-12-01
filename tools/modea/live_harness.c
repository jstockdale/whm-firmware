/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * live_harness.c - the live lane's SOUND on one panel (0.76.0-rc4): the
 * REAL MODE L receiver and pump and the REAL ENGINE v4 (extracted verbatim
 * from main/mp3_player.c by extract_live.py) against
 *   - (rc6) IDF 5.5's I2S TX driver as it is (i2s_common.c): a ring of 6
 *     buffers of 240 frames the DMA plays without end from the channel's
 *     enable; a queue of the free ones (5 deep) that the end-of-descriptor
 *     interrupt fills - when it is full it drops the oldest, the buffer
 *     the DMA is starting, unwritten (a DRY descriptor: auto_clear has
 *     zeroed it) - and that each whole-descriptor write takes from, waiting
 *     when it is empty; the queue is not cleared at an enable. The DAC on
 *     its own crystal against TSF; every sample it plays logged; the
 *     interrupt's counts and instants (whm_audio_dac_clock);
 *   - (rc6) the pump's place on a busy panel: it wakes late after a write
 *     waits (the display task and the senders above it), and is sometimes
 *     kept from the DAC long enough for the ring to run dry;
 *   - a sender whose sample clock runs off TSF by page_ppm, bundles of five
 *     20 ms packets, each bundle's due stamped (as the ingest does) on the
 *     lane's line with marker noise, delivered late by a random network
 *     delay, some lost; optionally the line jumping (a re-anchor);
 *   - a stand-in decoder that writes, into every sample it outputs, the
 *     sender's index of the input sample it carries - with libopus's own
 *     delay, the pre-skip (tools/audio/opus_test.c holds the real decoder
 *     to ffmpeg's: the pre-skip is exactly what it delays by) - and
 *     continues the count through a concealed packet, as the real
 *     concealment continues the sound.
 * THE GROUND TRUTH is read off the DAC model, never from the engine: the
 * index written into the sample the DAC emits at time t, against the index
 * the sender's line says is due at t. Positive: early.
 * Run: sh tools/modea/run_live_harness.sh [-v]
 */
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define MALLOC_CAP_SPIRAM 0
#define heap_caps_malloc(n, c) malloc(n)
#define MINIMP3_MAX_SAMPLES_PER_FRAME (1152 * 2)
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms) / 10u)     /* FREERTOS_HZ=100 */
#define EXT_RAM_BSS_ATTR
#define portMAX_DELAY 0xffffffffu
#define pdPASS 1
#define pdTRUE 1
typedef void *SemaphoreHandle_t;
static SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
static int xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) { (void)m; (void)t; return pdTRUE; }
static int xSemaphoreGive(SemaphoreHandle_t m) { (void)m; return pdTRUE; }
typedef void (*TaskFunction_t)(void *);
static TaskFunction_t g_task;          /* the pump, when the receiver starts it */
static int xTaskCreateWithCaps(TaskFunction_t f, const char *n, uint32_t st, void *a,
                               int pr, void *h, uint32_t caps)
{ (void)n; (void)st; (void)a; (void)pr; (void)h; (void)caps; g_task = f; return pdPASS; }
#define tskNO_AFFINITY 0x7FFFFFFF
static int xTaskCreatePinnedToCoreWithCaps(TaskFunction_t f, const char *n, uint32_t st,
                                           void *a, int pr, void *h, int core, uint32_t caps)
{ (void)core; return xTaskCreateWithCaps(f, n, st, a, pr, h, caps); }
static void vTaskDeleteWithCaps(void *t) { (void)t; }
static esp_err_t whm_settings_get_u32(const char *k, uint32_t *v) { (void)k; (void)v; return ESP_FAIL; }
static esp_err_t whm_settings_set_u32(const char *k, uint32_t v) { (void)k; (void)v; return ESP_OK; }
static size_t strlcpy_(char *d, const char *s, size_t n)
{ size_t l = strlen(s); if (n) { size_t k = l < n - 1 ? l : n - 1; memcpy(d, s, k); d[k] = 0; } return l; }
#define strlcpy strlcpy_
typedef enum { WHM_MP3_STOPPED, WHM_MP3_PLAYING, WHM_MP3_PAUSED } whm_mp3_state_t;
static volatile whm_mp3_state_t s_state = WHM_MP3_STOPPED;
static uint8_t s_vol = 70;
static struct { volatile bool on, pump_live; } s_bf;   /* Mode B: idle here */
static struct { volatile bool on; } s_dj;
#include "whm_live_audio.h"

static int s_hz = 48000;
static int64_t T;                     /* the shared TSF, us */
#define UPTIME_OFF 123456789LL        /* uptime is not TSF: never mixed */

/* ---- console capture --------------------------------------------- */
static bool g_verbose;
static int g_steps_logged, g_rearm_logged;
static int hprintf(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (strstr(b, "] step:")) g_steps_logged++;
    if (strstr(b, "re-arming")) g_rearm_logged++;
    if (g_verbose) fputs(b, stdout);
    return n;
}
static void whm_ltsf(const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    hprintf("%s", b);
}
#define ESP_LOGE(tag, ...) hprintf(__VA_ARGS__)
static const char *TAG = "live_harness";

/* ---- DAC model: IDF 5.5's I2S TX driver (see the head note) --------- */
#define DESC  240
#define NBUF  6
#define DEPTH (NBUF * DESC)
typedef struct {
    double  r;              /* DAC rate / nominal, vs TSF */
    int64_t t0;             /* the DMA's start: the channel's enable */
    int64_t e;              /* descriptors finished since t0 */
    int64_t buf[NBUF];      /* the written descriptor a buffer holds; -1 zero */
    int     q[NBUF], qh, qn;/* the free queue, FIFO, NBUF-1 deep */
    int64_t *played;        /* descriptor k since t0: the written one, -1 */
    int64_t pcap;
    int64_t W;              /* descriptors written since the open */
    bool    open;
    int16_t *log;           /* every frame written, stereo */
    int64_t cap;
    uint32_t eof, dry;      /* the interrupt's counts: never reset */
    int64_t eof_us;         /* esp_timer at the newest end */
} dac_t;
static dac_t D;
static double g_dac_ppm;
static int64_t dac_T(const dac_t *d, int64_t k)       /* descriptor k starts */
{
    return d->t0 + (int64_t)ceil((double)k * DESC * 1e6 / (d->r * s_hz));
}
static void dac_snap(dac_t *d, int64_t k)
{
    if (k >= d->pcap) {
        d->pcap = (k + 1) * 2;
        d->played = realloc(d->played, (size_t)d->pcap * sizeof(int64_t));
    }
    d->played[k] = d->buf[k % NBUF];
}
/* every end of a descriptor up to t, as the driver's interrupt runs it */
static void dac_advance(dac_t *d, int64_t t)
{
    if (!d->open) return;
    while (dac_T(d, d->e + 1) <= t) {
        int b = (int)(d->e % NBUF);           /* finished */
        int64_t te = dac_T(d, d->e + 1);
        d->e++;
        if (d->qn == NBUF - 1) {              /* full: the oldest dropped -
                                                 the buffer starting now */
            d->qh = (d->qh + 1) % NBUF;
            d->qn--;
            d->dry++;
        }
        d->buf[b] = -1;                       /* auto_clear */
        d->q[(d->qh + d->qn) % NBUF] = b;
        d->qn++;
        d->eof++;
        d->eof_us = te + UPTIME_OFF;
        dac_snap(d, d->e);                    /* descriptor e starts */
    }
}
static void net_advance(int64_t upto);
/* (rc6) the pump's place: how late it wakes after a write waited */
static double g_wake_p, g_wake_ms;    /* this often, up to this late */
static double urand(void);
static int64_t wake_lat(void)
{
    if (g_wake_p > 0 && urand() < g_wake_p) return (int64_t)(urand() * g_wake_ms * 1000);
    return (int64_t)(urand() * 40);           /* an idle core: tens of us */
}
static void dac_write(dac_t *d, int64_t *t, const int16_t *pcm, int64_t n)
{
    if (n % DESC) { fprintf(stderr, "dac_write: %lld frames is not whole\n", (long long)n); exit(3); }
    for (int64_t k = 0; k < n / DESC; k++) {
        dac_advance(d, *t);
        if (!d->qn) {                         /* waits for the next end */
            *t = dac_T(d, d->e + 1);
            net_advance(*t);
            dac_advance(d, *t);
            *t += wake_lat();                 /* ...and wakes late, maybe */
            net_advance(*t);
            dac_advance(d, *t);
        }
        int b = d->q[d->qh];
        d->qh = (d->qh + 1) % NBUF;
        d->qn--;
        if (d->W + 1 > d->cap) {
            d->cap = (d->W + 1) * 2;
            d->log = realloc(d->log, (size_t)d->cap * DESC * 4);
        }
        memcpy(d->log + 2 * d->W * DESC, pcm + 2 * k * DESC, DESC * 4);
        d->buf[b] = d->W++;
    }
}
/* the frame the DAC emits at t: 1 and its value, 0 if none (silence) */
static int64_t dac_frame(const dac_t *d, int64_t t)
{
    if (!d->open || t < d->t0) return -1;
    double c = (double)(t - d->t0) * d->r * s_hz / 1e6;
    int64_t k = (int64_t)floor(c / DESC);
    if (k > d->e) return -1;                  /* not reached yet */
    int64_t w = d->played[k];
    if (w < 0) return -1;
    return w * DESC + ((int64_t)floor(c) - k * DESC);
}
static int dac_at(dac_t *d, int64_t t, int16_t *L, int16_t *R)
{
    dac_advance(d, t);
    int64_t o = dac_frame(d, t);
    if (o < 0) return 0;
    *L = d->log[2 * o];
    *R = d->log[2 * o + 1];
    return 1;
}
#define TAGM 30000
static double untag(int16_t L, int16_t R) { return (double)(R - 1) * TAGM + (L - 1); }
/* a sample whose neighbours carry the indices on either side of it: not
   one the resampler interpolated across the tag's wrap (its L runs 29999
   -> 0 there, and the sample between is neither) */
static int dac_clean(dac_t *d, int64_t t)
{
    int64_t o = dac_frame(d, t);
    if (o < 1 || o + 1 >= d->W * DESC) return 0;
    double a = untag(d->log[2 * o - 2], d->log[2 * o - 1]);
    double b = untag(d->log[2 * o], d->log[2 * o + 1]);
    double c = untag(d->log[2 * o + 2], d->log[2 * o + 3]);
    return fabs(b - a - 1) < 2 && fabs(c - b - 1) < 2;
}

/* ---- the platform the extract calls ------------------------------- */
static esp_err_t whm_audio_spk_open(uint32_t rate, uint8_t ch, uint8_t vol)
{
    (void)ch; (void)vol;
    if (D.open || rate != 48000) return ESP_FAIL;
    D.open = true;
    D.W = 0;
    D.e = 0;
    D.r = 1 + g_dac_ppm * 1e-6;
    D.t0 = T + (rand() % 300);                /* the enable */
    for (int i = 0; i < NBUF; i++) D.buf[i] = -1;
    /* the queue as the last close left it: not cleared at an enable */
    D.qn = rand() % NBUF;
    D.qh = rand() % NBUF;
    for (int i = 0; i < D.qn; i++) D.q[(D.qh + i) % NBUF] = (D.qh + i) % NBUF;
    dac_snap(&D, 0);
    return ESP_OK;
}
static esp_err_t whm_audio_spk_write(const void *data, size_t len)
{
    if (!D.open) return ESP_FAIL;
    dac_write(&D, &T, data, (int64_t)(len / 4));
    net_advance(T);
    return ESP_OK;
}
static void whm_audio_spk_close(void) { dac_advance(&D, T); D.open = false; }
static bool whm_audio_spk_busy(void) { return D.open; }
static uint32_t whm_audio_dma_frames(void) { return DESC; }
static uint32_t whm_audio_ring_frames(void) { return DEPTH; }
static uint32_t whm_audio_ring_descs(void) { return NBUF; }
static void whm_audio_dac_clock(whm_dac_clock_t *c)
{
    dac_advance(&D, T);
    c->eof = D.eof;
    c->dry = D.dry;
    c->eof_us = D.eof_us;
}
static void vTaskDelay(uint32_t ticks) { T += (int64_t)(ticks ? ticks : 1) * 10000; net_advance(T); }
static void esp_rom_delay_us(uint32_t us) { T += us; net_advance(T); }
static int64_t whm_wifi_tsf_now(void) { return T; }
static int64_t esp_timer_get_time(void) { return T + UPTIME_OFF; }
static esp_err_t whm_sync_mab_send(int64_t e, int64_t t, int32_t p) { (void)e; (void)t; (void)p; return ESP_OK; }
static esp_err_t whm_sync_play_send(uint8_t f, int64_t a, int64_t b, const char *n, const char *s, int k)
{ (void)f; (void)a; (void)b; (void)n; (void)s; (void)k; return ESP_OK; }
#define WHM_LV_E_MUTED (-6)           /* whm_media.h's (checked below) */
#define WHM_LIVE_AHEAD_MS 1500        /* (rc9) whm_media.h's (checked below) */
static int g_gate;
static int whm_media_live_audio_gate(const char *from) { (void)from; return g_gate; }

/* ---- the stand-in decoder: it writes each input sample's index ------ */
typedef struct OpusDecoder OpusDecoder;
#define OPUS_OK 0
#define OPUS_RESET_STATE 4028
static int64_t g_dec_next = -1;            /* the next input index it outputs */
static int g_skip = 312;
static int g_plc;
static OpusDecoder *opus_decoder_create(int fs, int ch, int *e) { (void)fs; (void)ch; *e = 0; return (OpusDecoder *)&g_dec_next; }
static int opus_decoder_ctl(OpusDecoder *d, int req, ...) { (void)d; if (req == OPUS_RESET_STATE) g_dec_next = -1; return OPUS_OK; }
static void tag(int16_t *o, int64_t v)     /* v >= 0 */
{
    o[0] = (int16_t)(v % TAGM + 1);        /* never 0: 0,0 is silence */
    o[1] = (int16_t)(v / TAGM + 1);
}
/* (rc6) the pump's time: a decode, and now and then kept from the core
   (the display's decode and the senders above it on a busy panel) */
static double g_starve_per_s, g_starve_lo_ms, g_starve_hi_ms;
static long g_starved;
static int opus_decode(OpusDecoder *d, const unsigned char *data, int len, int16_t *pcm,
                       int fs, int fec)
{
    (void)d; (void)fec;
    if (fs < 960) return -1;
    if (g_starve_per_s > 0 && urand() < g_starve_per_s * 0.02) {
        T += (int64_t)((g_starve_lo_ms + urand() * (g_starve_hi_ms - g_starve_lo_ms)) * 1000);
        g_starved++;
    }
    T += 2500 + (int64_t)(urand() * 1500);    /* a decode: 2.5-4 ms */
    net_advance(T);
    if (data) {
        if (len != 9) return -4;
        int64_t idx;
        memcpy(&idx, data + 1, 8);
        g_dec_next = idx - g_skip;         /* the decoder's delay: the pre-skip */
    } else {
        g_plc++;
        if (g_dec_next < 0) { memset(pcm, 0, 960 * 4); return 960; }
    }
    for (int k = 0; k < 960; k++) tag(pcm + 2 * k, g_dec_next + k);
    g_dec_next += 960;
    return 960;
}

static void eng_write(const int16_t *out, int frames);
static int eng_emit(const int16_t *pcm, int n);

#define printf hprintf
/* (0.76.0-rc8) the firmware decodes one channel (LA_DEC_CH 1) and widens
   it to two (la_widen); this harness's decoder stub marks each sample
   across two channels, so it decodes in "stereo" - la_widen is checked on
   its own in main() */
#define LA_DEC_CH 2
#include "live_extract.inc"
#undef printf

/* ---- the sender and the network ---------------------------------- */
typedef struct {
    const char *name;
    double dac_ppm;          /* this panel's DAC vs TSF */
    double page_ppm;         /* the sender's sample clock vs TSF */
    int64_t lead_us;         /* due - capture: the lane's lead for sound */
    int64_t jit_us;          /* the marker's noise (+- uniform) */
    int64_t net_lo, net_hi;  /* a bundle's delivery delay after it goes */
    double loss;             /* a bundle lost */
    int jump_s;              /* the line moves (a re-anchor) at this second */
    int64_t jump_us;         /*   by this much */
    int stop_s;              /* the sender stops at this second (0: never) */
    int secs;
    double max_us;           /* the verdict: |error| at most this, settled */
    int replay;              /* after the stop, a LAN host replays 30 of the
                                cast's datagrams, one each 100 ms */
    /* (rc6) the pump's place, and the further verdicts */
    double wake_p, wake_ms;  /* after this share of the writes that wait it
                                wakes up to this late */
    double starve_per_s, starve_lo_ms, starve_hi_ms;   /* kept from the core */
    double bias_us;          /* |the mean error| at most this (0: unchecked) */
    double p95_us;           /* 95% of the samples within this (0: unchecked) */
} scen_t;

typedef struct { int64_t at, idx, due; } bun_t;
static long g_pk_in;         /* packets handed to whm_la_rx */
static long g_pk_lost;       /* packets the network lost */
static bun_t *g_b;
static int g_nb, g_bi;
static const scen_t *g_sc;
static int64_t g_tc0;                    /* the sender's sample 0, TSF */
static double g_per;                     /* us a sample of the sender */
#define IDX0 (48000LL * 600)             /* the stream's index at its start */
#define PER_BUNDLE 5
static uint8_t g_body[PER_BUNDLE * 11];

/* the line the sound is due on, without the noise: input index due at t */
static double due_index(int64_t t)
{
    int64_t j = (g_sc->jump_s && t >= g_tc0 + g_sc->lead_us + g_sc->jump_s * 1000000LL)
                ? g_sc->jump_us : 0;
    return IDX0 + (double)(t - g_tc0 - g_sc->lead_us - j) / g_per;
}

/* truth sampling: every 10 ms of TSF */
static int64_t g_next_meas, g_settle_until;
static double g_max, g_sq, g_sum;
static float *g_abs;                     /* every |error|, for the percentiles */
static long g_abs_cap;
static long g_n, g_silent;
static void measure(int64_t t)
{
    int16_t L, R;
    if (t < g_settle_until || !dac_at(&D, t, &L, &R)) return;
    if (g_sc->jump_s) {                    /* the jump's own 2 s: re-arming */
        int64_t tj = g_tc0 + g_sc->lead_us + g_sc->jump_s * 1000000LL;
        if (t >= tj - 200000 && t < tj + 2000000) return;
    }
    if (L == 0 && R == 0) { g_silent++; return; }
    if (!dac_clean(&D, t)) return;         /* across the tag's wrap */
    double v = untag(L, R);
    double e = (v - due_index(t)) * g_per;  /* + early */
    if (getenv("LH_DEBUG") && fabs(e) > 20000 && g_n < 100000) {
        static int shown;
        if (shown++ < 6) {
            int64_t o = dac_frame(&D, t);
            fprintf(stderr, "  big: %s t=%.3f s v=%.0f due=%.0f e=%.1f ms W=%lld o=%lld:",
                    g_sc->name, (t - g_tc0) / 1e6, v, due_index(t), e / 1000, (long long)D.W,
                    (long long)o);
            for (int64_t k = o - 3; k <= o + 3; k++)
                if (k >= 0 && k < D.W * DESC)
                    fprintf(stderr, " %d", (D.log[2 * k + 1] - 1) * TAGM + D.log[2 * k] - 1);
            fprintf(stderr, "\n");
        }
    }
    if (getenv("LH_TRACE") && g_n % 50 == 0)
        fprintf(stderr, "  trace %s t=%.2f e=%+.0fus ppm=%+.0f ema=%+.0f steps=%u\n", g_sc->name,
                (t - g_tc0) / 1e6, e, (double)s_rs_ppm, (double)s_e.ema_us, (unsigned)s_e.steps);
    if (fabs(e) > g_max) g_max = fabs(e);
    g_sq += e * e;
    g_sum += e;
    if (g_n >= g_abs_cap) {
        g_abs_cap = (g_n + 1) * 2;
        g_abs = realloc(g_abs, (size_t)g_abs_cap * sizeof(float));
    }
    g_abs[g_n] = (float)fabs(e);
    g_n++;
}

static void net_advance(int64_t upto)
{
    while (g_next_meas <= upto) { measure(g_next_meas); g_next_meas += 10000; }
    while (g_bi < g_nb && g_b[g_bi].at <= upto) {
        bun_t *b = &g_b[g_bi++];
        int off = 0;
        for (int k = 0; k < PER_BUNDLE; k++) {
            g_body[off] = 9; g_body[off + 1] = 0;
            g_body[off + 2] = 0xFC;
            int64_t pi = b->idx + (int64_t)k * 960;
            memcpy(g_body + off + 3, &pi, 8);
            off += 11;
        }
        int64_t keep = T;
        T = b->at;                             /* it lands at its time */
        if (T < keep) T = keep;
        whm_la_rx("One", 0x5EED, b->idx, b->due, (uint16_t)g_skip, g_body, off, PER_BUNDLE);
        g_pk_in += PER_BUNDLE;
        T = keep;
    }
}

static double urand(void) { return rand() / (RAND_MAX + 1.0); }
static int cmpf(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

static int run(const scen_t *sc, unsigned seed)
{
    srand(seed);
    g_sc = sc;
    g_dac_ppm = sc->dac_ppm;
    free(D.played);
    free(D.log);
    memset(&D, 0, sizeof(D));
    const uint32_t dry0 = 0;
    memset(&s_la, 0, sizeof(s_la));
    whm_la_init();
    g_task = NULL;
    g_plc = 0;
    g_pk_in = 0;
    g_pk_lost = 0;
    g_dec_next = -1;
    g_steps_logged = g_rearm_logged = 0;
    g_max = g_sq = g_sum = 0;
    g_n = g_silent = 0;
    g_wake_p = sc->wake_p;
    g_wake_ms = sc->wake_ms;
    g_starve_per_s = sc->starve_per_s;
    g_starve_lo_ms = sc->starve_lo_ms;
    g_starve_hi_ms = sc->starve_hi_ms;
    g_starved = 0;
    T = 10000000;
    g_tc0 = T + 200000;                        /* the sender starts */
    g_per = 1e6 / 48000.0 * (1 + sc->page_ppm * 1e-6);
    int stop = sc->stop_s ? sc->stop_s : sc->secs;
    g_nb = (int)(stop * 48000LL / (PER_BUNDLE * 960));
    g_b = realloc(g_b, sizeof(bun_t) * (size_t)g_nb);
    int nb = 0;
    for (int k = 0; k < g_nb; k++) {
        int64_t idx = IDX0 + (int64_t)k * PER_BUNDLE * 960;
        int64_t cap0 = g_tc0 + (int64_t)((idx - IDX0) * g_per);
        int64_t sent = g_tc0 + (int64_t)((idx - IDX0 + PER_BUNDLE * 960) * g_per) + 20000;
        int64_t j = (sc->jump_s && cap0 + sc->lead_us >= g_tc0 + sc->lead_us +
                     sc->jump_s * 1000000LL) ? sc->jump_us : 0;
        int64_t due = cap0 + sc->lead_us + j +
                      (int64_t)((urand() * 2 - 1) * (double)sc->jit_us);
        if (urand() < sc->loss) { g_pk_lost += PER_BUNDLE; continue; }
        g_b[nb].idx = idx;
        g_b[nb].due = due;
        g_b[nb].at = sent + sc->net_lo + (int64_t)(urand() * (double)(sc->net_hi - sc->net_lo));
        nb++;
    }
    int nrep = 0;
    if (sc->replay && nb > 80) {               /* seconds 5-8 again, after the stop */
        g_b = realloc(g_b, sizeof(bun_t) * (size_t)(nb + 30));
        int64_t t_stop = g_tc0 + (int64_t)stop * 1000000LL;
        for (int r = 0; r < 30; r++) {
            g_b[nb + r] = g_b[50 + r];
            g_b[nb + r].at = t_stop + 300000 + (int64_t)r * 100000;
        }
        nb += 30;
        nrep = 30 * PER_BUNDLE;
    }
    g_nb = nb;
    for (int i = 1; i < g_nb; i++)             /* by arrival (the network reorders) */
        for (int k = i; k > 0 && g_b[k].at < g_b[k - 1].at; k--) {
            bun_t x = g_b[k]; g_b[k] = g_b[k - 1]; g_b[k - 1] = x;
        }
    g_bi = 0;
    g_next_meas = T;
    g_settle_until = g_tc0 + sc->lead_us + (getenv("LH_TRACE") ? 0 : 3000000);
    int64_t end = g_tc0 + (int64_t)sc->secs * 1000000LL + 2000000;
    int starts = 0;
    while (T < end) {
        net_advance(T);
        if (g_task) {
            TaskFunction_t f = g_task;
            g_task = NULL;
            starts++;
            f(NULL);                           /* returns when the stream ends */
        } else {
            T += 1000;
        }
    }
    double rms = g_n ? sqrt(g_sq / g_n) : 0;
    double bias = g_n ? g_sum / g_n : 0;
    double p95 = 0;
    if (g_n) {
        qsort(g_abs, (size_t)g_n, sizeof(float), cmpf);
        p95 = g_abs[(long)(0.95 * (g_n - 1))];
    }
    whm_la_stats_t st;
    whm_la_stats(&st);
    bool ended = !s_la.on && !s_la.pump_live && !D.open;
    /* every packet handed in is stored, late or a duplicate - once; and
       every one lost or late is concealed - once (a replay after the end
       is late, and nothing plays then); the stream's end is not */
    bool books = st.pkts_rx + st.pkts_late + st.pkts_dup == (uint32_t)g_pk_in &&
                 st.pkts_plc == (uint32_t)g_pk_lost + st.pkts_late - (uint32_t)nrep;
    /* a replay is counted late, starts nothing, keeps nothing alive */
    bool rep_ok = !sc->replay || (starts == 1 && st.pkts_late >= (uint32_t)nrep);
    bool pass = g_n > 100 && g_max <= sc->max_us && ended && books && rep_ok &&
                (sc->jump_s ? st.rearms >= 1 : st.rearms == 0) &&
                (!sc->bias_us || fabs(bias) <= sc->bias_us) &&
                (!sc->p95_us || p95 <= sc->p95_us);
    printf("%-44s |err| max %6.0fus rms %5.0fus p95 %5.0fus mean %+5.0fus (%ld pts) | "
           "ppm %+4.0f steps %u rearms %u plc %u late %u dry %u starved %ld starts %d | "
           "its own worst %4dus %s%s%s| %s\n", sc->name, g_max, rms, p95, bias, g_n,
           (double)s_rs_ppm, (unsigned)s_e.steps, (unsigned)st.rearms, (unsigned)st.pkts_plc,
           (unsigned)st.pkts_late, (unsigned)(D.dry - dry0), g_starved, starts,
           (int)st.err_worst_us, ended ? "" : "NOT ENDED ",
           books ? "" : "THE PACKETS DO NOT ADD UP ",
           rep_ok ? "" : "THE REPLAY WAS TAKEN ", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    g_verbose = argc > 1 && !strcmp(argv[1], "-v");
    s_ma_diag = g_verbose;
    const scen_t S[] = {
        /* name                                    dac   page  lead    jit   net lo/hi    loss jump        stop secs max */
        { "clean: crystals exact",                  0,    0,  300000,     0, 2000,  8000, 0,    0, 0,      0, 30, 100 },
        { "DAC +50 ppm, sender +80 ppm",           50,   80,  300000,  1500, 2000, 30000, 0,    0, 0,      0, 60, 1000 },
        { "DAC -50 ppm, sender -100 ppm",         -50, -100,  300000,  1500, 2000, 30000, 0,    0, 0,      0, 60, 1000 },
        { "marker noise +-4 ms, net 2-120 ms",     30,  -40,  300000,  4000, 2000,120000, 0,    0, 0,      0, 60, 3000 },
        { "2% of the bundles lost (concealed)",    20,   20,  300000,  1500, 2000, 30000, 0.02, 0, 0,      0, 60, 800 },
        { "the line jumps +200 ms at 20 s",        25,  -25,  300000,  1500, 2000, 30000, 0,   20, 200000, 0, 40, 1500 },
        { "the line -150 ms at 20 s (lead to ~30 ms)",-25,   25,  300000,  1500, 2000, 30000, 0,   20,-150000, 0, 40, 1500 },
        { "short lead (200 ms), net to 60 ms",     40,   60,  200000,  1500, 2000, 60000, 0,    0, 0,      0, 40, 1200 },
        { "the cast stops at 15 s: the pump ends",  0,    0,  300000,  1500, 2000, 30000, 0,    0, 0,     15, 20, 600 },
        { "...then 3 s of its datagrams replayed",  0,    0,  300000,  1500, 2000, 30000, 0,    0, 0,     15, 20, 600, 1 },
        /* (rc6) the pump's place on a busy panel: name, crystals, lead, noise, net, ...
           replay, wake share/ms, starve per s/lo/hi ms, bias, p95 */
        /* exact crystals and a clean line: the servo's own tracking (+-100-
           200 us at 100+ ppm, or chasing a noisy line, above) out of the
           mean - what is left is the wake's bias */
        { "busy: woke <=12 ms late after 15% of writes",  0,   0, 300000,    0, 2000, 30000, 0, 0, 0, 0, 60, 1000, 0,
          0.15, 12, 0, 0, 0, 50, 200 },
        { "busy: woke <=4 ms late after 5% of writes",    0,   0, 300000,    0, 2000, 30000, 0, 0, 0, 0, 60, 1000, 0,
          0.05, 4, 0, 0, 0, 50, 200 },
        { "busy, crystals off 30/40 ppm, a noisy line",  30, -40, 300000, 1500, 2000, 30000, 0, 0, 0, 0, 60, 1000, 0,
          0.15, 12, 0, 0, 0, 0, 700 },
        { "kept 30-45 ms from the DAC, 1 in 2 s: dry",   20, -20, 300000, 1500, 2000, 30000, 0, 0, 0, 0, 60, 12000, 0,
          0, 0, 0.5, 30, 45, 300, 1000 },
        { "both: woke late and kept from the DAC",     -30,  50, 300000, 1500, 2000, 30000, 0, 0, 0, 0, 60, 12000, 0,
          0.15, 12, 0.5, 30, 45, 300, 1000 },
    };
    int fails = 0;
    {   /* (rc8) la_widen: n samples of one channel -> n frames of two, in
           place, every sample to both slots, none lost or moved */
        static int16_t b[960 * 2];
        for (int k = 0; k < 960; k++) b[k] = (int16_t)(k * 37 - 17000);
        la_widen(b, 960);
        int bad = 0;
        for (int k = 0; k < 960; k++)
            bad += b[2 * k] != (int16_t)(k * 37 - 17000) || b[2 * k + 1] != b[2 * k];
        printf("la_widen: 960 samples to both channels | %s (%d wrong)\n", bad ? "FAIL" : "PASS", bad);
        fails += bad != 0;
    }
    const char *only = getenv("LH_ONLY");       /* one scenario, by its name */
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        if (only && !strstr(S[i].name, only)) continue;
        for (unsigned seed = 1; seed <= 3; seed++)
            fails += run(&S[i], seed * 7919u + i);
    }
    printf(fails ? "LIVE SOUND HARNESS: %d FAILURE(S)\n" : "LIVE SOUND HARNESS: ALL PASS\n", fails);
    return fails ? 1 : 0;
}

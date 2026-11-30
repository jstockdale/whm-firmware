/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * live_harness.c - the live lane's SOUND on one panel (0.76.0-rc4): the
 * REAL MODE L receiver and pump and the REAL ENGINE v4 (extracted verbatim
 * from main/mp3_player.c by extract_live.py) against
 *   - the I2S DAC model of engine_harness.c (6 descriptors x 240 frames,
 *     whole-descriptor writes that block, a write after an underrun lands
 *     in the NEXT descriptor - a random DMA phase per open), the DAC on its
 *     own crystal against TSF, and a log of every sample it is handed;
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
static void vTaskDeleteWithCaps(void *t) { (void)t; }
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

/* ---- DAC model (engine_harness.c's), with a log of what it is handed */
#define DESC  240
#define DEPTH (6 * DESC)
typedef struct {
    double  r;              /* DAC rate / nominal, vs TSF */
    int64_t t0;             /* DMA free-running since (spk open) */
    int64_t O0;             /* DMA count at which our output #0 plays */
    int64_t W;              /* outputs written */
    bool    started, open;
    int16_t *log;           /* every output, stereo */
    int64_t cap;
} dac_t;
static dac_t D;
static double g_dac_ppm;
static int64_t dac_consumed(const dac_t *d, int64_t t)
{
    return (int64_t)floor((double)(t - d->t0) * d->r * s_hz / 1e6);
}
static int64_t dac_time_of(const dac_t *d, int64_t c)
{
    return d->t0 + (int64_t)ceil((double)c * 1e6 / (d->r * s_hz));
}
static void net_advance(int64_t upto);
static void dac_write(dac_t *d, int64_t *t, const int16_t *pcm, int64_t n)
{
    int64_t c = dac_consumed(d, *t);
    if (!d->started || c >= d->O0 + d->W) {   /* first write / underrun */
        int64_t o = (c / DESC + 1) * DESC - d->W;
        if (d->started) {                     /* the gap plays silence */
            int64_t gap = o + d->W - (d->O0 + d->W);
            (void)gap;
        }
        d->O0 = o;
        d->started = true;
    }
    int64_t need = d->O0 + d->W + n - DEPTH;
    if (need > 0) {
        int64_t k = (need + DESC - 1) / DESC;
        int64_t tk = dac_time_of(d, k * DESC);
        if (tk > *t) { net_advance(tk); *t = tk; }
    }
    if (d->W + n > d->cap) {
        d->cap = (d->W + n) * 2;
        d->log = realloc(d->log, (size_t)d->cap * 4);
    }
    memcpy(d->log + 2 * d->W, pcm, (size_t)n * 4);
    d->W += n;
}
/* the sample the DAC emits at t: 1 and *v, 0 if none (silence, or out) */
static int dac_at(const dac_t *d, int64_t t, int16_t *L, int16_t *R)
{
    if (!d->open || !d->started) return 0;
    int64_t o = dac_consumed(d, t) - d->O0;
    if (o < 0 || o >= d->W) return 0;
    *L = d->log[2 * o];
    *R = d->log[2 * o + 1];
    return 1;
}
#define TAGM 30000
static double untag(int16_t L, int16_t R) { return (double)(R - 1) * TAGM + (L - 1); }
/* a sample whose neighbours carry the indices on either side of it: not
   one the resampler interpolated across the tag's wrap (its L runs 29999
   -> 0 there, and the sample between is neither) */
static int dac_clean(const dac_t *d, int64_t t)
{
    int64_t o = dac_consumed(d, t) - d->O0;
    if (o < 1 || o + 1 >= d->W) return 0;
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
    D.started = false;
    D.W = 0;
    D.O0 = 0;
    D.r = 1 + g_dac_ppm * 1e-6;
    D.t0 = T - (rand() % 5000);               /* a random DMA phase */
    return ESP_OK;
}
static esp_err_t whm_audio_spk_write(const void *data, size_t len)
{
    if (!D.open) return ESP_FAIL;
    dac_write(&D, &T, data, (int64_t)(len / 4));
    net_advance(T);
    return ESP_OK;
}
static void whm_audio_spk_close(void) { D.open = false; }
static bool whm_audio_spk_busy(void) { return D.open; }
static uint32_t whm_audio_dma_frames(void) { return DESC; }
static uint32_t whm_audio_ring_frames(void) { return DEPTH; }
static void vTaskDelay(uint32_t ticks) { T += (int64_t)(ticks ? ticks : 1) * 10000; net_advance(T); }
static void esp_rom_delay_us(uint32_t us) { T += us; net_advance(T); }
static int64_t whm_wifi_tsf_now(void) { return T; }
static int64_t esp_timer_get_time(void) { return T + UPTIME_OFF; }
static esp_err_t whm_sync_mab_send(int64_t e, int64_t t, int32_t p) { (void)e; (void)t; (void)p; return ESP_OK; }
static esp_err_t whm_sync_play_send(uint8_t f, int64_t a, int64_t b, const char *n, const char *s, int k)
{ (void)f; (void)a; (void)b; (void)n; (void)s; (void)k; return ESP_OK; }
#define WHM_LV_E_MUTED (-6)           /* whm_media.h's (checked below) */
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
static int opus_decode(OpusDecoder *d, const unsigned char *data, int len, int16_t *pcm,
                       int fs, int fec)
{
    (void)d; (void)fec;
    if (fs < 960) return -1;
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
static double g_max, g_sq;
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
            int64_t o = dac_consumed(&D, t) - D.O0;
            fprintf(stderr, "  big: %s t=%.3f s v=%.0f due=%.0f e=%.1f ms W=%lld o=%lld:",
                    g_sc->name, (t - g_tc0) / 1e6, v, due_index(t), e / 1000, (long long)D.W,
                    (long long)o);
            for (int64_t k = o - 3; k <= o + 3; k++)
                if (k >= 0 && k < D.W)
                    fprintf(stderr, " %d", (D.log[2 * k + 1] - 1) * TAGM + D.log[2 * k] - 1);
            fprintf(stderr, "\n");
        }
    }
    if (getenv("LH_TRACE") && g_n % 50 == 0)
        fprintf(stderr, "  trace %s t=%.2f e=%+.0fus ppm=%+.0f ema=%+.0f steps=%u\n", g_sc->name,
                (t - g_tc0) / 1e6, e, (double)s_rs_ppm, (double)s_e.ema_us, (unsigned)s_e.steps);
    if (fabs(e) > g_max) g_max = fabs(e);
    g_sq += e * e;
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

static int run(const scen_t *sc, unsigned seed)
{
    srand(seed);
    g_sc = sc;
    g_dac_ppm = sc->dac_ppm;
    memset(&D, 0, sizeof(D));
    memset(&s_la, 0, sizeof(s_la));
    whm_la_init();
    g_task = NULL;
    g_plc = 0;
    g_pk_in = 0;
    g_pk_lost = 0;
    g_dec_next = -1;
    g_steps_logged = g_rearm_logged = 0;
    g_max = g_sq = 0;
    g_n = g_silent = 0;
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
                (sc->jump_s ? st.rearms >= 1 : st.rearms == 0);
    printf("%-44s |err| max %6.0fus rms %5.0fus (%ld pts) | ppm %+4.0f steps %u rearms %u "
           "plc %u late %u starts %d | its own worst %4dus %s%s%s| %s\n", sc->name, g_max, rms, g_n,
           (double)s_rs_ppm, (unsigned)s_e.steps, (unsigned)st.rearms, (unsigned)st.pkts_plc,
           (unsigned)st.pkts_late, starts, (int)st.err_worst_us, ended ? "" : "NOT ENDED ",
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
    };
    int fails = 0;
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++)
        for (unsigned seed = 1; seed <= 3; seed++)
            fails += run(&S[i], seed * 7919u + i);
    printf(fails ? "LIVE SOUND HARNESS: %d FAILURE(S)\n" : "LIVE SOUND HARNESS: ALL PASS\n", fails);
    return fails ? 1 : 0;
}

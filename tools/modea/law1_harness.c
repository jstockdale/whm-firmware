/* law1_harness.c - LAW 1 (content = SOURCE samples consumed) through the
 * SHIPPED playback path: track_close/refill/track_open/pump plus the engine,
 * both extracted verbatim from main/mp3_player.c, decoding REAL MP3 files
 * with the vendored minimp3 (0.73.3 release gate).
 *
 * Adapted from the 2026-11-27 adversarial review's h3, which found the
 * reservoir seam: after a header-only skip the first normally-decoded
 * frames can yield 0 samples, and v4 consumed them uncounted - a late
 * joiner played 26-78 ms AHEAD of its own counter (33 violations on LAME
 * files; 0 since the fix in pump()).
 *
 * Ground truth: every frame minimp3 finds a header for advances the source
 * timeline by its frame size, whether or not it decoded to PCM. After every
 * pump(), law 1 requires  s_e.content == true_pos.
 *
 * usage: law1 <mediadir> <file>... [-v]     (run_law1_harness.sh drives it)
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>
#include <sys/stat.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define MALLOC_CAP_SPIRAM 0
#define heap_caps_malloc(n, c) malloc(n)
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms) / 10u)
#define ESP_LOGI(tag, ...) ((void)0)
#define ESP_LOGD(tag, ...) ((void)0)
#define ESP_LOGE(tag, ...) ((void)0)
#define ESP_LOGW(tag, ...) ((void)0)
#define uxTaskGetStackHighWaterMark(x) 0u
#define EXT_RAM_BSS_ATTR

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

static const char *TAG = "law1";
static char g_media[200];
#define WHM_SD_MOUNT g_media
#define MEDIA_DIR    g_media
#define MAX_TRACKS 4
#define INBUF_SZ (16 * 1024)

typedef struct {
    char fname[96];
    char title[48];
    char artist[48];
    uint32_t fsize;
    uint32_t audio_off;
    uint32_t apic_off;
    uint32_t apic_len;
    bool apic_jpeg;
    bool at_root;
} track_t;
static track_t s_tracks[MAX_TRACKS];
static int s_count = 0, s_cur = -1;
static uint8_t s_vol = 70;
static FILE *s_f = NULL;
static mp3dec_t s_dec;
static uint8_t *s_in;
static int s_in_len = 0;
static bool s_in_eof = false;
static uint32_t s_pos_bytes = 0, s_audio_bytes = 1;
static uint32_t s_kbps_sum = 0, s_kbps_n = 0;
static int s_hz = 44100, s_ch = 2;

/* ---- time + DAC model (same as tools/modea/engine_harness.c) ---- */
static int64_t T;
#define DESC  240
#define DEPTH (6 * DESC)
typedef struct { double r; int64_t t0, O0, W; bool started; } dac_t;
static dac_t F;
static int64_t dac_consumed(const dac_t *d, int64_t t)
{ return (int64_t)floor((double)(t - d->t0) * d->r * s_hz / 1e6); }
static int64_t dac_time_of(const dac_t *d, int64_t c)
{ return d->t0 + (int64_t)ceil((double)c * 1e6 / (d->r * s_hz)); }
static void dac_write(dac_t *d, int64_t *t, int64_t n)
{
    int64_t c = dac_consumed(d, *t);
    if (!d->started || c >= d->O0 + d->W) {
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
static esp_err_t whm_audio_spk_open(uint32_t rate, uint8_t ch, uint8_t vol)
{ (void)ch; (void)vol; memset(&F, 0, sizeof(F)); F.r = 1.0; F.t0 = T; (void)rate; return ESP_OK; }
static void whm_audio_spk_close(void) {}
static esp_err_t whm_audio_spk_write(const void *d, size_t len)
{ (void)d; dac_write(&F, &T, (int64_t)(len / 4)); return ESP_OK; }
static uint32_t whm_audio_dma_frames(void) { return DESC; }
static void vTaskDelay(uint32_t ticks) { T += (int64_t)(ticks ? ticks : 1) * 10000; }
static void esp_rom_delay_us(uint32_t us) { T += us; }
static int64_t whm_wifi_tsf_now(void) { return T; }
static int64_t esp_timer_get_time(void) { return T; }
static esp_err_t whm_sync_mab_send(int64_t e, int64_t t, int32_t p) { (void)e; (void)t; (void)p; return ESP_OK; }
static esp_err_t whm_sync_play_send(uint8_t f, int64_t a, int64_t b, const char *n, const char *s, int k)
{ (void)f; (void)a; (void)b; (void)n; (void)s; (void)k; return ESP_OK; }
static bool g_verbose;
static int g_catchups;
static int hprintf(const char *fmt, ...)
{
    char b[256];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (strstr(b, "catching up")) g_catchups++;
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
static void dj_tee(const int16_t *pcm, int frames) { (void)pcm; (void)frames; }
/* (0.76.0-rc15) the panel's mix of the two channels: no sample count in it
   (main/whm_spread.h has its own test, tools/audio/spread_test.c) */
static void spread_out(int16_t *pcm, int frames) { (void)pcm; (void)frames; }
static void art_load(const track_t *t, const char *path) { (void)t; (void)path; }

/* ---- law-1 ground truth: count frames consumed from the file ---- */
static int64_t g_true_pos;
static long g_frames, g_zero_frames, g_skips;
static double g_skip_cost_us = 60, g_dec_cost_us = 3000;
static int H_decode(mp3dec_t *dec, const uint8_t *mp3, int n,
                    mp3d_sample_t *pcm, mp3dec_frame_info_t *info)
{
    memset(info, 0, sizeof(*info));
    int r = mp3dec_decode_frame(dec, mp3, n, pcm, info);
    if (info->hz > 0 && info->frame_bytes > 0) {
        g_true_pos += info->hz >= 32000 ? 1152 : 576;
        g_frames++;
        if (pcm && r == 0) g_zero_frames++;
        if (!pcm) g_skips++;
    }
    T += (int64_t)(pcm ? g_dec_cost_us : g_skip_cost_us);
    return r;
}

#define printf hprintf
#include "engine_extract.inc"

/* (0.76.0-rc6) MODE L's hooks in the engine: MODE L is not built here (the
   live harness tests it) - the engine's Mode A/B paths never reach them */
static void dk_wrote(int k) { (void)k; }
static void la_measure(void) {}
static void la_dry_check(void) {}
static int16_t *s_pcm;
static int16_t *s_pcm2;
static void bf_preempt(void) {}            /* Mode B: not in this harness */
static void la_preempt(void) {}            /* (rc4) Mode L: tools/modea/live_harness.c */
#include "play_extract.inc"
#undef printf

typedef struct {
    const char *name;
    bool master;
    int64_t late_us;          /* open this long after the downbeat (<0: before) */
    int64_t start_us;         /* resume position */
    int64_t step_drop_ms;     /* inject a physical step drop at +60 s */
} scen_t;

static int run(const char *file, const scen_t *sc, double skip_cost)
{
    g_skip_cost_us = skip_cost;
    g_true_pos = 0; g_frames = g_zero_frames = g_skips = 0; g_catchups = 0;
    s_count = 1; s_cur = -1;
    memset(&s_tracks[0], 0, sizeof(s_tracks[0]));
    strlcpy(s_tracks[0].fname, file, sizeof(s_tracks[0].fname));
    char path[300]; snprintf(path, sizeof(path), "%s/%s", g_media, file);
    struct stat st; if (stat(path, &st) != 0) { fprintf(stderr, "no %s\n", path); return 2; }
    s_tracks[0].fsize = (uint32_t)st.st_size;
    s_tracks[0].audio_off = 0;

    T = 10000000;
    int64_t epoch = T + (sc->late_us < 0 ? -sc->late_us : 0);
    if (sc->late_us > 0) epoch = T - sc->late_us;
    memset(&s_ma, 0, sizeof(s_ma));
    s_ma.active = true; s_ma.master = sc->master;
    strcpy(s_ma.master_name, "One"); strcpy(s_ma.name, file);
    s_ma.epoch = epoch; s_ma.start_us = sc->start_us;
    s_ma_diag = false;
    eng_reset(sc->master ? ENG_MASTER : ENG_FOLLOW_A);

    int64_t t_open = T;
    if (!track_open(0)) { fprintf(stderr, "open failed\n"); return 2; }
    int64_t first_mis_t = 0, mis_max = 0, mis_final = 0, t_settled = 0;
    bool stepped = false;
    while (T < epoch + 100000000LL) {
        if (!pump()) break;
        if (!stepped && sc->step_drop_ms && T > epoch + 60000000LL) {
            s_e.drop += sc->step_drop_ms * s_hz / 1000;   /* as the step logic does */
            stepped = true;
        }
        if (!t_settled && s_e.waited && !s_e.chase && s_e.drop == 0) t_settled = T;
        int64_t mis = g_true_pos - s_e.content;           /* + = audio AHEAD of the counter */
        if (mis != 0 && !first_mis_t) first_mis_t = T;
        if (llabs(mis) > llabs(mis_max)) mis_max = mis;
        mis_final = mis;
    }
    printf("%-24s %-34s skip=%3.0fus | settle %+7.0fms vs downbeat | frames %ld (skipped %ld, 0-sample %ld) "
           "| content-truth final %+6lld smp (%+7.2f ms) %s\n",
           file, sc->name, skip_cost, (double)(t_settled - epoch) / 1000.0, g_frames, g_skips, g_zero_frames,
           (long long)mis_final, mis_final * 1000.0 / s_hz, mis_final ? "LAW-1 VIOLATED" : "ok");
    (void)t_open; (void)first_mis_t; (void)mis_max;
    if (s_f) { fclose(s_f); s_f = NULL; }
    return mis_final ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: law1 <mediadir> <file>... [-v]\n"); return 2; }
    strlcpy(g_media, argv[1], sizeof(g_media));
    s_in = malloc(INBUF_SZ);
    s_pcm = malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    s_pcm2 = malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * 2 * sizeof(int16_t));
    const scen_t S[] = {
        { "follower on time",                 false, -750000, 0, 0 },
        { "follower late join 3 s",           false, 3000000, 0, 0 },
        { "follower late join 45 s",          false, 45000000, 0, 0 },
        { "conductor+follower resume 1:30",   false, -750000, 90000000, 0 },
        { "conductor resume 1:30",            true,  -750000, 90000000, 0 },
        { "follower step drop 200 ms @60s",   false, -750000, 0, 200 },
    };
    int fails = 0;
    for (int f = 2; f < argc; f++) {
        if (!strcmp(argv[f], "-v")) { g_verbose = true; continue; }
        for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
            fails += run(argv[f], &S[i], 60);
            if (S[i].start_us) fails += run(argv[f], &S[i], 250);
        }
    }
    printf("LAW1: %d violation(s)%s\n", fails, fails ? "" : " - ALL PASS");
    return fails ? 1 : 0;
}

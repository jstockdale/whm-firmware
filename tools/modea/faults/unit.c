/* unit.c - one engine instance for the fault suite (0.73.3 release gate).
 * Written by the 2026-11-27 adversarial review (its 'h2'): two REAL
 * engines extracted verbatim from main/mp3_player.c, a PCM-decoded ground
 * truth independent of the engines' counters, and fault injection
 * (beacon loss, jitter, TSF jumps, AP reboot, stalls, slow decode,
 * crystal extremes, track changes, late joins, resume). 0.73.3 adds:
 * a scenario ends - as the player task would end the show - when an
 * engine raises s_e.fault (clock jump, runaway phase), reported as
 * SHOW ENDED instead of PASS/FAIL. run_fault_suite.sh applies the
 * expectations. */
/* unit.c - one instance of the REAL Mode A v4 engine (verbatim extract).
 * Compiled twice: -DUNIT_ID=0 -DUP=F (follower), -DUNIT_ID=1 -DUP=M
 * (conductor). Each translation unit has its own engine statics, so the
 * conductor is the shipped ENG_MASTER path, not a mirror. */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>

#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define U(x) CAT(UP, CAT(_, x))

/* the extract's external symbols, made per-unit */
#define whm_mp3_diag        U(whm_mp3_diag)
#define whm_mp3_sync_ppm    U(whm_mp3_sync_ppm)
#define whm_mp3_is_master   U(whm_mp3_is_master)
#define whm_mp3_a_on_beacon U(whm_mp3_a_on_beacon)

typedef int esp_err_t;
#define ESP_OK 0
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define MALLOC_CAP_SPIRAM 0
#define heap_caps_malloc(n, c) malloc(n)
#define MINIMP3_MAX_SAMPLES_PER_FRAME (1152 * 2)
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms) / 10u)

extern int64_t drv_tsf(int u);
extern int64_t drv_now(int u);
extern void    drv_spk_write(int u, const int16_t *d, int frames);
extern void    drv_delay_us(int u, int64_t us);
extern void    drv_mab(int u, int64_t epoch, int64_t tsf, int32_t ph);
extern void    drv_reann(int u);
extern void    drv_log(int u, const char *s);
extern int     drv_desc(void);

static int s_hz = 44100;
static int hprintf(const char *fmt, ...)
{
    char b[300];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    drv_log(UNIT_ID, b);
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
static esp_err_t whm_audio_spk_write(const void *d, size_t len)
{ drv_spk_write(UNIT_ID, (const int16_t *)d, (int)(len / 4)); return ESP_OK; }
static uint32_t whm_audio_dma_frames(void) { return (uint32_t)drv_desc(); }
static void vTaskDelay(uint32_t ticks)
{ drv_delay_us(UNIT_ID, (int64_t)(ticks ? ticks : 1) * 10000); }
static void esp_rom_delay_us(uint32_t us) { drv_delay_us(UNIT_ID, us); }
static int64_t whm_wifi_tsf_now(void) { return drv_tsf(UNIT_ID); }
static int64_t esp_timer_get_time(void) { return drv_now(UNIT_ID); }
static esp_err_t whm_sync_mab_send(int64_t e, int64_t t, int32_t p)
{ drv_mab(UNIT_ID, e, t, p); return ESP_OK; }
static esp_err_t whm_sync_play_send(uint8_t f, int64_t a, int64_t b,
                                    const char *n, const char *s, int k)
{ (void)f; (void)a; (void)b; (void)n; (void)s; (void)k; drv_reann(UNIT_ID); return ESP_OK; }

#define printf hprintf
#include "engine_extract.inc"
#include "beacon_extract.inc"

/* (0.76.0-rc6) MODE L's hooks in the engine: MODE L is not built here (the
   live harness tests it) - the engine's Mode A/B paths never reach them */
static void dk_wrote(int k) { (void)k; }
static void la_measure(void) {}
static void la_dry_check(void) {}
#undef printf

void U(init)(bool master, int64_t epoch, int64_t start_us, int hz)
{
    s_hz = hz;
    memset(&s_ma, 0, sizeof(s_ma));
    s_ma.active = true;
    s_ma.master = master;
    strcpy(s_ma.master_name, "One");
    strcpy(s_ma.name, "track.mp3");
    s_ma.epoch = epoch;
    s_ma.start_us = start_us;
    s_ma_pub = s_ma;                 /* sess_begin: ma_publish() */
    memset(&s_bcn, 0, sizeof(s_bcn));
    s_ma_diag = false;
    eng_reset(master ? ENG_MASTER : ENG_FOLLOW_A);
}
/* mirrors pump(): header-only skip while the drop is large */
int U(write)(const int16_t *pcm, int frames)
{
    if (s_eng_mode != ENG_OFF && s_e.armed && s_e.drop > MA_FAST_SKIP) {
        s_e.content += frames;
        s_e.drop -= frames;
        return 1;
    }
    eng_write(pcm, frames);
    return 0;
}
void U(beacon)(int64_t epoch, int64_t tsf, int32_t ph)
{ whm_mp3_a_on_beacon("One", epoch, tsf, ph); }
int32_t U(err_us)(void) { return s_err_us; }
float U(ppm)(void) { return s_rs_ppm; }
float U(integ)(void) { return s_e.integ; }
uint32_t U(steps)(void) { return s_e.steps; }
int U(stage_n)(void) { return s_stage_n; }
bool U(locked)(void) { return s_locked; }
int64_t U(drop)(void) { return s_e.drop; }
int64_t U(hold)(void) { return s_e.hold; }
float U(ema)(void) { return s_e.ema_us; }
int64_t U(servo_at)(void) { return s_e.servo_at; }
const char *U(fault)(void) { return s_e.fault; }

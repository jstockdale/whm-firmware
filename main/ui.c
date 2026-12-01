/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * ui.c - the display owner: info screens + test patterns + BOOT button.
 *
 * SCREENS (auto-rotating by default; `screen <name>` holds one, `screen auto`
 * resumes; BOOT button short-press = next screen and hold, long-press = auto):
 *   clock   RTC time large, date, uptime
 *   level   bubble level driven live by the IMU (crosshair + rings) -
 *           the seed of the gravity demos on the roadmap
 *   env     SHTC3 temperature large + humidity bar
 *   net     mode/ssid, IP, RSSI bars, TSF drift ppm
 *   sys     version, heaps, uptime
 *   sd      card presence, size, free space
 *   vu      live dual-mic level meters with peak hold (ES7210)
 *   life    Conway's Game of Life with age coloring (the screen Waveshare
 *           never designed but should have)
 *
 * Vendor parity note: Waveshare's shipped Test firmware cycles six info
 * pages (QMI, RTC, SD, SHTC3, WiFi, Audio). All six exist here in improved
 * form; sys and life are new.
 *
 * PATTERNS (bench validation, unchanged semantics from v0.2.0):
 *   corners red green blue white gradient gray checker sweep cycle
 */
#include "ui.h"
#include "whm_media.h"
#include "whm_defer.h"
#include "esp_console.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <limits.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_attr.h"
#ifndef WHM_VERSION_STR
#define WHM_VERSION_STR "dev"
#endif
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"

#include "whm_board.h"
#include "display_hal.h"
#include "gfx5x7.h"
#include "sensors_test.h"
#include "wifi_tsf.h"
#include "storage_test.h"
#include "audio_test.h"
#include "mp3_player.h"
#include "sync.h"
#include "whlink.h"
#include "esp_rom_sys.h"
#include "settings.h"
#include "timesync.h"
#include "fire.h"            /* (0.76.0) pattern fire */

static const char *TAG = "whm_ui";

static uint16_t W, H;

/* ---- fleet/system status: silent when healthy, a 2px top bar when not.
 * yellow = working on it, red = broken, green = brief success pulse. ---- */
typedef enum { UST_OK = 0, UST_YELLOW, UST_RED } ui_status_t;
static int64_t s_ok_pulse_until = 0;

void whm_ui_flash_ok(void) { s_ok_pulse_until = esp_timer_get_time() + 1300000; }

/* time_trusted: some discipline source has set the wall clock */
static ui_status_t status_level(bool *time_trusted)
{
    bool sta = whm_wifi_is_sta();
    bool con = whm_wifi_connected();
    whm_timesync_state_t ts = whm_timesync_state();
    bool flockwall = whm_sync_wall_from_flock();
    if (time_trusted) {
        *time_trusted = (ts == WHM_TS_SYNCED) || flockwall;
    }
    static int64_t s_discon_since = 0;
    int64_t now = esp_timer_get_time();
    if (sta && !con) {
        if (!s_discon_since) s_discon_since = now;
    } else {
        s_discon_since = 0;
    }
    if (sta && !con && now - s_discon_since > 20000000LL) return UST_RED;
    if (whm_sync_role() == WHM_SYNC_MEMBER) {
        int64_t age = whm_sync_conductor_age_us();
        if (age > 0 && age > 30000000LL) return UST_RED;
    }
    if (whm_storage_maintenance()) return UST_YELLOW;
    if (sta && !con) return UST_YELLOW;
    if (sta && con && ts == WHM_TS_WAITING) return UST_YELLOW;
    return UST_OK;
}

static void status_edges_and_bar(void)
{
    /* success pulses on rising edges: STA got IP; SNTP sync landed */
    static bool prev_con = false;
    static whm_timesync_state_t prev_ts = WHM_TS_DISABLED;
    bool con = whm_wifi_connected();
    whm_timesync_state_t ts = whm_timesync_state();
    if (con && !prev_con) whm_ui_flash_ok();
    if (ts == WHM_TS_SYNCED && prev_ts != WHM_TS_SYNCED) whm_ui_flash_ok();
    prev_con = con;
    prev_ts = ts;
    /* flock link events pulse too: member hears its conductor / takes the
       wall; conductor gains its first station */
    static bool prev_heard = false, prev_fw = false;
    static int prev_stn = 0;
    bool fw = whm_sync_wall_from_flock();
    int64_t cage = whm_sync_conductor_age_us();
    bool heard = (cage >= 0 && cage < 10000000LL);
    if (heard && !prev_heard) whm_ui_flash_ok();
    if (fw && !prev_fw) whm_ui_flash_ok();
    int stn = whm_wifi_ap_stations();
    if (whm_sync_role() == WHM_SYNC_CONDUCTOR && stn > 0 && prev_stn <= 0) {
        whm_ui_flash_ok();
    }
    prev_heard = heard;
    prev_fw = fw;
    prev_stn = stn;

    int64_t now = esp_timer_get_time();
    if (now < s_ok_pulse_until) {
        whm_display_fill_rect(0, 0, W, 2, 60, 220, 90);
        return;
    }
    ui_status_t st = status_level(NULL);
    if (st == UST_RED) whm_display_fill_rect(0, 0, W, 2, 235, 50, 40);
    else if (st == UST_YELLOW) whm_display_fill_rect(0, 0, W, 2, 235, 190, 40);
}

/* semantic text palette - one voice per role across every screen */
#define C_HINT 110, 110, 130
#define C_DIM  120, 120, 140
#define C_GOOD  90, 220,  90
#define C_BAD  255,  80,  80

/* -------- wanderer (P2b seam test) --------
 * Position is a PURE FUNCTION of the show clock (TSF when linked,
 * esp_timer solo) - no state, tail included - so panels rendering
 * adjacent windows of the virtual strip can only disagree by flip
 * quantization. That residue is exactly what the bench eyeballs. */
static void hsv_rgb(uint16_t h, uint8_t s, uint8_t v,
                    uint8_t *r, uint8_t *g, uint8_t *b);

static uint8_t s_w_idx = 0, s_w_n = 1;
static volatile bool s_hud = true;   /* strip-identity tags */
static uint16_t s_w_speed = 40;
static bool s_w_loaded = false;

static void wander_load(void)
{
    if (s_w_loaded) return;
    uint8_t v8 = 0;
    uint32_t v32 = 0;
    if (whm_settings_get_u8("wand_idx", &v8) == ESP_OK) s_w_idx = v8;
    if (whm_settings_get_u8("wand_n", &v8) == ESP_OK && v8 >= 1 && v8 <= 8) {
        s_w_n = v8;
    }
    if (whm_settings_get_u32("wand_spd", &v32) == ESP_OK &&
        v32 >= 5 && v32 <= 240) {
        s_w_speed = (uint16_t)v32;
    }
    if (s_w_idx >= s_w_n) s_w_idx = 0;
    s_w_loaded = true;
}

void whm_ui_wander_get(uint8_t *idx, uint8_t *n, uint16_t *spd)
{
    wander_load();
    if (idx) *idx = s_w_idx;
    if (n) *n = s_w_n;
    if (spd) *spd = s_w_speed;
}

esp_err_t whm_ui_wander_set(uint8_t idx, uint8_t n, uint16_t spd)
{
    if (n < 1 || n > 8 || idx >= n || spd < 5 || spd > 240) {
        return ESP_ERR_INVALID_ARG;
    }
    s_w_idx = idx; s_w_n = n; s_w_speed = spd; s_w_loaded = true;
    whm_settings_set_u8("wand_idx", idx);
    whm_settings_set_u8("wand_n", n);
    whm_settings_set_u32("wand_spd", spd);
    return ESP_OK;
}

static void wander_pos(int64_t t_us, float *ox, float *oy)
{
    float vw = (float)s_w_n * 64.0f;
    double span = 2.0 * (double)(vw - 6.0f);
    double p = fmod(((double)t_us / 1e6) * (double)s_w_speed, span);
    if (p < 0) p += span;
    *ox = (p < (double)(vw - 6.0f)) ? (float)p + 3.0f
                                    : (float)(span - p) + 3.0f;
    float ts = (float)((double)t_us / 1e6);
    float yy = 32.0f + 22.0f * sinf(ts * 0.9f) + 6.0f * sinf(ts * 2.17f);
    if (yy < 4.0f) yy = 4.0f;
    if (yy > 59.0f) yy = 59.0f;
    *oy = yy;
}

static void pat_wander(int64_t t)
{
    wander_load();   /* solo fallback */
    whm_display_fill(2, 2, 6);
    for (int k = 8; k >= 0; k--) {          /* analytic tail, old->new */
        float fx, fy;
        wander_pos(t - (int64_t)k * 40000, &fx, &fy);
        float lx = fx - (float)s_w_idx * 64.0f;
        if (lx < -4.0f || lx > 68.0f) continue;
        uint16_t hue = (uint16_t)(((t / 80000) + (int64_t)k * 7) % 360);
        uint8_t r, g, b;
        hsv_rgb(hue, 255, k ? (uint8_t)(210 - k * 22) : 255, &r, &g, &b);
        int rad = k ? 1 : 2;
        int cx = (int)lroundf(lx), cy = (int)lroundf(fy);
        for (int dy = -rad; dy <= rad; dy++) {
            for (int dx = -rad; dx <= rad; dx++) {
                if (dx * dx + dy * dy > rad * rad + (k ? 0 : 1)) continue;
                int px = cx + dx, py = cy + dy;
                if (px >= 0 && px < 64 && py >= 0 && py < 64) {
                    whm_display_set_pixel((uint16_t)px, (uint16_t)py,
                                          r, g, b);
                }
            }
        }
    }
    char tag[8];
    if (s_hud) {
        snprintf(tag, sizeof(tag), "%u/%u", (unsigned)(s_w_idx + 1),
                 (unsigned)s_w_n);
        gfx_text(2, 57, tag, 1, 55, 55, 80);
    }
}

static bool wall_now(struct tm *lt, suseconds_t *usec);
static bool s_fw_hold;                    /* fireworks: chair hold */
/* THE RUNNING SHOW, AS THE SIM KNOWS IT (0.74.2): world state - set and
   ended inside the step (wk_show_eval), from the shared clock alone */
enum { WKS_NONE, WKS_NIGHT, WKS_NYE };
static struct __attribute__((packed)) {
    int64_t start;          /* T0 on the shared clock; 0 = none */
    int32_t year;           /* NYE: the new year; 0 = the nightly */
    float scene_x0;         /* the stage, relative world x */
    uint8_t kind;           /* WKS_* */
    uint8_t fast, test, has_scene;
} s_wks;
_Static_assert(sizeof(s_wks) == 20, "show state: packed");
/* WALKER OWNERSHIP: exactly one unit simulates; everyone renders the
 * beacon pose. Transfer is edge-triggered by containment in the
 * MOVING strip windows (scroll itself hands him off); a 1.2s
 * containment-seizure covers a dead owner. Type-9, 10Hz. */
static struct {
    uint8_t owner;
    int64_t rx_us, last_tx, grace_until;
    uint8_t burst, resync;   /* resync: skip step-debt on gain */
    int64_t own_tsf;         /* claim rank: beacon TSF (doctrine 15
                                made every step "future" - step-rank
                                inverted into a flip-flop amplifier) */
    uint32_t ev_step;        /* evidence watermark (dedupe/order) */
    uint8_t storms;          /* corrections in window */
    int64_t storm_t0, mute_until;
    /* THE DECLINED BATON (0.74.2, R4): a hand-off to a strip that never
       claims him (it shows another screen) is taken back */
    uint8_t ho_to, ho_heard;  /* 0xFF = none pending */
    int64_t ho_at;
} s_wko = { .ho_to = 0xFF };
static int64_t s_strip_absent[16];    /* TSF until which a strip that
                                         declined is not handed him */
static bool s_wk_synced = true;       /* this panel holds the fleet's
                                         world (false: re-entered, not yet
                                         judged a WORLD from the owner) */
/* EQUAL-STEP REFEREE: compare poses at the SAME step number, not the
 * same wall moment - a beacon is 10-300ms old, and judging a live
 * replica against stale evidence poisoned it at every state change
 * (adopting the past = manufacturing the very lag we hunted). Ring
 * of recent own poses keyed by step; corrections apply as DELTAS. */
/* DOCTRINE 15: tell the future before it happens. The owner's shadow
 * sim emits KEYFRAMES ~2x sync-lead ahead; replicas verify AT-STEP
 * (zero evidence age) and on mismatch SNAP to the complete promised
 * state - initial-condition setting, never nudging. Trailing
 * telemetry and its 660ms judgment ring are retired. */
#define WKF_N 8
static struct { uint32_t step; float x; int8_t yq1;
                float vy, spd; int8_t sdir;
                uint8_t phase, turn_cd, fresh;
                uint8_t st; int8_t dir; uint16_t timer;
                float tgt, vx;
                uint8_t valid; } s_wkf[WKF_N];
static uint32_t s_wkf_ok, s_wkf_snap, s_wkf_stale;
static uint32_t s_wk_txn, s_wk_rxn, s_wk_wm, s_wk_ms;  /* wire tallies for [W] */
static uint32_t s_ln_late, s_ln_late_max, s_ln_lost;  /* FS-5 flip tallies for
                                                         [W] (ui_line_wait) */
static uint32_t s_ln_draw_max;   /* the longest draw since the last [W] line */
/* THE FRAME'S BUDGET, MEASURED (0.74.2-rc3). The owner asked why a walker
   frame takes 9-21 ms on the panel when the harness's count of its work
   says a few. Each walker frame's time, wake to ready, is split into
   stages at marks in pat_walker (exclusive: a send inside the keyframe
   block counts as tx, not kf); the [P] line beside [W] prints each
   stage's mean and worst over the interval, the draw's median, 90th
   percentile and worst, frames per second and this interval's late
   flips. The [W] line's own formatting is a stage (diag), so the
   diagnostic is never mistaken for the draw. */
/* rc4: the scene in four - the bench's rc3 [P] said scene 9.5 ms of a
   10.5 ms draw: sky (the fill, glow, stars, sun, moon, clouds, hills),
   back (wonders, flora, birds, the fireworks behind the land), land
   (ground, houses, platforms, ladders, stairs), fig (the walker and his
   things, the shows, the labels) */
enum { WP_IN, WP_SIM, WP_POST, WP_KF, WP_TX, WP_SKY, WP_BACK, WP_LAND,
       WP_SCENE, WP_DIAG, WP_OVL, WP_N };
static const char *const k_wp_nm[WP_N] = { "in", "sim", "post", "kf",
    "tx", "sky", "back", "land", "fig", "diag", "ovl" };
static bool s_wp_on;                      /* a walker frame is being timed */
static int64_t s_wp_mark;                 /* uptime at the last mark */
static int8_t s_wp_stk[4];                /* the stage stack */
static int s_wp_sp;
static uint32_t s_wp_cur[WP_N];           /* this frame's stages, us */
static uint64_t s_wp_sum[WP_N];           /* this interval: sums, worst */
static uint32_t s_wp_max[WP_N];
static uint32_t s_wp_frames, s_wp_late, s_wp_late_max, s_wp_dr_max;
static uint16_t s_wp_hist[64];            /* draw, 0.5 ms bins (last: >=) */
static uint32_t s_un_n, s_un_over, s_un_late_max;  /* the waits' naps (#7,
                    ui_nap_until): naps; precise wakes that came after
                    their moment (past the spun tail); the latest, us */
static void wp_charge(int64_t now)
{
    if (s_wp_sp > 0)
        s_wp_cur[s_wp_stk[s_wp_sp - 1]] += (uint32_t)(now - s_wp_mark);
    s_wp_mark = now;
}
static void wp_enter(int st)
{
    if (!s_wp_on) return;
    wp_charge(esp_timer_get_time());
    if (s_wp_sp < 4) s_wp_stk[s_wp_sp++] = (int8_t)st;
}
static void wp_leave(void)
{
    if (!s_wp_on) return;
    wp_charge(esp_timer_get_time());
    if (s_wp_sp > 0) s_wp_sp--;
}
static void wp_switch(int st)        /* the frame's next top-level stage */
{
    if (!s_wp_on) return;
    wp_charge(esp_timer_get_time());
    s_wp_sp = 0;
    s_wp_stk[s_wp_sp++] = (int8_t)st;
}
static void wp_begin(int64_t woke)   /* pat_walker's first line */
{
    memset(s_wp_cur, 0, sizeof(s_wp_cur));
    s_wp_on = true;
    s_wp_sp = 0;
    s_wp_mark = woke;                /* the frame wait's return */
    s_wp_stk[s_wp_sp++] = WP_IN;
}
static void wp_end(uint32_t dr_us, int64_t now)   /* at the line wait */
{
    if (!s_wp_on) return;
    wp_charge(now);
    s_wp_on = false;
    s_wp_sp = 0;
    for (int i = 0; i < WP_N; i++) {
        s_wp_sum[i] += s_wp_cur[i];
        if (s_wp_cur[i] > s_wp_max[i]) s_wp_max[i] = s_wp_cur[i];
    }
    uint32_t b = dr_us / 500u;
    s_wp_hist[b > 63 ? 63 : b]++;
    if (dr_us > s_wp_dr_max) s_wp_dr_max = dr_us;
    s_wp_frames++;
}
static char *wp_ms(char *o, uint32_t us)         /* "12.3", no float */
{
    uint32_t d = (us + 50u) / 100u;
    sprintf(o, "%lu.%lu", (unsigned long)(d / 10u), (unsigned long)(d % 10u));
    return o;
}
static uint32_t wp_pct(uint32_t pct)            /* a draw percentile, us */
{
    uint32_t want = (s_wp_frames * pct + 99u) / 100u, c = 0;
    for (int b = 0; b < 64; b++) {
        c += s_wp_hist[b];
        if (c >= want && want) return (uint32_t)(b + 1) * 500u;
    }
    return 0;
}
static __attribute__((noinline)) void wp_print(void)   /* [P] */
{
    static int64_t t0;
    int64_t now = esp_timer_get_time();
    static char a[12], b[12], c[12], d[12];     /* the display task's */
    EXT_RAM_BSS_ATTR static char line[440];     /* alone: off its stack */
    uint32_t fps10 = t0 && now > t0
        ? (uint32_t)((uint64_t)s_wp_frames * 10000000ull /
                     (uint64_t)(now - t0)) : 0;
    int k = snprintf(line, sizeof(line),
                     "[P] %lu.%lu fps | draw p50 %s p90 %s max %s ms | "
                     "late %lu (worst %s ms) | ms mean/worst:",
                     (unsigned long)(fps10 / 10u),
                     (unsigned long)(fps10 % 10u),
                     wp_ms(a, wp_pct(50)), wp_ms(b, wp_pct(90)),
                     wp_ms(c, s_wp_dr_max), (unsigned long)s_wp_late,
                     wp_ms(d, s_wp_late_max));
    for (int i = 0; i < WP_N && k > 0 && k < (int)sizeof(line); i++) {
        uint32_t mean = s_wp_frames
            ? (uint32_t)(s_wp_sum[i] / s_wp_frames) : 0;
        k += snprintf(line + k, sizeof(line) - (size_t)k, " %s %s/%s",
                      k_wp_nm[i], wp_ms(a, mean), wp_ms(b, s_wp_max[i]));
    }
    if (k > 0 && k < (int)sizeof(line))
        snprintf(line + k, sizeof(line) - (size_t)k,
                 " | naps %lu, wake +%lu us worst, %lu past",
                 (unsigned long)s_un_n, (unsigned long)s_un_late_max,
                 (unsigned long)s_un_over);
    whm_ltsf("%s\n", line);                       /* stamped: one write */
    memset(s_wp_sum, 0, sizeof(s_wp_sum));
    memset(s_wp_max, 0, sizeof(s_wp_max));
    memset(s_wp_hist, 0, sizeof(s_wp_hist));
    s_wp_frames = s_wp_late = s_wp_late_max = s_wp_dr_max = 0;
    s_un_n = s_un_over = s_un_late_max = 0;
    t0 = now;
}
static struct { uint32_t step; uint8_t from, to; } s_wkh[8];
static uint8_t s_wkh_w;
static bool s_wk_shadowing;      /* shadow steps: no trace writes */
static bool s_wk_pure;
/* the owner's asks, armed by a fleet input (0.74.2): bit0 'walk ride' (the
   next step he walks on the ground), bit1 'walk base' (the next top-level
   edge with clear air below - he heads up to find one). World state. */
static uint8_t s_wk_egg;
static volatile bool s_wk_replaying;
static volatile bool s_walk_diag = true;
void whm_ui_hud(bool on) { s_hud = on; }     /* 1Hz [W] ledger */
/* SAVED (rc5, the owner: the long lines make the console hard to use
   while the walker runs): 'walk diag off' holds across reboots and
   updates; the display task loads it at its start */
void whm_ui_walk_diag(bool on)
{
    s_walk_diag = on;
    whm_settings_set_u8("walk_diag", on ? 1 : 0);
}
bool whm_ui_wk_replaying(void) { return s_wk_replaying; }               /* bisection: strip influences */
static bool wk_i_own(void)
{
    return s_w_n <= 1 || s_wko.owner == s_w_idx;
}
static bool wk_nye_window(int32_t chunk);
static float s_wk_scroll = 1.0f;          /* current (slewed) */
static bool s_wk_alt_scarf;               /* friend wears teal */
static void wk_sprite(int lx, int y, int64_t t);

/* -------- the walker v3: a world with weather, ways, and whimsy -------
 * Everything from v2 stands (chunks = pure f(x), fleet-deterministic
 * stepping) plus: 1px/s camera, taller/denser terrain, ground GAPS
 * (bridged, or long-jumped - always traversable), houses whose windows
 * glow at night, a sky that mirrors the REAL wall clock (stars, a
 * crescent moon, drifting clouds, dawn/dusk glow), ladders whose feet
 * always rest on something, and a jump vocabulary: charged long-jump
 * with power sparkles, quick hop for vertical reach, squash landing. */
#define WK_TICK_US   33000LL
#define WK_ANCHOR_US 600000000LL
#define WK_CAM_SPD   1.0f
/* the camera's advance per step at scroll 1.0 (0.74.2): WK_CAM_SPD px/s
   at WK_TICK_US - 0.033 px. It was written 0.0333: 18181 steps per
   window then summed to 605.4 px against the 600 px the next window's
   origin moves, and every window turn jumped the world 5.4 px BACK. */
#define WK_CAM_PX    ((double)WK_CAM_SPD * (double)WK_TICK_US / 1e6)
#define WK_GROUND    57
#define WK_REACH     21
/* THE CURTAIN (0.74.2-rc6): see wk_curtain() */
#define WK_EXIT_PAD_STEPS 150         /* the way off: falls, long jumps */
#define WK_WIND_US   10000000LL       /* the wind-down before the exit */
#define WK_OFFSTAGE  10.0f            /* px past the glass: none of him
                                         drawn (the sprite reaches 6) */
#define WK_EXIT_HYST 24.0f
enum { WK_CUR_NONE, WK_CUR_WIND, WK_CUR_EXIT };

/* ---- MATRIX MODE - the owner's easter egg. Undocumented by law:
   never in README, never in help. Trigger + exit live in
   whm_ui_egg_line(); everything else is pure f(t) through the
   wk_px seam. ---- */
enum { MX_OFF, MX_IN, MX_ON, MX_TXT, MX_BACK };
static uint8_t s_mx; static int64_t s_mx_t0;
static int64_t s_mx_ft;            /* (0.75.0) the frame's line (mx_frame) */
/* ONE CLOCK for every matrix-mode stamp and elapsed-time read
   (architecture review FS-9, 0.73.1): t0 was stamped from esp_timer
   (uptime) while the overlay subtracted it from the frame's TSF -
   router uptime, i.e. days. mt was enormous on the first frame: the
   4.6 s rain fade completed instantly, "WELCOME TO THE REAL WORLD"
   lasted ONE frame, and the colour-back wipe never showed (wk_px then
   subtracted a TSF stamp from uptime: every pixel stayed green). The
   owner's "glitchy, doesn't appear for long" - 0.72.7's guard-scar fix
   was real but secondary. TSF also makes the shimmer fleet-synchronous. */
static int64_t mx_now(void)
{
    int64_t t = whm_wifi_tsf_now();
    return t > 0 ? t : esp_timer_get_time();
}
/* ONE TIME A FRAME (0.75.0; the owner approved it): the palette's elapsed
   time was mx_now() read pixel by pixel while the frame drew, so two panels
   drawing one line - each at its own moment, a frame drawn 8 ms ahead -
   could fall either side of one of its steps (an 18 ms adoption step, the
   90 ms shimmer, the 3 s turn to the colour wipe): one frame of 844 px
   apart in the walker harness once it drew ahead as a panel does, on rc13
   too. Now every pixel of a frame reads the frame's own line, set by
   pat_walker; the stamps on receipt (the beacon, the console) stay mx_now */
static int64_t mx_frame(void) { return s_mx_ft ? s_mx_ft : mx_now(); }
static uint32_t mx_h(uint32_t x)
{ x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15;
  x *= 0x846ca68bu; x ^= x >> 16; return x; }

enum { WK_WALK, WK_CLIMB, WK_LADDER, WK_SLIDE, WK_FALL, WK_IDLE,
       WK_CROUCH, WK_JUMP, WK_LAND,
       WK_GOCHAIR, WK_SETUP, WK_SIT, WK_PACK,   /* the camping ritual */
       WK_SHIMMY, WK_POP,
       WK_BASE,
       WK_GOFIRE, WK_FIREB, WK_FIRES, WK_FIRED,  /* Robin: campfire */
       WK_GOHAM, WK_HAMS, WK_HAMI, WK_HAMD,     /* Robin: hammock,
                                                    machine staged */
       WK_RIDE };                                /* 0.74.2 (hidden) */
#define WK_NSTATES 25
static float s_fire_x; static bool s_fire_done;
static float s_ham_ax, s_ham_bx;            /* CANOPY: the owner's sport, 64px */                      /* bezel-wrap ritual */

typedef struct { int32_t x; uint8_t w, y; } wplat_t;
typedef struct { int32_t x; uint8_t ytop, ybot; } wlad_t;
typedef struct { int32_t x; uint8_t ytop, ybot; int8_t dir; } wsli_t;
typedef struct {
    int32_t id;
    wplat_t p[5]; uint8_t np;
    wlad_t  l[3]; uint8_t nl;
    wsli_t  s[2]; uint8_t ns;
    int32_t gap_x; uint8_t gap_w;        /* 0 = no gap */
    bool bridged;
    int32_t house_x;                     /* WK_NOHOUSE = none */
} wchunk_t;
static wchunk_t s_wch[6];
static const wchunk_t *wk_chunk(int32_t id);
/* RELATIVE WORLD COORDINATES (0.74.2, the architecture review's FS-11).
   The world used to be measured from px 0 at TSF 0: the window origin
   was anchor * 600 px, so on a router up 92 days every walker x was a
   float near 8e6 - 0.5 px apart. He walked at 77% pace (x + 0.65 rounded
   to x + 0.5), and past 2^23 s (97 days) at 154% (rounded to x + 1); at
   2^24 (194 days) a step of 0.65 rounded to nothing and he FROZE. Now
   every sim coordinate - walker, camera, fire, hammock, stage, particles
   - is relative to the window's origin and stays within a few thousand
   px of 0. The terrain is still the absolute world (chunk ids absolute,
   positions relative), so the land is the same land, the viewers and
   the monitors see the same world, and the wire still says absolute. */
#define WK_NOHOUSE INT32_MIN                 /* chunk without a house */
static int64_t s_org_abs;                    /* window origin, absolute px */
static int32_t s_org_id, s_org_off;          /* = s_org_id*64 + s_org_off */
static inline int32_t wk_cid(float x)        /* relative x -> chunk id */
{
    return (int32_t)floorf((x + (float)s_org_off) / 64.0f) + s_org_id;
}
static inline int32_t wk_cbase(int32_t id)   /* chunk id -> relative x */
{
    return (id - s_org_id) * 64 - s_org_off;
}
/* THE PARALLAX ON THE ABSOLUTE WORLD (0.74.2-rc5; the owner, 18:27: "the
   whole scene jerked and reset like the cameras moved suddenly"). FS-11
   made the camera relative - 0 px at every window's start - and the
   parallax layers kept drawing against it: at every 10-minute turn each
   one jumped back k x 600 px (the sun 3.6, the moon and the wonders 24,
   the stars and the birds 60, the comets 36, the clouds 90, the trees
   420), and the trees showed the same stretch of forest every window. A
   layer sits at k x the ABSOLUTE camera - origin + relative camera, an
   exact sum in double - reduced by the period P its pattern repeats at
   (exact: fmod), and placed with floor, so one absolute camera draws one
   picture whichever window it is counted in. The trees don't repeat:
   their chunk ids are absolute (tree-space in double). Drawing only. */
enum { PAR_SUN, PAR_MOON, PAR_STAR, PAR_CLD, PAR_BIRD, PAR_COMET,
       PAR_WONDER, PAR_N };
static const struct { float k, p; } k_par[PAR_N] = {
    { 0.006f, 900.0f }, { 0.04f, 900.0f }, { 0.10f, 512.0f },
    { 0.15f, 640.0f }, { 0.10f, 640.0f }, { 0.06f, 560.0f },
    { 0.04f, 2400.0f },
};
static inline double wk_cam_at_abs(float cam)    /* the camera, absolute */
{
    return (double)s_org_abs + (double)cam;
}
/* a layer's base: k x the absolute camera, mod its period, plus the
   strip - the k*cam + 64*idx form, seam-continuous */
static inline float wk_pbase(int i, float cam, int idx)
{
    return (float)fmod((double)k_par[i].k * wk_cam_at_abs(cam),
                       (double)k_par[i].p) + 64.0f * (float)idx;
}
/* a position on a layer of period p: floor, not truncation - the same
   pixel for the same absolute camera, whatever the sign on the way */
static inline int wk_wrap(float v, int p)
{
    int i = (int)floorf(v) % p;
    return i < 0 ? i + p : i;
}

static void wk_origin_set(int64_t anchor)
{
    s_org_abs = (int64_t)llround((double)anchor *
                                 ((double)WK_ANCHOR_US / 1e6) *
                                 (double)WK_CAM_SPD);
    s_org_id = (int32_t)(s_org_abs / 64);
    s_org_off = (int32_t)(s_org_abs - (int64_t)s_org_id * 64);
    memset(s_wch, 0, sizeof(s_wch));   /* cached positions are relative */
}

/* THE WINDOW MODEL (0.74.2): which world a TSF instant belongs to. One
   definition for the render task, the input stamp and the receivers, so
   a show can hold its window open past the 600 s turn (wk_show_hold). */
static int64_t wk_show_hold(int64_t a);        /* defined with the shows */
static int64_t wk_window_end(int64_t a)        /* first TSF past window a */
{
    int64_t e = (a + 1) * WK_ANCHOR_US;
    int64_t h = wk_show_hold(a);
    return h > e ? h : e;
}
static int64_t wk_window_of(int64_t t)
{
    int64_t a = t / WK_ANCHOR_US;
    /* a held window owns the slots it overruns (at most a few) */
    for (int k = 1; k <= 4 && a - k >= 0; k++)
        if (wk_show_hold(a - k) > t) return a - k;
    return a;
}
/* the last step counter window a ever runs: ts(S) = base + (S+1)*tick
   must fall before the window's end */
static uint32_t wk_last_counter(int64_t a)
{
    int64_t span = wk_window_end(a) - a * WK_ANCHOR_US;
    return (uint32_t)((span + WK_TICK_US - 1) / WK_TICK_US) - 2u;
}
/* the input stamp: the first counter whose step starts 'lead' or more
   after 'at' - ts(S) = base + (S+1)*tick >= at + lead - in whatever window
   that is; past a window's last counter it is the next window's first
   (0.74.0 dropped those: R9). A fleet line's lead is a step and a
   microsecond: the counter 1-2 steps after its deadline (~50 ms), as since
   0.74.0 - each unit runs the line 0-10 ms after the deadline, on its own
   poll, and the line already waited out the fleet's lead.
   ONE FRAME (0.75.0; the owner: "use our rollback implementation to reduce
   input lag ... 33ms instead of 25ms is fine"): an input typed at this
   panel - its console, /walk, a pad, the watch - takes the first step that
   starts WK_INPUT_LEAD_US after it: this panel's frame for that step is
   drawn UI_AHEAD_US (8 ms) before its line, so 2 ms more and this panel
   never re-runs its own input. Until 0.75.0 it took the 1-2 steps a fleet
   line takes ('walk lat' 44-57 ms on the rc13 bench; ~27 ms now). Another
   panel that hears it after drawing that step re-runs from it (the
   rollback, wk_rollback) and draws the right pose at its next frame */
#define WK_INPUT_LEAD_US 10000LL
static void wk_stamp_at(int64_t at, int64_t lead, int64_t *anchor,
                        uint32_t *step)
{
    int64_t tt = at + lead - 1;
    int64_t a = wk_window_of(tt);
    uint32_t st = (uint32_t)((tt - a * WK_ANCHOR_US) / WK_TICK_US);
    if (st > wk_last_counter(a)) {
        a = wk_window_of(wk_window_end(a));
        st = 0;
    }
    *anchor = a;
    *step = st;
}
static int wk_ham_pick(float near_x, float *pax, float *pbx)
{
    /* Robin's hammock, v1 anchors: LADDERS (ground-reaching)
       and HOUSES - both k=1.0 world-fixed chunk structures.
       Trees are parallax (k=0.7) and would slide off their
       sling; deferred with elevated slings. Pair 8-16 apart,
       midpoint nearest, leftmost tie-break - the sim walks
       to the midpoint, so every consumer's nearest-pick has
       distance zero to the same pair. */
    float ax[24]; int n = 0;
    int32_t r0 = wk_cid(near_x - 40.0f);
    for (int ci = r0; ci <= r0 + 2 && n < 24; ci++) {
        const wchunk_t *c = wk_chunk(ci);
        for (int k = 0; k < c->nl && n < 24; k++)
            if (c->l[k].ybot >= WK_GROUND - 2)
                ax[n++] = (float)c->l[k].x;
        if (c->house_x != WK_NOHOUSE && n < 24)
            ax[n++] = (float)c->house_x + 2.0f;
    }
    float bd = 1e9f; int found = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            float d = ax[j] - ax[i];
            if (d < 8.0f || d > 16.0f) continue;
            float mid = (ax[i] + ax[j]) * 0.5f;
            float dd = fabsf(mid - near_x);
            if (dd + 0.01f < bd) {
                bd = dd; *pax = ax[i]; *pbx = ax[j];
                found = 1;
            }
        }
    return found && bd < 45.0f;
}

static struct {             /* NO PADDING (0.74.2): the world snapshot */
    float x, y, vy, vx;      /* compares raw bytes - fields are ordered */
    float tgt;               /* widest first, and the size is asserted  */
    float spd;               /* strolling pace, chosen at turns */
    uint16_t timer;
    int8_t dir;
    uint8_t st, phase;
    int8_t sdir;
    uint8_t turn_cd;         /* deliberate turns: no chattering */
    uint8_t fresh;           /* just claimed somewhere new */
} s_wk;
_Static_assert(sizeof(s_wk) == 32, "walker pose: no padding");
static uint32_t wk_h(uint32_t s);          /* defined just below */
static uint32_t s_wk_steps;
/* P1 input spine: control block + step-stamped event log. The log
 * is consumed AT STEP HEAD by wk_step itself, so live stepping and
 * replay are the same consumer - one mechanism (doctrine 15 made
 * flesh). USER mode expires after 300 steps (10 s) of silence and
 * the walker shakes off and wanders. */
static struct { uint32_t until; float seekx; uint8_t mode; int8_t vx;
                uint8_t jump; uint8_t seek; } s_wkc;    /* no padding */
_Static_assert(sizeof(s_wkc) == 12, "control block: no padding");
#define WKI_N 48
/* PSRAM (0.74.2): the walker round's tables and copies live there - they
   took ~7 KB of the internal heap that BLE needs (the bench: BLE on, 14 KB
   free after boot, the chime's DMA buffer and Wi-Fi starved). Task code
   only, never an ISR: safe while another core writes flash. */
EXT_RAM_BSS_ATTR static struct { uint32_t step; uint8_t act; float arg;
                uint32_t stamp;            /* the SENDER's step (0.74.0):
                                              a late copy applies at the
                                              next step, but USER mode
                                              still ends 300 steps after
                                              the stamp - on every unit
                                              at once */
                int64_t anchor;            /* the window it belongs to
                                              (0.74.0, B-11): steps
                                              restart every window, so an
                                              untagged entry re-fired at
                                              the same step in EVERY later
                                              window */
                uint8_t done;              /* applied by a LIVE step */
                volatile uint8_t valid; } s_wki[WKI_N];   /* WKI_N: the
                                              render task's own (0.74.2) */
static uint16_t s_wk_n_in;            /* inputs this window's sim applied */
static float s_spd_user = 1.0f;       /* the speed the user set (act 6) -
                                         a show hands the world back at it */
static int64_t s_wk_ripple_ts;        /* R2 ack: the TSF of the step that
                                         applied the last input (0.74.2:
                                         it was esp_timer time, drawn
                                         against the TSF frame clock -
                                         the ripple never showed) */
static volatile bool s_wkp_poke;   /* new subscriber wants params */

static int64_t s_wk_anchor = -1;

/* -------- the reward table: purposeful exploration ------------------
 * Platforms start at 1.0 and decay hard per visit (0.15, 0.05, 0.02 -
 * rapidly approaching zero); ladders and slides decay gently to a 0.5
 * floor (hey, they are still fun). Loafing is EXEMPT by design:
 * watching the world go by always pays best. Fleet-deterministic -
 * built purely from the shared step stream, reset at each anchor. */
#define WK_SEEN_N 48
static struct __attribute__((packed)) { int32_t key; uint8_t visits; }
    s_wk_seen[WK_SEEN_N];                   /* packed: snapshot bytes */
_Static_assert(sizeof(s_wk_seen) == 5 * WK_SEEN_N, "seen ring: packed");
static uint8_t s_wk_seen_wr;

/* ============= THE ORACLE: state-hash ladder =============
   O(1) detection of ANY sim divergence at exact-step
   granularity - it audits the fields nobody promises. The
   hash walks a CANONICAL FIELD MANIFEST (never raw struct
   bytes: padding is nondeterminism bait). core = full pose +
   One-Camera double, STRICT; soft = the seen/visits ring,
   documented-unsynced, reported inside confessions only so
   the oracle never cries wolf. Rungs every 32 steps; the
   fleet conductor publishes as reference model; followers
   judge banked rungs against their own cached rungs at EQUAL
   step, epoch-keyed by anchor byte, silent during replay. */
static double s_cam_acc;      /* tentative: defined with the
                                 camera statics below; the oracle
                                 reads it from up here */
static uint64_t s_or_h[8]; static uint16_t s_or_hs[8];
static uint32_t s_or_step[8]; static uint8_t s_or_a8[8];
static int s_or_wr; static uint32_t s_or_ok;
static struct { uint32_t step; uint64_t h; uint16_t hs;
                uint8_t a8; uint8_t valid; } s_orx[4];
static uint64_t or_fnv(const void *p, int n, uint64_t h)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) { h ^= *b++; h *= 0x100000001b3ULL; }
    return h;
}
static void wk_oracle_hash(uint64_t *core, uint16_t *soft)
{
    uint64_t h = 0xcbf29ce484222325ULL; uint32_t t;
    memcpy(&t, &s_wk.x, 4);   h = or_fnv(&t, 4, h);
    memcpy(&t, &s_wk.y, 4);   h = or_fnv(&t, 4, h);
    memcpy(&t, &s_wk.vx, 4);  h = or_fnv(&t, 4, h);
    memcpy(&t, &s_wk.vy, 4);  h = or_fnv(&t, 4, h);
    memcpy(&t, &s_wk.spd, 4); h = or_fnv(&t, 4, h);
    memcpy(&t, &s_wk.tgt, 4); h = or_fnv(&t, 4, h);
    uint8_t s8[8] = { (uint8_t)s_wk.st, (uint8_t)s_wk.dir,
                      (uint8_t)s_wk.sdir, (uint8_t)s_wk.phase,
                      s_wk.turn_cd, s_wk.fresh,
                      (uint8_t)(s_wk.timer & 0xFF),
                      (uint8_t)(s_wk.timer >> 8) };
    h = or_fnv(s8, 8, h);
    uint64_t cb; memcpy(&cb, &s_cam_acc, 8);
    h = or_fnv(&cb, 8, h);
    *core = h;
    uint64_t hh = or_fnv(s_wk_seen, (int)sizeof(s_wk_seen),
                         0xcbf29ce484222325ULL);
    hh = or_fnv(&s_wk_seen_wr, 1, hh);
    *soft = (uint16_t)(hh ^ (hh >> 16) ^ (hh >> 32) ^ (hh >> 48));
}
static void wk_oracle_judge(int i)
{
    for (int q = 0; q < 8; q++) {
        if (s_or_step[q] != s_orx[i].step ||
            s_or_a8[q] != s_orx[i].a8) continue;
        if (s_or_h[q] == s_orx[i].h) { s_or_ok++; }
        else {
            whm_ltsf("walker: ORACLE DIVERGENCE @%lu core "
                     "%016llx vs %016llx soft %04x vs %04x "
                     "now{x=%.2f y=%.2f vx=%.2f vy=%.2f "
                     "spd=%.2f tgt=%.1f st=%d dir=%d sd=%d "
                     "ph=%d cd=%d fr=%d tm=%d cam=%.2f}\n",
                     (unsigned long)s_orx[i].step,
                     (unsigned long long)s_or_h[q],
                     (unsigned long long)s_orx[i].h,
                     (unsigned)s_or_hs[q], (unsigned)s_orx[i].hs,
                     s_wk.x, s_wk.y, s_wk.vx, s_wk.vy, s_wk.spd,
                     s_wk.tgt, (int)s_wk.st, (int)s_wk.dir,
                     (int)s_wk.sdir, (int)s_wk.phase,
                     (int)s_wk.turn_cd, (int)s_wk.fresh,
                     (int)s_wk.timer, (float)s_cam_acc);
        }
        s_orx[i].valid = 0; return;
    }
}
/* a re-run (rollback / WORLD) rewrote a rung: keep the ladder true */
static void wk_oracle_rung_fix(void)
{
    for (int q = 0; q < 8; q++)
        if (s_or_step[q] == s_wk_steps &&
            s_or_a8[q] == (uint8_t)s_wk_anchor) {
            wk_oracle_hash(&s_or_h[q], &s_or_hs[q]);
            return;
        }
}
void whm_ui_oracle_rx(uint32_t step, uint8_t a8, uint64_t h,
                      uint16_t hs)
{
    if (s_w_n <= 1) return;
    int sl2 = -1; uint32_t old2 = 0xFFFFFFFFu; int oi2 = 0;
    for (int i = 0; i < 4; i++) {
        if (s_orx[i].valid && s_orx[i].step == step &&
            s_orx[i].a8 == a8) { sl2 = i; break; }
        if (sl2 < 0 && !s_orx[i].valid) sl2 = i;
        if (s_orx[i].valid && s_orx[i].step < old2) {
            old2 = s_orx[i].step; oi2 = i;
        }
    }
    if (sl2 < 0) sl2 = oi2;
    s_orx[sl2].valid = 0;
    s_orx[sl2].step = step; s_orx[sl2].a8 = a8;
    s_orx[sl2].h = h; s_orx[sl2].hs = hs;
    __atomic_store_n(&s_orx[sl2].valid, 1, __ATOMIC_RELEASE);
    /* judged by the render task at its next rung (0.74.2): judging here,
       on the sync task, read rungs the render task was writing */
}
static uint8_t wk_visits(int32_t key)
{
    for (int i = 0; i < WK_SEEN_N; i++) {
        if (s_wk_seen[i].key == key) return s_wk_seen[i].visits;
    }
    return 0;
}

static void wk_mark(int32_t key)
{
    for (int i = 0; i < WK_SEEN_N; i++) {
        if (s_wk_seen[i].key == key) {
            if (s_wk_seen[i].visits < 250) s_wk_seen[i].visits++;
            return;
        }
    }
    uint8_t wr = (uint8_t)(s_wk_seen_wr % WK_SEEN_N);   /* never past
                                                         the ring */
    s_wk_seen[wr].key = key;
    s_wk_seen[wr].visits = 1;
    s_wk_seen_wr = (uint8_t)((wr + 1) % WK_SEEN_N);
}

static float wk_reward_plat(int32_t chunk, int k)
{
    static const float dec[4] = { 1.0f, 0.15f, 0.05f, 0.02f };
    uint8_t v = wk_visits(chunk * 8 + k);
    return dec[v > 3 ? 3 : v];
}

static float wk_reward_fun(int32_t key)   /* ladders + slides */
{
    static const float dec[3] = { 1.0f, 0.7f, 0.5f };
    uint8_t v = wk_visits(key);
    return dec[v > 2 ? 2 : v];
}

static const wchunk_t *wk_chunk(int32_t id);   /* defined below */

/* distance-weighted promise of fresh territory in one direction */
static float wk_scout(float x, int8_t dir)
{
    if (s_wk_pure) return 0.0f;      /* bisection: no reward pull */
    float score = 0.0f;
    int32_t id = wk_cid(x);
    for (int d = -2; d <= 2; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        for (int k = 0; k < c->np; k++) {
            float px = (float)c->p[k].x + (float)c->p[k].w * 0.5f;
            float dx = px - x;
            if ((dir > 0) != (dx > 0)) continue;
            float ad = fabsf(dx);
            if (ad > 90.0f || ad < 3.0f) continue;
            score += wk_reward_plat(id + d, k) / (1.0f + ad / 24.0f);
        }
    }
    return score;
}


static float wk_daylight_at(int64_t t);   /* defined below */
static float wk_synth_at(int64_t t);      /* defined below */

/* CANOPY eligibility - both pure f(chunk geometry) */
static bool wk_base_top(int fy)
{
    int32_t id = wk_cid(s_wk.x);
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        for (int k = 0; k < c->np; k++)
            if ((int)c->p[k].y < fy - 2) return false;
    }
    return true;                     /* nothing above: top level */
}
static bool wk_base_clear(float x0, int fy, int8_t dir)
{
    int32_t id = wk_cid(x0);
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        for (int k = 0; k < c->np; k++) {
            int py = (int)c->p[k].y;
            if (py <= fy + 1 || py >= WK_GROUND - 1) continue;
            float pl = (float)c->p[k].x - 3.0f;
            float pr = (float)(c->p[k].x + c->p[k].w) + 3.0f;
            float cl = dir > 0 ? x0 - 3.0f : x0 - 25.0f;
            float cr = dir > 0 ? x0 + 25.0f : x0 + 3.0f;
            if (pr > cl && pl < cr) return false;
        }
    }
    return true;                     /* empty air to the ground */
}

static uint32_t wk_rnd(uint32_t key)
{
    /* THE PURE STREAM (field: sims diverged at behavior scale -
       dx to -105, walker "appearing at the wrong times" - while
       terrain stayed perfect). The draw-COUNTER form was pure only
       if every replica consumed the same number of draws per step;
       any conditional draw (fresh-branches, probe loops, sandbox
       re-sims) shifted one unit's stream forever after, and the
       resulting SNAPs thrashed ownership, which changed the
       conditionals, which shifted the stream further - a feedback
       loop wearing a purity comment. Now the value depends on WHAT
       is being decided (anchor, step, per-site key), never on how
       many decisions came before. Identical on every replica by
       construction - for real this time. */
    return wk_h((uint32_t)(s_wk_anchor & 0xffffffff)
                ^ s_wk_steps * 2654435761u
                ^ key * 0x9E3779B9u);
}

static uint32_t wk_h(uint32_t v)
{
    v ^= v >> 16; v *= 0x7feb352du;
    v ^= v >> 15; v *= 0x846ca68bu;
    v ^= v >> 16;
    return v ? v : 1;
}

static const wchunk_t *wk_chunk(int32_t id)
{
    /* NYE plaza: this window is open ground - no platforms, no
       houses; poles and lights are drawn by wk_nye_scene */
    int slot = (int)(((uint32_t)id) % 6u);
    wchunk_t *c = &s_wch[slot];
    if (wk_nye_window(id)) {
        memset(c, 0, sizeof(*c));
        c->id = id;
        c->house_x = WK_NOHOUSE;  /* 0 is a real (relative) x now */
        return c;                 /* open ground under the party */
    }
    if (c->id == id && c->np) return c;
    uint32_t r = wk_h((uint32_t)id * 2654435761u + 0xB16B00B5u);
    c->id = id;
    int32_t base = wk_cbase(id);        /* relative (FS-11) */
    c->np = (uint8_t)(3 + (r % 3));       /* 3-5: denser, taller */
    for (int k = 0; k < c->np; k++) {
        r = wk_h(r);
        c->p[k].w = (uint8_t)(14 + (r % 20));
        c->p[k].x = base + (int32_t)(wk_h(r + 7) %
                                     (uint32_t)(64 - c->p[k].w));
        c->p[k].y = (uint8_t)(12 + (wk_h(r + 13) % 34));
    }
    /* ground gap (jump's raison d'etre) - bridged 60% of the time */
    uint32_t gr = wk_h((uint32_t)id * 977u + 5u);
    if ((gr & 3) == 0) {
        c->gap_w = (uint8_t)(10 + (gr >> 4) % 5);
        c->gap_x = base + 8 + (int32_t)((gr >> 8) %
                                        (uint32_t)(48 - c->gap_w));
        c->bridged = ((gr >> 2) % 5) < 3;
    } else {
        c->gap_w = 0;
        c->bridged = false;
    }
    /* a house, sometimes (scenery; he strolls in front) */
    uint32_t hr = wk_h((uint32_t)id * 31337u);
    c->house_x = ((hr & 3) == 1)
        ? base + 4 + (int32_t)((hr >> 4) % 44) : WK_NOHOUSE;
    if (c->house_x != WK_NOHOUSE && c->gap_w &&
        c->house_x + 14 > c->gap_x &&
        c->house_x < c->gap_x + c->gap_w + 2) {
        c->house_x = WK_NOHOUSE;          /* no houses over pits */
    }
    /* ladders + slides; ladder FEET must rest on something */
    c->nl = 0;
    c->ns = 0;
    for (int k = 0; k < c->np; k++) {
        uint8_t below = WK_GROUND;
        int m_best = -1;
        for (int m = 0; m < c->np; m++) {
            if (m == k) continue;
            if (c->p[m].y > c->p[k].y &&
                c->p[m].x < c->p[k].x + c->p[k].w &&
                c->p[m].x + c->p[m].w > c->p[k].x &&
                c->p[m].y < below) {
                below = c->p[m].y;
                m_best = m;
            }
        }
        int gap = (int)below - (int)c->p[k].y;
        if (gap > WK_REACH && c->nl < 3) {
            wlad_t *L = &c->l[c->nl];
            int32_t lo = c->p[k].x + 2, hi = c->p[k].x + c->p[k].w - 2;
            if (m_best >= 0) {            /* intersect both spans */
                int32_t lo2 = c->p[m_best].x + 1;
                int32_t hi2 = c->p[m_best].x + c->p[m_best].w - 1;
                if (lo2 > lo) lo = lo2;
                if (hi2 < hi) hi = hi2;
            }
            if (hi - lo < 3 && m_best >= 0) {
                below = WK_GROUND;        /* fall back: rest on ground */
                lo = c->p[k].x + 2;
                hi = c->p[k].x + c->p[k].w - 2;
            }
            if (hi > lo) {
                L->x = lo + (int32_t)(wk_h((uint32_t)(id + k)) %
                                      (uint32_t)(hi - lo));
                L->ytop = c->p[k].y;
                L->ybot = below;
                c->nl++;
            }
        } else if (gap > 12 && c->ns < 2 &&
                   (wk_h((uint32_t)(id * 5 + k)) & 3) == 0) {
            wsli_t *S = &c->s[c->ns++]; /* wheee */
            S->dir = (wk_h((uint32_t)(id + 99 + k)) & 1) ? 1 : -1;
            S->x = S->dir > 0 ? c->p[k].x + c->p[k].w - 1 : c->p[k].x;
            S->ytop = c->p[k].y;
            S->ybot = below;
        }
    }
    return c;
}

static bool wk_in_open_gap(float x)
{
    int32_t id = wk_cid(x);
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        if (c->gap_w && !c->bridged &&
            x >= (float)c->gap_x && x < (float)(c->gap_x + c->gap_w)) {
            return true;
        }
    }
    return false;
}

/* PLATFORM HOPS (owner): scan for a landing platform across the
   gap in the walking direction. Physics-bounded: with vy0=-1.5
   and G=0.2, airtime is 15 steps; reach caps at 19 px - he never
   attempts what he cannot make. Pure f(chunks, x, dir). */
static int wk_hop_scan(float x, int fy, int dir)
{
    int32_t rid = wk_cid(x + 250.0f);
    int best = -1;
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(rid + d);
        for (int k = 0; k < c->np; k++) {
            int py = (int)c->p[k].y;
            if (py < fy - 5 || py > fy + 3) continue;
            float lead = dir > 0 ? (float)c->p[k].x
                       : (float)(c->p[k].x + c->p[k].w);
            float gap = dir > 0 ? lead - x : x - lead;
            if (gap < 5.0f || gap > 19.0f) continue;
            if (best < 0 || (int)gap < best) best = (int)gap;
        }
    }
    return best;
}

static bool wk_support(float x, int footy)
{
    if (footy >= WK_GROUND) return !wk_in_open_gap(x);
    int32_t id = wk_cid(x);
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        for (int k = 0; k < c->np; k++) {
            if (footy == c->p[k].y && x >= (float)c->p[k].x - 1.0f &&
                x <= (float)(c->p[k].x + c->p[k].w)) {
                return true;
            }
        }
    }
    return false;
}

static const wlad_t *wk_ladder_at(float x, int footy, bool from_top)
{
    int32_t id = wk_cid(x);
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        for (int k = 0; k < c->nl; k++) {
            if (fabsf(x - (float)c->l[k].x) > 1.2f) continue;
            if (!from_top && footy == c->l[k].ybot) return &c->l[k];
            if (from_top && footy == c->l[k].ytop) return &c->l[k];
        }
    }
    return NULL;
}

static const wsli_t *wk_slide_at(float x, int footy)
{
    int32_t id = wk_cid(x);
    for (int d = -1; d <= 1; d++) {
        const wchunk_t *c = wk_chunk(id + d);
        for (int k = 0; k < c->ns; k++) {
            if (footy == c->s[k].ytop &&
                fabsf(x - (float)c->s[k].x) < 1.2f) {
                return &c->s[k];
            }
        }
    }
    return NULL;
}

/* SPLIT-CLOCK CAMERA: the naive integrator broke on mixed time
 * bases - wrap logic calls wk_cam(ts) with a SAVED stamp while the
 * render uses frame-grid t, and a stateful cam walked BACKWARD on
 * every negative delta (net scroll ~ zero). Fix: ONE blessed
 * advancer, ticked once per frame; wk_cam() is a pure reader that
 * ignores its argument, so no caller can corrupt state. */
static double s_cam_acc = -1.0;
static float s_scr_from = 1.0f, s_scr_to = 1.0f;
static uint32_t s_scr_step;
static float wk_scroll_at(uint32_t st);
static void wk_cam_tick(int64_t t)
{
    (void)t;   /* ONE CAMERA: the frame-side integrator is gone.
                  The camera is pure f(anchor, step) - origin set
                  at every (re)anchor, advanced ONLY inside the
                  step loop by wk_cam_sync. Two integrators once
                  disagreed by 4.3 px after a rewind reintegrated
                  history against the NEW window's scroll profile;
                  now there is nothing left to disagree. */
}
static float wk_cam(int64_t t)
{
    (void)t;
    return (float)s_cam_acc;
}
/* the camera on the ABSOLUTE world (FS-11): for the wire, the readouts
   and the parallax layers, which were drawn against it all along */
static double wk_cam_abs(void) { return (double)s_org_abs + s_cam_acc; }

void whm_ui_walk_status(uint32_t *step, int *own, float *cam2,
                        float *x2)
{
    *step = s_wk_steps;
    *own = wk_i_own() ? 1 : 0;
    *cam2 = (float)wk_cam_abs();
    *x2 = s_wk.x;
}

void whm_ui_scroll_q8(uint8_t *now8, uint8_t *tgt8)
{
    float nw = wk_scroll_at(s_wk_steps);
    *now8 = (uint8_t)(nw * 256.0f > 255.0f ? 255 : nw * 256.0f);
    *tgt8 = (uint8_t)(s_scr_to * 256.0f > 255.0f ? 255
                                                 : s_scr_to * 256.0f);
}

/* THE CAMERA BELT (0.74.0 - 0.74.1), RETIRED (0.74.2). The type-10
   camera corrected a follower whose camera had drifted from the owner's
   by more than 1.5 px - and only that: the correction came from a float
   (0.25 px coarse on a 92-day router), anything under the dead band was
   left alone, and the scroll ramp that caused the drift was never fixed,
   so the 0.74.0 review left two panels a column apart in 26-86% of frames
   after a single correction. The WORLD packet now carries the camera, its
   progress mark and the ramp exactly; type 10 is for the viewers. */
void whm_ui_cam_set(int64_t anchor, uint32_t step, float c)
{
    (void)anchor; (void)step; (void)c;
}

static void wk_respawn(int64_t t, uint8_t n)
{
    /* THE COLD OPEN (field storm, pattern re-enter after 14 min on
       other screens): two roots, one point of cure.
       Root A - the spawn point WAS the bezel: cam + n*32 = the seam
       exactly for n=2; two cold sims argued over a walker standing
       on the property line. Spawn moves 16 px into strip 0.
       Root B - ownership state survived the invalidate haunted:
       rx_us from the previous session made t-rx_us ~ 840 s, so
       "owner silent" fired on frame ONE, both sides, before anyone
       could speak. The decree: every respawn resets the ownership
       book and crowns a deterministic cold-start owner - strip 0,
       always, by local law on every replica, zero wire. One frame
       later the Baton and the Edge Law govern as usual. */
    s_wko.owner = 0;
    s_wko.own_tsf = 1;               /* any real claim outranks */
    s_wko.rx_us = whm_wifi_tsf_now();   /* THE RIGHT CLOCK: the
        silence compare runs on the TSF timeline (t); seeding this
        from esp_timer made t - rx_us ~ 1e12 us and tripped "owner
        silent" on the first check after EVERY respawn - the Cold
        Open's courtesy window never existed. Field-caught by the
        UTC stamps: seize at +215 ms against a 2 s window. */
    s_wko.grace_until = 0;
    s_wko.ev_step = 0;
    s_wko.last_tx = 0;
    s_wko.burst = (s_w_idx == 0) ? 2 : 0;
    /* THE WHOLE WALKER (0.74.0, caught by the two-panel harness): the
       respawn set 11 of his 13 fields - tgt and sdir, and the campfire
       and hammock anchors below, survived from whatever this unit last
       ran. A panel re-entering mid-window (doctrine 14: "a resuming unit
       and a fresh one must rebuild identically") rebuilt a DIFFERENT
       walker - same pose on screen, an ORACLE DIVERGENCE every rung, and
       a fire already lit on one panel but not the other. Everything a
       step can read is now set here. */
    memset(&s_wk, 0, sizeof(s_wk));
    s_fire_x = 0.0f;
    s_fire_done = false;
    s_ham_ax = s_ham_bx = 0.0f;
    /* THE WINGS (rc6, THE CURTAIN): stage left, 12 px off the glass -
       the turn happens with him offstage, and he walks on (strip 0 owns
       him there by the Edge Law, as the Cold Open crowns it). Until rc6:
       cam + n*32 - 16, in plain sight, facing left */
    s_wk.x = wk_cam(t) - 12.0f;
    s_wk.y = WK_GROUND;
    s_wk.vy = 0;
    s_wk.vx = 0;
    s_wk.dir = 1;
    s_wk.st = WK_WALK;
    s_wk.phase = 0;
    s_wk.timer = 0;
    s_wk.turn_cd = 0;
    s_wk.spd = 0.75f;
    s_wk.fresh = 0;
    s_wk_steps = 0;
    memset(s_wk_seen, 0, sizeof(s_wk_seen));   /* fresh outlook */
    s_wk_seen_wr = 0;
    /* a fresh control block (0.74.0, B-11): USER mode's 'until' counts
       window steps - set near a window's end, it outlived the turn and
       he stayed user-driven. The replay re-applies this window's inputs
       from the (window-tagged) log. */
    memset(&s_wkc, 0, sizeof(s_wkc));
    s_wk_n_in = 0;
    s_wk_ripple_ts = 0;
    memset(&s_wks, 0, sizeof(s_wks));   /* a show is re-found by its step */
    s_fw_hold = false;
}

static int32_t s_wk_last_chunk = INT32_MIN;

/* SEVENTH - AND ARCHITECTURAL: three integrator repairs, three
   new leaks (starve on replay, starve on fast-forward, freeze in
   storms - the owner's cam= columns convicted each). Integration
   with guards is the wrong SHAPE: every execution path is another
   chance to skip or double-feed. The camera is now CLOSED-FORM:
   cam(step) = epoch_base + exact ramp-aware sum to step, rebased
   once per frame and on shared events (scroll targets, type-10
   snaps). It depends on WHICH STEP IT IS and on nothing else -
   no path can starve what no path feeds. */
static float wk_scroll_at(uint32_t st)
{
    if (s_scr_to == s_scr_from || st <= s_scr_step)
        return st <= s_scr_step ? s_scr_from : s_scr_to;
    float span = fabsf(s_scr_to - s_scr_from) * 30.0f; /* 1.0x/s */
    float f = (float)(st - s_scr_step) / span;
    if (f >= 1.0f) return s_scr_to;
    return s_scr_from + (s_scr_to - s_scr_from) * f;
}

static void wk_scroll_target(float v)
{
    s_scr_from = wk_scroll_at(s_wk_steps);
    s_scr_to = v;
    s_scr_step = s_wk_steps;
}

/* THE EDGE LAW (owner's spec, verbatim in mechanism): the walker
   is owned by the panel he is ON; by the PREVIOUS panel while
   still inside the edge band (interior deadband, tier 2); and by
   the CLOSEST panel when completely off-world. Pure f(x, cam, n) -
   identical on every replica. */
static int wk_own_strip(float x, float cam2, int n)
{
    float sx = x - cam2;
    if (sx < 0.0f) return 0;               /* off-left: strip 0 */
    if (sx >= (float)n * 64.0f) return n - 1; /* off-right: last */
    return (int)(sx / 64.0f);
}

/* the camera's per-window progress mark - FILE scope (0.74.0) so the
   shadow sim can save and restore it: a function-static mark left at the
   shadow's future step made the next live call see the counter run
   backwards, take it for a window turn, and re-sum from step 0 */
static uint32_t s_cam_done;

/* THE WORLD (0.74.2): everything one step of the sim reads and writes
   that outlives the step, in one packed, padding-free record. The shadow
   sim saves and restores it, the rollback ring keeps one per step, and
   the owner's WORLD packet carries it byte for byte - so "two panels
   agree" is memcmp. tools/gates/walker_shadow_check.py proves every
   static that wk_advance_one() can write is in here (or a pure cache, or
   bookkeeping written only outside the shadow). */
typedef struct __attribute__((packed)) {
    double cam;                  /* s_cam_acc: the relative camera */
    int64_t ripple_ts;
    __typeof__(s_wk) wk;
    __typeof__(s_wkc) wkc;
    uint32_t steps;
    int32_t last_chunk;
    uint32_t cam_done;
    float scroll;                /* s_wk_scroll readout */
    float scr_from, scr_to;      /* the scroll ramp (FS-4) */
    uint32_t scr_step;
    float fire_x, ham_ax, ham_bx;
    uint8_t fire_done, fw_hold, pure, seen_wr;
    uint8_t egg;                 /* s_wk_egg (0.74.2) */
    uint16_t n_in;               /* inputs applied this window */
    float spd_user;              /* the speed the user set (act 6) */
    __typeof__(s_wks) wks;       /* the running show (FS-8) */
    __typeof__(s_wk_seen) seen;
} wk_world_t;

static void wk_world_save(wk_world_t *w)
{
    memset(w, 0, sizeof(*w));
    w->cam = s_cam_acc;
    w->ripple_ts = s_wk_ripple_ts;
    w->wk = s_wk;
    w->wkc = s_wkc;
    w->steps = s_wk_steps;
    w->last_chunk = s_wk_last_chunk;
    w->cam_done = s_cam_done;
    w->scroll = s_wk_scroll;
    w->scr_from = s_scr_from;
    w->scr_to = s_scr_to;
    w->scr_step = s_scr_step;
    w->fire_x = s_fire_x;
    w->ham_ax = s_ham_ax;
    w->ham_bx = s_ham_bx;
    w->fire_done = s_fire_done ? 1 : 0;
    w->fw_hold = s_fw_hold ? 1 : 0;
    w->pure = s_wk_pure ? 1 : 0;
    w->seen_wr = s_wk_seen_wr;
    w->egg = s_wk_egg;
    w->n_in = s_wk_n_in;
    w->spd_user = s_spd_user;
    w->wks = s_wks;
    memcpy(w->seen, s_wk_seen, sizeof(s_wk_seen));
}

static void wk_world_load(const wk_world_t *w)
{
    s_cam_acc = w->cam;
    s_wk_ripple_ts = w->ripple_ts;
    s_wk = w->wk;
    s_wkc = w->wkc;
    s_wk_steps = w->steps;
    s_wk_last_chunk = w->last_chunk;
    s_cam_done = w->cam_done;
    s_wk_scroll = w->scroll;
    s_scr_from = w->scr_from;
    s_scr_to = w->scr_to;
    s_scr_step = w->scr_step;
    s_fire_x = w->fire_x;
    s_ham_ax = w->ham_ax;
    s_ham_bx = w->ham_bx;
    s_fire_done = w->fire_done != 0;
    s_fw_hold = w->fw_hold != 0;
    s_wk_pure = w->pure != 0;
    s_wk_seen_wr = w->seen_wr;
    s_wk_egg = w->egg;
    s_wk_n_in = w->n_in;
    s_spd_user = w->spd_user;
    s_wks = w->wks;
    memcpy(s_wk_seen, w->seen, sizeof(s_wk_seen));
}

/* A FOREIGN WORLD AT THE DOOR (0.74.2, the 0.74.2 review's #2): a WORLD
   packet is adopted byte for byte, so every field that indexes, bounds a
   loop or picks a branch must be a value this sim can produce. One forged
   packet with seen_wr = 200 wrote past s_wk_seen into the input log. The
   floats must be finite and on the glass's scale (a NaN pose turns into
   chunk ids and draw coordinates). */
static bool wk_world_sane(const wk_world_t *w)
{
    if (w->seen_wr >= WK_SEEN_N || w->wk.st >= WK_NSTATES ||
        w->wk.dir < -1 || w->wk.dir > 1 ||
        w->wk.sdir < -1 || w->wk.sdir > 1 ||
        w->wkc.mode > 1 || w->wks.kind > WKS_NYE ||
        w->fire_done > 1 || w->fw_hold > 1 || w->pure > 1 || w->egg > 3)
        return false;
    const float f[] = { w->wk.x, w->wk.y, w->wk.vy, w->wk.vx, w->wk.tgt,
                        w->wk.spd, w->wkc.seekx, w->scroll, w->scr_from,
                        w->scr_to, w->fire_x, w->ham_ax, w->ham_bx,
                        w->spd_user, w->wks.scene_x0 };
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++)
        if (!isfinite(f[i]) || fabsf(f[i]) > 1.0e7f) return false;
    double cam = w->cam;
    return isfinite(cam) && fabs(cam) < 1.0e9;
}

EXT_RAM_BSS_ATTR static wk_world_t s_wk_shadow_sv;   /* the shadow's saved
                                                     present (PSRAM) */

/* THE GLIDE (0.74.2-rc7; the owner, 18:27: "the whole scene jerked and
   reset like the cameras moved suddenly"). The curtain (rc6) takes him off
   the glass before every turn, but the land and the sky still jumped
   wherever this window's camera ended short of (or past) the next one's
   start: the nightly show holds the world still for its own show - 47 px
   short at the turn after it - New Year's 872.5 px, and a walk speed
   other than 1.0 its difference over the window (0.5x: 300 px). Now, in a
   window's last 3.5 s (the stage is empty: the curtain empties it at
   least 4 s before any turn), the camera glides onto the next window's
   start: each step closes an even share of what is left to close, so its
   last step lands on it - 47 px at 13 px/s, New Year's at ~250 px/s, at
   most 300 px/s (10 px a step: 1,060 px over the 3.5 s; a gap beyond
   that, from a walk speed below -0.77, still jumps by the rest: at -2,
   740 px). He is carried along: his x moves with the camera, so the glide
   never brings him back into view. Exempt as the curtain is: a show.
   (rc9) Not USER mode any more: the curtain's exit now wins over a walker
   the user is driving (wk_curtain), so the stage is empty for the glide
   whoever has him - until rc9 a 'walk' input in the last 3.5 s stood the
   glide down and that turn jumped (83.8 px on the rc8 harness). Pure
   f(step, the world, the sky clock), as the curtain is: the camera and his
   x are both in the world. */
#define WK_GLIDE_US  3500000LL
#define WK_GLIDE_MAX 10.0
static int64_t wk_end_ui(int64_t a);
static double wk_cam_glide(uint32_t k)
{
    if (s_wk_anchor < 0 || s_wks.kind || s_fw_hold)
        return 0.0;
    /* no window ends before its own 600 s: most steps stop here */
    if ((int64_t)k * WK_TICK_US + WK_GLIDE_US + WK_TICK_US < WK_ANCHOR_US)
        return 0.0;
    /* the window's last step: its last counter (wk_last_counter), with
       its end on the render task's sky copies, as the curtain reads it
       (the sim reads only those). Step k's camera is added as counter k
       runs (wk_advance_one), so the camera after the last counter is the
       last this window shows - the first glide (rc7's first build) aimed
       one step further, at a step no window runs, and New Year's turn
       still jumped 8.3 px (caught by the curtain's land check) */
    int64_t span_us = wk_end_ui(s_wk_anchor) - s_wk_anchor * WK_ANCHOR_US;
    uint32_t last = (uint32_t)((span_us + WK_TICK_US - 1) / WK_TICK_US) - 2u;
    uint32_t span = (uint32_t)(WK_GLIDE_US / WK_TICK_US);
    if (k > last || k + span <= last) return 0.0;
    /* where it lands: the camera had it run at 1.0 the whole window - the
       next window's start, less the 33-66 ms from this last counter to
       that window's first (sub-pixel; every turn has it: the camera keeps
       its pace across the turn). What the steps after this one add, at
       the scroll they will run at, comes off first */
    double target = (double)last * WK_CAM_PX;
    double ahead = 0.0;
    for (uint32_t j = k + 1u; j <= last; j++)
        ahead += (double)wk_scroll_at(j);
    double e = (target - s_cam_acc - WK_CAM_PX * ahead) /
               (double)(last - k + 1u);
    if (fabs(e) < 1e-6) return 0.0;      /* on course (a 1.0 window: the
                                            sum's rounding, ~1e-12) */
    return e > WK_GLIDE_MAX ? WK_GLIDE_MAX :
           e < -WK_GLIDE_MAX ? -WK_GLIDE_MAX : e;
}

static void wk_cam_sync(void)
{
    /* ONE CAMERA, per-step and pure: advance only for steps this
       sim actually executed, from a per-window progress mark that
       resets when the step counter does. Every replica adds the
       identical sum in the identical order - by construction. */
    if (s_wk_steps < s_cam_done) s_cam_done = 0;   /* window turned */
    for (uint32_t s = s_cam_done; s < s_wk_steps; s++) {
        s_cam_acc += WK_CAM_PX *
                     (double)wk_scroll_at(s + 1);
        double g = wk_cam_glide(s + 1);            /* (rc7) THE GLIDE */
        if (g != 0.0) {
            s_cam_acc += g;
            s_wk.x += (float)g;                    /* he rides along */
        }
    }
    s_cam_done = s_wk_steps;
    s_wk_scroll = wk_scroll_at(s_wk_steps);
}

static void wk_step(int64_t t, uint8_t n);

/* ONE STEP, ONE DEFINITION (0.74.0, the architecture review's FS-1): the
   live loop and the owner's shadow sim both advance the world ONLY through
   this - the bezel cling, the step, the camera - with the counter at S and
   ts = anchor + (S+1)*tick. The shadow used to increment first and step
   second: every promise carried one step less than its label, so followers
   drew the walker 33 ms (~0.6 px) behind the owner, permanently, and the
   two halves of his sprite at the bezel came from different steps. It also
   drew wk_rnd() and applied stamped inputs one step early, skipped the
   cling, and integrated the camera with a different constant. */
static void wk_advance_one(int64_t ts, uint8_t n)
{
    if (s_wk.st == WK_SHIMMY) {        /* cling to the left bezel */
        s_wk.x = wk_cam(ts) + 2.0f;
        s_wk.tgt = wk_cam(ts) + (float)n * 64.0f;  /* right edge */
    }
    wk_step(ts, n);
    wk_cam_sync();                     /* exact to this step */
}

/* ---- THE PAST, KEPT (0.74.2): rollback and exact healing -------------
   Every panel keeps the last WKR_N worlds (one per step, saved before the
   step runs). Two things rewrite the past from there:
   - an input that arrives after its step already ran (the 0.74.0 "late
     path" applied it a step or more late - on THIS panel only, so the
     panels then held different worlds): the panel reloads the world at
     the input's step and re-runs to now, the input in its place;
   - the owner's WORLD packet: the owner's complete world at a step. A
     follower compares it with its own world at that step, byte for byte,
     and on any difference adopts it and re-runs to now. Nothing is ever
     corrected by a delta or a threshold again.
   Re-running is quiet (s_wk_replaying): no keyframe, no oracle, no WORLD,
   no console line; an input applied for the first time still acks. */
#define WKR_N 64                              /* 2.1 s of steps */
EXT_RAM_BSS_ATTR static wk_world_t s_wkr[WKR_N];
EXT_RAM_BSS_ATTR static int64_t s_wkr_an[WKR_N];   /* the window of each */
static uint32_t s_wk_rollbacks, s_wk_resyncs, s_wk_wld_ok, s_wk_wld_defer,
                s_wk_wld_stale, s_wk_wld_bad;
static void wk_ring_put(void)
{
    int i = (int)(s_wk_steps % WKR_N);
    wk_world_save(&s_wkr[i]);
    s_wkr_an[i] = s_wk_anchor;
}
static const wk_world_t *wk_ring_get(uint32_t st)
{
    int i = (int)(st % WKR_N);
    if (s_wkr_an[i] != s_wk_anchor || s_wkr[i].steps != st) return NULL;
    return &s_wkr[i];
}
static void wk_oracle_rung_fix(void);
/* re-run from the world now loaded (state s_wk_steps) up to state 'to' */
static void wk_resim(uint32_t to, uint8_t n)
{
    bool rp = s_wk_replaying;
    s_wk_replaying = true;
    while (s_wk_steps < to) {
        int64_t ts = s_wk_anchor * WK_ANCHOR_US +
                     (int64_t)(s_wk_steps + 1) * WK_TICK_US;
        wk_ring_put();
        wk_advance_one(ts, n);
        if ((s_wk_steps % 32u) == 0u) wk_oracle_rung_fix();
        s_wk_steps++;
    }
    s_wk_replaying = rp;
}
/* an input whose step this sim already ran: back to that step */
static bool wk_rollback(uint8_t n)
{
    uint32_t s0 = UINT32_MAX;
    for (int ii = 0; ii < WKI_N; ii++) {
        if (s_wki[ii].valid && !s_wki[ii].done &&
            s_wki[ii].anchor == s_wk_anchor &&
            s_wki[ii].step < s_wk_steps && s_wki[ii].step < s0)
            s0 = s_wki[ii].step;
    }
    if (s0 == UINT32_MAX) return false;
    const wk_world_t *w = wk_ring_get(s0);
    if (!w) return false;                     /* past the horizon */
    uint32_t to = s_wk_steps;
    wk_world_load(w);
    wk_resim(to, n);
    s_wk_rollbacks++;
    return true;
}

/* the owner's WORLD, posted by the sync task (seqlock: one writer) */
EXT_RAM_BSS_ATTR static struct {
    volatile uint32_t seq;
    int64_t anchor;
    uint8_t owner;
    uint16_t n_in;
    wk_world_t w;
} s_wldx;
static uint32_t s_wldx_done;
EXT_RAM_BSS_ATTR static struct { int64_t anchor; uint8_t owner;
                uint16_t n_in; bool on; wk_world_t w; } s_wld_in;
                                              /* taken, waiting its step */
static bool s_wk_world_poke;                  /* owner: send one now */
static int64_t s_wki_last_rx;                 /* TSF of the newest input */

void whm_ui_world_rx(int64_t anchor, uint8_t owner, uint16_t n_in,
                     const void *w, uint16_t len)
{
    if (len != sizeof(wk_world_t)) return;    /* another layout: ignore */
    uint32_t q = s_wldx.seq + 1u;
    __atomic_store_n(&s_wldx.seq, q, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_wldx.anchor = anchor;
    s_wldx.owner = owner;
    s_wldx.n_in = n_in;
    memcpy(&s_wldx.w, w, sizeof(wk_world_t));
    __atomic_store_n(&s_wldx.seq, q + 1u, __ATOMIC_RELEASE);
}

static void wk_world_take(void)
{
    uint32_t q = __atomic_load_n(&s_wldx.seq, __ATOMIC_ACQUIRE);
    if (q == s_wldx_done || (q & 1u)) return;
    s_wld_in.anchor = s_wldx.anchor;
    s_wld_in.owner = s_wldx.owner;
    s_wld_in.n_in = s_wldx.n_in;
    memcpy(&s_wld_in.w, &s_wldx.w, sizeof(wk_world_t));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s_wldx.seq, __ATOMIC_RELAXED) != q) return;
    s_wldx_done = q;
    s_wld_in.on = true;
}

/* render task, after the step loop: judge the owner's world at its step */
static void wk_world_judge(uint8_t n)
{
    wk_world_take();
    if (!s_wld_in.on) return;
    if (s_wld_in.anchor != s_wk_anchor || wk_i_own() ||
        s_wld_in.owner >= s_w_n ||
        (s_wko.owner != s_wld_in.owner && s_wko.owner != 0xFF)) {
        s_wld_in.on = false;                  /* not my world's owner */
        return;
    }
    uint32_t st = s_wld_in.w.steps;
    if (st > s_wk_steps) return;              /* ahead of me: wait */
    s_wld_in.on = false;
    if (!wk_world_sane(&s_wld_in.w)) {        /* never adopted (review #2) */
        s_wk_wld_bad++;
        static int64_t bad_say;
        int64_t up9 = esp_timer_get_time();
        if (!bad_say || up9 - bad_say > 10000000LL) {
            bad_say = up9;
            whm_ltsf("walker: a WORLD packet out of range - refused (%lu so "
                     "far)\n", (unsigned long)s_wk_wld_bad);
        }
        return;
    }
    EXT_RAM_BSS_ATTR static wk_world_t now9;
    const wk_world_t *mine;
    if (st == s_wk_steps) { wk_world_save(&now9); mine = &now9; }
    else mine = wk_ring_get(st);
    if (!mine) { s_wk_wld_stale++; return; }  /* older than my past */
    if (memcmp(mine, &s_wld_in.w, sizeof(wk_world_t)) == 0) {
        s_wk_wld_ok++;
        s_wk_synced = true;
        return;
    }
    /* I hold an input the owner hasn't applied yet (it is in flight):
       its next WORLD will carry it - don't throw mine away for ~2 s */
    int64_t now = whm_wifi_tsf_now();
    if (mine->n_in > s_wld_in.w.n_in && s_wki_last_rx > 0 &&
        now - s_wki_last_rx < (int64_t)WKR_N * WK_TICK_US) {
        s_wk_wld_defer++;
        return;
    }
    uint32_t to = s_wk_steps;
    wk_world_load(&s_wld_in.w);
    wk_resim(to, n);
    s_wk_resyncs++;
    s_wk_synced = true;
    whm_ltsf("walker: RESYNC @%lu - adopted the owner's world (%lu steps "
             "re-run)\n", (unsigned long)st, (unsigned long)(to - st));
}

/* the owner, after the step loop: its world every 16 steps, and at once
   after an input or a rewrite of the past */
static void wk_world_send(void)
{
    static uint32_t last;
    static int64_t last_an = -1;
    if (s_w_n <= 1 || !wk_i_own() || s_wk_replaying) return;
    if (!s_wk_world_poke && last_an == s_wk_anchor &&
        s_wk_steps / 16u == last / 16u) return;
    s_wk_world_poke = false;
    last = s_wk_steps;
    last_an = s_wk_anchor;
    EXT_RAM_BSS_ATTR static wk_world_t w9;
    wk_world_save(&w9);
    wp_enter(WP_TX);
    whm_sync_world_send(s_wk_anchor, s_w_idx, w9.n_in, &w9,
                        (uint16_t)sizeof(w9));
    wp_leave();
}

static void wk_show_eval(int64_t ts);         /* with the shows */
static int wk_curtain(int64_t ts, uint8_t n);  /* THE CURTAIN (rc6) */
/* the canonical input order: act, the argument's bits, the stamp */
static bool wk_in_less(int i, int j)
{
    if (s_wki[i].act != s_wki[j].act) return s_wki[i].act < s_wki[j].act;
    float fi = s_wki[i].arg, fj = s_wki[j].arg;
    uint32_t ai, aj;
    memcpy(&ai, &fi, 4);
    memcpy(&aj, &fj, 4);
    if (ai != aj) return ai < aj;
    return s_wki[i].stamp < s_wki[j].stamp;
}

/* THE CURTAIN: the way off - the edge he faces, unless the other one is
   nearer by WK_EXIT_HYST (decided at each step from where he is, and once
   he heads for the nearer edge it only gets nearer: it holds). sx: where
   he is on the glass (px from its left edge), gl: the glass's width */
static bool wk_exit_turn(float sx, float gl)
{
    float fwd = s_wk.dir > 0 ? gl + WK_OFFSTAGE - sx : sx + WK_OFFSTAGE;
    float back = s_wk.dir > 0 ? sx + WK_OFFSTAGE : gl + WK_OFFSTAGE - sx;
    return fwd > 0.0f && back + WK_EXIT_HYST < fwd;
}
/* THE STAGE (rc6): his walk when the stage is the point - off it as the
   curtain falls (exit), or on from the wings (any time he is off the
   glass: a respawn, a jump or a canopy that carried him off). A walk and
   the world's rules - nothing else is decided here */
static void wk_stage_walk(float sx, float gl, bool exit)
{
    if (exit) {
        if (wk_exit_turn(sx, gl)) s_wk.dir = (int8_t)-s_wk.dir;
        s_wk.spd = 0.75f;                 /* a brisk exit */
    } else {
        s_wk.dir = sx < 0.0f ? 1 : -1;    /* on, from the wings */
    }
    s_wk.x += (float)s_wk.dir * s_wk.spd;
    s_wk.phase++;
    if (s_wk.turn_cd) s_wk.turn_cd--;
    int fy = (int)lroundf(s_wk.y);
    if (fy >= WK_GROUND && wk_in_open_gap(s_wk.x + (float)s_wk.dir * 2.0f)) {
        s_wk.st = WK_CROUCH;              /* the long jump, as ever */
        s_wk.timer = 8;
    } else if (!wk_support(s_wk.x, fy)) {
        s_wk.st = WK_FALL;
        s_wk.vy = 0;
    }
}

static void wk_step(int64_t t, uint8_t n)
{
    uint8_t st_in = (uint8_t)s_wk.st;
    /* THE INPUTS OF THIS STEP, IN ONE ORDER ON EVERY PANEL (0.74.2): by
       act, then the argument's bits, then the stamp. They used to apply
       in log-slot order - each panel's log fills in its own arrival order
       - and the last one applied won: 'left' on one panel and 'right' on
       the other 50 ms apart left the two worlds apart for up to 17 s (the
       0.74.0 review's R2). At most 16 a step: the 16 first in this order,
       the same 16 everywhere. */
    int ord[16], no = 0;
    for (int ii = 0; ii < WKI_N; ii++) {
        if (!s_wki[ii].valid || s_wki[ii].step != s_wk_steps ||
            s_wki[ii].anchor != s_wk_anchor)
            continue;
        if (no == 16 && !wk_in_less(ii, ord[15])) continue;
        int j = no < 16 ? no++ : 15;
        while (j > 0 && wk_in_less(ii, ord[j - 1])) {
            ord[j] = ord[j - 1];
            j--;
        }
        ord[j] = ii;
    }
    for (int k = 0; k < no; k++) {
        int ii = ord[k];
        uint8_t a = s_wki[ii].act;
        s_wk_ripple_ts = t;                  /* ack ripple: world state */
        s_wk_n_in++;
        if (!s_wk_shadowing) {
            s_wk_world_poke = true;                  /* owner: tell */
        }
        if (!s_wk_shadowing && !s_wki[ii].done) {   /* FUTURES DON'T ACK
                                                (0.74.0, FS-7): the shadow
                                                applied an input steps
                                                early and 'walk lat' timed
                                                the shadow; a re-simulated
                                                past (0.74.2) acks once */
            extern void whm_sync_lat_apply(void);
            whm_sync_lat_apply();                    /* the input law's ring */
            s_wki[ii].done = 1;              /* the late path's ledger */
        }
        if (a == 6) {                        /* WORLD SPEED (FS-4): a step
                                                event like any other - it
                                                used to stamp the ramp at
                                                whatever step each unit's
                                                fleet task happened to see
                                                (R1: split for good) */
            s_spd_user = s_wki[ii].arg;
            wk_scroll_target(s_spd_user);
            continue;
        }
        if (a == 8) { s_wk_pure = s_wki[ii].arg != 0.0f; continue; }
        /* the owner's asks (0.74.2): one ask, one ride (or one door) -
           an ask that comes while he is already at it is the same ask */
        if (a == 9) {                                /* walk ride */
            if (s_wk.st != WK_RIDE) s_wk_egg |= 1;
            continue;
        }
        if (a == 10) {                               /* walk base */
            if (s_wk.st != WK_BASE) s_wk_egg |= 2;
            continue;
        }
        if (a == 7) continue;        /* a test show: the schedule holds it
                                        (wk_inputs_drain), the step only
                                        counts it - and a late one still
                                        re-runs the past from its step */
        if (a == 0) { s_wkc.mode = 0; }
        else if (a <= 5) {
            s_wkc.mode = 1;
            s_wkc.until = s_wki[ii].stamp + 300;
            if (a == 1) s_wkc.vx = -1;
            else if (a == 2) s_wkc.vx = 1;
            else if (a == 3) s_wkc.vx = 0;
            else if (a == 4) s_wkc.jump = 1;
            else if (a == 5) {           /* SEEK world-x: the visit
                                            verb - steer-to-edge is
                                            just an input. The x is
                                            the ABSOLUTE world's
                                            (FS-11): made relative
                                            here, the same on every
                                            panel */
                s_wkc.seek = 1;
                s_wkc.seekx = (float)((double)s_wki[ii].arg -
                                      (double)s_org_abs);
            }
            if (a != 5 && a != 4) s_wkc.seek = 0;
        }
    }
    if (s_wkc.mode == 1 && s_wk_steps >= s_wkc.until) {
        s_wkc.mode = 0;          /* shakes off, wanders again */
        s_wkc.jump = 0;
    }
    wk_show_eval(t);             /* the show takes the world (FS-8) */
    const int cur = wk_curtain(t, n);        /* THE CURTAIN (rc6) */
    /* STEP-TIME GENERATOR (doctrine 13): reward marks are a pure
       function of the trajectory - one mark per chunk ENTRY, inside
       the step, so a late entrant's replay produces the identical
       seen[] a continuous runner built. The 0.32.0 wall-clock beacon
       marks made replay != continuous: the -21px entry drift. */
    {
        int32_t ch = wk_cid(s_wk.x);
        if (ch != s_wk_last_chunk) {
            s_wk_last_chunk = ch;
            wk_mark(ch);
        }
    }
    #define WK_ST_TRACE()                                            \
        do { if (!s_wk_shadowing && (uint8_t)s_wk.st != st_in) {                        \
            s_wkh[s_wkh_w].step = s_wk_steps;                        \
            s_wkh[s_wkh_w].from = st_in;                             \
            s_wkh[s_wkh_w].to = (uint8_t)s_wk.st;                    \
            s_wkh_w = (uint8_t)((s_wkh_w + 1) % 8); } } while (0)
    float center = wk_cam(t) + (float)n * 32.0f;
    switch (s_wk.st) {
    case WK_WALK: {
        /* USER: instant heel-turn, autonomy suspended - (rc9) until the
           curtain's exit, which wins (wk_curtain): he walks off below */
        if (s_wkc.mode == 1 && cur != WK_CUR_EXIT) {
            if (s_wkc.seek) {
                float dx2 = s_wkc.seekx - s_wk.x;
                if (fabsf(dx2) < 1.0f) {
                    s_wkc.seek = 0;      /* arrived: stand */
                    s_wkc.vx = 0;
                } else {
                    s_wkc.vx = dx2 > 0 ? 1 : -1;
                }
            }
            if (s_wkc.vx) s_wk.dir = s_wkc.vx;
            if (s_wkc.vx) s_wk.x += (float)s_wk.dir * s_wk.spd;
            s_wk.phase++;
            int ufy = (int)lroundf(s_wk.y);
            /* THE GROUND STILL HOLDS HIM (0.74.2-rc5; the owner, 17:25:
               "he walked off a platform into mid air ... and didn't
               fall"). Since P1 this branch moved him and never asked what
               was under his feet: 'walk l' on a platform walked him off
               its end and on along the air, 22 px up, for as long as USER
               mode lasted (10 s after the last input). The user steers;
               the world's rules hold, and no autonomy draw is taken:
               - nothing under him: he falls, as off an edge on his own;
               - at an open gap's lip (on the ground, moving): the long
                 jump, as on his own - traversal guaranteed. 'walk to' a
                 point inside the gap stops him at its rim instead, and a
                 point short of the lip is reached first;
               - 'walk jump' winds up wherever something holds him - on a
                 platform too (it asked for ground level, and dropped a
                 press on a platform as if he were in the air). */
            bool held = wk_support(s_wk.x, ufy);
            bool lip = s_wkc.vx && ufy >= WK_GROUND &&
                       wk_in_open_gap(s_wk.x + (float)s_wk.dir * 2.0f);
            if (lip && s_wkc.seek) {
                if (wk_in_open_gap(s_wkc.seekx)) {
                    s_wkc.seek = 0;          /* asked into the gap: he */
                    s_wkc.vx = 0;            /* stands at its rim      */
                    lip = false;
                } else if ((s_wkc.seekx - s_wk.x) * (float)s_wk.dir <= 2.0f) {
                    lip = false;             /* he arrives first */
                }
            }
            if ((s_wkc.jump && held) || lip) {
                s_wk.st = WK_CROUCH;     /* the CHARGED long jump -
                                            user gets the good one */
                s_wk.timer = 8;
            } else if (!held) {
                s_wk.st = WK_FALL;       /* off the edge */
                s_wk.vy = 0;
            }
            s_wkc.jump = 0;              /* a press with nothing under
                                            him: consumed */
            break;
        }
        {   /* THE CURTAIN AND THE WINGS (rc6): off the glass as the window
               ends; on from the wings when off it at any other time */
            float sx = s_wk.x - wk_cam(t), gl = (float)n * 64.0f;
            if (cur == WK_CUR_EXIT || sx < 0.0f || sx > gl) {
                wk_stage_walk(sx, gl, cur == WK_CUR_EXIT);
                break;
            }
        }
        /* the wind-down (rc6): a stroll - nothing new begins */
        const bool fresh_ok = cur == WK_CUR_NONE;
        s_wk.x += (float)s_wk.dir * s_wk.spd;
        s_wk.phase++;
        if (s_wk.turn_cd) s_wk.turn_cd--;
        int fy = (int)lroundf(s_wk.y);
        /* an open gap lip DEMANDS the long jump (traversal guaranteed) */
        if (fy >= WK_GROUND &&
            wk_in_open_gap(s_wk.x + (float)s_wk.dir * 2.0f)) {
            s_wk.st = WK_CROUCH;
            s_wk.timer = 8;               /* wind-up */
            break;
        }
        const wlad_t *lu = wk_ladder_at(s_wk.x, fy, false);
        const wlad_t *ld = wk_ladder_at(s_wk.x, fy, true);
        const wsli_t *sl = wk_slide_at(s_wk.x, fy);
        uint32_t r = wk_rnd(0xA1u);
        if (sl && fresh_ok && (r % 100) <
            (uint32_t)(wk_reward_fun(0x20000000 ^ sl->x) * 45.0f)) {
            wk_mark(0x20000000 ^ sl->x);
            s_wk.st = WK_SLIDE;
            s_wk.sdir = sl->dir;
            s_wk.tgt = (float)sl->ybot;
            break;
        }
        /* 'walk base': up we go (in the wind-down the ask waits) */
        bool up_ask = (s_wk_egg & 2) != 0 && fresh_ok;
        if (lu && fresh_ok && (up_ask || (r % 100) <
            (uint32_t)(wk_reward_fun(0x40000000 ^ lu->x) * 60.0f))) {
            wk_mark(0x40000000 ^ lu->x);
            s_wk.st = WK_LADDER;
            s_wk.tgt = (float)lu->ytop;
            s_wk.fresh = 1;
            break;
        }
        if (ld && fresh_ok && !up_ask && (r % 100) <
            (uint32_t)(wk_reward_fun(0x40000000 ^ ld->x) * 30.0f)) {
            wk_mark(0x40000000 ^ ld->x);
            s_wk.st = WK_LADDER;
            s_wk.tgt = (float)ld->ybot;
            break;
        }
        int32_t id = wk_cid(s_wk.x);
        for (int d = -1; d <= 1 && s_wk.st == WK_WALK && fresh_ok; d++) {
            const wchunk_t *c = wk_chunk(id + d);
            for (int k = 0; k < c->np; k++) {
                float edge = s_wk.dir > 0
                    ? (float)c->p[k].x
                    : (float)(c->p[k].x + c->p[k].w);
                if (fabsf(s_wk.x - edge) < 1.0f &&
                    c->p[k].y < fy) {
                    int dh = fy - c->p[k].y;
                    float rw = wk_reward_plat(id + d, k);
                    uint32_t gate = up_ask ? 100u
                                           : (uint32_t)(rw * 90.0f) + 8;
                    if (dh <= 9 && (wk_rnd(0xB1u ^
                            (uint32_t)((id + d) * 8 + k)) % 100)
                            < gate) {
                        wk_mark((id + d) * 8 + k);
                        s_wk.fresh = rw > 0.8f;
                        s_wk.st = WK_JUMP;      /* quick HOP up */
                        s_wk.vy = -1.6f;
                        s_wk.vx = (float)s_wk.dir * 0.45f;
                    } else if (dh <= WK_REACH &&
                               (wk_rnd(0xB2u ^ (uint32_t)((id + d)
                                    * 8 + k)) % 100) < gate) {
                        wk_mark((id + d) * 8 + k);
                        s_wk.fresh = rw > 0.8f;
                        s_wk.st = WK_CLIMB;
                        s_wk.tgt = (float)c->p[k].y;
                    } else if (!s_wk.turn_cd) {
                        s_wk.st = WK_IDLE;      /* consider... */
                        s_wk.timer = 14;
                        s_wk.dir = -s_wk.dir;   /* ...then one turn */
                        s_wk.turn_cd = 60;
                    }
                    break;
                }
            }
        }
        if (s_wk.st != WK_WALK) break;
        if (!wk_support(s_wk.x, fy)) {
            /* PLATFORM EDGE (owner's fun details): sometimes LEAP
               to a reachable platform across the gap; sometimes a
               style-hop off the edge instead of the plain step;
               otherwise fall as ever. All pure f(state, rnd). */
            int hg = fy < WK_GROUND
                     ? wk_hop_scan(s_wk.x, fy, s_wk.dir) : -1;
            if (hg > 0 && (r % 3) != 0) {
                s_wk.st = WK_JUMP;
                s_wk.vy = -1.5f;
                s_wk.vx = (float)s_wk.dir *
                          ((float)hg + 2.0f) / 15.0f;
            } else if (fresh_ok && fy <= WK_GROUND - 26 &&
                       wk_base_clear(s_wk.x, fy, s_wk.dir) &&
                       (up_ask || (wk_base_top(fy) &&
                                   (wk_rnd(0xD1u) % 10) == 0))) {
                /* THE CANOPY: top level + clear air below - once
                   in a while (stateless rarity, no cooldown byte
                   to leak) he commits to the door. 'walk base'
                   (0.74.2) commits him at the first high edge with
                   clear air below, top level or not. 1 in 10 since
                   0.74.2 (the owner): precise motion reaches the
                   top-level edges less often than 0.74.0's 0.5 px
                   steps at a 92-day TSF did, and 1 in 12 fell from
                   ~1 per 6.3 h to ~1 per 7.7 h of walker. */
                s_wk_egg &= (uint8_t)~2u;
                s_wk.st = WK_BASE;
                s_wk.phase = 0;
                s_wk.timer = 0;
                s_wk.vy = -0.6f;
                s_wk.vx = (float)s_wk.dir * 0.55f;
            } else if (fy < WK_GROUND && (r % 5) == 0) {
                s_wk.st = WK_JUMP;         /* style hop-off */
                s_wk.vy = -1.0f;
                s_wk.vx = (float)s_wk.dir * 0.7f;
            } else {
                s_wk.st = WK_FALL;
                s_wk.vy = 0;
            }
            break;
        }
        if (wk_daylight_at(t) > 0.5f) s_fire_done = false;
        float off = s_wk.x - center;
        bool away = (off > 0 && s_wk.dir > 0) ||
                    (off < 0 && s_wk.dir < 0);
        if (fabsf(off) > 60.0f && away && !s_wk.turn_cd) {
            s_wk.dir = off > 0 ? -1 : 1;   /* leash, once, latched */
            s_wk.turn_cd = 50;
        } else if (fresh_ok && fy >= WK_GROUND &&
                   ((s_wk_egg & 1) ||
                    (!s_wk.turn_cd && !s_wk_pure && r % 2400 == 41 &&
                     wk_synth_at(t) > 0.5f))) {
            /* THE NIGHT RIDE (0.74.2, the owner's egg): now and then
               under the synth sky - about every 15 minutes of it -
               or when 'walk ride' asked, he hops on his little cycle
               and tears around the glass. Pure f(state, rnd, t). */
            s_wk_egg &= (uint8_t)~1u;
            s_wk.st = WK_RIDE;
            s_wk.timer = 300;              /* 10 s in the saddle */
            s_wk.phase = 0;
            s_wk.vx = (float)s_wk.dir * 0.3f;
            s_wk.vy = 0;
        } else if (fresh_ok && fy >= WK_GROUND && !s_wk.turn_cd &&
                   r % 2600 == 3) {        /* the camping ritual */
            s_wk.tgt = center + 26.0f;
            s_wk.dir = s_wk.x < s_wk.tgt ? 1 : -1;
            if (!s_wk_pure)
                s_wk.st = WK_GOCHAIR;
            s_wk.turn_cd = 90;
        } else if (fresh_ok && fy >= WK_GROUND && !s_wk.turn_cd &&
                   wk_daylight_at(t) < 0.12f && !s_fire_done &&
                   r % 2200 == 7) {        /* Robin's campfire */
            float fx9 = s_wk.x + 14.0f;
            for (int g9 = 0; g9 < 6 &&
                 !(wk_support(fx9, WK_GROUND) &&
                   wk_support(fx9 + 5.0f, WK_GROUND));
                 g9++) fx9 += 2.0f;   /* seat AND hearth on ground */
            s_fire_x = fx9;
            s_wk.tgt = fx9;
            s_wk.dir = s_wk.x < fx9 ? 1 : -1;
            if (!s_wk_pure) s_wk.st = WK_GOFIRE;
            s_wk.turn_cd = 90;
        } else if (fresh_ok && fy >= WK_GROUND && !s_wk.turn_cd &&
                   r % 3400 == 11 &&
                   wk_ham_pick(s_wk.x, &s_ham_ax,
                               &s_ham_bx)) {   /* Robin's hammock */
            s_wk.tgt = (s_ham_ax + s_ham_bx) * 0.5f;
            s_wk.dir = s_wk.x < s_wk.tgt ? 1 : -1;
            if (!s_wk_pure) s_wk.st = WK_GOHAM;
            s_wk.turn_cd = 90;
        } else if (fresh_ok && fy >= WK_GROUND && !s_wk.turn_cd &&
                   off < -8.0f && r % 3800 == 5) {
            s_wk.st = WK_SHIMMY;           /* bezel-wrap ritual */
            s_wk.dir = -1;
        } else if (r % 700 == 0) {
            s_wk.st = WK_IDLE;
            s_wk.timer = (uint16_t)(25 + wk_rnd(0xC1u) % 70);
        } else if (!s_wk.turn_cd && r % 1600 == 2) {
            s_wk.st = WK_JUMP;             /* exuberant hop */
            s_wk.vy = -1.4f;
            s_wk.vx = (float)s_wk.dir * 0.3f;
        } else if (!s_wk.turn_cd && r % 140 == 1) {
            float sl2 = wk_scout(s_wk.x, -1);
            float sr2 = wk_scout(s_wk.x, 1);
            int8_t toward = off > 0 ? -1 : 1;
            if (fabsf(sl2 - sr2) > 0.15f && (wk_rnd(0xC2u) % 5)) {
                s_wk.dir = sl2 > sr2 ? -1 : 1;   /* toward the fresh */
            } else {
                s_wk.dir = ((wk_rnd(0xC3u) % 4) == 0) ? (int8_t)-toward
                                                 : toward;
            }
            s_wk.turn_cd = 45;
            s_wk.spd = (wk_rnd(0xC4u) & 1) ? 0.75f : 0.55f;  /* stroll */
        }
        break;
    }
    case WK_CROUCH:
        s_wk.phase++;
        if (s_wk.timer) { s_wk.timer--; break; }
        s_wk.st = WK_JUMP;                /* CHARGED long-jump */
        s_wk.vy = -1.9f;
        s_wk.vx = (float)s_wk.dir * 1.35f;
        break;
    case WK_JUMP:
        s_wk.x += s_wk.vx;
        s_wk.vy += 0.2f;
        s_wk.y += s_wk.vy;
        s_wk.phase++;
        if (s_wk.vy > 0.0f) {
            int fy = (int)lroundf(s_wk.y);
            if (s_wk.y >= (float)WK_GROUND) {
                s_wk.y = WK_GROUND;
                if (wk_in_open_gap(s_wk.x)) {   /* shouldn't happen */
                    s_wk.x += (float)s_wk.dir * 4.0f;
                }
                s_wk.st = WK_LAND;
                s_wk.timer = 3;
            } else if (wk_support(s_wk.x, fy)) {
                s_wk.y = (float)fy;
                s_wk.st = WK_LAND;
                s_wk.timer = 3;
            }
        }
        break;
    case WK_LAND:
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_WALK; s_wk.vx = 0; s_wk.vy = 0; }
        break;
    case WK_BASE:
        switch (s_wk.phase) {
        case 0:                             /* freefall */
            s_wk.x += s_wk.vx; s_wk.y += s_wk.vy;
            s_wk.vy += 0.14f;
            if (s_wk.y >= (float)(WK_GROUND - 24)) {
                s_wk.phase = 1; s_wk.timer = 6;   /* pitch! */
                s_wk.vy *= 0.35f;
            }
            break;
        case 1:                             /* snivel + inflate */
            s_wk.x += s_wk.vx * 0.6f; s_wk.y += 0.35f;
            s_wk.vx *= 0.9f;
            if (s_wk.timer) s_wk.timer--;
            else s_wk.phase = 2;
            break;
        case 2:                             /* ram-air flight */
            s_wk.vx = (float)s_wk.dir *
                      (0.30f + (((s_wk_steps >> 3) & 1) ? 0.06f
                                                        : -0.06f));
            s_wk.x += s_wk.vx;
            s_wk.y += 0.16f;
            if (s_wk.y >= (float)(WK_GROUND - 6)) s_wk.phase = 3;
            break;
        case 3:                             /* flare */
            s_wk.x += s_wk.vx; s_wk.vx *= 0.90f;
            s_wk.y += 0.06f;
            if (s_wk.y >= (float)WK_GROUND) {
                s_wk.y = (float)WK_GROUND; s_wk.vy = 0;
                s_wk.phase = 4; s_wk.timer = 10;  /* run-out+gather */
            }
            break;
        case 4:
            if (s_wk.timer > 6) s_wk.x += (float)s_wk.dir * 0.4f;
            if (s_wk.timer) s_wk.timer--;
            else { s_wk.phase = 5; s_wk.timer = 14; }  /* shake */
            break;
        case 5:
            if (s_wk.timer) s_wk.timer--;
            else { s_wk.phase = 6; s_wk.timer = 12; }  /* fold */
            break;
        default:
            if (s_wk.timer) s_wk.timer--;
            else {                         /* stowed - on with life */
                s_wk.st = WK_WALK; s_wk.phase = 0;
                s_wk.vy = 0; s_wk.vx = 0;
                s_wk.turn_cd = 30; s_wk.fresh = 0;
            }
            break;
        }
        break;
    case WK_GOCHAIR:
        if (cur) { s_wk.st = WK_WALK; break; }   /* the curtain (rc6) */
        s_wk.x += (float)s_wk.dir * 0.65f;
        s_wk.phase++;
        if (!wk_support(s_wk.x, (int)lroundf(s_wk.y))) {
            s_wk.st = WK_WALK;             /* pit en route: abort */
            s_wk.dir = -s_wk.dir;
            break;
        }
        if (fabsf(s_wk.x - s_wk.tgt) < 1.0f) {
            s_wk.st = WK_SETUP;
            s_wk.timer = 10;
            /* THE PARASOL: daytime + a pure roll -> phase=1 rides
               the Whole Pose wire for free (SIT never used it). */
            s_wk.phase = (wk_daylight_at(t) > 0.55f &&
                          (wk_rnd(0xD2u) % 100) < 22) ? 1 : 0;
        }
        break;
    case WK_SETUP:
        if (cur) { s_wk.st = WK_PACK; s_wk.timer = 8; break; }   /* (rc6) */
        if (s_wk.timer) s_wk.timer--;
        else {
            s_wk.st = WK_SIT;
            /* SIT LONGER (owner): real contemplation, ~23-40 s. */
            s_wk.timer = (uint16_t)(700 + wk_rnd(0xC5u) % 500);
            s_wk.dir = -1;                 /* face the oncoming world */
        }
        break;
    case WK_SIT:
        if (s_fw_hold) break;                 /* the show must go on */
        if (cur) { s_wk.st = WK_PACK; s_wk.timer = 8; break; }   /* (rc6) */
        {   /* PACK UP BEFORE THE VIEW LEAVES HIM (owner): as the
               world scrolls he drifts toward the trailing edge -
               stand and pack while still on screen. Pure
               f(x, cam): shared, fork-free. */
            float sx9 = s_wk.x - wk_cam(t);
            if (sx9 < 10.0f) {
                s_wk.st = WK_PACK;
                s_wk.timer = 8;
                break;
            }
        }
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_PACK; s_wk.timer = 8; }
        break;
    case WK_PACK:
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_WALK; s_wk.turn_cd = 90;
               s_wk.phase = 0; }        /* parasol stowed */
        break;
    case WK_GOFIRE:
        if (cur) { s_wk.st = WK_WALK; break; }   /* the curtain (rc6) */
        s_wk.x += (float)s_wk.dir * 0.65f;
        s_wk.phase++;
        if (!wk_support(s_wk.x, (int)lroundf(s_wk.y))) {
            s_wk.st = WK_WALK; s_wk.dir = -s_wk.dir; break;
        }
        if (fabsf(s_wk.x - s_wk.tgt) < 1.0f) {
            s_wk.st = WK_FIREB; s_wk.timer = 120;
            s_wk.phase = 0; s_wk.dir = 1;  /* fire to his right */
        }
        break;
    case WK_FIREB: {
        /* build beats, pure f(timer): stones, two wood-fetch
           shuffles, arrange, strike-and-catch. */
        uint16_t tb = s_wk.timer;
        float wob = 0.0f;
        if (tb <= 96 && tb > 72) { int p9 = 96 - tb;
            wob = (float)(p9 < 12 ? p9 : 24 - p9) * 0.25f; }
        if (tb <= 72 && tb > 48) { int p9 = 72 - tb;
            wob = -(float)(p9 < 12 ? p9 : 24 - p9) * 0.25f; }
        s_wk.x = s_fire_x + wob;
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_FIRES;
               s_wk.timer = (uint16_t)(600 +
                   wk_rnd(0xF3u) % 1200);  /* 20-60 s */
        }
        break; }
    case WK_FIRES:
        if (s_fw_hold) break;
        if (cur) { s_wk.st = WK_FIRED; s_wk.timer = 90; break; } /* (rc6) */
        {   /* douse BEFORE the view leaves him - sacred */
            float sx9 = s_wk.x - wk_cam(t);
            if (sx9 < 10.0f) { s_wk.st = WK_FIRED;
                s_wk.timer = 90; break; }
        }
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_FIRED; s_wk.timer = 90; }
        break;
    case WK_FIRED:
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_WALK; s_wk.turn_cd = 90;
               s_fire_done = true; s_wk.phase = 0; }
        break;
    case WK_GOHAM:
        if (cur) { s_wk.st = WK_WALK; break; }   /* the curtain (rc6) */
        s_wk.x += (float)s_wk.dir * 0.65f;
        s_wk.phase++;
        if (!wk_support(s_wk.x, (int)lroundf(s_wk.y))) {
            s_wk.st = WK_WALK; s_wk.dir = -s_wk.dir; break;
        }
        if (fabsf(s_wk.x - s_wk.tgt) < 1.0f) {
            s_wk.st = WK_HAMS; s_wk.timer = 90;
            s_wk.phase = 0; s_wk.dir = 1;
        }
        break;
    case WK_HAMS: {
        /* rope-throw, tie A, tie B, back to mid - f(timer) */
        float mid9 = (s_ham_ax + s_ham_bx) * 0.5f;
        uint16_t tb = s_wk.timer;
        if (tb > 70)      s_wk.x = mid9;
        else if (tb > 50) s_wk.x = s_ham_ax + 1.0f;
        else if (tb > 30) s_wk.x = s_ham_bx - 1.0f;
        else              s_wk.x = mid9;
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_HAMI;
               s_wk.timer = (uint16_t)(900 +
                   wk_rnd(0xE9u) % 1800);   /* 30-90 s */
               s_wk.phase = (uint8_t)(wk_rnd(0xEBu) % 3);
               s_wk.y = (float)(WK_GROUND - 2);
        }
        break; }
    case WK_HAMI:
        if (s_fw_hold) break;
        if (cur) {                                               /* (rc6) */
            s_wk.st = WK_HAMD; s_wk.timer = 75; s_wk.y = (float)WK_GROUND;
            break;
        }
        {   float sx9 = s_wk.x - wk_cam(t);
            if (sx9 < 12.0f) { s_wk.st = WK_HAMD;
                s_wk.timer = 75; s_wk.y = (float)WK_GROUND;
                break; }
        }
        if (s_wk.phase == 2)                /* watch mode */
            s_wk.dir = ((s_wk.timer / 150) & 1) ? 1 : -1;
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_HAMD; s_wk.timer = 75;
               s_wk.y = (float)WK_GROUND; }
        break;
    case WK_HAMD:
        if (s_wk.timer) s_wk.timer--;
        else { s_wk.st = WK_WALK; s_wk.turn_cd = 90;
               s_wk.phase = 0; }
        break;
    case WK_SHIMMY: {
        float cam2 = s_wk.x;               /* pinned via tgt below */
        (void)cam2;
        s_wk.phase++;
        s_wk.y -= 0.5f;
        int fy2 = (int)lroundf(s_wk.y);
        int32_t rid = wk_cid(s_wk.x + 250.0f);
        for (int d = 0; d <= 1 && s_wk.st == WK_SHIMMY; d++) {
            const wchunk_t *c = wk_chunk(rid + d);
            for (int k = 0; k < c->np; k++) {
                if (c->p[k].y != fy2) continue;
                /* platform hugging the strip's right edge? */
                if ((float)(c->p[k].x + c->p[k].w) >
                    s_wk.tgt - 6.0f) {
                    s_wk.x = s_wk.tgt - 5.0f;      /* POP! */
                    s_wk.y = (float)c->p[k].y;
                    s_wk.st = WK_POP;
                    s_wk.timer = 6;
                    s_wk.dir = -1;
                    s_wk.turn_cd = 60;
                    break;
                }
            }
        }
        if (s_wk.st == WK_SHIMMY && s_wk.y < 13.0f) {
            s_wk.st = WK_FALL;             /* nothing up here: bail */
            s_wk.vy = 0.4f;
        }
        break;
    }
    case WK_POP:
        if (s_wk.timer) s_wk.timer--;
        else s_wk.st = WK_WALK;
        break;
    case WK_CLIMB:
        s_wk.y -= 1.0f;
        s_wk.phase++;
        if (s_wk.y <= s_wk.tgt) {
            s_wk.y = s_wk.tgt;
            if (s_wk.fresh && (wk_rnd(0xC6u) % 5) < 2) {
                s_wk.st = WK_IDLE;      /* take in the NEW view -
                                           always pays best */
                s_wk.timer = (uint16_t)(20 + wk_rnd(0xC7u) % 26);
            } else {
                s_wk.st = WK_WALK;
            }
            s_wk.fresh = 0;
        }
        break;
    case WK_LADDER:
        s_wk.phase++;
        if (s_wk.y > s_wk.tgt) {
            s_wk.y -= 0.8f;
            if (s_wk.y <= s_wk.tgt) { s_wk.y = s_wk.tgt;
                                      s_wk.st = WK_WALK; }
        } else {
            s_wk.y += 0.8f;
            if (s_wk.y >= s_wk.tgt) { s_wk.y = s_wk.tgt;
                                      s_wk.st = WK_WALK; }
        }
        break;
    case WK_SLIDE:
        s_wk.x += (float)s_wk.sdir * 1.3f;
        s_wk.y += 1.3f;
        s_wk.phase++;
        if (s_wk.y >= s_wk.tgt) {
            s_wk.y = s_wk.tgt;
            s_wk.dir = s_wk.sdir;
            s_wk.st = wk_support(s_wk.x, (int)s_wk.y) ? WK_WALK
                                                      : WK_FALL;
            s_wk.vy = 0.6f;
        }
        break;
    case WK_FALL:
        s_wk.vy += 0.2f;
        if (s_wk.vy > 2.6f) s_wk.vy = 2.6f;
        for (float dy2 = 0; dy2 < s_wk.vy; dy2 += 0.5f) {
            s_wk.y += 0.5f;
            if (s_wk.y >= (float)WK_GROUND) { s_wk.y = WK_GROUND; break; }
            if (wk_support(s_wk.x, (int)lroundf(s_wk.y))) break;
        }
        if (s_wk.y >= (float)WK_GROUND ||
            wk_support(s_wk.x, (int)lroundf(s_wk.y))) {
            if (s_wk.y >= (float)WK_GROUND && wk_in_open_gap(s_wk.x)) {
                s_wk.x += (float)s_wk.dir * 3.0f;    /* rim rescue */
            } else {
                s_wk.st = WK_LAND;
                s_wk.timer = 2;
                s_wk.vy = 0;
            }
        }
        break;
    case WK_IDLE:
        if (cur == WK_CUR_EXIT) { s_wk.st = WK_WALK; s_wk.timer = 0; break; }
        if (s_wk.timer) {
            s_wk.timer--;
            if (s_wk.timer % 30 == 0) s_wk.dir = -s_wk.dir;
        } else {
            s_wk.st = WK_WALK;
        }
        break;
    case WK_RIDE: {
        /* throttle up to a cruise, a sharp turn at the edge of the
           fleet's glass, a hop over any gap in the road; the last
           second he coasts, then the kickstand and a breath */
        float v = fabsf(s_wk.vx);
        if (s_wk.timer > 30) { v += 0.08f; if (v > 1.9f) v = 1.9f; }
        else v *= 0.92f;
        s_wk.phase++;
        bool air = s_wk.y < (float)WK_GROUND || s_wk.vy != 0.0f;
        if (air) {
            s_wk.vy += 0.2f;
            s_wk.y += s_wk.vy;
            if (s_wk.y >= (float)WK_GROUND) {
                s_wk.y = WK_GROUND;
                s_wk.vy = 0;
                if (wk_in_open_gap(s_wk.x))     /* rim rescue */
                    s_wk.x += (float)s_wk.dir * 4.0f;
            }
        } else if (wk_in_open_gap(s_wk.x + (float)s_wk.dir *
                                  (v * 6.0f + 2.0f))) {
            s_wk.vy = -1.6f;                     /* the jump */
        }
        float off3 = s_wk.x - center;
        if (cur == WK_CUR_EXIT) {                /* the curtain (rc6): he */
            if (wk_exit_turn(s_wk.x - wk_cam(t),  /* rides off, the nearer */
                             (float)n * 64.0f)) { /* way, and not back     */
                s_wk.dir = (int8_t)-s_wk.dir;
                v *= 0.35f;
            }
        } else if ((off3 > 56.0f && s_wk.dir > 0) ||
                   (off3 < -56.0f && s_wk.dir < 0)) {
            s_wk.dir = (int8_t)-s_wk.dir;        /* the turn */
            v *= 0.35f;
        }
        s_wk.vx = (float)s_wk.dir * v;
        s_wk.x += s_wk.vx;
        if (s_wk.timer) s_wk.timer--;
        if (!s_wk.timer && !air) {
            s_wk.st = WK_IDLE;                   /* the kickstand */
            s_wk.timer = 30;
            s_wk.vx = 0;
            s_wk.turn_cd = 60;
        }
        break;
    }
    }
    WK_ST_TRACE();
}

static void wk_px(int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    if (s_mx) {                     /* the Matrix palette seam */
        int64_t mt = mx_frame() - s_mx_t0;
        if (mt < 0) mt = 0;            /* stamped after this frame's line */
        bool green;
        if (s_mx == MX_IN) {        /* gentle takeover: stochastic
                                       per-pixel adoption ramp */
            uint32_t ad = (uint32_t)(mt / 18000);
            if (ad > 255) ad = 255;
            green = (mx_h((uint32_t)(x * 131 + y * 917)) & 255) < ad;
        } else if (s_mx == MX_BACK) {
            int64_t d0 = (int64_t)(mx_h((uint32_t)(x * 7 + 13))
                                   % 900) * 1000;
            int head = (int)((mt - d0) / 45000);
            green = (y >= head);    /* rows the head has passed are
                                       RESTORED to true colour */
        } else {
            green = true;           /* MX_ON, MX_TXT */
        }
        if (green) {
            uint32_t lum = (77u * r + 150u * g + 29u * b) >> 8;
            uint32_t sh = 168u + (mx_h((uint32_t)(x * 73 + y * 911)
                          + (uint32_t)(mx_frame() / 90000)) % 96u);
            uint32_t gg = (lum * sh) >> 7;
            if (gg > 255) gg = 255;
            r = 0; g = (uint8_t)gg; b = (uint8_t)(gg / 5);
        }
    }
    if (x >= 0 && x < W && y >= 0 && y < H) {
        if (whm_direct_now.ok)      /* (rc5) straight into the planes */
            whm_direct_px(&whm_direct_now, x, y, r, g, b);
        else
            whm_display_set_pixel((uint16_t)x, (uint16_t)y, r, g, b);
    }
}

/* A RECT OF ONE COLOUR (rc4): the same pixels as wk_px over each of them
   - clipped to the glass the same way - in one fill (the driver works
   out the colour's bit planes once, not per pixel). The Matrix seam is
   per pixel, so while it is up the rect goes pixel by pixel. */
static void wk_rect(int x, int y, int w, int h, uint8_t r, uint8_t g,
                    uint8_t b)
{
    if (w <= 0 || h <= 0) return;
    if (s_mx) {
        for (int yy = y; yy < y + h; yy++)
            for (int xx = x; xx < x + w; xx++) wk_px(xx, yy, r, g, b);
        return;
    }
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > (int)W ? (int)W : x + w;
    int y1 = y + h > (int)H ? (int)H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    whm_display_fill_rect((uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0),
                          (uint16_t)(y1 - y0), r, g, b);
}

/* THE FLEET SKY CLOCK (0.74.1, FS-6): the walker's world - daylight, the
   campfire's night, the synth sky, the sun, the comets, the wonders, the
   midnight show - read each panel's OWN wall clock at the moment it ran:
   two SNTP clocks tens of ms apart, two time zones if one was set wrong.
   At every threshold (20:00, 06:00, 03:00, 05:00, midnight) the panels
   crossed it frames apart - a different sky, and a campfire lit on one
   panel only (the sim forked). Now the world's time is a pure function
   of the TSF time it is drawn or stepped for: t + the fleet's (UTC - TSF)
   offset in whole seconds, read off the anchor's own announce (sticky:
   it moves only on a real clock step, > 1.5 s), shown in the anchor's
   zone (learned from its dayclock, to the quarter hour). Every panel
   computes the same second for the same t. Alone, a panel uses its own
   offset and zone - the same rules, with nobody to disagree with. */
static int64_t s_sky_off_s = INT64_MIN;     /* UTC - TSF, whole seconds */
static int16_t s_sky_tz = INT16_MIN;        /* local - UTC, minutes     */
static portMUX_TYPE s_sky_mux = portMUX_INITIALIZER_UNLOCKED;
/* the render task's copies, taken once per frame (wk_sky_prime): the sim
   reads only these - stable for the frame and for any re-run, and the
   64-bit offset can't tear under the sync task's writes (0.74.2) */
static int64_t s_sky_off_ui = INT64_MIN;
static int16_t s_sky_tz_ui = INT16_MIN, s_sky_own_ui;

static int64_t sky_round_s(int64_t us)
{
    return (us >= 0 ? us + 500000 : us - 499999) / 1000000;
}

void whm_ui_sky_offset(int64_t utc_minus_tsf_us)
{
    portENTER_CRITICAL(&s_sky_mux);
    if (s_sky_off_s == INT64_MIN ||
        llabs(utc_minus_tsf_us - s_sky_off_s * 1000000) > 1500000)
        s_sky_off_s = sky_round_s(utc_minus_tsf_us);
    portEXIT_CRITICAL(&s_sky_mux);
}

void whm_ui_sky_tz(int tz_min)
{
    int q = (int)lroundf((float)tz_min / 15.0f) * 15;   /* quarter hours */
    if (q < -720 || q > 840) return;
    portENTER_CRITICAL(&s_sky_mux);
    s_sky_tz = (int16_t)q;
    portEXIT_CRITICAL(&s_sky_mux);
}

int whm_ui_sky_tz_get(void)
{
    portENTER_CRITICAL(&s_sky_mux);
    int z = s_sky_tz == INT16_MIN ? 0 : s_sky_tz;
    portEXIT_CRITICAL(&s_sky_mux);
    return z;
}

static int sky_own_tz(void);
/* the anchor's dayclock carries ITS sky's minute of day: against our
   shared UTC that is its zone. +13 and -11 are the same minute of day -
   take the candidate nearest our own zone (the usual case: the same). */
void whm_ui_sky_dayclock(uint16_t minod)
{
    portENTER_CRITICAL(&s_sky_mux);
    int64_t off = s_sky_off_s;
    portEXIT_CRITICAL(&s_sky_mux);
    if (off == INT64_MIN || minod >= 1440) return;
    int64_t tsf = whm_wifi_tsf_now();
    if (tsf <= 0) return;
    int64_t utc = tsf / 1000000 + off;
    int utc_mod = (int)(((utc / 60) % 1440 + 1440) % 1440);
    int d = (((int)minod - utc_mod) % 1440 + 1440) % 1440;   /* 0..1439 */
    int own = sky_own_tz();
    int alt = d - 1440;
    int pick = abs(d - own) <= abs(alt - own) ? d : alt;
    whm_ui_sky_tz(pick);
}

static int sky_own_tz(void)
{
    time_t now = time(NULL);
    struct tm lt, gt;
    localtime_r(&now, &lt);
    gmtime_r(&now, &gt);
    int dd = lt.tm_yday - gt.tm_yday;         /* portable gmtoff */
    if (dd > 1) dd = -1; else if (dd < -1) dd = 1;
    int m = (dd * 24 + lt.tm_hour - gt.tm_hour) * 60 +
            (lt.tm_min - gt.tm_min);
    return (int)lroundf((float)m / 15.0f) * 15;
}

/* render task, once per frame, BEFORE the sim: a panel alone takes its
   own clock's offset, and the sim's copies of the sky clock are taken */
static void wk_sky_prime(void)
{
    static int64_t last_own;
    int64_t up = esp_timer_get_time();
    if (s_sky_off_ui == INT64_MIN || up - last_own > 1000000 ||
        last_own == 0) {
        last_own = up;
        portENTER_CRITICAL(&s_sky_mux);
        bool unset = s_sky_off_s == INT64_MIN;
        portEXIT_CRITICAL(&s_sky_mux);
        if (unset) {                          /* alone: my own offset */
            struct timeval tv;
            gettimeofday(&tv, NULL);
            int64_t tsf = whm_wifi_tsf_now();
            if (tsf > 0 && tv.tv_sec >= 1735689600LL)
                whm_ui_sky_offset((int64_t)tv.tv_sec * 1000000 +
                                  tv.tv_usec - tsf);
        }
        s_sky_own_ui = (int16_t)sky_own_tz();
    }
    portENTER_CRITICAL(&s_sky_mux);
    s_sky_off_ui = s_sky_off_s;
    s_sky_tz_ui = s_sky_tz;
    portEXIT_CRITICAL(&s_sky_mux);
}

/* the world's local time at TSF time t; false = no valid time yet. Pure:
   the render task's copies of the fleet sky clock, nothing else */
static bool wk_wall_tm(int64_t t, struct tm *lt)
{
    if (t <= 0 || s_sky_off_ui == INT64_MIN) return false;
    int64_t utc = t / 1000000 + s_sky_off_ui;
    if (utc < 1735689600LL) return false;     /* pre-2025: not a time */
    int tz = s_sky_tz_ui == INT16_MIN ? s_sky_own_ui : s_sky_tz_ui;
    time_t loc = (time_t)(utc + (int64_t)tz * 60);
    /* (rc5) a frame asks ~10 times for the same second: the last
       answer, kept - the same struct gmtime_r would fill. The display
       task's alone: the sim, the scene and the bench all run on it */
    static time_t c_loc = (time_t)-1;
    static struct tm c_tm;
    if (loc != c_loc) {
        gmtime_r(&loc, &c_tm);
        c_loc = loc;
    }
    *lt = c_tm;
    return true;
}

/* daylight factor at TSF time t: 0 = night, 1 = day */
static float wk_daylight_at(int64_t t)
{
    struct tm lt;
    if (!wk_wall_tm(t, &lt)) return 1.0f;
    float hm = (float)lt.tm_hour + (float)lt.tm_min / 60.0f;
    if (hm < 6.0f || hm >= 20.0f) return 0.0f;
    if (hm < 8.0f)  return (hm - 6.0f) / 2.0f;
    if (hm < 17.0f) return 1.0f;
    return 1.0f - (hm - 17.0f) / 3.0f;
}

/* ================== MIDNIGHT FIREWORKS ============================
 * Every night: the walker finds his spot, unfolds the chair, and at
 * 00:00:00 the sky blooms for ten seconds. He lingers five more,
 * packs, and wanders on. Dec 31: a five-minute, three-act NYE
 * spectacular - building volleys, escalating barrages, a ten-count
 * of grand shells - then micro-bursts bloom along glyph coordinates
 * spelling HAPPY / NEW YEAR, hold as twinkling constellations,
 * cross-fade to solid text with the incoming year. Choreography is
 * seeded by that year: palettes, petal counts, rhythms - a different
 * show every year, forever. Hidden 'fw' command tests it all. */
#define FW_MAX   600   /* midnight is a celebration (owner); 0.74.2: every
                          panel now flies every strip's countdown bursts */
#define FWD_MAX  240
typedef struct { float x, y, vx, vy; uint8_t r, g, b;
                 uint16_t age, life; uint8_t kind; } fwp_t;
EXT_RAM_BSS_ATTR static fwp_t s_fw[FW_MAX];   /* s_fw_hold hoisted to top (WK_SIT) */
static int s_fwn;
EXT_RAM_BSS_ATTR static struct { uint8_t x, y, r, g, b, burst;
                                  int32_t born_ms; } s_fwd[FWD_MAX];
static int s_fwdn;
/* the sky's particle clock (0.74.2): a fixed 60 Hz from the show's T0 -
   every panel takes the same particle steps, whatever its frames did */
#define FW_DT_US 16667LL
static struct {
    int64_t start;        /* the show (or sparkle) the particles belong to */
    uint8_t kind;         /* WKS_* of it; 0xFF = a sparkle */
    uint32_t k;           /* particle steps taken since T0 */
    int32_t last_launch, cd_last;
    uint32_t seed;
} s_fwr;
static bool wk_nye_window(int32_t chunk)
{
    if (!s_wks.kind || !s_wks.has_scene) return false;
    float c0 = (float)wk_cbase(chunk);
    return c0 + 64.0f > s_wks.scene_x0 - 8.0f &&
           c0 < s_wks.scene_x0 + 136.0f;
}
static uint32_t fw_rnd(uint32_t *st)
{
    *st ^= *st << 13; *st ^= *st >> 17; *st ^= *st << 5;
    return *st;
}

static const uint8_t fw_font[][5] = {   /* 3x5 rows, bit2=left; A-Z */
    { 2, 5, 7, 5, 5 }, { 6, 5, 6, 5, 6 }, { 3, 4, 4, 4, 3 },
    { 6, 5, 5, 5, 6 }, { 7, 4, 6, 4, 7 }, { 7, 4, 6, 4, 4 },
    { 3, 4, 5, 5, 3 }, { 5, 5, 7, 5, 5 }, { 7, 2, 2, 2, 7 },
    { 1, 1, 1, 5, 2 }, { 5, 6, 4, 6, 5 }, { 4, 4, 4, 4, 7 },
    { 5, 7, 7, 5, 5 }, { 5, 7, 7, 7, 5 }, { 2, 5, 5, 5, 2 },
    { 6, 5, 6, 4, 4 }, { 2, 5, 5, 7, 3 }, { 6, 5, 6, 5, 5 },
    { 3, 4, 2, 1, 6 }, { 7, 2, 2, 2, 2 }, { 5, 5, 5, 5, 7 },
    { 5, 5, 5, 5, 2 }, { 5, 5, 7, 7, 5 }, { 5, 5, 2, 5, 5 },
    { 5, 5, 2, 2, 2 }, { 7, 1, 2, 4, 7 },
    { 0, 0, 0, 0, 0 },                                  /* space */
    { 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 },
    { 7, 1, 3, 1, 7 }, { 5, 5, 7, 1, 1 }, { 7, 4, 7, 1, 7 },
    { 7, 4, 7, 5, 7 }, { 7, 1, 2, 2, 2 }, { 7, 5, 7, 5, 7 },
    { 7, 5, 7, 1, 7 },
};
static int fw_glyph(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= '0' && c <= '9') return 27 + (c - '0');
    return 26;
}

/* OTA STATUS SCREEN: the receiving unit takes over its own panel -
 * which also QUIESCES the pattern loop (walker/shadow/storms), the
 * exact load suspect in the 11KB truncation. Failure restores the
 * previous screen; success reboots, so nothing needs saving. */
static struct {
    volatile bool active;
    volatile uint32_t got_kb, total_kb;
    volatile uint8_t phase;      /* 0 pull, 1 verify, 2 boot, 3 fail,
                                    4 erase, 5 retry (rc6) */
    volatile uint8_t count;      /* reboot countdown seconds */
    char from[8], to[8], why[20];
    int64_t fail_at;
} s_otui;

void whm_ui_ota_begin(const char *cur, const char *inc, uint32_t kb)
{
    strlcpy(s_otui.from, cur ? cur : "?", sizeof(s_otui.from));
    strlcpy(s_otui.to, inc && inc[0] ? inc : "?", sizeof(s_otui.to));
    s_otui.total_kb = kb;
    s_otui.got_kb = 0;
    s_otui.phase = 0;
    s_otui.why[0] = 0;
    s_otui.active = true;
}

void whm_ui_ota_target(const char *inc)
{
    if (inc && inc[0])
        strlcpy(s_otui.to, inc, sizeof(s_otui.to));
}

bool whm_ui_ota_active(void) { return s_otui.active; }

void whm_ui_walk_params_poke(void) { s_wkp_poke = true; }

uint32_t whm_ui_walk_step(void) { return s_wk_steps; }

/* ---- THE INPUT SPINE'S FRONT DOOR (0.74.2) ------------------------------
   Producers - the console, HTTP, the pad, the sync task - only queue here,
   under a lock (five of them used to write the render task's log with
   none). The render task drains the queue into its own log at the top of
   every walker frame (wk_inputs_drain), where the same input arriving
   twice (three copies on the wire; every unit running one fleet line)
   becomes one entry. */
static portMUX_TYPE s_wkq_mux = portMUX_INITIALIZER_UNLOCKED;
EXT_RAM_BSS_ATTR static struct { int64_t anchor; uint32_t step; float arg;
                                 uint8_t act; } s_wkq[32];   /* PSRAM */
static uint8_t s_wkq_w, s_wkq_n;
/* the newest speed inputs heard (any screen): the speed a window starts
   at when this panel re-enters it without having run the one before */
static struct { int64_t anchor; uint32_t step; float v; } s_spdh[4];
static uint8_t s_spdh_n;

void whm_ui_walk_input_rx2(uint8_t act, int64_t anchor, uint32_t exec_step,
                           float arg)
{
    if (anchor < 0) return;
    int64_t now = whm_wifi_tsf_now();
    if (now <= 0) now = esp_timer_get_time();
    portENTER_CRITICAL(&s_wkq_mux);
    uint8_t w = (uint8_t)((s_wkq_w + s_wkq_n) & 31);
    if (s_wkq_n == 32) s_wkq_w = (uint8_t)((s_wkq_w + 1) & 31);  /* full:
                                                     the oldest goes */
    else s_wkq_n++;
    s_wkq[w].anchor = anchor;
    s_wkq[w].step = exec_step;
    s_wkq[w].arg = arg;
    s_wkq[w].act = act;
    if (act == 6) {
        int k = 0;                       /* keep the 4 latest by (a, step) */
        for (; k < s_spdh_n; k++)
            if (s_spdh[k].anchor == anchor && s_spdh[k].step == exec_step)
                break;
        if (k == s_spdh_n) {
            if (s_spdh_n < 4) s_spdh_n++;
            else {                       /* replace the oldest */
                k = 0;
                for (int j = 1; j < 4; j++)
                    if (s_spdh[j].anchor < s_spdh[k].anchor ||
                        (s_spdh[j].anchor == s_spdh[k].anchor &&
                         s_spdh[j].step < s_spdh[k].step)) k = j;
            }
            s_spdh[k].anchor = anchor;
            s_spdh[k].step = exec_step;
            s_spdh[k].v = arg;
        }
    }
    s_wki_last_rx = now;
    portEXIT_CRITICAL(&s_wkq_mux);
}

/* the v2 wire carries no window: guess it from the shared clock (the old
   receive rule, on the window model) */
void whm_ui_walk_input_rx(uint8_t act, uint32_t exec_step, float arg)
{
    int64_t now = whm_wifi_tsf_now();
    if (now <= 0) now = esp_timer_get_time();
    int64_t anchor = wk_window_of(now);
    uint32_t cur = (uint32_t)((now - anchor * WK_ANCHOR_US) / WK_TICK_US);
    uint32_t win = (uint32_t)(WK_ANCHOR_US / WK_TICK_US);
    if (exec_step > cur + win / 2 && anchor > 0)
        anchor = wk_window_of(anchor * WK_ANCHOR_US - 1);  /* the last */
    else if (exec_step + win / 2 < cur)
        anchor = wk_window_of(wk_window_end(anchor));      /* the next */
    whm_ui_walk_input_rx2(act, anchor, exec_step, arg);
}

/* the speed in force where window 'a' begins: the newest speed input
   heard from an earlier window (1.0 if none) */
static float wk_speed_before(int64_t a)
{
    float v = 1.0f;
    int64_t ba = -1; uint32_t bs = 0;
    portENTER_CRITICAL(&s_wkq_mux);
    for (int k = 0; k < s_spdh_n; k++)
        if (s_spdh[k].anchor < a &&
            (s_spdh[k].anchor > ba ||
             (s_spdh[k].anchor == ba && s_spdh[k].step >= bs))) {
            ba = s_spdh[k].anchor; bs = s_spdh[k].step; v = s_spdh[k].v;
        }
    portEXIT_CRITICAL(&s_wkq_mux);
    return v;
}

uint32_t whm_ui_walk_send(uint8_t act, float arg)
{
    if (act == 6) {                       /* world speed: -2..2 */
        if (!(arg >= -2.0f)) arg = -2.0f;  /* (NaN included) */
        if (arg > 2.0f) arg = 2.0f;
    }
    /* a fleet line runs on every unit at one deadline: stamp from THAT
       (each unit runs it 0-10 ms late, on its own poll - stamping from
       each one's clock split 'fleet walk speed' across a step: R1) */
    int64_t at = whm_sync_exec_at();
    int64_t lead = WK_TICK_US + 1;          /* a fleet line: 1-2 steps */
    bool every = false;
    if (at > 0) {
        char org[16];
        whm_sync_exec_ctx(org, sizeof(org), &every);
    } else {
        at = whm_wifi_tsf_now();
        if (at <= 0) at = esp_timer_get_time();
        lead = WK_INPUT_LEAD_US;            /* (0.75.0) typed here: the
                                               next frame */
    }
    int64_t a; uint32_t st;
    wk_stamp_at(at, lead, &a, &st);
    if (every)
        whm_ui_walk_input_rx2(act, a, st, arg);   /* each unit: its own */
    else
        whm_sync_walk_input_send(act, a, st, arg);
    return st;
}

/* render task: the queue into the log (dedup by window, stamp, act, arg) */
static void wk_show_test_set(int64_t anchor, uint32_t step, float arg);
/* out of line (rc4), as are wk_birds, wk_wonders and wk_flora: GCC -O2
   inlines a static function called once whenever the caller has room,
   so a smaller pat_walker (the rects) took wk_birds and this whole and
   pat_walker's frame grew from 352 to 1,120 B (the stack gate) */
static __attribute__((noinline)) void wk_inputs_drain(void)
{
    struct { int64_t anchor; uint32_t step; float arg; uint8_t act; } q[32];
    int nq = 0;
    portENTER_CRITICAL(&s_wkq_mux);
    for (; nq < s_wkq_n; nq++) {
        int r = (s_wkq_w + nq) & 31;
        q[nq].anchor = s_wkq[r].anchor;
        q[nq].step = s_wkq[r].step;
        q[nq].arg = s_wkq[r].arg;
        q[nq].act = s_wkq[r].act;
    }
    s_wkq_w = (uint8_t)((s_wkq_w + s_wkq_n) & 31);
    s_wkq_n = 0;
    portEXIT_CRITICAL(&s_wkq_mux);
    for (int k = 0; k < nq; k++) {
        uint32_t ab; memcpy(&ab, &q[k].arg, 4);
        bool dup = false;
        int slot = -1;
        for (int i = 0; i < WKI_N && !dup; i++) {
            if (!s_wki[i].valid) { if (slot < 0) slot = i; continue; }
            uint32_t bb; memcpy(&bb, &s_wki[i].arg, 4);
            dup = s_wki[i].anchor == q[k].anchor &&
                  s_wki[i].stamp == q[k].step &&
                  s_wki[i].act == q[k].act && bb == ab;
        }
        if (dup) continue;
        if (slot < 0) {                   /* full: drop the stalest - an
                                             old window first */
            slot = 0;
            for (int i = 1; i < WKI_N; i++)
                if (s_wki[i].anchor < s_wki[slot].anchor ||
                    (s_wki[i].anchor == s_wki[slot].anchor &&
                     s_wki[i].stamp < s_wki[slot].stamp)) slot = i;
        }
        s_wki[slot].stamp = q[k].step;
        s_wki[slot].step = q[k].step;
        s_wki[slot].act = q[k].act;
        s_wki[slot].arg = q[k].arg;
        s_wki[slot].anchor = q[k].anchor;
        s_wki[slot].done = 0;
        s_wki[slot].valid = 1;
        if (q[k].act == 7) wk_show_test_set(q[k].anchor, q[k].step, q[k].arg);
    }
}

void whm_ui_ota_progress(uint32_t kb) { s_otui.got_kb = kb; }
void whm_ui_ota_total(uint32_t kb) { if (kb) s_otui.total_kb = kb; }

void whm_ui_mx_net(uint8_t mode)
{
    if (mode == 1 && s_mx == MX_OFF) {
        s_mx = MX_IN; s_mx_t0 = mx_now();
    } else if (mode == 3 && (s_mx == MX_IN || s_mx == MX_ON)) {
        s_mx = MX_TXT; s_mx_t0 = mx_now();
    }
}

bool whm_ui_egg_line(const char *raw)
{
    char n[40]; int j = 0;
    for (const char *p = raw; *p && j < 39; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if ((c >= 'a' && c <= 'z') || c == ' ') {
            if (c == ' ' && (j == 0 || n[j - 1] == ' ')) continue;
            n[j++] = c;
        }
    }
    while (j && n[j - 1] == ' ') j--;
    n[j] = 0;
    if (!strcmp(n, "knock knock neo")) {
        if (s_mx == MX_OFF) {
            s_mx = MX_IN; s_mx_t0 = mx_now();
            extern esp_err_t whm_sync_mx_send(uint8_t);
            whm_sync_mx_send(1);          /* the whole theater */
        }
        printf("Follow the white rabbit.\n");
        return true;
    }
    if (s_mx != MX_OFF &&
        (!strcmp(n, "red pill") || !strcmp(n, "redpill") ||
         !strcmp(n, "take the red pill"))) {
        s_mx = MX_TXT; s_mx_t0 = mx_now();
        { extern esp_err_t whm_sync_mx_send(uint8_t);
          whm_sync_mx_send(3); }
        printf("Welcome to the real world.\n");
        return true;
    }
    return false;
}

void whm_ui_ota_count(uint8_t n) { s_otui.count = n; }

void whm_ui_ota_phase(uint8_t ph, const char *why)
{
    s_otui.phase = ph;
    if (why) strlcpy(s_otui.why, why, sizeof(s_otui.why));
    if (ph == 3) s_otui.fail_at = esp_timer_get_time();
}

static void ota_text(const char *s, int x0, int y0, uint8_t r,
                     uint8_t g, uint8_t b)
{
    for (int k = 0; s[k]; k++) {
        char ch = s[k];
        if (ch == ' ') continue;
        if (ch == '.') { wk_px(x0 + k * 4 + 1, y0 + 4, r, g, b);
            continue; }
        if (ch == '%') {                 /* corner dots + slash */
            wk_px(x0 + k * 4, y0, r, g, b);
            wk_px(x0 + k * 4 + 2, y0, r, g, b);
            wk_px(x0 + k * 4 + 1, y0 + 2, r, g, b);
            wk_px(x0 + k * 4, y0 + 4, r, g, b);
            wk_px(x0 + k * 4 + 2, y0 + 4, r, g, b);
            continue;
        }
        if (ch == '>') {
            wk_px(x0 + k * 4, y0 + 1, r, g, b);
            wk_px(x0 + k * 4 + 1, y0 + 2, r, g, b);
            wk_px(x0 + k * 4, y0 + 3, r, g, b);
            continue;
        }
        if (ch == '/') {
            wk_px(x0 + k * 4 + 2, y0, r, g, b);
            wk_px(x0 + k * 4 + 1, y0 + 2, r, g, b);
            wk_px(x0 + k * 4, y0 + 4, r, g, b);
            continue;
        }
        const uint8_t *gl = fw_font[fw_glyph(ch)];
        for (int ry = 0; ry < 5; ry++)
            for (int rx = 0; rx < 3; rx++)
                if (gl[ry] & (4 >> rx))
                    wk_px(x0 + k * 4 + rx, y0 + ry, r, g, b);
    }
}

static bool ota_screen(int64_t t)
{
    if (!s_otui.active) return false;
    if (s_otui.phase == 3 && t - s_otui.fail_at > 6000000) {
        s_otui.active = false;           /* restore previous screen */
        return false;
    }
    whm_display_fill(2, 3, 8);
    ota_text("OTA", 26, 3, 240, 200, 90);
    char ln[20];
    snprintf(ln, sizeof(ln), "%s > %s", s_otui.from, s_otui.to);
    ota_text(ln, (int)(32 - (int)strlen(ln) * 2), 13, 150, 170, 220);
    uint32_t tot = s_otui.total_kb ? s_otui.total_kb : 1;
    uint32_t pc = s_otui.got_kb * 100u / tot;
    if (pc > 100) pc = 100;
    int bx = 5, by = 27, bw = 54, bh = 7;
    for (int x2 = bx - 1; x2 <= bx + bw; x2++) {
        wk_px(x2, by - 1, 70, 80, 110);
        wk_px(x2, by + bh, 70, 80, 110);
    }
    for (int y2 = by - 1; y2 <= by + bh; y2++) {
        wk_px(bx - 1, y2, 70, 80, 110);
        wk_px(bx + bw, y2, 70, 80, 110);
    }
    int fill = (int)(pc * (uint32_t)bw / 100u);
    for (int x2 = 0; x2 < fill; x2++)
        for (int y2 = 0; y2 < bh; y2++)
            wk_px(bx + x2, by + y2, 60, 190, 120);
    int sweep = (int)((t / 60000) % (int64_t)(bw + 12)) - 6;
    for (int d2 = -2; d2 <= 2; d2++) {   /* running light, house */
        int x2 = sweep + d2;
        if (x2 >= 0 && x2 < fill)
            for (int y2 = 1; y2 < bh - 1; y2++)
                wk_px(bx + x2, by + y2, 120, 235, 170);
    }
    snprintf(ln, sizeof(ln), "%lu%%", (unsigned long)pc);
    ota_text(ln, 27, 37, 220, 220, 230);
    snprintf(ln, sizeof(ln), "%lu/%luKB",
             (unsigned long)s_otui.got_kb, (unsigned long)tot);
    ota_text(ln, (int)(32 - (int)strlen(ln) * 2), 45, 120, 130,
             160);
    if (s_otui.phase == 4)
        ota_text("ERASING", 18, 55, 238, 180, 60);
    else if (s_otui.phase == 5) {        /* rc6: waiting to try again */
        ota_text("RETRY", 22, 55, 238, 180, 60);
        ota_text(s_otui.why, 2, 21, 238, 180, 60);
    } else if (s_otui.phase == 0)
        ota_text("PULL", 24, 55, 150, 170, 220);
    else if (s_otui.phase == 1)
        ota_text("VERIFYING", 14, 55, 240, 200, 90);
    else if (s_otui.phase == 2) {
        if (s_otui.count) {
            char rb[16];
            snprintf(rb, sizeof(rb), "REBOOT IN %u",
                     (unsigned)s_otui.count);
            ota_text(rb, 10, 55, 60, 220, 130);
        } else {
            ota_text("REBOOTING", 14, 55, 60, 220, 130);
        }
    }
    else {
        ota_text("FAILED", 20, 55, 240, 70, 70);
        ota_text(s_otui.why, 2, 21, 240, 100, 100);
    }
    return true;
}

static void fw_pal(uint32_t *st, uint8_t *r, uint8_t *g, uint8_t *b)
{
    static const uint8_t pals[6][3] = {
        { 255, 60, 24 }, { 255, 170, 30 }, { 60, 220, 70 },
        { 60, 120, 255 }, { 220, 60, 220 }, { 240, 240, 200 },
    };
    int i = (int)(fw_rnd(st) % 6u);
    *r = pals[i][0]; *g = pals[i][1]; *b = pals[i][2];
}

static void fw_burst(float x, float y, int n, int style, uint8_t r,
                     uint8_t g, uint8_t b)
{
    /* THE BURST LIBRARY (owner: fun, flower, full pop):
       0 PEONY  two rings, two tones      1 CHRYS  trailing sparks
       2 RING   crisp circle              3 WILLOW gold droop
       4 CROSSETTE splits mid-flight      5 PALM   thick rising arms */
    (void)n;
    uint8_t r2 = (uint8_t)(255 - r / 3), g2 = (uint8_t)(g / 2 + 90),
            b2 = (uint8_t)(255 - b / 2);   /* companion tone */
    int cnt = style == 0 ? 26 : style == 1 ? 20 : style == 2 ? 20
            : style == 3 ? 16 : style == 4 ? 8  : 7;
    for (int i = 0; i < cnt && s_fwn < FW_MAX; i++) {
        float a = 6.2832f * (float)i / (float)cnt;
        float sp;
        uint8_t kk = 0;
        switch (style) {
        default:
        case 0: sp = (i & 1) ? 12.5f : 7.0f; break;      /* peony  */
        case 1: sp = 10.5f; kk = 2; break;               /* chrys  */
        case 2: sp = 9.5f;  break;                        /* ring   */
        case 3: sp = 8.0f;  kk = 3; break;                /* willow */
        case 4: sp = 10.0f; kk = 4; break;                /* xsette */
        case 5: sp = 13.5f; kk = 2;                       /* palm   */
                a = -1.5708f + 0.55f * ((float)i - 3.0f); break;
        }
        fwp_t *p = &s_fw[s_fwn++];
        p->x = x; p->y = y;
        p->vx = cosf(a) * sp;
        p->vy = sinf(a) * sp - 2.0f;
        if (style == 3) { p->r = 255; p->g = 196; p->b = 90; }
        else if (style == 0 && (i & 1)) { p->r = r2; p->g = g2;
                                          p->b = b2; }
        else { p->r = r; p->g = g; p->b = b; }
        p->age = 0;
        p->life = style == 3 ? 1900 : style == 2 ? 1200
                : 900 + (uint16_t)(i % 4) * 90;
        p->kind = kk;
    }
}

static void fw_launch(float x, int style, uint8_t r, uint8_t g,
                      uint8_t b, float apex)
{
    if (s_fwn >= FW_MAX) return;
    fwp_t *p = &s_fw[s_fwn++];
    p->x = x; p->y = (float)(WK_GROUND - 1);
    p->vx = 0; p->vy = -26.0f - apex;
    p->r = r; p->g = g; p->b = b;
    p->age = 0; p->life = 520; p->kind = 1;
    p->kind |= (uint8_t)(style << 4);
}

static void fw_step(int dt_ms)
{
    float dt = (float)dt_ms / 1000.0f;
    for (int i = 0; i < s_fwn; i++) {
        fwp_t *p = &s_fw[i];
        p->age += (uint16_t)dt_ms;
        p->x += p->vx * dt;
        p->y += p->vy * dt;
        {
            int kk = p->kind & 15;
            p->vy += (kk == 1 ? 2.0f : kk == 3 ? 14.0f : 9.5f) * dt;
            p->vx *= (kk == 3 ? 0.962f : 0.985f);
            if (kk == 4 && p->age > p->life * 2 / 5) {
                /* crossette: split into a small cross of four */
                p->kind = 0;
                float bx = p->x, by = p->y;
                uint8_t r = p->r, g = p->g, b = p->b;
                for (int q = 0; q < 4 && s_fwn < FW_MAX; q++) {
                    float qa = 1.5708f * (float)q + 0.7854f;
                    fwp_t *m = &s_fw[s_fwn++];
                    m->x = bx; m->y = by;
                    m->vx = cosf(qa) * 7.5f;
                    m->vy = sinf(qa) * 7.5f;
                    m->r = r; m->g = g; m->b = b;
                    m->age = 0; m->life = 520; m->kind = 0;
                }
            }
        }
        if ((p->kind & 15) == 1 &&
            (p->vy > -3.0f || p->age >= p->life)) {
            int style = p->kind >> 4;
            float bx = p->x, by = p->y;
            uint8_t r = p->r, g = p->g, b = p->b;
            s_fw[i--] = s_fw[--s_fwn];
            fw_burst(bx, by, style == 2 ? 26 : 10 + style * 7, style,
                     r, g, b);
            continue;
        }
        if (p->age >= p->life || p->y > (float)(WK_GROUND + 2)) {
            s_fw[i--] = s_fw[--s_fwn];
        }
    }
}

static void fw_render(void)
{
    /* THE GRAND FINALE: particles live in WORLD space; each unit
       renders its 64px window. One fleet-wide sky - bursts cross
       the seam - and the coordinate schism that fired the nightly
       a million px off-screen is closed for every caller. */
    int ox9 = (int)lround(s_cam_acc) + (int)s_w_idx * 64;
    for (int i = 0; i < s_fwn; i++) {
        fwp_t *p = &s_fw[i];
        float k = 1.0f - (float)p->age / (float)p->life;
        if (k < 0) k = 0;
        int x = (int)p->x - ox9, y = (int)p->y;
        wk_px(x, y, (uint8_t)(p->r * k), (uint8_t)(p->g * k),
              (uint8_t)(p->b * k));
        {   /* chrys/willow/palm carry a fading tail */
            int kk = p->kind & 15;
            if (kk == 2 || kk == 3) {
                int tx = (int)(p->x - p->vx * 0.05f) - ox9;
                int ty = (int)(p->y - p->vy * 0.05f);
                wk_px(tx, ty, (uint8_t)(p->r * k * 0.45f),
                      (uint8_t)(p->g * k * 0.45f),
                      (uint8_t)(p->b * k * 0.45f));
            }
        }
        if ((p->kind & 15) == 1) {
            wk_px(x, y + 1, (uint8_t)(120 * k), (uint8_t)(90 * k),
                  (uint8_t)(30 * k));
        }
    }
}

static void fw_text_dots(const char *s, int y0, int32_t born_ms,
                         int32_t stagger)
{
    int wpx = 0;
    for (const char *c = s; *c; c++) wpx += 4;
    int x = (64 - wpx + 1) / 2;
    int32_t bm = born_ms;
    for (const char *c = s; *c; c++, x += 4) {
        const uint8_t *gl = fw_font[fw_glyph(*c)];
        for (int ry = 0; ry < 5; ry++)
            for (int rx = 0; rx < 3; rx++)
                if ((gl[ry] >> (2 - rx)) & 1) {
                    if (s_fwdn < FWD_MAX) {
                        s_fwd[s_fwdn].x = (uint8_t)(x + rx);
                        s_fwd[s_fwdn].y = (uint8_t)(y0 + ry);
                        uint32_t st = s_fwr.seed + (uint32_t)s_fwdn;
                        fw_pal(&st, &s_fwd[s_fwdn].r,
                               &s_fwd[s_fwdn].g, &s_fwd[s_fwdn].b);
                        s_fwd[s_fwdn].born_ms = bm;
                        s_fwd[s_fwdn].burst = 0;
                        s_fwdn++;
                    }
                }
        bm += stagger;
    }
}

static void fw_dots_render(int32_t ms, int64_t t, float fade)
{
    for (int i = 0; i < s_fwdn; i++) {
        int32_t a = ms - s_fwd[i].born_ms;
        if (a < 0) continue;
        float k;
        if (a < 500) {
            k = (float)a / 500.0f;             /* bloom (its burst: fired
                                                  by the particle clock,
                                                  fw_show_step - drawing
                                                  never spawns, 0.74.2) */
        } else {
            k = 0.75f + 0.25f * sinf((float)t / 2.2e5f + (float)i);
        }
        k *= fade;
        wk_px(s_fwd[i].x, s_fwd[i].y, (uint8_t)(s_fwd[i].r * k),
              (uint8_t)(s_fwd[i].g * k), (uint8_t)(s_fwd[i].b * k));
    }
}

/* ---- THE SHOWS, ON THE SHARED CLOCK (0.74.2: FS-8, FS-14, B-10) --------
   Until 0.74.1 a show was a state machine on the render path. A panel's
   own 23:55 made it the INITIATOR; it broadcast a T0 read off a live clock
   (render time, not the frame's) and every panel restarted on any newer
   one. The walker was marched to his chair from the render task, so a
   follower moved him at a different step from the owner. The particles
   integrated whatever dt each panel's frames had (the nightly stepped
   them twice a frame), and the countdown's bursts fired at each panel's
   OWN digits only: two panels drew two different skies (the harness: 895
   of 4500 midnight frames apart). And a 20-minute NYE always crossed a
   600 s window turn, where the Cold Open respawned the walker mid-show.
   Now a show is a pure function of the shared clock:
   - the SCHEDULE (wks_wall_from): the nightly at the world's 23:59:40 for
     49 s; NYE from Dec 31 23:55:00 to 00:15:05; T0 exact to the
     microsecond on the TSF (the fleet sky clock). A test show (fw test /
     fw nye) is a walker input (act 7) with its own exact T0;
   - the WORLD (wk_show_eval, inside the step): the freeze, the chair, the
     stage and the hand-back are world state - rolled back and carried by
     WORLD like the rest;
   - the WINDOW (wk_show_hold): a show holds its window open past the turn
     until it is over;
   - the SKY (fw_frame): particles step on a fixed 60 Hz clock counted
     from T0, the same steps on every panel, and the countdown's bursts
     fire at every strip's digits on every panel.
   The conductor still announces a show (type 7): for its zone label. */
#define WKS_NIGHT_US   49000000LL     /* the script's 44 s + 5 s of linger */
#define WKS_NYE_US   1205000000LL     /* 23:55:00 -> 00:15:05 */
typedef struct { int64_t start, end; int32_t year; uint8_t kind, fast, test; }
    wk_sched_t;

/* the test show: act 7's register (the render task writes it, under
   s_sky_mux; the window model reads it from any task) */
static struct { int64_t start, end; int32_t year; uint8_t kind, fast; }
    s_show_test;

static int64_t wks_dur(uint8_t kind, uint8_t fast)
{
    int64_t d = kind == WKS_NYE ? WKS_NYE_US : WKS_NIGHT_US;
    return fast ? d / 10 : d;
}

/* the first wall-clock show whose end is past T, on sky clock (off, tz) */
static bool wks_wall_from(int64_t T, int64_t off, int tz, wk_sched_t *o)
{
    if (off == INT64_MIN || T <= 0) return false;
    int64_t L = T / 1000000 + off + (int64_t)tz * 60;   /* local seconds */
    if (L < 1735689600LL) return false;                 /* not a time yet */
    int64_t day = L / 86400;
    for (int64_t D = day - 1; D <= day + 1; D++) {      /* last night's,
                                                           tonight's, the
                                                           next */
        time_t dt = (time_t)(D * 86400);
        struct tm g;
        gmtime_r(&dt, &g);
        bool nye = g.tm_mon == 11 && g.tm_mday == 31;
        int64_t sl = D * 86400 + (nye ? 86100 : 86380); /* 23:55:00 or
                                                           23:59:40 */
        int64_t st = (sl - (int64_t)tz * 60 - off) * 1000000;
        int64_t en = st + (nye ? WKS_NYE_US : WKS_NIGHT_US);
        if (en > T) {
            o->start = st;
            o->end = en;
            o->kind = nye ? WKS_NYE : WKS_NIGHT;
            o->year = nye ? g.tm_year + 1900 + 1 : 0;
            o->fast = 0;
            o->test = 0;
            return true;
        }
    }
    return false;
}

/* the sim's question: the show running at step time ts, if any - on the
   render task's sky copies, the same ones daylight uses */
static bool wk_show_at(int64_t ts, wk_sched_t *o)
{
    if (s_show_test.kind && ts >= s_show_test.start &&
        ts < s_show_test.end) {
        o->start = s_show_test.start;
        o->end = s_show_test.end;
        o->year = s_show_test.year;
        o->kind = s_show_test.kind;
        o->fast = s_show_test.fast;
        o->test = 1;
        return true;
    }
    int tz = s_sky_tz_ui == INT16_MIN ? s_sky_own_ui : s_sky_tz_ui;
    if (!wks_wall_from(ts, s_sky_off_ui, tz, o)) return false;
    return ts >= o->start;
}

/* THE HELD WINDOW: a show that starts in window a and outlasts it holds
   the window open to the first natural turn after the show - since rc6
   (THE CURTAIN) the first one at least WK_HOLD_PAD_US after it, so the
   walker the show hands back always has the curtain's time to walk off;
   a show ending that close before a turn holds the window past it too.
   Pure f(a, the sky clock, the test show) */
#define WK_HOLD_PAD_US 30000000LL
static int64_t wk_hold_of(int64_t a, int64_t off, int tz, int64_t ts0,
                          int64_t ts1)
{
    int64_t w0 = a * WK_ANCHOR_US, w1 = w0 + WK_ANCHOR_US, end = 0;
    wk_sched_t sh;
    if (wks_wall_from(w0, off, tz, &sh) &&
        (sh.start >= w0 || wks_wall_from(sh.end, off, tz, &sh)) &&
        sh.start >= w0 && sh.start < w1 && sh.end + WK_HOLD_PAD_US > w1)
        end = sh.end;
    if (ts0 >= w0 && ts0 < w1 && ts1 + WK_HOLD_PAD_US > w1 && ts1 > end)
        end = ts1;
    if (!end) return 0;
    end += WK_HOLD_PAD_US;
    return ((end + WK_ANCHOR_US - 1) / WK_ANCHOR_US) * WK_ANCHOR_US;
}
static int64_t wk_show_hold(int64_t a)        /* any task: the shared sky */
{
    portENTER_CRITICAL(&s_sky_mux);
    int64_t off = s_sky_off_s;
    int tz = s_sky_tz == INT16_MIN ? s_sky_own_ui : s_sky_tz;
    int64_t ts0 = s_show_test.kind ? s_show_test.start : 0;
    int64_t ts1 = s_show_test.end;
    portEXIT_CRITICAL(&s_sky_mux);
    return wk_hold_of(a, off, tz, ts0, ts1);
}

/* THE CURTAIN (0.74.2-rc6; the owner, 18:46: "hiding the reset by having
   him walk off screen is completely acceptable"). Every window turn
   respawns the walker from scratch - the Cold Open, which lets any panel
   rebuild any window from its anchor alone - and until rc6 he jumped to
   the spawn in plain sight (the parallax at the turn: rc5). Now the turn
   happens with him offstage:
   - WK_CUR_WIND, the window's last stretch: nothing new begins - no
     ritual, ride, door, shimmy, ladder, slide or climb - and a ritual he
     is in wraps up through its own ending (the chair packed, the fire
     doused, the hammock down);
   - WK_CUR_EXIT, from half the glass's walk plus a pad before the end: he
     walks off the nearest edge of the glass (the way he faces unless the
     other edge is nearer by WK_EXIT_HYST) and keeps going, by the world's
     rules only - an open gap's lip is the long jump, nothing underfoot a
     fall;
   - the turn, offstage; the new window respawns him in the wings, stage
     left, and he walks on (wk_stage_walk).
   Pure f(step, anchor, the sky clock): every panel, replay and rebuild
   decides the same - no field was added to the world. Exempt: a show (it
   holds the window past the turn and leaves the curtain its time after,
   wk_hold_of). THE CURTAIN WINS NEAR THE TURN (0.74.2-rc9; the owner's
   choice): a user-driven walker (USER mode, 10 s after any 'walk' input)
   was exempt until rc9 - an input in a window's last ~20 s kept him on the
   glass through the turn, and the respawn and the camera's jump happened in
   plain sight. Now both phases run whoever has him: in the wind-down the
   user still steers him (WK_WALK's USER branch; a ritual he is in wraps up,
   as always), and from the exit on the curtain walks him off - the user's
   steering, jumps and 'walk to' wait for the next window. */
static int64_t wk_exit_us(uint8_t n)  /* half the glass at a walk + pad */
{
    int64_t steps = ((int64_t)n * 32 + 10) * 10 / 7 + WK_EXIT_PAD_STEPS;
    int64_t us = steps * WK_TICK_US;
    return us < 20000000LL ? us : 20000000LL;   /* 8 panels: 17.5 s */
}
/* the end of the sim's window, on the render task's sky copies (the sim
   reads only those); kept per window and clock - the curtain asks every
   step of a window's last stretch, and of a held window's whole tail */
static int64_t wk_end_ui(int64_t a)
{
    static int64_t m_a = INT64_MIN, m_off, m_t0, m_t1, m_end;
    static int m_tz;
    int tz = s_sky_tz_ui == INT16_MIN ? s_sky_own_ui : s_sky_tz_ui;
    int64_t off = s_sky_off_ui;
    int64_t t0 = s_show_test.kind ? s_show_test.start : 0;
    int64_t t1 = s_show_test.end;
    if (a != m_a || off != m_off || tz != m_tz || t0 != m_t0 || t1 != m_t1) {
        int64_t e = (a + 1) * WK_ANCHOR_US, h = wk_hold_of(a, off, tz, t0, t1);
        m_end = h > e ? h : e;
        m_a = a; m_off = off; m_tz = tz; m_t0 = t0; m_t1 = t1;
    }
    return m_end;
}
static int wk_curtain(int64_t ts, uint8_t n)
{
    if (s_wks.kind || s_fw_hold || s_wk_anchor < 0)
        return WK_CUR_NONE;
    int64_t ex = wk_exit_us(n), wind = ex + WK_WIND_US;
    if (ts + wind < (s_wk_anchor + 1) * WK_ANCHOR_US)
        return WK_CUR_NONE;           /* no window ends before its turn */
    int64_t end = wk_end_ui(s_wk_anchor);
    if (ts + wind < end) return WK_CUR_NONE;
    return ts + ex >= end ? WK_CUR_EXIT : WK_CUR_WIND;   /* (rc9) whoever
                                                           has him */
}

static int32_t wks_ms(int64_t t)        /* ms into the running show at t */
{
    int64_t el = t - s_wks.start;
    if (s_wks.fast) el *= 10;
    return (int32_t)(el / 1000);
}
/* NYE's world speed: sail on, freeze at 23:58, ease back from 00:12 */
static float wks_nye_scroll(int32_t ms)
{
    return ms < 175000 ? 1.0f
         : ms < 180000 ? (float)(180000 - ms) / 5000.0f
         : ms < 1020000 ? 0.0f
         : ms < 1080000 ? (float)(ms - 1020000) / 60000.0f
         : 1.0f;
}
/* how far that schedule carries the camera from T0 (px) - where the stage
   sits for a panel that first sees the show after its T0 */
static double wks_nye_sail(int32_t ms)
{
    double px = 0.0, x;
    x = ms < 175000 ? ms : 175000;            px += x / 1000.0;
    if (ms > 175000) { x = ms < 180000 ? ms - 175000 : 5000;
                       px += (x - x * x / 10000.0) / 1000.0; }
    if (ms > 1020000) { x = ms < 1080000 ? ms - 1020000 : 60000;
                        px += x * x / 120000.0 / 1000.0; }
    if (ms > 1080000) px += (ms - 1080000) / 1000.0;
    return px * (double)WK_CAM_SPD;
}

/* INSIDE THE STEP (after the inputs): the show takes the world, and hands
   it back - at the same step on every panel */
static void wk_show_eval(int64_t ts)
{
    wk_sched_t sh;
    uint8_t kind = wk_show_at(ts, &sh) ? sh.kind : WKS_NONE;
    if (kind != s_wks.kind || (kind && sh.start != s_wks.start)) {
        if (s_wks.kind) {                     /* over: back to the world */
            s_fw_hold = false;
            wk_scroll_target(s_spd_user);     /* the speed the user set */
            if (s_wk.st == WK_SIT) { s_wk.st = WK_PACK; s_wk.timer = 8; }
        }
        if (!s_wk_shadowing && !s_wk_replaying) {
            whm_ltsf("walker: %s%s @%lu\n",
                     kind == WKS_NYE ? "the NYE show begins"
                     : kind ? "the nightly show begins" : "the show is over",
                     kind && sh.test ? " (test)" : "",
                     (unsigned long)s_wk_steps);
        }
        memset(&s_wks, 0, sizeof(s_wks));
        if (kind) {
            s_wks.start = sh.start;
            s_wks.year = sh.year;
            s_wks.kind = kind;
            s_wks.fast = sh.fast;
            s_wks.test = sh.test;
            if (kind == WKS_NYE) {            /* the plaza: 2.3 screens
                                                 ahead of the T0 camera */
                s_wks.scene_x0 = (float)(s_cam_acc -
                                         wks_nye_sail(wks_ms(ts))) + 148.0f;
                s_wks.has_scene = 1;
            }
        }
    }
    if (!s_wks.kind) return;
    int32_t ms = wks_ms(ts);
    if (s_wks.kind == WKS_NIGHT) {
        if (ms < 2000) return;
        /* the world holds still for its own show (THIRD CONVICTION, 0.44):
           now from 2 s on, whatever he is doing - the stage used to be set
           only when he was free to be marched to it */
        if (s_scr_to != 0.0f) wk_scroll_target(0.0f);
        if (!s_wks.has_scene) {
            s_wks.scene_x0 = (float)s_cam_acc + 8.0f;
            s_wks.has_scene = 1;
        }
        if (s_wk.st < WK_GOCHAIR) {
            /* THE CHAIR WITH NO ADDRESS: force-entry sets the state's whole
               entry contract - tgt is a reused field */
            s_fw_hold = true;
            s_wk.tgt = s_wks.scene_x0 + 30.0f;
            s_wk.dir = (s_wk.tgt > s_wk.x) ? 1 : -1;
            s_wk.st = WK_GOCHAIR;
        }
        return;
    }
    float v = wks_nye_scroll(ms);
    if (s_scr_to != v) wk_scroll_target(v);
    if (ms >= 170000 && s_wk.st < WK_GOCHAIR) {
        /* NYE marched him to his chair with tgt left from whatever he did
           last (the nightly's own CHAIR WITH NO ADDRESS, never fixed here):
           the chair is under the garland, between the poles */
        s_fw_hold = true;
        s_wk.tgt = s_wks.scene_x0 + 64.0f;
        s_wk.dir = (s_wk.tgt > s_wk.x) ? 1 : -1;
        s_wk.st = WK_GOCHAIR;
    }
}

/* ---- THE SKY: render task, from the world's show and the frame's t ----- */
static void fw_choreo_nye(int32_t ms);
static void fw_sky_reset(void)
{
    s_fwn = 0;
    s_fwdn = 0;
    memset(&s_fwr, 0, sizeof(s_fwr));
}
/* the next ms at which this show can launch or show anything */
static int32_t wks_next_act(uint8_t kind, int32_t ms)
{
    int32_t a0 = kind == WKS_NIGHT ? 8000 : 290000;
    int32_t a1 = kind == WKS_NIGHT ? 38000 : 330000;
    if (ms < a0) return a0;
    if (ms < a1) return ms;
    return INT32_MAX;
}
/* ONE STEP OF THE SKY at show time ms (60 Hz from T0) */
static void fw_show_step(int32_t ms)
{
    uint32_t n = s_w_n ? s_w_n : 1;
    if (s_fwr.kind == WKS_NIGHT) {
        uint32_t st2 = s_fwr.seed + (uint32_t)(ms / 1400);
        if (ms >= 8000 && ms < 8000 + 30000 &&
            ms - s_fwr.last_launch >
                (int32_t)((ms < 9500 ? 190 : 300) + fw_rnd(&st2) % 240)) {
            s_fwr.last_launch = ms;
            uint8_t r, g, b;
            fw_pal(&st2, &r, &g, &b);
            fw_launch(s_wks.scene_x0 - 8.0f +
                          (float)(fw_rnd(&st2) % (64u * n)),
                      (int)(fw_rnd(&st2) % 6u), r, g, b,
                      (float)(fw_rnd(&st2) % 8u));
        }
    } else if (s_fwr.kind == WKS_NYE) {
        if (ms >= 290000 && ms < 300000) {     /* 23:59:50..:59, embers */
            int dn = 10 - (ms - 290000) / 1000;
            if (dn != (int)s_fwr.cd_last) {
                s_fwr.cd_last = dn;
                s_fwdn = 0;
                char d[3];
                snprintf(d, sizeof(d), "%d", dn);
                fw_text_dots(d, 20, 290000 + (10 - dn) * 1000, 0);
            }
        }
        if (ms >= 300000 && s_fwr.cd_last) {
            s_fwr.cd_last = 0;
            s_fwdn = 0;
        }
        fw_choreo_nye(ms);
    }
    /* each digit's bloom bursts once - at EVERY strip's copy of the digit
       (each panel draws the digits on its own glass; the bursts fly in the
       one shared sky, so every panel must fly all of them) */
    for (int i = 0; i < s_fwdn; i++) {
        if (s_fwd[i].burst || ms < s_fwd[i].born_ms) continue;
        s_fwd[i].burst = 1;
        for (uint32_t k = 0; k < n && s_fwn < FW_MAX - 4; k++)
            fw_burst((float)s_fwd[i].x + (float)lround(s_cam_acc) +
                         (float)(k * 64u),
                     (float)s_fwd[i].y, 6, 0,
                     s_fwd[i].r, s_fwd[i].g, s_fwd[i].b);
    }
    fw_step(16);                              /* the field's 16 ms beat */
}

/* 'fw sparkle': background bursts over the live scene, on the TSF (a fleet
   line starts it on every unit at its deadline); written by the console
   task under s_sky_mux */
static struct { int64_t start, until; } s_spk;

/* the camera at TSF time t: the step it falls in, from the kept past */
static double wk_cam_at(int64_t t)
{
    if (s_wk_anchor < 0) return s_cam_acc;
    int64_t rel = t - s_wk_anchor * WK_ANCHOR_US;
    if (rel < WK_TICK_US) return s_cam_acc;
    uint32_t st = (uint32_t)(rel / WK_TICK_US);      /* state index */
    if (st >= s_wk_steps) return s_cam_acc;
    const wk_world_t *w = wk_ring_get(st);
    return w ? w->cam : s_cam_acc;
}

static void fw_frame(int64_t t)
{
    uint8_t want = s_wks.kind;
    int64_t t0 = s_wks.start;
    portENTER_CRITICAL(&s_sky_mux);
    int64_t sp0 = s_spk.start, sp1 = s_spk.until;
    portEXIT_CRITICAL(&s_sky_mux);
    if (!want && sp0 && t >= sp0 && t < sp1 + 3000000) {
        want = 0xFF;                          /* a sparkle (no show on) */
        t0 = sp0;
    }
    if (want != s_fwr.kind || t0 != s_fwr.start) {
        fw_sky_reset();
        s_fwr.kind = want;
        s_fwr.start = t0;
        s_fwr.last_launch = INT32_MIN / 2;
        s_fwr.seed = s_wks.year ? (uint32_t)s_wks.year * 2654435761u
                                : (uint32_t)(t0 / 86400000000LL) * 977u;
    }
    if (!s_fwr.kind) return;
    int64_t el = t - s_fwr.start;
    if (s_fwr.kind != 0xFF && s_wks.fast) el *= 10;
    if (el < 0) return;
    uint32_t kt = (uint32_t)(el / FW_DT_US);
    while (s_fwr.k < kt) {
        int32_t ms = (int32_t)(((int64_t)s_fwr.k * FW_DT_US) / 1000);
        if (s_fwr.kind == 0xFF) {             /* sparkle: a burst / 750 ms */
            int64_t at = s_fwr.start + (int64_t)ms * 1000;
            if (at < sp1 && ms / 750 != s_fwr.last_launch) {
                s_fwr.last_launch = ms / 750;
                uint32_t sr = (uint32_t)(s_fwr.start / 1000) +
                              (uint32_t)(ms / 750) * 2654435761u;
                uint8_t r2, g2, b2;
                fw_pal(&sr, &r2, &g2, &b2);
                fw_launch((float)wk_cam_at(at) + 4.0f +
                              (float)(fw_rnd(&sr) %
                                  (uint32_t)(64u * (s_w_n ? s_w_n : 1u) - 8u)),
                          (int)(fw_rnd(&sr) % 3u), r2, g2, b2,
                          (float)(fw_rnd(&sr) % 8u));
            }
            fw_step(16);
            s_fwr.k++;
            continue;
        }
        if (s_fwn == 0) {                     /* nothing in the sky: skip
                                                 to the next act (exact -
                                                 an empty step changes
                                                 nothing) */
            int32_t nx = wks_next_act(s_fwr.kind, ms);
            if (nx > ms) {
                uint32_t kn = nx == INT32_MAX ? kt
                    : (uint32_t)(((int64_t)nx * 1000 + FW_DT_US - 1) /
                                 FW_DT_US);
                s_fwr.k = kn < kt ? kn : kt;
                continue;
            }
        }
        fw_show_step(ms);
        s_fwr.k++;
    }
}

static void fw_choreo_nye(int32_t ms)
{
    /* THE OWNER'S TIMELINE: staging keeps its whole arc - chair,
       freeze, countdown, banner, friend - but SHELLS fly ONLY from
       midnight to midnight+30 s, dense, a celebration. No warmup
       singles; silence after :30 while the lights carry the night. */
    uint32_t st = s_fwr.seed + (uint32_t)(ms / 250);
    if (ms < 300000 || ms >= 330000) return;
    int32_t in9 = ms - 300000;
    int32_t gap = 300 - in9 / 220;             /* 300 -> ~165 ms */
    if (in9 > 25000) gap = 120;                /* the last-5s wall */
    if (gap < 110) gap = 110;
    if (ms - s_fwr.last_launch > gap) {
        s_fwr.last_launch = ms;
        uint8_t r, g, b;
        fw_pal(&st, &r, &g, &b);
        int style = (int)(fw_rnd(&st) % 6u);
        float x9 = s_wks.scene_x0 - 8.0f +
                   (float)(fw_rnd(&st) % 136u);
        fw_launch(x9, style, r, g, b,
                  (float)(fw_rnd(&st) % 9u));
        if (in9 > 25000 || (fw_rnd(&st) % 5u) == 0) {
            fw_pal(&st, &r, &g, &b);            /* pair shell */
            fw_launch(x9 + (float)((int)(fw_rnd(&st) % 25u) - 12),
                      (int)(fw_rnd(&st) % 6u), r, g, b,
                      (float)(fw_rnd(&st) % 9u));
        }
    }
}

static void fw_render_all(int64_t t)
{
    if (!s_fwr.kind || s_fwr.kind == 0xFF) return;   /* sparkle: drawn
                                                        behind the land */
    float fade = 1.0f;
    int32_t ms = wks_ms(t);
    if (ms > 400000) {
        fade = 1.0f - (float)(ms - 400000) / 50000.0f;
        if (fade < 0) fade = 0;
    }
    if (s_fwdn) fw_dots_render(ms, t, fade);
    fw_render();
}

static void fw_draw_text(const char *s, int x, int y, uint8_t r,
                         uint8_t g, uint8_t b)
{
    for (; *s; s++, x += 4) {
        const uint8_t *gl = fw_font[fw_glyph(*s)];
        for (int ry = 0; ry < 5; ry++)
            for (int rx = 0; rx < 3; rx++)
                if ((gl[ry] >> (2 - rx)) & 1) wk_px(x + rx, y + ry,
                                                    r, g, b);
    }
}

/* THE ANNOUNCE (type 7), a MAILBOX (0.74.2, B-10): the sync task used to
   run this from the network - memset the show, reset the particles and
   rewrite the stage while the render task drew them. A show no longer
   comes from the network at all (the shared clock makes every panel start
   it at T0 by itself); the conductor's announce carries its zone label. */
static struct { volatile uint32_t seq; int64_t start; char tz[8]; } s_nyex;
void whm_ui_nye_join(const char *from, const char *tz, int year,
                     int64_t start_tsf)
{
    (void)from; (void)year;
    uint32_t q = s_nyex.seq + 1u;
    __atomic_store_n(&s_nyex.seq, q, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_nyex.start = start_tsf;
    strlcpy(s_nyex.tz, tz ? tz : "", sizeof(s_nyex.tz));
    __atomic_store_n(&s_nyex.seq, q + 1u, __ATOMIC_RELEASE);
}

/* the show's zone label: the conductor's (from its announce), else this
   unit's own ('tz_lbl', else the zone's abbreviation) */
static char s_lbl_net[8], s_lbl_own[8];
static int64_t s_lbl_net_for, s_lbl_own_for = -1;
static const char *wk_label_own(int64_t start)
{
    if (s_lbl_own_for != start) {
        s_lbl_own_for = start;
        s_lbl_own[0] = 0;
        whm_settings_get_str("tz_lbl", s_lbl_own, sizeof(s_lbl_own));
        if (!s_lbl_own[0]) {
            struct tm lt;
            if (wk_wall_tm(start, &lt))
                strftime(s_lbl_own, sizeof(s_lbl_own), "%Z", &lt);
        }
        if (!s_lbl_own[0]) strlcpy(s_lbl_own, "LOCAL", sizeof(s_lbl_own));
    }
    return s_lbl_own;
}
static const char *wk_show_label(void)
{
    static uint32_t done;
    uint32_t q = __atomic_load_n(&s_nyex.seq, __ATOMIC_ACQUIRE);
    if (q != done && !(q & 1u)) {
        int64_t st = s_nyex.start;
        char tz[8];
        memcpy(tz, s_nyex.tz, sizeof(tz));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s_nyex.seq, __ATOMIC_RELAXED) == q) {
            done = q;
            tz[7] = 0;
            if (tz[0]) { memcpy(s_lbl_net, tz, 8); s_lbl_net_for = st; }
        }
    }
    if (s_wks.test) return "TEST";
    if (s_wks.kind == WKS_NIGHT) return "LOCAL";
    if (!whm_sync_is_conductor() && s_lbl_net[0] &&
        llabs(s_lbl_net_for - s_wks.start) < 2000000)
        return s_lbl_net;
    return wk_label_own(s_wks.start);
}

/* the conductor tells the fleet its label: from a minute before T0 to the
   end, every 5 s */
static void wk_show_announce(int64_t t)
{
    static int64_t last;
    int64_t up = esp_timer_get_time();
    if (!whm_sync_is_conductor() || (last && up - last < 5000000)) return;
    wk_sched_t sh;
    int tz = s_sky_tz_ui == INT16_MIN ? s_sky_own_ui : s_sky_tz_ui;
    if (!wks_wall_from(t, s_sky_off_ui, tz, &sh) || sh.kind != WKS_NYE ||
        t < sh.start - 60000000LL) return;
    last = up;
    char l8[8];
    strlcpy(l8, wk_label_own(sh.start), sizeof(l8));
    whm_sync_nye_send(l8, (uint16_t)sh.year, sh.start);
}

static void wk_nye_scene(float cam, int64_t t)
{
    if (!s_wks.kind || !s_wks.has_scene) return;
    int32_t ms = wks_ms(t);                   /* the FRAME's show time */
    int p1 = (int)(s_wks.scene_x0 + 34.0f - cam);
    int p2 = (int)(s_wks.scene_x0 + 94.0f - cam);
    if (p2 < -4 || p1 > 68) return;
    for (int y = 18; y < WK_GROUND; y++) {           /* poles */
        wk_px(p1, y, 96, 66, 30);
        wk_px(p2, y, 96, 66, 30);
    }
    /* THE GARLAND (owner's read: the strand must READ) - the wire
       itself is drawn, warm and dim, sagging 8 deep pole to pole
       ACROSS THE SEAM; bulbs every 3 px, brighter, sparkling
       faster, their colours slowly rotating through the palette. */
    for (int lx = p1; lx <= p2; lx++) {
        float f2 = (float)(lx - p1) / (float)(p2 - p1);
        int ly = 18 + (int)(sinf(f2 * 3.1416f) * 8.0f);
        wk_px(lx, ly, 46, 34, 18);                   /* the wire */
        if (((lx - p1) % 3) == 0) {
            uint32_t st = s_fwr.seed +
                (uint32_t)(lx - p1) * 71u +
                (uint32_t)(t / 900000000LL);          /* slow hue walk */
            uint8_t r, g, b;
            fw_pal(&st, &r, &g, &b);
            float tw = 0.55f + 0.45f *
                sinf((float)t / 1.4e5f + (float)lx);
            wk_px(lx, ly, (uint8_t)(r * tw), (uint8_t)(g * tw),
                  (uint8_t)(b * tw));
        }
    }
    wk_px(p1, 17, 255, 214, 140);                    /* lamp caps */
    wk_px(p2, 17, 255, 214, 140);
    /* the banner and the friend, CLOSED-FORM in the frame's show time
       (0.74.2): they integrated each panel's own frame dt */
    float banner = 0.0f;
    if (s_wks.kind == WKS_NYE && ms > 925000) {      /* hoist together */
        banner = (float)(ms - 925000) / 20000.0f;
        if (banner > 1.0f) banner = 1.0f;
    }
    if (banner > 0.01f) {                            /* the banner */
        int ytop = 18 - (int)(banner * 12.0f);
        for (int y = ytop; y < ytop + 8; y++)
            for (int x = p1 + 1; x < p2; x++) {
                if (y == ytop + 7 && ((x - p1) & 3) == 3) continue;
                wk_px(x, y, 150, 34, 40);            /* cloth */
            }
        char msg[16];
        snprintf(msg, sizeof(msg), "HAPPY %d", (int)s_wks.year);
        int wpx = (int)strlen(msg) * 4 - 1;
        fw_draw_text(msg, p1 + 1 + (p2 - p1 - wpx) / 2, ytop + 1,
                     255, 214, 120);
        wk_px(p1, ytop, 220, 200, 140);              /* rope knots */
        wk_px(p2, ytop, 220, 200, 140);
    }
    /* friend script: in at 00:10:05 (walks to the pole at 10 px/s), hoists
       with him, waves and leaves stage left at 12 px/s from 00:11:40 */
    if (s_wks.kind == WKS_NYE && ms >= 905000 && ms < 1001167) {
        float fx = ms < 1000000
            ? fminf(6.0f, -6.0f + (float)(ms - 905000) * 0.010f)
            : 6.0f - (float)(ms - 1000000) * 0.012f;
        int8_t sd = s_wk.dir;
        s_wk.dir = ms < 1000000 ? 1 : -1;
        s_wk_alt_scarf = true;
        wk_sprite((int)fx, WK_GROUND - 1, t);
        s_wk_alt_scarf = false;
        s_wk.dir = sd;
    }
    /* whose midnight: in the top rows, clear of the hoisted banner (its
       cloth tops out at row 6; at row 8 the label sat on "HAPPY 2027" -
       the owner's read of the NYE boards, 0.74.2) */
    const char *lbl = wk_show_label();
    fw_draw_text(lbl, 63 - (int)strlen(lbl) * 4, 0,
                 210, 170, 60);
}

void whm_ui_walk_pure(bool on) { whm_ui_walk_send(8, on ? 1.0f : 0.0f); }

void whm_ui_walk_stats(uint32_t *ok, uint32_t *snap, uint32_t *stale)
{
    *ok = s_wkf_ok;
    *snap = s_wkf_snap;
    *stale = s_wkf_stale;
}

float whm_ui_walk_cam(void) { return (float)wk_cam_abs(); }


/* KEYFRAMES IN A MAILBOX (0.74.2): the sync task used to run the ownership
   arbitration and fill the promise ring itself, racing the render task
   that read both (the 0.74.0 review: a promise slot refilled mid-read; the
   64-bit liveness stamp torn). Now it only queues; wk_kf_drain() applies
   them on the render task, at the top of the walker's frame. */
typedef struct { int64_t rx, btsf; uint32_t step; float x, tgt, vx, vy, spd;
                 uint16_t timer; uint8_t owner, st, phase, turn_cd, fresh;
                 int8_t y, dir, sdir; } wk_kfq_t;
static portMUX_TYPE s_kfq_mux = portMUX_INITIALIZER_UNLOCKED;
EXT_RAM_BSS_ATTR static wk_kfq_t s_kfq[8];
static uint8_t s_kfq_w, s_kfq_n;
void whm_ui_wkb_rx(uint8_t owner, float x, int8_t y, uint8_t st,
                   int8_t dir, uint16_t timer, uint32_t step,
                   int64_t btsf, float tgt, float vx,
                   float vy, float spd, int8_t sdir,
                   uint8_t phase, uint8_t turn_cd, uint8_t fresh)
{
    wk_kfq_t k = { whm_wifi_tsf_now(), btsf, step, x, tgt, vx, vy, spd,
                   timer, owner, st, phase, turn_cd, fresh, y, dir, sdir };
    portENTER_CRITICAL(&s_kfq_mux);
    uint8_t w = (uint8_t)((s_kfq_w + s_kfq_n) & 7);
    if (s_kfq_n == 8) s_kfq_w = (uint8_t)((s_kfq_w + 1) & 7);
    else s_kfq_n++;
    s_kfq[w] = k;
    portEXIT_CRITICAL(&s_kfq_mux);
}

/* ONE keyframe, on the render task */
static void wk_kf_apply(const wk_kfq_t *k)
{
    uint8_t owner = k->owner;
    uint32_t step = k->step;
    if (s_w_n <= 1 || owner >= s_w_n) return;
    s_wko.rx_us = k->rx;         /* ANY authentic beacon = owner alive
                                    (liveness before all filtering) */
    /* the strip I handed him to is alive: it claims him itself */
    if (s_wko.ho_to == owner && k->btsf > s_wko.ho_at) s_wko.ho_heard = 1;
    /* OWNERSHIP ARBITRATION by step-freshness: a claim is accepted
       only from a NEWER step than the last accepted claim - crossed
       stale beacons can never resurrect a dead owner (the flip-flop
       that turned two correctors loose on each other). */
    s_wk_rxn++;
    /* Quiet Replay: frames BANK to the ring during replay (verdicts
       work the moment we catch up) - only the ownership mutation is
       deferred, so a mid-replay claim can't teleport this sim. */
    if (!s_wk_replaying && k->btsf > s_wko.own_tsf &&
        /* A PANEL THAT HASN'T SEEN THE WORLD YET TAKES NO BATON (0.74.2,
           the 0.74.0 review's R4): a re-entering panel accepted a beacon
           naming it owner and its freshly replayed walker - built from
           whatever inputs it happened to hear - became the fleet's. It
           waits for the owner's WORLD; the hander reclaims meanwhile. */
        !(owner == s_w_idx && !s_wk_synced)) {
        s_wko.own_tsf = k->btsf;
        bool was_me = wk_i_own();
        s_wko.owner = owner;
        if (was_me && !wk_i_own()) {
            /* DEMOTION GRACE: keep beaconing the NEW belief so two
               units demoting each other can never form the mutual
               silence that machine-gunned the seizure (33 in a row).
               Silence windows are structurally impossible now. */
            s_wko.grace_until = k->rx + 2000000;
            /* THE BATON, root B: grace now runs until the
               SUCCESSOR is heard (a newer claim for the strip I
               yielded ends it early below) or 2 s - six lost
               frames can no longer orphan the walker. */
        }
        if (!was_me && !wk_i_own())
            s_wko.grace_until = 0;   /* successor heard: baton
                                        received, grace ends */
        if (!was_me && wk_i_own()) {
            s_wko.burst = 2;
            s_wko.ho_to = 0xFF;
            whm_ltsf("walker: adopted - I own strip %u now\n", s_w_idx);
        }
    }
    if ((step + 120u < s_wk_steps) ||
        (step > s_wk_steps + 240u)) { s_wk_wm++; return; }
    /* (0.74.2, R7) a promise for the counter about to run is not past -
       '<=' threw away one step of every horizon */
    if (step < s_wk_steps) { s_wkf_stale++; return; }    /* past */
    int slot = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    int oldi = 0;
    for (int i = 0; i < WKF_N; i++) {
        if (s_wkf[i].valid && s_wkf[i].step == step) { slot = i; break; }
        if (slot < 0 && !s_wkf[i].valid) slot = i;
        if (s_wkf[i].valid && s_wkf[i].step < oldest) {
            oldest = s_wkf[i].step;
            oldi = i;
        }
    }
    if (slot < 0) slot = oldi;           /* evict the true oldest */
    s_wkf[slot].step = step;
    s_wkf[slot].x = k->x;
    s_wkf[slot].yq1 = k->y;
    s_wkf[slot].st = k->st;
    s_wkf[slot].dir = k->dir;
    s_wkf[slot].timer = k->timer;
    s_wkf[slot].tgt = k->tgt;
    s_wkf[slot].vx = k->vx;
    s_wkf[slot].vy = k->vy; s_wkf[slot].spd = k->spd;
    s_wkf[slot].sdir = k->sdir; s_wkf[slot].phase = k->phase;
    s_wkf[slot].turn_cd = k->turn_cd; s_wkf[slot].fresh = k->fresh;
    s_wkf[slot].valid = 1;
    return;
    /* EQUAL-STEP comparison: find MY pose at the beacon's step and
       judge like against like. Latency cannot false-trigger; a hit
       here is real nondeterminism, corrected as a DELTA (the offset
       persists into the present) and confessed with the step. */
}

/* noinline (0.74.2-rc3): at -O2 this was inlined into pat_walker, and its
   8-entry copy of the mailbox (~400 B) sat in pat_walker's frame through
   the whole draw, on every path of the display task (the stack gate) */
static __attribute__((noinline)) void wk_kf_drain(void)
{
    wk_kfq_t q[8];
    int nq = 0;
    portENTER_CRITICAL(&s_kfq_mux);
    for (; nq < s_kfq_n; nq++) q[nq] = s_kfq[(s_kfq_w + nq) & 7];
    s_kfq_w = (uint8_t)((s_kfq_w + s_kfq_n) & 7);
    s_kfq_n = 0;
    portEXIT_CRITICAL(&s_kfq_mux);
    for (int i = 0; i < nq; i++) wk_kf_apply(&q[i]);
}

void whm_ui_walk_speed(float v)
{
    whm_ui_walk_send(6, v);       /* a fleet-wide step event (0.74.2) */
}

void whm_ui_walk_speed_get(float *cur, float *tgt)
{
    *cur = s_wk_scroll;
    *tgt = s_scr_to;
}

void whm_ui_fw_sparkle(int secs)
{
    /* render-layer ONLY: bursts ride the LIVE camera over the
       undisturbed scene - no chair, no hold, no scroll change,
       no state force. The isolation instrument that would have
       caught the drifting-camera bug in seconds. On the TSF since
       0.74.2 (a fleet line starts it at its deadline on every unit) -
       and DRAWN: until 0.74.1 its particles were stepped every frame
       and never rendered outside a show. */
    int64_t at = whm_sync_exec_at();
    if (at <= 0) {
        at = whm_wifi_tsf_now();
        if (at <= 0) at = esp_timer_get_time();
    }
    int64_t d = (int64_t)(secs > 0 ? secs : 10) * 1000000;
    portENTER_CRITICAL(&s_sky_mux);
    s_spk.start = at;
    s_spk.until = at + d;
    portEXIT_CRITICAL(&s_sky_mux);
}

void whm_ui_fw_test(int mode, int fast)   /* hidden: 'fw' console */
{
    /* 0.74.2: a test show is a walker input (act 7) - every panel runs it
       from one exact T0 (it used to start on this panel alone, from its
       own clock: one world, two skies). 1 = the nightly, 2 = NYE, +10 =
       ten times faster; 0 ends a test show. */
    float arg = (mode == 1 || mode == 2) ? (float)(mode + (fast ? 10 : 0))
                                         : 0.0f;
    whm_ui_walk_send(7, arg);
}

/* the render task, draining act 7: the test show's register */
static void wk_show_test_set(int64_t anchor, uint32_t step, float arg)
{
    int64_t ts = anchor * WK_ANCHOR_US + (int64_t)(step + 1) * WK_TICK_US;
    int mode = (int)arg;
    uint8_t fast = mode >= 10;
    mode %= 10;
    int32_t year = 2027;
    struct tm lt;
    if (wk_wall_tm(ts, &lt)) year = lt.tm_year + 1900 + 1;
    portENTER_CRITICAL(&s_sky_mux);
    if (mode == 1 || mode == 2) {
        s_show_test.kind = mode == 2 ? WKS_NYE : WKS_NIGHT;
        s_show_test.fast = fast;
        s_show_test.start = ts;
        s_show_test.end = ts + wks_dur(s_show_test.kind, fast);
        s_show_test.year = mode == 2 ? year : 0;
    } else if (s_show_test.kind && ts < s_show_test.end) {
        s_show_test.end = ts;                 /* 'fw': over at its step */
        if (s_show_test.end <= s_show_test.start) s_show_test.kind = 0;
    }
    portEXIT_CRITICAL(&s_sky_mux);
}

/* CORRECTED PARALLAX + THE ART PASS: screen = wx - (k*cam + 64*idx).
 * Everything below is RENDER-ONLY - chunk hashes and wall-clock read
 * freely, sim state touched never (doctrines 13-15 make art safe).
 * Sun r11->15 dusk (1.67x), moon r9, rim glimmer on a hash timer;
 * three cloud species with bob + edge shimmer; hash-gated flora;
 * and the SYNTHWAVE HOUR, 3-5am local, 15-min fades. */
/* COMET REGISTRY - real sky, real dates (researched 2026-09-07):
 *   2P/Encke        2026-12-15 .. 2027-02-20  peak 2027-01-25
 *   C/2026 C1 Tsuchinshan 2028-10-01 .. 2028-12-20  peak 2028-11-15
 *   46P/Wirtanen    2029-09-15 .. 2029-12-10  peak 2029-10-27
 *   103P/Hartley 2  2030-03-01 .. 2030-05-15  peak 2030-04-05
 * Dates are astronomy (reliable); brightness is weather (comets
 * fizzle, and the great ones are often found months out) - the
 * registry updates by commit + OTA when the sky changes. */
static const struct { int32_t d0, dp, d1; const char *name; }
    s_comets[] = {
    { 20261215, 20270125, 20270220, "ENCKE" },
    { 20281001, 20281115, 20281220, "TSUCHINSHAN" },
    { 20290915, 20291027, 20291210, "WIRTANEN" },
    { 20300301, 20300405, 20300515, "HARTLEY 2" },
};

static void wk_comet(int64_t t, float cam, int idx, float f,
                     float sw)
{
    if (f >= 0.45f || s_wks.kind) return;
    struct tm lt;
    if (!wk_wall_tm(t, &lt)) return;
    int32_t d = (lt.tm_year + 1900) * 10000 +
                (lt.tm_mon + 1) * 100 + lt.tm_mday;
    int ci = -1;
    for (int i = 0; i < (int)(sizeof(s_comets) /
                              sizeof(s_comets[0])); i++)
        if (d >= s_comets[i].d0 && d <= s_comets[i].d1) { ci = i;
            break; }
    if (ci < 0) return;
    float ramp = d <= s_comets[ci].dp
        ? (float)(d - s_comets[ci].d0) /
          (float)(s_comets[ci].dp - s_comets[ci].d0 + 1)
        : (float)(s_comets[ci].d1 - d) /
          (float)(s_comets[ci].d1 - s_comets[ci].dp + 1);
    float inten = (0.35f + 0.65f * ramp) * (1.0f - f / 0.45f);
    uint32_t nh = wk_h((uint32_t)ci * 40503u ^ 0xC03E7u);
    float base = wk_pbase(PAR_COMET, cam, idx);    /* (rc5) absolute */
    float wx = (float)(140u + nh % 360u) -
               (float)((double)t / 6.0e7);   /* slow proper motion */
    int cx = wk_wrap(wx - base, 560) - 30;
    int cy = 5 + (int)((nh >> 9) % 8u);
    if (cx < -18 || cx > 80) return;
    uint8_t kr = 255, kg = 250, kb = 225;
    uint8_t dr = 235, dg = 215, db = 170;   /* dust tail */
    uint8_t ir = 110, ig = 205, ib = 255;   /* ion tail */
    if (sw > 0.3f) { dr = 230; dg = 80; db = 200; }
    int dl = 6 + (int)(inten * 8.0f);       /* dust length */
    for (int s2 = 1; s2 <= dl; s2++) {      /* tail sweeps up-right */
        float fade = inten * (1.0f - (float)s2 / (float)(dl + 2));
        uint32_t sh = wk_h((uint32_t)(t / 400000) * 31u +
                           (uint32_t)s2 * 7u + nh);
        if ((sh & 7) == 0) continue;        /* shimmer gaps */
        int px2 = cx + s2;
        int py2 = cy - s2 / 3;
        wk_px(px2, py2, (uint8_t)(dr * fade), (uint8_t)(dg * fade),
              (uint8_t)(db * fade));
        if (s2 > 3 && s2 < dl - 1)
            wk_px(px2, py2 + 1, (uint8_t)(dr * fade * 0.55f),
                  (uint8_t)(dg * fade * 0.55f),
                  (uint8_t)(db * fade * 0.5f));
    }
    int il = 4 + (int)(inten * 5.0f);       /* ion: thin, straighter */
    for (int s2 = 2; s2 <= il; s2++) {
        float fade = inten * (1.0f - (float)s2 / (float)(il + 1));
        uint32_t sh = wk_h((uint32_t)(t / 180000) * 53u +
                           (uint32_t)s2 * 13u + nh);
        if ((sh & 3) == 0) continue;        /* faster flicker */
        wk_px(cx + s2, cy - 1 - s2 / 5, (uint8_t)(ir * fade),
              (uint8_t)(ig * fade), (uint8_t)(ib * fade));
    }
    wk_px(cx, cy, kr, kg, kb);              /* coma core 2x2 */
    wk_px(cx + 1, cy, kr, kg, kb);
    wk_px(cx, cy + 1, (uint8_t)(kr * 0.9f), (uint8_t)(kg * 0.9f),
          (uint8_t)(kb * 0.85f));
    wk_px(cx + 1, cy + 1, (uint8_t)(kr * 0.9f),
          (uint8_t)(kg * 0.9f), (uint8_t)(kb * 0.85f));
    wk_px(cx - 1, cy, (uint8_t)(150 * inten), (uint8_t)(150 * inten),
          (uint8_t)(140 * inten));          /* halo hint */
    wk_px(cx, cy - 1, (uint8_t)(150 * inten),
          (uint8_t)(150 * inten), (uint8_t)(140 * inten));
    /* NAME NOD: first 12s of every 10th minute, dim gold */
    if ((lt.tm_min % 10) == 0 && lt.tm_sec < 12) {
        const char *nm = s_comets[ci].name;
        int len = 0;
        while (nm[len]) len++;
        int x0 = cx - len * 2;
        if (x0 < 1) x0 = 1;
        if (x0 + len * 4 > 63) x0 = 63 - len * 4;
        uint8_t gr = (uint8_t)(120 * inten),
                gg = (uint8_t)(96 * inten),
                gb = (uint8_t)(30 * inten);
        for (int k2 = 0; k2 < len; k2++) {
            if (nm[k2] == ' ') continue;
            const uint8_t *gl = fw_font[fw_glyph(nm[k2])];
            for (int ry = 0; ry < 5; ry++)
                for (int rx = 0; rx < 3; rx++)
                    if (gl[ry] & (4 >> rx))
                        wk_px(x0 + k2 * 4 + rx, cy + 4 + ry,
                              gr, gg, gb);
        }
    }
}

/* the synthwave sky, 03:00-05:00, eased 15 min each side - a pure
   function of the world's time (0.74.1: it was cached for 1 s on each
   panel's own uptime and wall clock, so the panels eased in and out of
   it up to a second apart) */
static float wk_synth_at(int64_t t)
{
    struct tm lt;
    if (!wk_wall_tm(t, &lt)) return 0.0f;
    float hm = (float)lt.tm_hour + (float)lt.tm_min / 60.0f +
               (float)lt.tm_sec / 3600.0f;
    if (hm < 3.0f || hm >= 5.0f) return 0.0f;
    if (hm < 3.25f) return (hm - 3.0f) / 0.25f;
    if (hm > 4.75f) return (5.0f - hm) / 0.25f;
    return 1.0f;
}

static void wk_sky(int64_t t, float cam, int idx, float f)
{
    float sw = wk_synth_at(t);
    uint8_t sr = (uint8_t)(0 + f * 16.0f);
    uint8_t sg = (uint8_t)(0 + f * 42.0f);
    uint8_t sb = (uint8_t)(2 + f * 100.0f);
    if (sw > 0.0f) {                       /* purple night, pink low */
        /* THE WHOLE GLASS (0.74.2, the owner's page dots): this branch
           painted only the sky above the horizon, so the rows under the
           ground kept whatever the last SCREEN drew - its page dots rode
           over the walker from 03:00 to 05:00. Fill first, as the plain
           sky does; the gradient then covers the air. */
        whm_display_fill(sr, sg, sb);
        for (int y = 0; y < WK_GROUND; y++) {
            float g2 = (float)y / (float)WK_GROUND;
            uint8_t rr = (uint8_t)((1 - sw) * sr +
                                   sw * (26.0f + g2 * 120.0f));
            uint8_t gg = (uint8_t)((1 - sw) * sg + sw * (4.0f +
                                   g2 * 18.0f));
            uint8_t bb = (uint8_t)((1 - sw) * sb +
                                   sw * (48.0f + g2 * 60.0f));
            wk_rect(0, y, W, 1, rr, gg, bb);      /* a row (rc4) */
        }
    } else {
        whm_display_fill(sr, sg, sb);
    }
    float glow = f * (1.0f - f) * 4.0f;
    if (glow > 1.0f) glow = 1.0f;
    if (glow > 0.05f && sw < 0.5f) {
        for (int y = 46; y < WK_GROUND; y++) {
            float g2 = glow * (float)(y - 45) / 12.0f;
            uint8_t rr = (uint8_t)(sr + g2 * 90.0f);
            uint8_t gg = (uint8_t)(sg + g2 * 24.0f);
            wk_rect(0, y, W, 1, rr, gg, sb / 2);  /* a row (rc4) */
        }
    }
    float base_slow = wk_pbase(PAR_MOON, cam, idx);   /* (rc5) absolute */
    float base_star = wk_pbase(PAR_STAR, cam, idx);
    float base_cld  = wk_pbase(PAR_CLD, cam, idx);
    if (f < 0.3f) {
        float dim = 1.0f - f / 0.3f;
        {   /* THE WORLDWIDE FOUR - constellations as citizens
               of star-space (owner's ask): Orion, the Big
               Dipper, Cassiopeia, Cygnus. One of each per
               512-cycle at hashed positions, wheeling with the
               k=0.10 drift - pure f(cam), byte-free across
               every surface, the terrain philosophy lifted to
               the heavens. Brighter white, faster twinkle. */
            static const int8_t CPAT[4][7][2] = {
                {{1,0},{6,0},{3,3},{4,3},{5,4},{2,7},{7,6}},
                {{0,1},{2,0},{4,1},{6,1},{9,0},{9,3},{6,3}},
                {{0,2},{2,0},{4,2},{6,0},{8,2},{8,2},{8,2}},
                {{3,0},{3,3},{3,6},{0,3},{6,3},{2,5},{4,5}},
            };
            for (int ci = 0; ci < 4; ci++) {
                uint32_t hc = wk_h(0xC057u +
                    (uint32_t)ci * 2654435761u);
                int cx0 = (int)(hc % 512u);
                int cy0 = 1 + (int)((hc >> 10) % 22u);
                for (int s9 = 0; s9 < 7; s9++) {
                    int wx2 = (cx0 + CPAT[ci][s9][0] * 3) % 512;
                    int sx2 = wk_wrap((float)wx2 - base_star, 512);
                    if (sx2 >= W) continue;
                    int sy2 = cy0 + CPAT[ci][s9][1] * 3;
                    /* Owner's twinkle law: the centre breathes
                       50..100%, the arms clamp 25..75% - anchors
                       that never vanish. And ADDITIVE over the
                       night base (stars live above the glow band,
                       so base = sr/sg/sb here): no more black
                       diamonds stamped on a dusk-blue sky. */
                    float twf = 0.5f + 0.5f *
                        sinf((float)t / 2.2e5f +
                             (float)((hc >> (s9 * 3)) & 31));
                    int vc = (int)(dim * 235.0f *
                                   (0.50f + 0.50f * twf));
                    int vh = (int)(dim * 235.0f *
                                   (0.25f + 0.50f * twf));
                    #define SAT8(a,b) \
                        ((uint8_t)(((a)+(b))>255?255:((a)+(b))))
                    wk_px(sx2, sy2, SAT8(sr, vc), SAT8(sg, vc),
                         SAT8(sb, vc));
                    wk_px(sx2 - 1, sy2, SAT8(sr, vh), SAT8(sg, vh),
                         SAT8(sb, vh));
                    wk_px(sx2 + 1, sy2, SAT8(sr, vh), SAT8(sg, vh),
                         SAT8(sb, vh));
                    wk_px(sx2, sy2 - 1, SAT8(sr, vh), SAT8(sg, vh),
                         SAT8(sb, vh));
                    wk_px(sx2, sy2 + 1, SAT8(sr, vh), SAT8(sg, vh),
                         SAT8(sb, vh));
                    #undef SAT8
                }
            }
        }
        for (int i = 0; i < 44; i++) {
            uint32_t h2 = wk_h(0x51A2u + (uint32_t)i * 747u);
            float wx = (float)(h2 % 512u);
            int sx = wk_wrap(wx - base_star, 512);
            if (sx >= W) continue;
            int sy = 1 + (int)((h2 >> 12) % 45u);
            float tw = 0.7f + 0.3f * sinf((float)t / 3.0e5f +
                                          (float)(h2 & 63));
            uint8_t v = (uint8_t)(dim * tw * 150.0f);
            if (sw > 0.3f) {               /* cyan/magenta stars */
                if (h2 & 1) wk_px(sx, sy, (uint8_t)(v / 3),
                                  (uint8_t)(v * 0.9f), v);
                else wk_px(sx, sy, v, (uint8_t)(v / 4),
                           (uint8_t)(v * 0.8f));
            } else {
                wk_px(sx, sy, v, v, (uint8_t)(v / 2 + 40 * dim));
            }
        }
        int mxi = wk_wrap(300.0f - base_slow, 900) - 100;
        if (mxi > -12 && mxi < W + 12) {   /* MOON r9, scaled bite */
            for (int dy2 = -9; dy2 <= 9; dy2++)
                for (int dx2 = -9; dx2 <= 9; dx2++) {
                    if (dx2 * dx2 + dy2 * dy2 > 81) continue;
                    if ((dx2 - 6) * (dx2 - 6) + dy2 * dy2 <= 55)
                        continue;
                    uint8_t mr = (uint8_t)(120 * dim);
                    uint8_t mg = (uint8_t)(120 * dim);
                    uint8_t mb = (uint8_t)(88 * dim);
                    if (sw > 0.3f) { mr = (uint8_t)(160 * dim);
                        mg = (uint8_t)(60 * dim);
                        mb = (uint8_t)(150 * dim); }
                    wk_px(mxi + dx2, 12 + dy2, mr, mg, mb);
                }
            for (int ai = 0; ai < 28; ai++) {  /* living rim */
                float ga = 6.2832f * (float)ai / 28.0f;
                int gx = (int)(cosf(ga) * 9.0f);
                int gy = (int)(sinf(ga) * 9.0f);
                if ((gx - 6) * (gx - 6) + gy * gy <= 55) continue;
                float run = 0.5f + 0.5f *
                            cosf(ga - (float)t / 1.6e6f);
                float lum = dim * (0.8f + 0.5f * run);
                if (lum > 1.0f) lum = 1.0f;
                wk_px(mxi + gx, 12 + gy, (uint8_t)(150 * lum),
                      (uint8_t)(150 * lum), (uint8_t)(120 * lum));
            }
        }
    }
    if (f > 0.02f || sw > 0.3f) {
        struct tm lt2;
        if (wk_wall_tm(t, &lt2)) {
            float hm = (float)lt2.tm_hour + (float)lt2.tm_min / 60.0f;
            if (hm >= 6.0f && hm < 20.0f) {
                float p = (hm - 6.0f) / 14.0f;
                float sunw = 30.0f + p * 80.0f;
                /* THE SUN IS NOT A CLOUD (owner): it used to ride
                   full slow-parallax, so world scroll dragged it
                   across the sky like scenery. Parked near
                   infinity now (15% parallax) - it crosses the
                   sky because the DAY passes, not because the
                   walker walks. */
                int sxi = wk_wrap(sunw - wk_pbase(PAR_SUN, cam, idx),
                                  900) - 100;
                /* strip offset stays FULL (seam continuity);
                   only the camera coupling shrinks to 15%. */
                float dusk = hm > 17.0f ? (hm - 17.0f) / 3.0f : 0.0f;
                float dawn = hm < 8.0f ? (8.0f - hm) / 2.0f : 0.0f;
                float lowr = dusk > dawn ? dusk : dawn;
                int sy = 12 + (int)(sinf((p - 0.5f) * 3.1416f) *
                                    sinf((p - 0.5f) * 3.1416f) *
                                    6.0f) + (int)(lowr * 30.0f);
                int rr2 = 11 + (int)(dusk * 4.0f);   /* 1.67x sun */
                uint8_t sunr = (uint8_t)(220 - dusk * 30.0f);
                uint8_t sung = (uint8_t)(185 - dusk * 125.0f);
                uint8_t sunb = (uint8_t)(70 - dusk * 62.0f);
                /* (rc5) a sun on another panel's glass draws nothing
                   here: the disc reaches rr2 from sxi and a ray rr2 + 6
                   (L9 <= 1.1 * Lb <= 6.6) - skip the lot, the same
                   pixels. On the glass, the disc's inside in runs - one
                   rect a row - and what the rim reads of the time,
                   once a frame: the same values every rim pixel took */
                if (sxi + rr2 + 8 < 0 || sxi - rr2 - 8 >= (int)W)
                    goto sun_done;
                float tph = (float)t / 8.0e6f;
                float brth = 0.86f + 0.14f * sinf((float)t / 9.0e6f);
                for (int dy2 = -rr2; dy2 <= rr2; dy2++) {
                    int py2 = sy + dy2;
                    if (py2 >= WK_GROUND) continue;
                    if (sw > 0.3f && ((py2 & 3) == 3) &&
                        dy2 > -2) continue;   /* synth lines */
                    int run0 = INT_MIN;       /* the inside, gathered */
                    for (int dx2 = -rr2; dx2 <= rr2 + 1; dx2++) {
                        int q2 = dx2 * dx2 + dy2 * dy2;
                        bool on = dx2 <= rr2 && q2 <= rr2 * rr2 + 1;
                        bool rim = on && q2 > (rr2 - 1) * (rr2 - 1);
                        if (on && !rim) {
                            if (run0 == INT_MIN) run0 = dx2;
                            continue;
                        }
                        if (run0 != INT_MIN) {
                            wk_rect(sxi + run0, py2, dx2 - run0, 1,
                                    sunr, sung, sunb);
                            run0 = INT_MIN;
                        }
                        if (!rim) continue;
                        /* LIVING RIM: a soft hot-spot rotates
                           (~8s/rev) over a breathing glow */
                        float ang = atan2f((float)dy2, (float)dx2);
                        /* TWO-SIDED GLOW (owner): the single
                           sharpened hot-spot becomes two
                           SMOOTH counter-traveling lobes -
                           brighter, wide, running around both
                           sides and crossing like breath. */
                        float g1 = 0.5f + 0.5f * cosf(ang - tph);
                        float g2 = 0.5f + 0.5f * cosf(ang + tph);
                        float lum = brth * (0.52f +
                            0.42f * g1 + 0.42f * g2);
                        if (lum > 1.30f) lum = 1.30f;
                        wk_px(sxi + dx2, py2,
                              (uint8_t)(sunr * lum > 255 ? 255
                               : sunr * lum),
                              (uint8_t)(sung * lum > 255 ? 255
                               : sung * lum),
                              (uint8_t)(sunb * lum));
                    }
                }
                {   /* THE CROWN v4 (owner's brief): the rays sway
                       TOGETHER - one global phase carries the
                       whole crown, and COUPLING FOLLOWS LENGTH:
                       long rays lock to the ensemble, short ones
                       may stray ("longer ones should move more in
                       phase"). Length itself breathes per-ray, so
                       the silhouette shimmers without the
                       hairy-sky-ball scatter of sixteen
                       independent phases. Golden-hour rays stay
                       long (lowr), noon stays punchy. */
                    float gp = sinf((float)t / 4.5e6f);
                    float Lb = 2.6f + 3.4f * lowr;
                    for (int k9 = 0; k9 < 16; k9++) {
                        float lk = Lb * (0.72f + 0.38f *
                            (0.5f + 0.5f * sinf((float)t / 7.0e6f
                             + (float)k9 * 0.9f)));
                        int L9 = (int)lk;
                        if (L9 < 2) L9 = 2;
                        float c9 = (lk - 2.0f) /
                                   (Lb * 1.1f - 1.99f);
                        if (c9 < 0.0f) c9 = 0.0f;
                        if (c9 > 1.0f) c9 = 1.0f;
                        float pers = sinf((float)t / 4.5e6f +
                                          (float)k9 * 2.4f);
                        float sway = 0.10f *
                            (c9 * gp + (1.0f - c9) * pers);
                        float ang9 = (float)k9 * 0.3927f + sway;
                        float cs = cosf(ang9), sn = sinf(ang9);
                        float tw = 0.78f + 0.34f *
                            sinf((float)t / 2.2e6f +
                                 (float)k9 * 1.7f);
                        for (int e2 = 1; e2 <= L9; e2++) {
                            int rx2 = sxi + (int)(cs *
                                       (float)(rr2 + e2));
                            int ry2 = sy + (int)(sn *
                                       (float)(rr2 + e2));
                            float m9 = tw * sunr > 255.0f
                                       ? 255.0f : tw * sunr;
                            float n9 = tw * sung > 255.0f
                                       ? 255.0f : tw * sung;
                            if (ry2 < WK_GROUND && ry2 >= 0)
                                wk_px(rx2, ry2, (uint8_t)m9,
                                      (uint8_t)n9,
                                      (uint8_t)(tw * sunb > 40 ?
                                       40 : tw * sunb));
                        }
                    }
                }
            sun_done:;
            }
        }
    }
    wk_comet(t, cam, idx, f, sw);          /* real-sky visitor */
    if (f > 0.35f || sw > 0.3f) {          /* CLOUD SPECIES x3 */
        float cf = f > 0.35f ? (f - 0.35f) / 0.65f : sw * 0.5f;
        for (int i = 0; i < 4; i++) {
            uint32_t h2 = wk_h(0xC10Du + (uint32_t)i * 991u);
            float wvar = -0.25f - 0.1f * (float)(h2 & 3) / 3.0f;
            float wx = (float)(h2 % 640u) +
                       (float)((double)t / 1e6) * wvar;
            int bob = (int)(sinf((float)t / 4.0e6f +
                                 (float)(h2 & 15)) * 1.2f);
            int sx = wk_wrap(wx - base_cld, 640) - 60;
            /* (rc5) a cloud spans sx..sx+23: off this glass, it draws
               nothing - skip it, the same pixels */
            if (sx + 24 <= 0 || sx >= (int)W) continue;
            int sy = 4 + (int)((h2 >> 10) % 12u) + bob;
            uint8_t cv = (uint8_t)(cf * 120.0f);
            uint8_t cr = cv + 45, cg = cv + 47, cb = cv + 55;
            if (sw > 0.3f) { cr = cv / 2 + 40; cg = cv / 4 + 8;
                             cb = cv / 2 + 46; }
            int kind = (int)((h2 >> 20) % 3u);
            /* RUNNING EDGE-LIGHT: a warm 3px spot travels the top
               edge (per-cloud phase); no fixed blinking pixel. */
            int elen = kind == 0 ? 10 : (kind == 1 ? 14 : 22);
            int epos = (int)((t / 220000 + (int64_t)i * 7) %
                             (int64_t)elen);
            int bpos = elen - 1 -
                       (int)((t / 300000 + (int64_t)i * 5) %
                             (int64_t)elen);
            #define CLD_BOT(px2, py2, ex)                             \
                do { int d2 = (ex) - bpos;                            \
                     if (d2 < 0) d2 = -d2;                            \
                     if (d2 <= 2)                                     \
                         wk_px((px2), (py2),                          \
                               (uint8_t)(cr + 26 - 8 * d2),           \
                               (uint8_t)(cg + 25 - 8 * d2),           \
                               (uint8_t)(cb + 22 - 7 * d2));          \
                } while (0)
            #define CLD_EDGE(px2, py2, ex)                            \
                do { int d2 = (ex) - epos;                            \
                     if (d2 < 0) d2 = -d2;                            \
                     if (d2 <= 1)                                     \
                         wk_px((px2), (py2),                          \
                               (uint8_t)(cr + 60 - 20 * d2),          \
                               (uint8_t)(cg + 58 - 20 * d2),          \
                               (uint8_t)(cb + 50 - 18 * d2));         \
                } while (0)
            if (kind == 0) {               /* wisp */
                for (int dx2 = 0; dx2 < 10; dx2++) {
                    wk_px(sx + dx2, sy, cr, cg, cb);
                    CLD_EDGE(sx + dx2, sy - 1, dx2);
                }
            } else if (kind == 1) {        /* double puff */
                for (int dx2 = 0; dx2 < 16; dx2++)
                    wk_px(sx + dx2, sy + 1, cr, cg, cb);
                for (int dx2 = 1; dx2 < 7; dx2++)
                    wk_px(sx + dx2, sy, cr + 20, cg + 20, cb + 20);
                for (int dx2 = 9; dx2 < 15; dx2++)
                    wk_px(sx + dx2, sy, cr + 20, cg + 20, cb + 20);
                for (int dx2 = 1; dx2 < 15; dx2++)
                    CLD_EDGE(sx + dx2, dx2 < 7 || dx2 > 8 ? sy - 1
                                                          : sy,
                             dx2 - 1);
                for (int dx2 = 2; dx2 < 14; dx2++) {
                    wk_px(sx + dx2, sy + 2, cr - 22, cg - 22,
                          cb - 18);
                    CLD_BOT(sx + dx2, sy + 2, dx2 - 2);
                }
            } else {                       /* big cumulus */
                for (int dx2 = 0; dx2 < 24; dx2++)
                    wk_px(sx + dx2, sy + 2, cr, cg, cb);
                for (int dx2 = 2; dx2 < 9; dx2++)
                    wk_px(sx + dx2, sy + 1, cr + 18, cg + 18,
                          cb + 18);
                for (int dx2 = 8; dx2 < 17; dx2++) {
                    wk_px(sx + dx2, sy, cr + 26, cg + 26, cb + 26);
                    wk_px(sx + dx2, sy + 1, cr + 18, cg + 18,
                          cb + 18);
                }
                for (int dx2 = 16; dx2 < 22; dx2++)
                    wk_px(sx + dx2, sy + 1, cr + 18, cg + 18,
                          cb + 18);
                for (int dx2 = 1; dx2 < 23; dx2++) {
                    int ey = dx2 >= 8 && dx2 <= 16 ? sy - 1 :
                             (dx2 >= 2 && dx2 <= 21 ? sy : sy + 1);
                    CLD_EDGE(sx + dx2, ey, dx2 - 1);
                }
                for (int dx2 = 1; dx2 < 23; dx2++) {
                    wk_px(sx + dx2, sy + 3, cr - 26, cg - 26,
                          cb - 20);
                    CLD_BOT(sx + dx2, sy + 3, dx2 - 1);
                }
            }
            #undef CLD_BOT
            #undef CLD_EDGE
        }
    }
}

/* FAUNA: seagulls drift the daytime sky; synthwave pigeons haunt
 * the 3-5am hour. Two-frame wing glyphs, star-parallax (k=0.10),
 * hash-spawned in 15s epochs - render-only. */
static __attribute__((noinline)) void wk_birds(int64_t t, float cam, int idx, float f,
                     float sw)
{
    bool day = f > 0.5f && sw < 0.3f;
    bool syn = sw > 0.3f;
    if (!day && !syn) return;
    float base = wk_pbase(PAR_BIRD, cam, idx);     /* (rc5) absolute */
    /* CONTINUOUS SKIES (owner: birds vanished mid-flight - the
       15 s epoch reseeded the hash and reset elapsed, teleporting
       any bird on-screen; a crossing takes ~67 s of world-wrap and
       the epoch guillotined it four times over). Flight is now
       pure f(t): each formation circles the 640 px sky forever,
       no reseed, no vanish - and the owner's FLOCK ships free:
       three gulls staggered 9 px with alternating rows, plus a
       distant loner half a sky behind. */
    double ts9 = (double)t / 1e6;
    if (day) {
        static const struct { float off; int dy; } F9[4] = {
            { 0.0f, 0 }, { 9.0f, 1 }, { 18.0f, 0 }, { 330.0f, 1 }
        };
        float head = 610.0f - (float)fmod(ts9 * 4.5, 640.0);
        for (int i = 0; i < 4; i++) {
            float wx = head + F9[i].off;
            int sx = wk_wrap(wx - base, 640) - 20;
            if (sx < -6 || sx > 70) continue;
            int sy = 9 + ((i * 5) % 11) + F9[i].dy;
            int flap = (int)(t / 380000 + i * 3) & 1;
            uint8_t v = 205, g2 = 205, b2 = 210;
            if (flap) {
                wk_px(sx, sy - 1, v, g2, b2);
                wk_px(sx + 1, sy, v, g2, b2);
                wk_px(sx + 2, sy + 1, 160, 160, 170);
                wk_px(sx + 3, sy, v, g2, b2);
                wk_px(sx + 4, sy - 1, v, g2, b2);
            } else {
                wk_px(sx, sy, v, g2, b2);
                wk_px(sx + 1, sy, v, g2, b2);
                wk_px(sx + 2, sy + 1, 160, 160, 170);
                wk_px(sx + 3, sy, v, g2, b2);
                wk_px(sx + 4, sy, v, g2, b2);
            }
        }
    } else {                               /* synthwave pigeon */
        float wx = 300.0f - (float)fmod(ts9 * 2.2, 640.0);
        int sx = wk_wrap(wx - base, 640) - 20;
        if (sx >= -6 && sx <= 70) {
            int sy = 12;
            int flap = (int)(t / 620000) & 1;
            uint8_t pr = 200, pg = 60, pb = 170;
            wk_px(sx + 1, sy + 1, 30, 8, 44);
            wk_px(sx + 2, sy + 1, 30, 8, 44);
            wk_px(sx + 3, sy + 1, 30, 8, 44);
            wk_px(sx + 4, sy, 40, 12, 56);
            wk_px(sx + 1, sy + 2, pr, pg, pb);
            wk_px(sx + 2, sy + 2, pr, pg, pb);
            if (flap) {
                wk_px(sx + 1, sy - 1, 60, 200, 220);
                wk_px(sx + 3, sy - 1, 60, 200, 220);
            } else {
                wk_px(sx, sy + 1, 60, 200, 220);
            }
        }
    }
}

/* FLORA v2: the walker walks THROUGH trees now. Large oak/pine
 * (24-40px) on ~30%% of chunks, mediums on ~25%%, the old tiny kinds
 * demoted to dimmed distant accents. Chunk window widened c0-1..c0+2
 * so nothing pops at the right edge; drawn BEFORE platforms so
 * canopies tuck behind structures. Render-only, as ever. */
static void wk_tree_oak(int sx, int gy, float li, float sw,
                        uint32_t h)
{
    uint8_t tr = (uint8_t)(96 * li), tg = (uint8_t)(62 * li),
            tb = (uint8_t)(28 * li);
    uint8_t l0r = (uint8_t)(22 * li), l0g = (uint8_t)(92 * li),
            l0b = (uint8_t)(26 * li);
    uint8_t l1r = (uint8_t)(34 * li), l1g = (uint8_t)(126 * li),
            l1b = (uint8_t)(38 * li);
    uint8_t l2r = (uint8_t)(58 * li), l2g = (uint8_t)(160 * li),
            l2b = (uint8_t)(60 * li);
    if (sw > 0.3f) { l0r = (uint8_t)(14*li); l0g = (uint8_t)(8*li);
        l0b = (uint8_t)(30*li); l1r = (uint8_t)(24*li);
        l1g = (uint8_t)(12*li); l1b = (uint8_t)(44*li);
        l2r = (uint8_t)(40*li); l2g = (uint8_t)(120*li);
        l2b = (uint8_t)(140*li); }
    int th = 10 + (int)(h % 4u);            /* trunk 10-13 */
    for (int y2 = 0; y2 < th; y2++) {
        wk_px(sx, gy - y2, tr, tg, tb);
        wk_px(sx + 1, gy - y2, tr, tg, tb);
        if (y2 < 3) wk_px(sx + 2, gy - y2,
                          (uint8_t)(tr * 0.8f),
                          (uint8_t)(tg * 0.8f),
                          (uint8_t)(tb * 0.8f));
    }
    int cw = 15 + (int)((h >> 4) % 3u);     /* canopy 15-17 wide */
    int ch = 15 + (int)((h >> 6) % 5u);     /* 15-19 tall */
    int cy0 = gy - th - ch + 3;
    for (int y2 = 0; y2 < ch; y2++) {
        float yr = (float)y2 / (float)(ch - 1);
        float half = (float)cw * 0.5f *
                     sinf(yr * 3.1416f);
        int hw = (int)(half + 0.5f);
        uint32_t jr = wk_h(h ^ (uint32_t)y2 * 131u);
        hw += (int)(jr % 3u) - 1;           /* ragged edge */
        if (hw < 1) hw = 1;
        for (int dx2 = -hw; dx2 <= hw; dx2++) {
            int py2 = cy0 + y2;
            uint8_t rr = l1r, gg = l1g, bb = l1b;
            if (y2 < ch / 3 && dx2 < 0) { rr = l2r; gg = l2g;
                bb = l2b; }
            else if (y2 > (2 * ch) / 3) { rr = l0r; gg = l0g;
                bb = l0b; }
            if (((jr >> (dx2 & 15)) & 7u) == 0) { rr = l0r;
                gg = l0g; bb = l0b; }       /* inner speck */
            wk_px(sx + 1 + dx2, py2, rr, gg, bb);
        }
    }
}

static void wk_tree_pine(int sx, int gy, float li, float sw,
                         uint32_t h)
{
    uint8_t tr = (uint8_t)(88 * li), tg = (uint8_t)(58 * li),
            tb = (uint8_t)(26 * li);
    uint8_t d0r = (uint8_t)(12 * li), d0g = (uint8_t)(70 * li),
            d0b = (uint8_t)(34 * li);
    uint8_t d1r = (uint8_t)(20 * li), d1g = (uint8_t)(104 * li),
            d1b = (uint8_t)(48 * li);
    if (sw > 0.3f) { d0r = (uint8_t)(10*li); d0g = (uint8_t)(6*li);
        d0b = (uint8_t)(26*li); d1r = (uint8_t)(20*li);
        d1g = (uint8_t)(10*li); d1b = (uint8_t)(40*li); }
    int tiers = 4 + (int)(h % 2u);
    int tierh = 6 + (int)((h >> 3) % 2u);
    int total = tiers * tierh - (tiers - 1) * 2;
    for (int y2 = 0; y2 < 3; y2++) {
        wk_px(sx, gy - y2, tr, tg, tb);
        wk_px(sx + 1, gy - y2, tr, tg, tb);
    }
    int base = gy - 3;
    for (int ti = 0; ti < tiers; ti++) {
        int ty0 = base - ti * (tierh - 2);
        int maxw = 3 + (tiers - ti) * 2;
        for (int y2 = 0; y2 < tierh; y2++) {
            int hw = maxw - (y2 * maxw) / tierh;
            if (hw < 1) hw = 1;
            wk_rect(sx - hw, ty0 - y2, 2 * hw + 1, 1,  /* a row (rc5) */
                    (ti + y2) & 1 ? d1r : d0r,
                    (ti + y2) & 1 ? d1g : d0g,
                    (ti + y2) & 1 ? d1b : d0b);
        }
    }
    (void)total;
}

/* WORLD WONDERS (owner's art pass): occasional timezone-keyed
   landmarks on the slow-parallax band - the fleet dreams of home.
   Deterministic per DAY: hash(utc_day, tz_halfhours) decides
   whether (1-in-4 days), which, and WHERE in the world; visible
   only in a golden window (17-19h local, or 8-10h on alternate
   hashes). Mixed-tz fleets show different monuments across the
   bezel - a feature, not a bug. Render-only, behind flora,
   never collidable; geo-IP/GPS can replace the tz key later. */
static void wn_px(int x, int y, uint8_t r, uint8_t g, uint8_t b,
                  float li)
{
    if (y < 2 || y >= WK_GROUND) return;
    wk_px(x, y, (uint8_t)(r * li), (uint8_t)(g * li),
          (uint8_t)(b * li));
}
static void wn_col(int x, int y0, int y1, uint8_t r, uint8_t g,
                   uint8_t b, float li)
{ for (int y = y0; y <= y1; y++) wn_px(x, y, r, g, b, li); }

static void wn_ggbridge(int sx, float li)   /* Golden Gate */
{
    wn_col(sx + 2, 20, 31, 214, 78, 40, li);
    wn_col(sx + 14, 20, 31, 214, 78, 40, li);
    for (int i = 0; i <= 12; i++) {
        int dy = (i - 6) * (i - 6) / 6;    /* catenary */
        wn_px(sx + 2 + i, 22 + dy, 214, 78, 40, li);
    }
    for (int i = 0; i <= 16; i++)
        wn_px(sx + i, 30, 160, 60, 32, li);
}
static void wn_hollywood(int sx, float li)
{
    for (int i = 0; i < 9; i++) {          /* nine letters, hillside */
        int y = 26 - (i % 3);
        wn_col(sx + i * 2, y, y + 2, 235, 235, 240, li);
    }
    for (int i = -1; i < 19; i++)
        wn_px(sx + i, 30, 90, 70, 40, li * 0.8f);
}
static void wn_needle(int sx, float li)     /* Space Needle */
{
    wn_col(sx + 4, 20, 31, 200, 205, 215, li);
    for (int i = 0; i < 9; i++)
        wn_px(sx + i, 19, 220, 225, 235, li);
    wn_px(sx + 3, 18, 220, 225, 235, li);
    wn_px(sx + 5, 18, 220, 225, 235, li);
    wn_px(sx + 4, 17, 255, 120, 120, li);   /* beacon */
}
static void wn_liberty(int sx, float li)
{
    wn_col(sx + 3, 22, 30, 80, 180, 140, li);   /* verdigris */
    wn_px(sx + 2, 21, 80, 180, 140, li);
    wn_px(sx + 4, 21, 80, 180, 140, li);
    wn_col(sx + 6, 18, 21, 80, 180, 140, li);   /* torch arm */
    wn_px(sx + 6, 17, 255, 210, 90, li);        /* flame */
    for (int i = 0; i < 7; i++)
        wn_px(sx + i, 31, 120, 120, 130, li);
}
static void wn_stonehenge(int sx, float li)
{
    for (int i = 0; i < 4; i++) {
        wn_col(sx + i * 4, 25, 30, 150, 150, 155, li);
        wn_col(sx + i * 4 + 2, 25, 30, 150, 150, 155, li);
        wn_px(sx + i * 4, 24, 165, 165, 170, li);
        wn_px(sx + i * 4 + 1, 24, 165, 165, 170, li);
        wn_px(sx + i * 4 + 2, 24, 165, 165, 170, li);
    }
}
static void wn_bigben(int sx, float li)
{
    wn_col(sx + 2, 18, 30, 190, 165, 110, li);
    wn_col(sx + 3, 18, 30, 190, 165, 110, li);
    wn_px(sx + 2, 21, 250, 245, 200, li);   /* clock face */
    wn_px(sx + 3, 21, 250, 245, 200, li);
    wn_px(sx + 2, 17, 150, 130, 90, li);
    wn_px(sx + 3, 16, 150, 130, 90, li);    /* spire */
}
static void wn_eiffel(int sx, float li)
{
    for (int y = 0; y < 13; y++) {          /* taper */
        int w = 1 + (y * 5) / 12;
        for (int x = -w; x <= w; x++)
            if (x == -w || x == w || y == 6 || y == 10)
                wn_px(sx + 5 + x, 18 + y, 120, 95, 70, li);
    }
    wn_px(sx + 5, 17, 120, 95, 70, li);
}
static void wn_pyramids(int sx, float li)
{
    for (int y = 0; y < 8; y++)
        for (int x = -y; x <= y; x++)
            wn_px(sx + 6 + x, 23 + y, 210, 180, 120,
                  li * (x > y - 3 ? 0.7f : 1.0f));
    for (int y = 0; y < 5; y++)
        for (int x = -y; x <= y; x++)
            wn_px(sx + 15 + x, 26 + y, 200, 170, 112, li);
}
static void wn_taj(int sx, float li)
{
    for (int i = 0; i < 9; i++)
        wn_col(sx + 2 + i, 25, 30, 235, 230, 225, li);
    wn_px(sx + 5, 24, 235, 230, 225, li);
    wn_px(sx + 6, 23, 235, 230, 225, li);   /* dome */
    wn_px(sx + 7, 24, 235, 230, 225, li);
    wn_col(sx, 24, 30, 235, 230, 225, li);  /* minarets */
    wn_col(sx + 12, 24, 30, 235, 230, 225, li);
}
static void wn_greatwall(int sx, float li)
{
    for (int i = 0; i < 18; i++) {
        int y = 27 + (int)(2.2f * sinf((float)i * 0.5f));
        wn_col(sx + i, y, y + 2, 140, 130, 110, li);
        if (i % 6 == 0) wn_col(sx + i, y - 2, y, 150, 140, 118, li);
    }
}
static void wn_torii(int sx, float li)      /* + Fuji behind */
{
    for (int y = 0; y < 7; y++)
        for (int x = -y - 2; x <= y + 2; x++)
            wn_px(sx + 14 + x, 17 + y, 205, 210, 225,
                  li * (y < 2 ? 1.0f : 0.55f));
    wn_col(sx + 2, 24, 30, 200, 50, 45, li);
    wn_col(sx + 7, 24, 30, 200, 50, 45, li);
    for (int i = 0; i <= 9; i++)
        wn_px(sx + i, 23, 200, 50, 45, li);
    for (int i = 1; i <= 8; i++)
        wn_px(sx + i, 25, 180, 45, 40, li);
}
static void wn_opera(int sx, float li)      /* Sydney sails */
{
    for (int s2 = 0; s2 < 3; s2++)
        for (int y = 0; y < 5 - s2; y++)
            for (int x = 0; x <= y; x++)
                wn_px(sx + 2 + s2 * 5 + x, 29 - y,
                      240, 240, 245, li);
    for (int i = 0; i < 17; i++)
        wn_px(sx + i, 30, 100, 110, 130, li * 0.8f);
}
static void wn_ridge(int sx, float li)      /* fallback mountains */
{
    for (int i = 0; i < 20; i++) {
        int h = 4 + (int)(3.0f * sinf((float)i * 0.7f + 1.0f));
        wn_col(sx + i, 30 - h, 30, 110, 115, 135, li * 0.8f);
    }
}

static __attribute__((noinline)) void wk_wonders(int64_t t, float cam, int idx, float f)
{
    if (f < 0.35f) return;                 /* daylight feature */
    struct tm lt;
    if (!wk_wall_tm(t, &lt)) return;       /* the world's time (0.74.1) */
    int offm = s_sky_tz_ui == INT16_MIN ? s_sky_own_ui : s_sky_tz_ui;
    int key = offm / 30;                   /* half-hour tz key */
    uint32_t day = (uint32_t)((t / 1000000 + s_sky_off_ui) / 86400);
    uint32_t h = wk_h(day * 2654435761u ^ (uint32_t)(key * 977));
    if ((h & 3u) != 0u) return;            /* 1-in-4 days */
    bool evening = ((h >> 3) & 1u) == 0u;
    if (evening ? (lt.tm_hour < 17 || lt.tm_hour > 19)
                : (lt.tm_hour < 8 || lt.tm_hour > 10)) return;
    float base = wk_pbase(PAR_WONDER, cam, idx);   /* (rc5) absolute */
    float wx = 700.0f + (float)((h >> 16) % 1500u);
    int sx = wk_wrap(wx - base, 2400) - 24;
    if (sx < -24 || sx > 70) return;
    float li = 0.55f + 0.45f * f;
    int pick = (int)((h >> 8) & 0xff);
    switch (key) {                         /* DST-tolerant pairs */
    case -16: case -14:
        (pick % 3 == 0 ? wn_ggbridge :
         pick % 3 == 1 ? wn_hollywood : wn_needle)(sx, li);
        break;
    case -10: case -8: wn_liberty(sx, li); break;
    case 0:   (pick & 1 ? wn_stonehenge : wn_bigben)(sx, li);
        break;
    case 2:   /* BST-summer meets CET-winter here: the tz key's
                 one true ambiguity, shrugged at whimsy tier -
                 the hash deals London or Paris; geo-IP settles
                 it someday. */
        (pick % 3 == 0 ? wn_stonehenge :
         pick % 3 == 1 ? wn_bigben : wn_eiffel)(sx, li);
        break;
    case 3: case 4: wn_pyramids(sx, li); break;
    case 11:  wn_taj(sx, li); break;
    case 16:  wn_greatwall(sx, li); break;
    case 18:  wn_torii(sx, li); break;
    case 20: case 22: wn_opera(sx, li); break;
    default:  wn_ridge(sx, li); break;
    }
}

static __attribute__((noinline)) void wk_flora(float cam, int idx, float f, int64_t t)
{
    float sw = wk_synth_at(t);
    float li = 0.35f + 0.65f * f;
    /* TREE PARALLAX k=0.7, same k*cam+64*idx form as every sky
       layer (seam-continuous), lroundf like the platforms - one
       shared beat, no more off-phase chunk-origin stepping. */
    /* (rc5) absolute tree-space - the forest goes on - in double: the
       chunk ids and each chunk's screen offset exact */
    double tb = 0.7 * wk_cam_at_abs(cam) + 64.0 * (double)idx;
    int32_t c0 = (int32_t)floor(tb / 64.0);
    /* the plaza test is WORLD-fixed (k = 1): the relative camera */
    int32_t cw0 = wk_cid((float)s_cam_acc + 64.0f * (float)idx);
    for (int cj = cw0 - 1; cj <= cw0 + 2; cj++)
        if (wk_nye_window(cj)) return;   /* keep the plaza clean */
    for (int ci = c0 - 1; ci <= c0 + 2; ci++) {
        uint32_t h = wk_h((uint32_t)ci * 2246822519u ^ 0xF10FAu);
        uint32_t roll = h % 100u;
        int sxbase = (int)lround((double)ci * 64.0 - tb);
        int gy = WK_GROUND - 1;
        if (roll < 30u) {                   /* LARGE tree */
            int wx = 10 + (int)((h >> 8) % 40u);
            int sx = sxbase + wx;
            if (sx > -20 && sx < 84) {
                if ((h >> 16) & 1)
                    wk_tree_oak(sx, gy, li, sw, h);
                else
                    wk_tree_pine(sx, gy, li, sw, h);
            }
        } else if (roll < 55u) {            /* MEDIUM tree */
            int wx = 8 + (int)((h >> 8) % 46u);
            int sx = sxbase + wx;
            if (sx > -14 && sx < 78) {
                uint32_t h2 = wk_h(h ^ 0xBEEFu);
                if ((h >> 16) & 1) {
                    for (int y2 = 0; y2 < 6; y2++)
                        wk_px(sx, gy - y2, (uint8_t)(90 * li),
                              (uint8_t)(60 * li),
                              (uint8_t)(28 * li));
                    for (int y2 = 0; y2 < 10; y2++) {
                        float yr = (float)y2 / 9.0f;
                        int hw = (int)(4.5f * sinf(yr * 3.1416f)
                                       + 0.5f);
                        if (hw < 1) hw = 1;
                        for (int dx2 = -hw; dx2 <= hw; dx2++)
                            wk_px(sx + dx2, gy - 5 - y2,
                                  (uint8_t)((30 + ((h2 >> (dx2 &
                                   7)) & 1) * 26) * li),
                                  (uint8_t)((116 + ((h2 >> (dx2 &
                                   7)) & 1) * 30) * li),
                                  (uint8_t)(36 * li));
                    }
                } else {
                    wk_px(sx, gy, (uint8_t)(88 * li),
                          (uint8_t)(58 * li), (uint8_t)(26 * li));
                    for (int ti = 0; ti < 3; ti++)
                        for (int y2 = 0; y2 < 6; y2++) {
                            int hw = (3 + (3 - ti) * 2) * (6 - y2)
                                     / 6;
                            if (hw < 1) hw = 1;
                            for (int dx2 = -hw; dx2 <= hw; dx2++)
                                wk_px(sx + dx2,
                                      gy - 1 - ti * 4 - y2,
                                      (uint8_t)(16 * li),
                                      (uint8_t)((84 + (ti & 1) *
                                                 24) * li),
                                      (uint8_t)(40 * li));
                        }
                }
            }
        } else if (roll < 78u) {            /* distant accents */
            int npc = 1 + (int)((h >> 8) & 1u);
            for (int k = 0; k < npc; k++) {
                uint32_t hk = wk_h(h ^ (uint32_t)(k + 1) * 40503u);
                int sx = sxbase + 6 + (int)(hk % 52u);
                if (sx < -8 || sx > 72) continue;
                int kind = (int)((hk >> 16) % 4u);
                float dl = li * 0.55f;      /* dimmed = distance */
                if (kind == 0) {            /* far pine */
                    for (int y2 = 0; y2 < 5; y2++) {
                        int hw = (5 - y2) / 2;
                        for (int dx2 = -hw; dx2 <= hw; dx2++)
                            wk_px(sx + dx2, gy - y2,
                                  (uint8_t)(18 * dl),
                                  (uint8_t)(88 * dl),
                                  (uint8_t)(36 * dl));
                    }
                } else if (kind == 1) {     /* bush */
                    for (int dx2 = -2; dx2 <= 2; dx2++)
                        wk_px(sx + dx2, gy, (uint8_t)(28 * li),
                              (uint8_t)(112 * li),
                              (uint8_t)(34 * li));
                    for (int dx2 = -1; dx2 <= 1; dx2++)
                        wk_px(sx + dx2, gy - 1,
                              (uint8_t)(30 * li),
                              (uint8_t)(130 * li),
                              (uint8_t)(36 * li));
                } else if (kind == 2) {     /* rocks */
                    wk_px(sx, gy, (uint8_t)(92 * li),
                          (uint8_t)(92 * li), (uint8_t)(98 * li));
                    wk_px(sx + 1, gy, (uint8_t)(74 * li),
                          (uint8_t)(74 * li), (uint8_t)(80 * li));
                    wk_px(sx, gy - 1, (uint8_t)(110 * li),
                          (uint8_t)(110 * li),
                          (uint8_t)(116 * li));
                } else {                    /* flowers */
                    for (int fx2 = 0; fx2 < 3; fx2++) {
                        uint32_t fh = wk_h(hk ^ (uint32_t)fx2 *
                                           77u);
                        uint8_t fr = (uint8_t)(180 * li),
                                fg2 = (uint8_t)(60 * li),
                                fb = (uint8_t)(120 * li);
                        if (fh & 1) { fr = (uint8_t)(220 * li);
                            fg2 = (uint8_t)(190 * li);
                            fb = (uint8_t)(40 * li); }
                        wk_px(sx + (int)(fh % 5u) - 2, gy, fr,
                              fg2, fb);
                    }
                }
            }
        }
    }
}

/* THE PALETTE'S TURNS AT THE FRAME'S START (0.75.0, with ONE TIME A
   FRAME): the overlay turned it mid-draw - the scene drawn in one mode and
   the overlay in the next, and the wipe's first frame drawn with the text's
   elapsed time (its colour deposits at the bottom rows for a frame). Now
   the whole frame is drawn in one mode; a beacon or the console still
   turns it on, or to its text, when it comes */
static void mx_turns(void)
{
    if (!s_mx) return;
    int64_t mt = mx_frame() - s_mx_t0;
    if (s_mx == MX_IN && mt > 4600000) {
        s_mx = MX_ON;
    } else if (s_mx == MX_TXT && mt > 3000000) {
        s_mx = MX_BACK;
        s_mx_t0 = mx_frame();
    } else if (s_mx == MX_BACK && mt > 4200000) {
        s_mx = MX_OFF;
    }
}

static void wk_matrix_overlay(int64_t t, int wlx, int wy)
{
    if (!s_mx) return;
    int64_t mt = mx_frame() - s_mx_t0;   /* t stays the RAIN grid */
    if (mt < 0) mt = 0;
    if (s_mx == MX_IN || s_mx == MX_ON) {
        int ncol = (s_mx == MX_ON) ? 12 : (int)(mt / 380000) + 1;
        if (ncol > 12) ncol = 12;
        for (int k = 0; k < ncol; k++) {        /* stateless rain */
            uint32_t hx = mx_h(0xC0DEu + (uint32_t)k * 2654435761u);
            int cx = (int)(hx % 64u);
            int spd = 60000 + (int)((hx >> 8) % 70000u);
            int hy = (int)(((t / spd) + (hx >> 16)) % 76u);
            for (int tr = 0; tr < 10; tr++) {
                int yy = hy - tr;
                if (yy < 0 || yy > 63) continue;
                if (tr == 0) wk_px(cx, yy, 185, 255, 185);
                else wk_px(cx, yy, 0,
                           (uint8_t)(210 - tr * 20),
                           (uint8_t)((210 - tr * 20) / 5));
            }
        }
        /* Neo costume rides the sprite, not the strip */
        if (s_wk.st != WK_HAMI && wlx >= -2 && wlx <= 66) {
            wk_px(wlx, wy - 4, 0, 0, 0);
            wk_px(wlx - 1, wy - 4, 8, 14, 9);
            wk_px(wlx + 1, wy - 4, 8, 14, 9);
            wk_px(wlx - 1, wy - 1, 12, 20, 14);
            wk_px(wlx + 1, wy - 1, 12, 20, 14);
        }
    }
    if (s_mx == MX_TXT) {
        static const char *L[3] = { "WELCOME TO", "THE REAL",
                                    "WORLD" };
        for (int li = 0; li < 3; li++) {
            int len = (int)strlen(L[li]);
            int x0 = (64 - len * 4 + 1) / 2;
            int y0 = 21 + li * 8;
            for (int ci = 0; ci < len; ci++) {
                char ch = L[li][ci];
                if (ch == ' ') continue;
                const uint8_t *gl = fw_font[fw_glyph(ch)];
                for (int ry = 0; ry < 5; ry++)
                    for (int rx = 0; rx < 3; rx++)
                        if (gl[ry] & (uint8_t)(4 >> rx))
                            wk_px(x0 + ci * 4 + rx, y0 + ry,
                                  120, 255, 140);
            }
        }
    }
    if (s_mx == MX_BACK) {
        for (int cx = 0; cx < 64; cx++) {       /* colour deposits */
            int64_t d0 = (int64_t)(mx_h((uint32_t)(cx * 7 + 13))
                                   % 900) * 1000;
            int head = (int)((mt - d0) / 45000);
            if (head >= 0 && head <= 63)
                wk_px(cx, head, 200, 255, 205);
        }
    }
}

static void wk_sprite(int lx, int y, int64_t t)
{
    bool a = (s_wk.phase >> 2) & 1;
    uint8_t br = 213, bg = 194, bb = 167;
    uint8_t sr, sg, sb;
    hsv_rgb((uint16_t)((t / 90000) % 360), 230, 255, &sr, &sg, &sb);
    int squat = (s_wk.st == WK_CROUCH || s_wk.st == WK_LAND ||
                 s_wk.st == WK_FIREB || s_wk.st == WK_RIDE) ? 2
              : (s_wk.st == WK_SIT || s_wk.st == WK_SETUP ||
                 s_wk.st == WK_PACK || s_wk.st == WK_FIRES ||
                 s_wk.st == WK_FIRED) ? 3 : 0;
    for (int dy2 = -11 + squat; dy2 <= -9 + squat; dy2++)
        for (int dx2 = -1; dx2 <= 1; dx2++)
            wk_px(lx + dx2, y + dy2, br, bg, bb);
    int scarf_stream = (s_wk.st == WK_JUMP ||
                        (s_wk.st == WK_RIDE && fabsf(s_wk.vx) > 0.8f)) ? 2 : 0;
    if (s_wk_alt_scarf) { sr = 22; sg = 148; sb = 138; }
    wk_px(lx, y - 8 + squat, sr, sg, sb);
    wk_px(lx - s_wk.dir, y - 8 + squat, sr, sg, sb);
    wk_px(lx - (2 + scarf_stream) * s_wk.dir,
          y - 8 + squat + (a ? 1 : 0), sr, sg, sb);
    if (scarf_stream)
        wk_px(lx - 4 * s_wk.dir, y - 7, sr, sg, sb);
    for (int dy2 = -7 + squat; dy2 <= -3; dy2++)
        wk_px(lx, y + dy2, br, bg, bb);
    if (s_wk.st == WK_CROUCH) {            /* wind-up: power sparkles */
        wk_px(lx - 1, y - 2, br, bg, bb);
        wk_px(lx + 1, y - 2, br, bg, bb);
        wk_px(lx - 1, y - 1, br, bg, bb);
        wk_px(lx + 1, y - 1, br, bg, bb);
        int ph = s_wk.phase & 7;
        uint8_t pr, pg, pb;
        hsv_rgb((uint16_t)((t / 20000) % 360), 255, 255, &pr, &pg, &pb);
        wk_px(lx, y - 12 - (ph & 3), pr, pg, pb);
        wk_px(lx + ((ph & 1) ? 1 : -1), y - 13 - (ph >> 2), pr, pg, pb);
    } else if (s_wk.st == WK_JUMP) {       /* legs tucked, flying */
        wk_px(lx - s_wk.dir, y - 2, br, bg, bb);
        wk_px(lx, y - 1, br, bg, bb);
        wk_px(lx - 1, y - 9, br, bg, bb);  /* arms back */
        wk_px(lx + 1, y - 9, br, bg, bb);
    } else if (s_wk.st == WK_LAND) {       /* squash */
        wk_px(lx - 2, y - 1, br, bg, bb);
        wk_px(lx + 2, y - 1, br, bg, bb);
        wk_px(lx - 1, y - 1, br, bg, bb);
        wk_px(lx + 1, y - 1, br, bg, bb);
    } else if (s_wk.st == WK_SIT || s_wk.st == WK_SETUP ||
               s_wk.st == WK_PACK || s_wk.st == WK_FIRES ||
               s_wk.st == WK_FIRED) {
        /* seated: legs forward, hands in lap, watching the world */
        wk_px(lx - 1, y - 4, br, bg, bb);          /* lap hands */
        wk_px(lx + s_wk.dir, y - 2, br, bg, bb);   /* legs fwd */
        wk_px(lx + 2 * s_wk.dir, y - 1, br, bg, bb);
        if (s_wk.phase) {                     /* THE PARASOL */
            int ux = lx + 4 * s_wk.dir * -1;  /* planted beside him */
            int hh = 10;
            if (s_wk.st == WK_SETUP)
                hh = 10 - (int)s_wk.timer;    /* rises as he sets */
            if (s_wk.st == WK_PACK)
                hh = (int)s_wk.timer + 2;     /* sinks as he packs */
            if (hh < 0) hh = 0;
            for (int dy3 = 1; dy3 <= hh; dy3++)
                wk_px(ux, y - dy3, 240, 240, 240);   /* pole */
            if (hh >= 8) {
                int spn = hh >= 10 ? 3 : hh - 7;
                for (int i = -spn; i <= spn; i++) {
                    uint8_t cr9, cg9, cb9;
                    hsv_rgb((uint16_t)(((t / 90000) +
                            (i + 3) * 51) % 360), 235, 255,
                            &cr9, &cg9, &cb9);
                    wk_px(ux + i, y - hh - 1, cr9, cg9, cb9);
                    if (i > -spn && i < spn)
                        wk_px(ux + i, y - hh - 2, cr9, cg9, cb9);
                }
            }
        }
    } else if (s_wk.st == WK_BASE) {
        int ph = s_wk.phase;
        if (ph <= 1) {                        /* tucked, head-down-ish */
            wk_px(lx - s_wk.dir, y - 2, br, bg, bb);
            wk_px(lx, y - 1, br, bg, bb);
        } else if (ph <= 3) {                 /* under canopy: dangle */
            wk_px(lx, y - 2, br, bg, bb);
            wk_px(lx, y - 1, br, bg, bb);
            wk_px(lx - 1, y - 10, br, bg, bb);   /* hands on risers */
            wk_px(lx + 1, y - 10, br, bg, bb);
        }
        if (ph >= 1 && ph <= 3) {             /* the rainbow ram-air */
            int wspan = ph == 1 ? 3 + (6 - (int)s_wk.timer) : 9;
            if (wspan > 9) wspan = 9;
            int half = wspan / 2;
            for (int i = -half; i <= half; i++) {
                uint8_t cr9, cg9, cb9;
                hsv_rgb((uint16_t)(((t / 90000) +
                        (i + half) * 36) % 360), 235, 255,
                        &cr9, &cg9, &cb9);
                wk_px(lx + i, y - 16, cr9, cg9, cb9);
                if (i > -half && i < half)
                    wk_px(lx + i, y - 15, cr9, cg9, cb9);
            }
            wk_px(lx - half, y - 13, 255, 255, 255);  /* lineset */
            wk_px(lx + half, y - 13, 255, 255, 255);
            wk_px(lx - 1, y - 12, 255, 255, 255);
            wk_px(lx + 1, y - 12, 255, 255, 255);
        }
        if (ph >= 4) {                        /* grounded rituals */
            int gx = lx - s_wk.dir * 3;
            int wob = (ph == 5) ? (((int)s_wk.timer & 3) < 2 ? 1
                                                             : -1)
                                : 0;
            int span = (ph == 6) ? 1 + (int)s_wk.timer / 4 : 4;
            for (int i = -span; i <= span; i++) {
                uint8_t cr9, cg9, cb9;
                hsv_rgb((uint16_t)(((t / 90000) +
                        (i + span) * 36) % 360), 235, 255,
                        &cr9, &cg9, &cb9);
                wk_px(gx + i + wob, y - 1 - ((i & 1) ? 1 : 0),
                      cr9, cg9, cb9);
            }
        }
    } else if (s_wk.st == WK_RIDE) {
        /* THE NIGHT RIDE: a little cycle - two wheels, a rainbow-lit
           frame, a headlight - and behind it a light trail in every
           colour, as long as he is fast. Pure f(pose, t). */
        int8_t d = s_wk.dir;
        float sp = fabsf(s_wk.vx);
        int L = (int)(sp * 9.0f);
        if (L > 18) L = 18;
        for (int i = 0; i < L; i++) {             /* the light trail */
            uint8_t cr9, cg9, cb9;
            uint8_t v9 = (uint8_t)(255 - (i * 200) / (L ? L : 1));
            hsv_rgb((uint16_t)(((t / 12000) + (uint32_t)i * 20) % 360), 255,
                    v9, &cr9, &cg9, &cb9);
            wk_px(lx - (5 + i) * d, y - 2, cr9, cg9, cb9);
            if (i < L / 2)
                wk_px(lx - (5 + i) * d, y - 3, cr9 / 3, cg9 / 3, cb9 / 3);
        }
        const int wx[2] = { lx - 3 * d, lx + 3 * d };
        for (int w = 0; w < 2; w++) {             /* wheels: tyre + hub */
            for (int dy3 = -1; dy3 <= 1; dy3++)
                for (int dx3 = -1; dx3 <= 1; dx3++) {
                    bool hub = !dx3 && !dy3;
                    bool spoke = ((s_wk.phase >> 1) & 1) ? (dx3 == 0)
                                                         : (dy3 == 0);
                    uint8_t c9 = hub ? 200 : spoke ? 120 : 70;
                    wk_px(wx[w] + dx3, y - 2 + dy3, c9, c9, (uint8_t)(c9 + 20));
                }
        }
        for (int k = 0; k < 6; k++) {             /* the frame, rainbow-lit */
            uint8_t cr9, cg9, cb9;
            hsv_rgb((uint16_t)(((t / 30000) + (uint32_t)k * 60) % 360), 220,
                    255, &cr9, &cg9, &cb9);
            int fx = lx + (k - 2) * d;
            wk_px(fx, y - 3 - (k >= 4 ? 1 : 0), cr9, cg9, cb9);
        }
        wk_px(lx + 3 * d, y - 5, 200, 200, 210);   /* fork + bar */
        wk_px(lx + 2 * d, y - 6, 200, 200, 210);
        wk_px(lx + d, y - 5, br, bg, bb);         /* hands on the bar */
        wk_px(lx + 4 * d, y - 4, 255, 250, 220);  /* the headlight */
        wk_px(lx + 5 * d, y - 4, 120, 110, 70);   /* ...and its glow */
        wk_px(lx + 6 * d, y - 4, 50, 46, 30);
    } else if (s_wk.st == WK_POP) {
        uint8_t pr, pg, pb;                        /* arrival sparkle */
        hsv_rgb((uint16_t)((t / 15000) % 360), 255, 255, &pr, &pg, &pb);
        wk_px(lx - 3, y - 6, pr, pg, pb);
        wk_px(lx + 3, y - 8, pr, pg, pb);
        wk_px(lx - 2, y - 11, pr, pg, pb);
        wk_px(lx + 2, y - 3, pr, pg, pb);
        wk_px(lx - 1, y - 1, br, bg, bb);
        wk_px(lx + 1, y - 1, br, bg, bb);
    } else if (s_wk.st == WK_LADDER || s_wk.st == WK_SHIMMY) {
        wk_px(lx - 1, y + (a ? -8 : -6), br, bg, bb);
        wk_px(lx + 1, y + (a ? -6 : -8), br, bg, bb);
        wk_px(lx - 1, y - (a ? 1 : 2), br, bg, bb);
        wk_px(lx + 1, y - (a ? 2 : 1), br, bg, bb);
    } else if (s_wk.st == WK_SLIDE) {
        wk_px(lx - 1, y - 9, br, bg, bb);
        wk_px(lx + 1, y - 9, br, bg, bb);
        wk_px(lx - s_wk.sdir * 3, y - 5, 48, 66, 89);
        wk_px(lx - s_wk.sdir * 5, y - 4, 26, 36, 58);
        wk_px(lx - 1, y - 1, br, bg, bb);
        wk_px(lx + 1, y - 1, br, bg, bb);
    } else if (s_wk.st == WK_FALL) {
        wk_px(lx - 1, y - 8, br, bg, bb);
        wk_px(lx + 1, y - 8, br, bg, bb);
        wk_px(lx - 1, y - 1, br, bg, bb);
        wk_px(lx + 1, y - 1, br, bg, bb);
    } else if (s_wk.st == WK_IDLE) {
        wk_px(lx - 1, y - 5, br, bg, bb);
        wk_px(lx + 1, y - 5, br, bg, bb);
        wk_px(lx - 1, y - 1, br, bg, bb);
        wk_px(lx + 1, y - 1, br, bg, bb);
    } else {
        int8_t d = s_wk.dir;
        if (a) {
            wk_px(lx + d, y - 2, br, bg, bb);
            wk_px(lx + 2 * d, y - 1, br, bg, bb);
            wk_px(lx - d, y - 2, br, bg, bb);
            wk_px(lx - 2 * d, y - 1, br, bg, bb);
            wk_px(lx - d, y - 6, br, bg, bb);
            wk_px(lx + d, y - 5, br, bg, bb);
        } else {
            wk_px(lx, y - 2, br, bg, bb);
            wk_px(lx, y - 1, br, bg, bb);
            wk_px(lx + d, y - 2, br, bg, bb);
            wk_px(lx + d, y - 6, br, bg, bb);
            wk_px(lx - d, y - 5, br, bg, bb);
        }
    }
}

/* WALK STATS (0.74.2, the owner: "I have never seen our walker base jump
   ... how can we tell if that code path ever runs?"): every state the
   walker ENTERS, as this panel drew it - counted on the render side, so a
   re-run of the past or the shadow's look ahead never counts - with when
   it last happened. Bookkeeping only: no step reads it. 'walk stats'. */
EXT_RAM_BSS_ATTR static uint32_t s_wst_n[WK_NSTATES];
EXT_RAM_BSS_ATTR static int64_t s_wst_last[WK_NSTATES];   /* uptime of the
                                                         last entry */
static int64_t s_wst_on_us, s_wst_last_t;    /* walker time, the last frame */
static uint8_t s_wst_prev = 0xFF;
static void wk_stats_note(int64_t t)
{
    int64_t up = esp_timer_get_time();
    if (s_wst_last_t && up - s_wst_last_t < 500000)
        s_wst_on_us += up - s_wst_last_t;      /* the pattern was up */
    s_wst_last_t = up;
    uint8_t st = s_wk.st;
    if (st < WK_NSTATES && st != s_wst_prev) {
        s_wst_n[st]++;
        s_wst_last[st] = up;
    }
    s_wst_prev = st;
    (void)t;
}

void whm_ui_walk_seen(void)
{
    static const char *nm[WK_NSTATES] = { "walk", "climb", "ladder",
        "slide", "fall", "idle", "crouch", "jump", "land", "go-chair",
        "setup", "sit", "pack", "shimmy", "pop", "BASE JUMP", "go-fire",
        "fire-build", "fire-sit", "fire-douse", "go-hammock", "ham-setup",
        "hammock", "ham-down", "ride" };
    int64_t up = esp_timer_get_time();
    unsigned m = (unsigned)(s_wst_on_us / 60000000LL);
    printf("walk stats: the states this panel drew the walker enter since "
           "boot (%uh%02um of walker on this panel)\n", m / 60, m % 60);
    for (int i = 0; i < WK_NSTATES; i++) {
        if (i == WK_RIDE && !s_wst_n[i]) continue;   /* a secret till seen */
        if (!s_wst_n[i]) {
            printf("  %-11s       0   never\n", nm[i]);
            continue;
        }
        unsigned ago = (unsigned)((up - s_wst_last[i]) / 1000000LL);
        printf("  %-11s %7lu   last %u:%02u:%02u ago\n", nm[i],
               (unsigned long)s_wst_n[i], ago / 3600, (ago / 60) % 60,
               ago % 60);
    }
    printf("  (a base jump needs a top-level edge with clear air below and "
           "a 1-in-10 roll there: about once per 6-7 h of walker)\n");
}

/* THE LEDGER'S LINES (0.74.2-rc3: out of pat_walker, never inlined - the
   [W] printf's 25 arguments and the [P] buffers sat in pat_walker's frame
   on every path of the display task; at -O2 that took its stack margin) */
static __attribute__((noinline)) void wk_diag_lines(uint32_t want, float cam)
{
    static const char *stn[] = { "WALK","CLMB","LADR",
        "SLID","FALL","IDLE","CRCH","JUMP","LAND",
        "GOCH","SETP","SIT ","PACK","SHIM","POP ",
        "BASE","GOFR","FIRB","FIRS","FIRD",
        "GOHM","HAMS","HAMI","HAMD","RIDE" };
    uint8_t sti = s_wk.st < WK_NSTATES ? s_wk.st : 0;
    whm_ltsf("[W] step=%lu lag=%ld st=%s own=%u%s "
             "sx=%+.1f cam=%.1f kf ok=%lu or=%lu snap=%lu "
             "stale=%lu wm=%lu ms=%lu pr=%d pn=%ld "
             "tx=%lu rx=%lu draw<=%.1fms flip late=%lu/%.1fms "
             "lost=%lu%s\n",
             (unsigned long)s_wk_steps,
             (long)((int64_t)want - (int64_t)s_wk_steps),
             stn[sti],
             (unsigned)s_wko.owner,
             wk_i_own() ? "/ME" : "",
             (double)(s_wk.x - cam),
             (double)cam,
             (unsigned long)s_wkf_ok,
             (unsigned long)s_or_ok,
             (unsigned long)s_wkf_snap,
             (unsigned long)s_wkf_stale,
             (unsigned long)s_wk_wm,
             (unsigned long)s_wk_ms,
             ({ int pr9 = 0;
                for (int q9 = 0; q9 < WKF_N; q9++)
                    if (s_wkf[q9].valid &&
                        s_wkf[q9].step > s_wk_steps) pr9++;
                pr9; }),
             ({ long pn9 = -1;
                for (int q9 = 0; q9 < WKF_N; q9++)
                    if (s_wkf[q9].valid &&
                        s_wkf[q9].step > s_wk_steps) {
                        long d9 = (long)(s_wkf[q9].step
                                  - s_wk_steps);
                        if (pn9 < 0 || d9 < pn9) pn9 = d9;
                    }
                pn9; }),
             (unsigned long)s_wk_txn,
             (unsigned long)s_wk_rxn,
             (double)s_ln_draw_max / 1000.0,
             (unsigned long)s_ln_late,
             (double)s_ln_late_max / 1000.0,
             (unsigned long)s_ln_lost,
             s_wk_replaying ? " REPLAY" : "");
    s_ln_draw_max = 0;           /* per [W] line */
    wp_print();                          /* [P]: the frame's budget */
}

static int64_t s_fw_woke;          /* (ui_frame_wait_ex) */
static void pat_walker(int64_t t)
{
    s_mx_ft = t;                       /* (0.75.0) the palette's clock */
    mx_turns();                        /* ... and its turns, here */
    wp_begin(s_fw_woke);               /* the frame's budget (rc3) */
    wk_cam_tick(t);
    wander_load();
    wk_sky_prime();                    /* the sky clock, outside the sim */
    wk_inputs_drain();                 /* the queue into the log */
    wk_kf_drain();                     /* the beacons, on this task */
    wp_switch(WP_SIM);
    uint8_t n = s_w_n;
    int64_t anchor = wk_window_of(t);
    if (anchor != s_wk_anchor) {
        /* the NEXT window is a rollover; anything else - pattern entry
           (anchor invalidated), boot, a TSF jump - is a re-entry */
        bool rollover = s_wk_anchor >= 0 &&
            anchor == wk_window_of(wk_window_end(s_wk_anchor));
        if (s_wk_anchor >= 0 && !rollover) {
            /* 0.74.0 (FS-13): this compared WINDOW indices with
               1,000,000 (~19 years of windows) and never fired */
            whm_ltsf("walker: RE-ANCHOR %+lld windows (%+.0f s) - the clock "
                     "moved, the world rebases\n",
                     (long long)(anchor - s_wk_anchor),
                     (double)(anchor - s_wk_anchor) *
                         ((double)WK_ANCHOR_US / 1e6));
        }
        /* is an owner audible RIGHT NOW? (any authentic keyframe inside
           the seize window - heard even while this unit showed other
           screens). Read before respawn resets the book. */
        bool heard = s_wko.rx_us > 0 && t >= s_wko.rx_us &&
                     t - s_wko.rx_us < 3500000;
        s_wk_anchor = anchor;
        s_wk_steps = 0;            /* THE ORDERED EPOCH: settle the
            camera into the new window BEFORE respawn computes its
            spawn-x - last epoch's turn spawned the walker 636 px
            into the OLD world (ledger-caught), then the next
            frame's cam rewind stranded him in the wilderness for
            80 s of walking home. Steps first, cam second, spawn
            third. */
        wk_origin_set(anchor);            /* ONE CAMERA origin: pure
                        f(anchor), identical on every unit - and since
                        0.74.2 (FS-11) the world's 0: the camera starts
                        at 0 px in every window */
        s_cam_acc = 0.0;
        wk_cam_sync();                    /* progress mark reset */
        wk_respawn(anchor * WK_ANCHOR_US, n);
        /* THE SPEED A WINDOW STARTS AT (0.74.2, FS-4): the speed the user
           set, carried over a turn - or, for a panel that didn't run the
           last window, the newest speed input it heard before this one.
           The ramp itself starts fresh: the old ramp's step mark used to
           leak into the new window (steps restart), replaying the old
           ramp over its first minutes. */
        if (!rollover) s_spd_user = wk_speed_before(anchor);
        s_scr_from = s_scr_to = s_spd_user;
        s_scr_step = 0;
        s_wk_scroll = s_spd_user;
        /* ANCHOR ROLLOVER HYGIENE: step numbers restart each window,
           so old-window watermarks would reject every new beacon
           (referee deaf, ownership frozen ~10 min) and stale ring
           entries would false-compare on colliding small steps.
           Clear all step-keyed state at the shared boundary - every
           unit does this at the same anchor, symmetrically. */
        s_wko.ev_step = 0;
        s_wko.own_tsf = 0;
        memset(s_wkf, 0, sizeof(s_wkf));
        s_wk_last_chunk = INT32_MIN;
        memset(s_wkh, 0, sizeof(s_wkh));
        s_wkh_w = 0;
        if (!rollover && heard) {
            /* RE-ENTRY WITH A LIVE OWNER (0.74.0, the architecture
               review's FS-10): the Cold Open crowns strip 0 by local law
               - right when the whole fleet turns the window together,
               wrong for ONE unit coming back: its first keyframes
               outranked the real owner's last claim and every panel
               adopted its freshly replayed walker - he teleported. Crown
               nobody: the real owner's next keyframe crowns itself
               (own_tsf 0 takes any claim); 3.5 s of silence falls back
               to the geometric seize below. */
            s_wko.owner = 0xFF;
            s_wko.burst = 0;
            s_wk_synced = false;        /* until the owner's WORLD */
            whm_ltsf("walker: re-entry - listening for the owner\n");
        } else {
            s_wk_synced = true;         /* a turn, or nobody to agree with */
        }
        s_wko.ho_to = 0xFF;
    }
    uint32_t want = (uint32_t)((t - s_wk_anchor * WK_ANCHOR_US)
                               / WK_TICK_US);
    if (s_wko.resync) {          /* a seize or a snap storm: restart
                                     the silence clock */
        s_wko.resync = 0;
        /* NO STEP IS EVER SKIPPED (0.74.0, caught by the two-panel
           harness): this used to jump the counter to 'want' - "pay no
           step debt". A live unit owes 0 or 1 step, so a seize silently
           dropped one step of the world: the new owner, and every
           follower that adopted it, ran one step off the pure timeline,
           and a panel that re-entered later replayed the TRUE timeline -
           60 px away. Real debt (a stalled task) is paid by the quiet
           replay below like any other. */
        s_wko.rx_us = whm_wifi_tsf_now();
    }
    if (s_wk_steps <= want && wk_rollback(n))   /* a late input: re-run */
        s_wk_world_poke = true;
    while (s_wk_steps < want) {
        int64_t ts = s_wk_anchor * WK_ANCHOR_US +
                     (int64_t)(s_wk_steps + 1) * WK_TICK_US;
        /* THE QUIET REPLAY: while fast-forwarding history, wall
           time races sim time - so every ownership organ (silence,
           seize, Edge-Law handoff, keyframe TX) fired against a
           clock the sim hadn't reached, bursting ANCIENT poses the
           peer then adopted: instant cross-contamination, before
           either sim reached "now". During replay the book is
           read-only and the wire is silent. */
        bool wk_live = (want - s_wk_steps) <= 3;
        s_wk_replaying = !wk_live;
        /* THE LATE PATH (0.74.0, B-11): an input of this window whose
           step this sim already took - it arrived after its moment -
           applies at THIS step. Never in the shadow: there is no shadow
           here. USER mode still ends 300 steps after the sender's stamp,
           on every unit at once. */
        /* (0.74.2) only an input older than the kept past lands here;
           a younger one is re-run into its own step (wk_rollback) */
        for (int ii = 0; ii < WKI_N; ii++) {
            if (s_wki[ii].valid && !s_wki[ii].done &&
                s_wki[ii].anchor == s_wk_anchor &&
                s_wki[ii].step < s_wk_steps &&
                !wk_ring_get(s_wki[ii].step))
                s_wki[ii].step = s_wk_steps;
        }
        wk_ring_put();                 /* the world before this step */
        wk_advance_one(ts, n);         /* cling, step, camera: the ONE
                                          definition the shadow shares */
        if ((s_wk_steps % 32u) == 0u && s_w_n > 1) {
            int w9 = s_or_wr & 7;      /* the ladder's rung */
            wk_oracle_hash(&s_or_h[w9], &s_or_hs[w9]);
            s_or_step[w9] = s_wk_steps;
            s_or_a8[w9] = (uint8_t)s_wk_anchor;
            s_or_wr++;
            /* FINAL RUNGS ONLY (0.74.2): a rollback can rewrite the last
               WKR_N steps, so a rung is published - and judged - once it
               is that old; until then it may still change */
            for (int i2 = 0; i2 < 4; i2++)
                if (s_orx[i2].valid &&
                    s_orx[i2].step + WKR_N <= s_wk_steps)
                    wk_oracle_judge(i2);
            if (!s_wk_replaying && whm_sync_is_conductor() &&
                s_wk_steps >= WKR_N) {
                uint32_t fs = s_wk_steps - WKR_N;
                for (int q = 0; q < 8; q++)
                    if (s_or_step[q] == fs &&
                        s_or_a8[q] == (uint8_t)s_wk_anchor) {
                        wp_enter(WP_TX);
                        whm_sync_oracle_send((uint8_t)s_wk_anchor, fs,
                                             s_or_h[q], s_or_hs[q]);
                        wp_leave();
                        break;
                    }
            }
        }
        if (s_w_n > 1 && !wk_i_own() && wk_live) {
            /* THE OWNER'S PROMISE, AUDITED - NEVER ADOPTED (0.74.2). Until
               0.74.1 a follower copied the owner's pose from every keyframe
               ("adopt always"): 14 of the world's fields, never the control
               block, the camera, the scroll ramp, the reward ring or the
               show. A follower that had missed one input took the pose and
               kept its own USER-mode clock: out of step again 10 s later
               (the 0.74.0 review held two panels apart for 17 s this way),
               and the wire's float x is 0.5 px coarse on a 92-day router.
               Healing is now the WORLD packet's job (wk_world_judge: the
               whole record, exact). Here the promise only keeps score. */
            for (int i = 0; i < WKF_N; i++) {
                if (s_wkf[i].valid && s_wkf[i].step < s_wk_steps) {
                    s_wkf[i].valid = 0;      /* expired unverified */
                    s_wk_ms++;
                }
                if (!s_wkf[i].valid || s_wkf[i].step != s_wk_steps)
                    continue;
                s_wkf[i].valid = 0;
                /* the wire is absolute and float: compare like with like,
                   with the float's own coarseness as the tolerance */
                double ax = (double)s_org_abs + (double)s_wk.x;
                double dx = (double)s_wkf[i].x - ax;
                double tol = 0.75 + fabs(ax) * (1.0 / 8388608.0);
                int dyv = (int)s_wkf[i].yq1 -
                          (int)lroundf(s_wk.y * 2.0f);
                if (dx > tol || dx < -tol || dyv > 2 || dyv < -2 ||
                    s_wkf[i].st != (uint8_t)s_wk.st)
                    s_wkf_snap++;            /* a divergence: WORLD heals */
                else
                    s_wkf_ok++;
                break;
            }
        }
        if (s_w_n > 1 && wk_i_own()) {
            float sxh = s_wk.x - wk_cam(ts);
            int ns = wk_own_strip(s_wk.x, wk_cam(ts), (int)s_w_n);
            bool inw = sxh >= 0.0f && sxh < (float)s_w_n * 64.0f;
            float frh = inw ? sxh - (float)ns * 64.0f : 32.0f;
            /* off-world: closest-panel resolves IMMEDIATELY (frh
               forced mid-band); interior keeps the deadband. */
            /* DEADBAND (owner's flap): for n=2 the leash center
               IS the bezel - he lives at the seam, ownership
               flipped at walking frequency, every flip opened a
               keyframe gap that tripped "silent". Hand off only
               once he is genuinely INSIDE the new strip. */
            if (wk_live &&
                ns >= 0 && ns < (int)s_w_n && ns != (int)s_w_idx
                && frh >= 4.0f && frh <= 60.0f &&
                ts >= s_strip_absent[ns & 15]) {   /* declined lately */
                s_wko.owner = (uint8_t)ns;      /* HANDOFF */
                s_wko.own_tsf = whm_wifi_tsf_now();
                s_wko.burst = 2;
                s_wko.grace_until = ts + 2000000;
                s_wko.ho_to = (uint8_t)ns;      /* ...until it claims */
                s_wko.ho_at = s_wko.own_tsf;
                s_wko.ho_heard = 0;
                whm_ltsf("walker: handoff -> strip %d\n", ns);
            }
        }
        s_wk_steps++;
    }
    s_wk_replaying = false;
    wp_switch(WP_POST);
    /* while I own him, the silence I would seize against is my own: it
       starts when I stop owning (0.74.2 - the geometric guard on the seize
       hid this; a unit that had just handed him off found 10 s of
       "silence" and seized him straight back, every step) */
    if (wk_i_own()) s_wko.rx_us = t;
    /* THE DECLINED BATON (0.74.2, the 0.74.0 review's R4): the strip I
       handed him to never claimed him - it is showing another screen. Its
       silence used to leave him ownerless for as long as he stayed in its
       strip (the geometric seize waited for him to come back to mine).
       2.5 s without its beacon - a round trip through an AP's DTIM hold
       is up to ~0.7 s at 307 ms, ~2.1 s at 1 s - take him back, and
       don't hand him there again for 10 s. */
    if (s_wko.ho_to != 0xFF) {
        if (s_wko.ho_heard || s_wko.owner != s_wko.ho_to) {
            s_wko.ho_to = 0xFF;
        } else if (t - s_wko.ho_at > 2500000) {
            uint8_t gone = s_wko.ho_to;
            s_wko.ho_to = 0xFF;
            s_strip_absent[gone & 15] = t + 10000000;
            s_wko.owner = s_w_idx;
            s_wko.own_tsf = whm_wifi_tsf_now();
            s_wko.burst = 2;
            s_wko.grace_until = 0;
            whm_ltsf("walker: strip %u isn't showing me - keeping the "
                     "walker\n", (unsigned)gone);
        }
    }
    if (s_w_n > 1) {
        wk_world_judge(n);             /* the owner's world, exactly */
        wk_world_send();               /* (owner) mine */
    }
    fw_frame(t);                       /* the sky, to this frame's t */
    wk_show_announce(t);               /* (conductor) its zone label */
    whm_display_direct();              /* (rc5) this frame's draw buffer:
                                          wk_px writes it directly until
                                          the flip */
    wp_switch(WP_SKY);

    float cam = wk_cam(t);
    int ox = (int)lroundf(cam) + (int)s_w_idx * 64;
    float f = wk_daylight_at(t);
    {   /* DAYCLOCK tx: 1 Hz from the conductor - observers
           render THIS sky, whatever their host clocks think. Since
           0.74.1 the minutes are the fleet sky clock's (the panels'
           own sky), which is also how a panel learns the anchor's
           zone (whm_ui_sky_tz). */
        static int64_t s_day_tx;
        int64_t nw9 = esp_timer_get_time();
        if (whm_sync_is_conductor() && nw9 - s_day_tx > 1000000) {
            s_day_tx = nw9;
            struct tm lt9;
            uint16_t mo = 0;
            if (wk_wall_tm(t, &lt9))
                mo = (uint16_t)(lt9.tm_hour * 60 + lt9.tm_min);
            wp_enter(WP_TX);
            whm_sync_dayclock_send(
                (uint8_t)(f * 255.0f + 0.5f), mo);
            wp_leave();
        }
    }
    wk_sky(t, cam, (int)s_w_idx, f);
    wp_switch(WP_BACK);
    wk_wonders(t, cam, (int)s_w_idx, f); /* home, occasionally */
    wk_flora(cam, (int)s_w_idx, f, t);   /* behind platforms */
    wk_birds(t, cam, (int)s_w_idx, f, wk_synth_at(t));
    if (s_fwr.kind == 0xFF) fw_render();   /* fw sparkle: behind the land */

    wp_switch(WP_LAND);
    /* ground - carved by gaps, planked by bridges. The plain ground in
       runs (rc4): three rects a run, not three pixels a column - the
       same pixels (the walker harness's HX_FBDUMP proof) */
    int32_t id0 = wk_cid((float)ox);
    const wchunk_t *gch[3];           /* the three chunks, looked up once */
    for (int d = 0; d <= 2; d++) gch[d] = wk_chunk(id0 + d);
    int run0 = -1;                    /* the plain run being gathered */
    for (int x = 0; x <= W; x++) {
        int32_t wx = ox + x;
        bool gap = false, bridge = false;
        for (int d = 0; x < W && d <= 2; d++) {
            const wchunk_t *c = gch[d];
            if (c->gap_w && wx >= c->gap_x &&
                wx < c->gap_x + c->gap_w) {
                gap = true;
                bridge = c->bridged;
            }
        }
        if (x < W && !gap) {
            if (run0 < 0) run0 = x;
            continue;
        }
        if (run0 >= 0) {
            wk_rect(run0, 58, x - run0, 1, 11, 16, 11);
            wk_rect(run0, 59, x - run0, 1, 5, 8, 5);
            wk_rect(run0, 60, x - run0, 1, 2, 3, 3);
            run0 = -1;
        }
        if (x == W) break;
        if (bridge) {
            wk_px(x, 58, 79, 42, 11);      /* planks */
            wk_px(x, 59, 40, 22, 6);
            if ((wx & 3) == 0) wk_px(x, 57, 96, 52, 14);  /* rail */
        } else {
            wk_px(x, 60, 1, 1, 2);          /* the pit yawns */
            wk_px(x, 61, 1, 1, 2);
        }
    }
    for (int d = 0; d <= 2; d++) {
        const wchunk_t *c = wk_chunk(id0 + d);
        if (c->house_x != WK_NOHOUSE) {     /* a house, windows warm */
            int hx = (int)(c->house_x - ox);
            wk_rect(hx, 46, 14, 12, 34, 22, 12);  /* rects (rc4) */
            for (int rr = 0; rr < 5; rr++)   /* roof */
                wk_rect(hx + rr, 45 - rr + 4, 14 - 2 * rr, 1, 70, 16, 8);
            wk_rect(hx + 10, 52, 2, 6, 8, 5, 3);   /* door */
            float wl = 1.0f - f;             /* window glows at night */
            uint8_t wr = (uint8_t)(6 + wl * 150.0f);
            uint8_t wg = (uint8_t)(6 + wl * 95.0f);
            wk_rect(hx + 3, 49, 3, 3, wr, wg, 8);
        }
        /* in rows (rc4): no pixel of a platform is written twice, so
           its rows can go one at a time - the same pixels */
        for (int k = 0; k < c->np; k++) {
            uint8_t py = c->p[k].y;
            int pw = c->p[k].w;
            int lx0 = (int)(c->p[k].x - ox);
            if (pw <= 0) continue;
            if (py <= 14) {                  /* walkable cloud puff */
                wk_px(lx0, py, 120, 122, 132);              /* rims */
                if (pw > 1) wk_px(lx0 + pw - 1, py, 120, 122, 132);
                wk_rect(lx0 + 1, py, pw - 2, 1, 185, 187, 198);
                wk_rect(lx0, py + 1, pw, 1, 95, 98, 112);
                for (int32_t px = c->p[k].x + 1;
                     px < c->p[k].x + pw - 1; px++)
                    if ((px & 3) == 1)
                        wk_px((int)(px - ox), py - 1, 150, 152, 165);
            } else if (py <= 19) {           /* treetop canopy */
                wk_rect(lx0, py, pw, 1, 34, 150, 44);
                wk_rect(lx0, py + 1, pw, 1, 24, 92, 34);
                wk_rect(lx0, py + 2, pw, 1, 8, 44, 14);
                wk_rect(lx0 + pw / 2, py + 3, 1, 2, 52, 28, 8); /* trunk */
            } else {                         /* mossy slab */
                wk_rect(lx0, py, pw, 1, 29, 133, 36);
                wk_rect(lx0, py + 1, pw, 1, 26, 30, 48);   /* floored
                   above the once-shown LSB planes (lsbMsbTransitionBit=1):
                   dim rows shimmered under load */
                wk_rect(lx0, py + 2, pw, 1, 10, 12, 22);
                wk_rect(lx0, py + 3, pw, 1, 5, 6, 12);
            }
        }
        for (int k = 0; k < c->nl; k++) {
            int lx = (int)(c->l[k].x - ox);
            int lh = c->l[k].ybot - c->l[k].ytop + 1;
            wk_rect(lx - 1, c->l[k].ytop, 1, lh, 79, 42, 11);   /* rails */
            wk_rect(lx + 1, c->l[k].ytop, 1, lh, 79, 42, 11);
            for (int y = c->l[k].ytop; y <= c->l[k].ybot; y++)
                if (((y - c->l[k].ytop) & 3) == 1)
                    wk_px(lx, y, 143, 89, 30);          /* rungs */
        }
        for (int k = 0; k < c->ns; k++) {
            int steps = c->s[k].ybot - c->s[k].ytop;
            for (int q = 0; q <= steps; q++) {
                int lx = (int)(c->s[k].x + c->s[k].dir * q - ox);
                wk_px(lx, c->s[k].ytop + q, 98, 126, 158);
                wk_px(lx + c->s[k].dir, c->s[k].ytop + q, 48, 66, 89);
            }
        }
    }
    wp_switch(WP_SCENE);               /* the walker and the shows */
    int wlx = (int)lroundf(s_wk.x) - ox;
    if (s_wk.st == WK_SETUP || s_wk.st == WK_SIT ||
        s_wk.st == WK_PACK) {
        int chx = wlx - s_wk.dir;          /* the little red chair */
        wk_px(chx - 1, (int)s_wk.y - 3, 90, 20, 12);
        wk_px(chx, (int)s_wk.y - 3, 90, 20, 12);
        wk_px(chx + 1, (int)s_wk.y - 3, 90, 20, 12);
        wk_px(chx - 1, (int)s_wk.y - 5, 90, 20, 12);   /* backrest */
        wk_px(chx - 1, (int)s_wk.y - 4, 90, 20, 12);
        wk_px(chx - 1, (int)s_wk.y - 1, 60, 13, 8);    /* legs */
        wk_px(chx + 1, (int)s_wk.y - 1, 60, 13, 8);
    }
    {   /* R2 ack ripple: 240ms cyan ring at the walker on any
           applied input (console / pad / web) - panel-side ack */
        int64_t rdt = t - s_wk_ripple_ts;
        if (s_wk_ripple_ts && rdt >= 0 && rdt < 240000) {
            int rr = 1 + (int)(rdt / 80000);
            int rcx = wlx, rcy = (int)s_wk.y - 3;
            uint8_t rv = (uint8_t)(150 - rdt / 2000);
            wk_px(rcx - rr, rcy, 0, rv, rv);
            wk_px(rcx + rr, rcy, 0, rv, rv);
            wk_px(rcx, rcy - rr, 0, rv, rv);
            wk_px(rcx, rcy + rr, 0, rv, rv);
        }
    }
    if (s_wk.st == WK_FIREB || s_wk.st == WK_FIRES ||
        s_wk.st == WK_FIRED) {              /* Robin's campfire v2 -
                                               savor it: seat +5, log
                                               build, tall warm flame,
                                               smoke + embers on the
                                               wind, all f(t,timer) */
        int fx2 = (int)lroundf(s_fire_x) - ox + 5;
        int fy2 = WK_GROUND;
        uint16_t tb = s_wk.timer;
        bool ston = (s_wk.st != WK_FIREB) || tb <= 100;
        if (ston) {                          /* 4-stone ring */
            wk_px(fx2 - 3, fy2, 70, 70, 78);
            wk_px(fx2 - 2, fy2, 82, 82, 90);
            wk_px(fx2 + 2, fy2, 82, 82, 90);
            wk_px(fx2 + 3, fy2, 70, 70, 78);
        }
        /* three logs, crisscross, accumulating with the fetches */
        bool logA = (s_wk.st != WK_FIREB) || tb <= 88;
        bool logB = (s_wk.st != WK_FIREB) || tb <= 64;
        bool logC = (s_wk.st != WK_FIREB) || tb <= 40;
        if (logA) { wk_px(fx2 - 1, fy2, 96, 62, 26);
                    wk_px(fx2,     fy2, 104, 68, 30); }
        if (logB) { wk_px(fx2,     fy2 - 1, 96, 62, 26);
                    wk_px(fx2 + 1, fy2 - 1, 88, 56, 22); }
        if (logC) { wk_px(fx2 + 1, fy2, 96, 62, 26); }
        int flame = 0;                       /* 0..3 = out..full */
        if (s_wk.st == WK_FIREB && tb <= 24) flame = (24 - tb) / 8;
        else if (s_wk.st == WK_FIRES) flame = 3;
        else if (s_wk.st == WK_FIRED)
            flame = tb > 60 ? 3 : tb > 30 ? (int)(tb - 30) / 10 : 0;
        if (flame > 0) {
            int fl = (int)((t / 90000) & 3);
            int fl2 = (int)((t / 130000) & 7);
            /* base: 3 wide */
            wk_px(fx2 - 1, fy2 - 1, 255, 140, 24);
            wk_px(fx2,     fy2 - 1, 255, (uint8_t)(160 + fl * 20), 30);
            wk_px(fx2 + 1, fy2 - 1, 255, 132, 20);
            if (flame > 1) {
                wk_px(fx2, fy2 - 2, 255, 150, 26);
                wk_px(fx2 + ((fl & 1) ? 1 : -1), fy2 - 2, 255, 110, 16);
            }
            if (flame > 2) {
                wk_px(fx2, fy2 - 3, 255, (uint8_t)(96 + fl * 30), 12);
                if (fl2 >= 5)                /* flicker lick */
                    wk_px(fx2 + ((fl2 & 1) ? 1 : 0), fy2 - 4,
                       255, 90, 10);
                if (fl2 == 7)                /* rare high spark */
                    wk_px(fx2, fy2 - 5, 255, 170, 60);
            }
            /* warm glow on the ground, both sides */
            wk_px(fx2 - 4, fy2, 56, 34, 10);
            wk_px(fx2 + 4, fy2, 56, 34, 10);
            wk_px(fx2 - 2, fy2 + 0, 40, 24, 8);
            /* SMOKE: four puffs rising, leaning with a slow wind */
            for (int k9 = 0; k9 < 4; k9++) {
                int ph = (int)((t / 140000 + k9 * 37) % 14);
                int sy9 = fy2 - 5 - ph;
                if (sy9 < 1) continue;
                int wind = (int)((t / 900000) % 3) - 1;
                int sx9 = fx2 + (ph / 5) * (wind >= 0 ? 1 : -1)
                          + ((ph ^ k9) & 1);
                uint8_t g9v = (uint8_t)(88 - ph * 4);
                wk_px(sx9, sy9, g9v, g9v, (uint8_t)(g9v + 6));
            }
            /* EMBERS: two gentle riders on the column */
            for (int k9 = 0; k9 < 2; k9++) {
                int ep = (int)((t / 110000 + k9 * 53) % 34);
                if (ep >= 20) continue;
                int ey = fy2 - 2 - ep / 3;
                int ex = fx2 + ((ep / 4) & 1) + (ep / 9);
                uint8_t er = (uint8_t)(255 - ep * 7);
                wk_px(ex, ey, er, (uint8_t)(110 - ep * 3), 12);
            }
        }
        if (s_wk.st == WK_FIRES) {           /* marshmallow, stick
                                                reaching the hearth */
            int cyc = (int)(s_wk.timer % 240);
            if (cyc < 150) {
                wk_px(wlx + 2, (int)s_wk.y - 4, 150, 110, 60);
                wk_px(wlx + 3, (int)s_wk.y - 4, 150, 110, 60);
                if (cyc >= 15) {
                    uint8_t mg2 = 238, mb2 = 230;
                    if (cyc < 110) {
                        int sh = (110 - cyc) * 100 / 110;
                        mg2 = (uint8_t)(150 + sh);
                        mb2 = (uint8_t)(90 + sh);
                    }
                    wk_px(wlx + 4, (int)s_wk.y - 4, 240, mg2, mb2);
                }
            }
        }
        if (s_wk.st == WK_FIRED && tb > 30) {
            wk_px(wlx + 2, (int)s_wk.y - 5, 120, 130, 145);
            if (tb <= 60) {
                wk_px(fx2, fy2 - 2 - (int)((60 - tb) / 12),
                   90, 140, 220);
                if (tb < 50) { wk_px(fx2, fy2 - 4, 150, 150, 155);
                               wk_px(fx2 + 1, fy2 - 5, 130, 130, 138); }
            }
        }
    }
    if (s_wk.st == WK_HAMS || s_wk.st == WK_HAMI ||
        s_wk.st == WK_HAMD) {               /* Robin's hammock */
        int hax = (int)lroundf(s_ham_ax) - ox;
        int hbx = (int)lroundf(s_ham_bx) - ox;
        uint16_t tb = s_wk.timer;
        bool sl9 = (s_wk.st == WK_HAMS) ? (tb <= 30)
                 : (s_wk.st == WK_HAMD) ? (tb > 45) : true;
        if (s_wk.st == WK_HAMS && tb > 70) {
            int rp = (int)((90 - tb) / 4);
            wk_px(hax + rp,
                  WK_GROUND - 4 - (rp > 2 ? 1 : 0),
                  180, 160, 120);            /* rope arc */
        }
        if (sl9) {
            for (int hx2 = hax + 1; hx2 < hbx; hx2++)
                wk_px(hx2, WK_GROUND - 3 +
                      ((hx2 > hax + 1 && hx2 < hbx - 1)
                       ? 1 : 0),
                      152, 96, 170);          /* the sling */
            wk_px(hax, WK_GROUND - 4, 180, 160, 120);
            wk_px(hbx, WK_GROUND - 4, 180, 160, 120);
        }
        if (s_wk.st == WK_HAMI) {
            int mid2 = (hax + hbx) / 2;
            uint8_t sr2, sg2, sb2;
            hsv_rgb((uint16_t)((t / 90000) % 360), 230, 255,
                    &sr2, &sg2, &sb2);
            for (int b2 = -1; b2 <= 2; b2++)
                wk_px(mid2 + b2, WK_GROUND - 3,
                      213, 194, 167);         /* lying */
            wk_px(mid2 - 2, WK_GROUND - 4, 213, 194, 167);
            wk_px(mid2 - 3, WK_GROUND - 4, sr2, sg2, sb2);
            if (s_wk.phase == 1) {          /* nap z */
                int zt = (int)(s_wk.timer % 90);
                if (zt < 30)
                    wk_px(mid2, WK_GROUND - 6 - zt / 12,
                          200, 200, 210);
            }
        }
    }
    if (s_wk.st != WK_HAMI && ((wlx >= -6 && wlx <= 70) ||
                               (s_wk.st == WK_RIDE && wlx >= -24 &&
                                wlx <= 88)))      /* the trail reaches */
        wk_sprite(wlx, (int)lroundf(s_wk.y), t);
    /* THE GUARD SCAR (owner's field find): the overlay was braced
       inside the sprite's on-screen check - strips without the
       walker got a green world but NO rain, and the pill text
       strobed with the sprite's presence. Rain, words and the
       colour-back are GLOBAL now; only the costume stays with
       the sprite. */
    wk_matrix_overlay(t, wlx, (int)lroundf(s_wk.y));
    {   /* THE BATON, root C: the entire emit block lived inside
           the sprite's on-screen check - an owner whose LOCAL sim
           drifted the walker off its own screen went SILENT while
           still owning. The baton no longer depends on where this
           replica thinks the walker is standing. Cadence 4 Hz
           (250 ms - the '10Hz' comment was history) -> 30 Hz. */
        if (s_w_n > 1) {
            bool talk = wk_i_own() || t < s_wko.grace_until;
            if (talk && (s_wko.burst ||
                         t - s_wko.last_tx > 33000)) {
                s_wko.last_tx = t;
                if (s_wko.burst) s_wko.burst--;
                wp_enter(WP_KF);
                /* SHADOW SIM: snapshot the COMPLETE sim state, run K
                   future steps through the identical pure machinery
                   (camera advanced per-step so the prediction rides
                   the future camera), capture the promise, restore.
                   Determinism makes clairvoyance free. */
                uint32_t K = (whm_sync_lead_ms() * 3 * 1000)
                             / (uint32_t)WK_TICK_US;
                /* THE NEAR HORIZON: the ring is WKF_N deep with
                   evict-oldest at ~30 frames/s, so a promise for
                   now+K is evicted K-(WKF_N-2) steps BEFORE its
                   appointment - at the old K~45, every clairvoyant
                   frame died ~1.2 s early, ok froze at zero, and
                   pr pinned at 8 forever. The horizon now fits
                   inside the ring: promises keep their dates. */
                if (K < 4) K = 4;
                if (K > (uint32_t)(WKF_N - 2)) K = WKF_N - 2;
                /* never promise past the window: the live world
                   respawns at the anchor boundary, the shadow
                   would not - clamp K inside this window */
                uint32_t win = (uint32_t)(WK_ANCHOR_US / WK_TICK_US);
                if (s_wk_steps + K >= win) {
                    if (win > s_wk_steps + 2) K = win - s_wk_steps - 2;
                    else K = 0;
                }
                bool emit = K > 0;
                if (emit) {
                /* THE SHADOW SNAPSHOT (0.74.0, FS-7): EVERYTHING
                   wk_advance_one() can write. Since 0.74.2 that is the
                   world record (wk_world_t) - the same bytes the rollback
                   ring keeps and the WORLD packet carries.
                   tools/gates/walker_shadow_check.py proves it complete
                   against every write the step can make. */
                wk_world_save(&s_wk_shadow_sv);
                s_wk_shadowing = true;   /* the trace ring proved
                    shadow leakage (triplicated @321/321/320 entries
                    in his log): futures must not write history */
                for (uint32_t k2 = 0; k2 < K; k2++) {
                    int64_t fts = s_wk_anchor * WK_ANCHOR_US +
                                  (int64_t)(s_wk_steps + 1) * WK_TICK_US;
                    wk_advance_one(fts, n);   /* the live loop's step */
                    s_wk_steps++;
                }
                /* THE WHOLE FUTURE POSE (0.74.0, FS-2): 6 of the 14
                   fields - vy spd sdir phase turn_cd fresh - used to go
                   out from the PRESENT, read after the restore below:
                   followers ran the stride K+1 steps old (a different
                   frame on ~25% of walking steps). And the LABEL is the
                   live convention: the pose a follower holds mid-step
                   at counter L is the state after the step at ts(L+1) -
                   so this state, one past its counter, is labelled
                   s_wk_steps - 1. */
                __typeof__(s_wk) fut = s_wk;
                uint32_t fstep = s_wk_steps - 1;
                s_wk_shadowing = false;
                wk_world_load(&s_wk_shadow_sv);
                {
                    static uint8_t wkp_ctr;
                    if (s_wkp_poke || ++wkp_ctr >= 20) {
                        wkp_ctr = 0;
                        s_wkp_poke = false;
                        wp_enter(WP_TX);
                        whm_sync_wkparams_send(s_wk_anchor,
                            s_cam_done,         /* increments in cam */
                            (float)wk_cam_abs(), /* SEMANTIC: cam
                                                   POSITION now, on the
                                                   absolute world */
                            (uint8_t)s_w_n);
                        wp_leave();
                    }
                }
                if (!s_wk_replaying) {
                    s_wk_txn++;
                /* the wire is ABSOLUTE (FS-11): viewers and monitors
                   place him on the absolute world; tgt is a Y on the
                   ladder, the slide, the climb (and the IDLE before it) */
                bool tgt_y = fut.st == WK_CLIMB || fut.st == WK_LADDER ||
                             fut.st == WK_SLIDE || fut.st == WK_IDLE;
                wp_enter(WP_TX);
                whm_sync_wkb_send(s_wko.owner,
                                  (float)((double)s_org_abs + fut.x),
                                  (int8_t)lroundf(fut.y * 2.0f),
                                  (uint8_t)fut.st, (int8_t)fut.dir,
                                  (uint16_t)fut.timer, fstep,
                                  tgt_y ? fut.tgt
                                        : (float)((double)s_org_abs +
                                                  fut.tgt),
                                  fut.vx, fut.vy, fut.spd, fut.sdir,
                                  fut.phase, fut.turn_cd, fut.fresh);
                wp_leave();
                }
                }
                wp_leave();
            }
            /* SEIZE FROM SILENCE (0.74.2, R4): a guarded last resort -
               live only, after true silence - but no longer only for the
               strip he stands in: that strip may be showing another
               screen, and he stayed ownerless for as long as he stood
               there. The silence is staggered by strip (and a panel that
               hasn't judged the owner's world yet waits 2 s more), so the
               first claim is heard before the next timer runs out; the
               Edge Law then hands him to his strip, if it is there. */
            int64_t quiet = 3500000 + (int64_t)s_w_idx * 500000 +
                            (s_wk_synced ? 0 : 2000000);
            if (!s_wk_replaying && !wk_i_own() &&
                t - s_wko.rx_us > quiet) {
                {
                    s_wko.owner = s_w_idx;      /* SEIZE: owner gone */
                    s_wko.own_tsf = whm_wifi_tsf_now();
                    s_wko.burst = 2;
                    s_wko.resync = 1;
                    s_wko.ho_to = 0xFF;
                    s_wk_synced = true;         /* mine is the world now */
                    static int64_t seize_mute;
                    if (t - seize_mute > 1000000) {
                        seize_mute = t;
                        whm_ltsf("walker: owner silent - seizing "
                               "(strip %u)\n", s_w_idx);
                    }
                }
            }
        }
        if (s_walk_diag) {           /* THE WALKER'S LEDGER: after
               the Quiet Replay, a healthy walker is SNAP-silent -
               and silence is indistinguishable from a dead
               diagnostic. One line per second says "quiet because
               correct": step, lag (want-steps; >0 only mid-replay),
               who owns, pose vs cam, and the lifetime keyframe
               verdict counters. 'walk diag off' to hush. */
            static int64_t wl_last;
            if (t - wl_last > 1000000) {
                wl_last = t;
                wp_enter(WP_DIAG);
                wk_diag_lines(want, cam);    /* [W] + [P], off this frame */
                wp_leave();
            }
        }
        /* the plaza is drawn on EVERY panel at the same place on its
           glass (each panel its own stage, like the countdown's digits and
           the zone label) - the look the owner has approved */
        wk_nye_scene(cam, t);
        fw_render_all(t);
        wk_stats_note(t);
    }
    if (s_hud) {                     /* 0.59.3's wrap never landed
                                        here - hud off left this tag
                                        lit; caught by the view */
        char tag[8];
        snprintf(tag, sizeof(tag), "%u/%u", (unsigned)(s_w_idx + 1),
                 (unsigned)n);
        gfx_text(2, 2, tag, 1, 6, 6, 15);
    }
    if (s_hud && !s_wks.kind) {                /* HH:MM, top-right */
        struct tm lt9; suseconds_t us9;
        if (wall_now(&lt9, &us9)) {
            char ck[6];
            snprintf(ck, sizeof(ck), "%02d:%02d",
                     lt9.tm_hour, lt9.tm_min);
            {
                int cw9 = (int)gfx_text_width(ck, 1);
                /* THE RIGHT MARGIN, by the font's own ruler:
                   gfx5x7 is VARIABLE-width - two guessed advances
                   in a row clipped the last digit off the world
                   ('00:4') and then overshot the other way. The
                   font measures itself now; no advance is ever
                   assumed again. */
                gfx_text((int16_t)(64 - cw9 - 2), 2, ck, 1,
                         8, 8, 16);
            }
        }
    }
}

/* -------- game-of-life palettes -------- */
static int64_t s_frame_t = 0;   /* screens-line frame t (also
   read by prism, which lives above the render loop) */

#define LIFE_PAL_N 8
static uint8_t s_life_pal = 4;   /* rainbow default */
static uint32_t s_life_wx = 0;              /* strip world-x offset */
static int64_t s_life_toast_until = 0;
static const char *k_life_pal_names[LIFE_PAL_N] = {
    "classic", "blue", "green", "red", "rainbow",
    "purple", "ember", "prism",
};

static void hsv_rgb(uint16_t h, uint8_t s, uint8_t v,
                    uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint8_t i = (uint8_t)((h / 60) % 6);
    uint16_t f = (uint16_t)((h % 60) * 255 / 60);
    uint8_t p = (uint8_t)((uint16_t)v * (255 - s) / 255);
    uint8_t q = (uint8_t)((uint32_t)v * (255 - (uint32_t)s * f / 255) / 255);
    uint8_t t = (uint8_t)((uint32_t)v *
                          (255 - (uint32_t)s * (255 - f) / 255) / 255);
    switch (i) {
    case 0: *r = v; *g = t; *b = p; break;
    case 1: *r = q; *g = v; *b = p; break;
    case 2: *r = p; *g = v; *b = t; break;
    case 3: *r = p; *g = q; *b = v; break;
    case 4: *r = t; *g = p; *b = v; break;
    default: *r = v; *g = p; *b = q; break;
    }
}

static void life_color(uint8_t age, uint8_t x, uint8_t y,
                       uint8_t *r, uint8_t *g, uint8_t *b)
{
    switch (s_life_pal) {
    case 5:                                   /* purple */
        if (age == 1)      { *r = 235; *g = 210; *b = 255; }
        else if (age < 6)  { *r = 190; *g = 120; *b = 255; }
        else if (age < 20) { *r = 130; *g = 60;  *b = 220; }
        else               { *r = 70;  *g = 25;  *b = 120; }
        break;
    case 6:                                   /* ember: heat-death ramp */
        if (age == 1)      { *r = 255; *g = 255; *b = 230; }
        else if (age < 6)  { *r = 255; *g = 200; *b = 60;  }
        else if (age < 20) { *r = 255; *g = 90;  *b = 20;  }
        else if (age < 60) { *r = 180; *g = 30;  *b = 10;  }
        else               { *r = 70;  *g = 22;  *b = 24;  }
        break;
    case 7: {                                 /* prism: hue from position,
                                                 slow global rotation */
        /* WORLD x + frame-grid rotation: phase-locked fleet-wide AND
           continuous across the strip */
        uint16_t hue = (uint16_t)((((uint32_t)x + s_life_wx) * 5u +
                       (uint32_t)y * 11u +
                       (uint32_t)(s_frame_t / 150000)) % 360);
        hsv_rgb(hue, age == 1 ? 90 : 235, age == 1 ? 255 : 215, r, g, b);
        break;
    }
    case 1:                                   /* blue */
        if (age == 1)      { *r = 200; *g = 230; *b = 255; }
        else if (age < 6)  { *r = 90;  *g = 150; *b = 255; }
        else if (age < 20) { *r = 40;  *g = 80;  *b = 230; }
        else               { *r = 20;  *g = 30;  *b = 110; }
        break;
    case 2:                                   /* green */
        if (age == 1)      { *r = 210; *g = 255; *b = 210; }
        else if (age < 6)  { *r = 90;  *g = 240; *b = 120; }
        else if (age < 20) { *r = 40;  *g = 180; *b = 70;  }
        else               { *r = 20;  *g = 90;  *b = 40;  }
        break;
    case 3:                                   /* red */
        if (age == 1)      { *r = 255; *g = 225; *b = 210; }
        else if (age < 6)  { *r = 255; *g = 140; *b = 90;  }
        else if (age < 20) { *r = 230; *g = 70;  *b = 40;  }
        else               { *r = 120; *g = 30;  *b = 25;  }
        break;
    case 4: {                                 /* rainbow: hue = age + drift */
        /* v2: world-x gradient joins the age animation - rainbow sweeps
           flow through the bezel; drift now rides the frame grid (the
           old esp_timer term was the same local-phase bug prism had). */
        uint16_t hue = (uint16_t)(((uint32_t)age * 7 +
                       ((uint32_t)x + s_life_wx) * 2 +
                       (uint32_t)(s_frame_t / 80000)) % 360);
        hsv_rgb(hue, age == 1 ? 90 : 255, age == 1 ? 255 : 210, r, g, b);
        break;
    }
    default:                                  /* classic (original look) */
        if (age == 1)      { *r = 255; *g = 255; *b = 255; }
        else if (age < 6)  { *r = 60;  *g = 220; *b = 220; }
        else if (age < 20) { *r = 40;  *g = 90;  *b = 220; }
        else               { *r = 30;  *g = 40;  *b = 90;  }
        break;
    }
}

static void life_tap2(void)
{
    s_life_pal = (uint8_t)((s_life_pal + 1) % LIFE_PAL_N);
    whm_settings_set_u8("life_pal", s_life_pal);
    s_life_toast_until = esp_timer_get_time() + 1500000;
}
static void life_seed(void);
static void oracle_tap(void);
static void life_hold(void) { life_seed(); }
static uint8_t *s_life_a;   /* tentative; defined with the life screen */

#ifndef WHM_VERSION_STR
#define WHM_VERSION_STR "dev"
#endif
#define WHM_VERSION    WHM_VERSION_STR

#define TICK_MS        33          /* ~30fps base tick                    */
#define AUTO_DWELL_MS  10000       /* screen rotation period              */

/* ------------------------------------------------------------------ modes */

typedef enum { M_SCR_AUTO, M_SCR_HOLD, M_PAT_HOLD, M_PAT_CYCLE, M_TEXT, M_BOOT } ui_mode_t;

typedef enum {
    SCR_HOME,
    SCR_CLOCK, SCR_TIMER, SCR_WATCH, SCR_MUSIC,
    SCR_LEVEL, SCR_ENV, SCR_NET, SCR_SYS, SCR_SD, SCR_VU, SCR_LIFE,
    SCR_ORACLE,
    SCR_COUNT
} screen_t;

typedef enum {
    P_CORNERS, P_RED, P_GREEN, P_BLUE, P_WHITE,
    P_GRADIENT, P_GRAY, P_CHECKER, P_SWEEP, P_CYCLE, P_WANDER, P_WALKER,
    P_MEDIA,
    P_FIRE,             /* (0.76.0) Naomi Most's fireplace (fire.c): a
                           pattern only - not in the screens' rotation, not
                           in 'pattern cycle's tour */
    P_COUNT
} pattern_t;

static const char *k_scr_names[SCR_COUNT] = {
    "home",
    "clock", "timer", "stopwatch", "music",
    "level", "env", "net", "sys", "sd", "vu", "life", "oracle",
};

/* contextual short-press: a screen may consume the button (return true).
 * This is the app-control hook - Oracle/games plug in here later. */
static void timer_tap2(void);
static void timer_hold(void);
static void watch_tap2(void);
static void watch_hold(void);
static void music_tap2(void);
static void music_hold(void);
static void life_tap2(void);
static void life_hold(void);
static bool colon_phase_on(void);
static void draw_hhmm(int16_t x, uint16_t y, uint8_t sc, uint8_t h, uint8_t m,
                      bool colon_on, uint8_t r, uint8_t g, uint8_t b);
/* Button grammar v2: SINGLE press is ALWAYS next-screen (universal nav).
 * DOUBLE tap and LONG hold are the contextual app channel; screens with no
 * double handler dispatch single instantly (no disambiguation latency). */
static void (*k_tap2[SCR_COUNT])(void) = {
    [SCR_TIMER] = timer_tap2,
    [SCR_WATCH] = watch_tap2,
    [SCR_MUSIC] = music_tap2,
    [SCR_LIFE]  = life_tap2,
    [SCR_ORACLE] = oracle_tap,
};
static void (*k_hold[SCR_COUNT])(void) = {
    [SCR_TIMER] = timer_hold,
    [SCR_WATCH] = watch_hold,
    [SCR_MUSIC] = music_hold,
    [SCR_LIFE]  = life_hold,
};
static const char *k_pat_names[P_COUNT] = {
    "corners", "red", "green", "blue", "white",
    "gradient", "gray", "checker", "sweep", "cycle", "wander", "walker",
    "media", "fire"};

static volatile ui_mode_t s_mode = M_BOOT;      /* boot: Ignition */
static int64_t s_boot0 = 0;
static volatile screen_t s_screen = SCR_HOME;
static volatile pattern_t s_pattern = P_CYCLE;
static volatile screen_t s_return_scr = SCR_HOME;   /* where to resume */
static volatile ui_mode_t s_return_mode = M_SCR_HOLD;
/* a pattern that started over a text message returns to the message
   (0.74.2, 0.74.1 review #10: every live stream ended a text banner on
   every panel - media is a pattern, and 'pattern off' went to screens) */
static volatile bool s_pat_over_text = false;
static volatile bool s_name_dirty = false;

void whm_ui_name_dirty(void) { s_name_dirty = true; }


static volatile uint32_t s_gen = 0;     /* bumped on any selection change */

/* Fleet-correct time: system wall clock (SNTP/flock-disciplined), never
 * raw RTC registers - the RTC's second boundary sits at whatever
 * sub-second phase the last write truncated to, DIFFERENT per unit, which
 * is exactly why two panels' seconds bars stepped apart while their
 * colons (already wall-driven) blinked together. RTC = boot seed +
 * persistence only. */
static bool wall_now(struct tm *lt, suseconds_t *usec)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, lt);
    if (usec) *usec = tv.tv_usec;
    return lt->tm_year + 1900 >= 2025;
}

static void ui_resume_screens(void);
static char s_text[128];

bool whm_ui_pattern_active(const char **name)
{
    bool act = (s_mode == M_PAT_HOLD || s_mode == M_PAT_CYCLE);
    if (name) *name = act ? k_pat_names[s_pattern] : NULL;
    return act;
}

/* (rc9) what this panel shows, in a word or two, for 'status brief' (the
   bench reads it back from every panel: "pattern:walker", "screen:clock",
   "auto:home", "text", "ota", "boot") */
void whm_ui_showing(char *out, size_t n)
{
    ui_mode_t m = s_mode;
    screen_t sc = s_screen;
    pattern_t pt = s_pattern;
    if (whm_ui_ota_active())
        snprintf(out, n, "ota");
    else if (m == M_PAT_HOLD || m == M_PAT_CYCLE)
        snprintf(out, n, "pattern:%s",
                 (unsigned)pt < P_COUNT ? k_pat_names[pt] : "?");
    else if (m == M_SCR_AUTO || m == M_SCR_HOLD)
        snprintf(out, n, "%s:%s", m == M_SCR_AUTO ? "auto" : "screen",
                 (unsigned)sc < SCR_COUNT ? k_scr_names[sc] : "?");
    else
        snprintf(out, n, "%s", m == M_TEXT ? "text" : "boot");
}

/* the strip index from NVS before anyone crops by it (0.74.1, #12: media
   cropped every panel at column 0 until some other screen loaded it) */
uint8_t whm_ui_strip_idx(void) { wander_load(); return s_w_idx; }

/* through the pattern-hold path, which saves the screen to return to
   (B-12: this used to set the pattern alone, invisible from screens) */
void whm_ui_pattern_media(void)
{
    (void)whm_ui_pattern_set("media");
}

void whm_ui_pattern_off(void)
{
    if (s_mode == M_PAT_HOLD || s_mode == M_PAT_CYCLE) {
        if (s_pat_over_text) {
            s_pat_over_text = false;
            s_mode = M_TEXT;               /* the message is still set */
            s_gen++;
            ESP_LOGI(TAG, "resumed text \"%s\"", s_text);
            return;
        }
        ui_resume_screens();
    }
}

/* ---- global frame grid (R1) -----------------------------------------
 * 60fps MASTER GRID on the show clock: every unit renders content for
 * the SAME t and flips at the same gridline. Cross-panel residual is
 * the panel-local 150Hz flip quantization (6.7ms) + sub-ms wake jitter
 * - the honest floor, now actually achieved instead of merely
 * advertised. Screens ride the /2 line (33.3ms) to keep sensor-poll
 * cadence sane; motion-critical renderers ride /1. */
#define FRAME_US 16667LL
/* THE WAITS SLEEP (0.74.2 review #7). At 100 Hz pdMS_TO_TICKS(x) is 0
   for x < 10 ms, so every wait in a walker frame - the frame wait (~8.7 ms
   at 60 fps), the flip's wait for its line, the splice hold (5.5 ms) -
   took its "sleep" branch with 0 ticks and spun. The display task (11,
   core 1) never blocked: core 1's idle task never ran (the task watchdog
   watches it) and every lower task lost the core. Each wait now sleeps on
   a hardware one-shot until 'spin' before its moment and spins only that
   tail. The timer's interrupt is allocated by - and so runs on - this
   task's core and wakes the task directly: no esp_timer, whose callbacks
   run in a task on core 0 behind Wi-Fi (23), so a busy radio would make
   the wake - and the flip - late. The display task's own timer and
   semaphore: nothing else waits on them (whm_nap.c is the fan-out's).
   Without the timer the waits spin, as before. */
#define UI_NAP_SPIN_US 400            /* the precise waits' spun tail */
static gptimer_handle_t s_un_tmr;
static SemaphoreHandle_t s_un_sem;
static int8_t s_un_ok;                /* 0 untried, 1 ready, -1 no timer */
static bool un_alarm(gptimer_handle_t t, const gptimer_alarm_event_data_t *e,
                     void *u)
{
    (void)t; (void)e; (void)u;
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_un_sem, &woke);
    return woke == pdTRUE;            /* switch to the display task now */
}
static void ui_nap_init(void)         /* on the display task: its core */
{
    if (s_un_ok) return;
    s_un_ok = -1;
    esp_err_t e = ESP_ERR_NO_MEM;
    s_un_sem = xSemaphoreCreateBinary();
    if (s_un_sem) {
        const gptimer_config_t c = { .clk_src = GPTIMER_CLK_SRC_DEFAULT,
                                     .direction = GPTIMER_COUNT_UP,
                                     .resolution_hz = 1000000 };
        const gptimer_event_callbacks_t cb = { .on_alarm = un_alarm };
        e = gptimer_new_timer(&c, &s_un_tmr);
        if (e == ESP_OK) e = gptimer_register_event_callbacks(s_un_tmr, &cb,
                                                              NULL);
        if (e == ESP_OK) e = gptimer_enable(s_un_tmr);
        if (e == ESP_OK) e = gptimer_start(s_un_tmr);   /* free-running */
    }
    if (e == ESP_OK) s_un_ok = 1;
    else ESP_LOGW(TAG, "the frame waits spin: no wake timer (%s)",
                  esp_err_to_name(e));
}
/* sleep until 'spin' us before 'until' (uptime); the caller spins on.
   Never returns early: the alarm fires at or after its count. */
static void ui_nap_until(int64_t until, int64_t spin)
{
    ui_nap_init();
    if (s_un_ok < 0) return;
    int64_t now = esp_timer_get_time();
    int64_t left = until - spin - now;
    if (left < 500) return;                    /* the spin is cheaper */
    uint64_t c0 = 0;
    if (gptimer_get_raw_count(s_un_tmr, &c0) != ESP_OK) return;
    const gptimer_alarm_config_t a = { .alarm_count = c0 + (uint64_t)left };
    xSemaphoreTake(s_un_sem, 0);               /* a wake from before */
    if (gptimer_set_alarm_action(s_un_tmr, &a) != ESP_OK) return;
    if (xSemaphoreTake(s_un_sem, pdMS_TO_TICKS((uint32_t)(left / 1000))
                                 + 2) != pdTRUE) {
        gptimer_set_alarm_action(s_un_tmr, NULL);   /* (never seen) */
        return;
    }
    s_un_n++;
    if (spin > 0) {                            /* a precise wait's wake */
        int64_t late = esp_timer_get_time() - (until - spin);
        if (late > (int64_t)s_un_late_max) s_un_late_max = (uint32_t)late;
        if (late > spin) s_un_over++;
    }
}
/* ONE CLOCK PER WAIT (0.74.0, the architecture review's FS-3): 'next' was
   set on TSF and then awaited on "TSF, or uptime while TSF reads 0" - so a
   Wi-Fi drop compared uptime (~10^9 us) against a TSF deadline (~10^13)
   and the UI task spun until the link came back, display frozen; and a
   router reboot (TSF restarts near 0) froze it until the new TSF passed
   the old deadline - weeks. Now the deadline is awaited on the clock that
   set it; a change of clock, a clock that runs backwards, or a deadline
   that uptime says is long gone starts the wait over on the clock of the
   moment; a wait that wakes a whole frame late renders the CURRENT line,
   so a stalled unit rejoins the grid instead of drawing the past. */
/* the TSF FROZE at a nonzero value (0.74.2, the 0.74.0 review's R8): the
   "clock stalled" break restarted the wait on the same frozen clock, and
   the frame never came. Now a stall puts the grid on uptime for 2 s - the
   TSF is tried again after that, and a frozen one never returns a line */
static int64_t s_fw_stall_up;
/* THE FLIP AT THE LINE (0.74.2, the architecture review's FS-5): the
   walker drew the line's frame AFTER the line and flipped whenever its
   draw finished - 2 to 9 ms past the line, a different amount on every
   panel (its own scene, PSRAM, the radio's interrupts): skew between the
   panels that no clock could take out. Now its wait wakes 'ahead' before
   the line, the frame for the line is drawn in that time, and the flip
   waits for the line itself on the clock the wait used (ui_line_wait). A
   draw that overruns the lead flips late, as every draw did before; a
   clock that goes or jumps flips at once. The grid, the clock rules and
   the stall rule are the same as ever - the wait runs on the clock
   shifted by 'ahead' (0: the plain grid wait). */
#define UI_AHEAD_US 8000LL
/* (0.75.0) an input typed here is stamped for a step whose frame starts
   after it: more than this draw-ahead (wk_stamp_at) */
_Static_assert(WK_INPUT_LEAD_US >= UI_AHEAD_US + 1000,
               "WK_INPUT_LEAD_US must exceed the frame's draw-ahead");
/* (0.76.0-rc2) THE FIRE'S LEAD: its frame took 9-12 ms on the bench in
   'fire one' (worst 26), past the walker's 8 ms - a frame that overruns
   its lead flips late, and each panel late by its own amount. It starts
   10 ms ahead. The bound: after the flip the splice hold keeps the back
   buffer UI_SPLICE_HOLD_US, and the next wait must wake ahead of the next
   line after it (1 ms spare), or a line is skipped */
#define FIRE_AHEAD_US 10000LL
#define UI_SPLICE_HOLD_US 5500LL
_Static_assert(FIRE_AHEAD_US + UI_SPLICE_HOLD_US + 1000 <= FRAME_US,
               "the fire's lead leaves no room for the splice hold");
_Static_assert(UI_AHEAD_US + UI_SPLICE_HOLD_US + 1000 <= FRAME_US,
               "the walker's lead leaves no room for the splice hold");
_Static_assert(WHM_MEDIA_AHEAD_US + UI_SPLICE_HOLD_US + 1000 <= FRAME_US,
               "the video's lead (rc11) leaves no room for the splice hold");
static bool s_fw_tsf;              /* the clock the last frame wait used */
static int64_t s_fw_ahead = UI_AHEAD_US;   /* and its lead (rc2: the fire's
                                              is longer) */
static int64_t s_fw_woke;          /* uptime the last frame wait returned */
static int64_t ui_frame_wait_ex(int div, int64_t ahead)
{
    int64_t per = FRAME_US * (int64_t)div;
    for (;;) {
        bool stalled = esp_timer_get_time() < s_fw_stall_up;
        int64_t t = stalled ? 0 : whm_wifi_tsf_now();
        bool tsf = t > 0;
        if (!tsf) t = esp_timer_get_time();   /* solo fallback grid */
        t += ahead;
        int64_t next = ((t / per) + 1) * per;
        int64_t left = next - t;
        int64_t give_up = esp_timer_get_time() + left + 2000;
        ui_nap_until(esp_timer_get_time() + left,    /* the bulk (#7) */
                     UI_NAP_SPIN_US);
        for (;;) {
            int64_t t2 = stalled ? 0 : whm_wifi_tsf_now();
            bool tsf2 = t2 > 0;
            if (!tsf2) t2 = esp_timer_get_time();
            t2 += ahead;
            if (tsf2 != tsf || t2 < t - per) break;    /* clock changed */
            if (t2 >= next + per) {                    /* woke late */
                s_fw_tsf = tsf;
                s_fw_ahead = ahead;
                s_fw_woke = esp_timer_get_time();
                return (t2 / per) * per;
            }
            if (t2 >= next) {
                s_fw_tsf = tsf;
                s_fw_ahead = ahead;
                s_fw_woke = esp_timer_get_time();
                return next;
            }
            if (esp_timer_get_time() > give_up) {      /* clock stalled */
                if (tsf) s_fw_stall_up = esp_timer_get_time() + 2000000;
                break;
            }
            esp_rom_delay_us(200);
        }
        esp_rom_delay_us(200);       /* a flapping clock can't spin us */
    }
}
static int64_t ui_frame_wait_div(int div) { return ui_frame_wait_ex(div, 0); }

/* the flip's wait: until the line 'tf' on the clock the frame wait used.
   Never longer than the lead (plus slack): a clock that is gone, jumped,
   or frozen returns at once - the frame flips late rather than never. */
static void ui_line_wait(int64_t tf)
{
    int64_t now0 = esp_timer_get_time();
    int64_t give_up = now0 + s_fw_ahead + 2000;
    int64_t dr = now0 - s_fw_woke;            /* the draw: wake to here */
    if (dr > (int64_t)s_ln_draw_max) s_ln_draw_max = (uint32_t)dr;
    wp_end(dr > 0 ? (uint32_t)dr : 0u, now0);    /* the frame's budget */
    {   /* the bulk asleep (#7): only an early draw waits here, and only
           for its line on the clock the frame wait used */
        int64_t now = s_fw_tsf ? whm_wifi_tsf_now() : esp_timer_get_time();
        int64_t left = tf - now;
        if (now > 0 && left > 0 && left <= s_fw_ahead + 1000)
            ui_nap_until(esp_timer_get_time() + left, UI_NAP_SPIN_US);
    }
    for (;;) {
        int64_t now = s_fw_tsf ? whm_wifi_tsf_now() : esp_timer_get_time();
        if (s_fw_tsf && now <= 0) { s_ln_lost++; return; }  /* link gone */
        int64_t left = tf - now;
        if (left <= 0) {
            if (left < -500) {             /* the draw overran the lead */
                s_ln_late++;
                if ((uint32_t)-left > s_ln_late_max)
                    s_ln_late_max = (uint32_t)-left;
                s_wp_late++;               /* and this [P] interval's */
                if ((uint32_t)-left > s_wp_late_max)
                    s_wp_late_max = (uint32_t)-left;
            }
            return;
        }
        if (left > s_fw_ahead + 1000) { s_ln_lost++; return; }  /* jumped */
        if (esp_timer_get_time() > give_up) { s_ln_lost++; return; }
        esp_rom_delay_us(left > 200 ? 200u : (uint32_t)left);
    }
}

static void ui_resume_screens(void)
{
    s_screen = s_return_scr;
    s_mode = s_return_mode;
    s_gen++;
    ESP_LOGI(TAG, "resumed %s (%s)", k_scr_names[s_screen],
             s_return_mode == M_SCR_AUTO ? "auto" : "held");
}

const char *whm_ui_screen_names(void) { return "auto next home clock timer stopwatch music level env net sys sd vu life"; }
const char *whm_ui_pattern_names(void) { return "cycle corners red green blue white gradient gray checker sweep"; }

bool whm_ui_screen_set(const char *name)
{
    if (strcmp(name, "auto") == 0) {
        s_mode = M_SCR_AUTO; s_gen++;
        ESP_LOGI(TAG, "screens: auto-rotate");
        return true;
    }
    if (strcmp(name, "next") == 0) {
        s_screen = (screen_t)((s_screen + 1) % SCR_COUNT);
        if (s_mode != M_SCR_AUTO) s_mode = M_SCR_HOLD;
        s_gen++;
        ESP_LOGI(TAG, "screen -> %s", k_scr_names[s_screen]);
        return true;
    }
    if (strcmp(name, "back") == 0 || strcmp(name, "prev") == 0) {
        s_screen = (screen_t)((s_screen + SCR_COUNT - 1) % SCR_COUNT);
        if (s_mode != M_SCR_AUTO) s_mode = M_SCR_HOLD;
        s_gen++;
        ESP_LOGI(TAG, "screen -> %s", k_scr_names[s_screen]);
        return true;
    }
    for (int i = 0; i < SCR_COUNT; i++) {
        if (strcmp(name, k_scr_names[i]) == 0) {
            s_screen = (screen_t)i;
            s_mode = M_SCR_HOLD;
            s_gen++;
            ESP_LOGI(TAG, "screen -> %s (held; 'screen auto' resumes)", name);
            return true;
        }
    }
    return false;
}

static char s_text[128] = "";      /* (declared above for pattern_off) */
typedef struct {
    bool span;
    uint8_t size;           /* 0 auto, 1, 2 */
    uint8_t scroll;         /* 0 auto, 1 off, 2 read, 3 bounce, 4 loop */
    uint16_t speed;
} txtcfg_t;
static txtcfg_t s_txtcfg = { false, 0, 0, 30 };

void whm_ui_text_cfg(bool span, uint8_t size, uint8_t scroll,
                     uint16_t speed)
{
    s_txtcfg.span = span;
    s_txtcfg.size = size;
    s_txtcfg.scroll = scroll;
    s_txtcfg.speed = speed ? speed : 30;
}

void whm_ui_text_clear(void)
{
    s_pat_over_text = false;             /* a pattern over it ends to screens */
    if (s_mode == M_TEXT) ui_resume_screens();
}

void whm_ui_show_text(const char *msg)
{
    strlcpy(s_text, msg && msg[0] ? msg : " ", sizeof(s_text));
    if (s_mode == M_SCR_AUTO || s_mode == M_SCR_HOLD) {
        s_return_scr = s_screen;
        s_return_mode = s_mode;
    }
    s_mode = M_TEXT;
    s_pat_over_text = false;
    s_gen++;
    ESP_LOGI(TAG, "text mode: \"%s\"", s_text);
}

bool whm_ui_pattern_set(const char *name)
{
    for (int i = 0; i < P_COUNT; i++) {
        if (strcmp(name, k_pat_names[i]) == 0) {
            s_pattern = (pattern_t)i;
            if (s_mode == M_SCR_AUTO || s_mode == M_SCR_HOLD) {
                s_return_scr = s_screen;
                s_return_mode = s_mode;
                s_pat_over_text = false;
            } else if (s_mode == M_TEXT) {
                s_pat_over_text = true;    /* s_return_* stay the text's */
            }
            s_mode = (i == P_CYCLE) ? M_PAT_CYCLE : M_PAT_HOLD;
            s_gen++;
            ESP_LOGI(TAG, "pattern -> %s", name);
    if (s_pattern == P_WALKER) {
        /* ENTRY = REPLAY POINT (doctrine 14): a resuming unit and a
           fresh one must rebuild identically. Force respawn + full
           catch-up from the shared anchor on every entry. */
        whm_ltsf("walker: anchor INVALIDATED (site %d)\n", __LINE__);
        s_wk_anchor = INT64_MIN;
    }
            return true;
        }
    }
    return false;
}

/* --------------------------------------------------------------- helpers */


static void chrome(const char *title, screen_t idx)
{
    gfx_text_center(W / 2, 1, title, 1, C_DIM);
    /* page dots */
    uint16_t total_w = SCR_COUNT * 4 - 2;
    uint16_t x0 = (W - total_w) / 2;
    for (int i = 0; i < SCR_COUNT; i++) {
        uint8_t v = (i == (int)idx) ? 200 : 40;
        whm_display_fill_rect(x0 + i * 4, H - 2, 2, 2, v, v, v);
    }
}

/* centered when it fits; otherwise ping-pong marquee with end holds.
 * Stateless: phase derives from esp_timer, so no per-line bookkeeping. */
/* Reading-order marquee: present the START of the text, hold so the eye
 * lands naturally, scroll left at reading pace to reveal the rest, hold at
 * the end, snap home, repeat. Per-slot phase state resets whenever the
 * text changes, so every new string is met at its first word - never
 * mid-sentence at a random phase of a global clock. */
#define MARQ_SLOTS 7   /* slot 6 = overlay */
typedef enum { MQ_READ, MQ_BOUNCE } marq_mode_t;
static int64_t whm_marq_clock(void)
{
    int64_t t = whm_wifi_tsf_now();      /* the fleet's clock */
    return t > 0 ? t : esp_timer_get_time();
}

static void marquee_m(uint8_t slot, marq_mode_t mode, uint16_t x, uint16_t y,
                      uint16_t w, const char *s, uint8_t scale,
                      uint8_t r, uint8_t g, uint8_t b)
{
    static struct { char sig[10]; uint16_t tw; int64_t t0; } st[MARQ_SLOTS];
    if (slot >= MARQ_SLOTS) slot = 0;

    uint16_t tw = gfx_text_width(s, scale);
    if (tw <= w) {
        gfx_text(x + (w - tw) / 2, y, s, scale, r, g, b);
        return;
    }
    if (strncmp(st[slot].sig, s, sizeof(st[slot].sig) - 1) != 0 ||
        st[slot].tw != tw) {
        strlcpy(st[slot].sig, s, sizeof(st[slot].sig));
        st[slot].tw = tw;
        st[slot].t0 = (whm_marq_clock() / 500000) * 500000; /* 500ms grid: shared clock + shared slot = identical marquee phase fleet-wide */
    }
    uint32_t over = tw - w;
    const uint32_t hold = 1200, per_px = 45;   /* ~22 px/s reading pace */
    uint32_t run = over * per_px;
    uint32_t off;
    if (mode == MQ_BOUNCE) {
        /* start at the beginning, glide left, glide back, repeat */
        uint32_t period = 2 * (hold + run);
        uint32_t t = (uint32_t)(((whm_marq_clock() - st[slot].t0)
                                 / 1000) % period);
        if (t < hold) off = 0;
        else if (t < hold + run) off = (t - hold) / per_px;
        else if (t < 2 * hold + run) off = over;
        else off = over - (t - 2 * hold - run) / per_px;
    } else {
        uint32_t period = hold + run + hold;
        uint32_t t = (uint32_t)(((whm_marq_clock() - st[slot].t0)
                                 / 1000) % period);
        if (t < hold) off = 0;
        else if (t < hold + run) off = (t - hold) / per_px;
        else off = over;
    }

    gfx_set_clip(x, x + w);
    gfx_text((int16_t)x - (int16_t)off, y, s, scale, r, g, b);
    gfx_clear_clip();
}

static void marquee(uint8_t slot, uint16_t x, uint16_t y, uint16_t w,
                    const char *s, uint8_t scale,
                    uint8_t r, uint8_t g, uint8_t b)
{
    marquee_m(slot, MQ_READ, x, y, w, s, scale, r, g, b);
}

/* unified progress bar: one dim track constant, bright fills - the single
 * contrast knob for every indicator on the panel */
#define BAR_TRACK 13, 13, 22
static void bar(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                uint32_t num, uint32_t den,
                uint8_t r, uint8_t g, uint8_t b)
{
    whm_display_fill_rect(x, y, w, h, BAR_TRACK);
    if (!den) return;
    uint32_t fw = (uint32_t)w * num / den;
    if (fw > w) fw = w;
    if (fw) whm_display_fill_rect(x, y, (uint16_t)fw, h, r, g, b);
}

static void fmt_uptime(char *out, size_t n)
{
    int64_t s = esp_timer_get_time() / 1000000;
    snprintf(out, n, "%02d:%02d:%02d",
             (int)(s / 3600), (int)((s / 60) % 60), (int)(s % 60));
}

/* ---------------------------------------------------------------- screens */

/* ------------------------------ timer + stopwatch (run across screens) */

typedef enum { T_IDLE, T_RUN, T_PAUSE, T_DONE } timer_state_t;
static timer_state_t s_t_state = T_IDLE;
static uint32_t s_t_default_s = 180;
static int64_t s_t_total_us = 0;
static int64_t s_t_remain_us = 0;      /* valid in IDLE/PAUSE/DONE */
static uint32_t s_t_alarm_n = 0;
static int64_t s_t_alarm_next_us = 0;
static int64_t s_t_deadline_us = 0;    /* valid in RUN */

static bool s_w_running = false;
static int64_t s_w_accum_us = 0;
static int64_t s_w_started_us = 0;

static void timer_load_default(void)
{
    uint32_t v = 180;
    whm_settings_get_u32("timer_def", &v);
    if (v < 1) v = 1;
    if (v > 5999) v = 5999;
    s_t_default_s = v;
    s_t_total_us = (int64_t)v * 1000000LL;
    s_t_remain_us = s_t_total_us;
}

void whm_timer_set_default(uint32_t seconds)
{
    if (seconds < 1) seconds = 1;
    if (seconds > 5999) seconds = 5999;
    whm_settings_set_u32("timer_def", seconds);
    if (s_t_state == T_IDLE || s_t_state == T_DONE) {
        timer_load_default();
        s_t_state = T_IDLE;
    } else {
        s_t_default_s = seconds;
    }
}

void whm_timer_set(uint32_t seconds)          /* one-off, not saved */
{
    if (seconds < 1) seconds = 1;
    if (seconds > 5999) seconds = 5999;
    s_t_total_us = (int64_t)seconds * 1000000LL;
    s_t_remain_us = s_t_total_us;
    s_t_state = T_IDLE;
}

void whm_timer_start(void)
{
    s_t_alarm_n = 0;

    if (s_t_state == T_RUN) return;
    if (s_t_state == T_DONE || s_t_remain_us <= 0) {
        s_t_remain_us = s_t_total_us;
    }
    s_t_deadline_us = esp_timer_get_time() + s_t_remain_us;
    s_t_state = T_RUN;
}

void whm_timer_pause(void)
{
    if (s_t_state != T_RUN) return;
    s_t_remain_us = s_t_deadline_us - esp_timer_get_time();
    if (s_t_remain_us < 0) s_t_remain_us = 0;
    s_t_state = T_PAUSE;
}

void whm_timer_stop(void)
{
    /* abort: back to the CONFIGURED duration, idle (a custom `timer set`
       survives) */
    s_t_remain_us = s_t_total_us;
    s_t_state = T_IDLE;
    s_t_alarm_n = 0;
}

void whm_timer_reset(void)
{
    /* full reset: restore the NVS default duration */
    s_t_total_us = (int64_t)s_t_default_s * 1000000LL;
    s_t_remain_us = s_t_total_us;
    s_t_state = T_IDLE;
    s_t_alarm_n = 0;
}

uint32_t whm_timer_get_default(void) { return s_t_default_s; }

int whm_ui_life_pal_count(void) { return LIFE_PAL_N; }
const char *whm_ui_life_pal_name(int i)
{
    return (i >= 0 && i < LIFE_PAL_N) ? k_life_pal_names[i] : "?";
}
int whm_ui_life_get_pal(void) { return s_life_pal; }
esp_err_t whm_ui_life_set_pal(int i)
{
    if (i < 0 || i >= LIFE_PAL_N) return ESP_ERR_INVALID_ARG;
    s_life_pal = (uint8_t)i;
    whm_settings_set_u8("life_pal", s_life_pal);
    s_life_toast_until = esp_timer_get_time() + 1500000;
    return ESP_OK;
}
void whm_ui_life_reseed(void)
{
    if (s_life_a) life_seed();
}

void whm_timer_status(uint32_t *remain_s, uint32_t *total_s, int *state)
{
    int64_t rem = (s_t_state == T_RUN)
                      ? s_t_deadline_us - esp_timer_get_time()
                      : s_t_remain_us;
    if (rem < 0) rem = 0;
    if (remain_s) *remain_s = (uint32_t)((rem + 999999) / 1000000);
    if (total_s) *total_s = (uint32_t)(s_t_total_us / 1000000);
    if (state) *state = (int)s_t_state;
}

/* runs every ui tick regardless of mode: expiry beeps + pulls focus */
static void timer_service(void)
{
    /* repeating alarm: re-beep every 2.5s while DONE, capped at 8 rounds
       (~20s) so an unattended panel doesn't chirp forever; any stop/
       reset/start acknowledges */
    if (s_t_state == T_DONE && s_t_alarm_n && s_t_alarm_n < 8 &&
        esp_timer_get_time() >= s_t_alarm_next_us) {
        whm_audio_beep_async();
        s_t_alarm_n++;
        s_t_alarm_next_us += 2500000LL;
    }

    if (s_t_state == T_RUN && esp_timer_get_time() >= s_t_deadline_us) {
        s_t_state = T_DONE;
        s_t_alarm_n = 1;
        s_t_alarm_next_us = esp_timer_get_time() + 2500000LL;
        s_t_remain_us = 0;
        whm_audio_beep_async();
        ESP_LOGI(TAG, "timer expired");
        if (!((s_mode == M_SCR_AUTO || s_mode == M_SCR_HOLD) &&
              s_screen == SCR_TIMER)) {
            s_screen = SCR_TIMER;
            s_mode = M_SCR_HOLD;
            s_gen++;
        }
    }
}

void whm_watch_start(void)
{
    if (s_w_running) return;
    s_w_started_us = esp_timer_get_time();
    s_w_running = true;
}

void whm_watch_stop(void)
{
    if (!s_w_running) return;
    s_w_accum_us += esp_timer_get_time() - s_w_started_us;
    s_w_running = false;
}

void whm_watch_reset(void)
{
    s_w_running = false;
    s_w_accum_us = 0;
}

int64_t whm_watch_elapsed_us(bool *running)
{
    if (running) *running = s_w_running;
    return s_w_accum_us +
           (s_w_running ? esp_timer_get_time() - s_w_started_us : 0);
}

static void timer_tap2(void)
{
    switch (s_t_state) {
    case T_IDLE:
    case T_PAUSE: whm_timer_start(); break;
    case T_RUN:   whm_timer_pause(); break;
    case T_DONE:  whm_timer_stop(); break;
    }
}
static void timer_hold(void) { whm_timer_reset(); }

static void watch_tap2(void)
{
    bool run;
    whm_watch_elapsed_us(&run);
    if (run) whm_watch_stop();
    else whm_watch_start();               /* start or resume */
}
static void watch_hold(void) { whm_watch_reset(); }

/* in a fleet show the panel's buttons belong to the SHOW (pause /
   next for every unit); solo otherwise */
static void music_tap2(void) { whm_mp3_ui_toggle(); }
static void music_hold(void) { whm_mp3_ui_next(); }



/* console `text` payload: big if it fits, otherwise small, otherwise marquee */
static void text_render(int64_t tf, const char *msg,
                        const txtcfg_t *cfg, int16_t yy_fixed,
                        int8_t dx, int8_t dy,
                        uint8_t cr, uint8_t cg, uint8_t cb,
                        uint8_t slot)
{
    uint8_t sidx, sn;
    uint16_t sspd;
    whm_ui_wander_get(&sidx, &sn, &sspd);
    (void)sspd;
    bool span = cfg->span && sn > 1;
    float vw = span ? (float)sn * 64.0f : (float)W;
    int ox = span ? (int)sidx * 64 : 0;

    uint8_t sc = cfg->size;
    if (sc == 0) {
        sc = gfx_text_width(msg, 2) <= (uint16_t)(vw - 4) ? 2 : 1;
    }
    uint16_t tw = gfx_text_width(msg, sc);
    uint16_t yy = yy_fixed >= 0 ? (uint16_t)yy_fixed
                : (uint16_t)((H - (sc == 2 ? 16 : 8)) / 2);
    yy = (uint16_t)((int)yy + dy);
    bool fits = tw <= (uint16_t)(vw - 2);

    uint8_t mode = cfg->scroll;
    if (mode == 0) mode = span ? 4 : 2;
    if (span && (mode == 2 || mode == 3)) mode = 4;

    if (fits || mode == 1) {
        float xv = fits ? (vw - (float)tw) / 2.0f : 1.0f;
        gfx_set_clip(0, W);
        gfx_text((int16_t)(lroundf(xv) - ox + dx), yy, msg, sc,
                 cr, cg, cb);
        gfx_clear_clip();
        return;
    }
    if (!span && mode == 2) {
        marquee_m(slot, MQ_READ, (uint16_t)dx, yy, W, msg, sc,
                  cr, cg, cb);
        return;
    }
    if (!span && mode == 3) {
        marquee_m(slot, MQ_BOUNCE, (uint16_t)dx, yy, W, msg, sc,
                  cr, cg, cb);
        return;
    }
    int64_t t = tf;
    if (t <= 0) {
        t = whm_wifi_tsf_now();
        if (t <= 0) t = esp_timer_get_time();
    }
    double period = (double)tw + (double)vw;
    double off = fmod(((double)t / 1e6) * (double)cfg->speed, period);
    gfx_set_clip(0, W);
    gfx_text((int16_t)(lroundf((float)vw - (float)off) - ox + dx), yy,
             msg, sc, cr, cg, cb);
    gfx_clear_clip();
}

static void scr_text(int64_t tf)
{
    text_render(tf, s_text, &s_txtcfg, -1, 0, 0, 255, 235, 200, 0);
}

/* -------- Ignition (WS4): ~1.35s boot flourish, phase-locked to the
 * chime's note onsets (0/130/260/390/540ms -> chord). Nonblocking by
 * construction - it IS the UI task while wifi/SD/sync rise beneath. */
static void ignition_render(int ms)
{
    static const int k_on[5] = { 0, 130, 260, 390, 540 };
    static const uint16_t k_hue[5] = { 210, 170, 130, 80, 25 };
    whm_display_fill(0, 0, 1);
    int cx = 32, cy = 27;
    if (ms < 620) {                          /* the waiting spark */
        int v = 130 + (int)(100.0f * sinf((float)ms * 0.02f));
        whm_display_set_pixel((uint16_t)cx, (uint16_t)cy,
                              (uint8_t)v, (uint8_t)v, (uint8_t)(v / 2));
        whm_display_set_pixel((uint16_t)(cx + 1), (uint16_t)cy,
                              (uint8_t)(v / 2), (uint8_t)(v / 2), 20);
        whm_display_set_pixel((uint16_t)cx, (uint16_t)(cy - 1),
                              (uint8_t)(v / 2), (uint8_t)(v / 2), 20);
    }
    for (int i = 0; i < 5; i++) {            /* one ring per note */
        int e = ms - k_on[i];
        if (e < 0) continue;
        float rr = (float)e * 0.030f;   /* slower bloom: rings live on */
        int v = 255 - (int)(rr * 5.2f);
        if (v < 10) continue;
        uint8_t r, g, b;
        hsv_rgb((uint16_t)((k_hue[i] + ms / 14) % 360), 235,
                (uint8_t)v, &r, &g, &b);
        for (int a = 0; a < 72; a++) {
            float th = (float)a * 0.0873f;
            int px = cx + (int)lroundf(cosf(th) * rr);
            int py = cy + (int)lroundf(sinf(th) * rr * 0.9f);
            if (px >= 0 && px < W && py >= 0 && py < H) {
                whm_display_set_pixel((uint16_t)px, (uint16_t)py,
                                      r, g, b);
            }
        }
    }
    if (ms >= 540) {                         /* the name, on the chord */
        static char nm[17] = "";
        if (!nm[0]) {
            whm_settings_get_str("node", nm, sizeof(nm));
            if (!nm[0]) strlcpy(nm, "WHM", sizeof(nm));
        }
        int v = (ms - 540) * 255 / 450;   /* deeper dissolve */
        if (v > 255) v = 255;
        uint8_t sc = gfx_text_width(nm, 2) <= W - 4 ? 2 : 1;
        gfx_text_center(W / 2, 22, nm, sc,
                        (uint8_t)(213 * v / 255),
                        (uint8_t)(194 * v / 255),
                        (uint8_t)(167 * v / 255));
        if (ms >= 1000) {                    /* scarf-orange underline */
            uint16_t tw = gfx_text_width(nm, sc);
            int ux = (ms - 1000) * (int)tw / 400;
            if (ux > (int)tw) ux = (int)tw;
            whm_display_fill_rect((uint16_t)((W - tw) / 2),
                                  (uint16_t)(22 + sc * 8 + 2),
                                  (uint16_t)ux, 2, 150, 45, 8);
        }
    }
    {   /* boot version: bottom-center, fading in ~0.7-1.1 s */
        float a = ((float)ms - 700.0f) / 400.0f;
        if (a > 0.0f) {
            if (a > 1.0f) a = 1.0f;
            const char *v = WHM_VERSION_STR;
            int len = 0;
            while (v[len]) len++;
            int x0 = 32 - len * 2;
            ota_text(v, x0, 57, (uint8_t)(198.0f * a),
                     (uint8_t)(168.0f * a), (uint8_t)(72.0f * a));
        }
    }
}

/* -------- overlay compositor (WS3): text riding ABOVE any base -------- */
static struct {
    bool on, band, logged;
    uint8_t pos;                 /* 0 top, 1 mid, 2 low */
    char msg[96];
    txtcfg_t cfg;
} s_ovl;

void whm_ui_overlay(const char *msg, bool span, uint8_t size,
                    uint8_t scroll, uint16_t speed, bool band,
                    uint8_t pos)
{
    if (!msg || !msg[0]) {
        s_ovl.on = false;
        return;
    }
    strlcpy(s_ovl.msg, msg, sizeof(s_ovl.msg));
    s_ovl.cfg.span = span;
    s_ovl.cfg.size = size;
    s_ovl.cfg.scroll = scroll;
    s_ovl.cfg.speed = speed ? speed : 30;
    s_ovl.band = band;
    s_ovl.pos = pos;
    s_ovl.logged = false;
    s_ovl.on = true;
    ESP_LOGI(TAG, "overlay set: '%s' span=%d size=%d scroll=%d",
             s_ovl.msg, (int)span, (int)size, (int)scroll);
}

bool whm_ui_overlay_active(void) { return s_ovl.on; }

/* (0.76.0-rc11) THE VIDEO'S FRAME WAIT: the first line after now, woken
   WHM_MEDIA_AHEAD_US before it - or at once when less than that is left.
   The walker's wait (ui_frame_wait_ex) skips a line whose lead has begun:
   its frame is 8 ms of drawing made for one line. The video's draw is a
   copy when its frame was decoded ahead, and a decode ahead that ran into
   the next line's lead would, with the walker's rule, skip the very line
   its frame is due on - the frame dropped, decoded and all (the review of
   2026-12-01, F2: 30 fps at decodes of 6 and 20 ms in turn showed every
   other frame). rc10 took every line it woke before; so does this. */
static int64_t ui_media_wait(void)
{
    int64_t t = whm_wifi_tsf_now();
    if (t <= 0) t = esp_timer_get_time();
    int64_t left = (t / FRAME_US + 1) * FRAME_US - t;         /* 1..FRAME_US */
    int64_t a = left > WHM_MEDIA_AHEAD_US + 500 ? WHM_MEDIA_AHEAD_US
              : left > 500 ? left - 500 : 0;
    return ui_frame_wait_ex(1, a);
}

/* (0.76.0-rc11) P_MEDIA's draw for line tf, WHM_MEDIA_AHEAD_US before it:
   the frame due on it (decoded ahead: a copy) and the blit - and THE LINE'S
   SECOND LOOK (whm_media.c): with no frame for this line yet, one may still
   complete inside the lead, so wait for the line (asleep; the wait is not
   the draw's time: s_fw_woke moves with it) and look again, as rc10 looked
   AT the line. The video harness's loop calls this too. */
static void ui_media_draw(int64_t tf)
{
    whm_media_tick(tf);
    if (!whm_media_line_open(tf)) return;
    int64_t w0 = esp_timer_get_time();
    int64_t left = tf - whm_wifi_tsf_now();
    if (left > 0 && left <= WHM_MEDIA_AHEAD_US + 1000) {
        ui_nap_until(w0 + left, UI_NAP_SPIN_US);
        while (esp_timer_get_time() < w0 + left) esp_rom_delay_us(100);
    }
    s_fw_woke += esp_timer_get_time() - w0;
    whm_media_line_late(tf);
}

static void ui_overlay_draw(int64_t tf);   /* defined just below */
static void ui_present_ex(int64_t t, bool at_line)
{
    wp_switch(WP_OVL);                   /* (a walker frame's budget) */
    ui_overlay_draw(t);
    if (at_line) ui_line_wait(t);        /* FS-5: the flip AT the line */
    whm_display_flip();
    /* THE SPLICE WINDOW (owner's tearing report, driver forensics):
       GdmaDma::flip_buffer() splices the descriptor chain and
       returns IMMEDIATELY - tear-free for the PANEL, but the DMA
       keeps scanning the old front (our new back) until it walks
       past the splice: up to one full refresh (~5 ms @ 203 Hz).
       On schedule-slip frames (fireworks, matrix rain) the next
       draw began microseconds later and raced the raster - the
       exact fast-update tearing the owner filmed. Cure: hold here
       until the back is provably released - asleep (#7): nothing is
       timed by the hold's end, so it naps all of it and the loop
       only proves the 5.5 ms. */
    {
        int64_t rel = esp_timer_get_time() + UI_SPLICE_HOLD_US;   /* 1 refresh
                                                                     + margin */
        ui_nap_until(rel, 0);   /* all of it (#7): a long hold is
                                   harmless, the loop makes it >= 5.5 ms */
        while (esp_timer_get_time() < rel)
            esp_rom_delay_us(200);
    }
}
static void ui_present(int64_t t) { ui_present_ex(t, false); }

static void ui_present(int64_t t);   /* fwd: single flip choke point */

static void ui_overlay_draw(int64_t tf)
{
    if (!s_ovl.on) return;
    uint8_t sidx, sn;
    uint16_t sspd;
    whm_ui_wander_get(&sidx, &sn, &sspd);
    (void)sidx; (void)sspd;
    bool span = s_ovl.cfg.span && sn > 1;
    float vw = span ? (float)sn * 64.0f : (float)W;
    uint8_t sc = s_ovl.cfg.size;
    if (sc == 0) {
        sc = gfx_text_width(s_ovl.msg, 2) <= (uint16_t)(vw - 4) ? 2 : 1;
    }
    uint8_t gh = sc == 2 ? 16 : 8;
    int16_t yy = s_ovl.pos == 0 ? 3
               : s_ovl.pos == 1 ? (int16_t)((H - gh) / 2)
                                : (int16_t)(H - gh - 4);
    if (s_ovl.band) {
        whm_display_fill_rect(0, (uint16_t)(yy - 2), W,
                              (uint16_t)(gh + 4), 2, 2, 5);
    }
    if (!s_ovl.logged) {
        s_ovl.logged = true;
        ESP_LOGI(TAG, "overlay draw: yy=%d sc=%d tw=%d vw=%d",
                 (int)yy, (int)sc, (int)gfx_text_width(s_ovl.msg, sc),
                 (int)vw);
    }
    /* drop shadow, then ink */
    text_render(tf, s_ovl.msg, &s_ovl.cfg, yy, 1, 1, 0, 0, 0, 6);
    text_render(tf, s_ovl.msg, &s_ovl.cfg, yy, 0, 0, 255, 238, 205, 6);
}

static void health_dot(uint16_t x, const char *lbl, bool ok)
{
    gfx_text(x, 46, lbl, 1, C_HINT);
    uint16_t w = gfx_text_width(lbl, 1);
    whm_display_fill_rect(x + w / 2 - 1, 55, 3, 3,
                          ok ? 40 : 220, ok ? 220 : 50, 40);
}

/* BLE SAS pairing overlay (wh-link): six digits on the panel, the
 * BOOT button decides - the display is the trusted screen. */
static struct {
    volatile bool active;
    char digits[8];
    volatile int done;        /* -1 pending, 0 rejected, 1 paired */
    int64_t done_at;
} s_sas;

void whm_ui_sas_show(const char *digits)
{
    strlcpy(s_sas.digits, digits, sizeof(s_sas.digits));
    s_sas.done = -1;
    s_sas.done_at = 0;
    s_sas.active = true;
}

void whm_ui_sas_done(bool ok)
{
    s_sas.done = ok ? 1 : 0;
    s_sas.done_at = esp_timer_get_time();
}

static bool sas_screen(int64_t t)
{
    if (!s_sas.active) return false;
    if (s_sas.done >= 0 && t - s_sas.done_at > 1400000) {
        s_sas.active = false;
        return false;
    }
    whm_display_fill(3, 2, 10);
    ota_text("BLE PAIR", 16, 4, 240, 200, 90);
    gfx_text_center(W / 2, 22, s_sas.digits, 2, 255, 255, 255);
    if (s_sas.done < 0) {
        ota_text("TAP YES", 18, 46, 60, 220, 130);
        ota_text("HOLD NO", 18, 54, 240, 120, 90);
    } else if (s_sas.done == 1) {
        ota_text("PAIRED", 20, 50, 60, 220, 130);
    } else {
        ota_text("REJECTED", 14, 50, 240, 80, 80);
    }
    return true;
}

/* FLEET INDICATOR (owner's design): role glyph + follower-count
 * digit for anchor/conductor; a state circle for followers. A digit
 * reads across the room and scales to unit Three. */
static void fleet_glyph_anchor(int x, int y, uint8_t r, uint8_t g,
                               uint8_t b)
{
    static const uint8_t A[5] = { 0x04, 0x0E, 0x04, 0x15, 0x0E };
    for (int ry = 0; ry < 5; ry++)
        for (int rx = 0; rx < 5; rx++)
            if (A[ry] & (0x10 >> rx)) wk_px(x + rx, y + ry, r, g, b);
}

static void fleet_glyph_baton(int x, int y, uint8_t r, uint8_t g,
                              uint8_t b)
{
    for (int i = 0; i < 5; i++)
        wk_px(x + 4 - i, y + i, r, g, b);
    wk_px(x + 4, y, 255, 240, 200);      /* tip */
}

static void fleet_glyph_circle(int x, int y, bool fill, uint8_t r,
                               uint8_t g, uint8_t b)
{
    static const uint8_t O[5] = { 0x0E, 0x11, 0x11, 0x11, 0x0E };
    static const uint8_t F[5] = { 0x0E, 0x1F, 0x1F, 0x1F, 0x0E };
    const uint8_t *G = fill ? F : O;
    for (int ry = 0; ry < 5; ry++)
        for (int rx = 0; rx < 5; rx++)
            if (G[ry] & (0x10 >> rx)) wk_px(x + rx, y + ry, r, g, b);
}

static void fleet_indicator(int x, int y)
{
    int role = 0, fresh = 0, stale = 0;
    uint32_t aage = 0xFFFFFFFFu;
    whm_sync_brief(&role, &fresh, &stale, &aage);
    bool lead = (role >= 1);   /* 1 = elected anchor, 2 = conductor */
    if (lead) {
        uint8_t r = 120, g = 130, b = 150;      /* solo: neutral */
        if (fresh > 0 && stale == 0) { r = 60; g = 220; b = 120; }
        else if (stale > 0) { r = 240; g = 190; b = 70; }
        if (role == 2)
            fleet_glyph_baton(x, y, r, g, b);
        else
            fleet_glyph_anchor(x, y, r, g, b);
        int known = fresh + stale;          /* digit = peers known;
                                               color carries health -
                                               amber 0 was a lie */
        char d[2] = { (char)('0' + (known > 9 ? 9 : known)), 0 };
        ota_text(d, x + 1, y + 7, r, g, b);   /* stacked: 5-char
                                                 size-2 names reach
                                                 x~7; the column
                                                 below stays free */
    } else {
        if (aage < 8000)
            fleet_glyph_circle(x, y, true, 60, 220, 120);
        else if (aage < 20000)
            fleet_glyph_circle(x, y, false, 240, 190, 70);
        else {
            /* Prohibition slash, ISO 3864 canonical 10:30 -> 4:30
               (owner reversal after a live A/B on LEDs - canon
               won). ENDPOINTS TRIMMED q=1..3: the ring's corner
               cells are deliberately empty (that emptiness is
               what makes 5 px read as ROUND), and a full
               corner-to-corner diagonal filled exactly those
               cells - the O grew corners. Three inner pixels pass
               through without capping the ring. */
            fleet_glyph_circle(x, y, false, 240, 80, 80);
            for (int q = 1; q <= 3; q++)
                wk_px(x + q, y + q, 240, 80, 80);
        }
    }
}

static void scr_home(bool entering)
{
    static char name[17] = "WHM";
    if (entering || s_name_dirty) {
        name[0] = 0;
        whm_settings_get_str("node", name, sizeof(name));
        if (!name[0]) strlcpy(name, "WHM", sizeof(name));
        s_name_dirty = false;
    }
    chrome("", SCR_HOME);
    gfx_text_center(W / 2, 2, name, strlen(name) <= 5 ? 2 : 1, 255, 255, 255);
    fleet_indicator(1, 2);

    char buf[48], ip[20];
    bool trusted;
    ui_status_t hst = status_level(&trusted);
    struct tm hlt;
    if (wall_now(&hlt, NULL)) {
        uint8_t mo = (uint8_t)(hlt.tm_mon + 1), d = (uint8_t)hlt.tm_mday;
        uint8_t h = (uint8_t)hlt.tm_hour, mi = (uint8_t)hlt.tm_min;
        /* conventional status colors: green = disciplined time (SNTP or
           flock), yellow = acquiring, red = link trouble, dim slate =
           off-grid free-run. Colon blinks on the shared phase. */
        uint8_t cr = hst == UST_RED ? 235 : hst == UST_YELLOW ? 235
                     : trusted ? 110 : 120;
        uint8_t cg = hst == UST_RED ? 60 : hst == UST_YELLOW ? 190
                     : trusted ? 225 : 120;
        uint8_t cb = hst == UST_RED ? 50 : hst == UST_YELLOW ? 40
                     : trusted ? 130 : 140;
        int16_t x0 = (int16_t)((W - 59) / 2);
        draw_hhmm(x0, 23, 1, h, mi, colon_phase_on(), cr, cg, cb);
        snprintf(buf, sizeof(buf), "%02u-%02u", (unsigned)mo, (unsigned)d);
        gfx_text((int16_t)(x0 + 30), 23, buf, 1, cr, cg, cb);
    } else {
        gfx_text_center(W / 2, 23, "--:--", 1, 90, 90, 110);
    }

    if (whm_wifi_ip_str(ip, sizeof(ip)) == ESP_OK && ip[0] && strcmp(ip, "0.0.0.0")) {
        marquee_m(1, MQ_BOUNCE, 0, 34, W, ip, 1, 90, 200, 90);
    } else {
        snprintf(buf, sizeof(buf), "%s %s", whm_wifi_is_sta() ? "->" : "AP",
                 whm_wifi_ssid());
        marquee_m(2, MQ_BOUNCE, 0, 34, W, buf, 1, 200, 160, 60);
    }

    /* the status row (rc10, the owner: "balanced"): 3 px of glass either
       side, and between the labels 4, 3 and 3 px - even to the eye: C's
       open side and T's centred stem show it about a pixel and a half
       more than the straight strokes of D and R do. rc9's x (3, 22, 43,
       60) left 8, 4 and 2 px, and ran T's crossbar off the glass. */
    bool imu, env, rtc;
    whm_sensors_status(&imu, &env, &rtc);
    health_dot(3, "SD", whm_storage_mounted());
    health_dot(18, "RTC", rtc);
    health_dot(38, "IMU", imu);
    health_dot(56, "T", env);
}

/* Colon blink phase from the DISCIPLINED system clock (SNTP now, the TSF
 * show clock at P2): 2s period, an edge every second. Synced units blink in
 * lockstep; an unsynced unit visibly free-runs against its neighbors - the
 * blink IS the fleet sync gauge. */
static bool colon_phase_on(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (tv.tv_sec & 1) == 0;
}

/* HH [blink] MM with tabular digits; advance = 26*scale, width 25*scale */
static void draw_hhmm(int16_t x, uint16_t y, uint8_t sc, uint8_t h, uint8_t m,
                      bool colon_on, uint8_t r, uint8_t g, uint8_t b)
{
    char d[12];
    snprintf(d, sizeof(d), "%02u", (unsigned)h);
    gfx_text(x, y, d, sc, r, g, b);
    x += (int16_t)(12 * sc);
    if (colon_on) {
        whm_display_fill_rect((uint16_t)x, y + 2 * sc, sc, sc, r, g, b);
        whm_display_fill_rect((uint16_t)x, y + 5 * sc, sc, sc, r, g, b);
    }
    x += (int16_t)(2 * sc);
    snprintf(d, sizeof(d), "%02u", (unsigned)m);
    gfx_text(x, y, d, sc, r, g, b);
}

static const char *k_dow[7] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};

static void scr_clock(void)
{
    /* dedicated clock face: no title, just time. The old corner NTP dot
       is gone - the global 2px top bar alerts when something is wrong,
       and monotone means monotone. */
    /* page dots only */
    uint16_t total_w = SCR_COUNT * 4 - 2;
    uint16_t x0 = (W - total_w) / 2;
    for (int i = 0; i < SCR_COUNT; i++) {
        uint8_t v = (i == SCR_CLOCK) ? 200 : 40;
        whm_display_fill_rect(x0 + i * 4, H - 2, 2, 2, v, v, v);
    }

    char buf[24];
    struct tm lt;
    suseconds_t us;
    if (!wall_now(&lt, &us)) {
        gfx_text_center(W / 2, 26, "NO TIME", 1, C_BAD);
        return;
    }
    uint8_t h = (uint8_t)lt.tm_hour, mi = (uint8_t)lt.tm_min,
            s = (uint8_t)lt.tm_sec;
    {   /* 12/24-hour, serial-toggled ('clock 12|24'), cached 3 s
           like the label. 12-mode is bare wall-clock convention:
           hour%12 with 0 -> 12, no AM/PM - no clock face on a
           wall carries one. */
        static uint8_t clk24 = 1;
        static int64_t clk_t = 0;
        if (esp_timer_get_time() - clk_t > 3000000) {
            clk24 = 1;
            whm_settings_get_u8("clk24", &clk24);
            clk_t = esp_timer_get_time();
        }
        if (!clk24) {
            h = (uint8_t)(h % 12);
            if (h == 0) h = 12;
        }
    }
    uint8_t mo = (uint8_t)(lt.tm_mon + 1), d = (uint8_t)lt.tm_mday;
    uint16_t y = (uint16_t)(lt.tm_year + 1900);
    (void)y;
    /* label above the face: custom string, tz name, or off */
    {
        static char lbl[16];
        static int64_t lbl_t = 0;
        if (esp_timer_get_time() - lbl_t > 3000000) {   /* refresh 3s */
            lbl[0] = 0;
            whm_settings_get_str("clk_lbl", lbl, sizeof(lbl));
            if (!lbl[0]) strlcpy(lbl, whm_timesync_tz_label(), sizeof(lbl));
            lbl_t = esp_timer_get_time();
        }
        if (lbl[0] && lbl[0] != '-') {
            gfx_text_center(W / 2, 1, lbl, 1, 135, 135, 160);
        }
    }
    bool synced = (whm_timesync_state() == WHM_TS_SYNCED) ||
                  whm_sync_wall_from_flock();
    uint8_t tr = synced ? 255 : 130, tg = synced ? 245 : 130,
            tb = synced ? 220 : 150;

    /* big time; colon phase-locked to the disciplined clock (sync gauge) */
    draw_hhmm((int16_t)(W / 2 - 25), 12, 2, h, mi, colon_phase_on(),
              tr, tg, tb);

    /* seconds bar: 60px wide, 2px tall, exactly one pixel per second
       (second 0 lights pixel 1; full at :59; clears on the minute) */
    /* lit-pixel count == seconds: :01 -> 1px ... :59 -> 59px, and the
       top of the minute displays as 60 (full) with a ~100ms brightness
       pop - phase-locked via gettimeofday like the colon, so synced
       units flash together */
    uint32_t shown = (s == 0) ? 60 : (uint32_t)s;
    bool flash = (s == 0) && us < 100000;
    bar(2, 33, 60, 2, shown, 60,
        flash ? 255 : (synced ? 215 : 130),
        flash ? 255 : (synced ? 215 : 130),
        flash ? 255 : (synced ? 225 : 150));
    /* quarter notches ride the unfilled track as a ruler */
    for (int q = 15; q < 60; q += 15) {
        if ((uint32_t)q >= shown) {
            whm_display_fill_rect((uint16_t)(2 + q), 33, 1, 2, 30, 30, 48);
        }
    }

    /* day + date */
    uint16_t yy2; uint8_t dow = 0;
    (void)yy2;
    /* derive dow from the calendar rather than trusting a stale register */
    {
        static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
        unsigned yr = y - (mo < 3 ? 1 : 0);
        dow = (uint8_t)((yr + yr / 4 - yr / 100 + yr / 400 + t[mo - 1] + d) % 7);
    }
    snprintf(buf, sizeof(buf), "%s %02u-%02u", k_dow[dow], (unsigned)mo,
             (unsigned)d);
    gfx_text_center(W / 2, 40, buf, 1, 140, 170, 210);
    snprintf(buf, sizeof(buf), "%04u", (unsigned)y);
    gfx_text_center(W / 2, 51, buf, 1, 90, 100, 130);
}

static void scr_timer(void)
{
    chrome("TIMER", SCR_TIMER);
    uint32_t rem, tot;
    int st;
    whm_timer_status(&rem, &tot, &st);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02lu:%02lu",
             (unsigned long)(rem / 60), (unsigned long)(rem % 60));

    bool flash_off = (st == (int)T_DONE) &&
                     ((esp_timer_get_time() / 400000) & 1);
    if (!flash_off) {
        if (st == (int)T_DONE)      gfx_text_center(W / 2, 14, buf, 2, 255, 60, 40);
        else if (st == (int)T_RUN)  gfx_text_center(W / 2, 14, buf, 2, 255, 255, 255);
        else if (st == (int)T_PAUSE) gfx_text_center(W / 2, 14, buf, 2, 255, 190, 60);
        else                         gfx_text_center(W / 2, 14, buf, 2, 130, 130, 150);
    }

    bar(4, 35, W - 8, 3, rem, tot,
        st == (int)T_DONE ? 255 : 70,
        st == (int)T_DONE ? 60 : 255,
        st == (int)T_DONE ? 40 : 70);

    const char *hint = st == (int)T_RUN ? "2TAP PAUSE"
                     : st == (int)T_PAUSE ? "2TAP GO"
                     : st == (int)T_DONE ? "2TAP STOP"
                                          : "2TAP START";
    gfx_text_center(W / 2, 45, hint, 1, C_HINT);
    if (st == (int)T_RUN || st == (int)T_PAUSE) {
        gfx_text_center(W / 2, 54, "HOLD RESET", 1, 70, 70, 90);
    }
}

static void scr_watch(void)
{
    chrome("STOPWATCH", SCR_WATCH);
    bool run;
    int64_t el = whm_watch_elapsed_us(&run);
    uint32_t cs = (uint32_t)(el / 10000);           /* centiseconds */
    uint32_t mins = cs / 6000, secs = (cs / 100) % 60;
    char buf[16];

    if (mins < 100) {
        snprintf(buf, sizeof(buf), "%02lu:%02lu",
                 (unsigned long)mins, (unsigned long)secs);
        gfx_text_center(W / 2, 14, buf, 2,
                        run ? 255 : 180, run ? 255 : 180, run ? 255 : 200);
    } else {
        snprintf(buf, sizeof(buf), "%lu:%02lu:%02lu",
                 (unsigned long)(mins / 60), (unsigned long)(mins % 60),
                 (unsigned long)secs);
        gfx_text_center(W / 2, 18, buf, 1, 255, 255, 255);
    }

    /* sub-second sweep: smooth motion instead of jittery digits */
    if (run) {
        bar(4, 35, W - 8, 2, (uint32_t)((el / 1000) % 1000), 1000,
            110, 200, 255);
    } else if (el > 0) {
        bar(4, 35, W - 8, 2, 1, 1, 255, 200, 70);
    } else {
        bar(4, 35, W - 8, 2, 0, 1, 0, 0, 0);
    }

    const char *hint = run ? "2TAP STOP"
                     : el > 0 ? "2TAP GO"
                              : "2TAP START";
    gfx_text_center(W / 2, 45, hint, 1, C_HINT);
    if (el > 0) gfx_text_center(W / 2, 54, "HOLD RESET", 1, 70, 70, 90);
}

static uint32_t marq_read_ms(const char *s, uint8_t sc, uint16_t w)
{
    uint16_t tw = gfx_text_width(s, sc);
    if (tw <= w) return 4000;
    return 1200 + (uint32_t)(tw - w) * 45 + 1200 + 500;
}

/* alternate title/artist, but let an overflowing string finish its
   full marquee read before rotating - no more mid-scroll guillotine */
static const char *music_meta_pick(const char *t, const char *a,
                                   uint8_t sc, uint16_t w)
{
    static uint8_t which = 0;
    static int64_t since = 0;
    if (!a[0]) return t;
    const char *cur = which ? a : t;
    uint32_t need = marq_read_ms(cur, sc, w);
    if (esp_timer_get_time() - since > (int64_t)need * 1000) {
        which ^= 1;
        since = esp_timer_get_time();
        cur = which ? a : t;
    }
    return cur;
}

/* the music screen's look, saved: s_mus_lay 0 full (the art, the strip
   under it), 1 art (the whole glass; the strip over it if s_mus_ovl), 2
   info (no art), 3 wall (rc10: one screen across the strip in a fleet
   show - the art on its first panel, the info across the rest; the full
   layout otherwise); s_mus_span (rc10): in a fleet show, the text of
   layouts 0-2 is one display across the strip */
static uint8_t s_mus_lay = 0xFF, s_mus_ovl = 0xFF, s_mus_span = 0xFF;
static void mus_cfg_load(void)
{
    if (s_mus_lay == 0xFF) {
        uint8_t v = 0;
        s_mus_lay = whm_settings_get_u8("mus_lay", &v) == ESP_OK && v <= 3
                    ? v : 0;
        v = 1;
        whm_settings_get_u8("mus_ovl", &v);
        s_mus_ovl = v ? 1 : 0;
        v = 0;
        whm_settings_get_u8("mus_span", &v);
        s_mus_span = v ? 1 : 0;
    }
}

void whm_ui_music_layout(uint8_t lay, int8_t ovl)
{
    mus_cfg_load();
    if (lay <= 3) {
        s_mus_lay = lay;
        whm_settings_set_u8("mus_lay", lay);
    }
    if (ovl >= 0) {
        s_mus_ovl = ovl ? 1 : 0;
        whm_settings_set_u8("mus_ovl", (uint8_t)(ovl ? 1 : 0));
    }
}

void whm_ui_music_span(bool on)
{
    mus_cfg_load();
    s_mus_span = on ? 1 : 0;
    whm_settings_set_u8("mus_span", on ? 1 : 0);
}

/* (rc10) THE STRIP AS ONE DISPLAY. With 'mp3 span on' (or the wall
   layout), while this panel plays a fleet show - or holds its pause - and
   'wander' puts it in a strip of n > 1 panels, the music text is drawn on
   the strip (n*64 px wide), each panel its own 64 px of it. Every element
   is a pure function of the frame's line time on the fleet clock and of
   the show - its downbeat and the track position at it, the same on every
   unit: panels drawing the same line draw adjacent slices of one picture,
   and a panel that joins late draws the slice it would have drawn anyway.
   Solo, each panel is its own (the setting can stay on). The art and the
   sync line stay each panel's own. */
typedef struct {
    int     ox, vw;        /* this glass's left edge in the strip; width */
    int64_t t, epoch;      /* the frame's line time; the show's downbeat */
    int64_t pos_ms;        /* the track position at t, from the show */
    bool    run;           /* a running show, past its downbeat */
    bool    draw;          /* the track's elements are drawn: this unit has
                              the show's track open, past the downbeat or
                              paused (in the lead-in one unit has opened the
                              new track and the next one not yet: the line
                              would be two titles) */
} mus_span_t;

/* why this panel does not draw the strip's one display (NULL: it does);
   fleet_clock: the clock its lines are on is the fleet's */
static const char *mus_span_why(const whm_mp3_show_t *sh, uint8_t n,
                                bool fleet_clock)
{
    if (!s_mus_span && s_mus_lay != 3) return "off";
    if (n < 2) return "'wander' makes this a strip of 1 panel";
    if (!fleet_clock) return "no fleet clock (TSF)";
    if (!sh->active && !sh->paused)
        return "no fleet show here - each panel its own";
    return NULL;
}

static __attribute__((noinline)) bool mus_span_get(mus_span_t *sp)
{
    if (!s_mus_span && s_mus_lay != 3) return false;
    uint8_t idx, n;
    uint16_t spd;
    whm_ui_wander_get(&idx, &n, &spd);
    whm_mp3_show_t sh;
    whm_mp3_show(&sh);
    if (mus_span_why(&sh, n, s_fw_tsf && s_frame_t > 0)) return false;
    sp->ox = (int)idx * 64;
    sp->vw = (int)n * 64;
    sp->t = s_frame_t;
    sp->epoch = sh.epoch;
    sp->run = sh.active && s_frame_t >= sh.epoch;
    int64_t pos_us = sh.active
        ? sh.start_us + (sp->run ? s_frame_t - sh.epoch : 0)
        : sh.paused_pos_us;
    sp->pos_ms = pos_us > 0 ? pos_us / 1000 : 0;
    sp->draw = sh.here && (sp->run || !sh.active);
    return true;
}

void whm_ui_music_look(char *out, size_t n)
{
    static const char *const k_lay[4] = { "full", "art", "info", "wall" };
    mus_cfg_load();
    uint8_t idx, wn;
    uint16_t spd;
    whm_ui_wander_get(&idx, &wn, &spd);
    whm_mp3_show_t sh;
    whm_mp3_show(&sh);
    const char *why = mus_span_why(&sh, wn, whm_wifi_tsf_now() > 0);
    int k = snprintf(out, n, "music: layout %s, art overlay %s, span %s",
                     k_lay[s_mus_lay <= 3 ? s_mus_lay : 0],
                     s_mus_ovl ? "on" : "off", s_mus_span ? "on" : "off");
    if (k < 0 || (size_t)k >= n) return;
    if (!why)
        snprintf(out + k, n - (size_t)k, " - one display across %u panels "
                 "(this is %u of %u)%s", (unsigned)wn, (unsigned)idx + 1,
                 (unsigned)wn, s_mus_lay == 3 ? ", the art on the first" : "");
    else if (strcmp(why, "off"))
        snprintf(out + k, n - (size_t)k, " - not now: %s%s", why,
                 s_mus_lay == 3 ? " (the full layout meanwhile)" : "");
}

/* a rect of the strip, cut to this glass */
static void span_rect(const mus_span_t *sp, int x, int y, int w, int h,
                      uint8_t r, uint8_t g, uint8_t b)
{
    int x0 = x - sp->ox, x1 = x + w - sp->ox;
    if (x0 < 0) x0 = 0;
    if (x1 > (int)W) x1 = (int)W;
    if (x0 >= x1 || h <= 0) return;
    whm_display_fill_rect((uint16_t)x0, (uint16_t)y, (uint16_t)(x1 - x0),
                          (uint16_t)h, r, g, b);
}

/* bar() on the strip: the track over [x, x+w), the fill num/den of it */
static void span_bar(const mus_span_t *sp, int x, int y, int w, int h,
                     uint64_t num, uint64_t den,
                     uint8_t r, uint8_t g, uint8_t b)
{
    span_rect(sp, x, y, w, h, BAR_TRACK);
    if (!den) return;
    uint64_t fw = (uint64_t)w * num / den;
    if (fw > (uint64_t)w) fw = (uint64_t)w;
    if (fw) span_rect(sp, x, y, (int)fw, h, r, g, b);
}

/* one line in [x, x+w) of the strip: centred when it fits (marquee()'s
   rule), else marquee()'s reading pace - 1.2 s at the start, 45 ms a
   pixel, 1.2 s at the end, again - its phase the time since the show's
   downbeat (marquee()'s phase is when this panel first drew the string:
   a different moment on every panel) */
static void span_line(const mus_span_t *sp, int x, int y, int w,
                      const char *s, uint8_t sc,
                      uint8_t r, uint8_t g, uint8_t b)
{
    int tw = (int)gfx_text_width(s, sc);
    int vx = x + (w - tw) / 2;
    if (tw > w) {
        const int64_t hold = 1200, per_px = 45;
        int64_t over = tw - w, run = over * per_px;
        int64_t ms = (sp->t - sp->epoch) / 1000;
        if (ms < 0) ms = 0;
        int64_t q = ms % (hold + run + hold);
        int64_t off = q < hold ? 0 : q < hold + run ? (q - hold) / per_px
                                                     : over;
        vx = x - (int)off;
    }
    int c0 = x - sp->ox, c1 = x + w - sp->ox;
    if (c0 < 0) c0 = 0;
    if (c1 > (int)W) c1 = (int)W;
    if (c0 >= c1) return;
    gfx_set_clip((uint16_t)c0, (uint16_t)c1);
    gfx_text((int16_t)(vx - sp->ox), (uint16_t)y, s, sc, r, g, b);
    gfx_clear_clip();
}

/* gfx_text_center() on the strip: centred on cx, never left of xa */
static void span_center(const mus_span_t *sp, int cx, int xa, int y,
                        const char *s, uint8_t r, uint8_t g, uint8_t b)
{
    int tw = (int)gfx_text_width(s, 1);
    int vx = cx - tw / 2;
    if (vx < xa) vx = xa;
    gfx_set_clip(0, W);
    gfx_text((int16_t)(vx - sp->ox), (uint16_t)y, s, 1, r, g, b);
    gfx_clear_clip();
}

static void music_sync_line(void)
{
    whm_mp3_show_t sh;
    whm_mp3_show(&sh);
    if (!sh.active) return;
    int32_t e = sh.err_us;
    float ppm = sh.ppm;
    char b[20];
    bool tight = true;
    if (sh.master) {
        snprintf(b, sizeof(b), "M conduct");
    } else if (sh.awaiting) {
        snprintf(b, sizeof(b), "S next..");
    } else if (!sh.locked) {
        /* 0.73.3 (F5): a follower whose beacons STOPPED says so - v4
           kept a green, stale number on screen while the truth drifted */
        snprintf(b, sizeof(b), sh.beacons ? "S lost" : "S lock..");
        tight = false;
    } else {
        /* sign printed separately: v3's %+ld of (ms10/10) showed a
           -0.3 ms error as "+0.3" */
        long ms10 = (long)(e / 100);        /* 0.1 ms units */
        long a = labs(ms10);
        snprintf(b, sizeof(b), "S%c%ld.%01ld %+dp", e < 0 ? '-' : '+',
                 a / 10, a % 10, (int)ppm);
        tight = e > -1000 && e < 1000;
    }
    gfx_text(1, 57, b, 1, tight ? 80 : 235, tight ? 220 : 190,
             tight ? 100 : 60);
}

/* the track's art over the top art_h rows (dimmed by a checker while
   paused), or the no-art card */
static void mus_art(const uint8_t *art, whm_mp3_state_t st, uint16_t art_h)
{
    if (art) {
        whm_display_blit_rgb888(0, 0, W, art_h > W ? W : art_h,
                                (const uint8_t *)art);
        if (st == WHM_MP3_PAUSED) {
            for (uint16_t y = 0; y < art_h; y++) {
                for (uint16_t x = (uint16_t)(y & 1); x < W; x += 2) {
                    whm_display_set_pixel(x, y, 0, 0, 0);
                }
            }
        }
    } else {
        whm_display_fill(6, 6, 12);
        gfx_text_center(W / 2, 14, "MUSIC", 2, 200, 200, 220);
        gfx_text_center(W / 2, 34, "put .mp3 in", 1, C_DIM);
        gfx_text_center(W / 2, 43, "/sdcard/media", 1, C_DIM);
    }
}

/* (rc10) the music screen as the strip's one display (mus_span_t). The
   info layout's lines across the whole strip; the wall: the art on the
   first panel, the info layout's lines across the rest; full and art:
   each panel's art, and under it (or over it) the strip line - the title
   and the artist together, the strip is wide enough - and one bar. The
   position and the bar's colour come from the show, not this unit's
   player: every panel the same at the same line. */
static __attribute__((noinline)) void scr_music_span(const mus_span_t *sp,
        const uint8_t *art, whm_mp3_state_t st, const char *title,
        const char *artist, uint32_t dur)
{
    uint64_t den = (uint64_t)dur * 1000u;
    uint64_t num = (uint64_t)sp->pos_ms;
    if (num > den) num = den;
    uint8_t br = sp->run ? 70 : 255, bgc = sp->run ? 255 : 190,
            bb = sp->run ? 110 : 40;
    if (s_mus_lay == 2 || s_mus_lay == 3) {          /* info, wall */
        int x0 = 0;                                  /* the lines' area */
        if (s_mus_lay == 3) {
            if (sp->ox == 0) {                       /* the wall's art */
                mus_art(art, st, H);
                return;
            }
            x0 = 64;
        }
        whm_display_fill(6, 6, 12);
        if (!sp->draw) return;
        int w = sp->vw - x0;
        span_line(sp, x0 + 1, 6, w - 2, title, 2, 235, 235, 245);
        if (artist[0])
            span_line(sp, x0 + 1, 26, w - 2, artist, 1, 160, 165, 200);
        span_bar(sp, x0 + 2, 40, w - 4, 4, num, den, br, bgc, bb);
        char tb[36];
        unsigned long ps = (unsigned long)(num / 1000u);
        snprintf(tb, sizeof(tb), "%lu:%02lu / %lu:%02lu", ps / 60, ps % 60,
                 (unsigned long)(dur / 60), (unsigned long)(dur % 60));
        span_center(sp, x0 + w / 2, x0, 48, tb, 150, 155, 180);
        return;
    }
    bool artlay = (s_mus_lay == 1);
    mus_art(art, st, artlay ? H : 49);
    if (artlay && !s_mus_ovl) return;
    whm_display_fill_rect(0, 49, W, 15, 6, 6, 12);
    if (!sp->draw) return;
    char line[100];
    if (artist[0])
        snprintf(line, sizeof(line), "%s - %s", title, artist);
    else
        strlcpy(line, title, sizeof(line));
    span_line(sp, 1, 50, sp->vw - 2, line, 1, 230, 230, 240);
    span_bar(sp, 2, 60, sp->vw - 4, 2, num, den, br, bgc, bb);
}

static void scr_music(void)
{
    mus_cfg_load();
    const uint8_t *art = whm_mp3_art();
    int idx;
    whm_mp3_state_t st = whm_mp3_state(&idx);
    char title[48], artist[48];
    title[0] = artist[0] = 0;
    if (idx >= 0) {
        whm_mp3_track_info(idx, title, sizeof(title), artist,
                           sizeof(artist));
    }
    uint32_t pos, dur;
    whm_mp3_progress(&pos, &dur);

    mus_span_t sp;
    if (mus_span_get(&sp)) {                 /* (rc10) the strip's one display */
        scr_music_span(&sp, art, st, title, artist, dur);
        music_sync_line();
        return;
    }
    /* each panel its own: the wall, alone, is the full layout */
    uint8_t lay = s_mus_lay == 3 ? 0 : s_mus_lay;
    if (lay == 2) {                          /* INFO layout: no art */
        whm_display_fill(6, 6, 12);
        if (idx >= 0) {
            marquee(3, 1, 6, W - 2, title, 2, 235, 235, 245);
            if (artist[0]) {
                marquee(0, 1, 26, W - 2, artist, 1, 160, 165, 200);
            }
            bar(2, 40, W - 4, 4, pos, dur ? dur : 1,
                st == WHM_MP3_PLAYING ? 70 : 255,
                st == WHM_MP3_PLAYING ? 255 : 190,
                st == WHM_MP3_PLAYING ? 110 : 40);
            char tb[36];
            snprintf(tb, sizeof(tb), "%lu:%02lu / %lu:%02lu",
                     (unsigned long)(pos / 60), (unsigned long)(pos % 60),
                     (unsigned long)(dur / 60), (unsigned long)(dur % 60));
            gfx_text_center(W / 2, 48, tb, 1, 150, 155, 180);
        } else {
            gfx_text_center(W / 2, 24, "NO TRACK", 1, C_DIM);
        }
        music_sync_line();
        return;
    }

    bool artlay = (lay == 1);
    mus_art(art, st, artlay ? H : 49);

    bool strip = !artlay || s_mus_ovl;
    if (strip) {
        whm_display_fill_rect(0, 49, W, 15, 6, 6, 12);
        if (idx >= 0) {
            const char *m = music_meta_pick(title, artist, 1, W - 2);
            marquee(3, 1, 50, W - 2, m, 1, 230, 230, 240);
            bar(2, 60, W - 4, 2, pos, dur ? dur : 1,
                st == WHM_MP3_PLAYING ? 70 : 255,
                st == WHM_MP3_PLAYING ? 255 : 190,
                st == WHM_MP3_PLAYING ? 110 : 40);
        } else {
            gfx_text_center(W / 2, 52, "2TAP PLAY", 1, C_HINT);
        }
    }
    music_sync_line();
}

typedef enum { OR_IDLE, OR_CONSULT, OR_REVEAL } or_state_t;
static or_state_t s_or_state = OR_IDLE;
static int64_t s_or_t0 = 0, s_or_last_shake = 0;
static int s_or_ans = -1, s_or_hits = 0;
static int64_t s_or_hit_t0 = 0;
static float s_or_base = 0.0f;       /* self-learned rest |a| - the
                                        old detector assumed rest =
                                        1.0 (g) while the driver
                                        speaks m/s2: gravity itself
                                        read as prophecy, 60x/s */
static int64_t s_or_quiet_t0 = 0;
static bool s_or_armed = true;

static const char *k_oracle[] = {
    "IT IS CERTAIN", "WITHOUT A DOUBT", "YES DEFINITELY",
    "SIGNS POINT TO YES", "OUTLOOK GOOD", "MOST LIKELY",
    "ASK AGAIN LATER", "REPLY HAZY TRY AGAIN", "CANNOT PREDICT NOW",
    "BETTER NOT TELL YOU", "DONT COUNT ON IT", "MY REPLY IS NO",
    "OUTLOOK NOT SO GOOD", "VERY DOUBTFUL", "SHIP IT",
    "REFLASH AND RETRY", "GREP THE LOGS", "42", "73",
    "CHECK YOUR SOLDER", "PACKET LOST ASK AGAIN", "TSF SAYS YES",
    "RACE CONDITION", "ITS A FEATURE", "REBOOT THE UNIVERSE",
};
#define ORACLE_N (sizeof(k_oracle) / sizeof(k_oracle[0]))

static void oracle_consult(float mag)
{
    int64_t gnow = esp_timer_get_time();
    if (s_or_state == OR_CONSULT) return;          /* mid-gather */
    if (s_or_state == OR_REVEAL &&
        gnow - s_or_t0 < 1800000) return;          /* let it land */
    int pick = (int)((esp_random() ^ (uint32_t)(mag * 1000.0f)) % ORACLE_N);
    if (pick == s_or_ans) pick = (pick + 1) % ORACLE_N;
    s_or_ans = pick;
    s_or_state = OR_CONSULT;
    s_or_t0 = esp_timer_get_time();
    whm_audio_tone_async(392, 500);
}

void whm_ui_oracle_ask(void)
{
    s_or_last_shake = esp_timer_get_time();
    oracle_consult(1.7f);
}

static void oracle_tap(void) { whm_ui_oracle_ask(); }

/* -------- the oracle v2: it speaks Ignition -------------------------
 * Fourteen hue-cycling sparks spiral inward as the hum builds; one
 * ring blooms outward on the ding, birthing the answer, which
 * dissolves in exactly like the boot name - two-line split for long
 * prophecies, scarf-orange underline beneath. Consults are STATE-
 * GATED: mid-theater shakes are ignored; a fresh shake after the
 * answer settles is the ritual re-ask. */
static void orc_split2(const char *s, char l1[20], char l2[20])
{
    l2[0] = 0;
    if (gfx_text_width(s, 1) <= 62) {
        strlcpy(l1, s, 20);
        return;
    }
    int n = (int)strlen(s), best = -1, bestw = 999;
    for (int i2 = 1; i2 < n - 1; i2++) {
        if (s[i2] != ' ') continue;
        char a[20], b[20];
        size_t la = (size_t)i2 + 1;
        strlcpy(a, s, la < 20 ? la : 20);
        strlcpy(b, s + i2 + 1, 20);
        int w1 = gfx_text_width(a, 1), w2 = gfx_text_width(b, 1);
        int w = w1 > w2 ? w1 : w2;
        if (w < bestw) { bestw = w; best = i2; }
    }
    if (best < 0) { strlcpy(l1, s, 20); return; }
    size_t la = (size_t)best + 1;
    strlcpy(l1, s, la < 20 ? la : 20);
    strlcpy(l2, s + best + 1, 20);
}

static void scr_oracle(void)
{
    chrome("", SCR_ORACLE);
    int64_t now = esp_timer_get_time();
    float t = (float)now / 1e6f;
    int cx = 32, cy = 27;

    /* shake detect, state-gated */
    float ax, ay, az, gx, gy, gz;
    if (whm_sensors_read_imu(&ax, &ay, &az, &gx, &gy, &gz) == ESP_OK) {
        float mag = sqrtf(ax * ax + ay * ay + az * az);
        if (s_or_base <= 0.01f) s_or_base = mag;   /* seed on entry */
        s_or_base += 0.02f * (mag - s_or_base);    /* slow gravity LP */
        float dev = fabsf(mag - s_or_base);
        float th = 0.45f * (s_or_base > 0.1f ? s_or_base : 1.0f);
        if (!s_or_armed) {                 /* quiet-rearm: must rest
                                              before counting again */
            if (dev < th * 0.3f) {
                if (!s_or_quiet_t0) s_or_quiet_t0 = now;
                if (now - s_or_quiet_t0 > 400000) {
                    s_or_armed = true;
                    s_or_hits = 0;
                }
            } else {
                s_or_quiet_t0 = 0;
            }
        } else if (dev > th) {
            if (now - s_or_hit_t0 > 600000) s_or_hits = 0;
            if (!s_or_hits) s_or_hit_t0 = now;
            s_or_hits++;
            if (s_or_hits >= 3 &&
                now - s_or_last_shake > 3500000) {
                s_or_last_shake = now;
                s_or_hits = 0;
                s_or_armed = false;
                s_or_quiet_t0 = 0;
                oracle_consult(dev / th);  /* guard inside */
            }
        }
    }

    if (s_or_state == OR_IDLE) {          /* quiet stage, drifting sparks */
        for (int i2 = 0; i2 < 3; i2++) {
            float ang = t * 0.8f + (float)i2 * 2.094f;
            int px = cx + (int)lroundf(cosf(ang) * 22.0f);
            int py = cy + (int)lroundf(sinf(ang) * 18.0f);
            uint8_t r, g, b;
            hsv_rgb((uint16_t)((i2 * 120 + (int)(t * 30)) % 360), 200,
                    70, &r, &g, &b);
            if (px >= 0 && px < W && py >= 0 && py < H) {
                whm_display_set_pixel((uint16_t)px, (uint16_t)py,
                                      r, g, b);
            }
        }
        gfx_text_center(W / 2, 50, "SHAKE ME", 1, 40, 40, 62);
        return;
    }

    if (s_or_state == OR_CONSULT) {
        int e = (int)((now - s_or_t0) / 1000);
        if (e >= 900) {                   /* the ding births the bloom */
            s_or_state = OR_REVEAL;
            s_or_t0 = now;
            whm_audio_tone_async(1318, 90);
            e = 0;
        } else {
            float p = (float)e / 900.0f;
            float pr = p * 1.15f;
            if (pr > 1.0f) pr = 1.0f;
            for (int i2 = 0; i2 < 14; i2++) {   /* the gathering */
                float ang = (float)i2 * 2.399f + t * 3.2f;
                float rr = 2.0f + 28.0f * (1.0f - pr);
                int px = cx + (int)lroundf(cosf(ang) * rr);
                int py = cy + (int)lroundf(sinf(ang) * rr * 0.9f);
                uint8_t r, g, b;
                hsv_rgb((uint16_t)((i2 * 26 + e / 6) % 360), 235,
                        (uint8_t)(90.0f + 165.0f * p), &r, &g, &b);
                if (px >= 0 && px < W && py >= 0 && py < H) {
                    whm_display_set_pixel((uint16_t)px, (uint16_t)py,
                                          r, g, b);
                }
            }
            uint8_t gv = (uint8_t)(p * 220.0f);
            whm_display_set_pixel(cx, cy, gv, gv, (uint8_t)(gv / 2));
            whm_display_set_pixel(cx + 1, cy, gv / 2, gv / 2, 20);
            whm_display_set_pixel(cx - 1, cy, gv / 2, gv / 2, 20);
            whm_display_set_pixel(cx, cy + 1, gv / 2, gv / 2, 20);
            whm_display_set_pixel(cx, cy - 1, gv / 2, gv / 2, 20);
            return;
        }
    }

    /* OR_REVEAL: bloom, dissolve, settle */
    int e2 = (int)((now - s_or_t0) / 1000);
    float rr = (float)e2 * 0.05f;
    int rv = 235 - (int)(rr * 6.5f);
    if (rv >= 8) {
        uint8_t r, g, b;
        hsv_rgb((uint16_t)(((200 - e2 / 12) % 360 + 360) % 360), 230,
                (uint8_t)rv, &r, &g, &b);
        for (int a2 = 0; a2 < 72; a2++) {
            float th = (float)a2 * 0.0873f;
            int px = cx + (int)lroundf(cosf(th) * rr);
            int py = cy + (int)lroundf(sinf(th) * rr * 0.9f);
            if (px >= 0 && px < W && py >= 0 && py < H) {
                whm_display_set_pixel((uint16_t)px, (uint16_t)py,
                                      r, g, b);
            }
        }
    }
    int av = (e2 - 120) * 255 / 350;
    if (av < 0) av = 0;
    if (av > 255) av = 255;
    const char *ans = k_oracle[s_or_ans];
    char l1[20], l2[20];
    uint8_t ar = (uint8_t)(213 * av / 255);
    uint8_t ag = (uint8_t)(194 * av / 255);
    uint8_t ab = (uint8_t)(167 * av / 255);
    uint16_t tw;
    int uy;
    if (gfx_text_width(ans, 2) <= 62) {
        gfx_text_center(W / 2, 21, ans, 2, ar, ag, ab);
        tw = gfx_text_width(ans, 2);
        uy = 21 + 16 + 2;
    } else {
        orc_split2(ans, l1, l2);
        if (l2[0]) {
            gfx_text_center(W / 2, 19, l1, 1, ar, ag, ab);
            gfx_text_center(W / 2, 29, l2, 1, ar, ag, ab);
            uint16_t w1 = gfx_text_width(l1, 1);
            uint16_t w2 = gfx_text_width(l2, 1);
            tw = w1 > w2 ? w1 : w2;
            uy = 29 + 8 + 2;
        } else {
            gfx_text_center(W / 2, 24, l1, 1, ar, ag, ab);
            tw = gfx_text_width(l1, 1);
            uy = 24 + 8 + 2;
        }
    }
    if (e2 >= 900) {                      /* scarf-orange underline */
        int ux = (e2 - 900) * (int)tw / 300;
        if (ux > (int)tw) ux = (int)tw;
        whm_display_fill_rect((uint16_t)((W - tw) / 2), (uint16_t)uy,
                              (uint16_t)ux, 2, 150, 45, 8);
    }
    if (e2 > 1400) {                      /* settled: sparks return */
        for (int i2 = 0; i2 < 3; i2++) {
            float ang = t * 0.8f + (float)i2 * 2.094f;
            int px = cx + (int)lroundf(cosf(ang) * 26.0f);
            int py = cy + (int)lroundf(sinf(ang) * 20.0f);
            uint8_t r, g, b;
            hsv_rgb((uint16_t)((i2 * 120 + (int)(t * 30)) % 360), 200,
                    70, &r, &g, &b);
            if (px >= 0 && px < W && py >= 0 && py < H &&
                (py < 15 || py > 40)) {
                whm_display_set_pixel((uint16_t)px, (uint16_t)py,
                                      r, g, b);
            }
        }
    }
}

static void net_flock_line(uint16_t yy)
{
    whm_sync_role_t r = whm_sync_role();
    char l[28];
    if (r == WHM_SYNC_MEMBER) {
        int64_t age = whm_sync_conductor_age_us();
        bool ok = age >= 0 && age < 10000000LL;
        snprintf(l, sizeof(l), "flock:%s %s", whm_sync_anchor_name(),
                 ok ? "ok" : "lost");
        gfx_text(2, yy, l, 1, ok ? 90 : 235, ok ? 220 : 80,
                 ok ? 110 : 60);
    } else if (r == WHM_SYNC_CONDUCTOR) {
        int stn = whm_wifi_ap_stations();
        snprintf(l, sizeof(l), "flock:%d joined", stn < 0 ? 0 : stn);
        gfx_text(2, yy, l, 1, 130, 190, 220);
    }
}

static void scr_level(void)
{
    static float fx = 0, fy = 0;
    chrome("LEVEL", SCR_LEVEL);

    float ax, ay, az, gx, gy, gz;
    if (whm_sensors_read_imu(&ax, &ay, &az, &gx, &gy, &gz) != ESP_OK) {
        gfx_text_center(W / 2, 26, "NO IMU", 1, C_BAD);
        return;
    }
    /* lowpass; flip signs to taste on the bench if bubble feels inverted */
    fx += 0.25f * (ax - fx);
    fy += 0.25f * (ay - fy);

    int cx = W / 2, cy = H / 2 + 2;
    /* rings + crosshair */
    for (int r = 8; r <= 24; r += 8) {
        whm_display_fill_rect(cx - r, cy - r, 2 * r, 1, 35, 35, 55);
        whm_display_fill_rect(cx - r, cy + r, 2 * r + 1, 1, 35, 35, 55);
        whm_display_fill_rect(cx - r, cy - r, 1, 2 * r, 35, 35, 55);
        whm_display_fill_rect(cx + r, cy - r, 1, 2 * r + 1, 35, 35, 55);
    }
    whm_display_fill_rect(cx - 26, cy, 53, 1, 60, 60, 90);
    whm_display_fill_rect(cx, cy - 26, 1, 53, 60, 60, 90);

    /* axes swapped per bench report 2026-09-06: panel-X responds to the
       IMU's Y and vice versa. Signs verified separately; flip here if the
       bubble still runs the wrong way on either axis. */
    /* bench 2026-09-07: X correct after the swap, Y inverted - negate.
       Readouts flipped to agree with the bubble's directions. */
    float k = 24.0f / 9.81f;
    int dx = (int)(fy * k), dy = -(int)(fx * k);
    if (dx > 24) dx = 24;
    if (dx < -24) dx = -24;
    if (dy > 24) dy = 24;
    if (dy < -24) dy = -24;
    bool centered = (abs(dx) <= 2 && abs(dy) <= 2);
    whm_display_fill_rect(cx + dx - 1, cy + dy - 1, 3, 3,
                          centered ? 40 : 255, centered ? 255 : 180, 40);

    char buf[16];
    float pitch = -atan2f(fx, fabsf(az) + 0.01f) * 57.296f;
    float roll = atan2f(fy, fabsf(az) + 0.01f) * 57.296f;
    snprintf(buf, sizeof(buf), "P%+03d R%+03d", (int)pitch, (int)roll);
    gfx_text_center(W / 2, H - 11, buf, 1, 100, 100, 120);
}

static void scr_env(void)
{
    chrome("ENV", SCR_ENV);
    float t, rh;
    char buf[16];
    if (whm_sensors_read_th(&t, &rh) != ESP_OK) {
        gfx_text_center(W / 2, 26, "NO SHTC3", 1, C_BAD);
        return;
    }
    /* display hysteresis on top of the sensor-side filter: the shown value
       only moves once the filtered value clears the deadband, so digits
       never oscillate on a rounding boundary */
    static bool sh_init = false;
    static float sh_t, sh_rh;
    if (!sh_init) { sh_t = t; sh_rh = rh; sh_init = true; }
    if (fabsf(t - sh_t) >= 0.15f) sh_t = t;
    if (fabsf(rh - sh_rh) >= 0.8f) sh_rh = rh;

    snprintf(buf, sizeof(buf), "%.1fC", sh_t);
    gfx_text_center(W / 2, 14, buf, 2, 255, 180, 60);
    bar(4, 39, 56, 4, (uint32_t)(sh_rh * 10.0f), 1000, 70, 170, 255);
    snprintf(buf, sizeof(buf), "%.0f%%RH", sh_rh);
    gfx_text_center(W / 2, 48, buf, 1, 120, 170, 255);
}

static void scr_net(void)
{
    chrome("NET", SCR_NET);
    char buf[48], ip[20] = "";
    bool sta = whm_wifi_is_sta();

    snprintf(buf, sizeof(buf), "%s %s", sta ? "STA" : "AP", whm_wifi_ssid());
    marquee(4, 1, 11, W - 2, buf, 1, 200, 200, 200);

    if (whm_wifi_ip_str(ip, sizeof(ip)) == ESP_OK && ip[0] && strcmp(ip, "0.0.0.0")) {
        marquee_m(5, MQ_BOUNCE, 1, 21, W - 2, ip, 1, 90, 200, 90);
    } else {
        gfx_text(1, 21, sta ? "connecting" : "no ip", 1, 200, 160, 60);
    }

    if (sta) {
        int rssi = whm_wifi_rssi();
        if (rssi != 127) {
            int bars = rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : 1;
            for (int i = 0; i < 4; i++) {
                uint8_t on = i < bars;
                whm_display_fill_rect(2 + i * 5, 40 - i * 3, 3, 3 + i * 3,
                                      on ? 60 : 25, on ? 220 : 25, on ? 60 : 25);
            }
            snprintf(buf, sizeof(buf), "%ddBm", rssi);
            gfx_text(26, 33, buf, 1, 150, 150, 150);
        }
    } else {
        int n = whm_wifi_ap_stations();
        snprintf(buf, sizeof(buf), "%d joined", n < 0 ? 0 : n);
        gfx_text(1, 33, buf, 1, 150, 150, 150);
    }

    double ppm;
    if (whm_wifi_drift(&ppm)) {
        snprintf(buf, sizeof(buf), "TSF%+.1fppm", ppm);
        gfx_text(1, 50, buf, 1, 160, 120, 220);
    } else {
        gfx_text(1, 50, "TSF --", 1, 90, 90, 110);
    }
    net_flock_line(54);
}

static void scr_sys(void)
{
    chrome("SYS", SCR_SYS);
    char buf[24], up[16];
    gfx_text_center(W / 2, 11, "WHM " WHM_VERSION, 1, 255, 255, 255);

    snprintf(buf, sizeof(buf), "HEAP %uK",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    gfx_text(1, 23, buf, 1, 90, 200, 90);
    snprintf(buf, sizeof(buf), "PSRM %uK",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    gfx_text(1, 33, buf, 1, 90, 170, 220);

    fmt_uptime(up, sizeof(up));
    snprintf(buf, sizeof(buf), "UP %s", up);
    gfx_text(1, 43, buf, 1, 200, 160, 60);
    gfx_text(1, 53, "IDF 5.5.2", 1, C_HINT);
}

static void scr_sd(void)
{
    chrome("SD", SCR_SD);
    char buf[24];

    if (whm_storage_maintenance()) {
        gfx_text_center(W / 2, 16, "FORMATTING", 1, 255, 190, 60);
        gfx_text_center(W / 2, 27, "do not", 1, 200, 120, 60);
        gfx_text_center(W / 2, 36, "power off", 1, 200, 120, 60);
        /* indeterminate sweep */
        uint32_t ph = (uint32_t)((esp_timer_get_time() / 30000) % (W - 8));
        whm_display_fill_rect(4, 48, W - 8, 3, BAR_TRACK);
        uint16_t bx = 4 + (uint16_t)ph;
        uint16_t bw = bx + 10 > (W - 4) ? (W - 4) - bx : 10;
        whm_display_fill_rect(bx, 48, bw, 3, 255, 190, 60);
        return;
    }
    if (!whm_storage_mounted()) {
        gfx_text_center(W / 2, 24, "NO CARD", 1, C_BAD);
        gfx_text_center(W / 2, 36, "insert to mount", 1, C_DIM);
        return;
    }
    /* f_getfree can walk the FAT - poll it gently, not at frame rate */
    static int64_t last_us = 0;
    static uint32_t c_total = 0, c_free = 0;
    static bool have = false;
    int64_t now = esp_timer_get_time();
    if (!have || now - last_us > 2000000LL) {
        uint32_t t, f;
        if (whm_storage_stats(&t, &f) == ESP_OK) {
            c_total = t; c_free = f; have = true;
        }
        last_us = now;
    }
    if (have) {
        gfx_text_center(W / 2, 13, "CARD OK", 1, C_GOOD);
        snprintf(buf, sizeof(buf), "%luM tot", (unsigned long)c_total);
        gfx_text(4, 26, buf, 1, 200, 200, 200);
        snprintf(buf, sizeof(buf), "%luM free", (unsigned long)c_free);
        gfx_text(4, 36, buf, 1, 200, 200, 200);
        bar(4, 48, 56, 4, c_total - c_free, c_total ? c_total : 1,
            255, 170, 70);
    } else {
        gfx_text_center(W / 2, 26, "reading...", 1, C_DIM);
    }
}

static void scr_vu(bool entering, bool leaving)
{
    static float pk_l = 0, pk_r = 0;
    if (entering) {
        if (whm_audio_mic_start() != ESP_OK) { /* drawn below as error */ }
        pk_l = pk_r = 0;
    }
    if (leaving) {
        whm_audio_mic_stop();
        return;
    }
    chrome("VU", SCR_VU);
    float l = 0, r = 0;
    if (!whm_audio_mic_active() || whm_audio_mic_read_rms(&l, &r) != ESP_OK) {
        gfx_text_center(W / 2, 26, "MIC ERR", 1, C_BAD);
        return;
    }
    /* raw rms -> dBFS -> 0..44 px (floor -60dB) */
    for (int ch = 0; ch < 2; ch++) {
        float rms = ch ? r : l;
        float db = 20.0f * log10f((rms + 1.0f) / 32768.0f);
        if (db < -60) db = -60;
        int hgt = (int)((db + 60.0f) * (44.0f / 60.0f));
        float *pk = ch ? &pk_r : &pk_l;
        if (hgt > *pk) *pk = (float)hgt; else *pk -= 0.6f;
        if (*pk < 0) *pk = 0;

        int x = ch ? 36 : 14;
        whm_display_fill_rect(x, 12, 14, 44, 18, 18, 30);
        for (int yy = 0; yy < hgt; yy++) {
            uint8_t rr = yy > 36 ? 255 : yy > 28 ? 255 : 40;
            uint8_t gg = yy > 36 ? 60 : 220;
            whm_display_fill_rect(x + 1, 12 + 44 - 1 - yy, 12, 1, rr, gg, 40);
        }
        int py = 12 + 44 - 1 - (int)*pk;
        whm_display_fill_rect(x + 1, py, 12, 1, 255, 255, 255);
    }
    gfx_text(10, H - 11, "L", 1, C_DIM);
    gfx_text(48, H - 11, "R", 1, C_DIM);
}

/* Conway's Life, age-colored */
static uint8_t *s_life_a = NULL, *s_life_b = NULL;
static int64_t s_life_seeded_at = 0;

static void life_seed(void)
{
    for (int i = 0; i < W * H; i++) {
        s_life_a[i] = (esp_random() % 100 < 22) ? 1 : 0;
    }
    s_life_seeded_at = esp_timer_get_time();
}

/* Fleet mode: both units must sow the SAME field for their window at the
 * same instant - deterministic xorshift seeded from (epoch, strip idx). */
static void life_seed_det(uint32_t epoch, uint8_t idx)
{
    uint32_t st = 0x9E3779B9u ^ (epoch * 2654435761u) ^
                  ((uint32_t)idx * 40503u);
    if (!st) st = 1;
    for (int i = 0; i < W * H; i++) {
        st ^= st << 13;
        st ^= st >> 17;
        st ^= st << 5;
        s_life_a[i] = ((st & 0xFF) < 56) ? 1 : 0;   /* ~22%% */
    }
    s_life_seeded_at = esp_timer_get_time();
}

/* One generation with optional ghost columns (fleet seams). ghostL/R are
 * neighbor edge ages or NULL for local torus wrap. */
static int life_step(const uint8_t *ghostL, const uint8_t *ghostR)
{
    int pop = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int n = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    int xx = x + dx, yy = (y + dy + H) % H;
                    uint8_t v;
                    if (xx < 0) {
                        v = ghostL ? ghostL[yy]
                                   : s_life_a[yy * W + (W - 1)];
                    } else if (xx >= W) {
                        v = ghostR ? ghostR[yy] : s_life_a[yy * W];
                    } else {
                        v = s_life_a[yy * W + xx];
                    }
                    if (v) n++;
                }
            }
            uint8_t age = s_life_a[y * W + x];
            uint8_t nx = 0;
            if (age && (n == 2 || n == 3)) nx = age < 250 ? age + 1 : age;
            else if (!age && n == 3) nx = 1;
            s_life_b[y * W + x] = nx;
            if (nx) pop++;
        }
    }
    uint8_t *t = s_life_a;
    s_life_a = s_life_b;
    s_life_b = t;
    return pop;
}

static void scr_life(bool entering, int64_t tf)
{
    {
        uint8_t wi, wn; uint16_t ws;
        whm_ui_wander_get(&wi, &wn, &ws);
        s_life_wx = (uint32_t)wi * 64u;
    }
    if (!s_life_a) {
        s_life_a = heap_caps_calloc(W * H, 1, MALLOC_CAP_SPIRAM);
        s_life_b = heap_caps_calloc(W * H, 1, MALLOC_CAP_SPIRAM);
        if (!s_life_a) s_life_a = heap_caps_calloc(W * H, 1,
                                      MALLOC_CAP_INTERNAL);
        if (!s_life_b) s_life_b = heap_caps_calloc(W * H, 1,
                                      MALLOC_CAP_INTERNAL);
        if (!s_life_a || !s_life_b) return;
        uint8_t p8 = 0;
        if (whm_settings_get_u8("life_pal", &p8) == ESP_OK &&
            p8 < LIFE_PAL_N) {
            s_life_pal = p8;
        }
        life_seed();
    }
    if (entering) life_seed();

    uint8_t sidx, sn;
    uint16_t sspd;
    whm_ui_wander_get(&sidx, &sn, &sspd);

    if (sn > 1) {
        /* FLEET: one CA across the strip. Generations gate on the show
           clock (100ms/gen), edges exchange over whmcast, reseeds follow
           a deterministic 60s epoch schedule (local random/pop reseeds
           would diverge the flock). Stale ghosts approximate one seam
           column for one generation and self-heal. */
        int64_t t = tf;
        uint32_t gen_now = (uint32_t)(t / 100000LL);
        uint32_t epoch = gen_now / 600u;
        static uint32_t last_gen = 0, last_epoch = 0xFFFFFFFFu;
        if (epoch != last_epoch) {
            life_seed_det(epoch, sidx);
            last_epoch = epoch;
            last_gen = gen_now;
        }
        uint8_t gl[64], gr[64];
        uint8_t lp = (uint8_t)((sidx + sn - 1) % sn);
        uint8_t rp = (uint8_t)((sidx + 1) % sn);
        int steps = (int)(gen_now - last_gen);
        if (steps > 3) steps = 3;           /* hiccup: cap catch-up */
        while (steps-- > 0) {
            const uint8_t *pl =
                whm_sync_life_edge(lp, 1, gl, NULL) ? gl : NULL;
            const uint8_t *pr =
                whm_sync_life_edge(rp, 0, gr, NULL) ? gr : NULL;
            life_step(pl, pr);
            last_gen++;
            uint8_t colL[64], colR[64];
            for (int y = 0; y < H; y++) {
                colL[y] = s_life_a[y * W];
                colR[y] = s_life_a[y * W + (W - 1)];
            }
            whm_sync_life_send(sidx, 0, last_gen, colL);
            whm_sync_life_send(sidx, 1, last_gen, colR);
        }
    } else {
        static int div = 0;
        if ((++div % 3) == 0) {            /* ~10 gen/s, solo */
            int pop = life_step(NULL, NULL);
            if (pop < 12 ||
                esp_timer_get_time() - s_life_seeded_at >
                    45LL * 1000000LL) {
                life_seed();
            }
        }
    }

    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint8_t age = s_life_a[y * W + x];
            if (!age) continue;
            uint8_t r, g, b;
            life_color(age, (uint8_t)x, (uint8_t)y, &r, &g, &b);
            whm_display_set_pixel(x, y, r, g, b);
        }
    }
    if (esp_timer_get_time() < s_life_toast_until) {
        whm_display_fill_rect(0, 51, W, 13, 0, 0, 0);
        gfx_text_center(W / 2, 54, k_life_pal_names[s_life_pal], 1,
                        230, 230, 240);
    }
}

/* --------------------------------------------------------------- patterns */

static void pat_corners(void)
{
    whm_display_fill_rect(0, 0, W, 1, 255, 255, 255);
    whm_display_fill_rect(0, H - 1, W, 1, 255, 255, 255);
    whm_display_fill_rect(0, 0, 1, H, 255, 255, 255);
    whm_display_fill_rect(W - 1, 0, 1, H, 255, 255, 255);
    whm_display_fill_rect(2, 2, 8, 8, 255, 0, 0);
    whm_display_fill_rect(W - 10, 2, 8, 8, 0, 255, 0);
    whm_display_fill_rect(2, H - 10, 8, 8, 0, 0, 255);
    whm_display_fill_rect(W - 10, H - 10, 8, 8, 255, 255, 255);
}

static void pat_gradients(void)
{
    static uint8_t *row = NULL;
    if (!row) row = malloc((size_t)64 * 3);
    if (!row) return;
    for (uint16_t y = 0; y < H; y++) {
        for (uint16_t x = 0; x < W; x++) {
            uint8_t r = (y < H / 2) ? (uint8_t)((x * 255) / (W - 1)) : 0;
            uint8_t g = (y >= H / 2) ? (uint8_t)((y * 255) / (H - 1)) : 0;
            uint8_t b = (uint8_t)(((x + y) * 255) / (W + H - 2));
            row[x * 3] = r; row[x * 3 + 1] = g; row[x * 3 + 2] = b / 2;
        }
        whm_display_blit_rgb888(0, y, W, 1, row);
    }
}

static void pat_grayscale(void)
{
    const int steps = 8;
    for (int i = 0; i < steps; i++) {
        uint8_t v = (uint8_t)((i * 255) / (steps - 1));
        whm_display_fill_rect((uint16_t)(i * W / steps), 0,
                              (uint16_t)(W / steps), H, v, v, v);
    }
}

static void pat_checker(void)
{
    for (uint16_t y = 0; y < H; y++)
        for (uint16_t x = 0; x < W; x++) {
            uint8_t v = ((x ^ y) & 1) ? 255 : 0;
            whm_display_set_pixel(x, y, v, v, v);
        }
}

/* stepped sweep with pacing stats; call at 60fps */
static void pat_sweep_step(bool entering)
{
    static uint16_t x;
    static int64_t next, worst, sum;
    static uint32_t frames;
    if (entering) {
        x = 0; worst = sum = 0; frames = 0;
        next = esp_timer_get_time();
    }
    whm_display_fill(0, 0, 12);
    whm_display_fill_rect(x, 0, 2, H, 255, 255, 255);
    x = (uint16_t)((x + 1) % (W - 1));
    frames++;

    int64_t now = esp_timer_get_time();
    int64_t late = now - next;
    if (late > worst) worst = late;
    if (late > 0) sum += late;
    next += 1000000 / 60;
    if (frames % 600 == 0) {
        ESP_LOGI(TAG, "sweep: %lu frames, worst miss %lld us, avg %lld us",
                 (unsigned long)frames, (long long)worst,
                 (long long)(sum / frames));
    }
}

/* ----------------------------------------------------------------- button */

static void button_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << WHM_BUTTON_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&cfg);
}

#define DBL_MS   500
#define HOLD_MS  600

typedef enum { BE_NONE, BE_SINGLE, BE_DOUBLE, BE_LONG } btn_ev_t;

/* debounced edges + single/double/long classification. Screens without a
 * double handler get SINGLE on release instantly; only app screens pay the
 * DBL_MS disambiguation wait. */
static btn_ev_t button_service(bool screen_has_tap2)
{
    static bool db_level = false;
    static int64_t db_t = 0;
    static bool down = false, long_fired = false, pend1 = false;
    static int64_t t_down = 0, t_pend = 0, t_lastup = 0;

    int64_t now = esp_timer_get_time();
    bool raw = gpio_get_level(WHM_BUTTON_BOOT) == 0;
    if (raw != db_level && now - db_t > 20000) {
        db_level = raw;
        db_t = now;
        if (raw) {                         /* DOWN */
            down = true;
            t_down = now;
            long_fired = false;
        } else if (down) {                 /* UP */
            down = false;
            if (!long_fired) {
                if (pend1 && now - t_lastup <= DBL_MS * 1000) {
                    pend1 = false;
                    t_lastup = now;
                    return BE_DOUBLE;
                }
                t_lastup = now;
                if (screen_has_tap2) {
                    pend1 = true;
                    t_pend = now;
                } else {
                    return BE_SINGLE;
                }
            }
        }
    }
    if (down && !long_fired && now - t_down >= HOLD_MS * 1000) {
        long_fired = true;
        pend1 = false;
        return BE_LONG;
    }
    if (pend1 && now - t_pend > DBL_MS * 1000) {
        pend1 = false;
        return BE_SINGLE;
    }
    return BE_NONE;
}

/* ------------------------------------------------------------------- task */

/* THE PRIMITIVES, TIMED ON THE PANEL (0.74.2-rc4). rc3's [P] put the
   scene at 9.5 ms of a 10.5 ms draw; the walker harness's count of what a
   frame does (about 2,500 wk_px calls - 950 on the glass - one full
   fill, ~360 sinf/cosf/atan2f, ~200 chunk lookups) priced at the chip's
   rate said 3-4 ms. 'walk bench' asks the display task to time each
   primitive once, at the head of its next frame (the back buffer it
   scribbles on is redrawn whole by that frame), and print one [B] line:
   a full fill, a pixel through the driver, through wk_px, off the glass,
   a pixel of a one-row rect, sinf, floorf, an int64 divide, a whole sky,
   a wall-clock conversion. Read-only for the world: wk_sky and
   wk_wall_tm are pure functions of their arguments. */
static volatile bool s_bench_req;
void whm_ui_walk_bench(void) { s_bench_req = true; }
static __attribute__((noinline)) void ui_bench(void)
{
    static volatile float vf = 1.25f;
    static volatile int64_t vi = 1234567891234LL;
    volatile float acc = 0.0f;
    volatile int64_t iacc = 0;
    uint32_t px = (uint32_t)W * H;
    if (!px) return;
    bool dir = whm_display_direct();      /* (rc5) as a walker frame has it */
    int64_t t0 = esp_timer_get_time(), t1;
    for (int i = 0; i < 8; i++) whm_display_fill((uint8_t)(i * 9), 3, 7);
    t1 = esp_timer_get_time();
    uint32_t fill_us = (uint32_t)((t1 - t0) / 8);
    t0 = t1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            whm_display_set_pixel((uint16_t)x, (uint16_t)y, (uint8_t)x,
                                  (uint8_t)y, 9);
    t1 = esp_timer_get_time();
    uint32_t sp_ns = (uint32_t)((t1 - t0) * 1000 / px);
    t0 = t1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) wk_px(x, y, 5, (uint8_t)x, (uint8_t)y);
    t1 = esp_timer_get_time();
    uint32_t wp_ns = (uint32_t)((t1 - t0) * 1000 / px);
    t0 = t1;
    if (dir)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                whm_direct_px(&whm_direct_now, x, y, (uint8_t)y, 7,
                              (uint8_t)x);
    t1 = esp_timer_get_time();
    uint32_t dx_ns = dir ? (uint32_t)((t1 - t0) * 1000 / px) : 0;
    t0 = t1;
    for (int i = 0; i < 4096; i++) wk_px(-1 - (i & 7), i & 63, 1, 2, 3);
    t1 = esp_timer_get_time();
    uint32_t off_ns = (uint32_t)((t1 - t0) * 1000 / 4096);
    t0 = t1;
    for (int y = 0; y < H; y++)
        whm_display_fill_rect(0, (uint16_t)y, W, 1, 4, (uint8_t)y, 6);
    t1 = esp_timer_get_time();
    uint32_t row_ns = (uint32_t)((t1 - t0) * 1000 / px);
    t0 = t1;
    for (int i = 0; i < 1000; i++) acc += sinf(vf + (float)i * 0.001f);
    t1 = esp_timer_get_time();
    uint32_t sin_ns = (uint32_t)(t1 - t0);          /* us per 1000 = ns */
    t0 = t1;
    for (int i = 0; i < 1000; i++) acc += floorf(vf * (float)i);
    t1 = esp_timer_get_time();
    uint32_t flo_ns = (uint32_t)(t1 - t0);
    t0 = t1;
    for (int i = 0; i < 1000; i++) iacc += (vi + i) / 90000;
    t1 = esp_timer_get_time();
    uint32_t div_ns = (uint32_t)(t1 - t0);
    int64_t t = whm_wifi_tsf_now();
    if (t <= 0) t = esp_timer_get_time();
    float cam = (float)s_cam_acc, f = wk_daylight_at(t);
    t0 = esp_timer_get_time();
    for (int i = 0; i < 4; i++) wk_sky(t, cam, (int)s_w_idx, f);
    t1 = esp_timer_get_time();
    uint32_t sky_us = (uint32_t)((t1 - t0) / 4);
    t0 = t1;
    struct tm lt;
    for (int i = 0; i < 100; i++) (void)wk_wall_tm(t + i, &lt);
    t1 = esp_timer_get_time();
    uint32_t tm_ns = (uint32_t)((t1 - t0) * 10);
    (void)acc; (void)iacc;
    printf("[B] fill %lu us | pixel: set_pixel %lu ns, wk_px %lu ns, "
           "direct %s%lu ns, off the glass %lu ns, in a row rect %lu ns | "
           "sinf %lu ns | floorf %lu ns | i64 div %lu ns | sky %lu us | "
           "wall_tm %lu ns\n",
           (unsigned long)fill_us, (unsigned long)sp_ns,
           (unsigned long)wp_ns, dir ? "" : "(none) ",
           (unsigned long)dx_ns, (unsigned long)off_ns,
           (unsigned long)row_ns, (unsigned long)sin_ns,
           (unsigned long)flo_ns, (unsigned long)div_ns,
           (unsigned long)sky_us, (unsigned long)tm_ns);
}
void whm_ui_task(void *arg)
{
    (void)arg;
    W = whm_display_width();
    H = whm_display_height();
    if (!W || !H) {
        ESP_LOGE(TAG, "display not running; ui task exiting");
        vTaskDelete(NULL);
        return;
    }
    /* (rc7) and its network sends go to a sender task: a send that waits
       in lwIP never holds a frame again either (whm_sync_tx_here) */
    whm_sync_tx_here();
    /* this task's printf goes to a ring, printed by a low task: a console
       that isn't reading never holds a frame again (FS-5, whm_defer.h) */
    if (!whm_defer_stdout())
        ESP_LOGW(TAG, "console defer unavailable - printing directly");
    button_init();
    timer_load_default();
    ui_nap_init();                 /* here: the wake's interrupt on core 1 */

    uint8_t boot_auto = 0;
    whm_settings_get_u8("boot_auto", &boot_auto);
    if (boot_auto) s_mode = M_SCR_AUTO;
    uint8_t wdiag = 1;                 /* [W] + [P]: on unless saved off */
    if (whm_settings_get_u8("walk_diag", &wdiag) == ESP_OK)
        s_walk_diag = wdiag != 0;

    ui_mode_t drawn_mode = M_PAT_CYCLE;     /* != boot mode -> first-frame entering */
    screen_t drawn_screen = SCR_COUNT;
    pattern_t drawn_pattern = P_COUNT;
    int64_t screen_since = esp_timer_get_time();
    int64_t cycle_stage_until = 0;
    int cycle_stage = 0;

    while (1) {
        if (s_bench_req) {              /* 'walk bench' (rc4): once, here */
            s_bench_req = false;
            ui_bench();
        }
        timer_service();
        bool in_scr = (s_mode == M_SCR_AUTO || s_mode == M_SCR_HOLD);
        btn_ev_t be = button_service(in_scr && k_tap2[s_screen] != NULL);
        if (s_sas.active && s_sas.done < 0 && be != BE_NONE) {
            if (be == BE_SINGLE) whm_whlink_sas_result(true);
            else if (be == BE_LONG) whm_whlink_sas_result(false);
            be = BE_NONE;              /* the pairing owns the tap */
        }
        if (s_mode == M_BOOT) {
            if (be != BE_NONE) {
                s_boot0 = esp_timer_get_time() - 2100000;
            }
            be = BE_NONE;
        }
        if (be == BE_SINGLE) {
            if (in_scr) whm_ui_screen_set("next");
            else ui_resume_screens();
        } else if (be == BE_DOUBLE) {
            if (in_scr && k_tap2[s_screen]) k_tap2[s_screen]();
            else if (!in_scr) ui_resume_screens();
        } else if (be == BE_LONG) {
            if (in_scr && k_hold[s_screen]) {
                k_hold[s_screen]();
            } else if (in_scr) {
                if (s_mode == M_SCR_AUTO) {
                    s_mode = M_SCR_HOLD;
                    s_gen++;
                    ESP_LOGI(TAG, "rotation paused (holding %s)",
                             k_scr_names[s_screen]);
                } else {
                    whm_ui_screen_set("auto");
                }
            } else {
                whm_ui_screen_set("auto");
            }
        }

        /* media requests and live arrivals are APPLIED here, by the one
           task that draws (0.74.1): it engages the media pattern and
           returns to the saved screen when the file ends or the lane
           idles */
        if (s_mode != M_BOOT) whm_media_poll();
        ui_mode_t mode = s_mode;
        if (s_sas.active) {            /* SAS pairing takes the
                                          stage (and the button) */
            int64_t tf = ui_frame_wait_div(2);
            if (sas_screen(tf)) {
                ui_present(tf);
                continue;
            }
        }
        if (s_otui.active) {           /* OTA takeover at the TRUE
                                          loop head - two prior
                                          placements sat below
                                          branches that continue
                                          (M_TEXT, then the screens
                                          line); the photo of a home
                                          screen mid-pull convicted
                                          the second */
            int64_t tf = ui_frame_wait_div(2);
            if (ota_screen(tf)) {
                ui_present(tf);
                continue;
            }
        }
        bool in_screens = (mode == M_SCR_AUTO || mode == M_SCR_HOLD);
        bool was_screens = (drawn_mode == M_SCR_AUTO || drawn_mode == M_SCR_HOLD);
        if (in_screens) {
            s_frame_t = ui_frame_wait_div(2);   /* 30fps screens line */
        }

        if (in_screens) {
            if (mode == M_SCR_AUTO &&
                esp_timer_get_time() - screen_since >
                    (int64_t)AUTO_DWELL_MS * 1000) {
                s_screen = (screen_t)((s_screen + 1) % SCR_COUNT);
            }
            screen_t scr = s_screen;
            bool entering = !was_screens || (scr != drawn_screen) ||
                            (mode != drawn_mode);
            if (entering) {
                if (drawn_screen == SCR_VU && scr != SCR_VU) {
                    scr_vu(false, true);        /* close mic */
                }
                screen_since = esp_timer_get_time();
            }
            whm_display_clear();
            switch (scr) {
            case SCR_HOME:  scr_home(entering); break;
            case SCR_CLOCK: scr_clock(); break;
            case SCR_TIMER: scr_timer(); break;
            case SCR_WATCH: scr_watch(); break;
            case SCR_MUSIC: scr_music(); break;
            case SCR_LEVEL: scr_level(); break;
            case SCR_ENV:   scr_env(); break;
            case SCR_NET:   scr_net(); break;
            case SCR_SYS:   scr_sys(); break;
            case SCR_SD:    scr_sd(); break;
            case SCR_VU:    scr_vu(entering && drawn_screen != SCR_VU, false); break;
            case SCR_LIFE:  scr_life(entering, s_frame_t); break;
            case SCR_ORACLE: scr_oracle(); break;
            default: break;
            }
            drawn_screen = scr;
            drawn_mode = mode;
            if (s_mode == M_SCR_AUTO || s_mode == M_SCR_HOLD) {
            status_edges_and_bar();
        }
        ui_present(0);
            continue;
        }

        /* transitioning out of screens: release screen resources */
        if (was_screens) {
            if (drawn_screen == SCR_VU) scr_vu(false, true);
            drawn_screen = SCR_COUNT;
        }

        if (mode == M_BOOT) {
            if (!s_boot0) {
                { uint8_t hv = 1; whm_settings_get_u8("hud", &hv);
      s_hud = hv != 0; }
    printf("ui: alive (Ignition)\n");
                s_boot0 = esp_timer_get_time();
                whm_audio_chime_async();     /* relocated: phase lock */
            }
            int ms = (int)((esp_timer_get_time() - s_boot0) / 1000);
            whm_display_clear();
            ignition_render(ms);
            whm_display_flip();
            if (ms > 2025) {                 /* ~1.5x: sound decays,
                                                light lingers */
                uint8_t bm = 0;
                whm_settings_get_u8("bootmode", &bm);
                s_screen = SCR_HOME;
                s_mode = bm ? M_SCR_AUTO : M_SCR_HOLD;
                s_gen++;
            }
            vTaskDelay(pdMS_TO_TICKS(16));
            continue;
        }

        if (mode == M_TEXT) {
            drawn_mode = M_TEXT;
            drawn_pattern = P_COUNT;
            int64_t tf = ui_frame_wait_div(1);
            whm_display_clear();
            scr_text(tf);
            whm_display_flip();
            continue;
        }

        if (mode == M_PAT_HOLD) {
            pattern_t p = s_pattern;
            bool entering = (drawn_mode != M_PAT_HOLD) || (p != drawn_pattern);
            drawn_mode = M_PAT_HOLD;
            drawn_pattern = p;

            if (p == P_SWEEP) {
                pat_sweep_step(entering);
                ui_present(0);
                vTaskDelay(pdMS_TO_TICKS(16));
                continue;
            }
            if (p == P_MEDIA) {
                /* (0.76.0-rc11) as the walker and the fire: drawn AHEAD of
                   its line and flipped AT it. Until rc11 the video waited
                   for the line and then drew - a live frame's decode (8-18
                   ms a strip) and the blit came after the line, on each
                   panel by its own amount; now the next frame is decoded
                   after the flip before (whm_media_after_present), and what
                   is left in the lead is a copy and the blit */
                int64_t tf = ui_media_wait();
                ui_media_draw(tf);           /* redraws its frame EVERY line */
                ui_present_ex(tf, true);
                whm_media_after_present();   /* SD reads, and the next live
                                                frame's decode, after the flip */
                continue;
            }
            if (p == P_FIRE) {
                /* (0.76.0) as the walker: drawn AHEAD of its line on the
                   fleet clock, flipped AT it - every panel the same line,
                   one fire across the strip (rc2: 10 ms ahead) */
                int64_t tf = ui_frame_wait_ex(1, FIRE_AHEAD_US);
                uint8_t fi, fn;
                uint16_t fs;
                whm_ui_wander_get(&fi, &fn, &fs);
                whm_fire_frame(tf, s_fw_tsf, fi, fn);
                ui_present_ex(tf, true);
                continue;
            }
            if (p == P_WANDER || p == P_WALKER) {
                /* 60fps master, drawn AHEAD of its line and flipped AT it
                   (FS-5) */
                int64_t tf = ui_frame_wait_ex(1, UI_AHEAD_US);
                if (p == P_WALKER) pat_walker(tf);
                else pat_wander(tf);
                ui_present_ex(tf, true);
                continue;
            }
            if (entering) {
                whm_display_clear();
                switch (p) {
                case P_CORNERS: pat_corners(); break;
                case P_RED:   whm_display_fill(255, 0, 0); break;
                case P_GREEN: whm_display_fill(0, 255, 0); break;
                case P_BLUE:  whm_display_fill(0, 0, 255); break;
                case P_WHITE:
                    ESP_LOGW(TAG, "solid WHITE held - watch supply current");
                    whm_display_fill(255, 255, 255);
                    break;
                case P_GRADIENT: pat_gradients(); break;
                case P_GRAY: pat_grayscale(); break;
                case P_CHECKER: pat_checker(); break;
                default: break;
                }
                ui_present(0);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        /* M_PAT_CYCLE: staged tour; stage 8 (sweep) runs live at 60fps */
        if (drawn_mode != M_PAT_CYCLE) {
            drawn_mode = M_PAT_CYCLE;
            drawn_pattern = P_CYCLE;
            cycle_stage = 0;
            cycle_stage_until = 0;
        }
        int64_t now = esp_timer_get_time();
        if (cycle_stage < 8) {
            if (now >= cycle_stage_until) {
                if (cycle_stage_until != 0) cycle_stage++;   /* 0 draws first */
                if (cycle_stage < 8) {
                    uint32_t dur_ms = 3500;
                    whm_display_clear();
                    switch (cycle_stage) {
                    case 0: ESP_LOGI(TAG, "cycle: tour start"); pat_corners(); break;
                    case 1: whm_display_fill(255, 0, 0); dur_ms = 1700; break;
                    case 2: whm_display_fill(0, 255, 0); dur_ms = 1700; break;
                    case 3: whm_display_fill(0, 0, 255); dur_ms = 1700; break;
                    case 4: ESP_LOGW(TAG, "cycle: WHITE 3s - watch supply current");
                            whm_display_fill(255, 255, 255); dur_ms = 3000; break;
                    case 5: pat_gradients(); break;
                    case 6: pat_grayscale(); break;
                    case 7: pat_checker(); break;
                    default: break;
                    }
                    whm_display_flip();
                    cycle_stage_until = now + (int64_t)dur_ms * 1000;
                } else {
                    cycle_stage_until = 0;      /* hand off to sweep init */
                }
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (cycle_stage_until == 0) {
            pat_sweep_step(true);
            cycle_stage_until = now + 10LL * 1000000LL;
        } else {
            pat_sweep_step(false);
        }
        ui_present(0);
        if (now >= cycle_stage_until) {
            cycle_stage = 0;
            cycle_stage_until = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(16));
    }
}

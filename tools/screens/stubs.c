/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE SCREEN SIMULATOR (0.74.2-rc10): the stand-ins for everything outside
 * main/ui.c that its screens call, answering from one panel's world
 * (sx.h). Each has the firmware's own prototype - the firmware's headers
 * are included, so a stand-in whose type drifted does not compile. The
 * glass is the HUB75 driver's (components/esp-hub75, GdmaDma::fill and
 * ::draw_pixels): a write that starts off the glass is dropped, one that
 * runs off it is cut at the edge, a blit reads its source in order over
 * the cut rectangle. Colours are kept as asked (the driver's gamma table
 * comes after): what ui.c drew, pixel for pixel. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_err.h"
#include "settings.h"
#include "display_hal.h"
#include "sensors_test.h"
#include "storage_test.h"
#include "wifi_tsf.h"
#include "timesync.h"
#include "sync.h"
#include "mp3_player.h"
#include "sx.h"

sx_world_t g_sx;
int g_gw = 64;
uint8_t g_fb[SX_GW_MAX * 64 * 3];
unsigned g_sx_unexpected;

void sx_unexpected(const char *sym)
{
    g_sx_unexpected++;
    fprintf(stderr, "SX: unexpected call: %s\n", sym);
}

/* ---- the panel's log: ui.c's and the console verb's printf (renamed by
   run_screens.sh) go to stderr, so the driver's replies on stdout stay
   clean - or, while a console line runs, into the capture ----------- */
static char s_cap[16384];
static size_t s_capn;
static bool s_capon;
void sx_capture(bool on) { s_capon = on; if (on) { s_capn = 0; s_cap[0] = 0; } }
const char *sx_captured(size_t *n) { *n = s_capn; return s_cap; }
static void cap_put(const char *b, size_t n)
{
    if (!s_capon) { fwrite(b, 1, n, stderr); return; }
    if (n > sizeof(s_cap) - 1 - s_capn) n = sizeof(s_cap) - 1 - s_capn;
    memcpy(s_cap + s_capn, b, n);
    s_capn += n;
    s_cap[s_capn] = 0;
}
/* (0.76.0-rc15) the whole text, whatever its length, as the panel's own
   printf gives it: 'mp3 help' is one printf, and with rc15's lines it is
   longer than the 2048 bytes this once cut it to */
int sx_printf(const char *fmt, ...)
{
    char b[2048];
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof(b)) cap_put(b, (size_t)n);
    else if (n > 0) {
        char *h = malloc((size_t)n + 1);
        if (h) { vsnprintf(h, (size_t)n + 1, fmt, ap2); cap_put(h, (size_t)n); free(h); }
        else cap_put(b, sizeof(b) - 1);
    }
    va_end(ap2);
    return n;
}
int sx_puts(const char *s) { cap_put(s, strlen(s)); cap_put("\n", 1); return 1; }
int sx_putchar(int c) { char ch = (char)c; cap_put(&ch, 1); return c; }

/* ---- clocks ------------------------------------------------------- */
int64_t esp_timer_get_time(void) { return g_sx.up; }
int64_t whm_wifi_tsf_now(void) { return g_sx.tsf; }
int sx_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    tv->tv_sec = (time_t)(g_sx.wall / 1000000);
    tv->tv_usec = (suseconds_t)(g_sx.wall % 1000000);
    return 0;
}
time_t sx_time(time_t *t)
{
    time_t s = (time_t)(g_sx.wall / 1000000);
    if (t) *t = s;
    return s;
}

/* ---- the glass ---------------------------------------------------- */
whm_direct_t whm_direct_now;            /* .ok stays 0: no direct write */
bool whm_display_direct(void) { return false; }
uint16_t whm_display_width(void) { return (uint16_t)g_gw; }
uint16_t whm_display_height(void) { return 64; }
void whm_display_flip(void) { }
void whm_display_clear(void) { memset(g_fb, 0, sizeof(g_fb)); }
void whm_display_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           uint8_t r, uint8_t g, uint8_t b)
{
    if (x >= g_gw || y >= 64) return;
    if (x + w > g_gw) w = (uint16_t)(g_gw - x);
    if (y + h > 64) h = (uint16_t)(64 - y);
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) {
            uint8_t *p = &g_fb[(j * g_gw + i) * 3];
            p[0] = r; p[1] = g; p[2] = b;
        }
}
void whm_display_fill(uint8_t r, uint8_t g, uint8_t b)
{
    whm_display_fill_rect(0, 0, (uint16_t)g_gw, 64, r, g, b);
}
void whm_display_set_pixel(uint16_t x, uint16_t y, uint8_t r, uint8_t g,
                           uint8_t b)
{
    whm_display_fill_rect(x, y, 1, 1, r, g, b);   /* the driver's 1x1 */
}
void whm_display_blit_rgb888(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                             const uint8_t *buf)
{
    if (!buf || x >= g_gw || y >= 64) return;
    if (x + w > g_gw) w = (uint16_t)(g_gw - x);
    if (y + h > 64) h = (uint16_t)(64 - y);
    if ((size_t)w * h * 3 > sizeof(g_sx.art)) return;   /* oracle glass:
                                                           no art */
    const uint8_t *s = buf;                 /* in order, as the driver reads */
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++, s += 3) {
            uint8_t *p = &g_fb[(j * g_gw + i) * 3];
            p[0] = s[0]; p[1] = s[1]; p[2] = s[2];
        }
}

/* ---- settings: a little NVS (key -> one typed value) --------------- */
#define SX_KEYS 64
static struct { char k[16]; int type; char s[96]; uint32_t v; } s_kv[SX_KEYS];
static int s_kvn;
void sx_settings_reset(void) { s_kvn = 0; memset(s_kv, 0, sizeof(s_kv)); }
static int kv_find(const char *k)
{
    for (int i = 0; i < s_kvn; i++)
        if (!strcmp(s_kv[i].k, k)) return i;
    return -1;
}
static int kv_slot(const char *k)
{
    int i = kv_find(k);
    if (i >= 0) return i;
    if (s_kvn >= SX_KEYS) return -1;
    strncpy(s_kv[s_kvn].k, k, sizeof(s_kv[0].k) - 1);
    return s_kvn++;
}
esp_err_t whm_settings_get_str(const char *key, char *out, size_t out_len)
{
    int i = kv_find(key);
    if (i < 0 || s_kv[i].type != 's') return ESP_ERR_NOT_FOUND;
    snprintf(out, out_len, "%s", s_kv[i].s);
    return ESP_OK;
}
esp_err_t whm_settings_set_str(const char *key, const char *val)
{
    int i = kv_slot(key);
    if (i < 0) return ESP_FAIL;
    s_kv[i].type = 's';
    snprintf(s_kv[i].s, sizeof(s_kv[i].s), "%s", val);
    return ESP_OK;
}
static esp_err_t kv_get(const char *key, int type, uint32_t *v)
{
    int i = kv_find(key);
    if (i < 0 || s_kv[i].type != type) return ESP_ERR_NOT_FOUND;
    *v = s_kv[i].v;
    return ESP_OK;
}
static esp_err_t kv_set(const char *key, int type, uint32_t v)
{
    int i = kv_slot(key);
    if (i < 0) return ESP_FAIL;
    s_kv[i].type = type;
    s_kv[i].v = v;
    return ESP_OK;
}
esp_err_t whm_settings_get_u8(const char *key, uint8_t *out)
{
    uint32_t v;
    esp_err_t e = kv_get(key, '8', &v);
    if (e == ESP_OK) *out = (uint8_t)v;
    return e;
}
esp_err_t whm_settings_set_u8(const char *key, uint8_t val)
{
    return kv_set(key, '8', val);
}
esp_err_t whm_settings_get_u32(const char *key, uint32_t *out)
{
    return kv_get(key, '4', out);
}
esp_err_t whm_settings_set_u32(const char *key, uint32_t val)
{
    return kv_set(key, '4', val);
}

/* ---- sensors, card, network, clocks' state ------------------------ */
void whm_sensors_status(bool *imu, bool *env, bool *rtc)
{
    if (imu) *imu = g_sx.imu;
    if (env) *env = g_sx.env;
    if (rtc) *rtc = g_sx.rtc;
}
bool whm_storage_mounted(void) { return g_sx.sd; }
bool whm_storage_maintenance(void) { return g_sx.sd_maint; }
bool whm_wifi_is_sta(void) { return g_sx.sta; }
bool whm_wifi_connected(void) { return g_sx.con; }
const char *whm_wifi_ssid(void) { return g_sx.ssid; }
esp_err_t whm_wifi_ip_str(char *out, size_t out_len)
{
    snprintf(out, out_len, "%s", g_sx.ip);
    return ESP_OK;
}
int whm_wifi_ap_stations(void) { return g_sx.ap_sta; }
whm_timesync_state_t whm_timesync_state(void)
{
    return (whm_timesync_state_t)g_sx.ts;
}
bool whm_sync_wall_from_flock(void) { return g_sx.flockwall; }
int64_t whm_sync_conductor_age_us(void) { return g_sx.cage; }
whm_sync_role_t whm_sync_role(void) { return (whm_sync_role_t)g_sx.role; }
void whm_sync_brief(int *role, int *fresh, int *stale,
                    uint32_t *anchor_age_ms)
{
    if (role) *role = g_sx.b_role;
    if (fresh) *fresh = g_sx.b_fresh;
    if (stale) *stale = g_sx.b_stale;
    if (anchor_age_ms) *anchor_age_ms = g_sx.b_aage;
}

/* ---- the player --------------------------------------------------- */
whm_mp3_state_t whm_mp3_state(int *idx)
{
    if (idx) *idx = g_sx.midx;
    return (whm_mp3_state_t)g_sx.mst;
}
int whm_mp3_count(void) { return g_sx.mcount; }
esp_err_t whm_mp3_track_info(int idx, char *title, size_t tl, char *artist,
                             size_t al)
{
    if (idx < 0 || idx >= g_sx.mcount) return ESP_ERR_INVALID_ARG;
    if (title) snprintf(title, tl, "%s", g_sx.title);
    if (artist) snprintf(artist, al, "%s", g_sx.artist);
    return ESP_OK;
}
void whm_mp3_progress(uint32_t *pos_s, uint32_t *dur_s)
{
    if (pos_s) *pos_s = g_sx.pos;
    if (dur_s) *dur_s = g_sx.dur;
}
const uint8_t *whm_mp3_art(void) { return g_sx.art_on ? g_sx.art : NULL; }
void whm_mp3_show(whm_mp3_show_t *o) { *o = g_sx.show; }
uint8_t whm_mp3_vol(void) { return 70; }
bool whm_mp3_dj_active(void) { return false; }
bool whm_mp3_b_listening(char *dj, size_t n, uint32_t *rate)
{
    (void)dj; (void)n; (void)rate;
    return false;
}

/* ---- the console's context ---------------------------------------- */
const char *whm_sync_node_name(void) { return g_sx.me; }
bool whm_sync_exec_ctx(char *origin, size_t n, bool *bcast)
{
    if (!g_sx.line_ctx) return false;
    if (origin) snprintf(origin, n, "%s", g_sx.line_org);
    if (bcast) *bcast = g_sx.line_bc;
    return true;
}

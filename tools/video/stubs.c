#define _GNU_SOURCE                  /* fopencookie (rc6) */
/* Per-panel stand-ins for everything the real media, sync, HTTP and UI
 * sources call outside themselves. Compiled once per panel (-DUNIT=k);
 * every definition is u<k>_<symbol>, matching that panel's renamed
 * references. Signatures are checked against the firmware's own headers
 * where the firmware declares them. Anything not stood in for here is a
 * generated "loud zero" that the driver reports if it is ever called. */
#include "freertos/semphr.h"
#include "driver/gptimer.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <time.h>
#include <unistd.h>
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_image_format.h"
#include "mbedtls/sha256.h"
#include "mdns.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ui.h"
#include "sync.h"
#include "settings.h"
#include "wifi_tsf.h"
#include "timesync.h"
#include "display_hal.h"
#include "gfx5x7.h"
#include "mp3_player.h"
#include "sensors_test.h"
#include "storage_test.h"
#include "whm_media.h"
#include "http_svc.h"
#include "hv.h"
#if HV_SND
#include "whm_live_audio.h"
#endif

#define CAT_(a, b, c) a##b##_##c
#define CAT(a, b, c) CAT_(a, b, c)
#define F(name) CAT(u, UNIT, name)
#define CHECK(name) _Static_assert(__builtin_types_compatible_p( \
        __typeof__(&F(name)), __typeof__(&name)), #name " signature")
/* this panel's copy of a firmware function, with the firmware's type */
#define DECL_AS(name) extern __typeof__(name) F(name)
DECL_AS(whm_ui_screen_set);
DECL_AS(whm_ui_pattern_set);
DECL_AS(whm_ui_pattern_off);
DECL_AS(whm_sync_fleet_send_to);

/* ---- clocks and tasks ---------------------------------------------- */
int64_t F(whm_wifi_tsf_now)(void)
{
    hv_may_block("the TSF read (the Wi-Fi API's mutex)");   /* (rc2) */
    return hv_tsf(UNIT);
}
CHECK(whm_wifi_tsf_now);
int64_t F(esp_timer_get_time)(void) { return hv_uptime(UNIT); }
int F(gettimeofday)(struct timeval *tv, void *tz)
{
    (void)tz;
    int64_t w = hv_wall_us(UNIT);
    tv->tv_sec = (time_t)(w / 1000000);
    tv->tv_usec = (suseconds_t)(w % 1000000);
    return 0;
}
int F(settimeofday)(const struct timeval *tv, const void *tz)
{
    (void)tv; (void)tz;
    return 0;                         /* the host clock is not ours */
}
time_t F(time)(time_t *t)
{
    time_t s = (time_t)(hv_wall_us(UNIT) / 1000000);
    if (t) *t = s;
    return s;
}
void F(esp_rom_delay_us)(uint32_t us) { hv_sleep(UNIT, (int64_t)us); }
/* main/whm_nap.c's blocking sub-tick wait: in the sim both are a sleep of
   the calling task - the difference (spin vs block) is CPU the sim does
   not model; tools/gates checks that sync.c never spins in the fan-out */
/* the UI task is between its frame wait and the flip (vx_ui.c) */
void F(hv_draw_mark)(int on) { hv_in_draw[UNIT] = on; }
void F(whm_nap_init)(void) { }
void F(whm_nap_us)(uint32_t us) { hv_sleep(UNIT, (int64_t)us); }
void F(vTaskDelay)(TickType_t t) { hv_sleep(UNIT, (int64_t)t * 10000); }
/* the token's lock (sync.c, 0.74.2-rc4): a unit's tasks run one at a time */
static int s_mx;
SemaphoreHandle_t F(xSemaphoreCreateMutex)(void) { return &s_mx; }
/* the display task's wake (ui.c ui_nap_until, 0.74.2-rc4 #7): a one-shot
   hardware alarm on a 1 MHz count - here this panel's uptime - whose
   interrupt (the firmware's own callback) gives a binary semaphore; a take
   that waits for it sleeps the task until the alarm */
static int s_bin, s_tmr, s_given;
static int64_t s_alarm = -1;           /* armed: the count it fires at */
static gptimer_alarm_cb_t s_on_alarm;
SemaphoreHandle_t F(xSemaphoreCreateBinary)(void) { return &s_bin; }
BaseType_t F(xSemaphoreGiveFromISR)(SemaphoreHandle_t s, BaseType_t *w)
{
    if (s == &s_bin) s_given = 1;
    if (w) *w = pdTRUE;
    return pdTRUE;
}
static void alarm_due(void)            /* the interrupt, if its count came */
{
    if (s_alarm < 0 || hv_uptime(UNIT) < s_alarm) return;
    gptimer_alarm_event_data_t e = { (uint64_t)hv_uptime(UNIT),
                                     (uint64_t)s_alarm };
    s_alarm = -1;                      /* the hardware disarms a one-shot */
    if (s_on_alarm) s_on_alarm((gptimer_handle_t)(void *)&s_tmr, &e, NULL);
}
BaseType_t F(xSemaphoreTake)(SemaphoreHandle_t m, TickType_t t)
{
    if (m != &s_bin) return pdTRUE;    /* the mutex: always free here */
    alarm_due();
    if (!s_given && t) {
        int64_t now = hv_uptime(UNIT), to = now + (int64_t)t * 10000;
        int64_t until = s_alarm >= 0 && s_alarm < to ? s_alarm : to;
        if (until > now) hv_sleep(UNIT, until - now);
        alarm_due();
    }
    if (!s_given) return pdFALSE;
    s_given = 0;
    return pdTRUE;
}
BaseType_t F(xSemaphoreGive)(SemaphoreHandle_t m) { (void)m; return pdTRUE; }
CHECK(xSemaphoreCreateMutex);
CHECK(xSemaphoreCreateBinary);
CHECK(xSemaphoreGiveFromISR);
CHECK(xSemaphoreTake);
CHECK(xSemaphoreGive);
esp_err_t F(gptimer_new_timer)(const gptimer_config_t *c, gptimer_handle_t *h)
{
    (void)c;
    *h = (gptimer_handle_t)(void *)&s_tmr;
    return ESP_OK;
}
esp_err_t F(gptimer_register_event_callbacks)(gptimer_handle_t t,
        const gptimer_event_callbacks_t *cb, void *u)
{
    (void)t; (void)u;
    s_on_alarm = cb->on_alarm;
    return ESP_OK;
}
esp_err_t F(gptimer_enable)(gptimer_handle_t t) { (void)t; return ESP_OK; }
esp_err_t F(gptimer_start)(gptimer_handle_t t) { (void)t; return ESP_OK; }
esp_err_t F(gptimer_get_raw_count)(gptimer_handle_t t, uint64_t *v)
{
    (void)t;
    *v = (uint64_t)hv_uptime(UNIT);
    return ESP_OK;
}
esp_err_t F(gptimer_set_alarm_action)(gptimer_handle_t t,
                                      const gptimer_alarm_config_t *a)
{
    (void)t;
    s_alarm = a ? (int64_t)a->alarm_count : -1;
    return ESP_OK;
}
CHECK(gptimer_new_timer);
CHECK(gptimer_register_event_callbacks);
CHECK(gptimer_enable);
CHECK(gptimer_start);
CHECK(gptimer_get_raw_count);
CHECK(gptimer_set_alarm_action);
void F(vTaskDelete)(TaskHandle_t t) { (void)t; for (;;) hv_sleep(UNIT, 1000000000LL); }
TaskHandle_t F(xTaskGetCurrentTaskHandle)(void) { return hv_cur_task(); }
BaseType_t F(xTaskNotifyGive)(TaskHandle_t t) { hv_notify(t); return pdPASS; }
uint32_t F(ulTaskNotifyTake)(BaseType_t clear, TickType_t wait)
{
    /* (rc7) the sender; (rc8) a finite wait is a timeout, in ticks */
    return hv_notify_take(clear != 0, wait == portMAX_DELAY ? -1
                          : (int64_t)wait * (1000000 / configTICK_RATE_HZ));
}
CHECK(xTaskNotifyGive);
CHECK(ulTaskNotifyTake);
BaseType_t F(xTaskCreate)(TaskFunction_t f, const char *n, uint32_t st,
                          void *a, UBaseType_t pr, TaskHandle_t *h)
{
    (void)st; (void)pr;
    void *t = hv_spawn(UNIT, n, f, a);
    if (h) *h = t;
    return pdPASS;
}
BaseType_t F(xTaskCreatePinnedToCore)(TaskFunction_t f, const char *n,
                                      uint32_t st, void *a, UBaseType_t pr,
                                      TaskHandle_t *h, BaseType_t core)
{
    (void)core;
    return F(xTaskCreate)(f, n, st, a, pr, h);
}
BaseType_t F(xTaskCreateWithCaps)(TaskFunction_t f, const char *n,
                                  uint32_t st, void *a, UBaseType_t pr,
                                  TaskHandle_t *h, uint32_t caps)
{
    (void)caps;
    return F(xTaskCreate)(f, n, st, a, pr, h);
}
BaseType_t F(xTaskCreatePinnedToCoreWithCaps)(TaskFunction_t f, const char *n,
                                              uint32_t st, void *a, UBaseType_t pr,
                                              TaskHandle_t *h, BaseType_t core,
                                              uint32_t caps)
{
    (void)core; (void)caps;
    return F(xTaskCreate)(f, n, st, a, pr, h);
}
void F(vTaskDeleteWithCaps)(TaskHandle_t t) { F(vTaskDelete)(t); }
void F(hv_crit_enter)(portMUX_TYPE *m) { (void)m; hv_crit(UNIT, 1); }
void F(hv_crit_exit)(portMUX_TYPE *m) { (void)m; hv_crit(UNIT, -1); }
uint32_t F(esp_random)(void) { return hv_rand(UNIT); }
void F(esp_fill_random)(void *b, size_t n)
{
    uint8_t *p = b;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)hv_rand(UNIT);
}

/* ---- console output ------------------------------------------------- */
/* the panel's stdout (rc6): a stream into its log - the firmware may swap
   it, as a task's stdout on the panel (THE RESULT LINE tees a fleet line's
   output); printf, puts and putchar write through whatever it is now */
static ssize_t out_w(void *ck, const char *b, size_t n)
{
    (void)ck;
    char t[512];
    for (size_t o = 0; o < n; ) {
        size_t k = n - o < sizeof(t) - 1 ? n - o : sizeof(t) - 1;
        memcpy(t, b + o, k);
        t[k] = 0;
        hv_log(UNIT, t);
        o += k;
    }
    return (ssize_t)n;
}
FILE *F(stdout);
static FILE *out_stream(void)
{
    static FILE *mine;
    if (!mine) {
        mine = fopencookie(NULL, "w", (cookie_io_functions_t){ .write = out_w });
        setvbuf(mine, NULL, _IONBF, 0);
    }
    if (!F(stdout)) F(stdout) = mine;
    return F(stdout);
}
/* (rc12) whm_ltsf (sync.c) holds the panel's stdout itself - flockfile -
   and may come before any printf has made the stream: made at the start */
__attribute__((constructor)) static void out_init(void) { (void)out_stream(); }
int F(printf)(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(out_stream(), fmt, ap);
    va_end(ap);
    return n;
}
int F(puts)(const char *s) { FILE *o = out_stream(); fputs(s, o); fputc('\n', o); return 1; }
int F(putchar)(int c) { fputc(c, out_stream()); return c; }

/* ---- heap ------------------------------------------------------------ */
void *F(heap_caps_malloc)(size_t n, uint32_t c) { (void)c; return malloc(n); }
void *F(heap_caps_calloc)(size_t a, size_t b, uint32_t c) { (void)c; return calloc(a, b); }
void F(heap_caps_free)(void *p) { free(p); }     /* (rc9) the keys task's job */
size_t F(heap_caps_get_free_size)(uint32_t c) { (void)c; return 4u << 20; }
/* (0.76.0-rc9) the panel's line in 'media status' */
size_t F(heap_caps_get_minimum_free_size)(uint32_t c) { (void)c; return 3u << 20; }
size_t F(heap_caps_get_largest_free_block)(uint32_t c) { (void)c; return 1u << 20; }
int F(heap_caps_register_failed_alloc_callback)(void (*cb)(size_t, uint32_t, const char *))
{
    (void)cb;
    return 0;                             /* ESP_OK */
}

/* ---- the panel: HUB75 double buffer (draws hit the back; flip swaps
        indices and copies nothing, as esp-hub75's GdmaDma does) -------- */
static void px(int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    if (x < 0 || y < 0 || x >= 64 || y >= 64) return;
    uint8_t *p = hv_back(UNIT) + (y * 64 + x) * 3;
    p[0] = r; p[1] = g; p[2] = b;
}
void F(whm_display_set_pixel)(uint16_t x, uint16_t y, uint8_t r, uint8_t g,
                              uint8_t b) { px(x, y, r, g, b); }
CHECK(whm_display_set_pixel);
void F(whm_display_clear)(void) { memset(hv_back(UNIT), 0, 64 * 64 * 3); }
CHECK(whm_display_clear);
void F(whm_display_fill)(uint8_t r, uint8_t g, uint8_t b)
{
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) px(x, y, r, g, b);
}
CHECK(whm_display_fill);
void F(whm_display_fill_rect)(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              uint8_t r, uint8_t g, uint8_t b)
{
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) px(i, j, r, g, b);
}
CHECK(whm_display_fill_rect);
void F(whm_display_blit_rgb888)(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                const uint8_t *buf)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            const uint8_t *s = buf + ((size_t)j * w + i) * 3;
            px(x + i, y + j, s[0], s[1], s[2]);
        }
}
CHECK(whm_display_blit_rgb888);
#if HV_LVL
/* (rc3) no driver here: the dither takes the table it assumes (tools/video
   color_test checks that table against the driver's own) */
bool F(whm_display_levels)(uint8_t out[256]) { (void)out; return false; }
CHECK(whm_display_levels);
#endif
#if HV_DXA
/* the walker's direct write (0.74.2-rc5): not here - the walker draws
   through set_pixel in this harness (tools/walker covers the direct path) */
whm_direct_t F(whm_direct_now);
CHECK(whm_direct_now);
bool F(whm_display_direct)(void) { F(whm_direct_now).ok = 0; return false; }
CHECK(whm_display_direct);
void F(whm_display_flip)(void) { F(whm_direct_now).ok = 0; hv_flip(UNIT); }
#else
void F(whm_display_flip)(void) { hv_flip(UNIT); }
#endif
CHECK(whm_display_flip);
uint16_t F(whm_display_width)(void) { return 64; }
CHECK(whm_display_width);
uint16_t F(whm_display_height)(void) { return 64; }
CHECK(whm_display_height);
void F(gfx_set_clip)(uint16_t a, uint16_t b) { (void)a; (void)b; }
void F(gfx_clear_clip)(void) { }
void F(gfx_text)(int16_t x, uint16_t y, const char *s, uint8_t sc, uint8_t r,
                 uint8_t g, uint8_t b)
{ (void)x; (void)y; (void)s; (void)sc; (void)r; (void)g; (void)b; }
void F(gfx_text_center)(int16_t x, uint16_t y, const char *s, uint8_t sc,
                        uint8_t r, uint8_t g, uint8_t b)
{ (void)x; (void)y; (void)s; (void)sc; (void)r; (void)g; (void)b; }
uint16_t F(gfx_text_width)(const char *s, uint8_t sc)
{ return (uint16_t)(strlen(s) * 6u * sc); }
esp_err_t F(gpio_config)(const void *c) { (void)c; return ESP_OK; }
int F(gpio_get_level)(int n) { (void)n; return 1; }       /* released */

/* ---- settings: an in-memory NVS per panel --------------------------- */
/* (rc9) A KEY IS 15 CHARACTERS, AS ON A PANEL: the broker every task but
   itself goes through cuts a longer key to 15 (settings.c, its key[16]) -
   rc8's pin keys for names of 12-15 characters were cut that way and two
   names could share one (B-8); the harness now cuts them too */
#define KV_N 160
static struct { char k[40]; char s[160]; uint32_t u; int t; } s_kv[KV_N];
static int kv_find(const char *k0, bool make)
{
    char k[16];
    strlcpy(k, k0, sizeof(k));
    for (int i = 0; i < KV_N; i++) if (s_kv[i].t && !strcmp(s_kv[i].k, k)) return i;
    if (!make) return -1;
    for (int i = 0; i < KV_N; i++)
        if (!s_kv[i].t) { strlcpy(s_kv[i].k, k, sizeof(s_kv[i].k)); return i; }
    return -1;
}
/* (rc9) how many keys this panel's NVS holds that start with a prefix (an
   IDENT flood wrote rc8's pins; rc9 keeps pending ones in RAM) */
int F(hv_kv_count)(const char *pre)
{
    int n = 0;
    for (int i = 0; i < KV_N; i++)
        n += s_kv[i].t && !strncmp(s_kv[i].k, pre, strlen(pre));
    return n;
}
esp_err_t F(whm_settings_get_str)(const char *k, char *o, size_t n)
{
    int i = kv_find(k, false);
    if (i < 0 || s_kv[i].t != 1) { if (n) o[0] = 0; return ESP_ERR_NOT_FOUND; }
    strlcpy(o, s_kv[i].s, n);
    return ESP_OK;
}
CHECK(whm_settings_get_str);
esp_err_t F(whm_settings_set_str)(const char *k, const char *v)
{
    int i = kv_find(k, true);
    if (i < 0) return ESP_ERR_NO_MEM;
    s_kv[i].t = 1;
    strlcpy(s_kv[i].s, v, sizeof(s_kv[i].s));
    return ESP_OK;
}
CHECK(whm_settings_set_str);
esp_err_t F(whm_settings_get_u8)(const char *k, uint8_t *o)
{
    int i = kv_find(k, false);
    if (i < 0 || s_kv[i].t != 2) return ESP_ERR_NOT_FOUND;
    *o = (uint8_t)s_kv[i].u;
    return ESP_OK;
}
CHECK(whm_settings_get_u8);
esp_err_t F(whm_settings_set_u8)(const char *k, uint8_t v)
{
    int i = kv_find(k, true);
    if (i < 0) return ESP_ERR_NO_MEM;
    s_kv[i].t = 2; s_kv[i].u = v;
    return ESP_OK;
}
CHECK(whm_settings_set_u8);
esp_err_t F(whm_settings_get_u32)(const char *k, uint32_t *o)
{
    int i = kv_find(k, false);
    if (i < 0 || s_kv[i].t != 3) return ESP_ERR_NOT_FOUND;
    *o = s_kv[i].u;
    return ESP_OK;
}
CHECK(whm_settings_get_u32);
esp_err_t F(whm_settings_set_u32)(const char *k, uint32_t v)
{
    int i = kv_find(k, true);
    if (i < 0) return ESP_ERR_NO_MEM;
    s_kv[i].t = 3; s_kv[i].u = v;
    return ESP_OK;
}
CHECK(whm_settings_set_u32);
esp_err_t F(whm_settings_erase)(const char *k)
{
    int i = kv_find(k, false);
    if (i >= 0) s_kv[i].t = 0;
    return ESP_OK;
}
CHECK(whm_settings_erase);
esp_err_t F(nvs_open)(const char *ns, nvs_open_mode_t m, nvs_handle_t *h)
{
    (void)m;
    *h = !strcmp(ns, "sec") ? 1 : 2;
    return ESP_OK;
}
esp_err_t F(nvs_get_u8)(nvs_handle_t h, const char *k, uint8_t *o)
{
    char kk[48];
    snprintf(kk, sizeof(kk), "nvs%u.%s", (unsigned)h, k);
    return F(whm_settings_get_u8)(kk, o);
}
esp_err_t F(nvs_set_u8)(nvs_handle_t h, const char *k, uint8_t v)
{
    char kk[48];
    snprintf(kk, sizeof(kk), "nvs%u.%s", (unsigned)h, k);
    return F(whm_settings_set_u8)(kk, v);
}
/* blobs (0.74.2: the write token of a panel without a fleet key) */
static struct { char k[40]; uint8_t v[64]; size_t n; bool on; } s_blob[8];
esp_err_t F(nvs_get_blob)(nvs_handle_t h, const char *k, void *o, size_t *len)
{
    for (int i = 0; i < 8; i++)
        if (s_blob[i].on && s_blob[i].n && !strcmp(s_blob[i].k, k) && h == 1) {
            if (o && *len < s_blob[i].n) return ESP_ERR_NVS_INVALID_LENGTH;
            if (o) memcpy(o, s_blob[i].v, s_blob[i].n);
            *len = s_blob[i].n;
            return ESP_OK;
        }
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t F(nvs_set_blob)(nvs_handle_t h, const char *k, const void *v, size_t len)
{
    if (h != 1 || len > 64) return ESP_FAIL;
    int f = -1;
    for (int i = 0; i < 8; i++)
        if (s_blob[i].on && !strcmp(s_blob[i].k, k)) { f = i; break; }
    for (int i = 0; f < 0 && i < 8; i++) if (!s_blob[i].on) f = i;
    if (f < 0) return ESP_ERR_NO_MEM;
    strlcpy(s_blob[f].k, k, sizeof(s_blob[f].k));
    memcpy(s_blob[f].v, v, len);
    s_blob[f].n = len;
    s_blob[f].on = true;
    return ESP_OK;
}
esp_err_t F(nvs_erase_key)(nvs_handle_t h, const char *k)
{
    (void)h;
    for (int i = 0; i < 8; i++)
        if (s_blob[i].on && !strcmp(s_blob[i].k, k)) s_blob[i].on = false;
    return ESP_OK;
}
esp_err_t F(nvs_commit)(nvs_handle_t h) { (void)h; return ESP_OK; }
void F(nvs_close)(nvs_handle_t h) { (void)h; }

/* ---- the card: /sdcard is a per-panel directory --------------------- */
static const char *sdp(const char *p, char *out, size_t n)
{
    if (!strncmp(p, "/sdcard", 7)) {
        snprintf(out, n, "%s%s", hv_sd_root(UNIT), p + 7);
        return out;
    }
    return p;
}
FILE *F(fopen)(const char *p, const char *m)
{
    char b[600];
    hv_file_hook(UNIT, "fopen");
    return fopen(sdp(p, b, sizeof(b)), m);
}
int F(fseek)(FILE *f, long o, int w) { hv_file_hook(UNIT, "fseek"); return fseek(f, o, w); }
size_t F(fread)(void *b, size_t s, size_t n, FILE *f)
{
    hv_file_hook(UNIT, "fread");
    return fread(b, s, n, f);
}
int F(stat)(const char *p, struct stat *st)
{
    char b[600];
    return stat(sdp(p, b, sizeof(b)), st);
}
int F(mkdir)(const char *p, mode_t m) { char b[600]; return mkdir(sdp(p, b, sizeof(b)), m); }
DIR *F(opendir)(const char *p) { char b[600]; return opendir(sdp(p, b, sizeof(b))); }
int F(rename)(const char *a, const char *c)
{
    char b1[600], b2[600];
    return rename(sdp(a, b1, sizeof(b1)), sdp(c, b2, sizeof(b2)));
}
int F(unlink)(const char *p) { char b[600]; return unlink(sdp(p, b, sizeof(b))); }
bool F(whm_storage_mounted)(void) { return true; }
CHECK(whm_storage_mounted);
esp_err_t F(whm_storage_stats)(uint32_t *total_mb, uint32_t *free_mb)
{
    *total_mb = 1024;
    *free_mb = (uint32_t)hv_card_free_mb[UNIT];
    return ESP_OK;
}
CHECK(whm_storage_stats);

/* ---- Wi-Fi ----------------------------------------------------------- */
esp_err_t F(whm_wifi_ip4)(uint32_t *ip, uint32_t *mask)
{
    if (!hv_net_up(UNIT)) return ESP_FAIL;   /* (rc7) no address yet */
    *ip = hv_ip(UNIT);
    *mask = htonl(0xFFFFFF00u);
    if (hv_mask_host)                 /* scenario knob: nobody on-subnet */ *mask = 0xFFFFFFFFu;
    return ESP_OK;
}
#if !HV_OLD
CHECK(whm_wifi_ip4);
#endif
esp_err_t F(whm_wifi_ip_str)(char *o, size_t n)
{
    uint32_t ip = hv_ip(UNIT);
    snprintf(o, n, "%u.%u.%u.%u", ip & 255, (ip >> 8) & 255, (ip >> 16) & 255, ip >> 24);
    return ESP_OK;
}
bool F(whm_wifi_connected)(void) { return hv_net_up(UNIT); }   /* (rc7) */
bool F(whm_wifi_is_sta)(void) { return true; }
const char *F(whm_wifi_ssid)(void) { return "Manor"; }
int F(whm_wifi_rssi)(void) { return -50; }
int F(whm_wifi_ap_stations)(void) { return -1; }
esp_err_t F(whm_wifi_softap)(const char *s, const char *p) { (void)s; (void)p; return ESP_OK; }
esp_err_t F(whm_wifi_join)(const char *s, const char *p) { (void)s; (void)p; return ESP_OK; }
bool F(whm_wifi_drift)(double *ppm) { if (ppm) *ppm = 0; return false; }
const char *F(whm_wifi_ap_default_psk)(void) { return "x"; }
whm_timesync_state_t F(whm_timesync_state)(void) { return WHM_TS_WAITING; }
esp_err_t F(whm_timesync_rtc_write_now)(void) { return ESP_OK; }
const char *F(whm_timesync_tz_label)(void) { return "UTC"; }
esp_err_t F(whm_sensors_read_th)(float *t, float *rh) { (void)t; (void)rh; return ESP_FAIL; }
esp_err_t F(mdns_init)(void) { return ESP_OK; }
esp_err_t F(mdns_hostname_set)(const char *h) { (void)h; return ESP_OK; }
esp_err_t F(mdns_instance_name_set)(const char *h) { (void)h; return ESP_OK; }
esp_err_t F(mdns_service_add)(const char *a, const char *b, const char *c,
                              uint16_t p, mdns_txt_item_t *t, size_t n)
{ (void)a; (void)b; (void)c; (void)p; (void)t; (void)n; return ESP_OK; }
esp_err_t F(mdns_service_txt_item_set)(const char *a, const char *b,
                                       const char *c, const char *d)
{ (void)a; (void)b; (void)c; (void)d; return ESP_OK; }
esp_err_t F(mdns_query_ptr)(const char *a, const char *b, uint32_t t, size_t m,
                            mdns_result_t **r)
{ (void)a; (void)b; (void)t; (void)m; *r = NULL; return ESP_FAIL; }
void F(mdns_query_results_free)(mdns_result_t *r) { (void)r; }

/* ---- sockets: the simulated network --------------------------------- */
int F(socket)(int d, int t, int p) { (void)d; (void)t; (void)p; return 3 + UNIT; }
int F(bind)(int s, const struct sockaddr *a, socklen_t l) { (void)s; (void)a; (void)l; return 0; }
int F(setsockopt)(int s, int l, int o, const void *v, socklen_t n)
{
    (void)n;                        /* (rc4) the reply stall's cure: sim.c */
    if (l == IPPROTO_TCP && o == TCP_NODELAY && v && *(const int *)v)
        hv_nodelay(UNIT, s);
    return 0;
}
/* a refused request's closing linger (http_svc.c, 0.74.2-rc4): the
   simulated client has gone once its answer is out - the linger ends */
int F(shutdown)(int s, int how) { (void)s; (void)how; return 0; }
ssize_t F(recv)(int s, void *b, size_t n, int fl)
{ (void)s; (void)b; (void)n; (void)fl; return 0; }
ssize_t F(sendto)(int s, const void *b, size_t n, int fl,
                  const struct sockaddr *a, socklen_t al)
{
    (void)s; (void)fl; (void)al;
    const struct sockaddr_in *d = (const struct sockaddr_in *)a;
    return hv_sendto(UNIT, b, n, d->sin_addr.s_addr, ntohs(d->sin_port));
}
ssize_t F(recvfrom)(int s, void *b, size_t n, int fl, struct sockaddr *a,
                    socklen_t *al)
{
    (void)s; (void)fl;
    uint32_t ip = 0;
    int r = hv_recvfrom(UNIT, b, n, &ip);
    if (a && al && *al >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in *f = (struct sockaddr_in *)a;
        memset(f, 0, sizeof(*f));
        f->sin_family = AF_INET;
        f->sin_port = htons(7777);
        f->sin_addr.s_addr = ip;
        *al = sizeof(*f);
    }
    return r;
}
int F(getpeername)(int fd, struct sockaddr *a, socklen_t *al)
{
    /* (rc7) as lwIP answers for esp_http_server's socket, which listens on
       [::] (IPv6 on): an IPv4 client is ::ffff:a.b.c.d. Until rc7 this said
       AF_INET, and the source's "fw: served ... to ?" passed here */
    struct sockaddr_in6 *f = (struct sockaddr_in6 *)a;
    if (*al < (socklen_t)sizeof(*f)) return -1;
    memset(f, 0, sizeof(*f));
    f->sin6_family = AF_INET6;
    f->sin6_addr.s6_addr[10] = 0xff;
    f->sin6_addr.s6_addr[11] = 0xff;
    uint32_t ip = (uint32_t)fd;             /* the fd IS the client ip here */
    memcpy(&f->sin6_addr.s6_addr[12], &ip, 4);
    *al = sizeof(*f);
    return 0;
}

/* ---- HTTP server: the URI table whm_http_start registers ----------- */
static httpd_uri_t s_uris[16];
static int s_nuri;
static httpd_uri_match_func_t s_match;
bool F(httpd_uri_match_wildcard)(const char *tpl, const char *uri, size_t len)
{
    size_t tl = strlen(tpl);
    if (tl && tpl[tl - 1] == '*') return len >= tl - 1 && !strncmp(tpl, uri, tl - 1);
    return strlen(tpl) == len && !strncmp(tpl, uri, len);
}
esp_err_t F(httpd_start)(httpd_handle_t *h, const httpd_config_t *c)
{
    s_match = c->uri_match_fn;
    *h = (httpd_handle_t)(intptr_t)(UNIT + 1);
    return ESP_OK;
}
esp_err_t F(httpd_register_uri_handler)(httpd_handle_t h, const httpd_uri_t *u)
{
    (void)h;
    if (s_nuri < 16) s_uris[s_nuri++] = *u;
    return ESP_OK;
}
static hv_req_t *R(httpd_req_t *r) { return (hv_req_t *)r->aux; }
esp_err_t F(httpd_resp_set_type)(httpd_req_t *r, const char *t)
{ strlcpy(R(r)->ctype, t, sizeof(R(r)->ctype)); return ESP_OK; }
esp_err_t F(httpd_resp_set_status)(httpd_req_t *r, const char *s)
{
    strlcpy(R(r)->status_line, s, sizeof(R(r)->status_line));
    R(r)->status = atoi(s);
    return ESP_OK;
}
esp_err_t F(httpd_resp_set_hdr)(httpd_req_t *r, const char *f, const char *v)
{
    /* rc6: the firmware source's answer headers, kept for the check */
    if (!strcasecmp(f, "X-WHM-FW-Len")) strlcpy(R(r)->x_len, v, sizeof(R(r)->x_len));
    else if (!strcasecmp(f, "Retry-After")) strlcpy(R(r)->x_retry, v, sizeof(R(r)->x_retry));
    return ESP_OK;
}
esp_err_t F(httpd_resp_send)(httpd_req_t *r, const char *b, ssize_t n)
{
    if (!R(r)->status) R(r)->status = 200;
    hv_resp_append(R(r), b, n < 0 ? strlen(b) : (size_t)n);
    return ESP_OK;
}
esp_err_t F(httpd_resp_sendstr)(httpd_req_t *r, const char *s)
{ return F(httpd_resp_send)(r, s, -1); }
esp_err_t F(httpd_resp_send_chunk)(httpd_req_t *r, const char *b, ssize_t n)
{
    if (!R(r)->status) R(r)->status = 200;
    if (b && n && hv_send_us) hv_sleep(UNIT, hv_send_us);   /* rc6: the link */
    if (b && n) hv_resp_append(R(r), b, n < 0 ? strlen(b) : (size_t)n);
    return ESP_OK;
}
/* rc6: esp_http_server's async request - a copy another task answers; the
   request is done when that task completes it */
esp_err_t F(httpd_req_async_handler_begin)(httpd_req_t *r, httpd_req_t **out)
{
    httpd_req_t *c = malloc(sizeof(*c));
    if (!c) return ESP_ERR_NO_MEM;
    *c = *r;
    R(c)->async = true;
    *out = c;
    return ESP_OK;
}
CHECK(httpd_req_async_handler_begin);
esp_err_t F(httpd_req_async_handler_complete)(httpd_req_t *r)
{
    hv_req_t *q = R(r);
    free(r);
    hv_httpd_done(q);
    return ESP_OK;
}
CHECK(httpd_req_async_handler_complete);
esp_err_t F(httpd_resp_send_err)(httpd_req_t *r, httpd_err_code_t e, const char *m)
{
    static const int k[] = { 500, 400, 404, 408 };
    R(r)->status = k[e];
    hv_resp_append(R(r), m, strlen(m));
    return ESP_OK;
}
esp_err_t F(httpd_resp_send_500)(httpd_req_t *r)
{ return F(httpd_resp_send_err)(r, HTTPD_500_INTERNAL_SERVER_ERROR, "500"); }
int F(httpd_req_recv)(httpd_req_t *r, char *buf, size_t n)
{
    hv_req_t *q = R(r);
    size_t left = q->body_len - q->body_off;
    if (!left) return 0;
    if (n > left) n = left;
    if (q->chunk && n > q->chunk) n = q->chunk;
    if (hv_recv_us || hv_recv_air_us) hv_recv_chunk(UNIT);   /* (0.76.0-rc7) */
    memcpy(buf, q->body + q->body_off, n);
    q->body_off += n;
    return (int)n;
}
esp_err_t F(httpd_req_get_url_query_str)(httpd_req_t *r, char *buf, size_t n)
{
    const char *q = strchr(r->uri, '?');
    if (!q) return ESP_ERR_NOT_FOUND;
    if (strlcpy(buf, q + 1, n) >= n) return ESP_ERR_INVALID_SIZE;
    return ESP_OK;
}
esp_err_t F(httpd_query_key_value)(const char *q, const char *k, char *v, size_t n)
{
    size_t kl = strlen(k);
    for (const char *p = q; p && *p; ) {
        const char *e = strchr(p, '&');
        size_t sl = e ? (size_t)(e - p) : strlen(p);
        if (sl > kl && !strncmp(p, k, kl) && p[kl] == '=') {
            size_t vl = sl - kl - 1;
            if (vl >= n) return ESP_ERR_INVALID_SIZE;
            memcpy(v, p + kl + 1, vl);
            v[vl] = 0;
            return ESP_OK;
        }
        p = e ? e + 1 : NULL;
    }
    return ESP_ERR_NOT_FOUND;
}
esp_err_t F(httpd_req_get_hdr_value_str)(httpd_req_t *r, const char *f, char *v, size_t n)
{
    const char *x = !strcasecmp(f, "Range") ? R(r)->range
                  : !strcasecmp(f, "Authorization") ? R(r)->auth
                  : !strcasecmp(f, "X-WHM-FW-Want") ? R(r)->want : "";
    if (!x[0]) return ESP_ERR_NOT_FOUND;
    if (strlen(x) >= n) return ESP_ERR_HTTPD_RESULT_TRUNC;
    strlcpy(v, x, n);
    return ESP_OK;
}
int F(httpd_req_to_sockfd)(httpd_req_t *r) { return (int)R(r)->client_ip; }
#if HV_SND
/* (rc4) MODE L is mp3_player.c's (not built here): what a panel is handed
   to play, and the lane gate's verdict on it there - the real one */
DECL_AS(whm_media_live_audio_gate);
void F(whm_la_rx)(const char *from, uint32_t sid, int64_t idx, int64_t due, uint16_t skip,
                  const uint8_t *b, int len, int npk)
{
    hv_la_note(UNIT, from, sid, idx, due, skip, b, len, npk, F(whm_media_live_audio_gate)(from));
}
CHECK(whm_la_rx);
void F(whm_la_stats)(whm_la_stats_t *o) { memset(o, 0, sizeof(*o)); o->state = 2; }
CHECK(whm_la_stats);
void F(whm_la_status_print)(void) { printf("sound: (the harness plays none: tools/modea/run_live_harness.sh)\n"); }
CHECK(whm_la_status_print);
#endif

void F(hv_dispatch)(hv_req_t *q)
{
    httpd_req_t r;
    memset(&r, 0, sizeof(r));
    r.method = q->method;
    strlcpy(r.uri, q->uri, sizeof(r.uri));
    r.content_len = q->body_len;
    r.aux = q;
    const char *qm = strchr(q->uri, '?');
    size_t pl = qm ? (size_t)(qm - q->uri) : strlen(q->uri);
    for (int i = 0; i < s_nuri; i++) {
        if ((int)s_uris[i].method != q->method &&
            s_uris[i].method != HTTP_ANY) continue;      /* (rc12) /stream/volume */
        bool m = s_match ? s_match(s_uris[i].uri, q->uri, pl)
                         : strlen(s_uris[i].uri) == pl &&
                           !strncmp(s_uris[i].uri, q->uri, pl);
        if (!m) continue;
        esp_err_t e = s_uris[i].handler(&r);
        if (q->async) return;          /* rc6: its task answers */
        if (!q->status) q->status = e == ESP_OK ? 200 : -1;
        /* ESP_FAIL closes the socket; with body bytes still unread lwIP
           RESETS it, and the reset destroys any reply already written
           (0.74.1 review #1: the old model counted that reply as heard) */
        if (e != ESP_OK && q->body_off < q->body_len)
            q->status = -1;
        return;
    }
    q->status = 405;
    hv_resp_append(q, "no handler", 10);
}

/* ---- HTTP client: whm_media_sync's pulls ---------------------------- */
struct hv_hc { char url[256]; char range[48]; hv_req_t rq; size_t off; };
esp_http_client_handle_t F(esp_http_client_init)(const esp_http_client_config_t *c)
{
    struct hv_hc *h = calloc(1, sizeof(*h));
    strlcpy(h->url, c->url, sizeof(h->url));
    return h;
}
esp_err_t F(esp_http_client_set_header)(esp_http_client_handle_t h, const char *k, const char *v)
{
    if (!strcasecmp(k, "Range")) strlcpy(h->range, v, sizeof(h->range));
    return ESP_OK;
}
esp_err_t F(esp_http_client_open)(esp_http_client_handle_t h, int wl)
{
    (void)wl;
    return hv_http_fetch(UNIT, h->url, h->range, &h->rq) > 0 ? ESP_OK : ESP_FAIL;
}
int64_t F(esp_http_client_fetch_headers)(esp_http_client_handle_t h)
{ return (int64_t)h->rq.resp_len; }
int F(esp_http_client_get_status_code)(esp_http_client_handle_t h) { return h->rq.status; }
int F(esp_http_client_read)(esp_http_client_handle_t h, char *b, int n)
{
    size_t left = h->rq.resp_len - h->off;
    if ((size_t)n > left) n = (int)left;
    memcpy(b, h->rq.resp + h->off, (size_t)n);
    h->off += (size_t)n;
    return n;
}
esp_err_t F(esp_http_client_cleanup)(esp_http_client_handle_t h)
{
    free(h->rq.resp);
    free(h);
    return ESP_OK;
}
/* rc6: the running slot - none unless a scenario set hv_fw (then the bytes
   are hv_fw.b, as a mapping or as reads: an older tree's /fw reads) */
static esp_partition_t s_run_part;
const esp_partition_t *F(esp_ota_get_running_partition)(void)
{
    if (!hv_fw.size) return NULL;
    s_run_part.address = 0x20000;
    s_run_part.size = hv_fw.size;
    return &s_run_part;
}
esp_err_t F(esp_partition_read)(const esp_partition_t *p, size_t o, void *d, size_t n)
{
    (void)p;
    if (!hv_fw.size || o > hv_fw.size || n > hv_fw.size - o) return ESP_FAIL;
    memcpy(d, hv_fw.b + o, n);
    return ESP_OK;
}
esp_err_t F(esp_image_get_metadata)(const esp_partition_pos_t *pos,
                                    esp_image_metadata_t *md)
{
    if (!hv_fw.size || !pos || pos->size != hv_fw.size) return ESP_FAIL;
    memset(md, 0, sizeof(*md));
    md->start_addr = pos->offset;
    md->image_len = hv_fw.image_len;
    return ESP_OK;
}
esp_err_t F(esp_partition_mmap)(const esp_partition_t *p, size_t off, size_t size,
                                esp_partition_mmap_memory_t m, const void **out,
                                esp_partition_mmap_handle_t *h)
{
    (void)p; (void)m;
    if (!hv_fw.size || hv_fw.no_map || off > hv_fw.size || size > hv_fw.size - off)
        return ESP_FAIL;
    *out = hv_fw.b + off;
    *h = 1;
    return ESP_OK;
}

/* not crypto: equal bytes -> equal digest is all the manifest needs here */
void F(mbedtls_sha256_init)(mbedtls_sha256_context *c) { memset(c, 0, sizeof(*c)); }
int F(mbedtls_sha256_starts)(mbedtls_sha256_context *c, int x)
{
    (void)x;
    for (int i = 0; i < 4; i++) c->h[i] = 1469598103934665603ULL + (uint64_t)i;
    return 0;
}
int F(mbedtls_sha256_update)(mbedtls_sha256_context *c, const unsigned char *in, size_t n)
{
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) c->h[k] = (c->h[k] ^ in[i]) * (1099511628211ULL + 2u * k);
    return 0;
}
int F(mbedtls_sha256_finish)(mbedtls_sha256_context *c, unsigned char o[32])
{
    memcpy(o, c->h, 32);
    return 0;
}
void F(mbedtls_sha256_free)(mbedtls_sha256_context *c) { (void)c; }

/* ---- the rest of the panel: quiet, defined answers ------------------ */
void F(whm_mp3_on_play_pkt)(const char *f, uint8_t fl, int64_t a, int64_t b,
                            const char *n, const char *s)
{ (void)f; (void)fl; (void)a; (void)b; (void)n; (void)s; }
CHECK(whm_mp3_on_play_pkt);
void F(whm_mp3_a_on_beacon)(const char *f, int64_t e, int64_t t, int32_t p)
{ (void)f; (void)e; (void)t; (void)p; }
CHECK(whm_mp3_a_on_beacon);
/* (rc9) a DJ announce reached the player: counted (an unsealed one from a
   forger made every rc8 panel tune in) */
static int s_dj_rx;
int F(hv_dj_rx)(void) { return s_dj_rx; }
void F(whm_mp3_b_on_pkt)(const char *f, uint32_t r, uint8_t c, bool p, const char *t)
{ (void)f; (void)r; (void)c; (void)p; (void)t; s_dj_rx++; }
CHECK(whm_mp3_b_on_pkt);
void F(whm_mp3_invalidate)(void) { }
CHECK(whm_mp3_invalidate);
whm_mp3_state_t F(whm_mp3_state)(int *idx) { if (idx) *idx = -1; return WHM_MP3_STOPPED; }
CHECK(whm_mp3_state);
esp_err_t F(whm_mp3_track_fname)(int i, char *o, size_t n)
{ (void)i; if (n) o[0] = 0; return ESP_ERR_NOT_FOUND; }
CHECK(whm_mp3_track_fname);
const uint8_t *F(whm_mp3_art)(void) { return NULL; }
void F(whm_mp3_show)(whm_mp3_show_t *o) { memset(o, 0, sizeof(*o)); }
CHECK(whm_mp3_show);
void F(whm_mp3_progress)(uint32_t *a, uint32_t *b) { if (a) *a = 0; if (b) *b = 0; }
CHECK(whm_mp3_progress);

/* ---- the console: esp_console_run for fleet_exec, and the driver's
        console task. 'media', 'fleet', 'http', 'keys', 'secure' and (rc12)
        'sync' run the real verbs (extracted from console.c at build time,
        gen_console.c) ------------------------------------------------- */
extern int F(hv_cmd_media)(int argc, char **argv);
extern int F(hv_cmd_fleet)(int argc, char **argv);
extern int F(hv_cmd_http)(int argc, char **argv);
extern int F(hv_cmd_keys)(int argc, char **argv);     /* (rc9) the real verbs */
extern int F(hv_cmd_secure)(int argc, char **argv);
extern int F(hv_cmd_sync)(int argc, char **argv);   /* (rc12) the real verb */
extern void F(hv_sync_strict)(int on);
/* ESP-IDF's own splitter (components/console/split_argv.c, compiled in by
   run_video_harness.sh): quotes and escapes split exactly as on a panel */
size_t hv_split_argv(char *line, char **argv, size_t argv_size);
static int run_line(const char *line)
{
    char buf[200], *argv[12];
    strlcpy(buf, line, sizeof(buf));
    int argc = (int)hv_split_argv(buf, argv, 12);
    if (!argc) return 0;
    if (!strcmp(argv[0], "media")) return F(hv_cmd_media)(argc, argv);
    if (!strcmp(argv[0], "fleet")) return F(hv_cmd_fleet)(argc, argv);
    if (!strcmp(argv[0], "http")) return F(hv_cmd_http)(argc, argv);
    if (!strcmp(argv[0], "screen") && argc > 1)
        return F(whm_ui_screen_set)(argv[1]) ? 0 : 1;
    if (!strcmp(argv[0], "pattern") && argc > 1) {
        if (!strcmp(argv[1], "off")) { F(whm_ui_pattern_off)(); return 0; }
        return F(whm_ui_pattern_set)(argv[1]) ? 0 : 1;
    }
    if (!strcmp(argv[0], "keys")) return F(hv_cmd_keys)(argc, argv);
    if (!strcmp(argv[0], "secure")) return F(hv_cmd_secure)(argc, argv);
    /* (rc12) every 'sync' line runs the tree's own cmd_sync (until rc11
       'media', 'anchor' and 'status' were wired here by hand, and 'sync
       prio' / 'sync follow' not at all) */
    if (!strcmp(argv[0], "sync")) return F(hv_cmd_sync)(argc, argv);
    char m[240];
    snprintf(m, sizeof(m), "(harness console: '%s' not wired)\n", line);
    hv_log(UNIT, m);
    return 1;
}
esp_err_t F(esp_console_run)(const char *line, int *rc)
{
    int r = run_line(line);
    if (rc) *rc = r;
    return ESP_OK;
}
void F(hv_console_loop)(void *arg)
{
    (void)arg;
    for (;;) {
        const char *l = hv_console_wait(UNIT);
        hv_console_done(UNIT, run_line(l));
    }
}
void F(hv_httpd_loop)(void *arg)
{
    (void)arg;
    for (;;) {
        hv_req_t *q = hv_httpd_wait(UNIT);
        F(hv_dispatch)(q);
        if (!q->async) hv_httpd_done(q);   /* rc6: an async one, its task */
    }
}
void F(hv_unit_init)(void) { hv_register_dispatch(UNIT, F(hv_dispatch)); }

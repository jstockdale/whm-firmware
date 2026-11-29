/* Per-panel stand-ins for everything main/ui.c's walker path calls outside
 * ui.c. Compiled once per panel (-DUNIT=0/1/2); every definition is named
 * u<UNIT>_<symbol>, matching the renamed references in that panel's copy
 * of ui.c. Signatures are checked against the firmware's own headers. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_err.h"
#include "ui.h"
#include "sync.h"
#include "settings.h"
#include "wifi_tsf.h"
#include "display_hal.h"
#include "gfx5x7.h"
#include "hx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/gptimer.h"

#define CAT_(a, b, c) a##b##_##c
#define CAT(a, b, c) CAT_(a, b, c)
#define F(name) CAT(u, UNIT, name)
/* the stub must have the firmware's exact type */
#define CHECK(name) _Static_assert(__builtin_types_compatible_p( \
        __typeof__(&F(name)), __typeof__(&name)), #name " signature")

/* ---- clocks ------------------------------------------------------- */
int64_t F(whm_wifi_tsf_now)(void) { return hx_tsf(UNIT); }
CHECK(whm_wifi_tsf_now);
int64_t F(esp_timer_get_time)(void) { return hx_uptime(UNIT); }
int F(gettimeofday)(struct timeval *tv, void *tz)
{
    (void)tz;
    int64_t w = hx_wall_us(UNIT);
    tv->tv_sec = (time_t)(w / 1000000);
    tv->tv_usec = (suseconds_t)(w % 1000000);
    return 0;
}
time_t F(time)(time_t *t)
{
    time_t s = (time_t)(hx_wall_us(UNIT) / 1000000);
    if (t) *t = s;
    return s;
}
/* a spin holds the core; a delay of one tick or more blocks (the core is
   free). vTaskDelay(0) - what pdMS_TO_TICKS(< 10 ms) gives at 100 Hz - is
   a yield: no time, no sleep. The driver tallies the two (FLIPLINE). */
void F(esp_rom_delay_us)(uint32_t us) { hx_delay(UNIT, (int64_t)us); }
void F(vTaskDelay)(uint32_t t)
{
    if (t) hx_sleep(UNIT, (int64_t)t * 10000);
    else hx_delay(UNIT, 0);
}

/* ---- the display task's wake (0.74.2-rc4, #7: ui_nap_until) ----------
   A one-shot hardware alarm on a 1 MHz count - here this panel's uptime -
   whose interrupt (the firmware's own callback) gives a binary semaphore.
   A take that waits for the alarm sleeps until it: the core is free. */
static int s_bin, s_tmr;               /* the handles' targets */
static int s_given;                    /* the binary semaphore */
static int64_t s_alarm = -1;           /* armed: the count it fires at */
static gptimer_alarm_cb_t s_on_alarm;
SemaphoreHandle_t F(xSemaphoreCreateBinary)(void) { return &s_bin; }
CHECK(xSemaphoreCreateBinary);
BaseType_t F(xSemaphoreGiveFromISR)(SemaphoreHandle_t s, BaseType_t *w)
{
    if (s == &s_bin) s_given = 1;
    if (w) *w = pdTRUE;
    return pdTRUE;
}
CHECK(xSemaphoreGiveFromISR);
static void alarm_due(void)            /* the interrupt, if its count came */
{
    if (s_alarm < 0 || hx_uptime(UNIT) < s_alarm) return;
    gptimer_alarm_event_data_t e = { (uint64_t)hx_uptime(UNIT),
                                     (uint64_t)s_alarm };
    s_alarm = -1;                      /* the hardware disarms a one-shot */
    if (s_on_alarm) s_on_alarm((gptimer_handle_t)(void *)&s_tmr, &e, NULL);
}
BaseType_t F(xSemaphoreTake)(SemaphoreHandle_t s, TickType_t t)
{
    if (s != &s_bin) { hx_unexpected(UNIT, "xSemaphoreTake (other)"); return pdFALSE; }
    alarm_due();
    if (!s_given && t) {               /* block: until the alarm or timeout */
        int64_t now = hx_uptime(UNIT), to = now + (int64_t)t * 10000;
        int64_t until = s_alarm >= 0 && s_alarm < to ? s_alarm : to;
        if (until > now) hx_sleep(UNIT, until - now);
        alarm_due();
    }
    if (!s_given) return pdFALSE;
    s_given = 0;
    return pdTRUE;
}
CHECK(xSemaphoreTake);
esp_err_t F(gptimer_new_timer)(const gptimer_config_t *c, gptimer_handle_t *h)
{
    if (c->resolution_hz != 1000000 || c->direction != GPTIMER_COUNT_UP)
        hx_unexpected(UNIT, "gptimer_new_timer (not 1 MHz, up)");
    *h = (gptimer_handle_t)(void *)&s_tmr;
    return ESP_OK;
}
CHECK(gptimer_new_timer);
esp_err_t F(gptimer_register_event_callbacks)(gptimer_handle_t t,
        const gptimer_event_callbacks_t *cb, void *u)
{
    (void)t; (void)u;
    s_on_alarm = cb->on_alarm;
    return ESP_OK;
}
CHECK(gptimer_register_event_callbacks);
esp_err_t F(gptimer_enable)(gptimer_handle_t t) { (void)t; return ESP_OK; }
CHECK(gptimer_enable);
esp_err_t F(gptimer_start)(gptimer_handle_t t) { (void)t; return ESP_OK; }
CHECK(gptimer_start);
esp_err_t F(gptimer_get_raw_count)(gptimer_handle_t t, uint64_t *v)
{
    (void)t;
    *v = (uint64_t)hx_uptime(UNIT);
    return ESP_OK;
}
CHECK(gptimer_get_raw_count);
esp_err_t F(gptimer_set_alarm_action)(gptimer_handle_t t,
                                      const gptimer_alarm_config_t *a)
{
    (void)t;
    if (a && a->flags.auto_reload_on_alarm)
        hx_unexpected(UNIT, "gptimer_set_alarm_action (auto-reload)");
    s_alarm = a ? (int64_t)a->alarm_count : -1;
    return ESP_OK;
}
CHECK(gptimer_set_alarm_action);
uint32_t F(esp_random)(void) { return 0x12345678u; }
/* (rc12) a stamped line: the line, as printf would give it (no stamp) */
void F(whm_ltsf)(const char *fmt, ...)
{
    static char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    hx_log(UNIT, buf);
}
CHECK(whm_ltsf);
void F(whm_lts_begin)(void) { }
CHECK(whm_lts_begin);
void F(whm_lts_end)(void) { }
CHECK(whm_lts_end);

/* ---- console: every line the panel prints goes to the driver -------- */
int F(printf)(const char *fmt, ...)
{
    static char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    hx_log(UNIT, buf);
    return n;
}
int F(puts)(const char *s) { hx_log(UNIT, s); return 1; }
int F(putchar)(int c) { char b[2] = { (char)c, 0 }; hx_log(UNIT, b); return c; }

/* ---- display: pixels into the driver's framebuffer ------------------ */
void F(whm_display_set_pixel)(uint16_t x, uint16_t y, uint8_t r, uint8_t g,
                              uint8_t b)
{
    hx_pixel(UNIT, x, y, r, g, b);
}
CHECK(whm_display_set_pixel);
void F(whm_display_clear)(void) { }
CHECK(whm_display_clear);
void F(whm_display_fill)(uint8_t r, uint8_t g, uint8_t b)
{
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) hx_pixel(UNIT, x, y, r, g, b);
}
CHECK(whm_display_fill);
void F(whm_display_fill_rect)(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              uint8_t r, uint8_t g, uint8_t b)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) hx_pixel(UNIT, i, j, r, g, b);
}
CHECK(whm_display_fill_rect);
#if HX_DXA
/* the direct write (0.74.2-rc5): with HX_DIRECT the walker draws into this
   panel's bit planes (the driver's layout, 8 planes, an identity gamma
   table) and the driver reads the glass back out of them after the frame;
   without it there is no direct path and wk_px goes through set_pixel */
whm_direct_t F(whm_direct_now);
CHECK(whm_direct_now);
void F(whm_display_flip)(void) { F(whm_direct_now).ok = 0; }
CHECK(whm_display_flip);
bool F(whm_display_direct)(void)
{
    whm_direct_t *d = &F(whm_direct_now);
    d->ok = 0;
    if (!hx_direct_on()) return false;
    d->base = hx_direct_buf(UNIT);
    d->row_words = 8 * 64;
    d->plane_words = 64;
    d->rows = 32;
    d->w = 64;
    d->h = 64;
    d->planes = 8;
    d->spread = hx_direct_spread();
    d->ok = 1;
    return true;
}
CHECK(whm_display_direct);
#else                                  /* an older tree: no direct write */
void F(whm_display_flip)(void) { }
CHECK(whm_display_flip);
#endif
uint16_t F(whm_display_width)(void) { return 64; }
CHECK(whm_display_width);
uint16_t F(whm_display_height)(void) { return 64; }
CHECK(whm_display_height);
void F(gfx_set_clip)(uint16_t x0, uint16_t x1) { (void)x0; (void)x1; }
CHECK(gfx_set_clip);
void F(gfx_clear_clip)(void) { }
CHECK(gfx_clear_clip);
void F(gfx_text)(int16_t x, uint16_t y, const char *s, uint8_t scale,
                 uint8_t r, uint8_t g, uint8_t b)
{
    (void)x; (void)y; (void)s; (void)scale; (void)r; (void)g; (void)b;
}
CHECK(gfx_text);
uint16_t F(gfx_text_width)(const char *s, uint8_t scale)
{
    return (uint16_t)(strlen(s) * 6u * scale);
}
CHECK(gfx_text_width);

/* ---- settings: nothing stored - every key reads as absent ---------- */
esp_err_t F(whm_settings_get_u8)(const char *k, uint8_t *o)
{ (void)k; (void)o; return ESP_ERR_NOT_FOUND; }
CHECK(whm_settings_get_u8);
esp_err_t F(whm_settings_get_u32)(const char *k, uint32_t *o)
{ (void)k; (void)o; return ESP_ERR_NOT_FOUND; }
CHECK(whm_settings_get_u32);
esp_err_t F(whm_settings_get_str)(const char *k, char *o, size_t n)
{ (void)k; (void)o; (void)n; return ESP_ERR_NOT_FOUND; }
CHECK(whm_settings_get_str);
esp_err_t F(whm_settings_set_u8)(const char *k, uint8_t v)
{ (void)k; (void)v; return ESP_OK; }
CHECK(whm_settings_set_u8);
esp_err_t F(whm_settings_set_u32)(const char *k, uint32_t v)
{ (void)k; (void)v; return ESP_OK; }
CHECK(whm_settings_set_u32);

/* ---- the fleet: what sync.c would put on the wire ------------------ */
bool F(whm_sync_is_conductor)(void) { return hx_is_conductor(UNIT) != 0; }
CHECK(whm_sync_is_conductor);
void F(whm_sync_tx_here)(void) { }   /* (rc7) the sender: sends are stubbed here */
#if HX_TXH                           /* (an older tree has no sender) */
CHECK(whm_sync_tx_here);
#endif
uint32_t F(whm_sync_lead_ms)(void) { return 333; }
CHECK(whm_sync_lead_ms);
void F(whm_sync_lat_apply)(void) { hx_lat_apply(UNIT); }   /* (0.75.0) */
CHECK(whm_sync_lat_apply);
esp_err_t F(whm_sync_dayclock_send)(uint8_t f, uint16_t m)
{ (void)f; (void)m; return ESP_OK; }
CHECK(whm_sync_dayclock_send);

esp_err_t F(whm_sync_wkb_send)(uint8_t owner, float x, int8_t y, uint8_t st,
                               int8_t dir, uint16_t timer, uint32_t step,
                               float tgt, float vx, float vy, float spd,
                               int8_t sdir, uint8_t phase, uint8_t turn_cd,
                               uint8_t fresh)
{
    hx_kf_t k = { owner, x, y, st, dir, timer, step, hx_tsf(UNIT), tgt, vx,
                  vy, spd, sdir, phase, turn_cd, fresh };
    hx_net_send(UNIT, 9, &k, (int)sizeof(k));
    return ESP_OK;
}
CHECK(whm_sync_wkb_send);

#if CAM_V2          /* 0.74.0: the camera mark travels with the camera */
esp_err_t F(whm_sync_wkparams_send)(int64_t anchor, uint32_t cam_step,
                                    float cam, uint8_t strips)
{
    (void)strips;
    hx_cam_t c = { anchor, cam_step, cam };
    hx_net_send(UNIT, 10, &c, (int)sizeof(c));
    return ESP_OK;
}
#else               /* 0.73.x: step = the walker's counter at send */
extern uint32_t F(whm_ui_walk_step)(void);
esp_err_t F(whm_sync_wkparams_send)(int64_t anchor, float cam,
                                    uint8_t strips)
{
    (void)strips;
    hx_cam_t c = { anchor, F(whm_ui_walk_step)(), cam };
    hx_net_send(UNIT, 10, &c, (int)sizeof(c));
    return ESP_OK;
}
#endif
CHECK(whm_sync_wkparams_send);

esp_err_t F(whm_sync_oracle_send)(uint8_t a8, uint32_t step, uint64_t h,
                                  uint16_t hs)
{
    hx_or_t o = { a8, step, h, hs };
    hx_net_send(UNIT, 16, &o, (int)sizeof(o));
    return ESP_OK;
}
CHECK(whm_sync_oracle_send);

#if WK_V3            /* 0.74.2: the input names its window */
extern void F(whm_ui_walk_input_rx2)(uint8_t act, int64_t anchor,
                                     uint32_t exec_step, float arg);
esp_err_t F(whm_sync_walk_input_send)(uint8_t act, int64_t anchor,
                                      uint32_t exec_step, float arg)
{
    F(whm_ui_walk_input_rx2)(act, anchor, exec_step, arg);   /* self-apply */
    hx_in_t in = { act, exec_step, arg, anchor };
    hx_net_send(UNIT, 11, &in, (int)sizeof(in));
    return ESP_OK;
}
CHECK(whm_sync_walk_input_send);
esp_err_t F(whm_sync_world_send)(int64_t anchor, uint8_t owner, uint16_t n_in,
                                 const void *w, uint16_t len)
{
    static hx_wld_t m;
    if (len > sizeof(m.w)) return ESP_ERR_INVALID_SIZE;
    m.anchor = anchor; m.owner = owner; m.n_in = n_in; m.len = len;
    memcpy(m.w, w, len);
    hx_net_send(UNIT, 18, &m, (int)sizeof(m));
    return ESP_OK;
}
CHECK(whm_sync_world_send);
int64_t F(whm_sync_exec_at)(void) { return hx_exec_deadline(UNIT); }
CHECK(whm_sync_exec_at);
bool F(whm_sync_exec_ctx)(char *origin, size_t n, bool *bcast)
{
    if (hx_exec_deadline(UNIT) <= 0) return false;
    if (origin && n) snprintf(origin, n, "%c", 'A' + (UNIT ? 0 : 1));
    if (bcast) *bcast = hx_exec_every(UNIT) != 0;
    return true;
}
CHECK(whm_sync_exec_ctx);
#else
extern void F(whm_ui_walk_input_rx)(uint8_t act, uint32_t exec_step,
                                    float arg);
esp_err_t F(whm_sync_walk_input_send)(uint8_t act, uint32_t exec_step,
                                      float arg)
{
    hx_in_t in = { act, exec_step, arg, -1 };
    hx_net_send(UNIT, 11, &in, (int)sizeof(in));
    F(whm_ui_walk_input_rx)(act, exec_step, arg);    /* self-apply */
    return ESP_OK;
}
CHECK(whm_sync_walk_input_send);
#endif

/* the ritual census sets the driver's clock as it steps */
void hx_census_clock(int64_t t);
void F(hx_census_clock)(int64_t t) { hx_census_clock(t); }

/* type 7 - a fleet show (nightly / NYE): what sync.c would broadcast */
esp_err_t F(whm_sync_nye_send)(const char *tz, uint16_t year,
                               int64_t start_tsf)
{
    hx_nye_t y;
    memset(&y, 0, sizeof(y));
    snprintf(y.tz, sizeof(y.tz), "%s", tz ? tz : "");
    y.year = year;
    y.start_tsf = start_tsf;
    hx_net_send(UNIT, 7, &y, (int)sizeof(y));
    return ESP_OK;
}
CHECK(whm_sync_nye_send);


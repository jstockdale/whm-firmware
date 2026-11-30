/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* fire.c - THE FIREPLACE ON A PANEL (0.76.0): 'pattern fire'.
 *
 * The picture is fire_core.c's (Naomi Most's fireplace, a pure function
 * of the fleet clock and the snapshots held). This is the panel around it:
 *  - THE SOURCE. The panel given 'fire source http://<host>:8673' asks her
 *    server's /api/torrents (or an older server's /api/progress) once a
 *    second, makes the snapshot - every number the fire needs, in fixed
 *    point, in effect a fleet lead from now - and sends it to the fleet
 *    (beacon type 34, sealed, with the snapshot before it) as well as
 *    keeping it. One panel polls: a source that hears a lower-named source
 *    follows it instead.
 *  - THE FOLLOWERS keep the last 16 snapshots of the source they follow;
 *    every panel that holds the same snapshots draws the same fire, which
 *    is how one fire spans the strip. No snapshot for 20 s is no fire:
 *    embers.
 *  - THE DEMO ('fire demo'): her scenarios, made up on every panel alike
 *    from the fleet clock - no server, no beacon.
 *  - THE FRAME: drawn ahead of its line on the display task, 64x64 into a
 *    buffer, then straight into the HUB75 planes. */
#include "fire.h"
#include "fire_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_hal.h"
#include "esp_attr.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gfx5x7.h"
#include "settings.h"
#include "sync.h"
#include "wifi_tsf.h"

static const char *TAG = "whm_fire";

/* ===================================================================== */
/* settings                                                               */

static fire_cfg_t s_cfg = { FIRE_EACH, 1, 1, 1, 0, 0, 1 };
static char s_src[96];               /* the server: "http://host:port" */
static int s_demo = -2;              /* -2 off, -1 all, 0.. one scenario */
static uint32_t s_max_kib = 5120;    /* full blaze at, KiB/s (her 5 MB/s) */
static bool s_loaded;

static void cfg_load(void)
{
    if (s_loaded) return;
    s_loaded = true;
    uint8_t v8;
    uint32_t v32;
    if (whm_settings_get_u8("fire_mode", &v8) == ESP_OK && v8 <= FIRE_EACH)
        s_cfg.mode = v8;
    if (whm_settings_get_u8("fire_span", &v8) == ESP_OK) s_cfg.span = v8 ? 1 : 0;
    if (whm_settings_get_u8("fire_frame", &v8) == ESP_OK) s_cfg.frame = v8 ? 1 : 0;
    if (whm_settings_get_u8("fire_names", &v8) == ESP_OK) s_cfg.names = v8 ? 1 : 0;
    if (whm_settings_get_u32("fire_rot", &v32) == ESP_OK && v32 <= 3600)
        s_cfg.rotate_s = (uint16_t)v32;
    if (whm_settings_get_u32("fire_max", &v32) == ESP_OK && v32 >= 100 &&
        v32 <= 1024000)
        s_max_kib = v32;
    if (whm_settings_get_u8("fire_demo", &v8) == ESP_OK)
        s_demo = v8 == 0 ? -2 : v8 == 1 ? -1 :
                 (v8 - 2 < FIRE_DEMO_N ? (int)v8 - 2 : -2);
    s_src[0] = 0;
    if (whm_settings_get_str("fire_src", s_src, sizeof(s_src)) != ESP_OK)
        s_src[0] = 0;
}

static int64_t fire_clock(void)        /* the frame wait's: TSF, else up */
{
    int64_t t = whm_wifi_tsf_now();
    return t > 0 ? t : esp_timer_get_time();
}

/* ===================================================================== */
/* the snapshots held, and whose                                          */

EXT_RAM_BSS_ATTR static fire_ring_t s_ring;     /* the source's */
EXT_RAM_BSS_ATTR static fire_ring_t s_draw;     /* the display task's copy */
EXT_RAM_BSS_ATTR static fire_ring_t s_none;     /* embers */
static SemaphoreHandle_t s_mx;
static uint32_t s_ring_ver, s_draw_ver;
static char s_ring_from[17];
static int64_t s_ring_rx_us;
static uint32_t s_rx_n, s_rx_other;

/* THE TIMINGS. A busy Transmission answers late: recorded on a home
   server downloading two torrents at once (0.76.0-rc1), her server's
   answers took up to 6.6 s while the daemon was on its disk - and her
   server waits 8 s for the daemon before it gives up. So an answer is
   waited for 7 s, and a source sends a snapshot at least every
   POLL_GAP_US even then; the rest follow from that. */
#define HTTP_WAIT_MS 7000
#define POLL_GAP_US ((int64_t)HTTP_WAIT_MS * 1000 + 1100000)  /* + the wait
                                     for the next second's 100 ms */
#define FRESH_US 12000000LL          /* a source heard within: still polling */
#define STALE_US 20000000LL          /* no answer, or no snapshot, so long:
                                        embers */
#define OLD_SRV_US 60000000LL        /* an older server (no /api/torrents):
                                        asked for it again after a minute */
_Static_assert(FRESH_US >= POLL_GAP_US + 3000000LL,
               "a source waiting on its server must still count as polling");
_Static_assert(STALE_US >= FRESH_US + 5000000LL,
               "a source that went quiet hands over before the fire goes out");

#define HEARD_N 8
EXT_RAM_BSS_ATTR static struct { char name[17]; int64_t at; } s_heard[HEARD_N];
static volatile bool s_polling;      /* this panel is the source */

static void heard_note(const char *name, int64_t now)
{
    int k = -1, old = 0;
    for (int i = 0; i < HEARD_N; i++) {
        if (!strcmp(s_heard[i].name, name)) { k = i; break; }
        if (s_heard[i].at < s_heard[old].at) old = i;
    }
    if (k < 0) {
        k = old;
        strlcpy(s_heard[k].name, name, sizeof(s_heard[k].name));
    }
    s_heard[k].at = now;
}

/* the lowest name among the sources heard lately - this panel among them
   while it polls; out: "" when none */
static void lowest_source(char out[17], int64_t now)
{
    out[0] = 0;
    for (int i = 0; i < HEARD_N; i++) {
        if (!s_heard[i].name[0] || now - s_heard[i].at > FRESH_US) continue;
        if (!out[0] || strcmp(s_heard[i].name, out) < 0)
            strlcpy(out, s_heard[i].name, 17);
    }
    if (s_polling) {
        const char *me = whm_sync_node_name();
        if (me && me[0] && (!out[0] || strcmp(me, out) < 0)) strlcpy(out, me, 17);
    }
}

static void ring_apply(const fire_wire_t *w)
{
    char from[17];
    memcpy(from, w->from, 16);
    from[16] = 0;
    int64_t now = esp_timer_get_time();
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    heard_note(from, now);
    char best[17];
    lowest_source(best, now);
    if (strcmp(best, from) != 0) {               /* not the one followed */
        s_rx_other++;
    } else {
        if (strcmp(from, s_ring_from) != 0) {    /* a new source: afresh */
            memset(&s_ring, 0, sizeof(s_ring));
            strlcpy(s_ring_from, from, sizeof(s_ring_from));
        }
        if (fire_ring_add(&s_ring, w)) s_ring_ver++;
        s_ring_rx_us = now;
        s_rx_n++;
    }
    xSemaphoreGive(s_mx);
}

void whm_fire_rx(const void *wire, int len)
{
    if (len != (int)sizeof(fire_wire_t)) return;
    ring_apply((const fire_wire_t *)wire);
}

/* ===================================================================== */
/* the poller: her server, once a second                                  */

EXT_RAM_BSS_ATTR static char s_http[32768 + 1];
EXT_RAM_BSS_ATTR static fire_src_t s_srcst;
EXT_RAM_BSS_ATTR static fire_row_t s_rows[FIRE_ROWS_MAX];
EXT_RAM_BSS_ATTR static fire_row_t s_rows_new[FIRE_ROWS_MAX];
EXT_RAM_BSS_ATTR static fire_wire_t s_tx;
EXT_RAM_BSS_ATTR static fire_snap_t s_prev;
static int s_rows_n;
static bool s_rows_old, s_following;
static TaskHandle_t s_poll_task;     /* under s_mx */
static uint32_t s_polls, s_fails;
static int64_t s_ok_us, s_base_us;   /* the last answer; polling since */
static int64_t s_old_until;          /* until then: an older server */
static char s_err[160];             /* holds a whole source URL */

/* GET url into s_http; returns the body's length (-1: no answer), *status */
static int http_get(const char *url, int *status)
{
    *status = 0;
    esp_http_client_config_t cc = { .url = url, .timeout_ms = HTTP_WAIT_MS,
                                    .buffer_size = 2048 };
    esp_http_client_handle_t h = esp_http_client_init(&cc);
    if (!h) return -1;
    int len = -1;
    if (esp_http_client_open(h, 0) == ESP_OK) {
        int64_t cl = esp_http_client_fetch_headers(h);
        *status = esp_http_client_get_status_code(h);
        int cap = (int)sizeof(s_http) - 1;
        len = 0;
        while (len < cap) {
            int n = esp_http_client_read(h, s_http + len, cap - len);
            if (n <= 0) break;
            len += n;
        }
        if (cl > cap) len = -2;                  /* too much: refused */
    }
    esp_http_client_cleanup(h);
    s_http[len > 0 ? len : 0] = 0;
    return len;
}

static int64_t lead_us(void)
{
    int64_t l = (int64_t)whm_sync_lead_ms() * 1000;
    return l < 150000 ? 150000 : l > 1000000 ? 1000000 : l;
}

static bool lower_source_heard(void)
{
    const char *me = whm_sync_node_name();
    int64_t now = esp_timer_get_time();
    bool lower = false;
    if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < HEARD_N; i++)
        if (s_heard[i].name[0] && now - s_heard[i].at <= FRESH_US &&
            me && strcmp(s_heard[i].name, me) < 0)
            lower = true;
    if (s_mx) xSemaphoreGive(s_mx);
    return lower;
}

static void poll_once(void)
{
    char url[160];
    int st = 0, len = -1;
    bool old = false;
    int n = -1;
    if (esp_timer_get_time() >= s_old_until) {
        snprintf(url, sizeof(url), "%s/api/torrents?active=%d", s_src, (int)FIRE_LIVE_S);
        len = http_get(url, &st);
    }
    if (len < 0 || st == 404) {
        if (len >= 0)                            /* an older server: a minute */
            s_old_until = esp_timer_get_time() + OLD_SRV_US;
        if (esp_timer_get_time() < s_old_until) {   /* (one request a poll) */
            snprintf(url, sizeof(url), "%s/api/progress", s_src);
            len = http_get(url, &st);
        }
    }
    if (len > 0 && st == 200)
        n = fire_parse(s_http, len, s_rows_new, FIRE_ROWS_MAX, &old);
    int64_t up = esp_timer_get_time();
    s_polls++;
    if (n >= 0) {
        memcpy(s_rows, s_rows_new, sizeof(s_rows[0]) * (size_t)n);
        s_rows_n = n;
        s_rows_old = old;
        s_ok_us = up;
        s_err[0] = 0;
    } else {
        s_fails++;
        if (len == -1) snprintf(s_err, sizeof(s_err), "no answer from %s", s_src);
        else if (len == -2) snprintf(s_err, sizeof(s_err), "an answer over %u KB",
                                     (unsigned)(sizeof(s_http) / 1024));
        else if (st != 200) snprintf(s_err, sizeof(s_err), "HTTP %d", st);
        else snprintf(s_err, sizeof(s_err), "not the fireplace server's JSON");
    }
    /* the numbers held a while: STALE_US without an answer is no fire */
    bool stale = up - (s_ok_us > s_base_us ? s_ok_us : s_base_us) > STALE_US;
    s_prev = s_srcst.last;
    float max_bps = (float)s_max_kib * 1024.0f;
    fire_src_step(&s_srcst, s_rows, s_rows_n, max_bps, fire_clock() + lead_us(),
                  stale, s_rows_old, s_cfg.names != 0, &s_tx.cur, s_tx.names);
    if (s_prev.seq) s_tx.prev = s_prev;
    else memset(&s_tx.prev, 0, sizeof(s_tx.prev));
    memcpy(s_tx.magic, "WHML", 4);
    s_tx.ver = 2;
    s_tx.type = 34;
    memset(s_tx.from, 0, sizeof(s_tx.from));  /* 16 chars, no NUL needed */
    const char *me = whm_sync_node_name();
    if (me) memcpy(s_tx.from, me, strnlen(me, sizeof(s_tx.from)));
    ring_apply(&s_tx);                           /* this panel's own */
    whm_sync_fire_send(&s_tx, (int)sizeof(s_tx));
}

static void poll_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "polling %s", s_src);
    for (;;) {
        while (s_src[0]) {
            int64_t now = fire_clock();
            int64_t next = (now / 1000000 + 1) * 1000000 + 100000;   /* a
                           second's 100 ms: the snapshots a second apart */
            int64_t ms = (next - now) / 1000;
            TickType_t tk = pdMS_TO_TICKS(ms > 0 ? (uint32_t)ms : 1);
            vTaskDelay(tk ? tk : 1);
            if (!s_src[0]) break;
            if (lower_source_heard()) {          /* a lower name polls */
                s_following = true;
                s_polling = false;
                continue;
            }
            if (!s_polling)                      /* the source from now: its */
                s_base_us = esp_timer_get_time();   /* answers counted anew */
            s_following = false;
            s_polling = true;
            poll_once();
        }
        s_polling = false;
        s_following = false;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        if (s_src[0]) {                          /* a source again meanwhile */
            xSemaphoreGive(s_mx);
            continue;
        }
        s_poll_task = NULL;                      /* poll_start may start one */
        xSemaphoreGive(s_mx);
        break;
    }
    ESP_LOGI(TAG, "polling stopped");
    vTaskDelete(NULL);
}

static void poll_start(void)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (s_src[0] && !s_poll_task) {
        /* (rc2) a new start keeps the numbering: the panels' rings hold
           the last run's snapshots, and their numbers must not go back
           (the bench read 'seq=20-8' after a 'fire source') */
        uint32_t sq = s_srcst.last.seq ? s_srcst.last.seq : s_srcst.seq0;
        memset(&s_srcst, 0, sizeof(s_srcst));
        s_srcst.seq0 = sq;
        s_rows_n = 0;
        s_ok_us = 0;
        s_base_us = esp_timer_get_time();
        s_old_until = 0;
        s_polls = s_fails = 0;
        s_err[0] = 0;
        if (xTaskCreatePinnedToCore(poll_task, "whm_fire", 6144, NULL, 3,
                                    &s_poll_task, 0) != pdPASS) {
            s_poll_task = NULL;
            printf("fire: no task for the poller (memory)\n");
        }
    }
    xSemaphoreGive(s_mx);
}

void whm_fire_init(void)
{
    fire_core_clock(esp_timer_get_time);     /* (rc2) 'fire time' */
    if (!s_mx) s_mx = xSemaphoreCreateMutex();
    cfg_load();
    poll_start();
}

/* ===================================================================== */
/* the frame                                                              */

EXT_RAM_BSS_ATTR static uint8_t s_px[FIRE_W * FIRE_H * 3];
EXT_RAM_BSS_ATTR static fire_ring_t s_demo_ring;
EXT_RAM_BSS_ATTR static fire_wire_t s_demo_w;
static int64_t s_demo_sec = -1;
static int s_demo_was = -3;
static uint32_t s_us_last, s_us_max, s_us_n;
static uint64_t s_us_sum;
/* (rc2) where it goes, over the same window: fire_core's stages, then the
   copy to the glass (the planes) and the rest (the ring, the layout) */
#define ST_COPY FIRE_ST_N
#define ST_REST (FIRE_ST_N + 1)
#define ST_N (FIRE_ST_N + 2)
static uint64_t s_st_sum[ST_N];
static uint32_t s_st_max[ST_N];
static volatile bool s_us_new;   /* a setting changed: a new window (so each
                                    view's 'fire time' is its own) */
static bool s_stale_now;
static fire_region_t s_shown;
static int64_t s_shown_t;

/* the demo's snapshots up to the second containing t (the display task's) */
static void demo_ring_to(int64_t t)
{
    int64_t sec = t > 0 ? t / 1000000 : 0;
    if (s_demo != s_demo_was || sec < s_demo_sec || sec - s_demo_sec > FIRE_RING) {
        memset(&s_demo_ring, 0, sizeof(s_demo_ring));
        s_demo_sec = sec - FIRE_RING;
        s_demo_was = s_demo;
    }
    while (s_demo_sec < sec) {
        s_demo_sec++;
        if (s_demo_sec < 0) continue;
        memset(&s_demo_w, 0, sizeof(s_demo_w));
        fire_demo_snap(s_demo, s_demo == -1, s_demo_sec * 1000000,
                       &s_demo_w.cur, s_demo_w.names);
        fire_ring_add(&s_demo_ring, &s_demo_w);
    }
}

void whm_fire_frame(int64_t t, bool fleet_clock, uint8_t idx, uint8_t n)
{
    int64_t t0 = esp_timer_get_time();
    if (!s_mx) whm_fire_init();
    (void)fleet_clock;
    fire_cfg_t c = s_cfg;
    c.idx = idx;
    c.n = n ? n : 1;
    const fire_ring_t *r;
    if (s_demo != -2) {
        demo_ring_to(t);
        r = &s_demo_ring;
        s_stale_now = false;
    } else {
        if (s_draw_ver != s_ring_ver && xSemaphoreTake(s_mx, 0) == pdTRUE) {
            memcpy(&s_draw, &s_ring, sizeof(s_draw));
            s_draw_ver = s_ring_ver;
            xSemaphoreGive(s_mx);
        }
        /* a source silent STALE_US - or on another clock - is no fire */
        s_stale_now = s_draw.n == 0 ||
                      t - s_draw.s[s_draw.n - 1].t > STALE_US ||
                      s_draw.s[s_draw.n - 1].t - t > 10000000LL;
        r = s_stale_now ? &s_none : &s_draw;
    }
    fire_render(&c, r, t, gfx_glyph, s_px, false);
    fire_layout(&c, fire_snap_at(r, t), t, &s_shown);
    s_shown_t = t;
    int64_t t1 = esp_timer_get_time();
    whm_display_direct();             /* this frame's draw buffer */
    const uint8_t *p = s_px;
    for (int y = 0; y < FIRE_H; y++) {
        for (int x = 0; x < FIRE_W; x++, p += 3) {
            if (whm_direct_now.ok)
                whm_direct_px(&whm_direct_now, x, y, p[0], p[1], p[2]);
            else
                whm_display_set_pixel((uint16_t)x, (uint16_t)y, p[0], p[1], p[2]);
        }
    }
    int64_t t2 = esp_timer_get_time();
    uint32_t us = (uint32_t)(t2 - t0);
    uint32_t st[ST_N];
    fire_core_stages(st);
    st[ST_COPY] = (uint32_t)(t2 - t1);
    uint32_t in = st[ST_COPY];
    for (int k = 0; k < FIRE_ST_N; k++) in += st[k];
    st[ST_REST] = us > in ? us - in : 0;
    if (s_us_new) {
        s_us_new = false;
        s_us_n = 0;
    }
    if (s_us_n == 0) {                /* a new window */
        s_us_sum = 0;
        s_us_max = 0;
        memset(s_st_sum, 0, sizeof(s_st_sum));
        memset(s_st_max, 0, sizeof(s_st_max));
    }
    s_us_last = us;
    if (us > s_us_max) s_us_max = us;
    s_us_sum += us;
    for (int k = 0; k < ST_N; k++) {
        s_st_sum[k] += st[k];
        if (st[k] > s_st_max[k]) s_st_max[k] = st[k];
    }
    if (++s_us_n >= 600) s_us_n = 0;  /* a window of 10 s */
}

/* ===================================================================== */
/* the console                                                            */

/* the settings in one line ('fire settings'; every setting verb ends on
   it): what the bench reads to put each panel back as it found it, so the
   rate is exact (4 places: a KiB/s comes back the same) */
static void say_mode(void)
{
    char mb[24];
    snprintf(mb, sizeof(mb), "%.4f", (double)s_max_kib / 1024.0);
    size_t n = strlen(mb);
    while (n > 1 && mb[n - 1] == '0') mb[--n] = 0;
    if (n > 1 && mb[n - 1] == '.') mb[--n] = 0;
    const char *dk = s_demo == -2 ? "off" : s_demo == -1 ? "all" : fire_demo_key(s_demo);
    printf("fire: %s, span %s, frame %s, names %s, rotate %s",
           s_cfg.mode == FIRE_EACH ? "each" : "one", s_cfg.span ? "on" : "off",
           s_cfg.frame ? "on" : "off", s_cfg.names ? "on" : "off",
           s_cfg.rotate_s ? "" : "off");
    if (s_cfg.rotate_s) printf("every %u s", (unsigned)s_cfg.rotate_s);
    printf(", full blaze at %s MB/s, demo %s\n", mb, dk ? dk : "?");
}

/* what the panel holds, at one moment (under s_mx): the source it
   follows, the snapshots' seqs and an FNV-1a digest over them and the
   names - panels holding the same snapshots draw the same fire (tools/fire
   proves it), so equal digests at the same seqs mean one fire */
typedef struct {
    char from[17];
    int64_t rx;
    int held, live;
    bool stale_src;
    uint32_t lo, hi, dig;
} held_t;

static void held_now(held_t *h)
{
    memset(h, 0, sizeof(*h));
    h->dig = 2166136261u;
    if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint8_t *b = (const uint8_t *)s_ring.s;
    size_t nb = sizeof(s_ring.s[0]) * (size_t)s_ring.n;
    for (size_t i = 0; i < nb; i++) h->dig = (h->dig ^ b[i]) * 16777619u;
    b = (const uint8_t *)s_ring.name;
    for (size_t i = 0; i < sizeof(s_ring.name); i++) h->dig = (h->dig ^ b[i]) * 16777619u;
    if (s_ring.n) { h->lo = s_ring.s[0].seq; h->hi = s_ring.s[s_ring.n - 1].seq; }
    strlcpy(h->from, s_ring_from, sizeof(h->from));
    h->rx = s_ring_rx_us;
    h->held = s_ring.n;
    h->live = h->held ? s_ring.s[h->held - 1].n : 0;
    h->stale_src = h->held && (s_ring.s[h->held - 1].fl & FIRE_SF_STALE);
    if (s_mx) xSemaphoreGive(s_mx);
}

/* (0.76.0) ONE LINE, FOR THE BENCH: a fleet line's answer is the last line
   printed (159 characters at most), the most needed first - what is held
   (the same digest and seqs on every panel: one fire), whose, what this
   panel shows */
static void say_brief(void)
{
    held_t h;
    held_now(&h);
    char shows[16];
    if (!s_shown_t) strlcpy(shows, "-", sizeof(shows));
    else if (s_shown.tor < 0) strlcpy(shows, "embers", sizeof(shows));
    else snprintf(shows, sizeof(shows), "%d/%d", s_shown.tor + 1, s_shown.panels);
    const char *dk = s_demo == -2 ? "off" : s_demo == -1 ? "all" : fire_demo_key(s_demo);
    char demo[12];
    strlcpy(demo, dk ? dk : "?", sizeof(demo));
    printf("fire brief: dig=%08x seq=%u-%u from=%s live=%d shows=%s stale=%d role=%s "
           "demo=%s mode=%s ms=%.2f\n", (unsigned)h.dig, (unsigned)h.lo, (unsigned)h.hi,
           h.from[0] ? h.from : "-", h.live, shows, (s_stale_now || h.stale_src) ? 1 : 0,
           s_polling ? "src" : s_following ? "defer" : "-", demo,
           s_cfg.mode == FIRE_EACH ? "each" : "one",
           s_us_n ? (double)s_us_sum / (double)s_us_n / 1000.0 : 0.0);
}

static void say_time(void);

static void say_status(void)
{
    say_mode();
    int64_t now = esp_timer_get_time();
    if (s_demo != -2) {
        printf("fire: demo - %s (made up on every panel alike; 'fire demo off' "
               "for the real fire)\n",
               s_demo == -1 ? "all of Naomi's scenarios" : fire_demo_label(s_demo));
    }
    if (s_src[0]) {
        if (s_following)
            printf("fire: source %s - not polling: a lower-named panel polls\n", s_src);
        else if (s_ok_us)
            printf("fire: source %s - polling: %d live%s, last answer %.1f s ago "
                   "(%u polls, %u failed)%s%s\n", s_src, s_rows_n,
                   s_rows_old ? " (an older server: one torrent only)" : "",
                   (double)(now - s_ok_us) / 1e6, (unsigned)s_polls,
                   (unsigned)s_fails, s_err[0] ? " - now: " : "", s_err);
        else
            printf("fire: source %s - no answer yet (%u polls)%s%s\n", s_src,
                   (unsigned)s_polls, s_err[0] ? ": " : "", s_err);
    }
    held_t h;
    held_now(&h);
    if (s_demo == -2) {
        if (h.from[0] && h.rx)
            printf("fire: following %s's fire - %d live, the last snapshot %.1f s "
                   "ago, %d held%s\n", h.from, h.live, (double)(now - h.rx) / 1e6,
                   h.held, h.stale_src ? " - its server is not answering: embers" : "");
        if (h.held) printf("fire: holding seq %u-%u, digest %08x\n",
                           (unsigned)h.lo, (unsigned)h.hi, (unsigned)h.dig);
        else
            printf("fire: no fire source heard - embers. On one panel: 'fire source "
                   "http://<host>:8673' (Naomi's server), or 'fire demo'\n");
    }
    if (s_shown_t) {
        if (s_shown.tor < 0)
            printf("fire: this panel shows embers%s\n", s_stale_now ? " (no fresh "
                   "snapshot)" : "");
        else
            printf("fire: this panel shows torrent %u of the snapshot, on %d panel%s\n",
                   (unsigned)s_shown.tor + 1, s_shown.panels,
                   s_shown.panels == 1 ? "" : "s");
    }
    if (s_us_n) say_time();
    if (s_us_n)
        printf("fire: drawing %.2f ms a frame (last %.2f, worst %.2f of the last %u)\n",
               (double)s_us_sum / (double)s_us_n / 1000.0, (double)s_us_last / 1000.0,
               (double)s_us_max / 1000.0, (unsigned)s_us_n);
}

/* (rc2) 'fire time': where a frame's time goes, in one line (the last
   line is what a fleet line brings back - 'fleet fire time', 159
   characters at most: this one is under 150 unless two stages take 10 ms
   or more): over the window's n frames, all of it and each stage, mean /
   worst in ms (each its own worst, not one frame's) */
static void say_time(void)
{
    static const char *const k_nm[ST_N] = { "body", "flames", "sparks", "coals",
                                            "smoke", "name", "copy", "rest" };
    if (!s_us_n) {
        printf("fire time: no frame drawn in this window ('pattern fire' draws them)\n");
        return;
    }
    char b[200];
    int o = snprintf(b, sizeof(b), "fire time: n=%u ms all %.1f/%.1f",
                     (unsigned)s_us_n, (double)s_us_sum / s_us_n / 1000.0,
                     (double)s_us_max / 1000.0);
    for (int k = 0; k < ST_N && o > 0 && o < (int)sizeof(b); k++)
        o += snprintf(b + o, sizeof(b) - (size_t)o, " %s %.1f/%.1f", k_nm[k],
                      (double)s_st_sum[k] / s_us_n / 1000.0, (double)s_st_max[k] / 1000.0);
    printf("%s\n", b);
}

static void say_help(void)
{
    printf("fire                       what it shows, where from\n"
           "fire brief                 the same in one line (for the bench)\n"
           "fire time                  where a frame's time goes: each stage, ms mean/worst\n"
           "fire settings              the settings in one line\n"
           "fire one | each            one fire (the liveliest torrent) | one per live torrent\n"
           "fire rotate <5-3600>|off   step through the live torrents (each: pages)\n"
           "fire span on|off           a fire may span panels | each panel its own\n"
           "fire frame on|off          the stone furnace | fire edge to edge\n"
           "fire names on|off          names scroll at each change (off at the source:\n"
           "                           names stay off the network too)\n"
           "fire source <url>|off      poll Naomi's server here, e.g. http://10.0.0.5:8673\n"
           "fire demo [all|<name>]|off her scenarios, no server (");
    for (int i = 0; i < FIRE_DEMO_N; i++) printf("%s%s", i ? ", " : "", fire_demo_key(i));
    printf(")\n"
           "fire maxrate <MB/s>        the rate that reads as a full blaze (the source's)\n"
           "'pattern fire' shows it; 'fleet fire ...' sets every panel. docs/FIRE.md\n");
}

static int on_off(const char *a, uint8_t *out)
{
    if (a && !strcmp(a, "on")) { *out = 1; return 0; }
    if (a && !strcmp(a, "off")) { *out = 0; return 0; }
    return -1;
}

/* a source: http://host[:port][/path] - no credentials, no TLS */
static bool src_ok(const char *u, char *why, size_t wn)
{
    size_t n = strlen(u);
    if (strncmp(u, "http://", 7) != 0) {
        snprintf(why, wn, "it must start http:// (Naomi's server speaks plain HTTP)");
        return false;
    }
    if (n <= 7 || n >= sizeof(s_src)) {
        snprintf(why, wn, "a host, and under %u characters", (unsigned)sizeof(s_src));
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c <= ' ' || c >= 0x7f || c == '@' || c == '?' || c == '#') {
            snprintf(why, wn, "no spaces, credentials (@), queries or fragments");
            return false;
        }
    }
    return true;
}

int whm_fire_cmd(int argc, char **argv)
{
    if (!s_mx) whm_fire_init();
    cfg_load();
    if (argc < 2 || !strcmp(argv[1], "status")) { say_status(); return 0; }
    const char *v = argv[1], *a = argc > 2 ? argv[2] : NULL;
    uint8_t b;
    if (!strcmp(v, "help")) { say_help(); return 0; }
    if (!strcmp(v, "brief")) { say_brief(); return 0; }
    if (!strcmp(v, "time")) { say_time(); return 0; }
    if (!strcmp(v, "settings")) { say_mode(); return 0; }
    if (!strcmp(v, "one") || !strcmp(v, "each")) {
        s_cfg.mode = !strcmp(v, "each") ? FIRE_EACH : FIRE_ONE;
        whm_settings_set_u8("fire_mode", s_cfg.mode);
    } else if (!strcmp(v, "rotate")) {
        int s;
        if (a && !strcmp(a, "off")) s = 0;
        else if (a && (s = atoi(a)) >= 5 && s <= 3600) { }
        else { printf("fire rotate <5-3600>|off\n"); return 1; }
        s_cfg.rotate_s = (uint16_t)s;
        whm_settings_set_u32("fire_rot", (uint32_t)s);
    } else if (!strcmp(v, "span") || !strcmp(v, "frame") || !strcmp(v, "names")) {
        if (on_off(a, &b)) { printf("fire %s on|off\n", v); return 1; }
        if (v[0] == 's') { s_cfg.span = b; whm_settings_set_u8("fire_span", b); }
        else if (v[0] == 'f') { s_cfg.frame = b; whm_settings_set_u8("fire_frame", b); }
        else { s_cfg.names = b; whm_settings_set_u8("fire_names", b); }
    } else if (!strcmp(v, "source")) {
        if (!a) { printf("fire source http://<host>:8673 | off\n"); return 1; }
        if (!strcmp(a, "off")) {
            s_src[0] = 0;
            whm_settings_erase("fire_src");
        } else {
            char u[sizeof(s_src)], why[80];
            strlcpy(u, a, sizeof(u));
            size_t n = strlen(u);
            while (n > 7 && u[n - 1] == '/') u[--n] = 0;   /* its base */
            if (strlen(a) >= sizeof(s_src) || !src_ok(u, why, sizeof(why))) {
                printf("fire source: %s\n", strlen(a) >= sizeof(s_src)
                       ? "too long" : why);
                return 1;
            }
            strlcpy(s_src, u, sizeof(s_src));
            whm_settings_set_str("fire_src", s_src);
            poll_start();
        }
    } else if (!strcmp(v, "demo")) {
        if (!a || !strcmp(a, "all")) s_demo = -1;
        else if (!strcmp(a, "off")) s_demo = -2;
        else if (fire_demo_find(a) >= 0) s_demo = fire_demo_find(a);
        else {
            printf("fire demo: all, off, or one of:");
            for (int i = 0; i < FIRE_DEMO_N; i++)
                printf(" %s (%s)", fire_demo_key(i), fire_demo_label(i));
            printf("\n");
            return 1;
        }
        whm_settings_set_u8("fire_demo", (uint8_t)(s_demo == -2 ? 0 : s_demo == -1 ? 1
                                                   : s_demo + 2));
    } else if (!strcmp(v, "maxrate")) {
        float mb = a ? strtof(a, NULL) : 0.0f;
        if (!(mb >= 0.1f && mb <= 1000.0f)) { printf("fire maxrate <0.1-1000> (MB/s)\n"); return 1; }
        s_max_kib = (uint32_t)(mb * 1024.0f + 0.5f);
        whm_settings_set_u32("fire_max", s_max_kib);
    } else {
        printf("fire: no '%s' - 'fire help'\n", v);
        return 1;
    }
    s_us_new = true;
    say_mode();
    return 0;
}

/* lane_test.c (0.76.0-rc11) - the live lane's draw and its end, on the host.

   main/whm_media.c UNMODIFIED, compiled beside this file, on a clock this
   test owns: a 60 Hz UI loop as ui.c's P_MEDIA runs it since rc11 (poll;
   wake the lead ahead of the line; tick - the draw; flip AT the line; hold
   the splice 5.5 ms; after-present - the next frame's decode), frames put
   into the lane by whm_media_live_direct at their arrival times, a decode
   that TAKES TIME (the stub the decode calls first moves the clock).

   What it holds (the decode audit of 2026-12-01, and a bug rc11's first
   decode-ahead had and the virtual fleet showed by its counters: a frame
   due just after a line was passed over for the one after it, which was
   then decoded again on every line - three decodes a frame, none of them
   used, for a third of all casts by the luck of their anchor):
     1. THE DECODE AHEAD: every frame decoded ONCE, ahead of its line, and
        flipped ON its line (the first on or after its due) - at 10, 15, 24
        and 30 fps, for every millisecond of the due's phase against the
        60 Hz grid, at a 9 ms decode; and at 18 ms wherever that fits
        between two frames.
     2. NOTHING DECODED TWICE, ever - also where the decode cannot be ahead
        (30 fps at 18 ms; 60 fps): then on its line, as before rc11.
     3. THE END ON THE SHOW CLOCK: the lane idles 3 s after its last
        frame's DUE; a sender's end closes it at that TSF; an end is its
        cast's - a new cast that stalls across the old end is not cut
        (lane change, and the same via), and a cast that goes on cancels it.

   build + run: tools/video/run_lane_test.sh        exit 0 = all held */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "whm_media.h"
#include "freertos/FreeRTOS.h"

#define G 16667LL
#define HOLD 5500LL                    /* ui.c UI_SPLICE_HOLD_US */
static int64_t g_up, g_off = 5000000000000LL;        /* tsf = up + off */
static int64_t g_dec_us = 9000;        /* what a decode takes */
static int g_decodes;
int64_t esp_timer_get_time(void) { return g_up; }
int64_t whm_wifi_tsf_now(void) { return g_up + g_off; }
void hv_crit_enter(portMUX_TYPE *m) { (void)m; }
void hv_crit_exit(portMUX_TYPE *m) { (void)m; }
void *heap_caps_malloc(size_t n, uint32_t c) { (void)c; return malloc(n); }
size_t heap_caps_get_free_size(uint32_t c) { (void)c; return 0; }
size_t heap_caps_get_minimum_free_size(uint32_t c) { (void)c; return 0; }
size_t heap_caps_get_largest_free_block(uint32_t c) { (void)c; return 0; }
int heap_caps_register_failed_alloc_callback(void *f) { (void)f; return 0; }
static uint8_t lv[256];
const uint8_t *whm_color_levels(void) { return lv; }
void whm_color_dither64(uint8_t *p, int32_t x) { (void)p; (void)x; }
bool whm_display_levels(uint8_t out[256]) { (void)out; return false; }
static int g_shown = -1;               /* seq of the frame drawn, -1 black */
void whm_display_blit_rgb888(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *b)
{ (void)x; (void)y; (void)w; (void)h; g_shown = b[0] | b[1] << 8; }
void whm_display_clear(void) { g_shown = -1; }
bool whm_jpeg_check(const uint8_t *p, uint32_t l, uint16_t w, uint16_t h)
{ (void)p; (void)l; (void)w; (void)h; return false; }
int whm_jpeg_crop(const uint8_t *p, uint32_t l, uint16_t w, uint16_t h, int32_t x, uint8_t *d)
{ (void)p; (void)l; (void)w; (void)h; (void)x; (void)d; return -1; }
void whm_la_sound_line(void) {}
void whm_la_status_print(void) {}
int whm_la_trim_cmd(int a, char **v) { (void)a; (void)v; return 0; }
int whm_settings_get_u8(const char *k, uint8_t *v) { (void)k; (void)v; return -1; }
int whm_settings_set_u8(const char *k, uint8_t v) { (void)k; (void)v; return 0; }
int64_t whm_sync_exec_at(void) { return 0; }
const char *whm_sync_node_name(void) { return "Self"; }
int whm_sync_txbench(int n) { (void)n; return 0; }
static const char *g_pat = "walker";
bool whm_ui_pattern_active(const char **n) { if (n) *n = g_pat; return g_pat != NULL; }
int whm_ui_pattern_set(const char *n) { g_pat = strcmp(n, "media") ? "walker" : "media"; return 0; }
void whm_ui_pattern_off(void) { g_pat = NULL; }
/* the decode's first call: it takes its time here, and is counted */
static int64_t g_alt[2];               /* set: decodes take these in turn (a cut, a busy frame) */
uint8_t whm_ui_strip_idx(void)
{ g_up += g_alt[0] ? g_alt[g_decodes & 1] : g_dec_us; g_decodes++; return 0; }
int whm_wifi_rssi(void) { return -50; }

static int fails;
#define CHECK(c, ...) do { bool ok_ = (c); printf("  %s  ", ok_ ? "ok  " : "FAIL"); \
    printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

static int put(const char *via, uint32_t seq, int64_t due)
{
    uint8_t b[64 * 4];
    for (int y = 0; y < 64; y++) {
        b[4 * y] = 64; b[4 * y + 1] = seq & 255; b[4 * y + 2] = (seq >> 8) & 255; b[4 * y + 3] = 9;
    }
    return whm_media_live_direct(via, seq, WHM_LIVE_ENC_RLE, 64, 64, 0, due, b, sizeof(b));
}

typedef struct { int64_t at; int kind; const char *via; uint32_t seq; int64_t due; } ev_t;
#define MAXEV 8192
static ev_t evs[MAXEV];
static int nev, kev;
static void ev(int64_t at, int kind, const char *via, uint32_t seq, int64_t due)
{ evs[nev++] = (ev_t){ at, kind, via, seq, due }; }
static int cmp(const void *a, const void *b)
{ const ev_t *x = a, *y = b; return x->at < y->at ? -1 : x->at > y->at; }
/* what came by now (TSF): into the lane, at its own moment */
static void feed(void)
{
    int64_t now = g_up;
    while (kev < nev && evs[kev].at <= now + g_off) {
        g_up = evs[kev].at - g_off;
        if (evs[kev].kind == 1) put(evs[kev].via, evs[kev].seq, evs[kev].due);
        else whm_media_live_end(evs[kev].via, evs[kev].due);
        kev++;
    }
    g_up = now;
}

#define MAXF 2048
static int64_t flip_at[MAXF];           /* seq -> the TSF it was flipped at */
static int64_t media_on, media_off;     /* the pattern went to media / back */
static int cuts;                        /* times it went back */
static bool g_second = true;            /* the loop looks again AT the line (LANE_NO_SECOND: not) */
static bool g_hard;                     /* the walker's frame wait for the video (LANE_HARD_WAIT) */
/* the UI loop from t0 to t1 (TSF), as ui.c runs P_MEDIA since rc11 */
static void run(int64_t t0, int64_t t1)
{
    qsort(evs, nev, sizeof(ev_t), cmp);
    kev = 0;
    memset(flip_at, 0, sizeof(flip_at));
    media_on = media_off = 0;
    cuts = 0;
    g_up = t0 - g_off;
    bool was = false;
    int last = -2;
    while (g_up + g_off < t1) {
        feed();
        whm_media_poll();
        bool media = g_pat && !strcmp(g_pat, "media");
        if (media && !was && !media_on) media_on = g_up + g_off;
        if (!media && was) { media_off = g_up + g_off; cuts++; }
        was = media;
        /* the frame wait. The video's (ui_media_wait): the first line
           after now, woken the lead before it - or at once when less is
           left. The walker's (and LANE_HARD_WAIT, rc11 before the review):
           the first line the lead still reaches */
        int64_t t = g_up + g_off + (media && g_hard ? WHM_MEDIA_AHEAD_US : 0);
        int64_t line = (t / G + 1) * G;
        int64_t wake = line - (media ? WHM_MEDIA_AHEAD_US : 0) - g_off;
        if (wake > g_up) g_up = wake;
        feed();
        if (!media) continue;           /* the walker's line: nothing of ours */
        whm_media_tick(line);           /* the draw (a decode on the line moves the clock) */
        if (g_second && whm_media_line_open(line)) {       /* ui_media_draw: the line's second look */
            if (g_up + g_off < line) g_up = line - g_off;
            feed();
            whm_media_line_late(line);
        }
        if (g_up + g_off < line) g_up = line - g_off;      /* the flip AT the line */
        if (g_shown != last && g_shown >= 0 && g_shown < MAXF && !flip_at[g_shown])
            flip_at[g_shown] = g_up + g_off;
        last = g_shown;
        g_up += HOLD;                   /* the splice hold */
        feed();
        whm_media_after_present();      /* the next frame's decode */
    }
}
static void fresh(void)                 /* the lane idle, the panel on its pattern */
{
    for (int i = 0; i < 600; i++) { g_up += G; whm_media_poll(); }      /* 10 s */
    nev = 0;
}

int main(void)
{
    static const int FPS[] = { 10, 15, 24, 30, 60 };
    printf("lane_test: the decode ahead of the line\n");
    g_up = 1000000000LL;
    (void)whm_media_live_ready();
    int worst_late = 0, tot = 0, bad_once = 0, bad_ahead = 0, bad_line = 0, bad_shown = 0;
    int tight = 0, tight_online = 0, n60 = 0, dec60 = 0, shown60 = 0, late60 = 0;
    for (int di = 0; di < 2; di++) {
        g_dec_us = di ? 18000 : 9000;
        for (unsigned fi = 0; fi < sizeof(FPS) / sizeof(FPS[0]); fi++) {
            int fps = FPS[fi];
            /* whmcast's lead: 1.3 s, or what the ring's 34 slots hold less 4 */
            int64_t lead = 30000000LL / fps < 1300000 ? 30000000LL / fps : 1300000;
            for (int ph = 0; ph < 17; ph++) {
                fresh();
                whm_media_stats_t s0, s1;
                int n = fps * 2;                         /* 2 s of frames */
                int64_t t0 = ((g_up + g_off) / G + 2) * G;
                int64_t anchor = t0 + lead + ph * 1000;
                for (int k = 0; k < n; k++) {
                    int64_t due = anchor + (int64_t)k * 1000000 / fps;
                    ev(due - lead, 1, "One", (uint32_t)(k + 1), due);
                }
                whm_media_stats(&s0);
                g_decodes = 0;
                run(t0, anchor + 2000000 + 300000);
                whm_media_stats(&s1);
                int shown = (int)(s1.frames_shown - s0.frames_shown);
                int ahead = (int)(s1.dec_ahead - s0.dec_ahead);
                /* does a decode always fit between a flip and the next
                   frame's draw? (the lines between two frames, at least;
                   the hold after the flip; the draw's lead; the panel's
                   own margin: a third more than the last decode, 1.5 ms) */
                int64_t lines = (1000000 / fps + 100) / G;   /* 30 fps: 2, not 1.99998 */
                bool fits = lines * G - HOLD - WHM_MEDIA_AHEAD_US >= g_dec_us * 4 / 3 + 1500;
                int late_max = 0;
                for (int k = 0; k < n; k++) {
                    int64_t due = anchor + (int64_t)k * 1000000 / fps;
                    int64_t line = (due + G - 1) / G * G;
                    int late = flip_at[k + 1] ? (int)(flip_at[k + 1] - line) : 0;
                    if (late > late_max) late_max = late;
                }
                if (getenv("LANE_V"))
                    printf("dec %2lld ms fps %2d phase %2d: %d frames, %d shown, %d ahead, %d "
                           "decodes, fits %d, latest %d us\n", (long long)g_dec_us / 1000, fps, ph,
                           n, shown, ahead, g_decodes, fits, late_max);
                if (fps == 60) {
                    n60 += n; dec60 += g_decodes; shown60 += shown;
                    if (!di && (shown != n || late_max > late60)) late60 = shown != n ? 999999 : late_max;
                    continue;
                }
                tot++;
                if (g_decodes != n) bad_once++;          /* each frame decoded once */
                if (shown != n) bad_shown++;
                if (fits) {
                    if (ahead != n) bad_ahead++;
                    if (late_max != 0) bad_line++;
                } else {
                    tight++;
                    tight_online += shown - ahead;
                    if (late_max > worst_late) worst_late = late_max;
                }
            }
        }
    }
    CHECK(bad_shown == 0, "every frame shown: 10, 15, 24 and 30 fps, each at 17 phases of its due "
          "against the 60 Hz grid (0..16 ms), a decode of 9 and of 18 ms (%d casts)", tot);
    CHECK(bad_once == 0, "every frame decoded ONCE - none decoded for nothing (%d casts with a "
          "frame decoded twice or never)", bad_once);
    CHECK(bad_ahead == 0 && bad_line == 0 && tot - tight >= 100, "where a decode fits between two "
          "frames (%d of the casts: all but 24 and 30 fps at an 18 ms decode), every frame is "
          "decoded ahead and flipped ON its line - the first on or after its due (%d casts not all "
          "ahead, %d with a frame off its line)", tot - tight, bad_ahead, bad_line);
    CHECK(tight == 34 && tight_online > 0 && worst_late <= 18000 - WHM_MEDIA_AHEAD_US + 1000,
          "where it does not always fit (24 and 30 fps at an 18 ms decode: %d casts) a frame is "
          "decoded on its line when the time is short - begun the lead ahead of it, so late by "
          "its decode less the lead at most (%d such frames, the latest flip %.1f ms after its "
          "line; until rc11 every frame a whole decode late)", tight, tight_online,
          worst_late / 1000.0);
    CHECK(dec60 <= n60 && shown60 * 3 >= n60 && late60 <= 9000 - WHM_MEDIA_AHEAD_US + 1000,
          "60 fps (past the lane's 30): no frame decoded twice either (%d decodes for %d frames, "
          "%d shown); at a 9 ms decode every frame shown, %.1f ms after its line at most",
          dec60, n60, shown60, late60 / 1000.0);

    printf("lane_test: a decode ahead that runs long\n");
    {   /* the decodes take two times in turn (a cut; a busy frame among
           plain ones; the task held off its core): the time a decode ahead
           will take is a guess from the last one. The review of 2026-12-01
           (F2): with the walker's frame wait a decode that ran into the
           next line's lead skipped that line - its own frame's - and the
           frame was dropped: 30 fps at 6 and 20 ms showed every other
           frame. Now every frame is shown: on its line, or - the decode
           past the line itself - on the next */
        static const int64_t ALT[][3] = {       /* fps, the two decode times (us) */
            { 30, 6000, 20000 }, { 30, 8000, 21000 }, { 30, 8000, 18000 }, { 24, 8000, 21000 },
            { 20, 10000, 40000 }, { 15, 10000, 60000 }, { 20, 4000, 30000 }, { 10, 5000, 70000 } };
        int bad = 0, casts = 0, frames = 0, late_n = 0, missed = 0, worst = 0;
        if (getenv("LANE_HARD_WAIT")) g_hard = true;
        for (unsigned i = 0; i < sizeof(ALT) / sizeof(ALT[0]); i++) {
            for (int ph = 0; ph < 17; ph += 4) {
                int fps = (int)ALT[i][0], n = fps * 4;
                g_alt[0] = ALT[i][1]; g_alt[1] = ALT[i][2];
                fresh();
                whm_media_stats_t s0, s1;
                int64_t lead = 1000000, t0 = ((g_up + g_off) / G + 2) * G;
                int64_t anchor = t0 + lead + ph * 1000;
                for (int k = 0; k < n; k++)
                    ev(anchor + (int64_t)k * 1000000 / fps - lead, 1, "One", (uint32_t)(k + 1),
                       anchor + (int64_t)k * 1000000 / fps);
                whm_media_stats(&s0);
                g_decodes = 0;
                run(t0, anchor + 4000000 + 300000);
                whm_media_stats(&s1);
                casts++;
                frames += n;
                missed += (int)(s1.line_missed - s0.line_missed);
                /* a frame's decode is longer than the frames' interval (15
                   fps at 60 ms is not; 10 fps at 70 is not): every one shown */
                bool all = ALT[i][2] + HOLD + 2000 < 1000000 / fps;
                int shown = (int)(s1.frames_shown - s0.frames_shown);
                if (all ? shown != n : shown * 10 < n * 9) bad++;
                for (int k = 0; k < n; k++) {
                    int64_t due = anchor + (int64_t)k * 1000000 / fps, line = (due + G - 1) / G * G;
                    if (!flip_at[k + 1]) continue;
                    int late = (int)(flip_at[k + 1] - line);
                    if (late > 500) late_n++;
                    if (late > worst) worst = late;
                    if (late > ALT[i][2] + 1000) bad++;          /* never later than rc10's own decode */
                }
                if (getenv("LANE_V"))
                    printf("alt fps %d %lld/%lld ms phase %d: %d frames, %d shown, %d decodes\n", fps,
                           (long long)ALT[i][1] / 1000, (long long)ALT[i][2] / 1000, ph, n, shown,
                           g_decodes);
            }
        }
        g_alt[0] = g_alt[1] = 0;
        CHECK(bad == 0 && casts == 40 && missed * 10 < frames, "decodes of two lengths in turn (6/20, 8/21, 8/18 ms at 30 "
              "fps, 8/21 at 24, 10/40 and 4/30 at 20, 10/60 at 15, 5/70 at 10; %d casts, %d "
              "frames): every frame shown, none later than its own decode after its line - as rc10 "
              "showed them (%d casts not; %d frames flipped after their line, the latest %.1f ms; "
              "%d shown a line late, their decode ahead past the line itself - under a tenth: a "
              "decode that only ran into the line's lead is drawn ON it)", casts, frames, bad,
              late_n, worst / 1000.0, missed);
    }

    printf("lane_test: the line's second look\n");
    if (getenv("LANE_NO_SECOND")) g_second = false;
    {   /* frames complete 1..7 ms before their line - inside the draw's lead:
           rc10 (which looked AT the line) drew them; so must rc11 */
        int bad = 0, n = 0, late_max = 0;
        whm_media_stats_t s0, s1;
        g_dec_us = 9000;
        whm_media_stats(&s0);
        for (int x = 1; x <= 7; x++) {
            for (int ph = 0; ph < 3; ph++) {         /* the due on its line, 5 and 12 ms before it */
                fresh();
                int64_t t0 = ((g_up + g_off) / G + 2) * G;
                ev(t0 + 30 * G, 1, "One", 99, t0 + 54 * G);      /* the cast's first: the panel on media */
                for (int k = 0; k < 12; k++) {
                    int64_t line = t0 + (60 + 6 * k) * G;        /* 10 fps */
                    ev(line - x * 1000, 1, "One", (uint32_t)(k + 1), line - (ph == 0 ? 0 : ph == 1 ? 5000 : 12000));
                }
                run(t0, t0 + (60 + 6 * 12) * G + 300000);
                for (int k = 0; k < 12; k++) {
                    int64_t line = t0 + (60 + 6 * k) * G;
                    n++;
                    if (!flip_at[k + 1]) { bad++; continue; }
                    int late = (int)(flip_at[k + 1] - line);
                    if (late < 0 || late > 9000 + 500) bad++;
                    if (late > late_max) late_max = late;
                }
            }
        }
        whm_media_stats(&s1);
        CHECK(bad == 0 && (int)(s1.line_late - s0.line_late) == n,
              "a frame complete 1-7 ms before its line (inside the draw's 8 ms lead: a fan-out's "
              "last fragment, a record after a hold) is drawn ON that line, decoded on it as rc10 "
              "decoded every frame - not passed over (%d of %d not, the latest flip %.1f ms after "
              "its line; the panel counts %d taken by the second look)", bad, n, late_max / 1000.0,
              (int)(s1.line_late - s0.line_late));
    }

    printf("lane_test: the end on the show clock\n");
    g_dec_us = 9000;
    {   /* 1: no end said - the lane idles 3 s after the last frame's DUE */
        fresh();
        int64_t t0 = ((g_up + g_off) / G + 2) * G, a = t0 + 1300000;
        for (int k = 0; k < 20; k++) ev(a + k * 66667 - 1300000, 1, "One", k + 1, a + k * 66667);
        int64_t last = a + 19 * 66667;
        run(t0, last + 5000000);
        CHECK(cuts == 1 && media_off >= last + 3000000 && media_off <= last + 3000000 + 2 * G,
              "no end said: the pattern comes back 3 s after the last frame's DUE (%.0f ms after "
              "it) - until rc11 3 s after it ARRIVED (here 1.3 s sooner)",
              (media_off - last) / 1000.0);
    }
    {   /* 2: the same frames arriving at other moments: the same end */
        fresh();
        int64_t t0 = ((g_up + g_off) / G + 2) * G, a = t0 + 1300000;
        for (int k = 0; k < 20; k++)      /* this panel's came 0.9 s later (a held link) */
            ev(a + k * 66667 - 400000, 1, "One", k + 1, a + k * 66667);
        int64_t last = a + 19 * 66667;
        run(t0, last + 5000000);
        CHECK(cuts == 1 && media_off >= last + 3000000 && media_off <= last + 3000000 + 2 * G,
              "...and a panel whose frames came 0.9 s later ends at the same instant (%.0f ms "
              "after the last due)", (media_off - last) / 1000.0);
    }
    {   /* 3: the sender's end */
        fresh();
        int64_t t0 = ((g_up + g_off) / G + 2) * G, a = t0 + 1300000;
        for (int k = 0; k < 20; k++) ev(a + k * 66667 - 1300000, 1, "One", k + 1, a + k * 66667);
        int64_t last = a + 19 * 66667, end = last + 66667;
        ev(last - 1300000 + 1000, 2, "One", 0, end);
        run(t0, last + 5000000);
        CHECK(cuts == 1 && media_off >= end && media_off <= end + 2 * G && flip_at[20] != 0,
              "the sender's end (the stream's last record): the pattern comes back at that TSF "
              "(%.1f ms after it), the last frame shown", (media_off - end) / 1000.0);
    }
    {   /* 4: an end, and the cast goes on (frames after the end record) */
        fresh();
        int64_t t0 = ((g_up + g_off) / G + 2) * G, a = t0 + 1300000;
        for (int k = 0; k < 40; k++) ev(a + k * 66667 - 1300000, 1, "One", k + 1, a + k * 66667);
        ev(a + 19 * 66667 - 1300000 + 1000, 2, "One", 0, a + 20 * 66667);
        int64_t last = a + 39 * 66667;
        run(t0, last + 5000000);
        CHECK(cuts == 1 && media_off >= last + 3000000 && flip_at[40] != 0,
              "an end, then more frames (the next cast began at once): the end said before is "
              "not theirs - every frame shown, the pattern back 3 s after the last");
    }
    {   /* 5: a new sender takes the lane and stalls across the old end */
        fresh();
        int64_t t0 = ((g_up + g_off) / G + 2) * G, a = t0 + 1300000;
        for (int k = 0; k < 20; k++) ev(a + k * 66667 - 1300000, 1, "Bee", k + 1, a + k * 66667);
        int64_t last = a + 19 * 66667, end = last + 50000;
        ev(last - 1300000 + 1000, 2, "Bee", 0, end);
        /* Ant (a lower name: it may take the lane) with 400 ms dues, 8
           frames before Bee's end, then nothing for 1.2 s, then on */
        int64_t b = end - 600000;
        for (int k = 0; k < 8; k++) ev(b + k * 66667 - 400000, 1, "Ant", 100 + k, b + k * 66667);
        int64_t c = b + 8 * 66667 + 1200000;
        for (int k = 0; k < 20; k++) ev(c + k * 66667 - 400000, 1, "Ant", 200 + k, c + k * 66667);
        run(t0, c + 20 * 66667 + 4500000);
        CHECK(cuts == 1 && media_off >= c + 19 * 66667 + 3000000,
              "a new sender takes the lane and stalls 1.2 s across the old cast's end: it is NOT "
              "cut there (the audit's simulation: rc11's first end rule went back to the pattern "
              "for 0.7 s and blamed the new sender) - %d return%s to the pattern, at its own end",
              cuts, cuts == 1 ? "" : "s");
    }
    {   /* 6: the same, one via for both casts */
        fresh();
        int64_t t0 = ((g_up + g_off) / G + 2) * G, a = t0 + 1300000;
        for (int k = 0; k < 20; k++) ev(a + k * 66667 - 1300000, 1, "One", k + 1, a + k * 66667);
        int64_t last = a + 19 * 66667, end = last + 50000;
        ev(last - 1300000 + 1000, 2, "One", 0, end);
        int64_t b = end - 600000 + 700000;       /* the next cast's first dues: after the end */
        for (int k = 0; k < 8; k++) ev(end - 500000 + k * 1000, 1, "One", 100 + k, b + k * 66667);
        int64_t c = b + 8 * 66667 + 1200000;
        for (int k = 0; k < 20; k++) ev(c + k * 66667 - 400000, 1, "One", 200 + k, c + k * 66667);
        run(t0, c + 20 * 66667 + 4500000);
        CHECK(cuts == 1 && media_off >= c + 19 * 66667 + 3000000,
              "...and the next cast on the same lane, begun before the old end's TSF: not cut "
              "at it (%d return%s to the pattern)", cuts, cuts == 1 ? "" : "s");
    }
    printf("LANE: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails ? 1 : 0;
}

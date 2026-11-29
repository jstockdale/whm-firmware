/* WALKER TWO-PANEL HARNESS (0.74.0 release gate; three panels: rc7).
 *
 * Two panels - or three (the THREE-* scenarios, 0.74.2-rc7: the middle
 * panel takes him from each side and hands him to each) - each the REAL
 * main/ui.c (tools/walker/unit.c, renamed to u0_/u1_/u2_ by
 * run_walker_harness.sh), on one shared TSF timeline. All
 * render the 60 fps grid like the firmware's ui_frame_wait_div; every
 * packet the walker sends (keyframes 9, camera 10, inputs 11, oracle 16)
 * crosses a simulated Wi-Fi - plain LAN, or an AP that holds broadcasts
 * until the next DTIM beacon (a phone in power save on the same network:
 * 0..307 ms), with or without loss - and lands in every other panel's
 * real rx handler (each its own copy, its own delay and its own loss).
 *
 * The question it answers is the owner's: "do our pixels stay drawn in
 * sync across units?" After every grid line both panels have drawn, it
 * compares what each DREW: the camera column (lroundf of the camera) and
 * the walker's pose. A lockstep frame is one where they agree exactly.
 *
 * PIXEL-PERFECT (0.74.1): each panel draws into a real 64x64 framebuffer,
 * cleared to a sentinel colour first (a pixel left unpainted shows the
 * previous screen on the glass - the page dots over the walker). Every
 * Nth grid line the process forks and, in the child, panel A draws strip
 * 1 from ITS OWN state at the same grid line: that image must equal what
 * panel B actually drew, pixel for pixel - and B drawing strip 0 must
 * equal A's (three panels: every panel draws each other panel's strip).
 * Any per-panel state the picture depends on (its own clocks,
 * its own wall time, its own caches) shows up as a pixel difference.
 *
 * First, FRAMEWAIT: the real ui_frame_wait_div (every screen's frame
 * waits there) on a scripted clock - steady, link drop mid-wait, link
 * back, AP reboot mid-wait. It must return grid lines on time and never
 * spin (FS-3).
 *
 * usage: walker [seconds]   (prints one line per scenario x seed)
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <sys/wait.h>
#include <unistd.h>
#include "hx.h"

#define NU 3     /* panels built (run_walker_harness.sh): u0_, u1_, u2_ */

/* the panels (renamed copies of the same firmware) */
#define DECL(U)                                                              \
    void u##U##_hx_setup(int idx, int n);                                    \
    void u##U##_hx_frame(int64_t t);                                         \
    void u##U##_hx_state(hx_state_t *o);                                     \
    int64_t u##U##_hx_frame_wait(int div);                                   \
    void u##U##_whm_ui_wkb_rx(uint8_t, float, int8_t, uint8_t, int8_t,       \
                              uint16_t, uint32_t, int64_t, float, float,     \
                              float, float, int8_t, uint8_t, uint8_t,        \
                              uint8_t);                                      \
    void u##U##_whm_ui_walk_input_rx(uint8_t, uint32_t, float);              \
    void u##U##_whm_ui_oracle_rx(uint32_t, uint8_t, uint64_t, uint16_t);     \
    uint32_t u##U##_whm_ui_walk_step(void);                                  \
    DECL_IN(U)                                                               \
    int u##U##_whm_ui_pattern_set(const char *name);                        \
    void u##U##_whm_ui_nye_join(const char *, const char *, int, int64_t);  \
    /* weak: an older tree (0.74.1 and before) has no fleet sky clock - */ \
    /* the harness still builds against it, to watch it fail */            \
    void u##U##_whm_ui_sky_offset(int64_t) __attribute__((weak));            \
    void u##U##_whm_ui_sky_tz(int) __attribute__((weak));                    \
    void u##U##_hx_render_as(int idx, int64_t t);                            \
    void u##U##_whm_ui_walk_speed(float v);                                  \
    void u##U##_whm_ui_mx_net(uint8_t) __attribute__((weak));                \
    void u##U##_whm_ui_walk_seen(void) __attribute__((weak));
#if WK_V3            /* 0.74.2: windowed inputs, the WORLD packet */
#define DECL_IN(U)                                                           \
    void u##U##_whm_ui_walk_input_rx2(uint8_t, int64_t, uint32_t, float);    \
    uint32_t u##U##_whm_ui_walk_send(uint8_t, float);                        \
    void u##U##_whm_ui_world_rx(int64_t, uint8_t, uint16_t, const void *,    \
                                uint16_t);
#else
#define DECL_IN(U)                                                           \
    int u##U##_whm_sync_walk_input_send(uint8_t, uint32_t, float);
#endif
DECL(0)
DECL(1)
DECL(2)
#if CAM_V2
void u0_whm_ui_cam_set(int64_t, uint32_t, float);
void u1_whm_ui_cam_set(int64_t, uint32_t, float);
void u2_whm_ui_cam_set(int64_t, uint32_t, float);
#else
void u0_whm_ui_cam_set(float);
void u1_whm_ui_cam_set(float);
void u2_whm_ui_cam_set(float);
#endif

/* (rc7) each panel's copy, by unit - the run loop and the network call a
   panel through this, for two panels or three */
typedef struct {
    void (*setup)(int, int);
    void (*frame)(int64_t);
    void (*state)(hx_state_t *);
    void (*wkb_rx)(uint8_t, float, int8_t, uint8_t, int8_t, uint16_t,
                   uint32_t, int64_t, float, float, float, float, int8_t,
                   uint8_t, uint8_t, uint8_t);
    void (*walk_input_rx)(uint8_t, uint32_t, float);
    void (*oracle_rx)(uint32_t, uint8_t, uint64_t, uint16_t);
    uint32_t (*walk_step)(void);
    int (*pattern_set)(const char *);
    void (*nye_join)(const char *, const char *, int, int64_t);
    void (*sky_offset)(int64_t);            /* weak: NULL in an old tree */
    void (*sky_tz)(int);                    /* weak */
    void (*render_as)(int, int64_t);
    void (*walk_speed)(float);
    void (*mx_net)(uint8_t);                /* weak */
    void (*walk_seen)(void);                /* weak */
#if CAM_V2
    void (*cam_set)(int64_t, uint32_t, float);
#else
    void (*cam_set)(float);
#endif
#if WK_V3
    void (*walk_input_rx2)(uint8_t, int64_t, uint32_t, float);
    uint32_t (*walk_send)(uint8_t, float);
    void (*world_rx)(int64_t, uint8_t, uint16_t, const void *, uint16_t);
#else
    int (*walk_input_send)(uint8_t, uint32_t, float);
#endif
} ufn_t;
#if WK_V3
#define UFN_IN(U) u##U##_whm_ui_walk_input_rx2, u##U##_whm_ui_walk_send,       \
                  u##U##_whm_ui_world_rx
#else
#define UFN_IN(U) u##U##_whm_sync_walk_input_send
#endif
#define UFN(U) { u##U##_hx_setup, u##U##_hx_frame, u##U##_hx_state,           \
    u##U##_whm_ui_wkb_rx, u##U##_whm_ui_walk_input_rx,                        \
    u##U##_whm_ui_oracle_rx, u##U##_whm_ui_walk_step,                         \
    u##U##_whm_ui_pattern_set, u##U##_whm_ui_nye_join,                        \
    u##U##_whm_ui_sky_offset, u##U##_whm_ui_sky_tz, u##U##_hx_render_as,      \
    u##U##_whm_ui_walk_speed, u##U##_whm_ui_mx_net, u##U##_whm_ui_walk_seen,  \
    u##U##_whm_ui_cam_set, UFN_IN(U) }
static const ufn_t UF[NU] = { UFN(0), UFN(1), UFN(2) };

/* ---- the world clock ------------------------------------------------ */
static int64_t g_now;           /* true time, on the TSF timeline (us) */
static int64_t g_t0;
static int64_t g_tsf_off[NU] = { 2, -3, 1 };  /* TSF read error per unit */
static int64_t g_up0[NU] = { 41000000, 977000000, 512000000 };  /* boots */
#define DAY0 1795824000LL               /* 2026-11-28 00:00 UTC (TZ=UTC) */
static int64_t g_wall0 = (DAY0 + 9 * 3600 + 40 * 60) * 1000000LL;
static int64_t g_wall_off[NU];           /* each panel's own SNTP error */
static int g_n = 2;                      /* panels in this run (rc7: 2-3) */
static int g_unit = -1;          /* the panel currently executing */

/* the frame-wait test (FS-3) scripts the TSF: 0 = shared, 1 = link down
   (esp_wifi_get_tsf_time reads 0), 2 = the AP rebooted (TSF restarted) */
static int g_tsf_mode;
static int64_t g_tsf_reboot;          /* true time of the AP's reboot */
static int g_fw_test;                 /* delays move time only here */
static long g_fw_delays;
static int g_flip_at = -1, g_flip_to;  /* change mode after N delays */
static int64_t g_flip_t = -1;          /* ... or at this true time (#7: a
                                          nap is one long step - the clock
                                          can go in the middle of it) */
static jmp_buf g_fw_jail;

static int64_t g_tsf_frz;             /* mode 3: the TSF stopped here */
int64_t hx_tsf(int u)
{
    if (g_tsf_mode == 1) return 0;
    if (g_tsf_mode == 2) return g_now - g_tsf_reboot + 5000000;
    if (g_tsf_mode == 3) return g_tsf_frz;
    return g_now + g_tsf_off[u];
}

/* the waits' time, spun (the core held) and slept (the core free) - the
   0.74.2 review's #7: a wait under a tick spun the whole of it */
static int64_t g_spun, g_slept;
static void fw_step(int64_t us)
{
    if (g_flip_t >= 0 && g_now + us >= g_flip_t) {
        int64_t keep = g_now;
        g_now = g_flip_t;                  /* the moment the clock goes */
        if (g_flip_to == 3) g_tsf_frz = hx_tsf(0);
        g_tsf_mode = g_flip_to;
        g_now = keep;
        g_flip_t = -1;
    }
    g_now += us;
    if (++g_fw_delays == g_flip_at) {
        if (g_flip_to == 3) g_tsf_frz = hx_tsf(0);
        g_tsf_mode = g_flip_to;
    }
    if (g_fw_delays > 2000000) longjmp(g_fw_jail, 1);   /* ~400 s spun */
}
void hx_delay(int u, int64_t us)
{
    (void)u;
    if (!g_fw_test) return;
    g_spun += us;
    fw_step(us);
}
void hx_sleep(int u, int64_t us)
{
    (void)u;
    if (!g_fw_test) return;
    g_slept += us;
    fw_step(us);
}
int64_t hx_uptime(int u) { return g_now - g_t0 + g_up0[u]; }
int64_t hx_wall_us(int u) { return g_wall0 + (g_now - g_t0) + g_wall_off[u]; }
int hx_is_conductor(int u) { return u == 0; }
/* a fleet line running on a unit's fleet_exec task (the speed scenario) */
static int64_t g_exec_dl[NU];
static int g_exec_every[NU];
int64_t hx_exec_deadline(int u) { return u >= 0 && u < NU ? g_exec_dl[u] : 0; }
int hx_exec_every(int u) { return u >= 0 && u < NU ? g_exec_every[u] : 0; }
static int g_census;                   /* census mode: no network at all */
void hx_census_clock(int64_t t) { g_now = t; }

/* ---- logging: count what the panels confess ------------------------ */
static struct {
    long snap, odiv, camsnap, storm, handoff, seize, adopt, reentry,
         unexpected, lines;
} g_c[NU];
static long g_ho[NU][NU];      /* (rc7) hand-offs: [the owner][to strip] */
static int g_verbose;
static int g_seen_print;          /* HX_SEEN: print the panels' walk stats */
static char g_unexp[256];
/* inputs: the first ~latency after one is NOT expected to be in step -
   the other panel cannot apply what has not reached it yet (B-11: it
   applies on arrival, then the owner's keyframes heal the rest) */
#define INPUT_HEAL_US 1500000
/* (0.75.0) a strict run's heal: an input stamped one frame ahead (ui.c,
   WK_INPUT_LEAD_US) can reach another panel after that panel drew the
   step - it re-runs from the step (the rollback) and draws the right pose
   at its next frame. A strict run allows that, and nothing after it: no
   difference later than STRICT_HEAL_US after an input */
#define STRICT_HEAL_US 100000
/* (0.75.0) the input law: 'walk lat' median, ms (the owner: "33ms instead
   of 25ms is fine") */
#define HX_INPUT_LAW_MS 33.0
/* ... and no input later than the design's bound: its step starts 10-43
   ms after it (WK_INPUT_LEAD_US, then up to a step), the frame that runs
   the step wakes 8 ms before the first line at or after that (a line every
   16.667 ms) and up to 0.3 ms late: under 52 ms */
#define HX_INPUT_MAX_MS 52.0
static int64_t g_last_input = INT64_MIN / 2;
static long g_snap_outside;
/* THE FRAME DRAWN AHEAD (0.74.2's FS-5, modelled in 0.75.0): a panel's walker
   frame for grid line G runs UI_AHEAD_US before G (ui_frame_wait_ex wakes
   that early, draws, and flips at G). Until 0.75.0 this harness ran it just
   after G - 8 ms more for an input to reach the other panel than a panel
   gives it. The gates check this equals main/ui.c's UI_AHEAD_US */
#if HX_FS5
#define HX_AHEAD_US 8000LL
#else
#define HX_AHEAD_US 0LL
#endif
/* (0.75.0) 'walk lat' as a panel measures it (sync.c whm_sync_lat_apply):
   from the input's send to the frame that applies it at its step, on the
   panel that sent it; and to the glass (the line that frame flips at) */
static int64_t g_lat_t0[NU];
static int64_t g_frame_line;           /* the line of the frame running */
static double g_lat_ms[4096], g_glass_ms[4096];
static int g_nlat;
void hx_lat_apply(int u)
{
    if (u < 0 || u >= NU || !g_lat_t0[u]) return;
    if (g_nlat < 4096) {
        g_lat_ms[g_nlat] = (g_now - g_lat_t0[u]) / 1000.0;
        g_glass_ms[g_nlat] = (g_frame_line - g_lat_t0[u]) / 1000.0;
        g_nlat++;
    }
    g_lat_t0[u] = 0;                   /* sync.c: the first apply clears */
}
/* an input's phase in the frame: its own stream (splitmix64), so the net's
   draws are the ones they always were */
static double in_phase(uint64_t seed, int i)
{
    uint64_t x = (seed + 1) * 0xD1B54A32D192ED03ull + (uint64_t)(i + 1) *
                 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    x ^= x >> 31;
    return (double)(x >> 11) / 9007199254740992.0;
}
static int dbl_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

void hx_log(int u, const char *l)
{
    g_c[u].lines++;
    if (strstr(l, "at-step SNAP")) {
        g_c[u].snap++;
        if (g_now - g_last_input > INPUT_HEAL_US) g_snap_outside++;
    }
    if (strstr(l, "ORACLE DIVERGENCE")) g_c[u].odiv++;
    if (strstr(l, "CAM SNAP")) g_c[u].camsnap++;
    if (strstr(l, "snap storm")) g_c[u].storm++;
    if (strstr(l, "handoff ->")) {
        g_c[u].handoff++;
        const char *to = strstr(l, "handoff -> strip ");
        int ns = to ? atoi(to + 17) : -1;
        if (ns >= 0 && ns < NU) g_ho[u][ns]++;
    }
    if (strstr(l, "seizing")) g_c[u].seize++;
    if (strstr(l, "adopted - I own")) g_c[u].adopt++;
    if (strstr(l, "re-entry")) g_c[u].reentry++;
    if (g_seen_print || (g_verbose && (strstr(l, "walker") || strstr(l, "[W]") ||
                                       strstr(l, "[P]"))))
        printf("  [%c %+9.3fs] %s%s", 'A' + u, (g_now - g_t0) / 1e6, l,
               l[0] && l[strlen(l) - 1] == '\n' ? "" : "\n");
}

void hx_unexpected(int u, const char *sym)
{
    g_c[u].unexpected++;
    if (!strstr(g_unexp, sym) && strlen(g_unexp) + strlen(sym) + 2 <
                                     sizeof(g_unexp)) {
        strcat(g_unexp, sym);
        strcat(g_unexp, " ");
    }
}

/* ---- the glass: one framebuffer per panel --------------------------- */
static uint8_t g_fb[NU][64][64][3];       /* being drawn                 */
static uint8_t g_fb_real[NU][64][64][3];  /* what each panel last showed */
#define SEN_R 253
#define SEN_G 3
#define SEN_B 251                          /* no walker colour is this    */

/* THE DIRECT WRITE'S PLANES (HX_DIRECT, 0.74.2-rc5): the walker writes
   pixels straight into the driver's bit planes (main/display_hal.h). Here
   each panel gets planes in the driver's layout - 32 rows, 8 planes of 64
   words, bits 0-2 the upper half's R G B, 3-5 the lower's - and an
   identity gamma table, so they hold the exact 8-bit colour. In this mode
   the planes are the glass: every write the stubs take (set_pixel, the
   fills, the sentinel) goes into them as well, in order with the direct
   writes, and after each frame the glass is read back out of them. */
static int g_direct;
static uint16_t g_planes[NU][32 * 8 * 64];
static uint32_t g_spread[256];
int hx_direct_on(void) { return g_direct; }
uint16_t *hx_direct_buf(int u) { return g_planes[u]; }
const uint32_t *hx_direct_spread(void) { return g_spread; }
static void pl_init(void)
{
    for (int v = 0; v < 256; v++) {
        uint32_t s = 0;
        for (int k = 0; k < 8; k++)
            if (v & (1 << k)) s |= 1u << (4 * k);
        g_spread[v] = s;
    }
    for (size_t i = 0; i < sizeof(g_planes) / 2; i++)   /* control bits */
        ((uint16_t *)g_planes)[i] = (uint16_t)(0xA5C0u ^ (i * 0x40u));
}
static void pl_put(int u, int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    int sh = y >= 32 ? 3 : 0;
    uint16_t keep = (uint16_t)~(7u << sh);
    uint16_t *p = &g_planes[u][(y & 31) * 512 + x];
    for (int k = 0; k < 8; k++) {
        unsigned bits = ((r >> k) & 1u) | (((g >> k) & 1u) << 1) |
                        (((b >> k) & 1u) << 2);
        p[k * 64] = (uint16_t)((p[k * 64] & keep) | (bits << sh));
    }
}
static void pl_settle(int u)                 /* the planes -> the glass */
{
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            const uint16_t *p = &g_planes[u][(y & 31) * 512 + x];
            int sh = y >= 32 ? 3 : 0;
            unsigned r = 0, g = 0, b = 0;
            for (int k = 0; k < 8; k++) {
                unsigned w = (unsigned)(p[k * 64] >> sh);
                r |= (w & 1u) << k;
                g |= ((w >> 1) & 1u) << k;
                b |= ((w >> 2) & 1u) << k;
            }
            g_fb[u][y][x][0] = (uint8_t)r;
            g_fb[u][y][x][1] = (uint8_t)g;
            g_fb[u][y][x][2] = (uint8_t)b;
        }
}

void hx_pixel(int u, int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    if (x < 0 || x > 63 || y < 0 || y > 63) return;
    g_fb[u][y][x][0] = r; g_fb[u][y][x][1] = g; g_fb[u][y][x][2] = b;
    if (g_direct) pl_put(u, x, y, r, g, b);
}

static void fb_sentinel(int u)
{
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            g_fb[u][y][x][0] = SEN_R; g_fb[u][y][x][1] = SEN_G;
            g_fb[u][y][x][2] = SEN_B;
            if (g_direct) pl_put(u, x, y, SEN_R, SEN_G, SEN_B);
        }
}

static int fb_unpainted(int u, int *fx, int *fy)
{
    int n = 0;
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
            if (g_fb[u][y][x][0] == SEN_R && g_fb[u][y][x][1] == SEN_G &&
                g_fb[u][y][x][2] == SEN_B) {
                if (!n) { *fx = x; *fy = y; }
                n++;
            }
    return n;
}

static int fb_diff(const uint8_t a[64][64][3], const uint8_t b[64][64][3],
                   int *fx, int *fy)
{
    int n = 0;
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
            if (memcmp(a[y][x], b[y][x], 3) != 0) {
                if (!n) { *fx = x; *fy = y; }
                n++;
            }
    return n;
}

/* ---- the network ---------------------------------------------------- */
typedef struct {
    int64_t at;
    int from, to, type;
    union { hx_kf_t kf; hx_cam_t cam; hx_in_t in; hx_or_t orc; hx_nye_t nye;
            hx_wld_t wld; } p;
} pkt_t;
#define QN 4096
static pkt_t g_q[QN];
static int g_qn;
static int g_net;               /* 0 LAN, 1 DTIM, 2 DTIM + 10% loss,
                                   3 FAST, 4 FAST + loss (below) */
static uint64_t g_rng;
static long g_sent, g_lost;
static double rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (double)(g_rng >> 11) / 9007199254740992.0;
}

static void net_enqueue(int u, int v, int type, const void *p, int len,
                        int64_t at)
{
    if (g_qn >= QN) { fprintf(stderr, "queue full\n"); exit(2); }
    pkt_t *k = &g_q[g_qn++];
    k->at = at; k->from = u; k->to = v; k->type = type;
    memcpy(&k->p, p, (size_t)len);
}
static int64_t at_lan(int64_t sent) { return sent + 1000 + (int64_t)(rnd() * 3000.0); }
static int64_t at_dtim(int64_t sent)         /* the AP holds it for the DTIM */
{
    const int64_t dtim = 307200;
    int64_t up = sent + 1000;
    return ((up - g_t0 + dtim - 1) / dtim) * dtim + g_t0 + 500 +
           (int64_t)(rnd() * 2500.0);
}

/* FAST (3, 4): the owner's AP with 0.74.2's fast path (sync.c send_fast):
   walker inputs (11) and WORLDs (18) go to the peer by unicast - the link
   rate, at once, the MAC retrying - plus one broadcast copy the AP holds
   for the DTIM; keyframes (9) by unicast, a broadcast copy one time in
   30; the camera mark (10), the oracle (16) and the NYE beacon by
   broadcast as before. Loss (4): 10% of broadcasts, 1% of unicasts (MAC
   retries make unicast loss rare). tools/gates checks sync.c keeps
   exactly these types on the fast path. Three panels (rc7): every other
   panel gets its own copy - its own delay, its own loss - in unit order
   (with two, the one copy draws the same numbers it always drew). */
static int g_kf_n;
void hx_net_send(int u, int type, const void *p, int len)
{
    int64_t sent = g_now + 1500;          /* end of the sender's render */
    if (g_census) return;
    g_sent++;
    const bool fast = type == 11 || type == 18 || type == 9;
    int bc = 1;                           /* broadcast copies */
    if (g_net >= 3 && type == 9) bc = (g_kf_n++ % 30) == 0;
    for (int v = 0; v < g_n; v++) {
        if (v == u) continue;
        if (g_net >= 3) {
            if (fast) {
                if (g_net == 4 && rnd() < 0.01) g_lost++;
                else net_enqueue(u, v, type, p, len, at_lan(sent));
            }
            for (int i = 0; i < bc; i++) {
                if (g_net == 4 && rnd() < 0.10) { g_lost++; continue; }
                net_enqueue(u, v, type, p, len, at_dtim(sent));
            }
            continue;
        }
        if (g_net == 2 && rnd() < 0.10) { g_lost++; continue; }
        net_enqueue(u, v, type, p, len,
                    g_net == 0 ? at_lan(sent) : at_dtim(sent));
    }
}

static void deliver(const pkt_t *k)
{
    const ufn_t *f = &UF[k->to];
    g_now = k->at;
    g_unit = k->to;
    switch (k->type) {
    case 9: {
        const hx_kf_t *w = &k->p.kf;
        f->wkb_rx(w->owner, w->x, w->y, w->st, w->dir, w->timer, w->step,
                  w->tsf, w->tgt, w->vx, w->vy, w->spd, w->sdir, w->phase,
                  w->turn_cd, w->fresh);
        break;
    }
    case 10:
#if CAM_V2
        f->cam_set(k->p.cam.anchor, k->p.cam.step, k->p.cam.cam);
#else
        f->cam_set(k->p.cam.cam);
#endif
        break;
    case 11:
#if WK_V3
        if (k->p.in.anchor >= 0) {
            f->walk_input_rx2(k->p.in.act, k->p.in.anchor, k->p.in.exec_step,
                              k->p.in.arg);
            break;
        }
#endif
        f->walk_input_rx(k->p.in.act, k->p.in.exec_step, k->p.in.arg);
        break;
#if WK_V3
    case 18:
        f->world_rx(k->p.wld.anchor, k->p.wld.owner, k->p.wld.n_in,
                    k->p.wld.w, k->p.wld.len);
        break;
#endif
    case 16:
        f->oracle_rx(k->p.orc.step, k->p.orc.a8, k->p.orc.h, k->p.orc.hs);
        break;
    case 7: {                                 /* sync.c names the sender */
        const char nm[2] = { (char)('A' + k->from), 0 };
        f->nye_join(nm, k->p.nye.tz, (int)k->p.nye.year, k->p.nye.start_tsf);
        break;
    }
    }
    g_unit = -1;
}

static int next_pkt(void)
{
    int b = -1;
    for (int i = 0; i < g_qn; i++)
        if (b < 0 || g_q[i].at < g_q[b].at) b = i;
    return b;
}

static void pop_pkt(int i) { g_q[i] = g_q[--g_qn]; }

/* ---- one run --------------------------------------------------------- */
typedef struct {
    long frames, cam_bad, pose_bad, drawn_bad;
    long bad_outside;          /* out of step NOT just after an input  */
    double heal_max;           /* longest out-of-step run (s)          */
    double cam_max;
    long first_bad_frame;
    uint32_t or_ok;            /* the judge's (B's) oracle agreements */
    uint32_t rb[NU], rs[NU], wok, wdef, wstale;   /* 0.74.2: rollbacks,
                                  resyncs (each), B's WORLD verdicts */
    uint32_t or_q[NU], wok_q[NU], wdef_q[NU], wstale_q[NU];  /* (rc7) each */
    /* the glass */
    long pix_frames, pix_bad, pix_bad_outside, pix_max, unpainted_max;
    double pix_first_s;        /* elapsed s of the first differing image */
    int pix_fx, pix_fy;
    uint8_t pix_a[3], pix_b[3];
    int pix_who, pix_as;       /* (rc7) the panel that drew it, as whom */
    double unp_first_s;
    int unp_fx, unp_fy, unp_unit;
    long ride_in[NU], base_in[NU]; /* 0.74.2: entries into the ride and
                                      the door, per panel, as drawn */
    int pst[NU];
    int turns;                 /* (rc8) windows turned, as the first drew */
    int mx_seen[NU], mx_end[NU];   /* (0.75.0) the Matrix palette's modes
                                      drawn (a bit each), the last */
    double land[4];            /* the camera's jump at each (absolute px) */
} res_t;

static int same_pose(const hx_state_t *a, const hx_state_t *b)
{
    return a->x == b->x && a->y == b->y && a->vx == b->vx &&
           a->vy == b->vy && a->tgt == b->tgt && a->spd == b->spd &&
           a->st == b->st && a->dir == b->dir && a->sdir == b->sdir &&
           a->phase == b->phase && a->timer == b->timer &&
           a->turn_cd == b->turn_cd && a->fresh == b->fresh;
}

static int same_drawn(const hx_state_t *a, const hx_state_t *b)
{
    return a->icam == b->icam && lroundf(a->x) == lroundf(b->x) &&
           lroundf(a->y) == lroundf(b->y) && a->st == b->st &&
           a->dir == b->dir && a->phase == b->phase && a->timer == b->timer;
}

/* scripted fleet inputs: what users do at the consoles (scen_t.inputs
   picks a script; at < 0 ends it) */
typedef struct { double at; int unit; int act; float arg; } input_t;
static const input_t k_in_field[] = {         /* 1: FIELD-INPUT */
    { 40.0, 0, 4, 0 },     /* walk jump, from A */
    { 75.0, 1, 2, 0 },     /* walk right, from B */
    { 95.0, 0, 0, 0 },     /* walk auto, from A */
    { 130.0, 1, 5, 9999 }, /* walk to <x> (arg patched to cam + 100) */
    { 170.0, 0, 0, 0 },    /* walk auto */
    { 220.0, 1, 4, 0 },    /* walk jump, from B */
    { -1, 0, 0, 0 },
};
static const input_t k_in_race[] = {          /* 2: the 0.74.0 review's R2 */
    { 60.00, 0, 1, 0 },    /* walk left on A ... */
    { 60.05, 1, 2, 0 },    /* ... walk right on B, 50 ms later */
    { 90.00, 1, 1, 0 },    /* one user, left then right 100 ms apart */
    { 90.10, 1, 2, 0 },
    { 120.333, 0, 2, 0 },  /* the same act from both, 5 ms apart */
    { 120.338, 1, 2, 0 },
    { 150.0, 0, 3, 0 },    /* stop, then auto from the other */
    { 150.02, 1, 0, 0 },
    { -1, 0, 0, 0 },
};
static const input_t k_in_fw[] = {            /* 3: test shows (act 7) */
    { 20.0, 1, 7, 12 },    /* fw nye fast, from B: 120.5 s */
    { 160.0, 0, 7, 1 },    /* fw test (the nightly), from A */
    { 180.0, 1, 7, 0 },    /* fw (off), from B: ends it at its step */
    { 200.0, 0, 7, 11 },   /* fw test fast */
    { -1, 0, 0, 0 },
};
static const input_t k_in_speed[] = {         /* 4: local 'walk speed' (R1) */
    { 30.0, 0, 6, 2.0f },
    { 45.0, 1, 6, 0.5f },
    { 60.0, 0, 6, -1.0f },
    { 75.0, 1, 6, 1.0f },
    { 76.0, 0, 6, 0.0f },
    { 90.0, 1, 6, 1.5f },
    { -1, 0, 0, 0 },
};
static const input_t k_in_back[] = {          /* 5: the review's R4/R5 */
    { 330.0, 1, 2, 0 },    /* walk right typed on B while it shows another
                              screen (0.74.0 fired it 290 s later) */
    { 400.05, 1, 2, 0 },   /* ...and right after B comes back */
    { 450.0, 0, 1, 0 },
    { -1, 0, 0, 0 },
};
static const input_t k_in_egg[] = {           /* 6: the owner's asks (0.74.2) */
    { 20.0, 0, 9, 0 },     /* walk ride, from A */
    { 60.0, 1, 10, 0 },    /* walk base, from B: up he goes, then the door */
    { 200.0, 1, 9, 0 },    /* ride again, from B */
    { 201.0, 0, 9, 0 },    /* ...and from A a second later (one ride) */
    { -1, 0, 0, 0 },
};
static const input_t k_in_three[] = {         /* 7: three consoles (rc7) */
    { 40.0, 2, 4, 0 },     /* walk jump, from C */
    { 75.0, 1, 2, 0 },     /* walk right, from B (the middle) */
    { 95.0, 2, 0, 0 },     /* walk auto, from C */
    { 130.0, 0, 5, 9999 }, /* walk to <x> (cam + 100), from A */
    { 170.0, 2, 1, 0 },    /* walk left on C ... */
    { 170.05, 0, 2, 0 },   /* ... walk right on A, 50 ms later (R2, by three) */
    { 170.08, 1, 1, 0 },   /* ... and left again on B */
    { 200.0, 1, 0, 0 },    /* walk auto, from B */
    { 230.0, 2, 6, 1.5f }, /* walk speed 1.5, from C */
    { 270.0, 1, 6, 1.0f }, /* back to 1.0, from B */
    { -1, 0, 0, 0 },
};
static const input_t k_in_glide[] = {         /* 8: hands on the glide (rc8) */
    { 297.5, 1, 6, 0.8f }, /* walk speed 0.8, from B, inside the first turn's
                              glide: what is left to close changes mid-glide */
    { 299.0, 0, 0, 0 },    /* walk auto, from A, in its last second */
    { 897.5, 1, 4, 0 },    /* walk jump, from B, inside the second turn's -
                              USER mode: until rc9 the glide and the curtain
                              stood down and that turn jumped; (rc9) the
                              curtain wins near the turn: it lands too */
    { 898.8, 0, 2, 0 },    /* walk right, from A */
    { -1, 0, 0, 0 },
};
/* 9: ONE FRAME (0.75.0): 600 inputs typed at A, left and right in turn,
   one every 0.5 s from 10 s - each at its own phase in its frame (the
   input event) - to measure 'walk lat' as a distribution, and the heal at
   B, which hears each one 2.5-5.5 ms later (filled in main) */
#define LAT_N 600
static input_t k_in_lat[LAT_N + 1];
static const input_t *const k_scripts[] = {
    NULL, k_in_field, k_in_race, k_in_fw, k_in_speed, k_in_back, k_in_egg,
    k_in_three, k_in_glide, k_in_lat,
};
static int g_input_lead = 1;   /* steps ahead an input is stamped (HX_LEAD) */

typedef struct {
    const char *name;
    int64_t tsf0;
    int net;               /* 0 LAN, 1 DTIM, 2 DTIM + loss */
    int inputs;
    double b_on, b_off, b_back;   /* B shows the walker from b_on; leaves
                                     for another screen at b_off and
                                     comes back at b_back (0 = never) */
    double wall_sod;       /* wall clock at the start, s of day (UTC)  */
    int64_t woff0, woff1;  /* each panel's own wall-clock error (us)   */
    double speed_at;       /* 'fleet walk speed' line at this s (0: no) */
    float speed_to;
    int pix_every;         /* cross-render the glass every N frames    */
    double secs;           /* run length (0: the command line's)       */
    int strict;            /* 1: no frame may differ STRICT_HEAL_US    */
                           /*    after an input (0.75.0; none before) */
    int n;                 /* (rc7) panels: 0 = 2, or 3 (C on all along) */
    int64_t woff2;         /* (rc7) C's own wall-clock error (us)      */
} scen_t;

static int b_showing(const scen_t *c, double el)
{
    if (el < c->b_on) return 0;
    if (c->b_off > 0 && el >= c->b_off && (c->b_back <= 0 || el < c->b_back))
        return 0;
    return 1;
}

/* THE CROSS-RENDER: in a forked child, A draws strip 1 from A's state
   (at A's own wake time) and B draws strip 0 from B's - each must equal
   what the OTHER panel actually put on its glass at this grid line. Three
   panels (rc7): child k has each panel u draw strip u + k (mod 3), so
   every panel draws each other strip, and draws once per child (a second
   draw in one child would start from the first one's side effects) */
typedef struct { int diff[NU], fx[NU], fy[NU], as[NU];
                 uint8_t a[NU][3], b[NU][3]; } xr_t;

static xr_t cross_render(int64_t G, const int64_t fat[NU], const int on[NU],
                         int k)
{
    xr_t x;
    memset(&x, 0, sizeof(x));
    int pfd[2];
    fflush(stdout);
    if (pipe(pfd) != 0) { perror("pipe"); exit(2); }
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(2); }
    if (pid == 0) {
        close(pfd[0]);
        for (int u = 0; u < g_n; u++) {
            int other = (u + k) % g_n;
            x.as[u] = other;
            if (!on[u] || !on[other]) continue;
            fb_sentinel(u);
            g_now = fat[u]; g_unit = u;
            UF[u].render_as(other, G);
            if (g_direct) pl_settle(u);
            x.diff[u] = fb_diff(g_fb[u], g_fb_real[other], &x.fx[u], &x.fy[u]);
            if (x.diff[u]) {
                memcpy(x.a[u], g_fb[u][x.fy[u]][x.fx[u]], 3);
                memcpy(x.b[u], g_fb_real[other][x.fy[u]][x.fx[u]], 3);
            }
        }
        if (write(pfd[1], &x, sizeof(x)) != (ssize_t)sizeof(x)) _exit(3);
        _exit(0);
    }
    close(pfd[1]);
    ssize_t n = read(pfd[0], &x, sizeof(x));
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (n != (ssize_t)sizeof(x) || !WIFEXITED(st) || WEXITSTATUS(st)) {
        fprintf(stderr, "cross-render child failed\n");
        exit(2);
    }
    return x;
}

static res_t run(const scen_t *c, double secs, uint64_t seed)
{
    res_t r = { 0 };
    const int n = c->n ? c->n : 2;           /* (rc7) two panels or three */
    g_n = n;
    g_nlat = 0;                              /* (0.75.0) 'walk lat' */
    memset(g_lat_t0, 0, sizeof(g_lat_t0));
    r.first_bad_frame = -1;
    r.pix_first_s = r.unp_first_s = -1;
    for (int q = 0; q < NU; q++) r.pst[q] = -1;
    int64_t bad_since = -1;
    g_net = c->net;
    g_rng = seed * 0x9E3779B97F4A7C15ull + 1;
    g_t0 = c->tsf0;
    g_now = c->tsf0;
    g_wall0 = (DAY0 + (int64_t)c->wall_sod) * 1000000LL;
    g_wall_off[0] = c->woff0;
    g_wall_off[1] = c->woff1;
    g_wall_off[2] = c->woff2;
    for (int u = 0; u < n; u++) UF[u].setup(u, n);
    int sky = getenv("HX_NO_SKY") == NULL;   /* all have heard A's announce */
    for (int u = 0; u < n; u++)
        if (!UF[u].sky_offset || !UF[u].sky_tz) sky = 0;
    if (sky) {
        int64_t off = hx_wall_us(0) - hx_tsf(0);
        for (int u = 0; u < n; u++) {
            g_unit = u; UF[u].sky_offset(off); UF[u].sky_tz(0);
        }
        g_unit = -1;
    }
    const int64_t per = 16667;
    int64_t G = ((c->tsf0 / per) + 1) * per;
    int64_t end = c->tsf0 + (int64_t)(secs * 1e6);
    int ni = 0;
    int was_on[NU] = { 0 };
    /* the 'fleet walk speed' line: each panel's fleet_exec task wakes
       for the deadline on its own schedule (0-10 ms after it) */
    int64_t spd_at[NU] = { -1, -1, -1 }, spd_dl = 0;
    if (c->speed_at > 0) {
        int64_t dl = c->tsf0 + (int64_t)(c->speed_at * 1e6) + 333000;
        spd_dl = dl;
        spd_at[0] = dl + 1200;
        spd_at[1] = dl + 7900;
        if (n > 2) spd_at[2] = dl + 4400;
    }
    hx_state_t s[NU];
    memset(s, 0, sizeof(s));
    long fno = 0;
    while (G < end) {
        double el = (G - c->tsf0) / 1e6;
        int on[NU] = { 1, b_showing(c, el), n > 2 };   /* C: all along */
        for (int u = 1; u < n; u++) {
            if (on[u] && !was_on[u]) {        /* B (C) (re)enters the walker */
                g_now = G - HX_AHEAD_US - 2000; g_unit = u;
                UF[u].pattern_set("walker");
                g_unit = -1;
            }
            was_on[u] = on[u];
        }
        /* HX_MX=s: the Matrix palette comes on at s (its per-pixel path,
           from the net); (0.75.0) HX_MX=s,s3: and its text at s3, then the
           colour wipe back - the MATRIX-* runs take 20,40. Each beacon lands
           1 ms before the line's frames (until 0.75.0, after them: the
           glass cross-rendered at that line was drawn with the palette the
           panels' own frames had not had) */
        {
            static int mx_init;
            static double mx_at = -1, mx3_at = -1;
            if (!mx_init) {
                mx_init = 1;
                const char *mx = getenv("HX_MX");
                if (!mx && !strncmp(c->name, "MATRIX", 6)) mx = "20,40";
                if (mx) {
                    mx_at = atof(mx);
                    const char *cm = strchr(mx, ',');
                    if (cm) mx3_at = atof(cm + 1);
                }
            }
            for (int md = 1; md <= 3; md += 2) {
                double *at = md == 1 ? &mx_at : &mx3_at;
                if (*at < 0 || el < *at) continue;
                for (int u = 0; u < n; u++) {
                    if (!UF[u].mx_net) {
                        fprintf(stderr, "HX_MX: no whm_ui_mx_net here\n");
                        exit(2);
                    }
                    g_now = G - HX_AHEAD_US - 1000; g_unit = u;
                    UF[u].mx_net((uint8_t)md);
                }
                g_unit = -1;
                *at = -1;
            }
        }
        /* this grid line: every panel wakes within ~0.1-0.3 ms of it -
           (0.75.0) of HX_AHEAD_US before it, as a panel does */
        int64_t fat[NU] = { 0 };
        for (int u = 0; u < n; u++)
            fat[u] = G - HX_AHEAD_US + 100 + (int64_t)(rnd() * 200.0);
        int done[NU];
        for (int u = 0; u < NU; u++) done[u] = u >= n || !on[u];
        /* a scripted input, typed at a console between this line's frames
           and the next's - (0.75.0) at any phase in that time (until 0.75.0,
           5 ms after the line, every time), and after whatever the net
           delivers before it */
        const input_t *scr = c->inputs ? k_scripts[c->inputs] : NULL;
        int64_t t_in = -1;
        if (scr && scr[ni].at >= 0 && el >= scr[ni].at)
            t_in = G - HX_AHEAD_US + 500 +
                   (int64_t)(in_phase(seed, ni) * (double)(per - 1000));
        for (;;) {
            int b = next_pkt();
            int u = -1;                       /* the next to wake (ties: A) */
            for (int v = 0; v < n; v++)
                if (!done[v] && (u < 0 || fat[v] < fat[u])) u = v;
            int64_t next_ev = u >= 0 ? fat[u] : t_in >= 0 ? t_in : G + per;
            /* a console line due before the next event runs first */
            int su = -1;
            for (int q = 0; q < n; q++)
                if (spd_at[q] >= 0 && spd_at[q] < next_ev &&
                    (su < 0 || spd_at[q] < spd_at[su])) su = q;
            if (su >= 0 && (b < 0 || spd_at[su] <= g_q[b].at)) {
                g_now = spd_at[su]; g_unit = su;
                g_exec_dl[su] = spd_dl; g_exec_every[su] = 1;   /* the line */
                UF[su].walk_speed(c->speed_to);
                g_exec_dl[su] = 0; g_exec_every[su] = 0;
                g_unit = -1;
                spd_at[su] = -1;
                continue;
            }
            if (b >= 0 && g_q[b].at < next_ev) {
                pkt_t k = g_q[b];
                pop_pkt(b);
                deliver(&k);
                continue;
            }
            if (u < 0 && t_in >= 0) {         /* the input, at its moment */
                const input_t *in = &scr[ni++];
                int ui = in->unit;
                g_now = t_in; g_unit = ui;
                g_last_input = g_now;
                if (on[ui])         /* (0.75.0) 'walk lat', at a panel */
                    g_lat_t0[ui] = g_now;           /* drawing the walker */
                float arg = in->act == 5 ? (float)((double)s[ui].org +
                                                   s[ui].cam + 100.0) : in->arg;
#if WK_V3
                UF[ui].walk_send((uint8_t)in->act, arg);
#else
                uint32_t ex = UF[ui].walk_step() + (uint32_t)g_input_lead;
                UF[ui].walk_input_send((uint8_t)in->act, ex, arg);
#endif
                g_unit = -1;
                t_in = -1;
                break;
            }
            if (u < 0) break;
            g_now = fat[u];
            g_unit = u;
            g_frame_line = G;                  /* (0.75.0) the flip's line */
            fb_sentinel(u);
            UF[u].frame(G);
            UF[u].state(&s[u]);
            g_unit = -1;
            if (g_direct) pl_settle(u);   /* the glass out of the planes */
            r.mx_seen[u] |= 1 << (s[u].mx & 7);   /* (0.75.0) */
            r.mx_end[u] = s[u].mx;
            if (s[u].st != r.pst[u]) {            /* the egg's states */
                if (s[u].st == 24) r.ride_in[u]++;   /* WK_RIDE */
                if (s[u].st == 15) r.base_in[u]++;   /* WK_BASE */
                r.pst[u] = s[u].st;
            }
            {   /* every pixel must be painted, every frame */
                int fx = 0, fy = 0, n = fb_unpainted(u, &fx, &fy);
                if (n && getenv("HX_UTRACE"))
                    printf("  unpainted @%.3fs %c: %d px, first (%d,%d)\n",
                           el, 'A' + u, n, fx, fy);
                if (n > r.unpainted_max) r.unpainted_max = n;
                if (n && r.unp_first_s < 0) {
                    r.unp_first_s = el; r.unp_fx = fx; r.unp_fy = fy;
                    r.unp_unit = u;
                }
            }
            memcpy(g_fb_real[u], g_fb[u], sizeof(g_fb[u]));
            done[u] = 1;
        }
        {   /* HX_DUMP=t1,t2,...: the panels' glass, side by side (PPM) */
            static const char *dump;
            static double next_dump = -1;
            static int ndump;
            if (!dump) {
                dump = getenv("HX_DUMP") ? getenv("HX_DUMP") : "";
                next_dump = *dump ? atof(dump) : -1;
            }
            if (next_dump >= 0 && el >= next_dump) {
                char fn[64];
                snprintf(fn, sizeof(fn), "hx_dump_%02d_%.1fs.ppm", ndump++, el);
                FILE *f = fopen(fn, "wb");
                if (f) {
                    fprintf(f, "P6 %d 64 255\n", 65 * n - 1);
                    for (int y = 0; y < 64; y++)
                        for (int u = 0; u < n; u++) {
                            if (u) { fputc(40, f); fputc(40, f); fputc(40, f); }
                            fwrite(g_fb_real[u][y], 3, 64, f);   /* ^ bezel */
                        }
                    fclose(f);
                }
                const char *c2 = strchr(dump, ',');
                dump = c2 ? c2 + 1 : "";
                next_dump = *dump ? atof(dump) : -1;
            }
        }
        {   /* HX_FBHASH=file: the panels' glass, hashed (FNV-1a 64), one
               line a frame. A rendering change that must not change a
               pixel proves it by matching the old tree's lines, frame for
               frame (0.74.2-rc4: the scene's rects). */
            static FILE *fh;
            static int fh_init;
            if (!fh_init) {
                fh_init = 1;
                if (getenv("HX_FBHASH")) fh = fopen(getenv("HX_FBHASH"), "a");
            }
            if (fh) {
                uint64_t hh[NU];
                for (int u = 0; u < n; u++) {
                    uint64_t x = 1469598103934665603ULL;
                    const uint8_t *b = &g_fb_real[u][0][0][0];
                    for (size_t i = 0; i < sizeof(g_fb_real[u]); i++) {
                        x ^= b[i];
                        x *= 1099511628211ULL;
                    }
                    hh[u] = x;
                }
                fprintf(fh, "%s %.4f %016llx %016llx", c->name, el,
                        (unsigned long long)hh[0], (unsigned long long)hh[1]);
                if (n > 2) fprintf(fh, " %016llx", (unsigned long long)hh[2]);
                fputc('\n', fh);
                fflush(fh);                   /* the child ends in _exit */
            }
        }
        G += per;
        /* the panels on the walker, each against the first of them: equal
           to it, all equal (two panels: B against A, as ever) */
        int ref = -1, non = 0;
        for (int u = 0; u < n; u++)
            if (on[u]) { if (ref < 0) ref = u; non++; }
        if (non < 2) continue;                /* nothing to compare */
        /* (rc8) the camera at each turn, absolute (origin + camera), as the
           first panel on the walker drew it: the frame before against the
           frame after - an even camera moves 0.02-0.05 px between them; a
           camera that does not land on the next window's start jumps */
        {
            static int64_t pa = -1;
            static double pc;
            double ac = (double)s[ref].org + s[ref].cam;
            if (pa >= 0 && s[ref].anchor != pa) {
                if (r.turns < 4) r.land[r.turns] = fabs(ac - pc);
                r.turns++;
            }
            pa = s[ref].anchor;
            pc = ac;
        }
        r.frames++;
        fno++;
        int cb = 0, pb = 0, db = 0;
        for (int v = ref + 1; v < n; v++) {
            if (!on[v]) continue;
            double dc = fabs(s[ref].cam - s[v].cam);
            if (dc > r.cam_max) r.cam_max = dc;
            if (s[ref].icam != s[v].icam) cb = 1;
            if (!same_pose(&s[ref], &s[v])) pb = 1;
            if (!same_drawn(&s[ref], &s[v])) db = 1;
        }
        int bad = cb || pb || db;
        r.cam_bad += cb; r.pose_bad += pb; r.drawn_bad += db;
        int healing = G - per - g_last_input <=
                      (c->strict ? STRICT_HEAL_US : INPUT_HEAL_US);
        if (bad && !healing) r.bad_outside++;
        if (bad && bad_since < 0) bad_since = G;
        if (!bad && bad_since >= 0) {
            double h = (G - bad_since) / 1e6;
            if (h > r.heal_max) r.heal_max = h;
            bad_since = -1;
        }
        if (bad && getenv("HX_TRACE")) {
            printf("  out of step @%.3fs:\n", el);
            for (int q = 0; q < n; q++)
                printf("    %c{cam=%.3f x=%.3f y=%.3f vx=%.3f vy=%.3f "
                       "tgt=%.2f spd=%.2f st=%d dir=%d sd=%d ph=%d tm=%d "
                       "cd=%d fr=%d steps=%u own=%d}\n", 'A' + q, s[q].cam,
                       s[q].x, s[q].y, s[q].vx, s[q].vy, s[q].tgt, s[q].spd,
                       s[q].st, s[q].dir, s[q].sdir, s[q].phase, s[q].timer,
                       s[q].turn_cd, s[q].fresh, s[q].steps, s[q].owner);
        }
        if (bad && r.first_bad_frame < 0) r.first_bad_frame = r.frames;
        /* the glass, cross-rendered */
        if (c->pix_every > 0 && fno % c->pix_every == 0) {
            xr_t xs[NU];
            int d = 0, fq = -1, fk = 0;
            for (int k = 1; k < n; k++) {
                xs[k] = cross_render(G - per, fat, on, k);
                for (int q = 0; q < n; q++) {
                    if (xs[k].diff[q] > d) d = xs[k].diff[q];
                    if (xs[k].diff[q] && fq < 0) { fq = q; fk = k; }
                }
            }
            r.pix_frames++;
            if (d) {
                r.pix_bad++;
                if (!healing) r.pix_bad_outside++;
                if (d > r.pix_max) r.pix_max = d;
                if (r.pix_first_s < 0) {
                    const xr_t *x = &xs[fk];
                    r.pix_first_s = el; r.pix_fx = x->fx[fq];
                    r.pix_fy = x->fy[fq];
                    memcpy(r.pix_a, x->a[fq], 3); memcpy(r.pix_b, x->b[fq], 3);
                    r.pix_who = fq; r.pix_as = x->as[fq];
                }
                if (getenv("HX_PTRACE")) {
                    printf("  glass @%.3fs: %d px differ (", el, d);
                    for (int k = 1; k < n; k++)
                        for (int q = 0; q < n; q++)
                            printf("%s%c-as-%c %d at %d,%d",
                                   k == 1 && q == 0 ? "" : "; ", 'A' + q,
                                   'A' + xs[k].as[q], xs[k].diff[q],
                                   xs[k].fx[q], xs[k].fy[q]);
                    printf(")\n");
                }
            }
        }
    }
    r.or_ok = s[1].or_ok;
    for (int q = 0; q < n; q++) {
        r.rb[q] = s[q].rollbacks; r.rs[q] = s[q].resyncs;
        r.or_q[q] = s[q].or_ok; r.wok_q[q] = s[q].wld_ok;
        r.wdef_q[q] = s[q].wld_defer; r.wstale_q[q] = s[q].wld_stale;
    }
    r.wok = s[1].wld_ok; r.wdef = s[1].wld_defer; r.wstale = s[1].wld_stale;
    if (bad_since >= 0) r.bad_outside++;     /* still out at the end */
    if (getenv("HX_SEEN")) {                 /* 'walk stats' of each panel */
        g_seen_print = 1;
        for (int u = 0; u < n; u++)
            if (UF[u].walk_seen) { g_unit = u; UF[u].walk_seen(); }
        g_seen_print = 0;
    }
    return r;
}
static int frame_wait_test(void)
{
    const int64_t per = 16667;
    /* the clock goes after the wait's Nth step, or (0.74.2 #7: the wait
       sleeps most of a frame in one step) this far into the wait */
    struct { const char *what; int flip_after; int64_t flip_us; int to; } st[] = {
        { "steady TSF          ", -1, -1, 0 },
        { "link drops mid-wait ", 3, -1, 1 },
        { "link back (TSF)     ", 2, -1, 0 },
        { "AP reboots mid-wait ", 3, -1, 2 },
        { "steady after reboot ", -1, -1, 2 },
        { "link drops, asleep  ", -1, 6000, 1 },
        { "link back, asleep   ", -1, 6000, 0 },
        { "AP reboots, asleep  ", -1, 6000, 2 },
        { "steady after reboot ", -1, -1, 2 },
    };
    int ok = 1;
    g_t0 = g_now = (13266LL * 600 + 580) * 1000000LL;
    g_tsf_reboot = g_now + 1000000;
    g_tsf_mode = 0;
    g_fw_test = 1;
    for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        int64_t worst = 0; int bad_grid = 0, frozen = 0;
        for (int k = 0; k < 30; k++) {
            g_fw_delays = 0;
            g_flip_at = k == 10 ? st[i].flip_after : -1;
            g_flip_t = k == 10 && st[i].flip_us >= 0 ? g_now + st[i].flip_us
                                                    : -1;
            g_flip_to = st[i].to;
            int64_t t0 = g_now;
            if (setjmp(g_fw_jail)) { frozen = 1; break; }
            int64_t r = u0_hx_frame_wait(1);
            int64_t took = g_now - t0;
            if (took > worst) worst = took;
            if (r % per) bad_grid++;
        }
        int pass = !frozen && !bad_grid && worst <= 2 * per + 3000;
        ok &= pass;
        printf("FRAMEWAIT %s | %s | worst wait %.1f ms | %s\n", st[i].what,
               frozen ? "FROZE (spun 400 s and still waiting)" :
               bad_grid ? "OFF THE GRID" : "returns grid lines",
               worst / 1000.0, pass ? "PASS" : "FAIL");
        if (frozen) break;
    }
    g_fw_test = 0;
    return ok;
}

/* THE FLIP AT THE LINE (0.74.2, FS-5): the walker's wait wakes one lead
   (8 ms) before its grid line, the frame for the line is drawn, and the
   flip waits for the line itself - on the clock the wait used. Pass: every
   wake lands one lead before a grid line (within the spin's step), every
   flip lands ON its line (within 0.25 ms), a draw that overruns the lead
   flips at once and is tallied late, and a clock that goes (link drop),
   jumps (AP reboot) or freezes during the flip's wait never holds the flip
   past the lead - and the grid carries on after it.
   THE WAITS SLEEP (0.74.2 review #7): both waits sleep to within their
   spun tail (0.4 ms) of their moment - a wait under a tick spun all of it,
   and core 1's idle task never ran - and the splice hold after every flip
   sleeps all of its 5.5 ms. A clock change's frames are exempt. */
#if HX_FS5
int64_t u0_hx_frame_wait_ex(int div, int64_t ahead);
void u0_hx_line_wait(int64_t tf);
int u0_hx_fw_tsf(void);
void u0_hx_ln_tally(uint32_t *late, uint32_t *late_max, uint32_t *lost);
void u0_hx_present(int64_t tf);
#endif
static int flip_line_test(void)
{
#if !HX_FS5
    printf("FLIPLINE this tree flips when its draw ends (no flip at the "
           "line) | FAIL\n");
    return 0;
#else
    const int64_t per = 16667, ahead = 8000;
    struct { const char *what; int64_t draw; int to; } st[] = {
        { "steady, 3 ms draw      ", 3000, -1 },
        { "steady, 7.5 ms draw    ", 7500, -1 },
        { "draw overruns (11 ms)  ", 11000, -1 },
        { "link drops mid-wait    ", 3000, 1 },
        { "AP reboots mid-wait    ", 3000, 2 },
        { "TSF freezes mid-wait   ", 3000, 3 },
    };
    int ok = 1;
    g_fw_test = 1;
    for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        g_t0 = g_now = (13266LL * 600 + 580) * 1000000LL + 1234;
        g_tsf_reboot = g_now + 1000000;
        g_tsf_mode = 0;
        uint32_t l0, m0, x0;
        u0_hx_ln_tally(&l0, &m0, &x0);
        int bad_grid = 0, bad_wake = 0, bad_flip = 0, frozen = 0, lates = 0;
        int bad_spin = 0;
        int64_t worst_wake = 0, worst_flip = 0, worst_held = 0, worst_spin = 0;
        for (int k = 0; k < 40; k++) {
            g_fw_delays = 0;
            g_flip_at = -1;
            g_flip_t = -1;
            if (setjmp(g_fw_jail)) { frozen = 1; break; }
            int64_t sp0 = g_spun;
            int64_t r = u0_hx_frame_wait_ex(1, ahead);
            int64_t sp_w = g_spun - sp0;
            int on_tsf = u0_hx_fw_tsf();
            int64_t now = on_tsf ? hx_tsf(0) : hx_uptime(0);
            if (r % per) bad_grid++;
            int64_t wake = now - (r - ahead);      /* >= 0: not early */
            bool after = st[i].to >= 0 && k == 11;  /* a clock change's
                                                       first frame */
            if (!after && (wake < 0 || wake > 400)) bad_wake++;
            if (!after && wake > worst_wake) worst_wake = wake;
            g_now += st[i].draw;                   /* the frame is drawn */
            if (st[i].to >= 0 && k == 10) {   /* the clock goes 1 ms into
                                                 the flip's wait (asleep) */
                g_flip_t = g_now + 1000;
                g_flip_to = st[i].to;
            }
            int64_t t0 = g_now;
            sp0 = g_spun;
            u0_hx_line_wait(r);
            int64_t held = g_now - t0;
            int64_t sp_l = g_spun - sp0;
            if (!after && !(st[i].to >= 0 && k == 10)) {    /* asleep (#7) */
                int64_t sp = sp_w > sp_l ? sp_w : sp_l;
                if (sp > worst_spin) worst_spin = sp;
                if (sp > 600) bad_spin++;
            }
            if (held > worst_held) worst_held = held;
            int64_t fl = (on_tsf ? hx_tsf(0) : hx_uptime(0)) - r;
            if (st[i].to >= 0 && k == 10) {
                if (held > ahead + 2400) bad_flip++;    /* never held */
            } else if (st[i].draw > ahead) {
                if (held != 0) bad_flip++;              /* flip at once */
                lates++;
            } else {
                if (fl < 0 || fl > 250) bad_flip++;     /* ON the line */
                if (fl > worst_flip) worst_flip = fl;
            }
        }
        uint32_t l1, m1, x1;
        u0_hx_ln_tally(&l1, &m1, &x1);
        int tally_ok = st[i].draw > ahead
            ? (l1 - l0 == (uint32_t)lates && m1 >= 2800 && m1 <= 3400 &&
               x1 == x0)
            : (l1 == l0 && x1 - x0 == (st[i].to >= 0 ? 1u : 0u));
        int pass = !frozen && !bad_grid && !bad_wake && !bad_flip &&
                   !bad_spin && tally_ok;
        ok &= pass;
        printf("FLIPLINE %s | %s | wake <= %.2f ms after line-%d ms | flip "
               "<= %.3f ms after the line | longest flip wait %.2f ms | late "
               "%u (max %.2f ms) lost %u | spun <= %.2f ms a wait | %s\n",
               st[i].what,
               frozen ? "FROZE" : bad_grid ? "OFF THE GRID" : "grid lines",
               worst_wake / 1000.0, (int)(ahead / 1000), worst_flip / 1000.0,
               worst_held / 1000.0, l1 - l0,
               l1 > l0 ? m1 / 1000.0 : 0.0, x1 - x0, worst_spin / 1000.0,
               pass ? "PASS" : "FAIL");
        if (frozen) break;
    }
    {   /* the splice hold after a flip: at least 5.5 ms, and asleep */
        g_t0 = g_now = (13266LL * 600 + 580) * 1000000LL + 1234;
        g_tsf_mode = 0;
        g_fw_delays = 0;
        g_flip_at = -1;
        int frozen = 0;
        int64_t t0 = g_now, sp0 = g_spun;
        if (setjmp(g_fw_jail)) frozen = 1;
        else u0_hx_present(0);
        int64_t held = g_now - t0, sp = g_spun - sp0;
        int pass = !frozen && held >= 5500 && held <= 5700 && sp <= 200;
        ok &= pass;
        printf("FLIPLINE splice hold after a flip | held %.2f ms, %.2f ms of "
               "it spun | %s\n", held / 1000.0, sp / 1000.0,
               pass ? "PASS" : "FAIL");
    }
    g_tsf_mode = 0;
    g_fw_test = 0;
    return ok;
#endif
}

static int report(const scen_t *c, int seed, const res_t *r)
{
    const int n = c->n ? c->n : 2;
    long snaps = 0, odiv = 0, cs = 0, hand = 0, storms = 0, seize = 0,
         unexp = 0;
    for (int q = 0; q < n; q++) {
        snaps += g_c[q].snap; odiv += g_c[q].odiv; cs += g_c[q].camsnap;
        hand += g_c[q].handoff; storms += g_c[q].storm;
        seize += g_c[q].seize; unexp += g_c[q].unexpected;
    }
    /* LOCKSTEP: every frame both panels drew is drawn identically - an
       input's heal window excepted; no SNAP outside one; no oracle
       divergence and no camera snap, ever; the walker really crossed
       the bezel and the oracle really judged. PIXEL-PERFECT: every pixel
       painted, and the cross-rendered glass identical (heal excepted). */
    int lock = r->bad_outside == 0 && (c->inputs ||
               (r->cam_bad == 0 && r->pose_bad == 0 && r->drawn_bad == 0));
    int pix = r->unpainted_max == 0 && r->pix_bad_outside == 0 &&
              (c->inputs || r->pix_bad == 0);
    /* THE ASKS TAKE (0.74.2): the egg script asks for two rides (20 s; at
       200 s from B and again from A - one ride) and the door (60 s): both
       panels must DRAW each - lockstep alone passed on a tree that ignored
       the asks */
    int egg = 1;
    if (c->inputs == 6)
        for (int q = 0; q < n; q++)
            if (r->ride_in[q] < 2 || r->base_in[q] < 1) egg = 0;
    /* THREE PANELS (rc7): the walker crossed both bezels, both ways - the
       middle panel took him from each side and handed him to each - and
       every panel but A judged the owner's oracle */
    int three = 1;
    if (n > 2) {
        three = g_ho[0][1] && g_ho[1][2] && g_ho[2][1] && g_ho[1][0];
        for (int q = 1; q < n; q++)
            if (!r->or_q[q]) three = 0;
    }
    /* HANDS ON THE GLIDE (rc8): both turns seen; the first - a speed change
       and 'walk auto' inside its glide - lands on the next window's start
       (no glide: ~144 px); (rc9) and so does the second, USER mode inside
       its glide - until rc9 the glide stood down there (83.8 px) */
    int glide = c->inputs != 8 || (r->turns >= 2 && r->land[0] < 1.0 &&
                                   r->land[1] < 1.0);
    /* ONE FRAME (0.75.0; the owner relaxed the law to 33 ms): the median
       'walk lat' of the inputs typed at a panel drawing the walker */
    static double lat_s[4096], glass_s[4096];
    double lat_med = -1;
    if (g_nlat > 0) {
        memcpy(lat_s, g_lat_ms, sizeof(double) * (size_t)g_nlat);
        memcpy(glass_s, g_glass_ms, sizeof(double) * (size_t)g_nlat);
        qsort(lat_s, (size_t)g_nlat, sizeof(double), dbl_cmp);
        qsort(glass_s, (size_t)g_nlat, sizeof(double), dbl_cmp);
        lat_med = lat_s[g_nlat / 2];
    }
    /* (the law is judged over the 600 inputs of INPUTLAT alone: six inputs
       a run are too few for a median - FIELD-INPUT's three seeds gave 15,
       39 and 25 ms. Elsewhere the figures are printed) */
    double lat_max = g_nlat > 0 ? lat_s[g_nlat - 1] : -1;
    /* THE MATRIX RUN (0.75.0): each panel drew the palette coming on, on,
       its text and the colour wipe (modes 1-4), and ends with it off */
    int mxr = 1;
    if (!strncmp(c->name, "MATRIX", 6))
        for (int q = 0; q < n; q++)
            if ((r->mx_seen[q] & 0x1E) != 0x1E || r->mx_end[q] != 0) mxr = 0;
    int law = c->inputs != 9 || (g_nlat >= LAT_N - 10 && lat_med <= HX_INPUT_LAW_MS &&
                                 lat_max <= HX_INPUT_MAX_MS && r->rb[0] == 0);
    int ok = mxr && law && lock && pix && egg && three && glide && g_snap_outside == 0 &&
             odiv == 0 && cs == 0 && hand > 0 && r->or_ok > 0 && unexp == 0;
    printf("%s seed %d | frames %ld | out of step %ld (camera %ld, pose %ld; "
           "outside an input's heal %ld, longest %.2f s) | cam max %.3f px | "
           "SNAP %ld ORACLE-DIV %ld CAM-SNAP %ld storms %ld | handoffs %ld "
           "seize %ld | oracle ok %u | glass %ld/%ld differ (max %ld px)",
           c->name, seed, r->frames, r->drawn_bad, r->cam_bad, r->pose_bad,
           r->bad_outside, r->heal_max, r->cam_max, snaps, odiv, cs,
           storms, hand, seize, r->or_ok, r->pix_bad, r->pix_frames,
           r->pix_max);
#if WK_V3
    if (n > 2)
        printf(" | rollback %u/%u/%u resync %u/%u/%u WORLD ok %u/%u defer "
               "%u/%u stale %u/%u", r->rb[0], r->rb[1], r->rb[2], r->rs[0],
               r->rs[1], r->rs[2], r->wok_q[1], r->wok_q[2], r->wdef_q[1],
               r->wdef_q[2], r->wstale_q[1], r->wstale_q[2]);
    else
        printf(" | rollback %u/%u resync %u/%u WORLD ok %u defer %u stale %u",
               r->rb[0], r->rb[1], r->rs[0], r->rs[1], r->wok, r->wdef,
               r->wstale);
#endif
    if (r->pix_first_s >= 0) {
        printf(" first @%.2fs (%d,%d) %u/%u/%u vs %u/%u/%u", r->pix_first_s,
               r->pix_fx, r->pix_fy, r->pix_a[0], r->pix_a[1], r->pix_a[2],
               r->pix_b[0], r->pix_b[1], r->pix_b[2]);
        if (n > 2) printf(" (%c as %c)", 'A' + r->pix_who, 'A' + r->pix_as);
    }
    if (n > 2)
        printf(" | 3 panels: hand-offs A>B %ld B>C %ld C>B %ld B>A %ld "
               "A>C %ld C>A %ld, oracle ok B %u C %u%s", g_ho[0][1],
               g_ho[1][2], g_ho[2][1], g_ho[1][0], g_ho[0][2], g_ho[2][0],
               r->or_q[1], r->or_q[2], three ? "" : " (NOT ACROSS BOTH BEZELS"
               " BOTH WAYS, OR A PANEL NEVER JUDGED)");
    if (c->inputs == 6) {
        if (n > 2)
            printf(" | rides %ld/%ld/%ld doors %ld/%ld/%ld%s", r->ride_in[0],
                   r->ride_in[1], r->ride_in[2], r->base_in[0], r->base_in[1],
                   r->base_in[2], egg ? "" : " (ASKS NOT TAKEN)");
        else
            printf(" | rides %ld/%ld doors %ld/%ld%s", r->ride_in[0],
                   r->ride_in[1], r->base_in[0], r->base_in[1],
                   egg ? "" : " (ASKS NOT TAKEN)");
    }
    if (c->inputs == 8)
        printf(" | turns %d: the camera's jump at the 1st %.3f px, at the 2nd (USER "
               "mode) %.3f px%s", r->turns, r->land[0], r->land[1],
               glide ? "" : " (NO GLIDE ONTO THE NEXT WINDOW)");
    if (!strncmp(c->name, "MATRIX", 6))
        printf(" | the palette's modes drawn %#x/%#x, last %d/%d%s", r->mx_seen[0],
               r->mx_seen[1], r->mx_end[0], r->mx_end[1],
               mxr ? "" : " (NOT ON, ITS TEXT, THE WIPE AND OFF AGAIN)");
    printf(" | unpainted %ld", r->unpainted_max);
    if (r->unp_first_s >= 0)
        printf(" (first @%.2fs %c at %d,%d)", r->unp_first_s,
               'A' + r->unp_unit, r->unp_fx, r->unp_fy);
    if (c->inputs && g_nlat > 0)       /* (0.75.0) as 'walk lat' measures */
        printf(" | walk lat n=%d median %.1f ms p95 %.1f max %.1f, to the "
               "line median %.1f max %.1f%s", g_nlat, lat_med,
               lat_s[(g_nlat * 95) / 100], lat_s[g_nlat - 1],
               glass_s[g_nlat / 2], glass_s[g_nlat - 1],
               c->inputs != 9 ? "" : law ? " (ONE FRAME: A never re-ran its own input)"
               : " (NOT ONE FRAME: a median above 33 ms, an input above 52 ms, too few "
                 "inputs timed, or A re-ran its own)");
    printf("%s%s | %s\n", g_unexp[0] ? " | UNSTUBBED: " : "", g_unexp,
           ok ? "PIXEL-PERFECT" : "NOT PIXEL-PERFECT");
    fflush(stdout);
    return ok;
}

/* THE PARALLAX AT THE TURN (0.74.2-rc5; the owner, 18:27: "the whole scene
   jerked and reset like the cameras moved suddenly"). At every 10-minute
   window turn the camera restarts at 0 px of a window whose origin is 600
   px on; since 0.74.2 (FS-11) the parallax layers drew against that
   relative camera and every one jumped back k x 600 px (the trees 420 px).
   The same absolute camera, counted at the end of window a (600 px in)
   and at the start of window a + 1 (0 px in), must draw the same layers,
   pixel for pixel - by day, at dusk, at night, under the synth sky and at
   dawn, on both strips, at several origins; and in the middle of a window
   (300.25 px into a, 900.25 px into a - 1). rc4: every case differs. */
static int sky_turn_test(void)
{
    extern void u0_hx_layers(int64_t, float, int64_t, int);
    static uint8_t keep[64][64][3];
    const int64_t an[] = { 13266, 13355, 1, 250000 };
    const int tod[] = { 9 * 60 + 40, 19 * 60, 23 * 60 + 30, 3 * 60 + 30,
                        6 * 60 + 40 };
    int ok = 1, n = 0, bad = 0;
    g_census = 1;
    u0_hx_setup(0, 2);
    for (unsigned i = 0; i < sizeof(an) / sizeof(an[0]); i++)
        for (unsigned j = 0; j < sizeof(tod) / sizeof(tod[0]); j++)
            for (int idx = 0; idx < 2; idx++)
                for (int mid = 0; mid < 2; mid++) {
                    int64_t a = an[i] + 1;          /* the later window */
                    int64_t t = a * 600LL * 1000000LL + 777000;
                    /* the wall clock: tod minutes at this t (TZ=UTC) */
                    g_t0 = g_now = t;
                    g_wall0 = (DAY0 + (int64_t)tod[j] * 60) * 1000000LL;
                    float c1 = mid ? 900.25f : 600.0f, c2 = mid ? 300.25f : 0.0f;
                    fb_sentinel(0);
                    u0_hx_layers(a - 1, c1, t, idx);
                    memcpy(keep, g_fb[0], sizeof(keep));
                    fb_sentinel(0);
                    u0_hx_layers(a, c2, t, idx);
                    int fx = 0, fy = 0;
                    int d = fb_diff(g_fb[0], keep, &fx, &fy);
                    n++;
                    if (d) {
                        bad++;
                        if (bad <= 3)
                            printf("SKYTURN origin %lld, %02d:%02d, strip %d, %s: %d px "
                                   "differ, first (%d,%d)\n", (long long)an[i],
                                   tod[j] / 60, tod[j] % 60, idx,
                                   mid ? "mid-window" : "at the turn", d, fx, fy);
                    }
                }
    ok = bad == 0;
    printf("SKYTURN the parallax layers, one absolute camera in two windows: "
           "%d cases, %d differ | %s\n", n, bad, ok ? "PASS" : "FAIL");
    return ok;
}

#if WK_V3
/* THE GROUND HOLDS (0.74.2-rc5; the owner, 17:25: "he walked off a
   platform into mid air ... and didn't fall"). Since P1 (v0.44.0) a
   user-driven walker never asked what was under his feet. Two runs of
   one panel's real sim, no network:
   - the owner's bench replayed: window 13355, three panels wide, the
     wall clock at its 17:16 start, One's four inputs at the steps it
     sent them - 'walk jump' as he climbed a ladder, 'walk l', 'walk r',
     'walk jump' (the replay matches all 120 of One's [W] samples);
   - a driven walker for six hours (dusk into the night): every 2-8 s
     left, right, stop, jump, or 'walk to' a point on the glass or just
     off it.
   rc4 (and rc3): the bench window 533 steps in WALK on nothing, the
   longest run 275 (9 s); the driven six hours 276,603, one run 7.8 min.
   PASS: he never walks on air - two steps in a row in WALK with nothing
   under his feet (one step can happen on his own: a climb ends within
   1 px of a platform's end, a landing in a gap's rim; the next step
   walks him on or drops him) - and no 'walk to' bounces him back across
   a gap it has just jumped. */
typedef struct {
    long windows, steps, inputs, user_steps;
    long air, air_run;
    long user_falls, lips, rim_stops, plat_jumps;
    long bounces;
} gnd_t;
extern void u0_hx_ground_bench(gnd_t *);
extern void u0_hx_ground_fuzz(int64_t, int, uint32_t, gnd_t *);
static int ground_one(const char *what, const gnd_t *g)
{
    int pass = g->air_run <= 1 && g->bounces == 0;
    printf("GROUND %s | %ld windows, %ld steps, %ld inputs (%ld steps "
           "user-driven) | WALK on nothing %ld steps, longest run %ld | "
           "fell off an edge %ld, long jumps at a gap's lip %ld, jumps "
           "from a platform %ld, 'walk to' stopped at a gap's rim %ld, "
           "bounced back %ld | %s\n", what, g->windows, g->steps,
           g->inputs, g->user_steps, g->air, g->air_run, g->user_falls,
           g->lips, g->plat_jumps, g->rim_stops, g->bounces,
           pass ? "PASS" : "FAIL");
    return pass;
}
static int ground_test(void)
{
    g_census = 1;                          /* one panel, no network */
    g_t0 = g_now = 13355LL * 600 * 1000000LL;
    /* window 13355 began 17:16:16.4 on the panels' clock (One's 'sync':
       TSF 8013594.266 s at 17:26:10.705); TZ=UTC here, so the wall
       clock is the local time */
    g_wall0 = (DAY0 - 86400 + 17 * 3600 + 16 * 60 + 16) * 1000000LL +
              400000;
    u0_hx_setup(0, 3);
    gnd_t g;
    u0_hx_ground_bench(&g);
    int ok = ground_one("the 17:24 bench, window 13355  ", &g);
    u0_hx_ground_fuzz(13356, 36, 7u, &g);
    ok &= ground_one("driven, 6 h from 17:26        ", &g);
    return ok;
}
#endif

#if WK_V3
/* THE CURTAIN (0.74.2-rc6; the owner, 18:46: "hiding the reset by having
   him walk off screen is completely acceptable"). Every 10-minute turn
   respawns the walker from scratch; until rc6 he jumped to the spawn in
   plain sight. One panel's real sim, window after window, glass 1 to 8
   panels wide, by day, at night (the fire, the hammock), under the synth
   sky (the ride), across the nightly show (a turn inside it, a show ending
   8 s before a turn) and New Year's. At each window's LAST frame (the
   turn) and FIRST frame (the respawn), every strip is drawn with him and
   with him nowhere: not one pixel may be his. At its middle he must be
   seen (the check sees him when he is there). He must be back on the
   glass within 5 s of the turn. rc5: seen at every turn. */
typedef struct {
    int64_t t_open, t_mid, t_last, t_end;
    uint32_t win, exit_step, first_on, last_on;
    int held, exit_seen;
    uint8_t st_exit, st_end;
    double cam_last, org_next, land_nat;     /* (rc7) the land at the turn */
} hcur_t;
extern void u0_hx_cur_open(int64_t, hcur_t *);
extern void u0_hx_cur_run(uint32_t, hcur_t *);
extern void u0_hx_cur_speed(float);
extern void u0_hx_cur_input(uint8_t, uint32_t, float) __attribute__((weak));
extern void u0_hx_render_strip(int, int64_t, int);
static int his_px(int n, int64_t t)   /* his pixels on the glass at t */
{
    int pfd[2];
    if (pipe(pfd) != 0) { perror("pipe"); exit(2); }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(2); }
    if (pid == 0) {
        static uint8_t keep[64][64][3];
        int tot = 0;
        close(pfd[0]);
        g_unit = 0;
        for (int idx = 0; idx < n; idx++) {
            fb_sentinel(0);
            u0_hx_render_strip(idx, t, 0);
            if (g_direct) pl_settle(0);
            memcpy(keep, g_fb[0], sizeof(keep));
            fb_sentinel(0);
            u0_hx_render_strip(idx, t, 1);
            if (g_direct) pl_settle(0);
            int fx = 0, fy = 0;
            tot += fb_diff(g_fb[0], keep, &fx, &fy);
        }
        if (write(pfd[1], &tot, sizeof(tot)) != (ssize_t)sizeof(tot)) _exit(3);
        _exit(0);
    }
    close(pfd[1]);
    int tot = -1;
    if (read(pfd[0], &tot, sizeof(tot)) != (ssize_t)sizeof(tot)) tot = -1;
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) { fprintf(stderr, "curtain render failed\n"); exit(2); }
    return tot;
}
typedef struct { const char *what; int n; int64_t a0; int64_t wall0_s; int nwin;
                 int spd_set; float spd; int user; } ccase_t;
/* (rc9) THE CURTAIN WINS NEAR THE TURN (the owner's choice): in each window
   of a 'user' case, walk inputs at these steps before its end - steering
   in the wind-down, a jump in the exit, steering and 'walk to' inside the
   glide. Until rc9 USER mode (10 s after any input) stood the curtain and
   the glide down: he was on the glass at the turn, and it jumped. */
static const struct { uint32_t before; uint8_t act; float arg; } k_cur_user[] = {
    { 450, 5, -0.5f },    /* walk to the glass's middle, 14.9 s before the turn */
    { 240, 3, 0 },        /* walk stop, 7.9 s: in the exit */
    { 150, 4, 0 },        /* walk jump, 5.0 s */
    { 90, 5, -0.5f },     /* walk to the middle again, 3.0 s: inside the glide */
    { 30, 3, 0 },         /* walk stop, 1.0 s: he would stand there */
};
/* (rc7) THE GLIDE's promise, past the land an even camera has at a turn
   (0.04-0.07 px): none - it lands on the next window's start - unless the
   gap is beyond the 1,060 px it closes (106 steps at 10 px: a walk speed
   below -0.77); then it is short by exactly the rest, which jumps */
static double land_want(const ccase_t *c, const hcur_t *o)
{
    if (!c->spd_set || o->held) return 0.0;
    double d = (1.0 - (double)c->spd) * (double)(o->win - 1u) * 0.033;
    const double cap = 106 * 10.0;
    return fabs(d) <= cap ? 0.0 : d - (d > 0 ? cap : -cap);
}
static int curtain_one(const ccase_t *c)
{
    g_census = 1;
    g_t0 = g_now = c->a0 * 600LL * 1000000LL;
    g_wall0 = (DAY0 + c->wall0_s) * 1000000LL;
    u0_hx_setup(0, c->n);
    int seen_end = 0, seen_open = 0, seen_mid = 0, late_in = 0, held = 0, wins = 0;
    long empty_sum = 0, empty_min = LONG_MAX, empty_max = 0, in_max = 0;
    int worst_end_px = 0, first_bad = -1;
    char bad_what[96] = "";
    double land_worst = 0.0;                 /* (rc7) the land at the turn */
    double land_rest = 0.0;                  /* the glide's limit, if met */
    int land_over = 0;
    int64_t t = g_t0 + 1000;
    for (int w = 0; w < c->nwin; w++) {
        hcur_t o;
        u0_hx_cur_open(t, &o);
        if (w == 0 && c->spd_set) u0_hx_cur_speed(c->spd);
        int po = his_px(c->n, o.t_open);
        u0_hx_cur_run(o.win / 2, &o);
        int pm = his_px(c->n, o.t_mid);
        if (c->user) {
            if (!u0_hx_cur_input) { printf("CURTAIN %s: this tree has no input hook\n",
                                           c->what); return 0; }
            for (unsigned k = 0; k < sizeof(k_cur_user) / sizeof(k_cur_user[0]); k++) {
                uint32_t at = o.win - k_cur_user[k].before;
                u0_hx_cur_run(at - 3, &o);          /* it arrives 3 steps early */
                u0_hx_cur_input(k_cur_user[k].act, at, k_cur_user[k].arg);
            }
        }
        u0_hx_cur_run(o.win, &o);
        int pe = his_px(c->n, o.t_last);
        /* where the next starts, less where this ends, less an even
           camera's land: the jump the turn shows */
        double lj = o.org_next - o.cam_last - o.land_nat;
        double want = land_want(c, &o), miss = lj - want;
        if (getenv("HX_LAND") && fabs(lj) > 0.001)
            printf("  land: window %d %s: ends %.4f, the next starts %.1f, an even "
                   "camera's land %.4f: %+.4f px (want %+.4f), %u steps\n", w,
                   o.held ? "(held)" : "", o.cam_last, o.org_next, o.land_nat, lj,
                   want, (unsigned)o.win);
        if (fabs(miss) > fabs(land_worst)) land_worst = miss;
        if (fabs(miss) > 0.01) land_over++;
        if (fabs(want) > fabs(land_rest)) land_rest = want;
        wins++;
        held += o.held;
        if (po) seen_open++;
        if (pm) seen_mid++;
        if (pe) {
            seen_end++;
            if (pe > worst_end_px) worst_end_px = pe;
            if (first_bad < 0) {
                first_bad = w;
                snprintf(bad_what, sizeof(bad_what), "window %d: %d px at the turn, "
                         "in state %d (the exit began in state %d)", w, pe, o.st_end,
                         o.exit_seen ? o.st_exit : -1);
            }
        }
        long in_steps = o.first_on == UINT32_MAX ? 99999 : (long)o.first_on;
        if (in_steps > 150) late_in++;
        if (in_steps > in_max) in_max = in_steps;
        if (o.last_on != UINT32_MAX) {
            long e = (long)o.win - (long)o.last_on;
            empty_sum += e;
            if (e < empty_min) empty_min = e;
            if (e > empty_max) empty_max = e;
        }
        t = o.t_end + 1000;
    }
    int pass = seen_end == 0 && seen_open == 0 && late_in == 0 &&
               seen_mid * 10 >= wins * 8 && land_over == 0;
    char rest[64] = "";
    if (land_rest != 0.0)
        snprintf(rest, sizeof(rest), " (the glide's limit: %+.2f px jump)", land_rest);
    printf("CURTAIN %-34s | %2d panels, %3d windows (%d held by a show) | at the turn: seen "
           "in %d (worst %d px) | at the respawn: seen in %d | on again within %.1f s "
           "(late %d) | the stage empty before the turn %.1f-%.1f s (mean %.1f) | "
           "seen mid-window in %d | the land at the turn: off by %+.4f px at worst%s, "
           "%d over 0.01 | %s\n",
           c->what, c->n, wins, held, seen_end,
           worst_end_px, seen_open, in_max * 0.033, late_in,
           empty_min == LONG_MAX ? 0.0 : empty_min * 0.033, empty_max * 0.033,
           wins ? empty_sum * 0.033 / wins : 0.0, seen_mid, land_worst, rest, land_over,
           pass ? "PASS" : "FAIL");
    if (first_bad >= 0) printf("  first seen at a turn: %s\n", bad_what);
    return pass;
}
static int curtain_test(void)
{
    /* the turn at 23:59:50 (the nightly inside a turn), at 00:00:37 (the
       nightly ends 8 s before one); New Year's from Dec 31, 23:30 */
    static const ccase_t cs[] = {
        { "day, 09:40",                 2, 13266, 9 * 3600 + 40 * 60, 24 },
        { "dusk into night, 19:40",     3, 13266, 19 * 3600 + 40 * 60, 24 },
        { "the synth sky, 02:40",       1, 13266, 2 * 3600 + 40 * 60, 24 },
        { "a turn inside the nightly",  4, 13266, 22 * 3600 + 29 * 60 + 50, 12 },
        { "the nightly ends 8 s before", 2, 13266, 23 * 3600 + 10 * 60 + 37, 12 },
        { "eight panels, 21:00",        8, 13266, 21 * 3600, 12 },
        { "New Year's, Dec 31 23:30",   3, 13266, 33LL * 86400 + 23 * 3600 + 30 * 60, 8 },
        /* (rc7) the glide at other walk speeds: 300-900 px a window to
           close, and past what it closes (-2: 1,800 px) */
        { "walking at 1.5",             2, 13266, 9 * 3600 + 40 * 60, 5, 1, 1.5f },
        { "walking at 0.5",             2, 13266, 9 * 3600 + 40 * 60, 5, 1, 0.5f },
        { "the world stands (speed 0)", 2, 13266, 9 * 3600 + 40 * 60, 5, 1, 0.0f },
        { "backward at -0.5",           2, 13266, 9 * 3600 + 40 * 60, 5, 1, -0.5f },
        { "backward at -2",             2, 13266, 9 * 3600 + 40 * 60, 4, 1, -2.0f },
        /* (rc9) a user driving him into every turn: the curtain wins */
        { "USER mode into the turn, 2 panels", 2, 13266, 9 * 3600 + 40 * 60, 8, 0, 0, 1 },
        { "USER mode into the turn, 3, dusk", 3, 13266, 19 * 3600 + 40 * 60, 8, 0, 0, 1 },
        { "USER mode into the turn, 8 panels", 8, 13266, 21 * 3600, 6, 0, 0, 1 },
        { "USER mode, walking at 0.5", 2, 13266, 9 * 3600 + 40 * 60, 5, 1, 0.5f, 1 },
    };
    int ok = 1;
    for (unsigned i = 0; i < sizeof(cs) / sizeof(cs[0]); i++) {
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) { int k = curtain_one(&cs[i]); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ok = 0;
    }
    printf("CURTAIN: %s\n", ok ? "HE IS OFFSTAGE AT EVERY TURN, AND THE CAMERA "
           "LANDS ON THE NEXT WINDOW'S START" : "FAILURES (see FAIL above)");
    return ok;
}
#endif

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 400.0;
    g_verbose = getenv("HX_VERBOSE") != NULL;
    if (getenv("HX_LEAD")) g_input_lead = atoi(getenv("HX_LEAD"));
    g_direct = getenv("HX_DIRECT") && atoi(getenv("HX_DIRECT"));
    pl_init();
    for (int i = 0; i < LAT_N; i++)              /* (0.75.0) script 9 */
        k_in_lat[i] = (input_t){ 10.0 + 0.5 * i, 0, (i & 1) ? 2 : 1, 0 };
    k_in_lat[LAT_N] = (input_t){ -1, 0, 0, 0 };
    /* FIELD: the owner's router, 92 days of TSF (cam ~7.96e6 px, float
       spacing 0.5 px), entered 580 s into a window - the rollover comes
       20 s in, then a full window. SMALL: a 1-day TSF. JOIN: B shows
       another screen for 45 s, then enters the walker mid-window.
       REJOIN: B leaves at 120 s and comes back at 150 s. The wall clock
       sits at 09:40 unless a scenario puts it at a threshold: 03:30 is
       inside the 03:00-05:00 synth sky; DUSK crosses 20:00, DAWN 06:00,
       MIDNIGHT 00:00 (the nightly show) - with each panel's own SNTP
       error (+40 / -30 ms), as on real units. SPEED: 'fleet walk speed
       0.5' at 30 s, each panel's exec task waking on its own schedule. */
    const int64_t F = (13266LL * 600 + 580) * 1000000LL;
    const int64_t G = (13266LL * 600 + 300) * 1000000LL;    /* (rc8) mid-window */
    const int64_t S = (144LL * 600 + 580) * 1000000LL;
    const double D = 9 * 3600 + 40 * 60;
    const scen_t sc[] = {
        /* name          tsf0 net in b_on off back  wall   woff0  woff1 spd_at spd px */
        { "FIELD-LAN   ", F, 0, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "FIELD-DTIM  ", F, 1, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "FIELD-LOSS  ", F, 2, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "FIELD-INPUT ", F, 1, 1, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "FIELD-JOIN  ", F, 1, 0, 45, 0, 0,       D, 0, 0, 0, 0, 10 },
        { "FIELD-REJOIN", F, 1, 0, 0, 120, 150,    D, 0, 0, 0, 0, 10 },
        { "SMALL-DTIM  ", S, 1, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "SYNTH-0330  ", F, 1, 0, 0, 0, 0, 3 * 3600 + 30 * 60, 40000, -30000, 0, 0, 10 },
        { "SYNTH-END   ", F, 1, 0, 0, 0, 0, 5 * 3600 - 60, 40000, -30000, 0, 0, 2 },
        { "DUSK-2000   ", F, 1, 0, 0, 0, 0, 20 * 3600 - 60, 40000, -30000, 0, 0, 2 },
        { "DAWN-0600   ", F, 1, 0, 0, 0, 0, 6 * 3600 - 60, 40000, -30000, 0, 0, 2 },
        { "MIDNIGHT    ", F, 1, 0, 0, 0, 0, 24 * 3600 - 90, 40000, -30000, 0, 0, 2 },
        { "SPEED       ", F, 1, 0, 0, 0, 0,        D, 0, 0, 30, 0.5f, 10 },
        /* 0.74.2: the review's breaks, the shows, and the strict rule */
        { "RACE-DTIM   ", F, 1, 2, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "SPEEDS-DTIM ", F, 1, 4, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "LAN-INPUT   ", F, 0, 1, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "LAN-RACE    ", F, 0, 2, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "LAN-SPEEDS  ", F, 0, 4, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "FWTEST      ", F, 1, 3, 0, 0, 0,        D, 0, 0, 0, 0, 2, 300 },
        { "AWAY-DTIM   ", F, 1, 5, 0, 100, 400,    D, 0, 0, 0, 0, 10, 640 },
        { "NYE         ", F, 1, 0, 0, 0, 0, 33 * 86400 + 86040, 40000, -30000,
                                                    0, 0, 4, 1320 },
        /* 0.74.2 W10: the owner's AP with the fast path - inputs must be
           STRICT as on a plain LAN (0.75.0: healed within STRICT_HEAL_US;
           until then no frame after an input could differ) */
        { "FIELD-FAST  ", F, 3, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "INPUT-FAST  ", F, 3, 1, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "RACE-FAST   ", F, 3, 2, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "SPEEDS-FAST ", F, 3, 4, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "LOSS-FAST   ", F, 4, 1, 0, 0, 0,        D, 0, 0, 0, 0, 10 },
        { "AWAY-FAST   ", F, 3, 5, 0, 100, 400,    D, 0, 0, 0, 0, 10, 640 },
        /* the night ride and the door, asked for: every frame of both on
           both panels, strict; and under the synth sky on its own */
        { "EGG-FAST    ", F, 3, 6, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1 },
        { "EGG-DTIM    ", F, 1, 6, 0, 0, 0,        D, 0, 0, 0, 0, 4 },
        { "SYNTH-RIDE  ", F, 3, 6, 0, 0, 0, 3 * 3600 + 30 * 60, 40000, -30000, 0, 0, 2, 0, 1 },
        /* (rc7) THREE PANELS: the middle one takes him from each side and
           hands him to each; consoles on all three (by three, the review's
           R2 race); the middle one away for 300 s; the nightly show */
        { "THREE-LAN   ", F, 0, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10, 0, 0, 3 },
        { "THREE-DTIM  ", F, 1, 0, 0, 0, 0,        D, 0, 0, 0, 0, 10, 0, 0, 3 },
        { "THREE-FAST  ", F, 3, 7, 0, 0, 0,        D, 0, 0, 0, 0, 2, 0, 1, 3 },
        { "THREE-LOSS  ", F, 4, 7, 0, 0, 0,        D, 0, 0, 0, 0, 10, 0, 0, 3 },
        { "THREE-AWAY  ", F, 3, 5, 0, 100, 400,    D, 0, 0, 0, 0, 10, 640, 0, 3 },
        { "THREE-NIGHT ", F, 1, 0, 0, 0, 0, 24 * 3600 - 90, 40000, -30000, 0, 0, 4,
                                                    0, 0, 3, 15000 },
        /* (rc8) HANDS ON THE GLIDE (the rc7 audit's gap): 'fleet walk speed
           0.5' 10 s in; the window turns 300 s in - its camera eases on to
           the next window's start (~144 px: half a window at half speed) -
           and again at 900 s (~120 px: a whole window at 0.8, the speed set
           inside the first glide); inputs from both consoles inside each
           glide's last 3.5 s (the first: a speed change and 'walk auto' - it
           must still land; the second: USER mode, which stands the glide
           down); strict on a plain LAN and on the owner's fast path */
        { "GLIDE-LAN   ", G, 0, 8, 0, 0, 0,        D, 0, 0, 10, 0.5f, 4, 930, 1 },
        { "GLIDE-FAST  ", G, 3, 8, 0, 0, 0,        D, 0, 0, 10, 0.5f, 4, 930, 1 },
        /* ... and behind a DTIM AP, where an input lands late and the panels
           roll back through the glide (an input's heal excepted) */
        { "GLIDE-DTIM  ", G, 1, 8, 0, 0, 0,        D, 0, 0, 10, 0.5f, 4, 930 },
        /* (0.75.0) ONE FRAME: 600 inputs from A on the owner's fast path -
           the median 'walk lat' 33 ms at most, none above 52, A never
           re-running its own input; strict: B, re-running an input it heard
           after drawing its step, heals within STRICT_HEAL_US */
        { "INPUTLAT-FAST", F, 3, 9, 0, 0, 0,       D, 0, 0, 0, 0, 10, 320, 1 },
        /* (0.75.0) THE MATRIX PALETTE, ONE TIME A FRAME: on at 20 s, its
           text at 40 s, the colour wipe back - the glass cross-rendered on
           every frame (its steps, 18 ms to 4.2 s, fall between the two
           panels' moments in a frame now and then: rc13 drew them apart) */
        { "MATRIX-LAN  ", F, 0, 0, 0, 0, 0,        D, 0, 0, 0, 0, 1, 60 },
        { "XREJ", F, 1, 0, 0, 0, 0,                D, 0, 0, 0, 0, 10 },   /* debug */
    };
    if (getenv("HX_CENSUS")) {             /* the ritual census */
        static const char *stn[] = { "WALK", "CLIMB", "LADDER", "SLIDE",
            "FALL", "IDLE", "CROUCH", "JUMP", "LAND", "GOCHAIR", "SETUP",
            "SIT", "PACK", "SHIMMY", "POP", "BASE", "GOFIRE", "FIREB",
            "FIRES", "FIRED", "GOHAM", "HAMS", "HAMI", "HAMD", "RIDE" };
        typedef struct {
            double hours; long steps, enter[32];
            long walkoff, w_high, w_high_top, w_high_top_clear, w_hop, w_high_clear;
            long synth_steps, windows, held;
        } cen_t;
        extern void u0_hx_census(int64_t, double, cen_t *);
        double hours = atof(getenv("HX_CENSUS"));
        g_census = 1;
        /* the TSF the census starts at: the owner's router's (~92 days;
           floats in an absolute world run out of precision there - 0.74.0
           moved in 0.5 px steps), or HX_CENSUS_T0 windows of 600 s */
        long long w0 = getenv("HX_CENSUS_T0") ? atoll(getenv("HX_CENSUS_T0"))
                                              : 13266LL;
        g_t0 = g_now = (w0 * 600) * 1000000LL;
        g_wall0 = DAY0 * 1000000LL;                 /* from midnight */
        u0_hx_setup(0, 2);
        cen_t c;
        u0_hx_census(g_t0, hours, &c);
        /* rates over the steps the census itself ran (a window's entry
           replay - after a held show window - is not counted) */
        double hr = c.steps * 0.033 / 3600.0;
        double shr = c.synth_steps * 0.033 / 3600.0;
        printf("RITUAL CENSUS: %.0f simulated hours (%ld steps = %.2f h "
               "counted; %ld windows, %ld held by a show), 2-panel world, "
               "wall clock from 00:00\n", c.hours, c.steps, hr, c.windows,
               c.held);
        for (int i = 0; i < 25; i++)
            printf("  %-8s entered %8ld times  (%.2f per hour)\n", stn[i],
                   c.enter[i], hr > 0 ? c.enter[i] / hr : 0.0);
        printf("  synth sky (> 0.5): %.2f h counted; RIDE %.2f per synth "
               "hour (one per %.1f synth min)\n", shr,
               shr > 0 ? c.enter[24] / shr : 0.0,
               c.enter[24] ? shr * 60.0 / c.enter[24] : 0.0);
        printf("  walk-offs from a platform: %ld; of those high enough "
               "(fy <= %d): %ld; also top level: %ld; also clear air below: "
               "%ld; preempted by a leap: %ld; high + clear, any level "
               "('walk base' takes these): %ld\n", c.walkoff, 57 - 26,
               c.w_high, c.w_high_top, c.w_high_top_clear, c.w_hop,
               c.w_high_clear);
        return 0;
    }
    int nbad = 0;
    const char *only = getenv("HX_ONLY");     /* debug: one scenario */
    if (!only || !strcmp(only, "FRAMEWAIT")) {
        pid_t pid = fork();
        if (pid == 0) { int k = frame_wait_test(); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) nbad++;
    }
    if (!only || !strcmp(only, "FLIPLINE")) {
        pid_t pid = fork();
        if (pid == 0) { int k = flip_line_test(); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) nbad++;
    }
    if (!only || !strcmp(only, "SKYTURN")) {
        pid_t pid = fork();
        if (pid == 0) { int k = sky_turn_test(); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) nbad++;
    }
#if WK_V3
    if (!only || !strcmp(only, "GROUND")) {
        pid_t pid = fork();
        if (pid == 0) { int k = ground_test(); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) nbad++;
    }
    if (!only || !strcmp(only, "CURTAIN")) {
        pid_t pid = fork();
        if (pid == 0) { int k = curtain_test(); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) nbad++;
    }
#endif
    for (unsigned i = 0; i < sizeof(sc) / sizeof(sc[0]); i++) {
        if (only && strncmp(sc[i].name, only, strlen(only)) != 0) continue;
        if (!only && sc[i].name[0] == 'X') continue;
        scen_t c9 = sc[i];
        if (getenv("HX_OFF")) c9.b_off = atof(getenv("HX_OFF"));
        if (getenv("HX_BACK")) c9.b_back = atof(getenv("HX_BACK"));
        if (getenv("HX_NET")) c9.net = atoi(getenv("HX_NET"));
        if (getenv("HX_PIX")) c9.pix_every = atoi(getenv("HX_PIX"));
        for (int seed = 1; seed <= 3; seed++) {
            if (only && seed > 1) break;
            /* a fresh process per run: no panel state leaks between runs */
            fflush(stdout);
            pid_t pid = fork();
            if (pid < 0) { perror("fork"); return 2; }
            if (pid == 0) {
                res_t r = run(&c9, c9.secs > 0 ? c9.secs : secs,
                              (uint64_t)seed);
                _exit(report(&c9, seed, &r) ? 0 : 1);
            }
            int st = 0;
            waitpid(pid, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                nbad++;
                if (!WIFEXITED(st))
                    printf("%s seed %d | CRASHED (signal %d) | NOT "
                           "PIXEL-PERFECT\n", c9.name, seed, WTERMSIG(st));
            }
        }
    }
    printf("WALKER HARNESS: %s\n", nbad ? "FAILURES" : "ALL PIXEL-PERFECT");
    return nbad ? 1 : 0;
}

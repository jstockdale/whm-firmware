/* WALKER TWO-PANEL HARNESS (0.74.0 release gate).
 *
 * Two panels, each the REAL main/ui.c (tools/walker/unit.c, renamed to
 * u0_/u1_ by run_walker_harness.sh), on one shared TSF timeline. Both
 * render the 60 fps grid like the firmware's ui_frame_wait_div; every
 * packet the walker sends (keyframes 9, camera 10, inputs 11, oracle 16)
 * crosses a simulated Wi-Fi - plain LAN, or an AP that holds broadcasts
 * until the next DTIM beacon (a phone in power save on the same network:
 * 0..307 ms), with or without loss - and lands in the other panel's real
 * rx handler.
 *
 * The question it answers is the owner's: "do our pixels stay drawn in
 * sync across units?" After every grid line both panels have drawn, it
 * compares what each DREW: the camera column (lroundf of the camera) and
 * the walker's pose. A lockstep frame is one where they agree exactly.
 *
 * First, FRAMEWAIT: the real ui_frame_wait_div (every screen's frame
 * waits there) on a scripted clock - steady, link drop mid-wait, link
 * back, AP reboot mid-wait. It must return grid lines on time and never
 * spin (FS-3).
 *
 * usage: walker [seconds]   (prints one line per scenario x seed)
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <sys/wait.h>
#include <unistd.h>
#include "hx.h"

/* the two panels (renamed copies of the same firmware) */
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
    int u##U##_whm_sync_walk_input_send(uint8_t, uint32_t, float);          \
    int u##U##_whm_ui_pattern_set(const char *name);
DECL(0)
DECL(1)
#if CAM_V2
void u0_whm_ui_cam_set(int64_t, uint32_t, float);
void u1_whm_ui_cam_set(int64_t, uint32_t, float);
#else
void u0_whm_ui_cam_set(float);
void u1_whm_ui_cam_set(float);
#endif

/* ---- the world clock ------------------------------------------------ */
static int64_t g_now;           /* true time, on the TSF timeline (us) */
static int64_t g_t0;
static int64_t g_tsf_off[2] = { 2, -3 };      /* TSF read error per unit */
static int64_t g_up0[2] = { 41000000, 977000000 };   /* boot offsets */
static int64_t g_wall0 = 1795858800LL * 1000000LL;   /* 2026-11-27 02:20 */
static int g_unit = -1;          /* the panel currently executing */

/* the frame-wait test (FS-3) scripts the TSF: 0 = shared, 1 = link down
   (esp_wifi_get_tsf_time reads 0), 2 = the AP rebooted (TSF restarted) */
static int g_tsf_mode;
static int64_t g_tsf_reboot;          /* true time of the AP's reboot */
static int g_fw_test;                 /* delays move time only here */
static long g_fw_delays;
static int g_flip_at = -1, g_flip_to;  /* change mode after N delays */
static jmp_buf g_fw_jail;

int64_t hx_tsf(int u)
{
    if (g_tsf_mode == 1) return 0;
    if (g_tsf_mode == 2) return g_now - g_tsf_reboot + 5000000;
    return g_now + g_tsf_off[u];
}

void hx_delay(int u, int64_t us)
{
    (void)u;
    if (!g_fw_test) return;
    g_now += us;
    if (++g_fw_delays == g_flip_at) g_tsf_mode = g_flip_to;
    if (g_fw_delays > 2000000) longjmp(g_fw_jail, 1);   /* ~400 s spun */
}
int64_t hx_uptime(int u) { return g_now - g_t0 + g_up0[u]; }
int64_t hx_wall_us(int u) { (void)u; return g_wall0 + (g_now - g_t0); }
int hx_is_conductor(int u) { return u == 0; }

/* ---- logging: count what the panels confess ------------------------ */
static struct {
    long snap, odiv, camsnap, storm, handoff, seize, adopt, reentry,
         unexpected, lines;
} g_c[2];
static int g_verbose;
static char g_unexp[256];
/* inputs: the first ~latency after one is NOT expected to be in step -
   the other panel cannot apply what has not reached it yet (B-11: it
   applies on arrival, then the owner's keyframes heal the rest) */
#define INPUT_HEAL_US 1500000
static int64_t g_last_input = INT64_MIN / 2;
static long g_snap_outside;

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
    if (strstr(l, "handoff ->")) g_c[u].handoff++;
    if (strstr(l, "seizing")) g_c[u].seize++;
    if (strstr(l, "adopted - I own")) g_c[u].adopt++;
    if (strstr(l, "re-entry")) g_c[u].reentry++;
    if (g_verbose && (strstr(l, "walker") || strstr(l, "[W]")))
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

void hx_pixel(int u, int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    (void)u; (void)x; (void)y; (void)r; (void)g; (void)b;
}

/* ---- the network ---------------------------------------------------- */
typedef struct {
    int64_t at;
    int to, type;
    union { hx_kf_t kf; hx_cam_t cam; hx_in_t in; hx_or_t orc; } p;
} pkt_t;
#define QN 4096
static pkt_t g_q[QN];
static int g_qn;
static int g_net;               /* 0 LAN, 1 DTIM, 2 DTIM + 10% loss */
static uint64_t g_rng;
static long g_sent, g_lost;
static double rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (double)(g_rng >> 11) / 9007199254740992.0;
}

void hx_net_send(int u, int type, const void *p, int len)
{
    int64_t sent = g_now + 1500;          /* end of the sender's render */
    g_sent++;
    if (g_net == 2 && rnd() < 0.10) { g_lost++; return; }
    int64_t at;
    if (g_net == 0) {
        at = sent + 1000 + (int64_t)(rnd() * 3000.0);
    } else {                              /* AP holds it for the DTIM */
        const int64_t dtim = 307200;
        int64_t up = sent + 1000;
        at = ((up - g_t0 + dtim - 1) / dtim) * dtim + g_t0 +
             500 + (int64_t)(rnd() * 2500.0);
    }
    if (g_qn >= QN) { fprintf(stderr, "queue full\n"); exit(2); }
    pkt_t *k = &g_q[g_qn++];
    k->at = at; k->to = 1 - u; k->type = type;
    memcpy(&k->p, p, (size_t)len);
}

static void deliver(const pkt_t *k)
{
    g_now = k->at;
    g_unit = k->to;
    switch (k->type) {
    case 9: {
        const hx_kf_t *w = &k->p.kf;
        (k->to ? u1_whm_ui_wkb_rx : u0_whm_ui_wkb_rx)(
            w->owner, w->x, w->y, w->st, w->dir, w->timer, w->step, w->tsf,
            w->tgt, w->vx, w->vy, w->spd, w->sdir, w->phase, w->turn_cd,
            w->fresh);
        break;
    }
    case 10:
#if CAM_V2
        (k->to ? u1_whm_ui_cam_set : u0_whm_ui_cam_set)(
            k->p.cam.anchor, k->p.cam.step, k->p.cam.cam);
#else
        (k->to ? u1_whm_ui_cam_set : u0_whm_ui_cam_set)(k->p.cam.cam);
#endif
        break;
    case 11:
        (k->to ? u1_whm_ui_walk_input_rx : u0_whm_ui_walk_input_rx)(
            k->p.in.act, k->p.in.exec_step, k->p.in.arg);
        break;
    case 16:
        (k->to ? u1_whm_ui_oracle_rx : u0_whm_ui_oracle_rx)(
            k->p.orc.step, k->p.orc.a8, k->p.orc.h, k->p.orc.hs);
        break;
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

/* scripted fleet inputs (scenario "I"): what a user does at the console */
typedef struct { double at; int unit; int act; float arg; } input_t;
static const input_t k_inputs[] = {
    { 40.0, 0, 4, 0 },     /* walk jump, from A */
    { 75.0, 1, 2, 0 },     /* walk right, from B */
    { 95.0, 0, 0, 0 },     /* walk auto, from A */
    { 130.0, 1, 5, 9999 }, /* walk to <x> (arg patched to cam + 100) */
    { 170.0, 0, 0, 0 },    /* walk auto */
    { 220.0, 1, 4, 0 },    /* walk jump, from B */
};

typedef struct {
    const char *name;
    int64_t tsf0;
    int net;               /* 0 LAN, 1 DTIM, 2 DTIM + loss */
    int inputs;
    double b_on, b_off, b_back;   /* B shows the walker from b_on; leaves
                                     for another screen at b_off and
                                     comes back at b_back (0 = never) */
} scen_t;

static int b_showing(const scen_t *c, double el)
{
    if (el < c->b_on) return 0;
    if (c->b_off > 0 && el >= c->b_off && (c->b_back <= 0 || el < c->b_back))
        return 0;
    return 1;
}

static res_t run(const scen_t *c, double secs, uint64_t seed)
{
    res_t r = { 0 };
    r.first_bad_frame = -1;
    int64_t bad_since = -1;
    g_net = c->net;
    g_rng = seed * 0x9E3779B97F4A7C15ull + 1;
    g_t0 = c->tsf0;
    g_now = c->tsf0;
    u0_hx_setup(0, 2);
    u1_hx_setup(1, 2);
    const int64_t per = 16667;
    int64_t G = ((c->tsf0 / per) + 1) * per;
    int64_t end = c->tsf0 + (int64_t)(secs * 1e6);
    int ni = 0;
    int was_on = 0;
    int64_t settle_until = 0;
    hx_state_t s[2];
    memset(s, 0, sizeof(s));
    while (G < end) {
        double el = (G - c->tsf0) / 1e6;
        int on[2] = { 1, b_showing(c, el) };
        if (on[1] && !was_on) {               /* B (re)enters the walker */
            g_now = G - 2000; g_unit = 1;
            u1_whm_ui_pattern_set("walker");
            g_unit = -1;
        }
        was_on = on[1];
        /* this grid line: both panels wake within ~0.1-0.3 ms of it */
        int64_t fat[2] = { G + 100 + (int64_t)(rnd() * 200.0),
                           G + 100 + (int64_t)(rnd() * 200.0) };
        int done[2] = { !on[0], !on[1] };
        for (;;) {
            int b = next_pkt();
            int u = !done[0] && (done[1] || fat[0] <= fat[1]) ? 0 : 1;
            if (done[0] && done[1]) u = -1;
            if (b >= 0 && (u < 0 || g_q[b].at < fat[u]) &&
                g_q[b].at < G + per) {
                pkt_t k = g_q[b];
                pop_pkt(b);
                deliver(&k);
                continue;
            }
            if (u < 0) break;
            g_now = fat[u];
            g_unit = u;
            if (u == 0) { u0_hx_frame(G); u0_hx_state(&s[0]); }
            else        { u1_hx_frame(G); u1_hx_state(&s[1]); }
            g_unit = -1;
            done[u] = 1;
        }
        /* scripted inputs, typed at a console between frames */
        if (c->inputs && ni < (int)(sizeof(k_inputs) / sizeof(k_inputs[0])) &&
            el >= k_inputs[ni].at) {
            const input_t *in = &k_inputs[ni++];
            int u = in->unit;
            g_now = G + 5000; g_unit = u;
            g_last_input = g_now;
            float arg = in->act == 5 ? (float)(s[u].cam + 100.0) : in->arg;
            uint32_t ex = (u ? u1_whm_ui_walk_step() : u0_whm_ui_walk_step())
                          + 1;
            (u ? u1_whm_sync_walk_input_send : u0_whm_sync_walk_input_send)(
                (uint8_t)in->act, ex, arg);
            g_unit = -1;
        }
        G += per;
        if (!on[1]) continue;                 /* nothing to compare */
        r.frames++;
        double dc = fabs(s[0].cam - s[1].cam);
        if (dc > r.cam_max) r.cam_max = dc;
        int bad = 0;
        if (s[0].icam != s[1].icam) { r.cam_bad++; bad = 1; }
        if (!same_pose(&s[0], &s[1])) { r.pose_bad++; bad = 1; }
        if (!same_drawn(&s[0], &s[1])) { r.drawn_bad++; bad = 1; }
        if (bad && G - g_last_input > INPUT_HEAL_US && G > settle_until)
            r.bad_outside++;
        if (bad && bad_since < 0) bad_since = G;
        if (!bad && bad_since >= 0) {
            double h = (G - bad_since) / 1e6;
            if (h > r.heal_max) r.heal_max = h;
            bad_since = -1;
        }
        if (bad && getenv("HX_TRACE")) {
            printf("  out of step @%.3fs:\n", el);
            for (int q = 0; q < 2; q++)
                printf("    %c{cam=%.3f x=%.3f y=%.3f vx=%.3f vy=%.3f "
                       "tgt=%.2f spd=%.2f st=%d dir=%d sd=%d ph=%d tm=%d "
                       "cd=%d fr=%d steps=%u own=%d}\n", 'A' + q, s[q].cam,
                       s[q].x, s[q].y, s[q].vx, s[q].vy, s[q].tgt, s[q].spd,
                       s[q].st, s[q].dir, s[q].sdir, s[q].phase, s[q].timer,
                       s[q].turn_cd, s[q].fresh, s[q].steps, s[q].owner);
        }
        if (bad && r.first_bad_frame < 0) r.first_bad_frame = r.frames;
    }
    r.or_ok = s[1].or_ok;
    if (bad_since >= 0) r.bad_outside++;     /* still out at the end */
    return r;
}

/* FS-3: every screen's frame waits in ui_frame_wait_div. It must return
   a grid line, on time, through a link drop and an AP reboot - and never
   spin: 0.73.3 waited on "TSF, or uptime when TSF reads 0" for a deadline
   set on TSF, so a drop or a reboot froze the display. */
static int frame_wait_test(void)
{
    const int64_t per = 16667;
    struct { const char *what; int flip_after; int to; } st[] = {
        { "steady TSF          ", -1, 0 },
        { "link drops mid-wait ", 3, 1 },
        { "link back (TSF)     ", 2, 0 },
        { "AP reboots mid-wait ", 3, 2 },
        { "steady after reboot ", -1, 2 },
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

static int report(const scen_t *c, int seed, const res_t *r)
{
    long snaps = g_c[0].snap + g_c[1].snap;
    long odiv = g_c[0].odiv + g_c[1].odiv;
    long cs = g_c[0].camsnap + g_c[1].camsnap;
    long hand = g_c[0].handoff + g_c[1].handoff;
    /* LOCKSTEP: every frame both panels drew is drawn identically - an
       input's heal window excepted; no SNAP outside one; no oracle
       divergence and no camera snap, ever; the walker really crossed
       the bezel and the oracle really judged */
    int lock = r->bad_outside == 0 && (c->inputs ||
               (r->cam_bad == 0 && r->pose_bad == 0 && r->drawn_bad == 0));
    int ok = lock && g_snap_outside == 0 && odiv == 0 && cs == 0 &&
             hand > 0 && r->or_ok > 0 &&
             g_c[0].unexpected + g_c[1].unexpected == 0;
    printf("%s seed %d | frames %ld | drawn-out-of-step %ld (camera %ld, "
           "pose %ld; outside an input's heal %ld, longest %.2f s) | cam max "
           "%.3f px | SNAP %ld ORACLE-DIV %ld CAM-SNAP %ld storms %ld | "
           "handoffs %ld seize %ld re-entry %ld | oracle ok %u | sent %ld "
           "lost %ld%s%s | %s\n",
           c->name, seed, r->frames, r->drawn_bad, r->cam_bad, r->pose_bad,
           r->bad_outside, r->heal_max, r->cam_max, snaps, odiv, cs,
           g_c[0].storm + g_c[1].storm, hand, g_c[0].seize + g_c[1].seize,
           g_c[0].reentry + g_c[1].reentry, r->or_ok, g_sent, g_lost,
           g_unexp[0] ? " | UNSTUBBED: " : "", g_unexp,
           ok ? "LOCKSTEP" : "OUT OF STEP");
    fflush(stdout);
    return ok;
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 400.0;
    g_verbose = getenv("HX_VERBOSE") != NULL;
    /* FIELD: the owner's router, 92 days of TSF (cam ~7.96e6 px, float
       spacing 0.5 px), entered 580 s into a window - the rollover comes
       20 s in, then a full window. SMALL: a 1-day TSF. JOIN: B shows
       another screen for 45 s, then enters the walker mid-window.
       REJOIN: B leaves at 120 s and comes back at 150 s. */
    const int64_t F = (13266LL * 600 + 580) * 1000000LL;
    const int64_t S = (144LL * 600 + 580) * 1000000LL;
    const scen_t sc[] = {
        { "FIELD-LAN   ", F, 0, 0, 0, 0, 0 },
        { "FIELD-DTIM  ", F, 1, 0, 0, 0, 0 },
        { "FIELD-LOSS  ", F, 2, 0, 0, 0, 0 },
        { "FIELD-INPUT ", F, 1, 1, 0, 0, 0 },
        { "FIELD-JOIN  ", F, 1, 0, 45, 0, 0 },
        { "FIELD-REJOIN", F, 1, 0, 0, 120, 150 },
        { "XREJ", F, 1, 0, 0, 0, 0 },          /* debug: HX_OFF/HX_BACK */
        { "SMALL-DTIM  ", S, 1, 0, 0, 0, 0 },
    };
    int nbad = 0;
    const char *only = getenv("HX_ONLY");     /* debug: one scenario */
    if (!only || !strcmp(only, "FRAMEWAIT")) {
        pid_t pid = fork();
        if (pid == 0) { int k = frame_wait_test(); fflush(stdout); _exit(k ? 0 : 1); }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) nbad++;
    }
    for (unsigned i = 0; i < sizeof(sc) / sizeof(sc[0]); i++) {
        if (only && strncmp(sc[i].name, only, strlen(only)) != 0) continue;
        if (!only && sc[i].name[0] == 'X') continue;
        scen_t c9 = sc[i];
        if (getenv("HX_OFF")) c9.b_off = atof(getenv("HX_OFF"));
        if (getenv("HX_BACK")) c9.b_back = atof(getenv("HX_BACK"));
        if (getenv("HX_NET")) c9.net = atoi(getenv("HX_NET"));
        for (int seed = 1; seed <= 3; seed++) {
            if (only && seed > 1) break;
            /* a fresh process per run: no panel state leaks between runs */
            pid_t pid = fork();
            if (pid < 0) { perror("fork"); return 2; }
            if (pid == 0) {
                res_t r = run(&c9, secs, (uint64_t)seed);
                _exit(report(&c9, seed, &r) ? 0 : 1);
            }
            int st = 0;
            waitpid(pid, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                nbad++;
                if (!WIFEXITED(st))
                    printf("%s seed %d | CRASHED (signal %d) | OUT OF STEP\n",
                           sc[i].name, seed, WTERMSIG(st));
            }
        }
    }
    printf("WALKER HARNESS: %s\n", nbad ? "FAILURES" : "ALL LOCKSTEP");
    return nbad ? 1 : 0;
}

/* ONE PANEL for the walker harness: the REAL firmware source, unmodified,
 * compiled for the host against tools/walker/stubinc, plus accessors.
 * run_walker_harness.sh compiles this once and renames every global
 * symbol it defines or references (libc excepted) to u0_/u1_: two panels
 * in one process, each with its own statics and its own stubs/clock. */
#include "ui.c"
#include "hx.h"

void hx_setup(int idx, int n)
{
    /* the UI task sets the glass size at its start; it never runs here.
       Without this, W = H = 0 and wk_px() drew NOTHING - only the sky's
       whole-screen fill reached the framebuffer (caught by the unpainted-
       pixel check the first time the synth sky skipped that fill) */
    W = whm_display_width();
    H = whm_display_height();
    whm_ui_wander_set((uint8_t)idx, (uint8_t)n, 60);
}

void hx_frame(int64_t t) { pat_walker(t); }

void hx_state(hx_state_t *o)
{
    o->cam = s_cam_acc;
    o->icam = (int)lroundf((float)s_cam_acc);
    o->x = s_wk.x; o->y = s_wk.y; o->vx = s_wk.vx; o->vy = s_wk.vy;
    o->tgt = s_wk.tgt; o->spd = s_wk.spd;
    o->st = s_wk.st; o->dir = s_wk.dir; o->sdir = s_wk.sdir;
    o->phase = s_wk.phase; o->timer = s_wk.timer;
    o->turn_cd = s_wk.turn_cd; o->fresh = s_wk.fresh;
    o->steps = s_wk_steps;
    o->anchor = s_wk_anchor;
    o->owner = s_wko.owner;
    o->own = wk_i_own() ? 1 : 0;
    o->kf_ok = s_wkf_ok; o->kf_snap = s_wkf_snap; o->kf_stale = s_wkf_stale;
    o->or_ok = s_or_ok;
    o->wlx = (int)lroundf(s_wk.x) - ((int)lroundf((float)s_cam_acc) +
                                     (int)s_w_idx * 64);
#if WK_V3
    o->org = s_org_abs;
    o->rollbacks = s_wk_rollbacks; o->resyncs = s_wk_resyncs;
    o->wld_ok = s_wk_wld_ok; o->wld_defer = s_wk_wld_defer;
    o->wld_stale = s_wk_wld_stale;
#endif
}

/* the frame grid's wait, exercised directly (FS-3): every screen's frame
   goes through it */
int64_t hx_frame_wait(int div) { return ui_frame_wait_div(div); }
#if HX_FS5
/* the flip at the line (0.74.2, FS-5): the wait that wakes ahead, the
   wait for the line, and the tallies the [W] line prints */
int64_t hx_frame_wait_ex(int div, int64_t ahead)
{
    return ui_frame_wait_ex(div, ahead);
}
void hx_line_wait(int64_t tf) { ui_line_wait(tf); }
int hx_fw_tsf(void) { return s_fw_tsf ? 1 : 0; }
void hx_ln_tally(uint32_t *late, uint32_t *late_max, uint32_t *lost)
{
    *late = s_ln_late; *late_max = s_ln_late_max; *lost = s_ln_lost;
}
/* a flip and its splice hold (the present every frame ends in) */
void hx_present(int64_t tf) { ui_present(tf); }
#endif


/* PIXEL-PERFECT (0.74.1): draw the OTHER strip from this panel's own state
   at the same grid line - called only in a throwaway forked child */
void hx_render_as(int idx, int64_t t)
{
    s_w_idx = (uint8_t)idx;
    pat_walker(t);
}

/* THE RITUAL CENSUS (0.74.1): step ONE panel's real sim for simulated days
   - no glass, no network - and count every state the walker enters, plus,
   at every walk-off from a platform, which of the BASE-jump gates held.
   The owner: "I have never seen our walker base jump." This answers how
   often each ritual can happen at all, from the code itself. */
extern void hx_census_clock(int64_t t);       /* -> driver (stubs.c) */
typedef struct {
    double hours;
    long steps, enter[32];
    long walkoff, w_high, w_high_top, w_high_top_clear, w_hop, w_high_clear;
    long synth_steps, windows, held;   /* 0.74.2: steps under the synth sky
                                          (> 0.5), windows, held windows */
} hx_census_t;

void hx_census(int64_t tsf0, double hours, hx_census_t *o)
{
    memset(o, 0, sizeof(*o));
    o->hours = hours;
    int64_t end = tsf0 + (int64_t)(hours * 3600e6);
    int64_t t = tsf0;
    while (t < end) {
        hx_census_clock(t);
        pat_walker(t);                 /* resets/replays at each window */
        o->windows++;
        /* a show HOLDS its window past the 600 s turn (0.74.2, W6): the
           window runs to wk_window_end(), not to the next 600 s line -
           stepping to the line and asking for "the next window" there
           re-entered the held one forever (the census hung at the first
           midnight show) */
#if WK_V3
        uint32_t win = wk_last_counter(s_wk_anchor) + 1u;
        if (wk_window_end(s_wk_anchor) > (s_wk_anchor + 1) * WK_ANCHOR_US)
            o->held++;
#else                                  /* an older tree: no held windows */
        uint32_t win = (uint32_t)(WK_ANCHOR_US / WK_TICK_US);
#endif
        while (s_wk_steps < win) {
            int64_t ts = s_wk_anchor * WK_ANCHOR_US +
                         (int64_t)(s_wk_steps + 1) * WK_TICK_US;
            if (ts >= end) break;
            hx_census_clock(ts);
            __typeof__(s_wk) pre = s_wk;
            wk_advance_one(ts, s_w_n);
            s_wk_steps++;
            o->steps++;
#if WK_V3
            if (wk_synth_at(ts) > 0.5f) o->synth_steps++;
#endif
            if (s_wk.st != pre.st && s_wk.st < 32) o->enter[s_wk.st]++;
            int fy = (int)lroundf(pre.y);
            /* the walk-off branch: WALK on a platform, then FALL, BASE or
               one of its two hop variants (leap -1.5, hop-off -1.0) */
            if (pre.st == WK_WALK && fy < WK_GROUND &&
                (s_wk.st == WK_FALL || s_wk.st == WK_BASE ||
                 (s_wk.st == WK_JUMP && (s_wk.vy == -1.5f || s_wk.vy == -1.0f)))) {
                o->walkoff++;
                if (s_wk.st == WK_JUMP && s_wk.vy == -1.5f) o->w_hop++;
                float x2 = pre.x + (float)pre.dir * pre.spd;
                if (fy <= WK_GROUND - 26) {
                    o->w_high++;
                    float sx = s_wk.x; s_wk.x = x2;
                    bool top = wk_base_top(fy);
                    bool clr = wk_base_clear(x2, fy, pre.dir);
                    s_wk.x = sx;
                    if (clr) o->w_high_clear++;
                    if (top) { o->w_high_top++; if (clr) o->w_high_top_clear++; }
                }
            }
        }
        /* next window: the first instant past this one's end */
#if WK_V3
        int64_t nt = wk_window_end(s_wk_anchor) + 1;
#else
        int64_t nt = (s_wk_anchor + 1) * WK_ANCHOR_US + 1;
#endif
        if (nt <= t) nt = t + WK_ANCHOR_US;     /* never stand still */
        t = nt;
    }
}

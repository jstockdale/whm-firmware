/* ONE PANEL for the walker harness: the REAL firmware source, unmodified,
 * compiled for the host against tools/walker/stubinc, plus accessors.
 * run_walker_harness.sh compiles this once and renames every global
 * symbol it defines or references (libc excepted) to u0_/u1_/u2_: three
 * panels in one process (a run uses two or three), each with its own
 * statics and its own stubs/clock. */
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
    o->mx = (int)s_mx;                 /* (0.75.0) */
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

#if WK_V3
/* THE GROUND HOLDS (0.74.2-rc5): ONE panel's real sim through whole
   windows with user inputs fed at their steps, as the fleet's inputs
   arrive - and every step that ends with him in WALK and nothing under
   his feet counted. The owner's bench (17:24:46-17:25:01, window 13355,
   three panels): 'walk jump' as he climbed a ladder, then 'walk l',
   'walk r', 'walk jump' - USER mode walked him off a platform's end and
   on along the air, 22 px up, until it ran out (since P1, v0.44.0). */
typedef struct { uint32_t step; uint8_t act; float arg; } hx_gin_t;
typedef struct {
    long windows, steps, inputs, user_steps;
    long air, air_run;              /* WALK with nothing under him: the
                                       steps, and the longest run */
    long user_falls, lips, rim_stops, plat_jumps;
    long bounces;                   /* one 'walk to', a long jump back */
} hx_ground_t;

static void hx_g_window(int64_t a, const hx_gin_t *in, int nin,
                        hx_ground_t *o)
{
    int64_t t = a * WK_ANCHOR_US + 1000;
    hx_census_clock(t);
    pat_walker(t);                          /* the window's respawn */
    o->windows++;
    uint32_t win = wk_last_counter(s_wk_anchor) + 1u;
    int k = 0;
    long run = 0;
    int jd = 0;                     /* this 'walk to's last long jump */
    while (s_wk_steps < win) {
        /* an input reaches the log a few steps before its step, as one
           from the wire does (the log holds 48: fed as they come) */
        while (k < nin && in[k].step <= s_wk_steps + 3) {
            whm_ui_walk_input_rx2(in[k].act, a, in[k].step, in[k].arg);
            wk_inputs_drain();
            o->inputs++;
            k++;
        }
        int64_t ts = s_wk_anchor * WK_ANCHOR_US +
                     (int64_t)(s_wk_steps + 1) * WK_TICK_US;
        hx_census_clock(ts);
        __typeof__(s_wk) pre = s_wk;
        __typeof__(s_wkc) prec = s_wkc;
        wk_advance_one(ts, s_w_n);
        s_wk_steps++;
        o->steps++;
        bool user = pre.st == WK_WALK && prec.mode == 1 &&
                    s_wk_steps - 1 < prec.until;
        if (user) o->user_steps++;
        if (user && s_wk.st == WK_FALL) o->user_falls++;
        if (user && s_wk.st == WK_CROUCH && !prec.jump) o->lips++;
        if (user && s_wk.st == WK_CROUCH && prec.jump &&
            lroundf(pre.y) < WK_GROUND) o->plat_jumps++;
        if (prec.seek && !s_wkc.seek && wk_in_open_gap(prec.seekx))
            o->rim_stops++;
        /* one 'walk to' crosses every gap on its way, each once: a long
           jump back the way the last one went is a bounce */
        if (!s_wkc.seek || s_wkc.mode != 1 || s_wkc.seekx != prec.seekx ||
            !prec.seek)
            jd = 0;
        if (s_wkc.seek && s_wk.st == WK_CROUCH && pre.st != WK_CROUCH) {
            if (jd && s_wk.dir != jd) o->bounces++;
            jd = s_wk.dir;
        }
        if (s_wk.st == WK_WALK &&
            !wk_support(s_wk.x, (int)lroundf(s_wk.y))) {
            o->air++;
            if (++run > o->air_run) o->air_run = run;
        } else {
            run = 0;
        }
    }
}

/* the owner's bench, replayed: One's four inputs at the steps it sent
   them ('walk: jump @step 15459' ...), the window 3 panels wide */
void hx_ground_bench(hx_ground_t *o)
{
    static const hx_gin_t in[] = {
        { 15459, 4, 0.0f }, { 15612, 1, 0.0f },
        { 15764, 2, 0.0f }, { 15916, 4, 0.0f },
    };
    memset(o, 0, sizeof(*o));
    hx_g_window(13355, in, 4, o);
}

/* and a driven walker: every 2-8 s one of left, right, stop, jump, or
   'walk to' a point of the glass (or just off it), for nwin windows */
void hx_ground_fuzz(int64_t a0, int nwin, uint32_t seed, hx_ground_t *o)
{
    static hx_gin_t in[400];
    memset(o, 0, sizeof(*o));
    uint32_t r = seed * 2654435761u + 12345u;
    for (int w = 0; w < nwin; w++) {
        int64_t a = a0 + w;
        int nin = 0;
        uint32_t st = 30;
        uint32_t last = (uint32_t)(WK_ANCHOR_US / WK_TICK_US) - 40u;
        while (nin < 400) {
            r = r * 1664525u + 1013904223u;
            st += 60u + (r >> 8) % 180u;
            if (st >= last) break;
            r = r * 1664525u + 1013904223u;
            uint8_t act = (uint8_t)(1u + (r >> 9) % 5u);   /* 1..5 */
            float arg = 0.0f;
            if (act == 5) {                 /* the absolute world's x */
                r = r * 1664525u + 1013904223u;
                double cam = (double)a * 600.0 + (double)st * 0.033;
                arg = (float)(cam - 20.0 + (double)((r >> 8) % 232u));
            }
            in[nin].step = st; in[nin].act = act; in[nin].arg = arg;
            nin++;
        }
        hx_g_window(a, in, nin, o);
    }
}
#endif

#if WK_V3
/* THE CURTAIN (0.74.2-rc6; the owner, 18:46: "hiding the reset by having
   him walk off screen is completely acceptable"). ONE panel's real sim
   through whole windows; the driver renders the frames that matter - the
   window's first (the respawn) and last (the turn), and its middle - with
   him and without him, and counts the pixels that are his. Here: each
   window's steps, and when anything of him could be on the glass (the
   renderer's own reach: the sprite 6 px past a strip, the ride's trail
   24, any ritual's props). */
typedef struct {
    int64_t t_open, t_mid, t_last, t_end;   /* frames; the window's end */
    uint32_t win, exit_step, first_on, last_on;
    int held, exit_seen;
    uint8_t st_exit, st_end;
    /* (rc7) the land at the turn: the absolute camera after the window's
       last step, and the next window's origin - where it starts; and the
       land a camera at an even 1.0 px/s has there (the 33-66 ms from the
       last counter to the next window's first: 0.04-0.07 px) */
    double cam_last, org_next, land_nat;
} hx_cur_t;
static int hx_on_stage(void)
{
    if (s_wk.st == WK_SETUP || s_wk.st == WK_SIT || s_wk.st == WK_PACK ||
        s_wk.st == WK_FIREB || s_wk.st == WK_FIRES || s_wk.st == WK_FIRED ||
        s_wk.st == WK_HAMS || s_wk.st == WK_HAMI || s_wk.st == WK_HAMD)
        return 1;                             /* props: count them on */
    int wl = (int)lroundf(s_wk.x) - (int)lroundf((float)s_cam_acc);
    int gl = 64 * (int)s_w_n, reach = s_wk.st == WK_RIDE ? 24 : 6;
    return wl >= -reach && wl <= gl + reach;
}
/* the window that holds TSF t: respawned, at its first frame */
void hx_cur_open(int64_t t, hx_cur_t *o)
{
    memset(o, 0, sizeof(*o));
    hx_census_clock(t);
    pat_walker(t);
    o->t_open = t;
    o->win = wk_last_counter(s_wk_anchor) + 1u;
    o->t_end = wk_window_end(s_wk_anchor);
    o->held = o->t_end > (s_wk_anchor + 1) * WK_ANCHOR_US;
    o->t_mid = s_wk_anchor * WK_ANCHOR_US + (int64_t)(o->win / 2) * WK_TICK_US + 1000;
    o->t_last = s_wk_anchor * WK_ANCHOR_US + (int64_t)o->win * WK_TICK_US + 1000;
    o->first_on = o->last_on = UINT32_MAX;
    if (hx_on_stage()) o->first_on = o->last_on = 0;
}
/* step on to 'to' (the window's own counter; at most its end) */
void hx_cur_run(uint32_t to, hx_cur_t *o)
{
    if (to > o->win) to = o->win;
    while (s_wk_steps < to) {
        int64_t ts = s_wk_anchor * WK_ANCHOR_US +
                     (int64_t)(s_wk_steps + 1) * WK_TICK_US;
        hx_census_clock(ts);
#ifdef WK_EXIT_PAD_STEPS                /* a tree with the curtain (rc6) */
        if (!o->exit_seen && wk_curtain(ts, s_w_n) == WK_CUR_EXIT) {
            o->exit_seen = 1;
            o->exit_step = s_wk_steps;
            o->st_exit = s_wk.st;
        }
#endif
        wk_advance_one(ts, s_w_n);
        s_wk_steps++;
        if (hx_on_stage()) {
            o->last_on = s_wk_steps;
            if (o->first_on == UINT32_MAX) o->first_on = s_wk_steps;
        }
    }
    o->st_end = s_wk.st;
    o->cam_last = wk_cam_abs();
    int64_t an = wk_window_of(o->t_end);
    o->org_next = (double)llround((double)an * ((double)WK_ANCHOR_US / 1e6) *
                                  (double)WK_CAM_SPD);
    o->land_nat = o->org_next - (double)s_org_abs -
                  (double)(o->win - 1u) * WK_CAM_PX;
}
/* (rc9) a walk input in this window's log at its step, as one from the wire
   arrives (USER mode near the turn: the curtain wins). act 5 (walk to):
   arg is px right of the glass's left edge - or, negative, that fraction
   of the glass's width - made world-x here */
void hx_cur_input(uint8_t act, uint32_t step, float arg)
{
    if (act == 5)
        arg = (float)(wk_cam_abs() + (arg < 0 ? -(double)arg * 64.0 * s_w_n
                                              : (double)arg));
    whm_ui_walk_input_rx2(act, s_wk_anchor, step, arg);
    wk_inputs_drain();
}
/* (rc7) the walk speed in force from this window on: as an input at its
   step 0 would set it (act 6), and a turn carries it on */
void hx_cur_speed(float v)
{
    s_spd_user = v;
    s_scr_from = s_scr_to = v;
    s_scr_step = 0;
    s_wk_scroll = v;
}
/* the frame at t on strip idx - with him, or with him nowhere (away: his
   pose, his props and his ripple gone for this one frame; called in a
   throwaway child) */
void hx_render_strip(int idx, int64_t t, int away)
{
    __typeof__(s_wk) keep = s_wk;
    int64_t rk = s_wk_ripple_ts;
    s_w_idx = (uint8_t)idx;
    if (away) {
        s_wk.x = -100000.0f;
        s_wk.st = WK_WALK;
        s_wk_ripple_ts = 0;
    }
    hx_census_clock(t);
    pat_walker(t);
    s_wk = keep;
    s_wk_ripple_ts = rk;
}
#endif

/* THE PARALLAX AT THE TURN (0.74.2-rc5): the layers drawn against the
   camera - the sky (sun, moon, stars, clouds, comets), the wonders, the
   trees, the birds - for the camera at 'cam' px into window 'anchor', at
   TSF t, on strip idx. One absolute camera must draw one picture,
   whichever window it is counted in (the 0.74.2 turn jumped every layer
   back k x 600 px). */
void hx_layers(int64_t anchor, float cam, int64_t t, int idx)
{
    hx_census_clock(t);
    wk_origin_set(anchor);
    s_cam_acc = cam;
    s_w_idx = (uint8_t)idx;
    s_sky_off_s = INT64_MIN;             /* this case's wall clock */
    s_sky_off_ui = INT64_MIN;
    wk_sky_prime();
    float f = wk_daylight_at(t);
    wk_sky(t, cam, idx, f);
    wk_wonders(t, cam, idx, f);
    wk_flora(cam, idx, f, t);
    wk_birds(t, cam, idx, f, wk_synth_at(t));
}

/* ONE PANEL for the walker harness: the REAL firmware source, unmodified,
 * compiled for the host against tools/walker/stubinc, plus accessors.
 * run_walker_harness.sh compiles this once and renames every global
 * symbol it defines or references (libc excepted) to u0_/u1_: two panels
 * in one process, each with its own statics and its own stubs/clock. */
#include "ui.c"
#include "hx.h"

void hx_setup(int idx, int n)
{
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
}

/* the frame grid's wait, exercised directly (FS-3): every screen's frame
   goes through it */
int64_t hx_frame_wait(int div) { return ui_frame_wait_div(div); }


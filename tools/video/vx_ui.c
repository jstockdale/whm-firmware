/* The REAL main/ui.c, unmodified, plus the harness's UI task (see
 * vx_media.c). hv_ui_loop is NOT ui.c's loop: it keeps what decides what a
 * panel shows - the mode/pattern state, the real frame wait, the real
 * present (flip) and the media hooks - and draws every screen and every
 * other pattern as a one-colour sentinel the driver can name. The release
 * gate pins ui.c's own loop to the same media lines in the same order. */
#include "ui.c"
#include "hv.h"
void hv_draw_mark(int on);             /* stubs.c: per unit */

void hv_ui_loop(void *arg)
{
    (void)arg;
    for (;;) {
#if !HV_OLD
        if (s_mode != M_BOOT) whm_media_poll();            /* = ui.c */
#endif
        ui_mode_t mode = s_mode;
        if (mode == M_SCR_AUTO || mode == M_SCR_HOLD) {
            int64_t tf = ui_frame_wait_div(2);
            whm_display_fill(HV_SCR_R, (uint8_t)s_screen, HV_SCR_B);
            ui_present(tf);
            continue;
        }
        if (mode == M_PAT_HOLD && s_pattern == P_MEDIA) {   /* = ui.c */
#ifdef WHM_MEDIA_AHEAD_US               /* (0.76.0-rc11) drawn ahead, flipped AT its line */
            int64_t tf = ui_media_wait();
            hv_draw_mark(1);            /* frame wait returned: in the draw */
            ui_media_draw(tf);          /* ui.c's own: the tick and the line's second look */
            ui_present_ex(tf, true);
#else                                   /* a tree before rc11 */
            int64_t tf = ui_frame_wait_div(1);
            hv_draw_mark(1);
            whm_media_tick(tf);
            ui_present(tf);
#endif
            hv_draw_mark(0);
#if !HV_OLD
            whm_media_after_present();
#endif
            continue;
        }
        int64_t tf = ui_frame_wait_div(1);
        whm_display_fill(HV_PAT_R, (uint8_t)s_pattern, HV_PAT_B);
        ui_present(tf);
    }
}

int hv_ui_mode(void) { return (int)s_mode; }
int hv_ui_pattern(void) { return (int)s_pattern; }
int hv_ui_screen(void) { return (int)s_screen; }
int hv_ui_is_screens(void) { return s_mode == M_SCR_AUTO || s_mode == M_SCR_HOLD; }
int hv_ui_pat_media(void) { return s_mode == M_PAT_HOLD && s_pattern == P_MEDIA; }
int hv_ui_pat_idx(const char *n)
{
    for (int i = 0; i < P_COUNT; i++) if (!strcmp(k_pat_names[i], n)) return i;
    return -1;
}
int hv_ui_scr_idx(const char *n)
{
    for (int i = 0; i < SCR_COUNT; i++) if (!strcmp(k_scr_names[i], n)) return i;
    return -1;
}
void hv_ui_reset_wander_cache(void) { s_w_loaded = false; s_w_idx = 0; s_w_n = 1; }
#if HV_WKQ
/* the walker inputs waiting for the render task (no walker runs here, so
   nothing takes them: the count only grows, to the queue's 32) */
int hv_ui_wkq_n(void) { return (int)s_wkq_n; }
#endif
/* (rc9) the fleet sky clock's offset (UTC - TSF, whole seconds; INT64_MIN
   unset): a spoofed announce set it on rc8 */
int64_t hv_ui_sky_off(void) { return s_sky_off_s; }
/* (rc9) the NYE takeover's join count: a forged one moved it on rc8 */
uint32_t hv_ui_nye_seq(void) { return s_nyex.seq; }

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE SCREEN SIMULATOR (0.74.2-rc10): ONE PANEL - the REAL main/ui.c,
 * unmodified, compiled for the host, and the frames its UI task draws.
 * run_screens.sh renames ui.c's printf/puts/putchar and its wall-clock
 * reads (gettimeofday, time) to stubs.c's stand-ins; everything else ui.c
 * calls outside itself is a stand-in in stubs.c or a loud one (a call to
 * a loud one fails the frame). */
#include "ui.c"
#include "sx.h"

void sx_setup(void)
{
    W = whm_display_width();           /* the UI task's first act */
    H = whm_display_height();
}

/* one frame of the screens line, as ui_task draws it (its in_screens
   branch): the line's time, clear, the screen, the 2 px status bar, then
   ui_present's overlay */
void sx_screens(const char *scr, bool entering, int64_t t, bool tsf_line)
{
    s_frame_t = t;
    s_fw_tsf = tsf_line;               /* the clock the frame wait used */
    s_mode = M_SCR_HOLD;
    whm_display_clear();
    if (!strcmp(scr, "home")) scr_home(entering);
    else if (!strcmp(scr, "music")) scr_music();
    status_edges_and_bar();
    ui_overlay_draw(0);
}

/* one frame of the text line (ui_task, M_TEXT): clear, scr_text(tf) */
void sx_text(int64_t t, bool tsf_line)
{
    s_fw_tsf = tsf_line;
    s_mode = M_TEXT;
    whm_display_clear();
    scr_text(t);
}

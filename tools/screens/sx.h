/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE SCREEN SIMULATOR (0.74.2-rc10): one panel's world - everything
 * outside main/ui.c that the screens it draws ask about. driver.c sets it
 * before each frame; stubs.c answers from it. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "mp3_player.h"

typedef struct {
    int64_t tsf;                 /* the fleet clock (TSF, us); <= 0: none */
    int64_t up_off, wall_off;    /* uptime = t + up_off, UTC = t + wall_off */
    int64_t up, wall;            /* this frame's (set from t) */
    bool sd, sd_maint, imu, env, rtc;
    bool sta, con;               /* station mode; associated */
    char ip[20], ssid[33];
    int ts;                      /* whm_timesync_state_t */
    bool flockwall;
    int role;                    /* whm_sync_role_t */
    int64_t cage;                /* conductor age, us (-1: none) */
    int ap_sta;
    int b_role, b_fresh, b_stale;    /* whm_sync_brief */
    uint32_t b_aage;
    /* the player */
    int mst, midx, mcount;       /* whm_mp3_state_t, current track, count */
    char title[48], artist[48], fname[96];
    uint32_t pos, dur;           /* whm_mp3_progress, s */
    bool art_on;
    uint8_t art[64 * 64 * 3];
    whm_mp3_show_t show;
    /* the console ('c <line>' runs the tree's own cmd_mp3) */
    char me[17];                 /* whm_sync_node_name() */
    bool line_ctx, line_bc;      /* run as a fleet line; a broadcast one */
    char line_org[17];           /* ...sent by */
} sx_world_t;

extern sx_world_t g_sx;
/* the glass: 64 px wide as a panel's; wider ('glass <w>' - up to a strip
   of 8) only as check.py's oracle - the same code drawing a whole strip
   on one glass, against which the panels' slices are stitched */
#define SX_GW_MAX (8 * 64)
extern int g_gw;
extern uint8_t g_fb[SX_GW_MAX * 64 * 3];
extern unsigned g_sx_unexpected;     /* loud stand-ins called this frame */
void sx_unexpected(const char *sym);
void sx_settings_reset(void);
/* the console's output, caught while a 'c' line runs */
void sx_capture(bool on);
const char *sx_captured(size_t *n);

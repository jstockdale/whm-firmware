/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef enum { WHM_MP3_STOPPED, WHM_MP3_PLAYING, WHM_MP3_PAUSED } whm_mp3_state_t;

esp_err_t whm_mp3_init(void);           /* start the player task */

/* ---- Mode A: the fleet SHOW (docs/MP3.md) ---------------------------
 * One unit CONDUCTS (plays pristine, beacons its phase); every other
 * unit FOLLOWS (resamples to hold that phase). Whoever issues a fleet
 * verb conducts. verb: play|next|prev|pause|resume|stop; arg = track
 * index for play (-1 = current). msg gets a one-line human answer. */
esp_err_t whm_mp3_fleet(const char *verb, int arg, char *msg, size_t mn);
typedef struct {
    bool     active, master, awaiting, locked, paused;
    char     conductor[17];
    char     track[64];          /* the show's track (or the paused one) */
    int64_t  paused_pos_us;
    int32_t  err_us;             /* smoothed follower error */
    float    ppm;                /* servo output */
    uint32_t steps, beacons;
    int32_t  beacon_age_ms;      /* -1: none yet */
    /* (rc10) for the music screen's one display across the strip
       ('mp3 span', 'mp3 layout wall'): the same on every unit of a show */
    int64_t  epoch;              /* the show's downbeat (TSF); once paused,
                                    the last show's */
    int64_t  start_us;           /* the track position at that downbeat */
    bool     here;               /* this unit has the show's track (or the
                                    paused one) open as its current track */
} whm_mp3_show_t;
void      whm_mp3_show(whm_mp3_show_t *o);
bool      whm_mp3_show_brief(bool *master, bool *awaiting, bool *locked,
                             int32_t *err_us, float *ppm); /* = active */
void      whm_mp3_ui_toggle(void);      /* panel gestures: show-aware */
void      whm_mp3_ui_next(void);
/* rx-task entry points (sync.c) */
void      whm_mp3_on_play_pkt(const char *from, uint8_t flags,
                              int64_t start_tsf, int64_t start_us,
                              const char *name, const char *sha);
void      whm_mp3_a_on_beacon(const char *from, int64_t epoch,
                              int64_t tsf, int32_t phase_us);
bool      whm_mp3_is_master(void);
esp_err_t whm_mp3_track_fname(int idx, char *out, size_t len);
int64_t   whm_mp3_sync_err_us(void);    /* INT64_MIN unless following */
esp_err_t whm_mp3_dj_start(int n);      /* Mode B: play + stream */
void      whm_mp3_dj_stop(void);
void      whm_mp3_now_title(char *out, size_t n);
void      whm_mp3_diag(bool on);
bool      whm_mp3_dj_active(void);
/* Mode B follower: true while tuned to a DJ (its name, the stream rate) */
bool      whm_mp3_b_listening(char *dj, size_t n, uint32_t *rate);
void      whm_mp3_b_on_pkt(const char *from, uint32_t rate, uint8_t ch,
                           bool playing, const char *title);
float     whm_mp3_sync_ppm(void);      /* servo rate, +-ppm */
esp_err_t whm_mp3_scan(void);          /* (re)scan /sdcard/media */
int       whm_mp3_count(void);
void      whm_mp3_invalidate(void);
esp_err_t whm_mp3_track_info(int idx, char *title, size_t tl,
                             char *artist, size_t al);
void      whm_mp3_play(int idx);       /* -1 = current/first */
void      whm_mp3_stop(void);
void      whm_mp3_toggle(void);        /* play/pause */
void      whm_mp3_next(void);
void      whm_mp3_prev(void);
void      whm_mp3_set_vol(uint8_t pct);
uint8_t   whm_mp3_vol(void);
/* (0.76.0-rc15) the stereo across the panels for the music: off (the
   default) every panel plays both channels mixed; on, each its share by its
   place in the strip (whm_spread.h). Saved (NVS mp3_spread). */
void      whm_mp3_set_spread(bool on);
bool      whm_mp3_spread(void);
void      whm_mp3_spread_share(int *left_pct, int *right_pct, uint8_t *idx, uint8_t *n);
whm_mp3_state_t whm_mp3_state(int *idx);
const uint8_t *whm_mp3_art(void);      /* 64*64*3 RGB888 or NULL */
void      whm_mp3_progress(uint32_t *pos_s, uint32_t *dur_s);

#ifdef __cplusplus
}
#endif

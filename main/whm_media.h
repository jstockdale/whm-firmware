/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * whm_media - the .whm player and the LIVE lane (docs/MEDIA.md).
 *
 * ONE OWNER (0.74.1): the UI task opens, seeks, reads and closes the
 * file, decodes, draws and frees every media buffer. Everything else -
 * the console, fleet_exec, httpd and the sync rx task - only POSTS: a
 * request into a one-slot mailbox (play/stop/live) or frame data into the
 * live ring. The UI task applies a request at its next loop iteration
 * and publishes the new state with one swap ("post, apply in the render
 * task", as the camera belt does since 0.74.0).
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ---- limits shared by the wire (sync.c), HTTP (http_svc.c), the page
   and the host tools - docs/MEDIA.md quotes these ---------------------- */
#define WHM_MEDIA_MAX_W     512   /* 8 strips x 64 px: the widest fleet canvas */
#define WHM_MEDIA_MAX_H     64    /* the panel height */
/* worst-case RLE: one 4-byte run per pixel */
#define WHM_MEDIA_FRAME_MAX (WHM_MEDIA_MAX_W * WHM_MEDIA_MAX_H * 4)
#define WHM_MEDIA_NFRAMES_MAX (1u << 18)   /* .whm index cap (1 MiB) */
#define WHM_MEDIA_SLOT_US   500000LL       /* 'media play' start grid */

/* LIVE timing: the ingest panel stamps every frame with an absolute due
   TSF = its arrival + WHM_LIVE_DUE_MS, and shows its own copy then too.
   The budget must cover a broadcast held for the AP's DTIM beacon (~307
   ms on the owner's AP) plus the fan-out, so it is >= the fleet lead
   (whm_sync_lead_ms(), 333 ms by default). */
#define WHM_LIVE_DUE_MS     400
#define WHM_LIVE_MAX_FPS    30    /* the page and whmcast clamp to this */
/* ring = every frame that can be waiting for its due time, plus the
   frames being reassembled and the one being drawn */
#define WHM_LIVE_SLOTS      (WHM_LIVE_DUE_MS * WHM_LIVE_MAX_FPS / 1000 + 4)
#define WHM_LIVE_IDLE_MS    3000  /* no frame this long: the lane is idle */
#define WHM_LIVE_ARM_MS     60000 /* 'media live' waits this long for a sender */
#define WHM_LIVE_FREE_MS    60000 /* idle this long: the ring's PSRAM is freed */
#define WHM_LIVE_AHEAD_MS   1000  /* a due further ahead than this is refused */
#define WHM_LIVE_PTS_JUMP_MS 1000 /* a pts step larger than this re-anchors */
#define WHM_LIVE_FRAG_PAY   1400  /* payload bytes per type-15 datagram */
#define WHM_LIVE_FRAG_MAX   ((WHM_MEDIA_FRAME_MAX + WHM_LIVE_FRAG_PAY - 1) / \
                             WHM_LIVE_FRAG_PAY)

/* ---- requests (any task): validated, posted, applied by the UI task -- */
esp_err_t whm_media_play(const char *name, int64_t start_tsf, int loop_ovr);
void      whm_media_stop(void);
void      whm_media_live_begin(void);      /* 'media live': arm the lane */
bool      whm_media_active(void);          /* a file or the lane engaged */
int       whm_media_list(void);            /* prints /sdcard/media *.whm */
int       whm_media_cmd(int argc, char **argv);   /* the 'media' verb */
/* basename only, [A-Za-z0-9._-], 1..63 chars, no leading '.', ending
   .whm or .mp3 (any case) - every name the HTTP side writes or pulls */
bool      whm_media_name_ok(const char *name);
/* the 'media play' start slot: two grid slots after base, so every unit
   given the same base (a fleet line's exec_at) picks the same slot */
int64_t   whm_media_start_slot(int64_t base_tsf);
bool      whm_media_busy_name(const char *name);  /* that file is open */

/* ---- the UI task (ui.c), and only the UI task ------------------------- */
void whm_media_poll(void);                 /* every loop iteration */
void whm_media_tick(int64_t tf);           /* P_MEDIA: draw grid line tf */
void whm_media_after_present(void);        /* P_MEDIA: SD work after flip */

/* ---- LIVE producers --------------------------------------------------- */
typedef enum {
    WHM_LV_OK = 0,
    WHM_LV_COMPLETE = 1,        /* this fragment completed its frame */
    WHM_LV_E_SHAPE = -1,        /* w/h/total/frag geometry not exact */
    WHM_LV_E_CLOCK = -2,        /* no TSF here */
    WHM_LV_E_LATE = -3,         /* due already passed */
    WHM_LV_E_AHEAD = -4,        /* due beyond WHM_LIVE_AHEAD_MS */
    WHM_LV_E_SENDER = -5,       /* another sender holds the lane */
    WHM_LV_E_MUTED = -6,        /* stopped here until this sender idles */
    WHM_LV_E_NORING = -7,       /* ring not allocated (yet) */
    WHM_LV_E_FULL = -8,         /* every slot busy */
    WHM_LV_E_DUP = -9,          /* duplicate fragment or frame */
    WHM_LV_E_MISMATCH = -10,    /* header disagrees with its frame's */
    WHM_LV_E_OTHER = -11,       /* (local ingest) another panel casts to
                                   the fleet - one lane, one sender */
} whm_lv_rc_t;
/* rx task: one authenticated type-15 fragment (sync.c checked the door
   and the seal). Returns a whm_lv_rc_t. */
int  whm_media_live_frag(const char *from, uint32_t seq, uint8_t frag_i,
                         uint8_t frag_n, uint16_t w, uint16_t h,
                         uint32_t total, int64_t due,
                         const uint8_t *payload, uint16_t plen);
/* httpd: the ingest panel. stamp() maps the sender's pts to the due TSF
   (re-anchoring after idle or a pts discontinuity; 0 = no TSF); local()
   posts this panel's own copy. */
int64_t whm_media_live_stamp(uint32_t pts_ms);
int  whm_media_live_local(uint32_t seq, uint16_t w, uint16_t h, int64_t due,
                          const uint8_t *rle, uint32_t len);
bool whm_media_live_ready(void);           /* ring allocated (asks if not) */
/* true iff rle encodes exactly w x h pixels in row-bounded runs of 1..255
   and nothing else (the encoders' format, docs/MEDIA.md) */
bool whm_media_rle_check(const uint8_t *rle, uint32_t len, uint16_t w,
                         uint16_t h);

/* ---- diagnostics ------------------------------------------------------ */
typedef struct {
    int      state;                 /* 0 off, 1 file, 2 live */
    char     file[64];
    uint32_t fi, nframes, indexed;
    char     sender[16];
    char     other[16];             /* the ingest a local cast lost to */
    uint32_t frag_ok, frames_ready, frames_shown, frames_skipped;
    uint32_t drop[12];              /* by -whm_lv_rc_t */
    uint32_t reanchors, ring_used;
    int32_t  lead_ms;               /* last stamped/received due - now */
} whm_media_stats_t;
void whm_media_stats(whm_media_stats_t *o);

#ifdef __cplusplus
}
#endif

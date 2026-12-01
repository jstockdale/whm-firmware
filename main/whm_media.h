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
/* (0.76.0-rc9) THE SENDER'S LEAD: a sender that stamps the dues itself
   (docs/MEDIA.md, "The sender keeps the clock") may send each frame up to
   this far ahead of its due - room for the upload stalls of the owner's
   bench (0.3-1.3 s), where the ingest's 400 ms left none */
#define WHM_LIVE_LEAD_MAX_MS 1000
/* ring = every frame that can be waiting for its due time (at the longest
   lead, at the highest rate), plus the frames being reassembled and the one
   being drawn: (rc9) 34 slots of 128 KB, 4.25 MB of PSRAM while live (rc8:
   16, from WHM_LIVE_DUE_MS) */
#define WHM_LIVE_SLOTS      (WHM_LIVE_LEAD_MAX_MS * WHM_LIVE_MAX_FPS / 1000 + 4)
#define WHM_LIVE_IDLE_MS    3000  /* no frame this long: the lane is idle */
#define WHM_LIVE_ARM_MS     60000 /* 'media live' waits this long for a sender */
#define WHM_LIVE_FREE_MS    60000 /* idle this long: the ring's PSRAM is freed */
#define WHM_LIVE_AHEAD_MS   1500  /* a due further ahead than this is refused
                                     ((rc9) 1000 until rc8: the lead + its jitter) */
#define WHM_LIVE_PTS_JUMP_MS 1000 /* a pts step larger than this re-anchors */
#define WHM_LIVE_FRAG_PAY   1400  /* payload bytes per type-15 datagram */
#define WHM_LIVE_FRAG_MAX   ((WHM_MEDIA_FRAME_MAX + WHM_LIVE_FRAG_PAY - 1) / \
                             WHM_LIVE_FRAG_PAY)
/* (0.76.0-rc3) a live frame's coding, on the wire (type-15 layout 4) and
   in POST /stream/frame?e=: RLE is lossless and large (natural video is
   4 B a pixel - a 192 x 64 frame 46 KB), JPEG ~20 x smaller */
#define WHM_LIVE_ENC_RLE    0     /* row-bounded runs of RGB888 (.whm's) */
#define WHM_LIVE_ENC_JPEG   1     /* baseline JPEG, whm_jpeg.h */
/* the most bytes a frame of w x h may be: RLE w*h*4; a JPEG's tables
   alone are ~600 B, so it may also have 2 KB more (and fit a slot) */
#define WHM_LIVE_JPEG_SLACK 2048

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
bool whm_media_line_open(int64_t tf);      /* (rc11) live, and line tf has no
                                              frame yet: look again AT it */
bool whm_media_line_late(int64_t tf);      /* ...that look: true = a frame that
                                              came inside the lead was drawn */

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
    WHM_LV_E_DECODE = -12,      /* (rc3) complete, but would not decode */
} whm_lv_rc_t;
/* rx task: one authenticated type-15 fragment (sync.c checked the door
   and the seal). Returns a whm_lv_rc_t. */
int  whm_media_live_frag(const char *from, uint32_t seq, uint8_t enc,
                         uint8_t frag_i, uint8_t frag_n, uint16_t w,
                         uint16_t h, uint32_t total, int64_t due,
                         const uint8_t *payload, uint16_t plen);
/* httpd: the ingest panel. stamp() maps the sender's pts to the due TSF
   (re-anchoring after idle or a pts discontinuity; 0 = no TSF); local()
   posts this panel's own copy. */
int64_t whm_media_live_stamp(uint32_t pts_ms);
/* (0.76.0-rc4) the sound's bundles: the same anchor, pts in us (whm_media.c
   ONE LANE, ONE CLOCK); and whether this panel takes the sound of `from`
   now - 0, or the WHM_LV_E_* its frames would meet (any task) */
int64_t whm_media_live_stamp_audio(int64_t pts_us);
int  whm_media_live_audio_gate(const char *from);
/* (0.76.0-rc8) x0: the frame's first column on the canvas - 0 for a whole
   frame, a strip's own for a strip sent to this panel alone (the direct
   lane: http_svc.c) */
int  whm_media_live_local(uint32_t seq, uint8_t enc, uint16_t w, uint16_t h,
                          uint16_t x0, int64_t due, const uint8_t *data, uint32_t len);
/* (0.76.0-rc7) the direct lane (http_svc.c): a whole frame the sender sent
   this panel itself - the ingest `via` stamped its due and seq - taken as
   that ingest's lane would have brought it */
int  whm_media_live_direct(const char *via, uint32_t seq, uint8_t enc, uint16_t w,
                           uint16_t h, uint16_t x0, int64_t due, const uint8_t *data,
                           uint32_t len);
/* (0.76.0-rc11) the video is drawn this long AHEAD of its line and flipped
   AT it (ui.c, P_MEDIA; the walker's lead): the copy and the blit fit in
   it, a decode does not - that is done after the flip before
   (whm_media_after_present) */
#define WHM_MEDIA_AHEAD_US 8000LL
/* (0.76.0-rc11) the sender's end: the lane `via` idles at the TSF `at` */
void whm_media_live_end(const char *via, int64_t at);
void whm_media_note_direct(void);          /* the ingest: one sent on by its sender */
void whm_media_status_text(void);          /* (rc8) 'media status' + 'media sound' */
bool whm_media_live_ready(void);           /* ring allocated (asks if not) */
/* true iff rle encodes exactly w x h pixels in row-bounded runs of 1..255
   and nothing else (the encoders' format, docs/MEDIA.md) */
bool whm_media_rle_check(const uint8_t *rle, uint32_t len, uint16_t w,
                         uint16_t h);
/* (rc3) the ingest's door: a frame of this coding and size is whole and
   well formed (RLE: whm_media_rle_check; JPEG: whm_jpeg_check), and its
   byte bound (whm_media_frame_max) */
bool     whm_media_frame_check(uint8_t enc, const uint8_t *p, uint32_t len,
                               uint16_t w, uint16_t h);
uint32_t whm_media_frame_max(uint8_t enc, uint16_t w, uint16_t h);
/* (rc3) the ingest's numbers for 'media status'. The upload (httpd): its
   coding and bytes, how long the body took to arrive, and how long httpd
   then waited for the frame before it to be out (whm_sync_live_idle).
   The fan-out (sync.c's live sender) of one frame: how long it took, its
   fragments, peers (> 0 unicast, 0 broadcast, -1 nothing sent), the
   waits for a Wi-Fi buffer, and the due's margin as the last went out;
   frags 0: not sent - its due had passed while it waited (margin <= 0) */
void whm_media_note_upload(uint8_t enc, uint32_t bytes, uint32_t us,
                           uint32_t wait_us);
/* (rc4) where one fan-out's time went: the seals, the sendto()s (and the
   slowest one), the pauses between bursts - us */
typedef struct { uint32_t seal_us, send_us, send_max_us, nap_us,
                 aud_us; } whm_fan_split_t;   /* aud: the sound's, sent between */
void whm_media_note_fanout(uint32_t us, uint32_t frags, int32_t peers,
                           uint32_t nomem_waits, int32_t margin_ms,
                           const whm_fan_split_t *split);

/* ---- diagnostics ------------------------------------------------------ */
typedef struct {
    int      state;                 /* 0 off, 1 file, 2 live */
    char     file[64];
    uint32_t fi, nframes, indexed;
    char     sender[16];
    char     other[16];             /* the ingest a local cast lost to */
    uint32_t frag_ok, frames_ready, frames_shown, frames_skipped;
    uint32_t drop[16];              /* by -whm_lv_rc_t */
    uint32_t reanchors, ring_used;
    int32_t  lead_ms;               /* last stamped/received due - now */
    /* (rc3) */
    uint8_t  last_enc;              /* the last frame shown: its coding */
    uint32_t last_bytes;            /*   and size */
    uint32_t dec_us, dec_us_max;    /* its decode (+ dither): last, worst */
    uint32_t dec_ahead, dec_online; /* (rc11) live frames shown from a decode
                                       ahead of their line / decoded on it */
    uint32_t line_late;             /* ...of those on it: complete inside the
                                       draw's lead, taken by the second look */
    uint32_t line_missed;           /* decoded ahead, but the decode ran past
                                       the frame's line: shown one line late */
    uint32_t jpeg_n, rle_n;         /* frames shown, by coding */
    bool     dither;                /* 'media dither' */
    /* the ingest panel's own (zero elsewhere) */
    uint32_t up_n, up_bytes, up_us, up_us_max;       /* the last upload */
    uint32_t up_wait_us, up_wait_us_max;             /*   then its wait */
    uint8_t  up_enc;
    uint32_t fan_n, fan_us, fan_us_max, fan_frags, fan_nomem;
    int32_t  fan_peers;                              /* as note_fanout */
    int32_t  fan_margin_ms, fan_margin_min_ms;       /* due - now, sent */
    uint32_t fan_late;                               /* not sent: late */
    whm_fan_split_t fan_split;                       /* (rc4) the last's */
    uint32_t fan_send_max_us;                        /* (rc4) slowest ever */
    uint32_t direct_n;                               /* (rc7) the ingest's frames
                                                        its sender sent on */
    uint32_t direct_in;                              /* (rc7) frames the sender
                                                        sent here, via an ingest */
    /* (0.76.0-rc9) why the ingest re-anchored: the first frame or the lane
       idle, a pts back, a pts jump, the sender late (a run of late stamps),
       the sender early; and the late stamps it rode out (kept the anchor),
       and the pts jumps it kept (frames the sender skipped, on the line) */
    uint32_t re_why[5];
    uint32_t late_kept;
    uint32_t jump_kept;
} whm_media_stats_t;
#define WHM_RE_START 0
#define WHM_RE_BACK  1
#define WHM_RE_JUMP  2
#define WHM_RE_LATE  3
#define WHM_RE_EARLY 4
void whm_media_stats(whm_media_stats_t *o);

#ifdef __cplusplus
}
#endif

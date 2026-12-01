/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * whm_media.c - the .whm container player + the LIVE lane (docs/MEDIA.md).
 *
 * CONTAINER: 32 B header { "WHMV", ver u8 (=1), flags u8 (=0), w u16,
 * h u16, fps_q8 u16, nframes u32, loop u32, rsv[12] }, little-endian,
 * then per frame { size u32, payload = RGB888 row-RLE }. RLE: each row is
 * runs of [len u8 (1..255), r, g, b] that end exactly at the row's w
 * pixels; frames are independent (every frame is a seek point). Every
 * count and size is checked against the file's own size, in arithmetic
 * that cannot wrap (0.74.1: a crafted header overflowed the heap).
 *
 * CLOCK: frame index is pure f(TSF): fi = (tf - start) * fps / 1e6, on
 * the grid line the UI task is drawing. A fleet-wide file (w > 64) is
 * cropped per node at x = strip_idx * 64.
 *
 * LIVE: the ingest panel (HTTP) stamps every frame with an absolute due
 * TSF and fans it out as type-15 fragments (sync.c); followers reassemble
 * into a PSRAM ring; every panel, the ingest one included, shows a frame
 * on the first grid line at or after its due - the same line everywhere,
 * because the due is ONE number carried by every fragment. A frame that
 * misses its due is dropped, never shown late; the panel keeps the last
 * frame it had.
 *
 * ONE OWNER: see whm_media.h. Producers touch only the ring's slot
 * metadata under s_mux and copy payload into slots they have claimed; the
 * UI task allocates and frees the ring, owns the file and the decoded
 * frame, and redraws that frame on EVERY grid line, so both HUB75
 * buffers always carry it (the UI flips every line; the driver swaps
 * buffers without copying - 0.74.0 flickered against the stale one).
 */
#include "whm_media.h"
#include "whm_live_audio.h"
#include "whm_jpeg.h"
#include "whm_color.h"
#include "settings.h"
#include "display_hal.h"
#include "wifi_tsf.h"
#include "ui.h"
#include "sync.h"
#include "http_svc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>

static const char *TAG = "whm_media";

#define GRID_US       16667LL        /* the UI's 60 fps grid (ui.c FRAME_US) */
#define MEDIA_DIR     "/sdcard/media"
#define IDX_AT_OPEN   16             /* .whm frames indexed when opened */
#define IDX_PER_DRAW  8              /* ...on a grid line that needs one */
#define IDX_PER_IDLE  4              /* ...after the flip, ahead of need */
#define LIVE_JITTER_US 150000LL      /* sender lateness/earliness tolerated
                                        before the ingest re-anchors */
#define LIVE_LATE_RUN  8             /* (rc9) late stamps in a row that
                                        re-anchor (one late is a stall) */
#define ENGAGE_LEAD_US 150000LL      /* put the pattern up this long before
                                        the first frame (> the 100 ms poll
                                        of a static pattern + a grid line) */

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()   portENTER_CRITICAL(&s_mux)
#define UNLOCK() portEXIT_CRITICAL(&s_mux)

/* ------------------------------------------------------------ requests */
enum { RQ_NONE, RQ_PLAY, RQ_STOP, RQ_LIVE };
static struct { uint8_t op; int8_t loop; char name[64]; int64_t start; } s_rq;
static uint32_t s_rq_posted, s_rq_taken;          /* under s_mux */

static void post(uint8_t op, const char *name, int64_t start, int loop)
{
    LOCK();
    s_rq.op = op;
    s_rq.loop = (int8_t)(loop < -1 ? -1 : loop > 1 ? 1 : loop);
    s_rq.start = start;
    s_rq.name[0] = 0;
    if (name) strlcpy(s_rq.name, name, sizeof(s_rq.name));
    s_rq_posted++;                                  /* latest wins */
    UNLOCK();
}

/* ------------------------------------------------------- UI-owned state */
enum { MS_OFF = 0, MS_FILE = 1, MS_LIVE = 2 };
static volatile int s_state;          /* written by the UI task only */
static const char *s_ret_pat;         /* pattern to resume, NULL = screens */
static bool s_engaged;                /* the media pattern is up for us */
EXT_RAM_BSS_ATTR static uint8_t s_cache[64 * 64 * 3];   /* frame on show */
static bool s_cache_ok;
static int64_t s_last_tsf;            /* clock-jump detection */
static int64_t s_last_tsf_up;         /* ...the uptime it was read at */
static bool s_tsf_gap;                /* no TSF since s_last_tsf: holding */

typedef struct {
    FILE    *f;
    char     name[64];
    uint16_t w, h, fps_q8;
    uint32_t nframes;                 /* header's claim, cut on a bad size */
    bool     loop;
    int64_t  start;
    uint32_t fsize, cap;              /* cap = w*h*4: the largest frame */
    uint32_t *ofs;                    /* ofs[i]: offset of frame i's size */
    uint32_t nidx, next_off;          /* frames indexed; frame nidx's ofs */
    uint8_t *buf;                     /* cap bytes, frame buf_fi */
    int32_t  buf_fi;
    uint32_t buf_len;
    int32_t  shown;                   /* decoded into s_cache, -1 none */
    bool     ended, failed;
} fp_t;
static fp_t s_fp;                     /* the UI task's, swapped whole */

/* published for 'media status' (other tasks) */
static struct { int state; char file[64]; uint32_t fi, nframes, nidx; } s_pub;

/* ----------------------------------------------------------- LIVE ring */
enum { LS_FREE = 0, LS_FILL, LS_READY, LS_SHOW };
typedef struct {
    uint8_t  st, writers;             /* writers: claimed, copying */
    uint8_t  enc;                     /* WHM_LIVE_ENC_* (rc3) */
    uint16_t w, h;
    uint16_t x0;                      /* (0.76.0-rc8) its first column on
                                         the canvas: 0, or a strip's */
    uint32_t seq, total, nfrag, ngot, gen;
    int64_t  due;
    uint8_t  mask[(WHM_LIVE_FRAG_MAX + 7) / 8];
} lv_slot_t;
/* (0.76.0-rc9) in PSRAM: 34 slots for the sender's 1 s lead would have
   taken 1 KB more of the internal RAM One ran out of (rc8: 16, internal) -
   only tasks read it (the UI's draw, httpd, the sync receiver), never an
   interrupt, so the cache is always on when it is touched */
EXT_RAM_BSS_ATTR static lv_slot_t s_sl[WHM_LIVE_SLOTS];
static uint8_t *s_arena;              /* SLOTS x FRAME_MAX PSRAM: any task
                                         allocates it, only the UI frees */
static bool s_ring_alloc;             /* a task is allocating it */
static int64_t s_ring_fail_up;        /* last failed allocation */
static uint32_t s_gen = 1;            /* lane generation: bumps on reset */
static char s_from[16];               /* the sender holding the lane */
static int64_t s_last_up;             /* uptime of its last accepted frag */
static int64_t s_ready_up;            /* ...of its last COMPLETE frame */
static char s_mute[16];               /* 'media stop'ped: ignored till idle */
static char s_other[16];              /* the ingest a local cast lost to */
static int64_t s_mute_up;
static int64_t s_arm_until;           /* 'media live' arms without a sender */
static int64_t s_ring_up;             /* uptime the ring was last used */
static int64_t s_shown_due;           /* UI task: due of the frame on show */
static whm_media_stats_t s_st;        /* counters, under s_mux */

/* ingest timing: the httpd task's alone. (rc4) pts in us: the frames'
   (ms) and the sound's (us) on one anchor; each medium's last pts */
static struct { bool anch; int64_t due0, last_due, last_up, pts0_us;
                bool have_v, have_a; int64_t last_v_us, last_a_us,
                last_v_up; int late_run; } s_in;

/* (0.76.0-rc9) THE PANEL'S OWN LINE in 'media status' (and so GET
   /stream/status): what the owner's bench could not see - the internal
   RAM (One's least-ever was 1 KB on rc8: at that, Wi-Fi and lwIP drop
   packets silently and a cast's uploads stall), every allocation that
   failed (counted by heap_caps_register_failed_alloc_callback: internal
   and PSRAM apart, the last one's size and when), the PSRAM, the signal.
   The hook runs in the failing allocation's task: counters only */
static volatile uint32_t s_af_int, s_af_ps, s_af_last_n, s_af_last_caps, s_af_last_s;
static bool s_af_hooked;
static void alloc_failed(size_t n, uint32_t caps, const char *fn)
{
    (void)fn;
    if (caps & MALLOC_CAP_SPIRAM) s_af_ps++;
    else s_af_int++;
    s_af_last_n = (uint32_t)n;
    s_af_last_caps = caps;
    s_af_last_s = (uint32_t)(esp_timer_get_time() / 1000000);
}
static void panel_line(void)
{
    printf("panel: up %lu s; internal RAM %u B free (least %u, largest %u); PSRAM %u KB "
           "free; RSSI %d\n", (unsigned long)(esp_timer_get_time() / 1000000),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
           whm_wifi_rssi());
    printf("       allocations failed: %lu internal, %lu PSRAM", (unsigned long)s_af_int,
           (unsigned long)s_af_ps);
    if (s_af_int || s_af_ps)
        printf(" (the last: %lu B, caps 0x%lx, at up %lu s)", (unsigned long)s_af_last_n,
               (unsigned long)s_af_last_caps, (unsigned long)s_af_last_s);
    printf("%s\n", s_af_hooked ? "" : " - not watched yet");
}

/* --------------------------------------------------------------- names */
bool whm_media_name_ok(const char *n)
{
    /* a media file's NAME, as the manifest, uploads and 'media play' take
       it: one path component, 5..63 bytes, ending .whm or .mp3. Spaces
       and any other character a FAT long name can hold are fine (0.74.2:
       0.74.1 refused "My Song.mp3" - the owner's library has such names;
       they are URL-escaped on the wire and quoted at a console). Refused:
       '/' and '\\' (a path), FAT's : * ? " < > |, control bytes, and a
       leading dot or space or a trailing one (FAT strips those). */
    if (!n) return false;
    size_t l = strlen(n);
    if (l < 5 || l > 63 || n[0] == '.' || n[0] == ' ') return false;
    for (size_t i = 0; i < l; i++) {
        unsigned char c = (unsigned char)n[i];
        if (c < 0x20 || c == 0x7F || strchr("/\\:*?\"<>|", c)) return false;
    }
    const char *x = n + l - 4;
    if (x[-1] == ' ' || x[-1] == '.') return false;
    return strcasecmp(x, ".whm") == 0 || strcasecmp(x, ".mp3") == 0;
}

static bool is_whm(const char *n)
{
    size_t l = n ? strlen(n) : 0;
    return l >= 5 && strcasecmp(n + l - 4, ".whm") == 0;
}

static bool media_path(char *out, size_t n, const char *name)
{
    strlcpy(out, MEDIA_DIR "/", n);
    return strlcat(out, name, n) < n;
}

int64_t whm_media_start_slot(int64_t base)
{
    return (base / WHM_MEDIA_SLOT_US + 2) * WHM_MEDIA_SLOT_US;
}

/* ----------------------------------------------------------------- RLE */
bool whm_media_rle_check(const uint8_t *p, uint32_t len, uint16_t w,
                         uint16_t h)
{
    if (!p || !w || !h || w > WHM_MEDIA_MAX_W || h > WHM_MEDIA_MAX_H)
        return false;
    uint32_t i = 0;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t x = 0;
        while (x < w) {
            if (len - i < 4 || i > len) return false;
            uint32_t run = p[i];
            if (!run || run > w - x) return false;
            x += run;
            i += 4;
        }
    }
    return i == len;
}

/* decode the strip's 64 columns of one frame into dst (64x64 RGB888);
   bounds-safe on any input: a short or malformed stream stops early */
static void decode_crop(const uint8_t *p, uint32_t len, uint16_t w,
                        uint16_t h, int32_t xoff, uint8_t *dst)
{
    memset(dst, 0, 64 * 64 * 3);
    uint32_t i = 0;
    for (int32_t y = 0; y < (int32_t)h && y < 64; y++) {
        int32_t x = 0;
        while (x < (int32_t)w) {
            if (len < 4 || i > len - 4) return;
            int32_t run = p[i];
            uint8_t r = p[i + 1], g = p[i + 2], b = p[i + 3];
            i += 4;
            if (!run) return;
            int32_t x1 = x + run > (int32_t)w ? (int32_t)w : x + run;
            int32_t a = x > xoff ? x : xoff;
            int32_t z = x1 < xoff + 64 ? x1 : xoff + 64;
            for (int32_t k = a; k < z; k++) {
                uint8_t *q = dst + ((size_t)y * 64 + (size_t)(k - xoff)) * 3;
                q[0] = r; q[1] = g; q[2] = b;
            }
            x = x1;
        }
    }
}

/* (rc3) A FRAME ONTO THE GLASS: decoded into this panel's 64 columns,
   then dithered below the driver's 7-bit step when 'media dither' is on
   (whm_color.h), and timed for 'media status'. A frame that will not
   decode leaves s_cache as it was - the last frame stays up. UI task. */
EXT_RAM_BSS_ATTR static uint8_t s_dec[64 * 64 * 3];
static bool s_dither = true;          /* 'media dither' (NVS m_dither) */
/* under s_mux: a refusal or loss, counted by its whm_lv_rc_t */
static void st_drop(int rc)
{
    if (rc < 0 && -rc < (int)(sizeof(s_st.drop) / sizeof(s_st.drop[0])))
        s_st.drop[-rc]++;
}

static bool s_dither_loaded;
static int8_t s_dither_ok = -1;       /* the driver's table is the one
                                         whm_color assumes: -1 not asked */
static bool dither_ok(void)
{
    if (s_dither_ok < 0) {
        uint8_t lv[256];
        if (!whm_display_levels(lv)) {
            s_dither_ok = 1;              /* no driver to ask (a harness) */
        } else {
            s_dither_ok = memcmp(lv, whm_color_levels(), sizeof(lv)) == 0;
            if (!s_dither_ok)
                printf("media: the panel driver's colour table is not the "
                       "one the dither assumes (its BCM timing moved it) - "
                       "dither off\n");
        }
    }
    return s_dither_ok == 1;
}

/* (0.76.0-rc8) x0: the frame's first column on the canvas - 0 for a whole
   frame, a strip's own for one sent to this panel alone: this panel's
   columns are then at xoff - x0 in it (the dither stays on the canvas's
   columns, so the panels' patterns meet as before) */
static bool show_frame(uint8_t enc, const uint8_t *p, uint32_t len,
                       uint16_t w, uint16_t h, uint16_t x0)
{
    int64_t t0 = esp_timer_get_time();
    int32_t xoff = (int32_t)whm_ui_strip_idx() * 64;
    if (enc == WHM_LIVE_ENC_JPEG) {
        if (whm_jpeg_crop(p, len, w, h, xoff - x0, s_dec) != 0) {
            LOCK();
            st_drop(WHM_LV_E_DECODE);
            UNLOCK();
            return false;
        }
    } else {
        decode_crop(p, len, w, h, xoff - x0, s_dec);
    }
    if (s_dither && dither_ok()) whm_color_dither64(s_dec, xoff);
    memcpy(s_cache, s_dec, sizeof(s_dec));
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    LOCK();
    s_st.dec_us = us;
    if (us > s_st.dec_us_max) s_st.dec_us_max = us;
    s_st.last_enc = enc;
    s_st.last_bytes = len;
    if (enc == WHM_LIVE_ENC_JPEG) s_st.jpeg_n++;
    else s_st.rle_n++;
    UNLOCK();
    return true;
}

/* ------------------------------------------------------ the .whm file */
typedef struct __attribute__((packed)) {
    char magic[4]; uint8_t ver, flags; uint16_t w, h, fps_q8;
    uint32_t nframes, loop; uint8_t rsv[12];
} whmv_hdr_t;
_Static_assert(sizeof(whmv_hdr_t) == 32, "whmv header");

static void fp_close(fp_t *p)
{
    if (p->f) fclose(p->f);
    free(p->ofs);
    free(p->buf);
    memset(p, 0, sizeof(*p));
    p->buf_fi = -1;
    p->shown = -1;
}

/* index frames until frame 'upto' is known or 'budget' size words are
   read; a size that does not fit the file ends the movie there */
static void fp_index(fp_t *p, uint32_t upto, int budget)
{
    while (p->nidx < p->nframes && p->nidx <= upto && budget-- > 0) {
        uint32_t off = p->next_off, sz = 0;
        bool ok = p->fsize >= 4 && off <= p->fsize - 4 &&
                  fseek(p->f, (long)off, SEEK_SET) == 0 &&
                  fread(&sz, 1, 4, p->f) == 4;
        ok = ok && sz >= 4 && (sz & 3) == 0 && sz <= p->cap &&
             sz <= p->fsize - off - 4;
        if (!ok) {
            printf("media: '%s' frame %lu has no valid size - the movie "
                   "ends at %lu frames\n", p->name,
                   (unsigned long)p->nidx, (unsigned long)p->nidx);
            p->nframes = p->nidx;
            if (!p->nidx) p->failed = true;
            return;
        }
        p->ofs[p->nidx++] = off;
        p->next_off = off + 4 + sz;
    }
}

static bool fp_read(fp_t *p, uint32_t fi)
{
    if (fi >= p->nidx) return false;
    uint32_t end = fi + 1 < p->nidx ? p->ofs[fi + 1] : p->next_off;
    uint32_t sz = end - p->ofs[fi] - 4;
    if (fseek(p->f, (long)(p->ofs[fi] + 4), SEEK_SET) != 0 ||
        fread(p->buf, 1, sz, p->f) != sz) {
        printf("media: '%s' read error at frame %lu - stopped\n", p->name,
               (unsigned long)fi);
        p->failed = true;
        return false;
    }
    p->buf_fi = (int32_t)fi;
    p->buf_len = sz;
    return true;
}

static bool fp_open(fp_t *p, const char *name, int64_t start, int loop_ovr)
{
    memset(p, 0, sizeof(*p));
    p->buf_fi = -1;
    p->shown = -1;
    char path[96];
    if (!media_path(path, sizeof(path), name)) return false;
    strlcpy(p->name, name, sizeof(p->name));
    p->f = fopen(path, "rb");
    if (!p->f) { printf("media: no %s\n", path); return false; }
    whmv_hdr_t h;
    long sz = -1;
    if (fseek(p->f, 0, SEEK_END) == 0) sz = ftell(p->f);
    const char *why = NULL;
    if (sz < 0 || (unsigned long)sz > 0xFFFFFFFFul) why = "size unknown";
    else if (fseek(p->f, 0, SEEK_SET) != 0 ||
             fread(&h, 1, sizeof(h), p->f) != sizeof(h)) why = "short header";
    else if (memcmp(h.magic, "WHMV", 4)) why = "not a .whm (magic)";
    else if (h.ver != 1) why = "unsupported version (want 1)";
    else if (!h.w || h.w > WHM_MEDIA_MAX_W || !h.h || h.h > WHM_MEDIA_MAX_H)
        why = "size outside 1..512 x 1..64";
    else if (!h.fps_q8 || h.fps_q8 > 60 * 256) why = "fps outside 0..60";
    else if (!h.nframes || h.nframes > WHM_MEDIA_NFRAMES_MAX)
        why = "frame count outside 1..262144";
    else if (h.nframes > ((uint32_t)sz - 32u) / 8u)
        why = "more frames than the file can hold";
    if (why) {
        printf("media: '%s': %s\n", name, why);
        fp_close(p);
        return false;
    }
    p->fsize = (uint32_t)sz;
    p->w = h.w; p->h = h.h; p->fps_q8 = h.fps_q8;
    p->nframes = h.nframes;
    p->cap = (uint32_t)h.w * h.h * 4u;
    p->loop = loop_ovr >= 0 ? loop_ovr != 0 : h.loop != 0;
    p->start = start;
    p->next_off = 32;
    p->ofs = heap_caps_malloc((size_t)h.nframes * 4u, MALLOC_CAP_SPIRAM);
    p->buf = heap_caps_malloc(p->cap, MALLOC_CAP_SPIRAM);
    if (!p->ofs || !p->buf) {
        printf("media: '%s': no PSRAM for %lu frames\n", name,
               (unsigned long)h.nframes);
        fp_close(p);
        return false;
    }
    fp_index(p, IDX_AT_OPEN - 1, IDX_AT_OPEN);
    if (p->failed) { fp_close(p); return false; }
    return true;
}

/* the frame due at grid line tf, or -1 before the downbeat; sets ended */
static int64_t fp_due_frame(fp_t *p, int64_t tf)
{
    if (tf < p->start) return -1;
    int64_t fi = (tf - p->start) * (int64_t)p->fps_q8 / (256LL * 1000000LL);
    if (fi >= (int64_t)p->nframes) {
        if (!p->loop || !p->nframes) { p->ended = true; return -1; }
        fi %= p->nframes;
    }
    return fi;
}

static void file_draw(int64_t tf)
{
    fp_t *p = &s_fp;
    if (!p->f || p->ended || p->failed) return;
    int64_t fi = fp_due_frame(p, tf);
    if (fi < 0) {                          /* before the downbeat: black */
        if (!p->ended) s_cache_ok = false;
        return;
    }
    if ((int32_t)fi == p->shown) return;   /* s_cache already holds it */
    if ((uint32_t)fi >= p->nidx) {
        fp_index(p, (uint32_t)fi, IDX_PER_DRAW);
        fi = fp_due_frame(p, tf);           /* the index may cut nframes */
        if (fi < 0 || (uint32_t)fi >= p->nidx) return;   /* hold: catching up */
    }
    if (p->buf_fi != (int32_t)fi && !fp_read(p, (uint32_t)fi)) return;
    show_frame(WHM_LIVE_ENC_RLE, p->buf, p->buf_len, p->w, p->h, 0);
    s_cache_ok = true;
    p->shown = (int32_t)fi;
}

/* after the flip: read the next frame (or index ahead) so that the grid
   line it falls due on draws from RAM, not from the card */
void whm_media_after_present(void)
{
    fp_t *p = &s_fp;
    if (s_state != MS_FILE || !p->f || p->ended || p->failed) return;
    int64_t t = whm_wifi_tsf_now();
    if (t <= 0) return;                     /* no show clock: holding */
    int64_t nx = fp_due_frame(p, t + GRID_US);
    if (p->ended) { p->ended = false; return; }  /* the draw decides */
    if (nx < 0) nx = 0;
    if ((int32_t)nx == p->shown) {
        nx++;
        if (nx >= (int64_t)p->nframes) { if (!p->loop) return; nx = 0; }
    }
    /* index ahead AND read, in this one call (0.74.2, 0.74.1 review #4):
       0.74.1 only indexed when the next frame was unindexed, and read it
       on the NEXT call - above 30 fps that call is the draw of the line
       it falls due on, and the card read landed before the flip */
    if ((uint32_t)nx >= p->nidx)
        fp_index(p, (uint32_t)nx + IDX_PER_IDLE, IDX_PER_IDLE);
    if ((uint32_t)nx < p->nidx && p->buf_fi != (int32_t)nx)
        fp_read(p, (uint32_t)nx);
}

/* ------------------------------------------------------------ LIVE ring */
uint32_t whm_media_frame_max(uint8_t enc, uint16_t w, uint16_t h)
{
    uint32_t n = (uint32_t)w * h * 4u;
    if (enc == WHM_LIVE_ENC_JPEG) n += WHM_LIVE_JPEG_SLACK;
    else if (enc != WHM_LIVE_ENC_RLE) return 0;
    return n > WHM_MEDIA_FRAME_MAX ? WHM_MEDIA_FRAME_MAX : n;
}

bool whm_media_frame_check(uint8_t enc, const uint8_t *p, uint32_t len,
                           uint16_t w, uint16_t h)
{
    if (!len || len > whm_media_frame_max(enc, w, h)) return false;
    if (enc == WHM_LIVE_ENC_JPEG) return whm_jpeg_check(p, len, w, h);
    return enc == WHM_LIVE_ENC_RLE && whm_media_rle_check(p, len, w, h);
}

static bool lv_shape(uint8_t enc, uint16_t w, uint16_t h, uint32_t total,
                     uint32_t fn, uint32_t fi0, uint32_t nf, uint32_t dlen)
{
    if (!w || w > WHM_MEDIA_MAX_W || !h || h > WHM_MEDIA_MAX_H) return false;
    if (!total || total > whm_media_frame_max(enc, w, h)) return false;
    if (fn != (total + WHM_LIVE_FRAG_PAY - 1) / WHM_LIVE_FRAG_PAY) return false;
    if (!nf || fi0 >= fn || nf > fn - fi0) return false;
    uint32_t end = fi0 + nf == fn ? total : (fi0 + nf) * WHM_LIVE_FRAG_PAY;
    return dlen == end - fi0 * WHM_LIVE_FRAG_PAY;
}

static int64_t grid_ceil(int64_t t) { return ((t + GRID_US - 1) / GRID_US) * GRID_US; }

/* under s_mux: a slot for a new frame (never one being copied into) */
static int pick_slot(int64_t now)
{
    int best = -1;
    for (int i = 0; i < WHM_LIVE_SLOTS; i++)
        if (s_sl[i].st == LS_FREE && !s_sl[i].writers) return i;
    for (int i = 0; i < WHM_LIVE_SLOTS; i++) {    /* past due, incomplete */
        lv_slot_t *s = &s_sl[i];
        if (!s->writers && s->st != LS_SHOW && (s->gen != s_gen ||
            (s->st == LS_FILL && grid_ceil(s->due) < now))) return i;
    }
    for (int i = 0; i < WHM_LIVE_SLOTS; i++) {    /* complete, never drawn */
        lv_slot_t *s = &s_sl[i];
        if (!s->writers && s->st == LS_READY &&
            s->due + 3 * GRID_US < now) return i;
    }
    for (int i = 0; i < WHM_LIVE_SLOTS; i++) {    /* oldest incomplete */
        lv_slot_t *s = &s_sl[i];
        if (!s->writers && s->st == LS_FILL &&
            (best < 0 || s->due < s_sl[best].due)) best = i;
    }
    return best;
}

/* any task: the ring, allocated on first need, so a follower keeps the
   first frame of a stream. Only the UI task frees it (after a long idle,
   with nobody copying in). */
static bool ring_ensure(void)
{
    int64_t up = esp_timer_get_time();
    LOCK();
    bool have = s_arena != NULL;
    bool mine = !have && !s_ring_alloc &&
                (!s_ring_fail_up || up - s_ring_fail_up > 1000000LL);
    if (mine) s_ring_alloc = true;
    UNLOCK();
    if (!mine) return have;
    uint8_t *a = heap_caps_malloc((size_t)WHM_LIVE_SLOTS *
                                  WHM_MEDIA_FRAME_MAX, MALLOC_CAP_SPIRAM);
    LOCK();
    s_arena = a;
    s_ring_alloc = false;
    s_ring_up = up;
    s_ring_fail_up = a ? 0 : up;
    UNLOCK();
    if (a) ESP_LOGI(TAG, "live ring: %d slots x %d KB PSRAM", WHM_LIVE_SLOTS,
                    WHM_MEDIA_FRAME_MAX / 1024);
    else printf("media: no PSRAM for the live ring (%u KB) - live frames "
                "refused\n", (unsigned)(WHM_LIVE_SLOTS *
                                         (WHM_MEDIA_FRAME_MAX / 1024)));
    return a != NULL;
}

/* fragments [fi0, fi0+nf) of frame (from, seq), contiguous in data */
static int lv_put(const char *from, uint32_t seq, uint8_t enc, uint32_t fi0,
                  uint32_t nf, uint32_t fn, uint16_t w, uint16_t h,
                  uint16_t x0, uint32_t total, int64_t due,
                  const uint8_t *data, uint32_t dlen)
{
    int64_t now = whm_wifi_tsf_now();
    int rc = WHM_LV_OK;
    if (now <= 0) rc = WHM_LV_E_CLOCK;
    else if (!lv_shape(enc, w, h, total, fn, fi0, nf, dlen)) rc = WHM_LV_E_SHAPE;
    else if (grid_ceil(due) < now) rc = WHM_LV_E_LATE;
    else if (due > now + WHM_LIVE_AHEAD_MS * 1000LL) rc = WHM_LV_E_AHEAD;
    if (rc) { LOCK(); st_drop(rc); UNLOCK(); return rc; }
    ring_ensure();
    int64_t up = esp_timer_get_time();
    int si = -1;
    uint32_t gen = 0;
    /* (0.76.0-rc2) nothing that may block between LOCK and UNLOCK: they
       are a critical section (a spinlock, this core's interrupts off).
       This panel's name is read here, before it */
    const bool local = !strncmp(from, whm_sync_node_name(), 16);
    LOCK();
    do {
        if (!s_arena) { rc = WHM_LV_E_NORING; break; }
        if (s_mute[0] && !strncmp(s_mute, from, 16)) {
            if (up - s_mute_up < WHM_LIVE_IDLE_MS * 1000LL) {
                s_mute_up = up;
                rc = WHM_LV_E_MUTED;
                break;
            }
            s_mute[0] = 0;
        }
        /* ONE LANE, ONE SENDER (0.74.2, 0.74.1 review #5): a client
           casting to a second panel split the fleet - each ingest kept
           its own lane and every client heard 200. Now: (1) a panel that
           has heard another ingest within the idle window refuses a local
           cast even while that sender is muted here; (2) when two senders
           are live at once, the lower name (strcasecmp) takes the lane on
           every panel - the same answer everywhere, however the frames
           raced - and the other's frames, and its client, are refused */
        if (local && s_mute[0] && strncmp(s_mute, from, 16) &&
            up - s_mute_up < WHM_LIVE_IDLE_MS * 1000LL) {
            strlcpy(s_other, s_mute, sizeof(s_other));
            rc = WHM_LV_E_OTHER;
            break;
        }
        if (strncmp(s_from, from, 16)) {
            if (s_from[0] && up - s_last_up < WHM_LIVE_IDLE_MS * 1000LL &&
                strcasecmp(from, s_from) > 0) {
                if (local) strlcpy(s_other, s_from, sizeof(s_other));
                rc = local ? WHM_LV_E_OTHER : WHM_LV_E_SENDER;
                break;
            }
            strlcpy(s_from, from, sizeof(s_from));   /* the lane changes */
            s_gen++;                                 /* hands: old frames go */
        }
        gen = s_gen;
        for (int i = 0; i < WHM_LIVE_SLOTS; i++) {
            lv_slot_t *s = &s_sl[i];
            if (s->st == LS_FREE || s->gen != gen || s->seq != seq) continue;
            bool same = s->w == w && s->h == h && s->total == total &&
                        s->due == due && s->nfrag == fn && s->enc == enc &&
                        s->x0 == x0;
            if (!same && s->st == LS_FILL && !s->writers) {
                s->st = LS_FREE;          /* a stale partial of an older */
                break;                    /* frame that had this seq */
            }
            if (!same) rc = WHM_LV_E_MISMATCH;
            else if (s->st != LS_FILL) rc = WHM_LV_E_DUP;
            si = i;
            break;
        }
        if (rc) break;
        if (si < 0) {
            si = pick_slot(now);
            if (si < 0) { rc = WHM_LV_E_FULL; break; }
            lv_slot_t *s = &s_sl[si];
            s->st = LS_FILL; s->w = w; s->h = h; s->seq = seq; s->enc = enc;
            s->x0 = x0;
            s->total = total; s->nfrag = fn; s->ngot = 0; s->due = due;
            s->gen = gen;
            memset(s->mask, 0, sizeof(s->mask));
        }
        lv_slot_t *s = &s_sl[si];
        for (uint32_t k = fi0; k < fi0 + nf; k++)
            if (s->mask[k >> 3] & (1u << (k & 7))) { rc = WHM_LV_E_DUP; break; }
        if (rc) break;
        for (uint32_t k = fi0; k < fi0 + nf; k++)
            s->mask[k >> 3] |= (uint8_t)(1u << (k & 7));
        s->writers++;
        s_last_up = up;
        s_ring_up = up;
        s_st.lead_ms = (int32_t)((due - now) / 1000);
    } while (0);
    if (rc) { st_drop(rc); UNLOCK(); return rc; }
    uint8_t *dst = s_arena + (size_t)si * WHM_MEDIA_FRAME_MAX +
                   (size_t)fi0 * WHM_LIVE_FRAG_PAY;
    UNLOCK();
    memcpy(dst, data, dlen);                 /* outside the lock: claimed */
    /* THE CLOCK OUTSIDE THE LOCK (0.76.0-rc2; the first cast on the
       panels: One and Three panicked within 20 s, over and over -
       LoadProhibited in xTaskRemoveFromEventList, under the Wi-Fi API's
       mutex, from here). 0.74.1 read the TSF for the lateness check
       below inside the critical section, and esp_wifi_get_tsf_time takes
       and gives the Wi-Fi API's mutex - a task may not block there
       (ESP-IDF's rule for critical sections), and the display task reads
       the TSF from the other core every 200 us while it waits for its
       line, so the mutex is often held. Read once, here, before the
       lock; the check is the same */
    const int64_t tnow = whm_wifi_tsf_now();
    LOCK();
    lv_slot_t *s = &s_sl[si];
    s->writers--;
    if (s->gen != gen || s->st != LS_FILL) {   /* the lane reset under us */
        if (!s->writers) s->st = LS_FREE;
        UNLOCK();
        return WHM_LV_E_DUP;
    }
    s->ngot += nf;
    s_st.frag_ok += nf;
    if (s->ngot == s->nfrag) {
        if (grid_ceil(s->due) < tnow) {
            s->st = LS_FREE;
            rc = WHM_LV_E_LATE;
            st_drop(rc);
        } else {
            s->st = LS_READY;
            s_st.frames_ready++;
            s_ready_up = esp_timer_get_time();
            rc = WHM_LV_COMPLETE;
        }
    }
    UNLOCK();
    return rc;
}

int whm_media_live_frag(const char *from, uint32_t seq, uint8_t enc,
                        uint8_t fi, uint8_t fn, uint16_t w, uint16_t h,
                        uint32_t total, int64_t due, const uint8_t *pl,
                        uint16_t plen)
{
    char f16[16];
    strlcpy(f16, from ? from : "", sizeof(f16));
    if (!f16[0] || !pl) return WHM_LV_E_SHAPE;
    return lv_put(f16, seq, enc, fi, 1, fn, w, h, 0, total, due, pl, plen);
}

int whm_media_live_local(uint32_t seq, uint8_t enc, uint16_t w, uint16_t h,
                         uint16_t x0, int64_t due, const uint8_t *data, uint32_t len)
{
    if (!data || !len || len > WHM_MEDIA_FRAME_MAX) return WHM_LV_E_SHAPE;
    uint32_t fn = (len + WHM_LIVE_FRAG_PAY - 1) / WHM_LIVE_FRAG_PAY;
    return lv_put(whm_sync_node_name(), seq, enc, 0, fn, fn, w, h, x0, len, due,
                  data, len);
}

/* (0.76.0-rc7) THE DIRECT LANE (http_svc.c): a whole frame from the sender
   itself, stamped by the ingest `via` - into the ring exactly as the
   ingest's fragments would have put it (its name the lane's sender, its
   seq and due), so the lane's rules (one sender, its mute, the tie-break)
   and the drawing on the due line are the relayed frame's */
int whm_media_live_direct(const char *via, uint32_t seq, uint8_t enc, uint16_t w,
                          uint16_t h, uint16_t x0, int64_t due, const uint8_t *data,
                          uint32_t len)
{
    char f16[16];
    strlcpy(f16, via ? via : "", sizeof(f16));
    if (!f16[0] || !data || !len || len > WHM_MEDIA_FRAME_MAX) return WHM_LV_E_SHAPE;
    uint32_t fn = (len + WHM_LIVE_FRAG_PAY - 1) / WHM_LIVE_FRAG_PAY;
    int rc = lv_put(f16, seq, enc, 0, fn, fn, w, h, x0, len, due, data, len);
    if (rc >= 0) {
        LOCK();
        s_st.direct_in++;
        UNLOCK();
    }
    return rc;
}
void whm_media_note_direct(void)
{
    LOCK();
    s_st.direct_n++;
    UNLOCK();
}

/* (rc3) the ingest's numbers, for 'media status' (assignments only) */
void whm_media_note_upload(uint8_t enc, uint32_t bytes, uint32_t us,
                           uint32_t wait_us)
{
    LOCK();
    s_st.up_n++;
    s_st.up_enc = enc;
    s_st.up_bytes = bytes;
    s_st.up_us = us;
    if (us > s_st.up_us_max) s_st.up_us_max = us;
    s_st.up_wait_us = wait_us;
    if (wait_us > s_st.up_wait_us_max) s_st.up_wait_us_max = wait_us;
    UNLOCK();
}

void whm_media_note_fanout(uint32_t us, uint32_t frags, int32_t peers,
                           uint32_t nomem_waits, int32_t margin_ms,
                           const whm_fan_split_t *split)
{
    LOCK();
    if (!frags) {                         /* its due passed in the queue */
        s_st.fan_late++;
        UNLOCK();
        return;
    }
    if (!s_st.fan_n || margin_ms < s_st.fan_margin_min_ms)
        s_st.fan_margin_min_ms = margin_ms;
    s_st.fan_n++;
    s_st.fan_us = us;
    if (us > s_st.fan_us_max) s_st.fan_us_max = us;
    s_st.fan_frags = frags;
    s_st.fan_peers = peers;
    s_st.fan_nomem += nomem_waits;
    s_st.fan_margin_ms = margin_ms;
    if (split) {
        s_st.fan_split = *split;
        if (split->send_max_us > s_st.fan_send_max_us)
            s_st.fan_send_max_us = split->send_max_us;
    }
    UNLOCK();
}

bool whm_media_live_ready(void) { return ring_ensure(); }

/* (0.76.0-rc4) ONE LANE, ONE CLOCK. The sound's bundles and the frames
   map their pts onto one anchor - due = due0 + (pts - pts0) - so a sound
   and a picture the sender stamped with one pts are due at one instant on
   every panel. What re-anchors: no anchor yet; the lane idle (3 s with
   neither medium); a medium's pts going back, or jumping more than 1 s,
   against its own last (the sender restarted); and a FRAME off the window
   (now + 400 ms, +-150 ms: the sender fell behind or ran on). A bundle is
   not held to that window while frames come: it is ~0.1 s older than a
   frame when it arrives (it carries 100 ms of sound, encoded before it
   goes) - the window would re-anchor on every one. With no frames (sound
   alone) the window holds for the bundles. A re-anchor forgets both
   media's last pts. Frames alone: exactly rc3's rules. */
static int64_t lane_stamp(int64_t pts_us, bool audio)
{
    int64_t now = whm_wifi_tsf_now();
    if (now <= 0) return 0;
    int64_t up = esp_timer_get_time();
    const int64_t D = WHM_LIVE_DUE_MS * 1000LL;
    bool *have = audio ? &s_in.have_a : &s_in.have_v;
    int64_t *last = audio ? &s_in.last_a_us : &s_in.last_v_us;
    const bool frames = s_in.have_v &&
                        up - s_in.last_v_up <= WHM_LIVE_IDLE_MS * 1000LL;
    int why = WHM_RE_START;
    bool re = !s_in.anch || up - s_in.last_up > WHM_LIVE_IDLE_MS * 1000LL;
    if (!re && *have && pts_us < *last) { re = true; why = WHM_RE_BACK; }
    else if (!re && *have && pts_us - *last > WHM_LIVE_PTS_JUMP_MS * 1000LL) {
        /* (0.76.0-rc9) a jump the clock kept pace with is frames the sender
           skipped behind a stall (whmcast keeps pts true): its timeline is
           unbroken and its due on the line - kept. rc8 re-anchored on it
           (the harness: a 1 s stall of One's uploads re-anchored once for
           the late frame, once for the jump). A seek lands off the line and
           re-anchors as before; the sound while frames come, not held to
           the frames' window, is kept when its due is playable */
        const int64_t dj = s_in.due0 + (pts_us - s_in.pts0_us);
        const bool kept = audio && frames
            ? dj >= now && dj <= now + WHM_LIVE_AHEAD_MS * 1000LL
            : dj >= now + D - LIVE_JITTER_US && dj <= now + D + LIVE_JITTER_US;
        if (kept) {
            LOCK(); s_st.jump_kept++; UNLOCK();
        } else {
            re = true;
            why = WHM_RE_JUMP;
        }
    }
    int64_t due = 0;
    if (!re) {
        due = s_in.due0 + (pts_us - s_in.pts0_us);
        if ((!audio || !frames) && due > now + D + LIVE_JITTER_US) {
            re = true;                   /* the sender ran on */
            why = WHM_RE_EARLY;
        } else if ((!audio || !frames) && due < now + D - LIVE_JITTER_US) {
            /* (0.76.0-rc9) the sender fell behind: a RUN of late stamps
               re-anchors, not one. rc8 re-anchored on each - after every
               upload stall of the owner's bench (5-11 a 12 s cast), and every
               re-anchor started the panels' sound over (a gap on all three)
               and moved the picture's line. A late one keeps the line: it
               is late on every panel (dropped, as late frames are), and the
               frames after the stall are on time again */
            if (++s_in.late_run >= LIVE_LATE_RUN) {
                re = true;
                why = WHM_RE_LATE;
            } else {
                LOCK(); s_st.late_kept++; UNLOCK();
            }
        } else if (!audio || !frames) {
            s_in.late_run = 0;
        }
    }
    if (re) {
        s_in.late_run = 0;
        int64_t d0 = now + D;
        /* never behind the last stamp - unless that stamp is on a clock
           that has since jumped (router reboot): then the new one rules */
        if (s_in.anch && d0 <= s_in.last_due && s_in.last_due - d0 < 2 * D)
            d0 = s_in.last_due + 1000;
        s_in.anch = true;
        s_in.due0 = d0;
        s_in.pts0_us = pts_us;
        s_in.have_v = s_in.have_a = false;
        due = d0;
        LOCK(); s_st.reanchors++; s_st.re_why[why]++; UNLOCK();
    }
    *last = pts_us;
    *have = true;
    if (!audio) s_in.last_v_up = up;
    s_in.last_up = up;
    if (re || due > s_in.last_due) s_in.last_due = due;
    return due;
}

int64_t whm_media_live_stamp(uint32_t pts)
{
    return lane_stamp((int64_t)pts * 1000LL, false);
}

int64_t whm_media_live_stamp_audio(int64_t pts_us)
{
    return lane_stamp(pts_us, true);
}

/* (rc4) may this panel play the lane's sound from `from` now? 0, or the
   WHM_LV_E_* a frame from it would meet here: the lane's sender rules,
   without taking the lane - a muted sender stays muted (and its sound
   keeps the mute fresh, as its frames do), and while another sender
   holds the lane its rule decides (the lower name, as for frames) */
int whm_media_live_audio_gate(const char *from)
{
    const bool local = !strncmp(from, whm_sync_node_name(), 16);
    int64_t up = esp_timer_get_time();
    int rc = 0;
    LOCK();
    if (s_mute[0] && !strncmp(s_mute, from, 16) &&
        up - s_mute_up < WHM_LIVE_IDLE_MS * 1000LL) {
        s_mute_up = up;
        rc = WHM_LV_E_MUTED;
    } else if (local && s_mute[0] && strncmp(s_mute, from, 16) &&
               up - s_mute_up < WHM_LIVE_IDLE_MS * 1000LL) {
        strlcpy(s_other, s_mute, sizeof(s_other));
        rc = WHM_LV_E_OTHER;
    } else if (s_from[0] && strncmp(s_from, from, 16) &&
               up - s_last_up < WHM_LIVE_IDLE_MS * 1000LL &&
               strcasecmp(from, s_from) > 0) {
        if (local) strlcpy(s_other, s_from, sizeof(s_other));
        rc = local ? WHM_LV_E_OTHER : WHM_LV_E_SENDER;
    }
    UNLOCK();
    return rc;
}

/* UI task: the frame due ON grid line tf, if there is one. A frame whose
   line has passed (this panel was not drawing media then) is skipped,
   never drawn late: every panel draws a frame on its due line or not at
   all. */
static void live_draw(int64_t tf)
{
    int best = -1;
    int64_t bd = 0;
    LOCK();
    for (int i = 0; i < WHM_LIVE_SLOTS; i++) {
        lv_slot_t *s = &s_sl[i];
        if (s->st != LS_READY || s->gen != s_gen || s->due > tf) continue;
        if (s->due <= s_shown_due || s->due <= tf - GRID_US) {
            if (!s->writers) { s->st = LS_FREE; s_st.frames_skipped++; }
            continue;
        }
        if (best < 0 || s->due > bd) { best = i; bd = s->due; }
    }
    if (best >= 0) {
        for (int i = 0; i < WHM_LIVE_SLOTS; i++) {   /* superseded */
            lv_slot_t *s = &s_sl[i];
            if (i != best && s->st == LS_READY && s->gen == s_gen &&
                s->due <= bd && !s->writers) {
                s->st = LS_FREE;
                s_st.frames_skipped++;
            }
        }
        s_sl[best].st = LS_SHOW;
    }
    UNLOCK();
    if (best < 0) return;
    lv_slot_t *s = &s_sl[best];
    bool ok = show_frame(s->enc, s_arena + (size_t)best * WHM_MEDIA_FRAME_MAX,
                         s->total, s->w, s->h, s->x0);
    if (ok) s_cache_ok = true;            /* a frame that would not decode:
                                             the last one stays up */
    s_shown_due = bd;
    LOCK();
    s->st = LS_FREE;
    if (ok) s_st.frames_shown++;
    UNLOCK();
}

/* UI task: is there something to show within ENGAGE_LEAD_US? */
static bool due_soon(int64_t t)
{
    if (s_state == MS_FILE) return t >= s_fp.start - ENGAGE_LEAD_US;
    if (s_arm_until) return true;                 /* 'media live': now */
    bool soon = false;
    LOCK();
    for (int i = 0; i < WHM_LIVE_SLOTS && !soon; i++)
        soon = s_sl[i].st == LS_READY && s_sl[i].gen == s_gen &&
               s_sl[i].due <= t + ENGAGE_LEAD_US;
    UNLOCK();
    return soon;
}

/* UI task: forget the lane; mute = ignore its sender until it idles */
static void lane_close(bool mute)
{
    int64_t up = esp_timer_get_time();
    LOCK();
    if (mute && s_from[0]) {
        strlcpy(s_mute, s_from, sizeof(s_mute));
        s_mute_up = up;
    }
    s_from[0] = 0;
    s_ready_up = 0;
    s_arm_until = 0;
    s_gen++;
    for (int i = 0; i < WHM_LIVE_SLOTS; i++)
        if (!s_sl[i].writers) s_sl[i].st = LS_FREE;
    UNLOCK();
    s_shown_due = 0;
    s_cache_ok = false;
}

/* -------------------------------------------------------------- the UI */
static bool media_on(void)
{
    const char *n = NULL;
    return whm_ui_pattern_active(&n) && n && strcmp(n, "media") == 0;
}

static void engage(void)
{
    s_engaged = true;
    const char *n = NULL;
    if (whm_ui_pattern_active(&n) && n && strcmp(n, "media") != 0)
        s_ret_pat = n;                      /* a pattern to come back to */
    else if (!media_on())
        s_ret_pat = NULL;                   /* screens or text */
    if (!media_on()) whm_ui_pattern_set("media");
}

static void disengage(void)
{
    if (!s_engaged) return;
    s_engaged = false;
    if (media_on()) {
        if (s_ret_pat) whm_ui_pattern_set(s_ret_pat);
        else whm_ui_pattern_off();
    }
    s_ret_pat = NULL;
}

static void file_close(void)
{
    fp_close(&s_fp);
    s_cache_ok = false;
}

static void publish(void)
{
    LOCK();
    s_pub.state = s_state;
    strlcpy(s_pub.file, s_state == MS_FILE ? s_fp.name : "",
            sizeof(s_pub.file));
    s_pub.fi = s_fp.shown < 0 ? 0 : (uint32_t)s_fp.shown;
    s_pub.nframes = s_fp.nframes;
    s_pub.nidx = s_fp.nidx;
    UNLOCK();
}

void whm_media_poll(void)
{
    int64_t up = esp_timer_get_time();
    if (!s_af_hooked)                     /* (rc9) from the UI task's first poll */
        s_af_hooked = heap_caps_register_failed_alloc_callback(alloc_failed) == ESP_OK;
    if (!s_dither_loaded) {               /* (rc3) 'media dither', saved */
        uint8_t d;
        if (whm_settings_get_u8("m_dither", &d) == ESP_OK) s_dither = d != 0;
        s_dither_loaded = true;
    }
    /* 1. a request, the latest one */
    uint8_t op = RQ_NONE;
    char name[64] = "";
    int64_t start = 0;
    int loop = -1;
    LOCK();
    if (s_rq_taken != s_rq_posted) {
        s_rq_taken = s_rq_posted;
        op = s_rq.op; loop = s_rq.loop; start = s_rq.start;
        strlcpy(name, s_rq.name, sizeof(name));
    }
    UNLOCK();
    if (op == RQ_PLAY) {
        fp_t n;
        if (fp_open(&n, name, start, loop)) {
            if (s_state == MS_LIVE) lane_close(true);
            file_close();
            s_fp = n;                         /* the one swap */
            s_state = MS_FILE;                /* engaged near the downbeat */
            printf("media: '%s' %ux%u @%u.%02u fps, %lu frames%s, downbeat "
                   "in %lld ms\n", n.name, n.w, n.h, n.fps_q8 / 256,
                   (n.fps_q8 % 256) * 100 / 256, (unsigned long)n.nframes,
                   n.loop ? " loop" : "",
                   (long long)((start - whm_wifi_tsf_now()) / 1000));
        }
    } else if (op == RQ_STOP) {
        if (s_state == MS_FILE) file_close();
        if (s_state == MS_LIVE) lane_close(true);
        if (s_state != MS_OFF) disengage();
        s_state = MS_OFF;
    } else if (op == RQ_LIVE) {
        if (s_state == MS_FILE) file_close();
        s_arm_until = up + WHM_LIVE_ARM_MS * 1000LL;
        LOCK();
        s_mute[0] = 0;
        UNLOCK();
        s_state = MS_LIVE;
        engage();                             /* asked for: up at once */
    }
    /* 2. a live sender took the lane */
    bool fresh;
    char who[16];
    LOCK();         /* fresh = complete frames, not a lone fragment */
    fresh = s_from[0] && s_ready_up && up - s_ready_up < WHM_LIVE_IDLE_MS * 1000LL;
    strlcpy(who, s_from, sizeof(who));
    UNLOCK();
    if (fresh) s_arm_until = 0;               /* armed until a sender came */
    if (fresh && s_state != MS_LIVE) {
        if (s_state == MS_FILE) {
            printf("media: live from %s - '%s' stopped\n", who, s_fp.name);
            file_close();
        }
        s_state = MS_LIVE;
    }
    /* 3. the pattern goes up just before there is something to show: the
          screen stays until the downbeat / the first frame's due line */
    int64_t t = whm_wifi_tsf_now();
    if (s_state != MS_OFF && !s_engaged && t > 0 && due_soon(t)) engage();
    /* 4. the clock jumped (a router reboot): nothing on the old timeline
          can fall due on the new one. A DROPOUT is not a jump (0.74.2,
          0.74.1 review #7: a 300 ms TSF blip ended a fleet .whm on that
          one panel for good): the draw holds its last frame while there
          is no TSF, and the show goes on if the clock comes back where the
          uptime says it should be - more than 1 s off, it is a new one */
    bool jump = false;
    if (t > 0) {
        if (s_last_tsf > 0) {
            int64_t expect = s_last_tsf + (up - s_last_tsf_up);
            jump = t < s_last_tsf - 1000000LL ||
                   (s_tsf_gap && llabs(t - expect) > 1000000LL);
        }
        s_last_tsf = t;
        s_last_tsf_up = up;
        s_tsf_gap = false;
    } else if (s_last_tsf > 0) {
        s_tsf_gap = true;                     /* hold */
    }
    if (jump && s_state != MS_OFF) {
        printf("media: the show clock jumped (a new TSF timeline) - media "
               "stopped\n");
        if (s_state == MS_FILE) file_close();
        else lane_close(false);
        disengage();
        s_state = MS_OFF;
    }
    /* 5. the end: a file ran out, the lane went idle, or the viewer left */
    if (s_state == MS_FILE && (s_fp.ended || s_fp.failed)) {
        printf("media: '%s' %s\n", s_fp.name, s_fp.failed ? "failed" : "ended");
        file_close();
        disengage();
        s_state = MS_OFF;
    } else if (s_state == MS_LIVE && !fresh && up >= s_arm_until) {
        lane_close(false);
        disengage();
        s_state = MS_OFF;
    } else if (s_state != MS_OFF && s_engaged && !media_on()) {
        if (s_state == MS_FILE) file_close();
        else lane_close(true);                /* left it: don't re-engage */
        s_ret_pat = NULL;
        s_engaged = false;
        s_state = MS_OFF;
    }
    /* 6. give the ring's PSRAM back after a long quiet */
    if (s_state != MS_LIVE && s_arena) {
        uint8_t *a = NULL;
        LOCK();
        bool busy = s_ring_alloc || up - s_ring_up <= WHM_LIVE_FREE_MS * 1000LL;
        for (int i = 0; i < WHM_LIVE_SLOTS; i++) busy |= s_sl[i].writers != 0;
        if (!busy) {
            a = s_arena;
            s_arena = NULL;
            s_gen++;
            for (int i = 0; i < WHM_LIVE_SLOTS; i++) s_sl[i].st = LS_FREE;
        }
        UNLOCK();
        free(a);
    }
    publish();
}

void whm_media_tick(int64_t tf)
{
    /* tf must be on the show clock: without a TSF the frame wait paces on
       the uptime instead, and a frame chosen from THAT would be garbage -
       hold the last one (0.74.2, review #7) */
    int64_t now = whm_wifi_tsf_now();
    bool on_clock = now > 0 && tf > now - 200000 && tf < now + 200000;
    if (on_clock) {
        if (s_state == MS_LIVE && s_arena) live_draw(tf);
        else if (s_state == MS_FILE) file_draw(tf);
    }
    if (s_cache_ok) whm_display_blit_rgb888(0, 0, 64, 64, s_cache);
    else whm_display_clear();
}

/* --------------------------------------------------- request posting */
esp_err_t whm_media_play(const char *name, int64_t start, int loop_ovr)
{
    if (!whm_media_name_ok(name) || !is_whm(name)) {
        printf("media: '%s' is not a .whm name (5..63 bytes ending .whm, "
               "no / \\ : * ? \" < > |; quote a name with spaces)\n",
               name ? name : "");
        return ESP_ERR_INVALID_ARG;
    }
    char path[96];
    struct stat st;
    if (!media_path(path, sizeof(path), name) || stat(path, &st) != 0) {
        printf("media: no %s\n", path);
        return ESP_ERR_NOT_FOUND;
    }
    post(RQ_PLAY, name, start, loop_ovr);
    return ESP_OK;
}

void whm_media_stop(void) { post(RQ_STOP, NULL, 0, -1); }
void whm_media_live_begin(void) { post(RQ_LIVE, NULL, 0, -1); }
bool whm_media_active(void) { return s_state != MS_OFF; }

bool whm_media_busy_name(const char *name)
{
    LOCK();
    bool b = s_pub.state == MS_FILE && name &&
             strcasecmp(s_pub.file, name) == 0;
    UNLOCK();
    return b;
}

void whm_media_stats(whm_media_stats_t *o)
{
    LOCK();
    *o = s_st;
    o->state = s_pub.state;
    strlcpy(o->file, s_pub.file, sizeof(o->file));
    o->fi = s_pub.fi;
    o->nframes = s_pub.nframes;
    o->indexed = s_pub.nidx;
    strlcpy(o->sender, s_from, sizeof(o->sender));
    strlcpy(o->other, s_other, sizeof(o->other));
    o->ring_used = 0;
    for (int i = 0; i < WHM_LIVE_SLOTS; i++)
        o->ring_used += s_sl[i].st != LS_FREE;
    UNLOCK();
    o->dither = s_dither && s_dither_ok != 0;
}

int whm_media_list(void)
{
    DIR *d = opendir(MEDIA_DIR);
    if (!d) return 0;
    struct dirent *e; int n = 0;
    while ((e = readdir(d))) {
        if (is_whm(e->d_name)) printf("  [%d] %s\n", n++, e->d_name);
    }
    closedir(d);
    if (!n) printf("  (no .whm files - see tools/whmconv.py and "
                   "tools/whmcast.py --upload)\n");
    return n;
}

/* ------------------------------------------------------- the console */
static void status_print(void)
{
    whm_media_stats_t s;
    whm_media_stats(&s);
    static const char *const k_st[] = { "off", "file", "live" };
    printf("media: %s", k_st[s.state < 0 || s.state > 2 ? 0 : s.state]);
    if (s.state == 1)
        printf(" '%s' frame %lu/%lu (indexed %lu)", s.file,
               (unsigned long)s.fi, (unsigned long)s.nframes,
               (unsigned long)s.indexed);
    printf("\nlive:  sender %s, ring %lu/%d, lead %ld ms, re-anchors %lu\n",
           s.sender[0] ? s.sender : "-", (unsigned long)s.ring_used,
           WHM_LIVE_SLOTS, (long)s.lead_ms, (unsigned long)s.reanchors);
    printf("       frags %lu, frames ready %lu shown %lu skipped %lu\n",
           (unsigned long)s.frag_ok, (unsigned long)s.frames_ready,
           (unsigned long)s.frames_shown, (unsigned long)s.frames_skipped);
    printf("       drops: shape %lu clock %lu late %lu ahead %lu sender %lu "
           "muted %lu noring %lu full %lu dup %lu mismatch %lu other %lu\n",
           (unsigned long)s.drop[1], (unsigned long)s.drop[2],
           (unsigned long)s.drop[3], (unsigned long)s.drop[4],
           (unsigned long)s.drop[5], (unsigned long)s.drop[6],
           (unsigned long)s.drop[7], (unsigned long)s.drop[8],
           (unsigned long)s.drop[9], (unsigned long)s.drop[10],
           (unsigned long)s.drop[11]);
    if (s.reanchors || s.late_kept || s.jump_kept)   /* (rc9) the ingest's, and why */
        printf("       re-anchored: start %lu, pts back %lu, pts jump %lu, the sender "
               "late %lu, early %lu; late stamps ridden out %lu, pts jumps kept %lu\n",
               (unsigned long)s.re_why[WHM_RE_START], (unsigned long)s.re_why[WHM_RE_BACK],
               (unsigned long)s.re_why[WHM_RE_JUMP], (unsigned long)s.re_why[WHM_RE_LATE],
               (unsigned long)s.re_why[WHM_RE_EARLY], (unsigned long)s.late_kept,
               (unsigned long)s.jump_kept);
    /* (rc3) the codings, the decode, the colour */
    printf("frames: %lu jpeg, %lu rle shown; the last %s, %lu B, decoded in "
           "%.1f ms (worst %.1f); dither %s\n", (unsigned long)s.jpeg_n,
           (unsigned long)s.rle_n, s.last_enc == WHM_LIVE_ENC_JPEG ? "jpeg" : "rle",
           (unsigned long)s.last_bytes, s.dec_us / 1000.0, s.dec_us_max / 1000.0,
           s_dither ? (s_dither_ok == 0 ? "on, but off: the driver's colour table "
                       "is not the one it assumes" : "on") : "off");
    printf("       drops: decode %lu\n", (unsigned long)s.drop[12]);
    if (s.up_n) {                         /* the ingest panel's own */
        char to[24];
        if (s.fan_peers > 0)
            snprintf(to, sizeof(to), "%ld peer%s", (long)s.fan_peers,
                     s.fan_peers == 1 ? "" : "s");
        else
            snprintf(to, sizeof(to), "%s", s.fan_peers == 0 ? "broadcast"
                     : "NOTHING SENT");
        printf("ingest: %lu frames taken, the last %s %lu B, uploaded in %.1f ms "
               "(worst %.1f), then %.1f ms waiting for the frame before to be out "
               "(worst %.1f)\n",
               (unsigned long)s.up_n, s.up_enc == WHM_LIVE_ENC_JPEG ? "jpeg" : "rle",
               (unsigned long)s.up_bytes, s.up_us / 1000.0, s.up_us_max / 1000.0,
               s.up_wait_us / 1000.0, s.up_wait_us_max / 1000.0);
        /* (rc7) the direct lane: this panel the clock, the sender the
           fan-out (a panel the sender sends to counts its uploads above) */
        if (s.direct_n)
            printf("        direct: %lu of them stamped here and sent to every panel by "
                   "the sender - nothing fanned out\n", (unsigned long)s.direct_n);
        if (s.direct_in)
            printf("        direct: %lu of them sent here by the sender, stamped by the "
                   "ingest\n", (unsigned long)s.direct_in);
        if (s.fan_n) {                    /* (rc7) none on the direct lane */
            printf("fan-out: %lu sent, the last in %.1f ms (worst %.1f) - %lu fragments "
                   "to %s, %lu waits for Wi-Fi buffers in all; due %+ld ms as the last "
                   "fragment went (worst %+ld); %lu not sent (due passed in the queue)\n",
                   (unsigned long)s.fan_n, s.fan_us / 1000.0, s.fan_us_max / 1000.0,
                   (unsigned long)s.fan_frags, to, (unsigned long)s.fan_nomem,
                   (long)s.fan_margin_ms, (long)s.fan_margin_min_ms,
                   (unsigned long)s.fan_late);
            /* (rc4) where the last one's time went */
            printf("         the last's time: seals %.1f ms, sendto %.1f ms (the slowest "
                   "%.1f, the slowest ever %.1f), pauses %.1f ms, the sound's "
                   "datagrams between %.1f ms\n",
                   s.fan_split.seal_us / 1000.0, s.fan_split.send_us / 1000.0,
                   s.fan_split.send_max_us / 1000.0, s.fan_send_max_us / 1000.0,
                   s.fan_split.nap_us / 1000.0, s.fan_split.aud_us / 1000.0);
        }
    }
    whm_la_status_print();               /* (rc4) the cast's sound */
    panel_line();                         /* (rc9) the panel's RAM, its signal */
    printf("upload: PUT /media/<f> with the write token ('http token')\n");
}

/* (0.76.0-rc8) 'media status' and 'media sound', printed to this task's
   stdout - GET /stream/status (http_svc.c) takes them over HTTP */
void whm_media_status_text(void)
{
    status_print();
    whm_la_sound_line();
}

int whm_media_cmd(int argc, char **argv)
{
    const char *v = argc >= 2 ? argv[1] : "list";
    if (!strcmp(v, "list")) {
        printf("media (.whm) on " MEDIA_DIR ":\n");
        whm_media_list();
        return 0;
    }
    if (!strcmp(v, "status")) { status_print(); return 0; }
    /* (0.76.0-rc6) the sound in one line ('fleet media sound': every
       panel's together), this panel's trim, and the transport bench */
    if (!strcmp(v, "sound")) { whm_la_sound_line(); return 0; }
    if (!strcmp(v, "trim")) return whm_la_trim_cmd(argc, argv);
    if (!strcmp(v, "txbench")) {
        int64_t up = esp_timer_get_time(), last;
        LOCK();
        last = s_in.last_up;
        UNLOCK();
        if (last && up - last < 3000000LL) {
            printf("txbench: a cast is coming in - stop it first (the bench "
                   "would measure it, and slow it)\n");
            return 1;
        }
        return whm_sync_txbench(argc >= 3 ? atoi(argv[2]) : 40);
    }
    if (!strcmp(v, "dither")) {           /* (rc3) video's colour */
        if (argc >= 3 && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
            s_dither = !strcmp(argv[2], "on");
            s_dither_loaded = true;
            whm_settings_set_u8("m_dither", s_dither ? 1 : 0);
        } else if (argc >= 3) {
            printf("usage: media dither on|off\n");
            return 1;
        }
        printf("media: dither %s - video's dark colours %s (saved)\n",
               s_dither ? "on" : "off",
               s_dither ? "dithered below the panel's 7-bit step" : "as the panel's "
               "7-bit table shows them");
        return 0;
    }
    if (!strcmp(v, "stop")) {
        whm_media_stop();
        printf("media: stopping\n");
        return 0;
    }
    if (!strcmp(v, "live")) {
        whm_media_live_begin();
        printf("media: LIVE lane armed for %d s - cast to "
               "http://<this-panel>/live, or run tools/whmcast.py --host "
               "<this-panel> --serve 8090 for screen share and camera\n",
               WHM_LIVE_ARM_MS / 1000);
        return 0;
    }
    if (!strcmp(v, "play") && argc >= 3) {
        int loop = -1;
        if (argc >= 4 && !strcmp(argv[3], "loop")) loop = 1;
        else if (argc >= 4 && !strcmp(argv[3], "once")) loop = 0;
        /* a fleet line starts from its shared deadline (exec_at), so every
           unit picks the same slot however late it runs the line (FS-12) */
        int64_t base = whm_sync_exec_at();
        bool fleet = base > 0;
        if (!fleet) base = whm_wifi_tsf_now();
        if (base <= 0) { printf("media: no show clock (TSF)\n"); return 1; }
        int64_t start = whm_media_start_slot(base);
        if (whm_media_play(argv[2], start, loop) != ESP_OK) return 1;
        printf("media: '%s' queued, downbeat in %lld ms%s\n", argv[2],
               (long long)((start - whm_wifi_tsf_now()) / 1000),
               fleet ? " (slot from the fleet deadline)" : "");
        return 0;
    }
    if (!strcmp(v, "recv")) {
        /* 0.74.1's upload window: gone - an open window let anyone on the
           LAN write the card. Uploads take the write token now. */
        printf("media recv: not needed any more (0.74.2) - uploads take the "
               "write token: 'http token' on the panel, or let "
               "tools/whmcast.py --upload fetch it over ssh\n");
        return 0;
    }
    printf("usage: media list|status|sound|play <f.whm> [loop|once]|stop|live|"
           "dither [on|off]|trim [ms]|txbench [n]\n");
    return 1;
}

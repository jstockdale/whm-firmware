/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * mp3_player.c - MP3 playback from /sdcard/media with ID3v2 tags and
 * album art on the panel.
 *
 * Decode: minimp3 (lieff, CC0; vendored as main/minimp3.h).
 * Album art: JPEG APIC frames decoded by the ESP32-S3 mask-ROM TJpgDec
 * (RGB888 output, zero flash cost), scaled to the 64x64 canvas. PNG art
 * gets a drawn placeholder (v1 limitation). Art > 512KB skipped.
 * Tags: ID3v2.3/2.4 TIT2/TPE1; encodings 0/3 copied, UTF-16 flattened to
 * ASCII (the 5x7 font is ASCII anyway).
 * Speaker: single-owner API in audio_test.c; beeps yield while playing.
 */
#include "freertos/idf_additions.h"
#include "mp3_player.h"
#include "http_svc.h"
#include "wifi_tsf.h"

#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include <strings.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "sync.h"
#include <math.h>
#include "esp32s3/rom/tjpgd.h"
#include "esp_rom_sys.h"

#include "audio_test.h"
#include "whm_live_audio.h"                /* (rc4) MODE L */
#include "whm_media.h"
#include "opus.h"
#include "freertos/semphr.h"
#include "storage_test.h"
#include "settings.h"
#include "ui.h"                           /* (rc15) this panel's place in the strip */
#include "whm_spread.h"                   /* (rc15) the stereo across the panels */

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

static const char *TAG = "whm_mp3";

#define WHM_SD_MOUNT "/sdcard"
#define MEDIA_DIR   WHM_SD_MOUNT "/media"
#define MAX_TRACKS  128
#define ART_W       64
#define ART_MAX     (512 * 1024)
#define INBUF_SZ    (16 * 1024)

typedef struct {
    char fname[96];
    char title[48];
    char artist[48];
    uint32_t fsize;
    uint32_t audio_off;      /* first byte after ID3v2 */
    uint32_t apic_off;       /* 0 = none */
    uint32_t apic_len;
    bool apic_jpeg;
    bool at_root;            /* true: file lives at /sdcard, not /media */
} track_t;

typedef enum { OP_PLAY, OP_STOP, OP_PAUSE, OP_RESUME, OP_NEXT, OP_PREV,
               OP_VOL, OP_SESSION, OP_SESSION_END } op_t;
typedef struct { op_t op; int arg; } cmd_t;


static track_t *s_tracks = NULL;
static int s_count = 0;
static int s_cur = -1;
static volatile whm_mp3_state_t s_state = WHM_MP3_STOPPED;
static QueueHandle_t s_q = NULL;
static uint8_t s_vol = 70;

/* (0.76.0-rc15) THE MUSIC'S TWO CHANNELS. The owner: "Can we make it so our
   stereo implementation is an option for the fleet mp3 playback as well" -
   and, of what "off" is: "make off a proper mix of both channels".
   Until rc15 the music went to the codec as it was decoded - two channels -
   and the codec (ES8311) is a one-channel DAC: it plays one of the two
   slots (the left, by its register's default as its driver leaves it; not
   measured on a panel), so the other channel of every track was not heard.
   Now every block is this panel's mix of the two, in both slots
   (whm_spread.h): OFF, half of each - on every panel; ON ('mp3 spread on',
   saved; 'mp3 fleet spread on' for all), this panel's share by its place
   in the strip ('wander <i> <n>') - the left end the left alone, the right
   end the right alone, the middle both. Where the blocks meet the engine
   (the decode loop, a DJ's follower), after the DJ's tee - its followers
   get the two channels and mix their own. The engine and its laws see
   sample counts only: untouched. A one-channel track is the same in both
   slots before and after; the live lane's sound comes mixed (rc8) or
   spread by its sender (rc14) and does not pass here. */
static volatile uint8_t s_spread;         /* NVS mp3_spread: 1 = by this panel's place */
static void spread_out(int16_t *pcm, int frames)
{
    uint8_t idx = 0, n = 1;
    if (s_spread) whm_ui_wander_get(&idx, &n, NULL);
    int32_t a, b;
    whm_spread_gains(s_spread != 0, idx, n, &a, &b);
    whm_spread_mix(pcm, frames, a, b);
}

static uint8_t *s_art = NULL;            /* 64*64*3, PSRAM */
static bool s_art_valid = false;



static FILE *s_f = NULL;
EXT_RAM_BSS_ATTR static mp3dec_t s_dec;
static uint8_t *s_in;                 /* INBUF_SZ bytes, PSRAM */
static int s_in_len = 0;
static bool s_in_eof = false;
static uint32_t s_pos_bytes = 0, s_audio_bytes = 1;
static uint32_t s_kbps_sum = 0, s_kbps_n = 0;
static int s_hz = 44100, s_ch = 2;

/* ================= MODE A v4: one session, one truth ==================
 * A fleet show is a SESSION. The unit that starts it CONDUCTS: it plays
 * the track pristine on its own DAC crystal and publishes its PHASE at
 * 2 Hz (type-8). Every other unit FOLLOWS, resampling continuously to
 * hold that phase. Four laws, each the cure for a field failure (the
 * full story and the servo simulation live in docs/MP3.md):
 *  1. CONTENT = SOURCE samples consumed (played or dropped). v3 counted
 *     OUTPUT samples - clocked by the DAC, blind to the resampler it was
 *     steering. The loop never closed: the servo railed and DROVE the
 *     drift its own readout called small (the owner's report: "in sync
 *     on screen, audibly drifting apart").
 *  2. Every correction is PHYSICAL: drop source samples or insert
 *     silence. No counter is ever rebased to hide an offset (v3's
 *     prime-rebase and 120 ms "hard resync" moved the number, never the
 *     audio - every offset they "fixed" became permanent and invisible).
 *  3. Phase is measured at write-RETURN on both ends - the DAC-paced
 *     instant - EMA-smoothed (1 s), in us against the session epoch:
 *         phase = (content - base)/hz - (t - epoch)
 *     Pipeline depth is identical on both ends and cancels; the random
 *     DMA start phase between boards does NOT cancel, so it is SEEN and
 *     corrected (v3's rebase baked it in).
 *  4. The session is owned by the player task. Other tasks hand it a
 *     PENDING session under s_ma_mux and post OP_SESSION; beacons land
 *     in a locked slot. Nothing else writes engine state.
 * Servo: PI at 10 Hz, Kp 0.10 ppm/us, Ki 0.004 ppm/us/s, conditional-
 * integration anti-windup, +-400 ppm clamp (0.7 cent: inaudible);
 * |err| > 8 ms for 0.5 s -> physical step. Simulated against +-50 ppm
 * crystals and +-2.5 ms measurement noise: 78 us RMS, 23 ppm jitter,
 * worst settle 18 s. The v3 law, same plant: -86 ms after 20 minutes. */
#define MA_LEAD_US        750000LL   /* downbeat lead, every show/track */
#define MA_SERVO_AT_US    400000LL   /* let the DAC pipeline fill first */
#define MA_LATE_US         20000LL   /* missed the downbeat by more: chase */
#define MA_STEP_US         8000.0f   /* physical-step threshold */
#define MA_STEP_TICKS           5    /* ...sustained, in 100 ms ticks */
#define MA_PPM_LIM         400.0f
#define MA_KP                0.10f   /* ppm per us of error */
#define MA_KI               0.004f   /* ppm per us per second */
/* (0.76.0-rc4) MODE L's gains: its markers are absolute and nearly
   noiseless, and the sender's sound card may run 100+ ppm off TSF besides
   the DAC's own +-50 - the integrator has more to learn than Mode A's. 2x
   / 4x Mode A's (tools/modea/live_harness.c: the error while it learns
   ~1 ms -> ~0.5 ms at 130-150 ppm, rms 0.7 -> 0.25 ms; under +-4 ms marker
   noise no worse). Mode A and B keep theirs. */
#define LA_KP                0.20f
#define LA_KI               0.016f
#define MA_TAU_S             1.0f    /* phase EMA time constant */
#define MA_AWAIT_US      5000000LL   /* follower EOF: wait for next track */
#define MA_REANNOUNCE_US 5000000LL   /* conductor re-sends the session */
#define MA_FAST_SKIP     (3 * 1152)  /* header-only skip above this */
/* 0.73.3 - the adversarial review's safety rails (docs/AUDIT-2026-11-27):
   a follower whose beacons stop must SAY so; a downbeat further ahead
   than any real lead is refused; a show whose clock jumps (AP reboot ->
   TSF restarts; roaming) ENDS, loudly, instead of holding or dropping
   minutes; a STOP or PAUSE is honoured only while fresh. */
#define MA_BCN_STALE_US  2000000LL   /* no beacon this long: lock LOST */
#define MA_AHEAD_MAX_US  2000000LL   /* refuse a downbeat further ahead */
#define MA_JUMP_BACK_US  1000000LL   /* TSF ran backwards more: jumped */
#define MA_JUMP_FWD_US  10000000LL   /* ...or forwards between writes */
#define MA_FAULT_US      2000000.0f  /* |phase| or |error| above: broken */
#define MA_FRESH_US     10000000LL   /* STOP/PAUSE older/newer: replay */

typedef enum { ENG_OFF, ENG_MASTER, ENG_FOLLOW_A, ENG_FOLLOW_B,
               ENG_FOLLOW_L } eng_mode_t;          /* L: rc4's live sound */
static volatile eng_mode_t s_eng_mode = ENG_OFF;

typedef struct {
    bool    active, master;
    char    master_name[17];
    char    name[64];
    char    sha[65];
    int64_t epoch;                   /* start_tsf: the downbeat */
    int64_t start_us;                /* track position at the downbeat */
    bool    cont;                    /* the conductor's auto-advance: its
                                        packets carry WHM_PLAY_F_NEXT, so
                                        a unit that walked out of the
                                        show stays out across tracks */
} ma_sess_t;

static portMUX_TYPE s_ma_mux = portMUX_INITIALIZER_UNLOCKED;
static ma_sess_t s_ma;               /* PLAYER TASK ONLY */
static ma_sess_t s_ma_pub;           /* mirror for other tasks - mux */
static ma_sess_t s_ma_pend;          /* handover slot - mux */
static bool s_ma_pend_valid;         /* mux */
static struct {                      /* the show this unit walked out of:
                                        its conductor and the epoch it
                                        left at. Survives the conductor's
                                        auto-advance (F_NEXT) and ends at
                                        that conductor's NEXT explicit
                                        show or another conductor's - mux */
    bool valid;
    char conductor[17];
    int64_t epoch;
} s_ma_left;
static struct { bool valid; char name[64]; int64_t pos_us; }
    s_ma_paused;                     /* fleet pause memory - mux */
static struct {                      /* newest conductor beacon - mux */
    int64_t epoch, tsf, rx_us;
    int32_t phase_us;
    uint32_t n;
} s_bcn;

static struct {                      /* the engine: writer task only */
    int64_t content;                 /* SOURCE samples consumed (law 1) */
    int64_t base;                    /* content at the downbeat */
    int64_t drop;                    /* pending source samples to discard */
    int64_t hold;                    /* pending silence, output samples */
    bool    armed, waited, chase, ema_ok, ref_set;
    int64_t servo_at, last_meas, last_tick, last_bcn_tx, last_reann;
    int64_t ref_off;                 /* Mode B only: stream offset, once */
    float   ema_us, integ;
    int     over_n;
    uint32_t steps;
    int64_t last_t;                  /* previous measuring instant (TSF) */
    const char *fault;               /* set by the engine, acted on by the
                                        player task: the show must end */
} s_e;
static int64_t (*s_due_fn)(int64_t now);   /* Mode B: marker-derived */
static int64_t bf_due(int64_t now);        /* Mode B, defined below */
static void eng_reset(eng_mode_t m);       /* engine v4, below */
/* (0.76.0-rc6) MODE L's DAC count and measurement, which the engine calls
   (defined with MODE L; tools/modea's engine harnesses, built without it,
   give the engine no-ops) */
static void dk_wrote(int k);
static void la_measure(void);
static void la_dry_check(void);
static volatile int32_t s_err_us;          /* smoothed follower error */
static volatile uint32_t s_steps_pub;
static volatile bool s_locked;             /* follower: this show's beacon */
static volatile bool s_awaiting;           /* follower EOF: next track due */
static int64_t s_await_until;
static volatile bool s_ma_diag = true;     /* 1 Hz [A] ledger */
void whm_mp3_diag(bool on) { s_ma_diag = on; }

static int64_t s_rs_posq;                  /* read position, Q32.32 */
static int16_t s_rs_prevL, s_rs_prevR;     /* carry across calls */
static volatile float s_rs_ppm = 0.0f;     /* servo output, for the UI */
static int16_t *s_rs_out;                  /* PSRAM, frames+slack */
/* WHOLE-DESCRIPTOR WRITER (found by the host harness, tools/modea): an
   IDF i2s write returns the instant its last byte is copied, acquiring
   buffers lazily. MP3 frames are 1152 samples, descriptors 240 - so a
   ragged write left the last buffer part-filled and the ring held
   1200+(1..240) frames at return: +-2.7 ms of measurement jitter, and a
   DIFFERENT average on the conductor (fixed 1152s) than on a follower
   (resampled ~1151s) - a ~0.5-1 ms bias between two measurements that
   must share one convention. Writing only whole descriptors makes the
   ring exactly full at every return, on every unit. */
#define MA_STAGE_FRAMES 4096
static int16_t *s_stage;                   /* PSRAM staging */
static int s_stage_n;                      /* staged frames */

float whm_mp3_sync_ppm(void) { return s_rs_ppm; }
bool whm_mp3_is_master(void) { return s_eng_mode == ENG_MASTER; }

static int track_by_fname(const char *name);   /* below */

/* ================= MODE B: DJ streaming (anchor tees PCM) =========
 * Anchor: 'mp3 dj [n]' plays locally AND tees decoded PCM into a
 * ring; a tiny TCP server (:7778, select-loop, <=3 clients, own
 * cursors) frames it as [WHMT marker: tsf + abs sample idx][4800
 * stereo samples] every 100ms. Followers auto-tune on the type-6
 * packet, buffer 150ms in PSRAM, and feed the SAME engine as Mode A
 * (v4: laws 1-3b) - the servo locks to marker-time exactly as it locks
 * to the conductor's phase. */
static void eng_write(const int16_t *out, int frames);   /* below */
static int eng_emit(const int16_t *pcm, int n);          /* below */

#define DJ_PORT      7778
#define DJ_SPAN      4800                 /* samples per marker block */
#define DJ_RING_S    (48000 * 2 / 3)      /* ~660ms tee ring */
#define BF_RING_S    (48000 / 2)          /* follower: 500ms */
#define BF_CHUNK     576                  /* pump write, stereo frames */
/* PSRAM task stacks, in bytes. THE STACK SCAR (0.73.3): all three ran
   4096, and bf_pump kept a 2,304 B sample buffer ON its stack - a
   2,352 B frame before its first call. Any printf the engine reached
   (a servo step, a resync, the [A] ledger) adds 1.7-2.7 KB of newlib
   vfprintf: 5,024 B worst case on a 4,096 B stack, measured from the
   compiled code. Every DJ follower that stepped overran into the PSRAM
   below its stack and rebooted. The buffer lives with the ring now,
   and tools/gates/stackcheck.py holds every mp3 task to its stack. */
#define BF_PUMP_STACK  8192
#define BF_CLI_STACK   6144
#define DJ_SRV_STACK   6144
#define MP3_TASK_STACK 20480

static struct {
    volatile bool on;
    int16_t *ring;                        /* PSRAM, stereo interleaved */
    volatile int64_t widx;                /* absolute sample index */
    volatile int64_t wtsf;                /* tsf at widx */
    TaskHandle_t srv;
} s_dj;

/* Mode B follower. ONE OWNER of the speaker and the engine at a time
   (0.73.3): a stream tunes in only while the player is idle, and the
   player takes both back (bf_preempt) before it opens anything. Before,
   either side could open over the other - two writers on one engine,
   racing the stager's memmove - and the pump closed the speaker on its
   way out whoever had opened it. */
static struct {
    volatile bool on;
    int16_t *ring;                        /* PSRAM, BF_RING_S stereo frames */
    int16_t *pcm;                         /* PSRAM, BF_CHUNK frames: the
                                             pump's buffer, OFF its stack */
    int64_t widx;                         /* absolute index; widx, ref_*  */
    int64_t ref_tsf, ref_idx;             /* and rate under s_bf_mux: 64-  */
    uint32_t rate;                        /* bit pairs tear across tasks   */
    int64_t ridx;                         /* pump only */
    char dj[17];                          /* who this unit is tuned to */
    char left[17];                        /* walked out of this DJ's set */
    char host[36], title[64];
    volatile bool cli_live, pump_live;    /* set before create, cleared by
                                             the task itself at exit: never
                                             a task handle, which
                                             xTaskCreateWithCaps writes
                                             AFTER the task may have run
                                             and gone */
} s_bf;
static portMUX_TYPE s_bf_mux = portMUX_INITIALIZER_UNLOCKED;

static void dj_tee(const int16_t *pcm, int frames)
{
    if (!s_dj.on || !s_dj.ring) return;
    int64_t w = s_dj.widx;
    for (int i = 0; i < frames; i++) {
        int64_t p = (w + i) % DJ_RING_S;
        s_dj.ring[2 * p] = pcm[2 * i];
        s_dj.ring[2 * p + 1] = pcm[2 * i + 1];
    }
    s_dj.widx = w + frames;
    s_dj.wtsf = whm_wifi_tsf_now();
}

static void dj_server_task(void *arg)
{
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = htons(DJ_PORT),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    bind(ls, (struct sockaddr *)&a, sizeof(a));
    listen(ls, 3);
    struct { int fd; int64_t cur; } cl[3] = { { -1, 0 }, { -1, 0 },
                                              { -1, 0 } };
    int16_t *blk = heap_caps_malloc(24 + (size_t)DJ_SPAN * 4,
                                    MALLOC_CAP_SPIRAM);
    printf("dj: stream server on :%d\n", DJ_PORT);
    int64_t last_ann = 0;
    while (s_dj.on) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ls, &rf);
        struct timeval tv = { 0, 20000 };
        if (select(ls + 1, &rf, NULL, NULL, &tv) > 0) {
            int fd = accept(ls, NULL, NULL);
            for (int i = 0; i < 3 && fd >= 0; i++) {
                if (cl[i].fd < 0) {
                    cl[i].fd = fd;
                    cl[i].cur = s_dj.widx - DJ_SPAN;
                    if (cl[i].cur < 0) cl[i].cur = 0;
                    printf("dj: client %d tuned in\n", i);
                    fd = -1;
                }
            }
            if (fd >= 0) close(fd);
        }
        /* ANNOUNCE ONCE THE TEE IS LIVE (0.73.3): the track is open, so
           s_hz and the title are THIS track's; then every 2 s for late
           joiners. Until 0.73.2 the console announced first, before the
           track had opened - rate hard-coded 48000, the PREVIOUS title -
           and a follower tunes on the first announce it hears: a 44.1 kHz
           track played 8.8% fast, starved, and stepped the servo. */
        int64_t nu = esp_timer_get_time();
        if (s_dj.widx > 0 && s_hz > 0 &&
            (!last_ann || nu - last_ann >= 2000000)) {
            last_ann = nu;
            char t2[64];
            whm_mp3_now_title(t2, sizeof(t2));
            whm_sync_djb_send(true, (uint32_t)s_hz, 2, t2);
        }
        if (s_hz <= 0) continue;          /* the marker math divides by it */
        for (int i = 0; i < 3; i++) {
            if (cl[i].fd < 0) continue;
            if (s_dj.widx - cl[i].cur < DJ_SPAN) continue;
            if (s_dj.widx - cl[i].cur > DJ_RING_S - DJ_SPAN) {
                cl[i].cur = s_dj.widx - 2 * DJ_SPAN;   /* lagged: skip */
            }
            uint8_t *hb = (uint8_t *)blk;
            memcpy(hb, "WHMT", 4);
            int64_t mtsf = s_dj.wtsf -
                (int64_t)(s_dj.widx - cl[i].cur) * 1000000LL /
                    (int64_t)s_hz;
            memcpy(hb + 4, &mtsf, 8);
            memcpy(hb + 12, &cl[i].cur, 8);
            uint32_t hz = (uint32_t)s_hz;     /* the STREAM carries its rate
                                                 (bytes 20-23, zero before
                                                 0.73.3) */
            memcpy(hb + 20, &hz, 4);
            for (int k = 0; k < DJ_SPAN; k++) {
                int64_t p = (cl[i].cur + k) % DJ_RING_S;
                blk[12 + 2 * k] = s_dj.ring[2 * p];
                blk[12 + 2 * k + 1] = s_dj.ring[2 * p + 1];
            }
            int want = 24 + DJ_SPAN * 4;
            int off = 0;
            while (off < want) {
                int n = send(cl[i].fd, (uint8_t *)blk + off,
                             (size_t)(want - off), 0);
                if (n <= 0) { close(cl[i].fd); cl[i].fd = -1; break; }
                off += n;
            }
            if (cl[i].fd >= 0) cl[i].cur += DJ_SPAN;
        }
    }
    for (int i = 0; i < 3; i++) if (cl[i].fd >= 0) close(cl[i].fd);
    close(ls);
    free(blk);
    vTaskDeleteWithCaps(NULL);          /* (rc7) created WithCaps: a plain
                                           vTaskDelete left its PSRAM stack
                                           and TCB behind, every session */
}

static int64_t bf_due(int64_t now)
{
    int64_t rt, ri;
    uint32_t rate;
    portENTER_CRITICAL(&s_bf_mux);
    rt = s_bf.ref_tsf;
    ri = s_bf.ref_idx;
    rate = s_bf.rate;
    portEXIT_CRITICAL(&s_bf_mux);
    return ri + (now - rt) * (int64_t)rate / 1000000LL;
}

static bool rd_full(int fd, uint8_t *b, int n)
{
    int off = 0;
    while (off < n) {
        int r = recv(fd, b + off, (size_t)(n - off), 0);
        if (r <= 0) return false;
        off += r;
    }
    return true;
}

static void bf_client_task(void *arg)
{
    (void)arg;
    struct addrinfo hints = { .ai_family = AF_INET,
                              .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port[8];
    snprintf(port, sizeof(port), "%d", DJ_PORT);
    int fd = -1;
    if (getaddrinfo(s_bf.host, port, &hints, &res) == 0 && res) {
        fd = socket(res->ai_family, res->ai_socktype, 0);
        if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen)) {
            close(fd);
            fd = -1;
        }
        freeaddrinfo(res);
    }
    if (fd < 0) {
        printf("mode B: connect to %s:%d failed\n", s_bf.host, DJ_PORT);
        s_bf.on = false;
        s_bf.cli_live = false;
        vTaskDeleteWithCaps(NULL);      /* (rc7) WithCaps: frees its stack */
        return;
    }
    /* a DJ that goes silent ends the set: this task must never hang in
       recv, or the next tune-in would wait on it forever */
    struct timeval rto = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto));
    printf("mode B: tuned to %s ('%s')\n", s_bf.host, s_bf.title);
    uint8_t hdr[24];
    int16_t *pl = heap_caps_malloc((size_t)DJ_SPAN * 4,
                                   MALLOC_CAP_SPIRAM);
    while (s_bf.on && pl) {
        if (!rd_full(fd, hdr, 24)) break;
        if (memcmp(hdr, "WHMT", 4) != 0) break;
        int64_t mtsf, midx;
        uint32_t hz;
        memcpy(&mtsf, hdr + 4, 8);
        memcpy(&midx, hdr + 12, 8);
        memcpy(&hz, hdr + 20, 4);         /* 0 from a pre-0.73.3 DJ */
        if (!rd_full(fd, (uint8_t *)pl, DJ_SPAN * 4)) break;
        if (midx < 0) break;              /* never index the ring negative */
        for (int k = 0; k < DJ_SPAN; k++) {
            int64_t p = (midx + k) % BF_RING_S;
            s_bf.ring[2 * p] = pl[2 * k];
            s_bf.ring[2 * p + 1] = pl[2 * k + 1];
        }
        portENTER_CRITICAL(&s_bf_mux);    /* publish AFTER the samples land */
        s_bf.ref_tsf = mtsf;
        s_bf.ref_idx = midx;
        s_bf.widx = midx + DJ_SPAN;
        if (hz >= 8000 && hz <= 96000) s_bf.rate = hz;
        portEXIT_CRITICAL(&s_bf_mux);
    }
    close(fd);
    free(pl);
    printf("mode B: stream from %s ended\n", s_bf.dj);
    s_bf.on = false;
    s_bf.cli_live = false;
    vTaskDeleteWithCaps(NULL);          /* (rc7) WithCaps: frees its stack */
}

static void bf_pump_task(void *arg)
{
    (void)arg;
    while (s_bf.on) {                     /* one pass per stream rate */
        uint32_t rate = 0;
        int64_t w = 0;
        while (s_bf.on) {                 /* the first block (~150 ms) */
            portENTER_CRITICAL(&s_bf_mux);
            w = s_bf.widx;
            rate = s_bf.rate;
            portEXIT_CRITICAL(&s_bf_mux);
            if (w >= (int64_t)rate * 150 / 1000) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (!s_bf.on) break;
        if (whm_audio_spk_open(rate, 2, s_vol) != ESP_OK) {
            whm_ltsf("mode B: speaker busy - not tuning in to %s\n",
                     s_bf.dj);
            s_bf.on = false;              /* never write to, or close, a
                                             speaker this task didn't open */
            break;
        }
        s_hz = (int)rate;
        s_bf.ridx = w - (int64_t)rate * 150 / 1000;
        eng_reset(ENG_FOLLOW_B);          /* engine v4: closed loop */
        s_e.content = s_bf.ridx;          /* the stream's own index */
        s_e.armed = true;
        s_e.waited = true;
        s_e.servo_at = whm_wifi_tsf_now() + MA_SERVO_AT_US;
        s_due_fn = bf_due;
        whm_ltsf("mode B: locked to %s at %u Hz, playing\n",
                 s_bf.dj, (unsigned)rate);
        while (s_bf.on) {
            uint32_t r2;
            portENTER_CRITICAL(&s_bf_mux);
            w = s_bf.widx;
            r2 = s_bf.rate;
            portEXIT_CRITICAL(&s_bf_mux);
            if (r2 != rate) {             /* the DJ's next track: re-lock */
                whm_ltsf("mode B: %s now %u Hz - re-locking\n",
                         s_bf.dj, (unsigned)r2);
                break;
            }
            int64_t avail = w - s_bf.ridx;
            if (avail > BF_RING_S - DJ_SPAN) {   /* lapped by the client */
                s_bf.ridx = w - (int64_t)rate * 150 / 1000;
                avail = w - s_bf.ridx;
            }
            int want = avail > BF_CHUNK ? BF_CHUNK : (int)avail;
            if (want <= 0) {              /* underrun: silence that is NOT
                                             stream content - v3 fed it to
                                             the engine as 192 phantom
                                             samples per gap. Through the
                                             STAGER (0.73.2): a raw 192-
                                             frame write jumped the staged
                                             remainder and left the DMA
                                             ring off the descriptor grid
                                             for good - law 3a's premise -
                                             a fixed bias of up to 5 ms
                                             after the first underrun. */
                eng_emit(NULL, 192);
            } else {
                for (int k = 0; k < want; k++) {
                    int64_t p = (s_bf.ridx + k) % BF_RING_S;
                    s_bf.pcm[2 * k] = s_bf.ring[2 * p];
                    s_bf.pcm[2 * k + 1] = s_bf.ring[2 * p + 1];
                }
                s_bf.ridx += want;
                spread_out(s_bf.pcm, want);       /* (rc15) the DJ's two channels: this panel's mix */
                eng_write(s_bf.pcm, want);
            }
            if (s_e.fault) {              /* the engine lost the stream's
                                             clock: end, never spin */
                whm_ltsf("mode B: %s - leaving %s's stream\n",
                         s_e.fault, s_bf.dj);
                s_bf.on = false;
            }
            if (!whm_audio_spk_busy()) {  /* closed under us: never spin a
                                             prio-7 loop on failing writes */
                whm_ltsf("mode B: speaker taken - leaving %s's "
                         "stream\n", s_bf.dj);
                s_bf.on = false;
            }
        }
        s_eng_mode = ENG_OFF;
        s_due_fn = NULL;
        whm_audio_spk_close();            /* ours: opened above */
    }
    s_bf.pump_live = false;               /* bf_preempt waits on this */
    vTaskDeleteWithCaps(NULL);          /* (rc7) WithCaps: frees its stack */
}

void whm_mp3_b_on_pkt(const char *from, uint32_t rate, uint8_t ch,
                      bool playing, const char *title)
{
    (void)ch;
    char who[17];
    strlcpy(who, from, sizeof(who));
    if (!playing) {
        bool mine;
        portENTER_CRITICAL(&s_bf_mux);
        if (strncasecmp(s_bf.left, who, 16) == 0)
            s_bf.left[0] = 0;             /* this DJ's NEXT set re-tunes us */
        mine = s_bf.on && strncasecmp(s_bf.dj, who, 16) == 0;
        portEXIT_CRITICAL(&s_bf_mux);
        if (mine) {
            printf("mode B: %s stopped\n", who);
            s_bf.on = false;
        }
        return;
    }
    if (s_dj.on) return;                  /* I'm a DJ myself */
    if (s_bf.on || s_bf.cli_live || s_bf.pump_live)
        return;                           /* tuned - or the last set's
                                             tasks are still leaving */
    bool walked, show;
    portENTER_CRITICAL(&s_bf_mux);
    walked = s_bf.left[0] && strncasecmp(s_bf.left, who, 16) == 0;
    portEXIT_CRITICAL(&s_bf_mux);
    if (walked) return;                   /* a local verb took this unit
                                             out of this set (bf_preempt) */
    portENTER_CRITICAL(&s_ma_mux);
    show = s_ma_pub.active;
    portEXIT_CRITICAL(&s_ma_mux);
    if (s_state != WHM_MP3_STOPPED || show || whm_audio_spk_busy()) {
        static int64_t last;              /* busy: the player owns the
                                             speaker - never open over it */
        int64_t nu = esp_timer_get_time();
        if (!last || nu - last > 30000000) {
            last = nu;
            printf("mode B: %s is on air - this unit is busy "
                   "('mp3 stop' to listen)\n", who);
        }
        return;
    }
    if (!s_bf.ring)
        s_bf.ring = heap_caps_malloc((size_t)BF_RING_S * 4,
                                     MALLOC_CAP_SPIRAM);
    if (!s_bf.pcm)
        s_bf.pcm = heap_caps_malloc((size_t)BF_CHUNK * 2 * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM);
    if (!s_bf.ring || !s_bf.pcm) return;
    portENTER_CRITICAL(&s_bf_mux);
    strlcpy(s_bf.dj, who, sizeof(s_bf.dj));
    s_bf.widx = 0;
    s_bf.ref_tsf = 0;
    s_bf.ref_idx = 0;
    s_bf.rate = rate ? rate : 48000;      /* until the stream's header says */
    portEXIT_CRITICAL(&s_bf_mux);
    s_bf.ridx = 0;
    snprintf(s_bf.host, sizeof(s_bf.host), "%s.local", who);
    strlcpy(s_bf.title, title, sizeof(s_bf.title));
    s_bf.on = true;
    s_bf.cli_live = true;
    s_bf.pump_live = true;
    /* RAM AUDIT w1: PSRAM stacks - TCP client and pump, no flash ops
       (settings reads ride the broker). Sizes: see BF_PUMP_STACK. */
    if (xTaskCreateWithCaps(bf_client_task, "bf_cli", BF_CLI_STACK, NULL, 6,
                            NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_bf.cli_live = false;
        s_bf.on = false;
    }
    if (xTaskCreateWithCaps(bf_pump_task, "bf_pump", BF_PUMP_STACK, NULL, 7,
                            NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_bf.pump_live = false;
        s_bf.on = false;
    }
}

/* player task: the speaker and the engine come back BEFORE the player
   opens a track, starts a show, or stops - and the pump has closed its
   speaker before this returns. A unit taken off a DJ's set this way
   stays off it until that DJ stops (like a Mode A walk-out). */
static void bf_preempt(void)
{
    if (!s_bf.on && !s_bf.pump_live) return;
    bool was = s_bf.on;
    s_bf.on = false;
    for (int i = 0; s_bf.pump_live && i < 100; i++)
        vTaskDelay(1);                    /* <= 1 s; a write is ~5 ms */
    if (s_bf.pump_live) {
        whm_ltsf("mode B: pump still running after 1 s\n");
    }
    if (was) {
        portENTER_CRITICAL(&s_bf_mux);
        strlcpy(s_bf.left, s_bf.dj, sizeof(s_bf.left));
        portEXIT_CRITICAL(&s_bf_mux);
        whm_ltsf("mode B: left %s's stream - back when it "
                 "restarts\n", s_bf.left);
    }
}

bool whm_mp3_b_listening(char *dj, size_t n, uint32_t *rate)
{
    if (!s_bf.on) return false;
    portENTER_CRITICAL(&s_bf_mux);
    if (dj) strlcpy(dj, s_bf.dj, n);
    if (rate) *rate = s_bf.rate;
    portEXIT_CRITICAL(&s_bf_mux);
    return true;
}

void whm_mp3_now_title(char *out, size_t n)
{
    char a[48];
    if (s_cur >= 0 &&
        whm_mp3_track_info(s_cur, out, n, a, sizeof(a)) == ESP_OK &&
        out[0]) {
        return;
    }
    strlcpy(out, "(untitled)", n);
}

bool whm_mp3_dj_active(void) { return s_dj.on; }

esp_err_t whm_mp3_dj_start(int n)
{
    if (s_dj.on) return ESP_OK;
    if (!s_dj.ring) {
        s_dj.ring = heap_caps_malloc((size_t)DJ_RING_S * 4,
                                     MALLOC_CAP_SPIRAM);
        if (!s_dj.ring) return ESP_ERR_NO_MEM;
    }
    s_dj.widx = 0;
    s_dj.on = true;
    /* RAM AUDIT w1: PSRAM stack - media logic, broker-mediated */
    xTaskCreateWithCaps(dj_server_task, "dj_srv", DJ_SRV_STACK, NULL, 6,
                        &s_dj.srv, MALLOC_CAP_SPIRAM);
    whm_mp3_play(n);
    return ESP_OK;
}

void whm_mp3_dj_stop(void)
{
    s_dj.on = false;
    whm_mp3_stop();
}

/* ================= MODE L: the live lane's sound (0.76.0-rc4) =======
 * whm_live_audio.h; docs/MEDIA.md. Every panel - the ingest too - gets
 * the cast's Opus packets ~0.3 s before they are due (whm_la_rx: from the
 * sync receive task, or httpd's own copy), decodes them (libopus 1.5.2,
 * fixed point, components/opus) and plays each sample at its due TSF on
 * ENGINE v4, as a Mode B follower plays a DJ's stream: the newest bundle
 * is the marker (its first sample's index and due), the servo resamples
 * to hold the stream's line (law 3), a physical step holds or drops
 * (law 2). Unlike Mode B there is nobody's phase to follow and nothing to
 * rebase: the error is ABSOLUTE - the sample the DAC plays now (content,
 * less the stager and the DMA ring) against the one due now - so every
 * panel plays sample n at due(n), and the frames shown at that instant
 * are the ones the sender captured with it (whm_media.c: one lane, one
 * clock). The ring's depth is known to a descriptor (5 ms at 48 kHz) and
 * the same on every panel: the panels agree to the servo's accuracy; the
 * sound and the picture to within that 5 ms.
 * The encoder's pre-skip (its lookahead, 312 samples from libopus): the
 * decoder's first output samples are older than the packet's own first
 * sample by that much - counted in the error, never played early.
 * A lost or late packet is concealed (libopus's PLC), never waited for:
 * the DAC ring holds 30 ms, and the packets come ~300 ms early.
 * ONE OWNER of the speaker, as Mode B: the sound tunes in only while the
 * player is idle (no track, show or DJ set), and the player takes the
 * speaker back (la_preempt) before it opens anything. */

/* (0.76.0-rc8) ONE CHANNEL DECODED. The panel's speaker is one channel
   (the ES8311 is a mono codec) and MODE L decoded the stream in stereo -
   two channels' synthesis for one speaker - while the decode was the
   pump's largest cost: on the rc7 bench 6-11.5 ms of a 20 ms packet, 110
   ms at worst, and hundreds of dry descriptors on a busy panel. Asked for
   one channel, libopus decodes a stereo stream's bands, mixes the two in
   the frequency domain and runs one inverse MDCT, one postfilter and one
   de-emphasis (celt_decoder.c, celt_synthesis: "Downmixing a stereo
   stream to mono" - CELT, what libopus codes music as at the casts'
   128-160 kbps). The mix goes to both I2S slots: the speaker gets L+R,
   whichever slot it reads. The live harness keeps two channels (its decoder stub
   marks each sample across both - LA_DEC_CH 2 there) and checks la_widen
   on its own. */
#ifndef LA_DEC_CH
#define LA_DEC_CH 1
#endif
static void la_widen(int16_t *pcm, int n)  /* n samples, one channel ->
                                              n frames, two, in place */
{
    for (int i = n - 1; i >= 0; i--) {
        const int16_t v = pcm[i];
        pcm[2 * i] = v;
        pcm[2 * i + 1] = v;
    }
}
#define LA_SLOTS        96          /* 1.92 s of 20 ms packets ((0.76.0-rc9)
                                       64 until rc8: a sender's lead may be
                                       1 s now, and a bundle up to 1.5 s
                                       ahead - 'too far ahead' past that) */
/* a bundle is refused past WHM_LIVE_AHEAD_MS (http_svc.c): its last packet
   must still find a slot no packet before it holds */
_Static_assert((LA_SLOTS - WHM_LA_POST_MAX) * 20 > WHM_LIVE_AHEAD_MS,
               "the sound's slots reach past the farthest due taken");
#define LA_PUMP_STACK   8192        /* PSRAM; tools/gates/stackcheck.py */
#define LA_END_US       1500000LL   /* no packet this long: the cast ended */
#define LA_REARM_US     30000LL     /* a bundle this far off the line: a
                                       new timeline (a re-anchor) */
#define LA_ARM_US       60000LL     /* arm on a packet due at least this
                                       far ahead (the ring + a decode) */
#define LA_DIAG_US      5000000LL   /* the [L] ledger's pace */
#define LA_SETTLE_US    3000000LL   /* 'on time (worst ...)' from this long
                                       after a start: the servo has learned
                                       the clocks (the live harness's own
                                       settle window) */
#define LA_PLC_MAX      5           /* concealed packets in a row, then
                                       silence (100 ms) */
/* (0.76.0-rc6) THE PUMP'S PLACE. rc4-rc5 ran it at 7 - under the display
   task (11, core 1: a cast frame's JPEG decode is 7-15 ms), the live
   sender (10, core 0) and the receiver (8, core 0) - so a panel whose two
   cores were both busy could keep it from the DAC for the whole ring (30
   ms): the DAC played a descriptor of silence and the panel ran 5 ms late
   from then on. Now 10, either core: above the receiver, level with the
   live sender (the two share core 0 a tick at a time - the pump never
   waits a whole frame's fan-out), below the display (the owner's floor,
   bringup_main.c: render above every app task) - and when core 1 is idle
   between frames it runs there, taking nothing from the fan-out. It needs
   ~3-5 ms of a core a 20 ms packet and gives the core back at every write
   (the DAC paces it); a wait no longer moves its measurement (the DAC's own
   instant, below), and a dry descriptor is made up at once. */
#define LA_PUMP_PRIO    10
#define LA_PUMP_CORE    tskNO_AFFINITY
#define LA_TRIM_MAX_US  50000       /* 'media trim': +-50 ms (17 m of air) */

typedef struct {
    int64_t  idx, due;              /* idx -1: empty */
    uint32_t sid;
    uint16_t len;
    uint8_t  b[WHM_LA_PKT_MAX];
} la_slot_t;

EXT_RAM_BSS_ATTR static struct {   /* PSRAM: internal RAM is the SSH's */
    la_slot_t *sl;                  /* LA_SLOTS, PSRAM */
    int16_t *pcm;                   /* one packet, stereo, PSRAM */
    OpusDecoder *dec;               /* PSRAM (components/opus/whm) */
    SemaphoreHandle_t mx;           /* the slots, the stream: rx + pump */
    /* under mx */
    char from[17];
    uint32_t sid;
    uint16_t skip;
    volatile uint32_t gen;          /* a new stream or timeline: re-arm */
    int64_t  pump_idx;              /* the next packet the pump wants (0:
                                       none yet): one below it is late */
    volatile uint32_t last_rx_ms;   /* esp_timer, ms: one word (no torn
                                       64-bit read from the pump) */
    /* under s_la_mux (the engine reads the marker from the pump) */
    int64_t ref_tsf, ref_idx;
    bool ref_ok;
    volatile bool on;               /* a stream is wanted */
    volatile bool pump_live;        /* set before create, cleared by the
                                       task itself at exit (as Mode B) */
    volatile int state;             /* whm_la_stats_t.state */
    char busy[24];
    whm_la_stats_t st;              /* counters: rx under mx, the rest the
                                       pump's (torn reads are a status
                                       line's problem only) */
} s_la;
static portMUX_TYPE s_la_mux = portMUX_INITIALIZER_UNLOCKED;

/* (0.76.0-rc6) THIS PANEL'S TRIM ('media trim', NVS la_trim_us): its sound
   later (+) or earlier (-) than the lane's line, for where it stands - a
   listener hears a panel 1 m further away 2.9 ms later. 0 unless set. */
static volatile int32_t s_la_trim_us;

static int64_t la_due(int64_t now)
{
    int64_t rt, ri;
    portENTER_CRITICAL(&s_la_mux);
    rt = s_la.ref_tsf;
    ri = s_la.ref_idx;
    portEXIT_CRITICAL(&s_la_mux);
    return ri + (now - rt - s_la_trim_us) * WHM_LA_RATE / 1000000LL;
}

/* (0.76.0-rc6) WHERE THE DAC IS, AT ITS OWN INSTANT (audio_test.c's counts;
   the pump's alone). The I2S driver keeps a queue of the ring's free
   buffers: the DMA's end of a descriptor frees one (and, when the queue is
   already full, drops the oldest - the one it is starting, unwritten: dry),
   and every whole descriptor the stager writes takes one. So the free
   buffers now are F0 + (ends) - (written) - (dry), counted from the
   stream's start; F0 (what the queue held then - the driver does not clear
   it across a disable) is learned as the least value that keeps F >= 0,
   exact from the first write that waited (the opening silence's). At the
   newest end the DMA started the oldest of the (ring - F) buffers still
   to play, so the sample at the DAC then is content - staged - (ring - F)
   descriptors - known at that instant, however late the pump woke. */
static struct {
    bool     on;                    /* counting, for this stream */
    uint32_t e0, d0;                /* the ends and dry at the start */
    uint32_t dry_seen;              /* dry made up so far */
    int64_t  w;                     /* descriptors written since */
    int64_t  f0;                    /* F0, a lower bound until it waits */
    int      free;                  /* F after the newest write (-1: not
                                       known - the counts disagree) */
    int64_t  eof_us;                /* esp_timer at the newest end */
    uint32_t dry_now;               /* the dry count then */
    int32_t  wake_ema;              /* how long after it the pump measured */
} s_dk;

static void dk_begin(void)
{
    whm_dac_clock_t c;
    whm_audio_dac_clock(&c);
    memset(&s_dk, 0, sizeof(s_dk));
    s_dk.e0 = c.eof;
    s_dk.d0 = c.dry;
    s_dk.dry_seen = c.dry;
    s_dk.on = true;
}

/* the stager wrote k whole descriptors (eng_emit, the pump's task) */
static void dk_wrote(int k)
{
    if (k < 0) s_dk.on = false;          /* the stager wrote what is not whole */
    if (!s_dk.on) return;
    whm_dac_clock_t c;
    whm_audio_dac_clock(&c);
    s_dk.w += k;
    int64_t used = s_dk.w + (int64_t)(uint32_t)(c.dry - s_dk.d0) -
                   (int64_t)(uint32_t)(c.eof - s_dk.e0);
    if (used > s_dk.f0) s_dk.f0 = used;  /* F >= 0: F0 at least this */
    int64_t f = s_dk.f0 - used;
    s_dk.free = f >= 0 && f < (int64_t)whm_audio_ring_descs() ? (int)f : -1;
    if (esp_timer_get_time() - c.eof_us > 100000)
        s_dk.free = -1;                  /* no end for 100 ms: the DMA is not
                                            running - its instant means nothing */
    s_dk.eof_us = c.eof_us;
    s_dk.dry_now = c.dry;
}

/* the TSF at a recent esp_timer instant (the two clocks drift apart by
   ppm: nanoseconds over the milliseconds between) */
static int64_t la_tsf_at(int64_t et)
{
    int64_t a = esp_timer_get_time();
    int64_t tsf = whm_wifi_tsf_now();
    int64_t b = esp_timer_get_time();
    if (tsf <= 0) return 0;
    return tsf - ((a + b) / 2 - et);
}

static void eng_follow_measure(int64_t t);   /* ENGINE v4, below */
static uint16_t s_dk_skip;                   /* the pump's stream's pre-skip */

/* MODE L's measurement, after a write (eng_write): at the newest end of a
   descriptor, with the buffers still to play then - not on waking. The
   write's own counts (dk_wrote): consistent with each other, whatever the
   DMA has done since. */
static void la_measure(void)
{
    if (s_dk.on && s_dk.dry_now != s_dk.dry_seen)
        return;                          /* a slip to make up first */
    int64_t t = 0;
    if (s_dk.on && s_dk.free >= 0) t = la_tsf_at(s_dk.eof_us);
    if (t > 0) {
        if (s_dk.free == 0) {            /* rc4-rc5 measured here, on waking */
            int64_t w = esp_timer_get_time() - s_dk.eof_us;
            uint32_t wu = w < 0 ? 0 : w > 1000000 ? 1000000u : (uint32_t)w;
            s_dk.wake_ema += ((int32_t)wu - s_dk.wake_ema) / 16;
            s_la.st.wake_us = (uint32_t)s_dk.wake_ema;
            if (wu > s_la.st.wake_us_max) s_la.st.wake_us_max = wu;
        }
        s_e.ref_off = (int64_t)(whm_audio_ring_descs() - (uint32_t)s_dk.free) *
                      whm_audio_dma_frames() + s_dk_skip;
        s_la.st.meas++;
    } else {                             /* not known: rc5's way, on waking */
        t = whm_wifi_tsf_now();
        s_e.ref_off = (int64_t)whm_audio_ring_frames() + s_dk_skip;
        s_la.st.meas_old++;
    }
    eng_follow_measure(t);
}

/* a descriptor the DAC played unwritten: the stream runs one descriptor
   late from then on - made up at once, physically (law 2: that many
   samples dropped - the stager's late leftover first, then the source's),
   and the error's average restarted from measurements taken once the
   make-up has reached the DAC (a ring and a descriptor on) */
static void la_dry_check(void)
{
    if (!s_dk.on) return;
    whm_dac_clock_t c;
    whm_audio_dac_clock(&c);
    uint32_t k = c.dry - s_dk.dry_seen;
    if (!k) return;
    s_dk.dry_seen = c.dry;
    s_la.st.dry += k;
    int64_t need = (int64_t)k * whm_audio_dma_frames();
    /* the stager's leftover first: written before the gap, it is the
       oldest, and now late by it (the live harness found it - a few ms
       played 20-40 ms late after a long gap) */
    if (s_stage && s_stage_n > 0) {
        int ds = (int64_t)s_stage_n < need ? s_stage_n : (int)need;
        s_stage_n -= ds;
        memmove(s_stage, s_stage + 2 * ds, (size_t)s_stage_n * 2 * sizeof(int16_t));
        need -= ds;
    }
    s_e.drop += need;
    s_e.ema_ok = false;
    s_e.over_n = 0;
    int64_t now = whm_wifi_tsf_now();
    s_e.servo_at = now + (int64_t)(whm_audio_ring_frames() +
                                   whm_audio_dma_frames()) * 1000000LL / s_hz;
    static int64_t said;
    if (!said || now - said > 10000000LL) {
        said = now;
        whm_ltsf("live sound: the DAC played %lu descriptor%s nobody had written "
                 "(the pump was kept from it for the ring) - made up at once "
                 "(%lu in all)\n", (unsigned long)k, k == 1 ? "" : "s",
                 (unsigned long)s_la.st.dry);
    }
}

/* the player task: the speaker back before it opens anything (Mode B's
   bf_preempt). The cast's sound comes back by itself once the player
   is idle again - the next bundle tunes in. */
static void la_preempt(void)
{
    if (!s_la.on && !s_la.pump_live) return;
    s_la.on = false;
    for (int i = 0; s_la.pump_live && i < 100; i++)
        vTaskDelay(1);                    /* <= 1 s; a write is ~5 ms */
    if (s_la.pump_live) whm_ltsf("live sound: pump still running after 1 s\n");
}

/* why this panel cannot play the cast's sound now, or NULL */
static const char *la_busy_why(void)
{
    bool show;
    portENTER_CRITICAL(&s_ma_mux);
    show = s_ma_pub.active;
    portEXIT_CRITICAL(&s_ma_mux);
    if (show) return "an mp3 show";
    if (s_dj.on) return "DJ";
    if (s_bf.on || s_bf.pump_live) return "a DJ's set";
    if (s_state != WHM_MP3_STOPPED) return "mp3 playing";
    if (whm_audio_spk_busy()) return "speaker busy";
    return NULL;
}

static void la_pump_task(void *arg);

void whm_la_rx(const char *from, uint32_t sid, int64_t idx, int64_t due,
               uint16_t skip, const uint8_t *b, int len, int npk)
{
    if (!s_la.mx || !s_la.sl || npk < 1 || idx < 0) return;
    int g = whm_media_live_audio_gate(from);
    if (g) {
        s_la.st.pkts_drop += (uint32_t)npk;
        if (g == WHM_LV_E_MUTED && s_la.on && !strncmp(s_la.from, from, 16))
            s_la.on = false;              /* 'media stop' here: silent now,
                                             not after the buffered tail */
        return;
    }
    int64_t up = esp_timer_get_time(), tsf = whm_wifi_tsf_now();
    xSemaphoreTake(s_la.mx, portMAX_DELAY);
    bool fresh = strncmp(s_la.from, from, 16) || sid != s_la.sid;
    if (!fresh && s_la.ref_ok) {          /* the same line as the marker's? */
        int64_t pd = s_la.ref_tsf +
                     (idx - s_la.ref_idx) * 1000000LL / WHM_LA_RATE;
        if (due - pd > LA_REARM_US || pd - due > LA_REARM_US) {
            fresh = true;                 /* the lane re-anchored */
            s_la.st.rearms++;
        }
    }
    if (fresh) {
        for (int i = 0; i < LA_SLOTS; i++) s_la.sl[i].idx = -1;
        s_la.pump_idx = 0;
        strlcpy(s_la.from, from, sizeof(s_la.from));
        if (sid != s_la.sid || !s_la.st.streams) s_la.st.streams++;
        s_la.sid = sid;
        s_la.gen++;
        portENTER_CRITICAL(&s_la_mux);
        s_la.ref_ok = false;
        portEXIT_CRITICAL(&s_la_mux);
    }
    s_la.skip = skip;
    int off = 0, kept = 0;
    for (int k = 0; k < npk; k++) {
        int pl = b[off] | b[off + 1] << 8;
        off += 2;
        int64_t pi = idx + (int64_t)k * WHM_LA_PKT_SAMPLES;
        la_slot_t *s = &s_la.sl[(pi / WHM_LA_PKT_SAMPLES) % LA_SLOTS];
        /* late: the pump has passed it (played or concealed), or a newer
           packet holds its slot - counted, never stored (a slot the pump
           emptied would otherwise keep a packet nothing plays) */
        if (pi < s_la.pump_idx || (s->idx > pi && s->sid == sid))
            s_la.st.pkts_late++;
        else if (s->idx == pi && s->sid == sid) s_la.st.pkts_dup++;
        else {
            s->idx = pi;
            s->sid = sid;
            s->due = due + (int64_t)k * WHM_LA_PKT_SAMPLES * 1000000LL /
                           WHM_LA_RATE;
            s->len = (uint16_t)pl;
            memcpy(s->b, b + off, (size_t)pl);
            s_la.st.pkts_rx++;
            kept++;
        }
        off += pl;
    }
    if (!kept) {                          /* all late or held: a copy, or a
                                             replay - it steers nothing and
                                             keeps no stream alive */
        xSemaphoreGive(s_la.mx);
        return;
    }
    portENTER_CRITICAL(&s_la_mux);
    if (!s_la.ref_ok || idx > s_la.ref_idx) {   /* the newest bundle */
        s_la.ref_tsf = due;
        s_la.ref_idx = idx;
        s_la.ref_ok = true;
    }
    portEXIT_CRITICAL(&s_la_mux);
    s_la.last_rx_ms = (uint32_t)(up / 1000);
    s_la.st.lead_ms = tsf > 0 ? (int32_t)((due - tsf) / 1000) : 0;
    xSemaphoreGive(s_la.mx);
    if (s_la.on || s_la.pump_live) return;
    const char *why = la_busy_why();
    if (why) {                            /* the player owns the speaker */
        strlcpy(s_la.busy, why, sizeof(s_la.busy));
        s_la.state = 3;
        return;
    }
    /* (0.76.0-rc11) the claim under the lock: three tasks call this now
       (the sync receiver, the server, the stream's - http_svc.c), and two
       bundles arriving together both passed the test above - two pumps on
       one DAC (the decode audit of 2026-12-01) */
    portENTER_CRITICAL(&s_la_mux);
    bool mine = !s_la.on && !s_la.pump_live;
    if (mine) {
        s_la.on = true;
        s_la.pump_live = true;
    }
    portEXIT_CRITICAL(&s_la_mux);
    if (!mine) return;
    s_la.busy[0] = 0;
    s_la.state = 1;
    /* a PSRAM stack: decode, the engine, I2S - no flash operation
       (tools/gates/psram_stack_check.py) */
    if (xTaskCreatePinnedToCoreWithCaps(la_pump_task, "la_pump", LA_PUMP_STACK,
                                        NULL, LA_PUMP_PRIO, NULL, LA_PUMP_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_la.pump_live = false;
        s_la.on = false;
        s_la.state = 0;
    }
}

/* the packet at idx (stream sid) into p, or false; the pump asks for
   each packet once, in order, so it is past idx after this */
static bool la_take(int64_t idx, uint32_t sid, uint8_t *p, int *len)
{
    bool ok = false;
    xSemaphoreTake(s_la.mx, portMAX_DELAY);
    if (sid == s_la.sid && idx + WHM_LA_PKT_SAMPLES > s_la.pump_idx)
        s_la.pump_idx = idx + WHM_LA_PKT_SAMPLES;
    la_slot_t *s = &s_la.sl[(idx / WHM_LA_PKT_SAMPLES) % LA_SLOTS];
    if (s->idx == idx && s->sid == sid) {
        *len = s->len;
        memcpy(p, s->b, s->len);
        s->idx = -1;
        ok = true;
    }
    xSemaphoreGive(s_la.mx);
    return ok;
}

static void la_diag(int64_t t, int64_t next)
{
    static int64_t last;
    if (!s_ma_diag || t - last < LA_DIAG_US) return;
    last = t;
    whm_ltsf("[L] %s err=%+.2fms ppm=%+.0f steps=%u played=%lu plc=%lu "
             "dec=%.1fms (worst %.1f) lead=%dms dry=%lu woke=%.2fms (worst "
             "%.2f) at=%lld\n", s_la.from,
             (double)(s_e.ema_us / 1000.0f), (double)s_rs_ppm,
             (unsigned)s_e.steps, (unsigned long)s_la.st.pkts_played,
             (unsigned long)s_la.st.pkts_plc, s_la.st.dec_us / 1000.0,
             s_la.st.dec_us_max / 1000.0, (int)s_la.st.lead_ms,
             (unsigned long)s_la.st.dry, s_la.st.wake_us / 1000.0,
             s_la.st.wake_us_max / 1000.0, (long long)next);
}

/* no packet for LA_END_US: the cast has ended (or this panel left it) */
static bool la_quiet(void)
{
    uint32_t nms = (uint32_t)(esp_timer_get_time() / 1000);
    return nms - s_la.last_rx_ms > (uint32_t)(LA_END_US / 1000);
}

static void la_pump_task(void *arg)
{
    (void)arg;
    static uint8_t *pk;                   /* one packet, PSRAM */
    if (!pk) pk = heap_caps_malloc(WHM_LA_PKT_MAX, MALLOC_CAP_SPIRAM);
    if (!s_la.dec) {
        int e = 0;
        s_la.dec = opus_decoder_create(WHM_LA_RATE, LA_DEC_CH, &e);   /* (rc8) */
        if (e != OPUS_OK) s_la.dec = NULL;
    }
    bool open = false;
    if (!pk || !s_la.dec || !s_la.pcm) {
        whm_ltsf("live sound: no memory for the decoder (PSRAM)\n");
        s_la.on = false;
    }
    while (s_la.on) {
        /* ARM: the earliest packet still far enough ahead */
        uint32_t gen, sid;
        uint16_t skip;
        int64_t next = -1, due0 = 0, now = whm_wifi_tsf_now();
        xSemaphoreTake(s_la.mx, portMAX_DELAY);
        gen = s_la.gen;
        sid = s_la.sid;
        skip = s_la.skip;
        for (int i = 0; i < LA_SLOTS; i++) {
            const la_slot_t *s = &s_la.sl[i];
            if (s->idx < 0 || s->sid != sid || s->due < now + LA_ARM_US) continue;
            if (next < 0 || s->idx < next) { next = s->idx; due0 = s->due; }
        }
        xSemaphoreGive(s_la.mx);
        if (next < 0) {
            if (la_quiet()) break;                                /* over */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!open) {
            const char *why = la_busy_why();
            if (why || whm_audio_spk_open(WHM_LA_RATE, 2, s_vol) != ESP_OK) {
                strlcpy(s_la.busy, why ? why : "speaker busy", sizeof(s_la.busy));
                s_la.state = 3;
                s_la.on = false;
                break;
            }
            open = true;
            whm_ltsf("live sound: playing %s's cast\n", s_la.from);
        }
        s_hz = WHM_LA_RATE;
        eng_reset(ENG_FOLLOW_L);
        opus_decoder_ctl(s_la.dec, OPUS_RESET_STATE);
        const int64_t ring = (int64_t)whm_audio_ring_frames();
        s_e.content = next;
        s_e.armed = true;
        s_e.waited = true;
        s_e.ref_off = ring + skip;        /* absolute: see the head note */
        s_e.ref_set = true;
        s_due_fn = la_due;
        s_dk_skip = skip;
        /* THE FIRST SAMPLE ON ITS DUE, to the sample. A ring and a
           descriptor of silence first: whole descriptors, so the last write
           waits for the DAC - at its return the ring is exactly full and
           the instant is the DAC's (law 3a). The next sample written plays
           a ring later. So the silence still owed - or the source to drop,
           if the packet came too late for that - is known exactly. The
           decoder's first sample is the pre-skip older than the packet's.
           (tools/modea/live_harness.c: a start timed from the clock alone
           landed 0-5 ms late - the DMA's phase - and the servo took ~20 s
           to take it out.) */
        /* (rc6) and its instant is the DAC's: the newest end of a
           descriptor (audio_test.c), with the buffers still to play then -
           the whole ring, unless the pump woke late - not the moment the
           pump came back; and the panel's trim ('media trim') */
        dk_begin();
        eng_emit(NULL, (int)(ring + whm_audio_dma_frames()));
        s_dk.dry_seen = s_dk.dry_now;     /* the queue the driver kept from
                                             before - not this stream's */
        int64_t t1 = la_tsf_at(s_dk.eof_us);
        int64_t q = ring;
        if (t1 <= 0 || s_dk.free < 0) t1 = whm_wifi_tsf_now();   /* rc5's */
        else q = ring - (int64_t)s_dk.free * whm_audio_dma_frames();
        int64_t owe = ((due0 + s_la_trim_us - t1) * WHM_LA_RATE + 500000) /
                      1000000LL - skip - q;
        if (owe > 0) eng_emit(NULL, (int)owe);    /* staged: no gap after */
        else s_e.drop = -owe;                     /* late: law 2, physically */
        s_e.servo_at = t1 + MA_SERVO_AT_US;
        const int64_t settle_at = t1 + LA_SETTLE_US;
        s_la.st.err_us = 0;
        s_la.st.err_worst_us = 0;
        s_la.st.wake_us_max = 0;          /* (rc6) this stream's, as the worst */
        s_la.state = 2;
        int plc_run = 0, trail = 0;       /* trail: concealed since the last
                                             real packet - at the stream's
                                             end, not a loss: uncounted */
        while (s_la.on) {
            int len = 0;
            int64_t t0 = esp_timer_get_time();
            int n;
            if (plc_run >= LA_PLC_MAX && !la_take(next, sid, pk, &len)) {
                n = 0;                    /* a long gap: silence, not a ghost
                                             (libopus fades its concealment;
                                             this spares the CPU too) */
                s_la.st.pkts_plc++;
                trail++;
            } else if (len || la_take(next, sid, pk, &len)) {
                plc_run = 0;
                trail = 0;
                n = opus_decode(s_la.dec, pk, len, s_la.pcm,
                                WHM_LA_PKT_SAMPLES, 0);
                if (n != WHM_LA_PKT_SAMPLES) {  /* checked at the door: a
                                                   decoder error, concealed */
                    n = opus_decode(s_la.dec, NULL, 0, s_la.pcm,
                                    WHM_LA_PKT_SAMPLES, 0);
                    s_la.st.pkts_plc++;
                } else {
                    s_la.st.pkts_played++;
                }
            } else {                      /* lost or late: concealed */
                n = opus_decode(s_la.dec, NULL, 0, s_la.pcm,
                                WHM_LA_PKT_SAMPLES, 0);
                s_la.st.pkts_plc++;
                plc_run++;
                trail++;
            }
            uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
            s_la.st.dec_us = dt;
            if (dt > s_la.st.dec_us_max) s_la.st.dec_us_max = dt;
            if (n != WHM_LA_PKT_SAMPLES) {
                memset(s_la.pcm, 0, WHM_LA_PKT_SAMPLES * 2 * sizeof(int16_t));
                n = WHM_LA_PKT_SAMPLES;
            } else if (LA_DEC_CH == 1) {
                la_widen(s_la.pcm, n);    /* (rc8) the one channel to both */
            }
            eng_write(s_la.pcm, n);
            next += WHM_LA_PKT_SAMPLES;
            /* the engine's figures for 'media status' - kept after the
               stream ends, so a status read after a cast still says how
               it went; the worst once settled. They are the engine's own
               view - its error against the markers, their noise in it:
               on the live harness 0.5-1.3 ms worst where the truth was
               under 1 ms */
            const int64_t tn = whm_wifi_tsf_now();
            const int32_t e = (int32_t)s_e.ema_us;
            s_la.st.err_us = e;
            s_la.st.ppm = s_rs_ppm;
            s_la.st.steps = s_e.steps;
            if (tn >= settle_at && (e < 0 ? -e : e) > s_la.st.err_worst_us)
                s_la.st.err_worst_us = e < 0 ? -e : e;
            la_diag(tn, next);
            if (s_e.fault) {
                whm_ltsf("live sound: %s - re-arming\n", s_e.fault);
                break;
            }
            if (!whm_audio_spk_busy()) {  /* closed under us */
                s_la.on = false;
                break;
            }
            if (s_la.gen != gen) break;    /* a new stream or timeline */
            if (la_quiet()) {              /* the end: what it concealed
                                              since the last packet was the
                                              wait to know it, not a loss */
                s_la.st.pkts_plc -= (uint32_t)trail;
                break;
            }
        }
        if (la_quiet()) break;
    }
    s_eng_mode = ENG_OFF;
    s_due_fn = NULL;
    s_dk.on = false;
    if (open) {
        whm_audio_spk_close();
        whm_ltsf("live sound: %s's cast ended\n", s_la.from);
    }
    s_la.on = false;
    if (s_la.state != 3) s_la.state = 0;
    s_la.pump_live = false;               /* la_preempt waits on this */
    vTaskDeleteWithCaps(NULL);
}

/* app_main, before whm_sync_init and whm_http_start: the slots and their
   lock exist before a receive task or httpd can deliver a packet (the
   player's own init comes after both) */
void whm_la_init(void)
{
    if (s_la.mx) return;
    la_slot_t *sl = heap_caps_malloc(LA_SLOTS * sizeof(la_slot_t),
                                     MALLOC_CAP_SPIRAM);
    if (sl) for (int i = 0; i < LA_SLOTS; i++) sl[i].idx = -1;
    s_la.sl = sl;
    s_la.pcm = heap_caps_malloc(WHM_LA_PKT_SAMPLES * 2 * sizeof(int16_t),
                                MALLOC_CAP_SPIRAM);
    s_la.mx = xSemaphoreCreateMutex();
    if (!sl || !s_la.pcm || !s_la.mx)
        ESP_LOGE(TAG, "live sound: no memory (PSRAM) - the panels' sound is off");
    uint32_t tr = 0;                      /* (rc6) 'media trim', kept */
    if (whm_settings_get_u32("la_trim_us", &tr) == ESP_OK) {
        int32_t v = (int32_t)tr;
        if (v >= -LA_TRIM_MAX_US && v <= LA_TRIM_MAX_US) s_la_trim_us = v;
    }
}

void whm_la_stats(whm_la_stats_t *o)
{
    *o = s_la.st;
    o->trim_us = s_la_trim_us;
    o->state = s_la.state;
    memcpy(o->from, s_la.from, sizeof(o->from));
    o->from[16] = 0;
    strlcpy(o->busy, s_la.busy, sizeof(o->busy));
    o->sid = s_la.sid;
}

void whm_la_status_print(void)
{
    whm_la_stats_t s;
    whm_la_stats(&s);
    static const char *k_st[] = { "off", "starting", "playing", "busy" };
    printf("sound: %s", k_st[s.state & 3]);
    if (s.state == 3) printf(" (%s - it plays when the speaker is free)", s.busy);
    if (s.from[0]) printf(", %s's cast (stream %08lx)", s.from, (unsigned long)s.sid);
    printf("; %lu streams, %lu re-arms\n", (unsigned long)s.streams,
           (unsigned long)s.rearms);
    printf("       packets: %lu in, %lu played, %lu concealed, %lu late, %lu "
           "twice, %lu refused; the newest due %+ld ms ahead\n",
           (unsigned long)s.pkts_rx, (unsigned long)s.pkts_played,
           (unsigned long)s.pkts_plc, (unsigned long)s.pkts_late,
           (unsigned long)s.pkts_dup, (unsigned long)s.pkts_drop,
           (long)s.lead_ms);
    printf("       decode %.1f ms a packet (worst %.1f) of its 20; on time "
           "%+.2f ms (worst %.2f), %+.0f ppm, %lu steps%s\n", s.dec_us / 1000.0,
           s.dec_us_max / 1000.0, s.err_us / 1000.0, s.err_worst_us / 1000.0,
           (double)s.ppm, (unsigned long)s.steps,
           s.state != 2 && s.streams ? " (the last stream's)" : "");
    /* (rc6) the DAC's own instants */
    printf("       the DAC: %lu descriptors played unwritten (5 ms each, made up "
           "at once); measured at its own instant %lu times (%lu on waking); "
           "the pump woke %.2f ms after it (worst %.2f) - rc5's error; trim "
           "%+.1f ms\n", (unsigned long)s.dry, (unsigned long)s.meas,
           (unsigned long)s.meas_old, s.wake_us / 1000.0, s.wake_us_max / 1000.0,
           s.trim_us / 1000.0);
}

/* (0.76.0-rc6) 'media sound': ONE line (a fleet line's answer is the last
   line printed, 160 characters) - 'fleet media sound' on One shows every
   panel's beside each other */
void whm_la_sound_line(void)
{
    whm_la_stats_t s;
    whm_la_stats(&s);
    static const char *k_st[] = { "off", "starting", "playing", "busy" };
    printf("sound %s%s: on time %+.2f ms (worst %.2f) %+.0f ppm %lu steps %lu dry; "
           "decode %.1f (worst %.1f); woke %.2f (worst %.2f); trim %+.1f\n",
           k_st[s.state & 3], s.state != 2 && s.streams ? " (last)" : "",
           s.err_us / 1000.0, s.err_worst_us / 1000.0, (double)s.ppm,
           (unsigned long)s.steps, (unsigned long)s.dry, s.dec_us / 1000.0,
           s.dec_us_max / 1000.0, s.wake_us / 1000.0, s.wake_us_max / 1000.0,
           s.trim_us / 1000.0);
}

/* (0.76.0-rc6) 'media trim [ms]': this panel's sound later (+) or earlier
   (-) than the lane's line, kept in NVS. For where a panel stands: sound
   takes 2.9 ms a metre, so a panel 1 m nearer the listener than the
   furthest is trimmed +2.9 to arrive with it. */
int whm_la_trim_cmd(int argc, char **argv)
{
    if (argc >= 3) {
        char *e = NULL;
        double ms = strtod(argv[2], &e);
        if (!e || e == argv[2] || *e || !(ms >= -LA_TRIM_MAX_US / 1000.0) ||
            !(ms <= LA_TRIM_MAX_US / 1000.0)) {
            printf("usage: media trim [ms]  (-50..50; + later, - earlier; 0 none)\n");
            return 1;
        }
        int32_t us = (int32_t)(ms * 1000.0 + (ms >= 0 ? 0.5 : -0.5));
        s_la_trim_us = us;
        if (whm_settings_set_u32("la_trim_us", (uint32_t)us) != ESP_OK)
            printf("media: trim set, but not saved (NVS)\n");
    }
    printf("media: this panel's sound trim %+.1f ms (%s) - sound takes 2.9 ms a "
           "metre\n", s_la_trim_us / 1000.0, s_la_trim_us ? "later if +, earlier "
           "if -" : "none");
    return 0;
}

/* ================= ENGINE v4 (the four laws: see MODE A above) ===== */
static void eng_reset(eng_mode_t m)
{
    memset(&s_e, 0, sizeof(s_e));
    s_rs_posq = 0;
    s_rs_prevL = s_rs_prevR = 0;
    s_rs_ppm = 0.0f;
    s_err_us = 0;
    s_steps_pub = 0;
    s_locked = false;
    s_stage_n = 0;
    s_eng_mode = m;
}

/* stage pcm (NULL = silence) and write only whole DMA descriptors.
   Returns frames actually written: a non-zero return happened at a
   DAC-paced instant (the writer is ahead, so each flush blocked for
   its buffers) - the only moments worth measuring. */
static int eng_emit(const int16_t *pcm, int n)
{
    if (!s_stage) {
        s_stage = heap_caps_malloc(MA_STAGE_FRAMES * 2 * sizeof(int16_t),
                                   MALLOC_CAP_SPIRAM);
    }
    int desc = (int)whm_audio_dma_frames();
    if (!s_stage || desc <= 0 || desc * 2 > MA_STAGE_FRAMES) {
        static int16_t z[2 * 64];         /* degraded: direct writes */
        dk_wrote(-1);                     /* (rc6) not whole: not counted */
        if (pcm) {
            whm_audio_spk_write(pcm, (size_t)n * 2 * sizeof(int16_t));
            return n;
        }
        for (int left = n; left > 0; left -= 64) {
            int k = left > 64 ? 64 : left;
            memset(z, 0, sizeof(z));      /* soft volume works in place */
            whm_audio_spk_write(z, (size_t)k * 2 * sizeof(int16_t));
        }
        return n;
    }
    int wrote = 0;
    while (n > 0) {
        int k = MA_STAGE_FRAMES - s_stage_n;
        if (k > n) k = n;
        if (pcm) {
            memcpy(s_stage + 2 * s_stage_n, pcm,
                   (size_t)k * 2 * sizeof(int16_t));
            pcm += 2 * k;
        } else {
            memset(s_stage + 2 * s_stage_n, 0,
                   (size_t)k * 2 * sizeof(int16_t));
        }
        s_stage_n += k;
        n -= k;
        int whole = s_stage_n - s_stage_n % desc;
        if (whole > 0) {
            whm_audio_spk_write(s_stage, (size_t)whole * 2 * sizeof(int16_t));
            dk_wrote(whole / desc);       /* (rc6) MODE L's DAC count */
            s_stage_n -= whole;
            memmove(s_stage, s_stage + 2 * whole,
                    (size_t)s_stage_n * 2 * sizeof(int16_t));
            wrote += whole;
        }
    }
    return wrote;
}

static void eng_ema(float x, int64_t t)
{
    if (!s_e.ema_ok) {
        s_e.ema_us = x;
        s_e.ema_ok = true;
    } else if (s_e.last_meas) {
        float dt = (float)(t - s_e.last_meas) * 1e-6f;
        if (dt > 0.0f) {
            if (dt > 1.0f) dt = 1.0f;
            s_e.ema_us += dt / (MA_TAU_S + dt) * (x - s_e.ema_us);
        }
    }
    s_e.last_meas = t;
}

static void eng_diag(int64_t t)
{
    static int64_t last;
    if (!s_ma_diag || t - last < 1000000) return;
    last = t;
    if (s_eng_mode == ENG_MASTER) {
        whm_ltsf("[A] M conducting phase=%+.2fms content=%lld\n",
               (double)(s_e.ema_us / 1000.0f), (long long)s_e.content);
        return;
    }
    uint32_t nb;
    int64_t rx;
    portENTER_CRITICAL(&s_ma_mux);
    nb = s_bcn.n;
    rx = s_bcn.rx_us;
    portEXIT_CRITICAL(&s_ma_mux);
    whm_ltsf("[A] F err=%+.2fms ppm=%+.0f integ=%+.0f steps=%u "
           "bcn=%u age=%lldms%s\n",
           (double)(s_e.ema_us / 1000.0f), (double)s_rs_ppm,
           (double)s_e.integ, (unsigned)s_e.steps, (unsigned)nb,
           nb ? (long long)((esp_timer_get_time() - rx) / 1000) : -1LL,
           s_locked ? "" : " (no beacon yet)");
}

/* the follower's reference: where the conductor's content is at t */
static bool eng_ref_due(int64_t t, int64_t *due)
{
    if (s_eng_mode == ENG_FOLLOW_B || s_eng_mode == ENG_FOLLOW_L) {
        if (!s_due_fn) return false;
        *due = s_due_fn(t);
        return true;
    }
    int64_t ep, rx;
    int32_t ph;
    uint32_t nb;
    portENTER_CRITICAL(&s_ma_mux);
    ep = s_bcn.epoch;
    ph = s_bcn.phase_us;
    nb = s_bcn.n;
    rx = s_bcn.rx_us;
    portEXIT_CRITICAL(&s_ma_mux);
    if (!nb || ep != s_ma.epoch) return false;
    if (esp_timer_get_time() - rx > MA_BCN_STALE_US) {
        /* STALE (0.73.3): v4 kept steering to - and SHOWING - the last
           beacon forever: 120 s of loss at +50 ppm left a true 6 ms behind
           a green ~0 on screen. Lost now: the servo holds its last ppm
           (the crystal estimate), integrates and steps nothing, and the
           screen says so until a beacon lands. */
        if (s_locked) {
            s_locked = false;
            whm_ltsf("[modeA] lost %s's beacon - holding %+.0f ppm\n",
                     s_ma.master_name, (double)s_rs_ppm);
        }
        return false;
    }
    *due = s_e.base + ((int64_t)ph + (t - s_ma.epoch)) * s_hz / 1000000LL;
    return true;
}

/* measuring instants are ~5-26 ms apart: a TSF jump is unmistakable.
   0.73.3 (the review's F4): an AP reboot restarts TSF near 0, a roam
   swaps clocks. v4 froze its own timers (t < last_*), showed +312 s, or
   - with a small TSF base - HELD 267 s of silence and then dropped it.
   The show ends now, saying why; re-anchoring across a jump is future
   work (docs/AUDIT-2026-11-27.md). */
static bool eng_clock_jumped(int64_t t)
{
    bool j = s_e.last_t && (t < s_e.last_t - MA_JUMP_BACK_US ||
                            t > s_e.last_t + MA_JUMP_FWD_US);
    s_e.last_t = t;
    if (j) s_e.fault = "the show's clock jumped (AP reboot or roam?)";
    return j;
}

static void eng_downbeat(void)
{
    int64_t t;
    while ((t = whm_wifi_tsf_now()) > 0 && t < s_ma.epoch) {
        int64_t left = s_ma.epoch - t;
        if (left > MA_AHEAD_MAX_US) { /* 0.73.3 (F20): a bad epoch or a
                                         clock jump parked this task here,
                                         deaf to its own queue */
            s_e.fault = "the downbeat is too far ahead (clock jump?)";
            s_e.waited = true;
            return;
        }
        if (left > 25000) {           /* sleep the bulk (100 Hz tick)... */
            vTaskDelay(pdMS_TO_TICKS((uint32_t)((left - 15000) / 1000)));
        } else {                      /* ...spin the tail. v3 slept
                                         pdMS_TO_TICKS(1..2) = 0 ticks at
                                         100 Hz: a 750 ms busy-yield that
                                         starved core 0's lower tasks */
            esp_rom_delay_us(left > 500 ? 500 : (uint32_t)left);
        }
    }
    s_e.waited = true;
    t = whm_wifi_tsf_now();
    int64_t late = t > 0 ? t - s_ma.epoch : 0;
    s_e.servo_at = (late > 0 ? t : s_ma.epoch) + MA_SERVO_AT_US;
    if (late > MA_LATE_US) {          /* law 2: catch up PHYSICALLY */
        s_e.drop += late * s_hz / 1000000LL;
        s_e.chase = true;
        whm_ltsf("[modeA] missed the downbeat by %lldms - "
               "catching up\n", (long long)(late / 1000));
    }
}

static void eng_master_measure(int64_t t)
{
    if (t <= 0 || eng_clock_jumped(t) || t < s_e.servo_at) return;
    eng_ema((float)(((s_e.content - s_stage_n - s_e.base) * 1000000LL) /
                    s_hz - (t - s_ma.epoch)), t);
    if (s_e.ema_us > MA_FAULT_US || s_e.ema_us < -MA_FAULT_US) {
        s_e.fault = "the conductor's phase ran away (clock jump?)";
        return;                       /* and never (int32_t) a wild float */
    }
    if (t - s_e.last_bcn_tx >= 500000) {
        s_e.last_bcn_tx = t;
        whm_sync_mab_send(s_ma.epoch, t, (int32_t)s_e.ema_us);
    }
    if (!s_e.last_reann) {
        s_e.last_reann = t;           /* the opening x3 already went out */
    } else if (t - s_e.last_reann >= MA_REANNOUNCE_US) {
        s_e.last_reann = t;           /* late joiners and rebooted units
                                         hear the show and chase in; one
                                         shot - this task must not sleep
                                         mid-stream */
        whm_sync_play_send(s_ma.cont ? WHM_PLAY_F_NEXT : 0, s_ma.epoch,
                           s_ma.start_us, s_ma.name, s_ma.sha, 1);
    }
    eng_diag(t);
}

static void eng_follow_measure(int64_t t)
{
    if (t <= 0 || eng_clock_jumped(t) || t < s_e.servo_at || s_e.drop ||
        s_e.hold)
        return;
    int64_t due;
    if (!eng_ref_due(t, &due)) {
        eng_diag(t);
        return;
    }
    if (s_eng_mode == ENG_FOLLOW_B && !s_e.ref_set) {
        s_e.ref_off = s_e.content - due;   /* a stream has no absolute
                                               origin: Mode B's ONE
                                               sanctioned rebase, at
                                               engage, then closed loop */
        s_e.ref_set = true;
    }
    float e = (float)(((s_e.content - s_stage_n - due - s_e.ref_off) *
                       1000000LL) / s_hz);
    if (e > MA_FAULT_US || e < -MA_FAULT_US) {
        s_e.fault = "lost the show's clock (error beyond 2 s)";
        return;                       /* a step is for ms, never minutes */
    }
    if (!s_locked) {
        s_locked = true;
        if (s_eng_mode == ENG_FOLLOW_A) {
            whm_ltsf("[modeA] locked to %s's beacon (err %+.2fms)\n",
                   s_ma.master_name, (double)(e / 1000.0f));
        }
    }
    eng_ema(e, t);
    s_err_us = (int32_t)s_e.ema_us;
    eng_diag(t);
    if (t - s_e.last_tick < 100000) return;     /* servo: 10 Hz */
    s_e.last_tick = t;
    float em = s_e.ema_us;
    if (em > MA_STEP_US || em < -MA_STEP_US) {
        if (++s_e.over_n >= MA_STEP_TICKS) {    /* law 2: a REAL step */
            float ae = em > 0.0f ? em : -em;
            int64_t n = (int64_t)(ae * (float)s_hz / 1e6f);
            if (em > 0.0f) s_e.hold = n;         /* ahead: wait */
            else s_e.drop = n;                   /* behind: skip */
            s_e.over_n = 0;
            s_e.ema_ok = false;
            s_e.steps++;
            s_steps_pub = s_e.steps;
            whm_ltsf("[modeA] step: %s %.1fms (sustained %+.1fms)\n",
                   em > 0.0f ? "hold" : "drop", (double)(ae / 1000.0f),
                   (double)(em / 1000.0f));
            return;
        }
    } else {
        s_e.over_n = 0;
    }
    const float kp = s_eng_mode == ENG_FOLLOW_L ? LA_KP : MA_KP;
    const float ki = s_eng_mode == ENG_FOLLOW_L ? LA_KI : MA_KI;
    float raw = -kp * em + s_e.integ;
    bool pinned = (raw > MA_PPM_LIM && em < 0.0f) ||
                  (raw < -MA_PPM_LIM && em > 0.0f);
    if (!pinned) {                    /* anti-windup: never integrate
                                         while the output is pinned */
        s_e.integ -= ki * em * 0.1f;
        if (s_e.integ > MA_PPM_LIM) s_e.integ = MA_PPM_LIM;
        if (s_e.integ < -MA_PPM_LIM) s_e.integ = -MA_PPM_LIM;
    }
    float u = -kp * em + s_e.integ;
    if (u > MA_PPM_LIM) u = MA_PPM_LIM;
    if (u < -MA_PPM_LIM) u = -MA_PPM_LIM;
    s_rs_ppm = u;
}

static void eng_write(const int16_t *out, int frames)
{
    if (s_eng_mode == ENG_OFF || s_hz <= 0) {    /* solo: pristine */
        whm_audio_spk_write(out, (size_t)frames * 2 * sizeof(int16_t));
        return;
    }
    if (s_e.fault) return;            /* the owner task ends the show */
    if (s_eng_mode == ENG_FOLLOW_L) la_dry_check();   /* (rc6) */
    if (!s_e.armed) {                 /* hz is only known now */
        s_e.armed = true;
        s_e.base = s_ma.start_us * s_hz / 1000000LL;
        s_e.drop = s_e.base;          /* resume: pre-roll to the spot,
                                         inside the lead time */
    }
    for (;;) {
        if (s_e.drop > 0) {           /* law 2: discard SOURCE */
            int d = s_e.drop > frames ? frames : (int)s_e.drop;
            s_e.drop -= d;
            s_e.content += d;
            out += 2 * d;
            frames -= d;
            if (s_e.drop == 0 && s_e.chase && s_e.waited) {
                int64_t t = whm_wifi_tsf_now();
                int64_t gap = s_e.base +
                    (t - s_ma.epoch) * s_hz / 1000000LL - s_e.content;
                if (gap > (int64_t)s_hz * 8 / 1000) s_e.drop = gap;
                else s_e.chase = false;   /* within 8 ms: servo's job */
            }
            if (frames <= 0) return;
            continue;
        }
        if (s_e.waited) break;
        eng_downbeat();
        if (s_e.fault) return;
    }
    if (s_e.hold > 0) {               /* law 2: insert silence (through
                                         the stager: whole descriptors,
                                         and never a const buffer - soft
                                         volume scales IN PLACE) */
        eng_emit(NULL, (int)s_e.hold);
        s_e.hold = 0;
        s_e.last_meas = 0;            /* a hold is not a measuring span */
    }
    if (s_eng_mode == ENG_MASTER) {   /* conductor: pristine passthrough */
        int fl = eng_emit(out, frames);
        s_e.content += frames;
        if (fl) eng_master_measure(whm_wifi_tsf_now());  /* write-RETURN */
        return;
    }
    if (!s_rs_out) {
        s_rs_out = heap_caps_malloc(
            (MINIMP3_MAX_SAMPLES_PER_FRAME + 16) * 2 * sizeof(int16_t),
            MALLOC_CAP_SPIRAM);
        if (!s_rs_out) {
            int fl = eng_emit(out, frames);
            s_e.content += frames;
            if (fl && s_eng_mode == ENG_FOLLOW_L) la_measure();   /* (rc6) */
            else if (fl) eng_follow_measure(whm_wifi_tsf_now());
            return;
        }
    }
    /* continuous resampler: step = 1 + ppm, linear interpolation, the
       position carried across calls. Q32.32 FIXED POINT (found by the
       host harness): v3 kept p in a float that climbs to ~1152 per
       frame, where float spacing is 2^-13 - 122 ppm of a sample - so
       'p += step' rounded the commanded ppm away over most of each
       frame (the servo still closed, but its ppm readout lied and the
       ratio wobbled at the frame rate). And (int)p truncates toward
       zero: for p in (-1,0) ii was never -1, so the carried-sample path
       was dead and the first output of every call EXTRAPOLATED from
       out[0..1] instead of interpolating across the seam. >> is an
       arithmetic floor: ii = -1 now really reaches the carried sample. */
    int64_t stepq = (1LL << 32) + (int64_t)(s_rs_ppm * 4294.967296f);
    int64_t pq = s_rs_posq;
    int64_t endq = (int64_t)(frames - 1) << 32;
    int oi = 0;
    while (pq < endq && oi < MINIMP3_MAX_SAMPLES_PER_FRAME + 12) {
        int ii = (int)(pq >> 32);                  /* floor: -1 .. frames-2 */
        float f = (float)(uint32_t)pq * 2.3283064e-10f;     /* frac / 2^32 */
        int16_t L0 = ii < 0 ? s_rs_prevL : out[2 * ii];
        int16_t R0 = ii < 0 ? s_rs_prevR : out[2 * ii + 1];
        int16_t L1 = out[2 * (ii + 1)];
        int16_t R1 = out[2 * (ii + 1) + 1];
        s_rs_out[2 * oi] = (int16_t)(L0 + f * (float)(L1 - L0));
        s_rs_out[2 * oi + 1] = (int16_t)(R0 + f * (float)(R1 - R0));
        oi++;
        pq += stepq;
    }
    s_rs_posq = pq - ((int64_t)frames << 32);
    if (frames > 0) {
        s_rs_prevL = out[2 * (frames - 1)];
        s_rs_prevR = out[2 * (frames - 1) + 1];
    }
    int fl = oi > 0 ? eng_emit(s_rs_out, oi) : 0;
    s_e.content += frames;            /* law 1: SOURCE consumed - the
                                         thing the servo actually moves */
    if (fl && s_eng_mode == ENG_FOLLOW_L) la_measure();   /* (rc6) the DAC's
                                                          own instant */
    else if (fl) eng_follow_measure(whm_wifi_tsf_now());  /* write-RETURN */
}

static int16_t *s_pcm;                 /* MINIMP3_MAX_SAMPLES_PER_FRAME bytes, PSRAM */
static int16_t *s_pcm2;   /* frame*2 int16, PSRAM */

/* ------------------------------------------------------------- ID3 scan */

static uint32_t syncsafe(const uint8_t *b)
{
    return ((uint32_t)(b[0] & 0x7f) << 21) | ((uint32_t)(b[1] & 0x7f) << 14) |
           ((uint32_t)(b[2] & 0x7f) << 7) | (b[3] & 0x7f);
}

static void copy_text(char *dst, size_t dstlen, const uint8_t *src,
                      size_t n, uint8_t enc)
{
    size_t o = 0;
    if (enc == 1 || enc == 2) {          /* UTF-16 (w/wo BOM) -> ASCII */
        size_t i = 0;
        int lo_first = 1;
        if (n >= 2 && src[0] == 0xff && src[1] == 0xfe) { i = 2; lo_first = 1; }
        else if (n >= 2 && src[0] == 0xfe && src[1] == 0xff) { i = 2; lo_first = 0; }
        else if (enc == 2) lo_first = 0;
        for (; i + 1 < n && o + 1 < dstlen; i += 2) {
            uint16_t u = lo_first ? (src[i] | (src[i + 1] << 8))
                                  : ((src[i] << 8) | src[i + 1]);
            if (u == 0) break;
            dst[o++] = (u >= 0x20 && u < 0x7f) ? (char)u : '?';
        }
    } else {                             /* ISO-8859-1 / UTF-8: keep ASCII */
        for (size_t i = 0; i < n && o + 1 < dstlen; i++) {
            uint8_t c = src[i];
            if (c == 0) break;
            dst[o++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
    }
    dst[o] = 0;
}

/* noinline (0.74.2-rc3): at -O2 this was inlined into scan_dir, and its
   tag buffers (428 B) rode along on scan_dir's every path - opendir's too:
   the console tasks' 4 KB stacks lost their margin (the stack gate) */
static __attribute__((noinline)) void parse_id3(FILE *f, track_t *t)
{
    uint8_t h[10];
    t->audio_off = 0;
    if (fread(h, 1, 10, f) != 10 || memcmp(h, "ID3", 3) != 0) return;
    uint8_t ver = h[3];
    uint32_t tag_sz = syncsafe(h + 6);
    uint32_t end = 10 + tag_sz;
    t->audio_off = end;

    uint32_t pos = 10;
    while (pos + 10 < end) {
        uint8_t fh[10];
        if (fseek(f, pos, SEEK_SET) != 0 || fread(fh, 1, 10, f) != 10) break;
        if (fh[0] == 0) break;
        uint32_t fsz = (ver == 4) ? syncsafe(fh + 4)
                                  : ((uint32_t)fh[4] << 24) | (fh[5] << 16) |
                                        (fh[6] << 8) | fh[7];
        if (fsz == 0 || pos + 10 + fsz > end) break;

        if (memcmp(fh, "TIT2", 4) == 0 || memcmp(fh, "TPE1", 4) == 0) {
            uint8_t buf[128];
            size_t n = fsz < sizeof(buf) ? fsz : sizeof(buf);
            if (fread(buf, 1, n, f) == n && n > 1) {
                char *dst = (fh[1] == 'I') ? t->title : t->artist;
                copy_text(dst, 48, buf + 1, n - 1, buf[0]);
            }
        } else if (memcmp(fh, "APIC", 4) == 0) {
            uint8_t buf[300];
            size_t n = fsz < sizeof(buf) ? fsz : sizeof(buf);
            if (fread(buf, 1, n, f) == n && n > 3) {
                uint8_t enc = buf[0];
                size_t i = 1;
                char mime[32] = "";
                size_t mi = 0;
                while (i < n && buf[i] && mi + 1 < sizeof(mime)) {
                    mime[mi++] = (char)buf[i++];
                }
                mime[mi] = 0;
                i++;                       /* mime NUL */
                i++;                       /* picture type */
                if (enc == 1 || enc == 2) {
                    while (i + 1 < n && !(buf[i] == 0 && buf[i + 1] == 0)) i += 2;
                    i += 2;
                } else {
                    while (i < n && buf[i]) i++;
                    i++;
                }
                if (i < fsz) {
                    t->apic_off = pos + 10 + (uint32_t)i;
                    t->apic_len = fsz - (uint32_t)i;
                    t->apic_jpeg = (strcasestr(mime, "jpeg") != NULL) ||
                                   (strcasestr(mime, "jpg") != NULL);
                }
            }
        }
        pos += 10 + fsz;
    }
}

static int scan_dir(const char *dir, bool at_root, int *ignored)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && s_count < MAX_TRACKS) {
        size_t l = strlen(e->d_name);
        if (l < 5 || strcasecmp(e->d_name + l - 4, ".mp3") != 0) {
            if (e->d_type != DT_DIR && ignored) (*ignored)++;
            continue;
        }
        if (l >= sizeof(s_tracks[0].fname)) {
            ESP_LOGW(TAG, "skipping (name too long): %s", e->d_name);
            continue;
        }
        track_t *t = &s_tracks[s_count];
        memset(t, 0, sizeof(*t));
        strlcpy(t->fname, e->d_name, sizeof(t->fname));
        t->at_root = at_root;

        char path[160];
        snprintf(path, sizeof(path), "%s/%s", dir, t->fname);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        struct stat st;
        if (stat(path, &st) == 0) t->fsize = (uint32_t)st.st_size;
        parse_id3(f, t);
        fclose(f);
        if (!t->title[0]) {
            strlcpy(t->title, t->fname, sizeof(t->title));
            char *dot = strrchr(t->title, '.');
            if (dot) *dot = 0;
        }
        s_count++;
        found++;
    }
    closedir(d);
    return found;
}

static int track_cmp(const void *a, const void *b)
{
    return strcasecmp(((const track_t *)a)->fname,
                      ((const track_t *)b)->fname);
}

esp_err_t whm_mp3_scan(void)
{
    if (!whm_storage_mounted() && whm_storage_mount() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_tracks) {
        s_tracks = heap_caps_calloc(MAX_TRACKS, sizeof(track_t),
                                    MALLOC_CAP_SPIRAM);
        if (!s_tracks) return ESP_ERR_NO_MEM;
    }
    s_count = 0;
    int ignored = 0;
    int in_media = scan_dir(MEDIA_DIR, false, &ignored);
    if (in_media < 0) {
        ESP_LOGW(TAG, "no %s directory yet", MEDIA_DIR);
    }
    if (s_count == 0) {
        /* fall back to the card root - files often land there */
        int at_root = scan_dir(WHM_SD_MOUNT, true, &ignored);
        if (at_root > 0) {
            ESP_LOGW(TAG, "found %d .mp3 at the card ROOT - indexed; "
                          "a /media folder keeps things tidy", at_root);
        }
    }
    ESP_LOGI(TAG, "media scan: %d track(s)%s%s", s_count,
             in_media > 0 ? " in " MEDIA_DIR : "",
             ignored ? "" : "");
    if (ignored) {
        ESP_LOGI(TAG, "(%d non-mp3 file(s) ignored during scan)", ignored);
    }
    /* SORTED: readdir order is filesystem whim - alphabetical fname
       makes 'mp3 list' numbering identical across matching cards */
    qsort(s_tracks, (size_t)s_count, sizeof(track_t), track_cmp);
    return ESP_OK;
}

/* ------------------------------------------------------------ album art */

typedef struct { const uint8_t *p; uint32_t len, pos; } jsrc_t;

static UINT jpg_in(JDEC *jd, BYTE *buf, UINT n)
{
    jsrc_t *s = (jsrc_t *)jd->device;
    if (n > s->len - s->pos) n = s->len - s->pos;
    if (buf) memcpy(buf, s->p + s->pos, n);
    s->pos += n;
    return n;
}

typedef struct { uint8_t *canvas; uint16_t w, h; } jdst_t;
static jdst_t s_jdst;

static UINT jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
    const uint8_t *src = (const uint8_t *)bitmap;
    uint16_t rw = r->right - r->left + 1;
    for (uint16_t y = r->top; y <= r->bottom; y++) {
        memcpy(s_jdst.canvas + ((uint32_t)y * s_jdst.w + r->left) * 3,
               src, (size_t)rw * 3);
        src += (size_t)rw * 3;
    }
    return 1;
}

static void art_placeholder(void)
{
    for (int y = 0; y < ART_W; y++) {
        uint8_t b = (uint8_t)(18 + y);
        for (int x = 0; x < ART_W; x++) {
            uint8_t *px = s_art + (y * ART_W + x) * 3;
            px[0] = 8; px[1] = 10; px[2] = b;
        }
    }
    /* eighth note */
    for (int dy = -5; dy <= 5; dy++) {
        for (int dx = -5; dx <= 5; dx++) {
            if (dx * dx + dy * dy <= 25) {
                int x = 24 + dx, y = 44 + dy;
                uint8_t *px = s_art + (y * ART_W + x) * 3;
                px[0] = 235; px[1] = 235; px[2] = 245;
            }
        }
    }
    for (int y = 16; y <= 44; y++) {
        uint8_t *px = s_art + (y * ART_W + 29) * 3;
        px[0] = 235; px[1] = 235; px[2] = 245;
        px[3] = 235; px[4] = 235; px[5] = 245;
    }
    for (int i = 0; i < 9; i++) {
        int x = 31 + i, y = 17 + i / 2;
        uint8_t *px = s_art + (y * ART_W + x) * 3;
        px[0] = 235; px[1] = 235; px[2] = 245;
    }
    s_art_valid = true;
}

static void art_load(const track_t *t, const char *path)
{
    if (!s_art) {
        s_art = heap_caps_malloc(ART_W * ART_W * 3, MALLOC_CAP_SPIRAM);
        if (!s_art) return;
    }
    s_art_valid = false;
    if (!t->apic_off || !t->apic_jpeg || t->apic_len > ART_MAX) {
        if (t->apic_off && !t->apic_jpeg) {
            ESP_LOGW(TAG, "APIC is not JPEG (PNG art unsupported v1) - "
                          "placeholder used");
        }
        art_placeholder();
        return;
    }
    uint8_t *raw = heap_caps_malloc(t->apic_len, MALLOC_CAP_SPIRAM);
    if (!raw) { art_placeholder(); return; }
    FILE *f = fopen(path, "rb");
    bool ok = f && fseek(f, t->apic_off, SEEK_SET) == 0 &&
              fread(raw, 1, t->apic_len, f) == t->apic_len;
    if (f) fclose(f);
    if (!ok) { free(raw); art_placeholder(); return; }

    EXT_RAM_BSS_ATTR static uint8_t work[3800];   /* PSRAM (0.74.2) */
    JDEC jd;
    jsrc_t src = { .p = raw, .len = t->apic_len, .pos = 0 };
    JRESULT jr = jd_prepare(&jd, jpg_in, work, sizeof(work), &src);
    if (jr != JDR_OK) {
        ESP_LOGW(TAG, "jpeg prepare failed (%d) - placeholder", (int)jr);
        free(raw);
        art_placeholder();
        return;
    }
    /* Prefer a decode >=128px so the box filter averages a real
       neighborhood (2x2+ per output pixel); fall back to >=64. */
    uint8_t scale = 0;
    for (uint8_t s = 3;; s--) {
        if ((jd.width >> s) >= 2 * ART_W && (jd.height >> s) >= 2 * ART_W) {
            scale = s;
            break;
        }
        if (s == 0) break;
    }
    if ((jd.width >> scale) < 2 * ART_W) {
        for (uint8_t s = 3;; s--) {
            if ((jd.width >> s) >= ART_W && (jd.height >> s) >= ART_W) {
                scale = s;
                break;
            }
            if (s == 0) break;
        }
    }
    uint16_t w2 = jd.width >> scale, h2 = jd.height >> scale;
    uint8_t *canvas = heap_caps_malloc((size_t)w2 * h2 * 3, MALLOC_CAP_SPIRAM);
    if (!canvas) { free(raw); art_placeholder(); return; }
    s_jdst.canvas = canvas; s_jdst.w = w2; s_jdst.h = h2;
    jr = jd_decomp(&jd, jpg_out, scale);
    if (jr == JDR_OK) {
        /* Panel emits LINEAR light; JPEG pixels are sRGB. Without this
           LUT, sRGB mid-gray (21.5%% intended luminance) emits ~50%% -
           the classic washed-out pastel look on LED matrices. Gamma 2.2,
           plus a mild saturation lift for the tiny-LED white point, and
           box-average downsampling instead of nearest (which threw away
           3 of every 4 source pixels). */
        static uint8_t lut[256];
        static bool lut_ok = false;
        if (!lut_ok) {
            for (int i = 0; i < 256; i++) {
                lut[i] = (uint8_t)(powf((float)i / 255.0f, 2.2f) * 255.0f
                                   + 0.5f);
            }
            lut_ok = true;
        }
        for (int y = 0; y < ART_W; y++) {
            uint32_t sy0 = (uint32_t)y * h2 / ART_W;
            uint32_t sy1 = (uint32_t)(y + 1) * h2 / ART_W;
            if (sy1 <= sy0) sy1 = sy0 + 1;
            for (int x = 0; x < ART_W; x++) {
                uint32_t sx0 = (uint32_t)x * w2 / ART_W;
                uint32_t sx1 = (uint32_t)(x + 1) * w2 / ART_W;
                if (sx1 <= sx0) sx1 = sx0 + 1;
                uint32_t ar = 0, ag = 0, ab = 0, n = 0;
                for (uint32_t yy = sy0; yy < sy1; yy++) {
                    const uint8_t *row = canvas + (yy * w2 + sx0) * 3;
                    for (uint32_t xx = sx0; xx < sx1; xx++) {
                        ar += row[0]; ag += row[1]; ab += row[2];
                        row += 3;
                        n++;
                    }
                }
                int r = (int)(ar / n), g = (int)(ag / n), b = (int)(ab / n);
                /* +15%% saturation in sRGB, then gamma to linear */
                int l = (77 * r + 150 * g + 29 * b) >> 8;
                r = l + (((r - l) * 147) >> 7);
                g = l + (((g - l) * 147) >> 7);
                b = l + (((b - l) * 147) >> 7);
                if (r < 0) r = 0;
                if (r > 255) r = 255;
                if (g < 0) g = 0;
                if (g > 255) g = 255;
                if (b < 0) b = 0;
                if (b > 255) b = 255;
                uint8_t *px = s_art + (y * ART_W + x) * 3;
                px[0] = lut[r]; px[1] = lut[g]; px[2] = lut[b];
            }
        }
        s_art_valid = true;
        ESP_LOGI(TAG, "album art: %ux%u jpeg -> %ux%u -> 64x64 "
                      "(box+gamma)", jd.width, jd.height, w2, h2);
    } else {
        ESP_LOGW(TAG, "jpeg decode failed (%d) - placeholder", (int)jr);
        art_placeholder();
    }
    free(canvas);
    free(raw);
}

/* -------------------------------------------------------------- playback */

static void track_close(void)
{
    bf_preempt();                     /* a DJ stream gives the speaker back
                                         first - never two owners */
    la_preempt();                     /* (rc4) and the cast's sound */
    if (s_f) { fclose(s_f); s_f = NULL; }
    whm_audio_spk_close();
}

static bool refill(void)
{
    if (s_in_eof || s_in_len >= INBUF_SZ) return s_in_len > 0;
    size_t n = fread(s_in + s_in_len, 1, INBUF_SZ - s_in_len, s_f);
    if (n == 0) s_in_eof = true;
    s_in_len += (int)n;
    return s_in_len > 0;
}

static bool track_open(int idx)
{
    track_close();
    if (idx < 0 || idx >= s_count) return false;
    track_t *t = &s_tracks[idx];
    char path[160];
    snprintf(path, sizeof(path), "%s/%s",
             t->at_root ? WHM_SD_MOUNT : MEDIA_DIR, t->fname);

    art_load(t, path);

    s_f = fopen(path, "rb");
    if (!s_f) return false;
    fseek(s_f, t->audio_off, SEEK_SET);
    mp3dec_init(&s_dec);
    s_in_len = 0; s_in_eof = false;
    s_pos_bytes = 0;
    s_audio_bytes = t->fsize > t->audio_off ? t->fsize - t->audio_off : 1;
    s_kbps_sum = 0; s_kbps_n = 0;

    /* prime: find the first real frame to learn the sample format */
    for (int guard = 0; guard < 64; guard++) {
        if (!refill()) return false;
        mp3dec_frame_info_t fi;
        int samples = mp3dec_decode_frame(&s_dec, s_in, s_in_len, s_pcm, &fi);
        if (fi.frame_bytes <= 0) {
            if (s_in_eof) return false;
            continue;
        }
        memmove(s_in, s_in + fi.frame_bytes, s_in_len - fi.frame_bytes);
        s_in_len -= fi.frame_bytes;
        s_pos_bytes += fi.frame_bytes;
        if (samples > 0) {
            s_hz = fi.hz; s_ch = fi.channels;
            s_kbps_sum += fi.bitrate_kbps; s_kbps_n++;
            if (whm_audio_spk_open((uint32_t)s_hz, 2, s_vol) != ESP_OK) {
                ESP_LOGE(TAG, "speaker busy/unavailable");
                return false;
            }
            const int16_t *out = s_pcm;
            int frames = samples;
            if (s_ch == 1) {
                for (int i = 0; i < samples; i++) {
                    s_pcm2[2 * i] = s_pcm2[2 * i + 1] = s_pcm[i];
                }
                out = s_pcm2;
            }
            dj_tee(out, frames);
            eng_write(out, frames);
            s_cur = idx;
            ESP_LOGI(TAG, "playing [%d] %s - %s (%dHz %dch)", idx,
                     t->title, t->artist[0] ? t->artist : "?", s_hz, s_ch);
            ESP_LOGD(TAG, "mp3 task stack headroom: %u bytes",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
            return true;
        }
    }
    return false;
}

/* returns false at end of track */
static bool pump(void)
{
    if (!refill() && s_in_len == 0) return false;
    mp3dec_frame_info_t fi;
    if (s_eng_mode != ENG_OFF && s_e.armed && s_e.drop > MA_FAST_SKIP) {
        /* law 2 at speed: header-only frame skip (minimp3 pcm=NULL) for
           resume pre-roll and late chase. The last ~3 frames before the
           target decode normally (discarded by eng_write) so the bit
           reservoir is warm again when audio resumes. */
        int sk = mp3dec_decode_frame(&s_dec, s_in, s_in_len, NULL, &fi);
        if (fi.frame_bytes <= 0) return !s_in_eof;
        memmove(s_in, s_in + fi.frame_bytes, s_in_len - fi.frame_bytes);
        s_in_len -= fi.frame_bytes;
        s_pos_bytes += fi.frame_bytes;
        if (sk > 0) {
            s_e.content += sk;
            s_e.drop -= sk;
        }
        return true;
    }
    memset(&fi, 0, sizeof(fi));           /* hz != 0 below <=> THIS call
                                             found a frame header */
    int samples = mp3dec_decode_frame(&s_dec, s_in, s_in_len, s_pcm, &fi);
    if (fi.frame_bytes <= 0) return !s_in_eof;
    memmove(s_in, s_in + fi.frame_bytes, s_in_len - fi.frame_bytes);
    s_in_len -= fi.frame_bytes;
    s_pos_bytes += fi.frame_bytes;
    if (samples > 0) {
        s_kbps_sum += fi.bitrate_kbps; s_kbps_n++;
        const int16_t *out = s_pcm;
        if (fi.channels == 1) {
            for (int i = 0; i < samples; i++) {
                s_pcm2[2 * i] = s_pcm2[2 * i + 1] = s_pcm[i];
            }
            out = s_pcm2;
        }
        dj_tee(out, samples);
        /* (rc15) two channels: this panel's mix of them, in both slots (the
           tee above carries the two as decoded; a one-channel track is in
           both slots already) */
        if (fi.channels != 1) spread_out(s_pcm, samples);
        eng_write(out, samples);
    } else if (fi.hz > 0 && s_eng_mode != ENG_OFF && s_e.armed) {
        /* LAW 1 AT THE SEAM (0.73.3 - found by the adversarial review,
           reproduced on real LAME files): a REAL frame that decoded to
           nothing - its bit reservoir was skipped header-only by the
           chase/pre-roll above, or its data was corrupt - still spent
           its samples of the stream's timeline. v4 consumed it
           uncounted: content fell a frame behind per such frame, and a
           late joiner played 26-78 ms AHEAD of what its own counter and
           screen said. It counts now: a frame of silence through the
           engine (a pending drop eats it as source). Junk and ID3 bytes
           find no header, leave hz at 0, and stay uncounted. */
        int spf = fi.layer == 1 ? 384
                : (fi.layer == 3 && fi.hz < 32000) ? 576 : 1152;
        memset(s_pcm, 0, (size_t)spf * 2 * sizeof(int16_t));
        eng_write(s_pcm, spf);
    }
    return true;
}

/* ================= SESSION (player task only) ====================== */
static void ma_publish(void)
{
    portENTER_CRITICAL(&s_ma_mux);
    s_ma_pub = s_ma;
    portEXIT_CRITICAL(&s_ma_mux);
}

static void sess_end(const char *why)
{
    bool was = s_ma.active;
    s_ma.active = false;
    ma_publish();
    if (s_eng_mode != ENG_FOLLOW_B && s_eng_mode != ENG_FOLLOW_L)
        s_eng_mode = ENG_OFF;
    s_awaiting = false;
    track_close();
    s_state = WHM_MP3_STOPPED;
    if (was && why) {
        whm_ltsf("[modeA] show over: %s\n", why);
    }
}

/* a SOLO verb on a unit in a show: walk out - and stay out (the
   conductor's 5 s re-announce must not drag it back in) */
static void sess_leave_solo(void)
{
    if (!s_ma.active) {
        if (s_eng_mode != ENG_FOLLOW_B && s_eng_mode != ENG_FOLLOW_L)
        s_eng_mode = ENG_OFF;
        return;
    }
    portENTER_CRITICAL(&s_ma_mux);
    s_ma_left.valid = true;
    strlcpy(s_ma_left.conductor, s_ma.master_name,
            sizeof(s_ma_left.conductor));
    s_ma_left.epoch = s_ma.epoch;
    portEXIT_CRITICAL(&s_ma_mux);
    s_ma.active = false;
    ma_publish();
    s_eng_mode = ENG_OFF;
    s_awaiting = false;
    whm_ltsf("[modeA] left the show - this unit plays solo\n");
}

static void sess_begin(const ma_sess_t *ns, int idx)
{
    track_close();
    s_state = WHM_MP3_STOPPED;
    s_awaiting = false;
    s_ma = *ns;
    s_ma.active = true;
    ma_publish();
    portENTER_CRITICAL(&s_ma_mux);
    memset(&s_bcn, 0, sizeof(s_bcn));      /* the old show's beacons */
    portEXIT_CRITICAL(&s_ma_mux);
    eng_reset(ns->master ? ENG_MASTER : ENG_FOLLOW_A);
    int64_t tn = whm_wifi_tsf_now();
    if (ns->master) {
        whm_ltsf("[modeA] conducting '%s', downbeat in %dms\n",
               ns->name, (int)((ns->epoch - tn) / 1000));
    } else {
        whm_ltsf("[modeA] following %s: '%s', downbeat in %dms\n",
               ns->master_name, ns->name, (int)((ns->epoch - tn) / 1000));
    }
    if (track_open(idx)) s_state = WHM_MP3_PLAYING;
    else sess_end("could not open the track");
}

/* track index -> wire name + sha. NEVER hashes (0.73.3): only the cached
   sidecar is read - a first-time SHA-256 is 5-10 s, and every caller is
   either the player task (must not stall) or a 4-4.6 KB console stack
   (see whm_mp3_fleet). No sha cached: followers play by name. */
static bool ma_resolve(int idx, char name[64], char sha[65],
                       char *msg, size_t mn)
{
    if (idx < 0 || idx >= s_count) {
        if (msg) snprintf(msg, mn, "fleet: no track %d ('mp3 list')", idx);
        return false;
    }
    if (strlen(s_tracks[idx].fname) >= 64) {
        if (msg) snprintf(msg, mn, "fleet: '%.40s...' - name too long for "
                          "a fleet show (63 max), rename it",
                          s_tracks[idx].fname);
        return false;
    }
    strlcpy(name, s_tracks[idx].fname, 64);
    sha[0] = 0;
    if (whm_http_media_sha_cached(name, sha) != ESP_OK)
        sha[0] = 0;                   /* followers play by name */
    return true;
}

/* the conductor at end of track: lead the whole fleet into the next */
static void ma_conduct_local(int idx)
{
    char name[64], sha[65], msg[96];
    if (!ma_resolve(idx, name, sha, msg, sizeof(msg))) {
        sess_end(msg);
        return;
    }
    ma_sess_t ns = { .active = true, .master = true, .start_us = 0,
                     .cont = true };  /* same show, next track: F_NEXT */
    ns.epoch = whm_wifi_tsf_now() + MA_LEAD_US;
    strlcpy(ns.master_name, whm_sync_node_name(), sizeof(ns.master_name));
    strlcpy(ns.name, name, sizeof(ns.name));
    strlcpy(ns.sha, sha, sizeof(ns.sha));
    whm_sync_play_send(WHM_PLAY_F_NEXT, ns.epoch, 0, name, sha, 3);  /* at EOF: the
                                                           120 ms of x3
                                                           costs nothing */
    sess_begin(&ns, idx);
}

static void track_ended(void)
{
    int nxt = s_count ? (s_cur + 1) % s_count : 0;
    if (s_ma.active && !s_ma.master) {     /* the conductor picks next;
                                              v3 auto-advanced every unit
                                              on its own crystal */
        track_close();
        s_state = WHM_MP3_STOPPED;
        s_awaiting = true;
        s_await_until = esp_timer_get_time() + MA_AWAIT_US;
        return;
    }
    if (s_ma.active && s_ma.master) {
        ma_conduct_local(nxt);
        return;
    }
    if (s_count == 0 || !track_open(nxt)) {
        track_close();
        s_state = WHM_MP3_STOPPED;
    }
}

/* the engine flags a broken show (clock jump, runaway phase, a downbeat
   no lead produces); the player ends it - and a conductor tells the
   fleet, in the NEW clock (a STOP stamped in the old one would fail
   the receivers' freshness check) */
static void ma_fault_check(void)
{
    if (!s_e.fault || s_eng_mode == ENG_FOLLOW_B || s_eng_mode == ENG_FOLLOW_L)
        return;                           /* (rc4) L's pump re-arms itself */
    const char *why = s_e.fault;
    s_e.fault = NULL;
    if (s_ma.active && s_ma.master) {
        int64_t t = whm_wifi_tsf_now();
        if (t > 0) whm_sync_play_send(WHM_PLAY_F_STOP, t, 0, s_ma.name,
                                      NULL, 3);
    }
    sess_end(why);
}

static void player_task(void *arg)
{
    (void)arg;
    cmd_t c;
    for (;;) {
        ma_fault_check();
        if (s_state == WHM_MP3_STOPPED) {
            TickType_t to = s_awaiting ? pdMS_TO_TICKS(200) : portMAX_DELAY;
            if (xQueueReceive(s_q, &c, to) != pdTRUE) {
                if (s_awaiting && esp_timer_get_time() > s_await_until)
                    sess_end("the conductor went quiet");
                continue;
            }
        } else if (xQueueReceive(s_q, &c, 0) != pdTRUE) {
            if (s_state == WHM_MP3_PAUSED) {
                vTaskDelay(pdMS_TO_TICKS(40));
                continue;
            }
            if (!pump()) track_ended();
            continue;
        }
        switch (c.op) {
        case OP_SESSION: {
            ma_sess_t ns;
            bool have;
            portENTER_CRITICAL(&s_ma_mux);
            have = s_ma_pend_valid;
            ns = s_ma_pend;
            s_ma_pend_valid = false;
            portEXIT_CRITICAL(&s_ma_mux);
            if (!have) break;
            if (s_count == 0) whm_mp3_scan();
            int idx = track_by_fname(ns.name);
            if (idx < 0) {
                whm_ltsf("[modeA] '%s' is not on this card - run: "
                       "sync media %s\n", ns.name, ns.master_name);
                sess_end("the track is missing here");
                break;
            }
            if (!ns.master && ns.sha[0]) {      /* verify WITHOUT hashing:
                                                   v3 hashed in the rx task
                                                   and missed downbeats */
                char lsha[65];
                if (whm_http_media_sha_cached(ns.name, lsha) == ESP_OK &&
                    strcasecmp(lsha, ns.sha) != 0) {
                    whm_ltsf("[modeA] '%s' differs from %s's copy - "
                           "run: sync media %s\n", ns.name,
                           ns.master_name, ns.master_name);
                    sess_end("the track differs here");
                    break;
                }
            }
            sess_begin(&ns, idx);
            break;
        }
        case OP_SESSION_END:           /* arg bit0: pause; bit1: local
                                          'mp3 fleet stop|pause' (stop
                                          this unit's audio even if it
                                          was playing solo) */
            if (s_ma.active) {
                sess_end((c.arg & 1) ? "paused by the fleet"
                                     : "stopped by the fleet");
            } else if (c.arg & 2) {
                track_close();
                s_state = WHM_MP3_STOPPED;
            }
            break;
        case OP_PLAY: {
            sess_leave_solo();
            int idx = c.arg >= 0 ? c.arg : (s_cur >= 0 ? s_cur : 0);
            if (track_open(idx)) s_state = WHM_MP3_PLAYING;
            else { track_close(); s_state = WHM_MP3_STOPPED; }
            break;
        }
        case OP_STOP:
            sess_leave_solo();
            track_close();
            s_state = WHM_MP3_STOPPED;
            break;
        case OP_PAUSE:
            if (s_state == WHM_MP3_PLAYING) {
                sess_leave_solo();
                s_state = WHM_MP3_PAUSED;
            }
            break;
        case OP_RESUME:
            if (s_state == WHM_MP3_PAUSED) s_state = WHM_MP3_PLAYING;
            break;
        case OP_NEXT:
        case OP_PREV: {
            if (!s_count) break;
            sess_leave_solo();
            int idx = (s_cur + (c.op == OP_NEXT ? 1 : s_count - 1)) % s_count;
            if (track_open(idx)) s_state = WHM_MP3_PLAYING;
            else s_state = WHM_MP3_STOPPED;
            break;
        }
        case OP_VOL:
            s_vol = (uint8_t)c.arg;
            whm_settings_set_u32("mp3_vol", s_vol);
            whm_audio_spk_setvol(s_vol);
            break;
        }
    }
}

/* ---------------------------------------------------------------- public */

static void post(op_t op, int arg)
{
    cmd_t c = { .op = op, .arg = arg };
    if (s_q) xQueueSend(s_q, &c, pdMS_TO_TICKS(100));
}

static int track_by_fname(const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (strcasecmp(s_tracks[i].fname, name) == 0) return i;
    }
    return -1;
}

esp_err_t whm_mp3_track_fname(int idx, char *out, size_t len)
{
    if (s_count == 0) whm_mp3_scan();
    if (idx < 0) idx = s_cur >= 0 ? s_cur : 0;
    if (idx >= s_count) return ESP_ERR_NOT_FOUND;
    strlcpy(out, s_tracks[idx].fname, len);
    return ESP_OK;
}

/* ================= MODE A public (any task) ========================= */
static void ma_handover(const ma_sess_t *ns)
{
    portENTER_CRITICAL(&s_ma_mux);
    s_ma_pend = *ns;
    s_ma_pend_valid = true;
    s_ma_paused.valid = false;           /* a new show supersedes a pause */
    portEXIT_CRITICAL(&s_ma_mux);
    post(OP_SESSION, 0);
}

/* rx task: type-8 conductor beacon. Only THIS show's conductor counts. */
void whm_mp3_a_on_beacon(const char *from, int64_t epoch, int64_t tsf,
                         int32_t phase_us)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ma_mux);
    if (s_ma_pub.active && !s_ma_pub.master && epoch == s_ma_pub.epoch &&
        strncasecmp(from, s_ma_pub.master_name, 16) == 0) {
        s_bcn.epoch = epoch;
        s_bcn.tsf = tsf;
        s_bcn.phase_us = phase_us;
        s_bcn.rx_us = now;
        s_bcn.n++;
    }
    portEXIT_CRITICAL(&s_ma_mux);
}

/* rx task: type-4 session packet (start / re-announce / stop / pause).
   Never touches the SD card or hashes - the player task verifies. */
void whm_mp3_on_play_pkt(const char *from, uint8_t flags,
                         int64_t start_tsf, int64_t start_us,
                         const char *name, const char *sha)
{
    bool active, same, older, walked;
    int64_t now = whm_wifi_tsf_now();
    if (now > 0 && (flags & WHM_PLAY_F_STOP) &&
        (start_tsf < now - MA_FRESH_US || start_tsf > now + MA_FRESH_US)) {
        /* 0.73.3 (F7): a STOP/PAUSE carries its issue time. A captured,
           sealed one replayed later used to end whatever show was on. */
        whm_ltsf("[modeA] stale %s from %s ignored\n",
                 (flags & WHM_PLAY_F_PAUSE) ? "PAUSE" : "STOP", from);
        return;
    }
    if (now > 0 && !(flags & WHM_PLAY_F_STOP) &&
        start_tsf > now + MA_AHEAD_MAX_US) {
        whm_ltsf("[modeA] %s's downbeat is %lld s ahead - refused "
                 "(clock mismatch?)\n", from,
                 (long long)((start_tsf - now) / 1000000LL));
        return;                           /* 0.73.3 (F20) */
    }
    portENTER_CRITICAL(&s_ma_mux);
    active = s_ma_pub.active;
    int cmp = strncasecmp(from, s_ma_pub.master_name, 16);
    same = active && start_tsf == s_ma_pub.epoch && cmp == 0;
    /* NEWEST SHOW WINS, deterministically: an older epoch is ignored,
       and two conductors who started in the same microsecond settle
       it by name - exactly one of them yields */
    older = active && (start_tsf < s_ma_pub.epoch ||
                       (start_tsf == s_ma_pub.epoch && cmp > 0));
    /* WALKED OUT (0.73.3, F3): v4 matched the left epoch only, and the
       conductor stamps a new epoch at every auto-advance - so a unit
       the user had stopped was captured again at the next track. Out
       now means out of that conductor's SHOW: its re-announces and its
       auto-advance (F_NEXT) are ignored; its next EXPLICIT show (a new
       'mp3 fleet' verb), or anyone else's, ends the walk-out. */
    walked = s_ma_left.valid &&
             strncasecmp(from, s_ma_left.conductor, 16) == 0 &&
             (start_tsf == s_ma_left.epoch || (flags & WHM_PLAY_F_NEXT));
    if (!(flags & WHM_PLAY_F_STOP) && !walked && !same && !older)
        s_ma_left.valid = false;
    if ((flags & WHM_PLAY_F_STOP) && (flags & WHM_PLAY_F_PAUSE)) {
        s_ma_paused.valid = true;
        strlcpy(s_ma_paused.name, name, sizeof(s_ma_paused.name));
        s_ma_paused.pos_us = start_us;
    } else if (flags & WHM_PLAY_F_STOP) {
        s_ma_paused.valid = false;
    }
    portEXIT_CRITICAL(&s_ma_mux);
    if (flags & WHM_PLAY_F_STOP) {
        if (active) {
            whm_ltsf("[modeA] %s %s the show\n", from,
                   (flags & WHM_PLAY_F_PAUSE) ? "paused" : "stopped");
            post(OP_SESSION_END, (flags & WHM_PLAY_F_PAUSE) ? 1 : 0);
        } else if (!(flags & WHM_PLAY_F_PAUSE)) {
            /* 'mp3 fleet stop' means EVERY unit (0.73.3, F6): solo and
               walked-out units stop too, as they did before v4 */
            post(OP_SESSION_END, 2);
        }
        return;
    }
    if (same || older || walked) return;   /* re-announce / stale / a
                                              show this unit walked out of */
    ma_sess_t ns = { .active = true, .master = false,
                     .epoch = start_tsf, .start_us = start_us };
    strlcpy(ns.master_name, from, sizeof(ns.master_name));
    strlcpy(ns.name, name, sizeof(ns.name));
    strlcpy(ns.sha, sha ? sha : "", sizeof(ns.sha));
    ma_handover(&ns);
}

/* the conductor's verbs (console / SSH / watch / fleet_exec tasks - may
   block ~120 ms for the x3 send; never hashes, see below) */
/* the conductor's new session, written into the pending slot IN PLACE
   (0.73.3): no ma_sess_t on the caller's 4 KB console stack */
static void ma_handover_mine(int64_t epoch, int64_t start_us, const char *me,
                             const char *name, const char *sha)
{
    portENTER_CRITICAL(&s_ma_mux);
    memset(&s_ma_pend, 0, sizeof(s_ma_pend));
    s_ma_pend.active = true;
    s_ma_pend.master = true;
    s_ma_pend.epoch = epoch;
    s_ma_pend.start_us = start_us;
    strlcpy(s_ma_pend.master_name, me, sizeof(s_ma_pend.master_name));
    strlcpy(s_ma_pend.name, name, sizeof(s_ma_pend.name));
    strlcpy(s_ma_pend.sha, sha, sizeof(s_ma_pend.sha));
    s_ma_pend_valid = true;
    s_ma_paused.valid = false;           /* a new show supersedes a pause */
    s_ma_left.valid = false;             /* conducting: out of no one's show */
    portEXIT_CRITICAL(&s_ma_mux);
    post(OP_SESSION, 0);
}

esp_err_t whm_mp3_fleet(const char *verb, int arg, char *msg, size_t mn)
{
    /* A LEAN FRAME (0.73.3): this runs on the serial console's and the
       watch's 4 KB stacks; with two whole ma_sess_t and three name
       buffers here, tools/gates/stackcheck.py measured 608 B to spare.
       The session is written in place and the names share one buffer. */
    msg[0] = 0;
    int64_t t0 = whm_wifi_tsf_now();
    if (t0 <= 0) {
        snprintf(msg, mn, "fleet: no show clock (wifi TSF) - join a "
                 "flock first");
        return ESP_ERR_INVALID_STATE;
    }
    bool active;
    int64_t p_epoch, p_start;
    char name[64];                        /* the show's track; then the
                                             paused one; then ours */
    portENTER_CRITICAL(&s_ma_mux);
    active = s_ma_pub.active;
    p_epoch = s_ma_pub.epoch;
    p_start = s_ma_pub.start_us;
    strlcpy(name, s_ma_pub.name, sizeof(name));
    portEXIT_CRITICAL(&s_ma_mux);
    if (!strcmp(verb, "stop")) {
        whm_sync_play_send(WHM_PLAY_F_STOP, t0, 0, name, NULL, 3);
        portENTER_CRITICAL(&s_ma_mux);
        s_ma_paused.valid = false;
        portEXIT_CRITICAL(&s_ma_mux);
        post(OP_SESSION_END, 2);
        snprintf(msg, mn, "fleet: stopped on every unit");
        return ESP_OK;
    }
    if (!strcmp(verb, "pause")) {
        if (!active) {
            snprintf(msg, mn, "fleet: no show playing - nothing to pause");
            return ESP_ERR_INVALID_STATE;
        }
        int64_t pos = p_start + (t0 > p_epoch ? t0 - p_epoch : 0);
        whm_sync_play_send(WHM_PLAY_F_STOP | WHM_PLAY_F_PAUSE, t0, pos,
                           name, NULL, 3);
        portENTER_CRITICAL(&s_ma_mux);
        s_ma_paused.valid = true;
        strlcpy(s_ma_paused.name, name, sizeof(s_ma_paused.name));
        s_ma_paused.pos_us = pos;
        portEXIT_CRITICAL(&s_ma_mux);
        post(OP_SESSION_END, 3);
        snprintf(msg, mn, "fleet: paused '%.40s' at %d:%02d on every unit "
                 "- 'mp3 fleet resume'", name, (int)(pos / 60000000LL),
                 (int)(pos / 1000000LL % 60));
        return ESP_OK;
    }
    if (s_count == 0) {                   /* scanning is the CALLER's job
                                             (0.73.3): the SD mount + walk
                                             under this frame left a 4 KB
                                             console stack 32 B */
        snprintf(msg, mn, "fleet: no tracks indexed yet - 'mp3 scan'");
        return ESP_ERR_NOT_FOUND;
    }
    int idx;
    int64_t start_us = 0;
    if (!strcmp(verb, "resume")) {
        bool v;
        int64_t pos;
        portENTER_CRITICAL(&s_ma_mux);
        v = s_ma_paused.valid;
        strlcpy(name, s_ma_paused.name, sizeof(name));
        pos = s_ma_paused.pos_us;
        portEXIT_CRITICAL(&s_ma_mux);
        if (!v) {
            snprintf(msg, mn, "fleet: nothing paused - 'mp3 fleet play [n]'");
            return ESP_ERR_INVALID_STATE;
        }
        idx = track_by_fname(name);
        start_us = pos;
    } else if (!strcmp(verb, "play")) {
        idx = arg >= 0 ? arg : (active ? track_by_fname(name) : s_cur);
        if (idx < 0) idx = 0;
    } else if (!strcmp(verb, "next") || !strcmp(verb, "prev")) {
        bool nx = !strcmp(verb, "next");
        int cur = active ? track_by_fname(name) : s_cur;
        if (cur < 0) cur = nx ? -1 : 0;
        idx = (cur + (nx ? 1 : s_count - 1) + s_count) % s_count;
    } else {
        snprintf(msg, mn, "fleet: unknown verb '%s' ('mp3 help')", verb);
        return ESP_ERR_INVALID_ARG;
    }
    char sha[65];
    /* NEVER HASH HERE (0.73.3): this runs on the console, SSH, watch and
       fleet_exec tasks - 4-4.6 KB internal stacks - and a cache miss in
       whm_http_media_lookup() builds the manifest and SHA-256s the file:
       a 5-10 s stall and, measured from the compiled code, 4,720 B of
       stack on fleet_exec's 4,608 (the adversarial review's F21). The
       sha travels when the cache already has it ('sync media' from this
       unit fills it); otherwise followers play by name. */
    if (!ma_resolve(idx, name, sha, msg, mn)) return ESP_ERR_NOT_FOUND;
    char me[17];
    strlcpy(me, whm_sync_node_name(), sizeof(me));   /* broker: not under
                                                         a critical section */
    int64_t epoch = whm_wifi_tsf_now() + MA_LEAD_US; /* stamped at send:
                                                         v3 once put the
                                                         downbeat 49 s in
                                                         the past */
    if (whm_sync_play_send(0, epoch, start_us, name, sha, 3) != ESP_OK) {
        snprintf(msg, mn, "fleet: network not up - the show was not sent");
        return ESP_ERR_INVALID_STATE;
    }
    ma_handover_mine(epoch, start_us, me, name, sha);
    snprintf(msg, mn, "fleet: [%d] '%.40s'%s on every unit, downbeat in "
             "%dms - this unit conducts", idx, name,
             start_us ? " (resumed)" : "", (int)(MA_LEAD_US / 1000));
    return ESP_OK;
}

bool whm_mp3_show_brief(bool *master, bool *awaiting, bool *locked,
                        int32_t *err_us, float *ppm)
{
    bool a, m;
    portENTER_CRITICAL(&s_ma_mux);
    a = s_ma_pub.active;
    m = s_ma_pub.master;
    portEXIT_CRITICAL(&s_ma_mux);
    if (master) *master = m;
    if (awaiting) *awaiting = s_awaiting;
    if (locked) *locked = s_locked;
    if (err_us) *err_us = s_err_us;
    if (ppm) *ppm = s_rs_ppm;
    return a;
}

void whm_mp3_show(whm_mp3_show_t *o)
{
    memset(o, 0, sizeof(*o));
    int64_t rx;
    portENTER_CRITICAL(&s_ma_mux);
    o->active = s_ma_pub.active;
    o->master = s_ma_pub.master;
    strlcpy(o->conductor, s_ma_pub.master_name, sizeof(o->conductor));
    strlcpy(o->track, s_ma_pub.name, sizeof(o->track));
    o->paused = s_ma_paused.valid;
    if (!o->active && o->paused)
        strlcpy(o->track, s_ma_paused.name, sizeof(o->track));
    o->paused_pos_us = s_ma_paused.pos_us;
    o->beacons = s_bcn.n;
    rx = s_bcn.rx_us;
    o->epoch = s_ma_pub.epoch;
    o->start_us = s_ma_pub.start_us;
    portEXIT_CRITICAL(&s_ma_mux);
    /* (rc10) the show's track is the one this unit has open: a session
       is published before its track opens (sess_begin), and a unit that
       has not opened it yet would put the last track's title in the
       strip's one display. The index list is read as whm_mp3_track_info
       reads it (the UI task's own way in). */
    int cur = s_cur;
    o->here = cur >= 0 && cur < s_count && o->track[0] &&
              strcasecmp(s_tracks[cur].fname, o->track) == 0;
    o->awaiting = s_awaiting;
    o->locked = s_locked;
    o->err_us = s_err_us;
    o->ppm = s_rs_ppm;
    o->steps = s_steps_pub;
    o->beacon_age_ms = o->beacons
        ? (int32_t)((esp_timer_get_time() - rx) / 1000) : -1;
}

int64_t whm_mp3_sync_err_us(void)
{
    bool m, a, l;
    int32_t e;
    if (!whm_mp3_show_brief(&m, &a, &l, &e, NULL) || m || a || !l)
        return INT64_MIN;
    return e;
}

/* panel gestures: when a unit is part of a show, its buttons belong to
   the show. Deferred to the fleet_exec task - the UI task must never
   block on the x3 send or a first-time hash. */
static void ui_defer(const char *line)
{
    int64_t t = whm_wifi_tsf_now();
    if (t <= 0) t = esp_timer_get_time();
    whm_sync_defer_line(line, t);
}

void whm_mp3_ui_toggle(void)
{
    bool paused;
    portENTER_CRITICAL(&s_ma_mux);
    paused = s_ma_paused.valid;
    portEXIT_CRITICAL(&s_ma_mux);
    if (whm_mp3_show_brief(NULL, NULL, NULL, NULL, NULL))
        ui_defer("mp3 fleet pause");
    else if (s_state != WHM_MP3_STOPPED)
        whm_mp3_toggle();                 /* solo playing or paused: solo -
                                             0.73.3 (F8): v4 checked the
                                             fleet-pause memory first, so a
                                             tap on a unit playing SOLO
                                             resumed the whole fleet */
    else if (paused)
        ui_defer("mp3 fleet resume");
    else
        whm_mp3_toggle();
}

void whm_mp3_ui_next(void)
{
    if (whm_mp3_show_brief(NULL, NULL, NULL, NULL, NULL))
        ui_defer("mp3 fleet next");
    else
        whm_mp3_next();
}

esp_err_t whm_mp3_init(void)
{
    /* RAM audit 0.24: ~29.5KB of pure data buffers move to PSRAM
       (decoder STATE stays internal - hot per-sample access) */
    if (!s_in) {
        s_in = heap_caps_malloc(INBUF_SZ, MALLOC_CAP_SPIRAM);
        if (!s_in) s_in = malloc(INBUF_SZ);
        if (!s_in) return ESP_ERR_NO_MEM;
    }
    if (!s_pcm) {
        size_t sz = MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t);
        s_pcm = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
        if (!s_pcm) s_pcm = malloc(sz);
        if (!s_pcm) return ESP_ERR_NO_MEM;
    }
    if (!s_pcm2) {
        size_t sz = MINIMP3_MAX_SAMPLES_PER_FRAME * 2 * sizeof(int16_t);
        s_pcm2 = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
        if (!s_pcm2) s_pcm2 = malloc(sz);
        if (!s_pcm2) return ESP_ERR_NO_MEM;
    }
    uint32_t v = 70;
    whm_settings_get_u32("mp3_vol", &v);
    s_vol = (uint8_t)(v > 100 ? 100 : v);
    uint8_t sp8 = 0;                      /* (rc15) off unless asked for */
    (void)whm_settings_get_u8("mp3_spread", &sp8);
    s_spread = sp8 ? 1 : 0;
    s_q = xQueueCreate(8, sizeof(cmd_t));
    if (!s_q) return ESP_ERR_NO_MEM;
    /* minimp3's decode locals + the codec-open call chain need real
       headroom: 12K overflowed on the first frame. 20K is comfortable -
       and it now lives in PSRAM: this stack was the single biggest
       internal-RAM consumer and helped starve the REPL at boot. TCB
       stays internal (required); SD/I2S/decode are all PSRAM-stack
       safe. */
    static StaticTask_t s_mp3_tcb;
    StackType_t *stk = heap_caps_malloc(MP3_TASK_STACK,
                                        MALLOC_CAP_SPIRAM |
                                        MALLOC_CAP_8BIT);
    if (stk) {
        xTaskCreateStaticPinnedToCore(player_task, "whm_mp3",
                                      MP3_TASK_STACK / sizeof(StackType_t), NULL,
                                      6, stk, &s_mp3_tcb, 0);
    } else {
        ESP_LOGW(TAG, "PSRAM stack alloc failed; internal fallback");
        xTaskCreatePinnedToCore(player_task, "whm_mp3", MP3_TASK_STACK, NULL, 6,
                                NULL, 0);
    }
    return ESP_OK;
}

int whm_mp3_count(void) { return s_count; }

void whm_mp3_invalidate(void)      /* card reformatted/replaced */
{
    whm_http_media_dirty();
    s_count = 0;
    s_cur = -1;
}
whm_mp3_state_t whm_mp3_state(int *idx)
{
    if (idx) *idx = s_cur;
    return s_state;
}

esp_err_t whm_mp3_track_info(int idx, char *title, size_t tl,
                             char *artist, size_t al)
{
    if (idx < 0 || idx >= s_count) return ESP_ERR_INVALID_ARG;
    if (title) strlcpy(title, s_tracks[idx].title, tl);
    if (artist) strlcpy(artist, s_tracks[idx].artist, al);
    return ESP_OK;
}

void whm_mp3_play(int idx)
{
    post(OP_PLAY, idx);             /* the player task leaves any show */
}
void whm_mp3_stop(void) { post(OP_STOP, 0); }
void whm_mp3_next(void) { post(OP_NEXT, 0); }
void whm_mp3_prev(void) { post(OP_PREV, 0); }
void whm_mp3_toggle(void)
{
    if (s_state == WHM_MP3_PLAYING) post(OP_PAUSE, 0);
    else if (s_state == WHM_MP3_PAUSED) post(OP_RESUME, 0);
    else if (s_count > 0) post(OP_PLAY, -1);
}
void whm_mp3_set_vol(uint8_t pct) { post(OP_VOL, pct > 100 ? 100 : pct); }
uint8_t whm_mp3_vol(void) { return s_vol; }
/* (rc15) the stereo across the panels, for the music this panel decodes */
void whm_mp3_set_spread(bool on)
{
    s_spread = on ? 1 : 0;
    (void)whm_settings_set_u8("mp3_spread", on ? 1 : 0);
}
bool whm_mp3_spread(void) { return s_spread != 0; }
void whm_mp3_spread_share(int *left_pct, int *right_pct, uint8_t *idx, uint8_t *n)
{
    uint8_t i = 0, c = 1;
    whm_ui_wander_get(&i, &c, NULL);
    int32_t a, b;
    whm_spread_gains(s_spread != 0, i, c, &a, &b);
    if (left_pct) *left_pct = (int)((a * 100 + 16384) >> 15);
    if (right_pct) *right_pct = (int)((b * 100 + 16384) >> 15);
    if (idx) *idx = i;
    if (n) *n = c;
}

const uint8_t *whm_mp3_art(void) { return s_art_valid ? s_art : NULL; }

void whm_mp3_progress(uint32_t *pos_s, uint32_t *dur_s)
{
    uint32_t kbps = s_kbps_n ? s_kbps_sum / s_kbps_n : 128;
    if (kbps == 0) kbps = 128;
    if (pos_s) *pos_s = s_pos_bytes / (kbps * 125);
    if (dur_s) *dur_s = s_audio_bytes / (kbps * 125);
}

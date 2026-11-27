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
#include "storage_test.h"
#include "settings.h"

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
#define MA_TAU_S             1.0f    /* phase EMA time constant */
#define MA_AWAIT_US      5000000LL   /* follower EOF: wait for next track */
#define MA_REANNOUNCE_US 5000000LL   /* conductor re-sends the session */
#define MA_FAST_SKIP     (3 * 1152)  /* header-only skip above this */

typedef enum { ENG_OFF, ENG_MASTER, ENG_FOLLOW_A, ENG_FOLLOW_B } eng_mode_t;
static volatile eng_mode_t s_eng_mode = ENG_OFF;

typedef struct {
    bool    active, master;
    char    master_name[17];
    char    name[64];
    char    sha[65];
    int64_t epoch;                   /* start_tsf: the downbeat */
    int64_t start_us;                /* track position at the downbeat */
} ma_sess_t;

static portMUX_TYPE s_ma_mux = portMUX_INITIALIZER_UNLOCKED;
static ma_sess_t s_ma;               /* PLAYER TASK ONLY */
static ma_sess_t s_ma_pub;           /* mirror for other tasks - mux */
static ma_sess_t s_ma_pend;          /* handover slot - mux */
static bool s_ma_pend_valid;         /* mux */
static int64_t s_ma_left_epoch;      /* the show this unit walked out of - mux */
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
} s_e;
static int64_t (*s_due_fn)(int64_t now);   /* Mode B: marker-derived */
static int64_t bf_due(int64_t now);        /* Mode B, defined below */
static void eng_reset(eng_mode_t m);       /* engine v4, below */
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

static struct {
    volatile bool on;
    int16_t *ring;                        /* PSRAM, stereo interleaved */
    volatile int64_t widx;                /* absolute sample index */
    volatile int64_t wtsf;                /* tsf at widx */
    TaskHandle_t srv;
} s_dj;

static struct {
    volatile bool on;
    int16_t *ring;
    volatile int64_t widx, ridx;          /* absolute sample indices */
    volatile int64_t ref_tsf, ref_idx;    /* latest marker pair */
    uint32_t rate;
    char host[36], title[64];
    TaskHandle_t cli, pump;
} s_bf;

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
        static int reann = 0;
        if (++reann >= 100) {             /* ~2s: late joiners tune in */
            reann = 0;
            char t2[64];
            whm_mp3_now_title(t2, sizeof(t2));
            whm_sync_djb_send(true, (uint32_t)s_hz, 2, t2);
        }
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
            memset(hb + 20, 0, 4);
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
    vTaskDelete(NULL);
}

static int64_t bf_due(int64_t now)
{
    return s_bf.ref_idx +
           (now - s_bf.ref_tsf) * (int64_t)s_bf.rate / 1000000LL;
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
        vTaskDelete(NULL);
        return;
    }
    printf("mode B: tuned to %s ('%s')\n", s_bf.host, s_bf.title);
    uint8_t hdr[24];
    int16_t *pl = heap_caps_malloc((size_t)DJ_SPAN * 4,
                                   MALLOC_CAP_SPIRAM);
    while (s_bf.on && pl) {
        if (!rd_full(fd, hdr, 24)) break;
        if (memcmp(hdr, "WHMT", 4) != 0) break;
        int64_t mtsf, midx;
        memcpy(&mtsf, hdr + 4, 8);
        memcpy(&midx, hdr + 12, 8);
        if (!rd_full(fd, (uint8_t *)pl, DJ_SPAN * 4)) break;
        s_bf.ref_tsf = mtsf;
        s_bf.ref_idx = midx;
        for (int k = 0; k < DJ_SPAN; k++) {
            int64_t p = (midx + k) % BF_RING_S;
            s_bf.ring[2 * p] = pl[2 * k];
            s_bf.ring[2 * p + 1] = pl[2 * k + 1];
        }
        s_bf.widx = midx + DJ_SPAN;
    }
    close(fd);
    free(pl);
    printf("mode B: stream ended\n");
    s_bf.on = false;
    vTaskDelete(NULL);
}

static void bf_pump_task(void *arg)
{
    (void)arg;
    while (s_bf.on && s_bf.widx - s_bf.ridx <
                          (int64_t)s_bf.rate * 150 / 1000) {
        vTaskDelay(pdMS_TO_TICKS(10));   /* prime ~150ms */
    }
    if (s_bf.on) {
        whm_audio_spk_open((int)s_bf.rate, 2, whm_audio_sys_vol());
        s_hz = (int)s_bf.rate;
        s_bf.ridx = s_bf.widx - (int64_t)s_bf.rate * 150 / 1000;
        eng_reset(ENG_FOLLOW_B);          /* engine v4: closed loop */
        s_e.content = s_bf.ridx;          /* the stream's own index */
        s_e.armed = true;
        s_e.waited = true;
        s_e.servo_at = whm_wifi_tsf_now() + MA_SERVO_AT_US;
        s_due_fn = bf_due;
        printf("mode B: locked, playing\n");
    }
    int16_t buf[576 * 2];
    while (s_bf.on) {
        int64_t avail = s_bf.widx - s_bf.ridx;
        int want = avail > 576 ? 576 : (int)avail;
        if (want <= 0) {                  /* underrun: silence that is NOT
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
            continue;
        }
        for (int k = 0; k < want; k++) {
            int64_t p = (s_bf.ridx + k) % BF_RING_S;
            buf[2 * k] = s_bf.ring[2 * p];
            buf[2 * k + 1] = s_bf.ring[2 * p + 1];
        }
        s_bf.ridx += want;
        eng_write(buf, want);
    }
    s_eng_mode = ENG_OFF;
    s_due_fn = NULL;
    whm_audio_spk_close();
    vTaskDelete(NULL);
}

void whm_mp3_b_on_pkt(const char *from, uint32_t rate, uint8_t ch,
                      bool playing, const char *title)
{
    (void)ch;
    if (!playing) {
        if (s_bf.on) printf("mode B: dj stopped\n");
        s_bf.on = false;
        return;
    }
    if (s_bf.on || s_dj.on) return;       /* already tuned / I'm the dj */
    if (!s_bf.ring) {
        s_bf.ring = heap_caps_malloc((size_t)BF_RING_S * 4,
                                     MALLOC_CAP_SPIRAM);
        if (!s_bf.ring) return;
    }
    snprintf(s_bf.host, sizeof(s_bf.host), "%s.local", from);
    strlcpy(s_bf.title, title, sizeof(s_bf.title));
    s_bf.rate = rate ? rate : 48000;
    s_bf.widx = s_bf.ridx = 0;
    s_bf.on = true;
    /* RAM AUDIT w1: PSRAM stack - UDP client, no flash ops */
    xTaskCreateWithCaps(bf_client_task, "bf_cli", 4096, NULL, 6,
                        &s_bf.cli, MALLOC_CAP_SPIRAM);
    /* RAM AUDIT w1: PSRAM stack - UDP pump, no flash ops */
    xTaskCreateWithCaps(bf_pump_task, "bf_pump", 4096, NULL, 7,
                        &s_bf.pump, MALLOC_CAP_SPIRAM);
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
    xTaskCreateWithCaps(dj_server_task, "dj_srv", 4096, NULL, 6,
                        &s_dj.srv, MALLOC_CAP_SPIRAM);
    whm_mp3_play(n);
    return ESP_OK;
}

void whm_mp3_dj_stop(void)
{
    s_dj.on = false;
    whm_mp3_stop();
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
        whm_lts(); printf("[A] M conducting phase=%+.2fms content=%lld\n",
               (double)(s_e.ema_us / 1000.0f), (long long)s_e.content);
        return;
    }
    uint32_t nb;
    int64_t rx;
    portENTER_CRITICAL(&s_ma_mux);
    nb = s_bcn.n;
    rx = s_bcn.rx_us;
    portEXIT_CRITICAL(&s_ma_mux);
    whm_lts(); printf("[A] F err=%+.2fms ppm=%+.0f integ=%+.0f steps=%u "
           "bcn=%u age=%lldms%s\n",
           (double)(s_e.ema_us / 1000.0f), (double)s_rs_ppm,
           (double)s_e.integ, (unsigned)s_e.steps, (unsigned)nb,
           nb ? (long long)((esp_timer_get_time() - rx) / 1000) : -1LL,
           s_locked ? "" : " (no beacon yet)");
}

/* the follower's reference: where the conductor's content is at t */
static bool eng_ref_due(int64_t t, int64_t *due)
{
    if (s_eng_mode == ENG_FOLLOW_B) {
        if (!s_due_fn) return false;
        *due = s_due_fn(t);
        return true;
    }
    int64_t ep;
    int32_t ph;
    uint32_t nb;
    portENTER_CRITICAL(&s_ma_mux);
    ep = s_bcn.epoch;
    ph = s_bcn.phase_us;
    nb = s_bcn.n;
    portEXIT_CRITICAL(&s_ma_mux);
    if (!nb || ep != s_ma.epoch) return false;
    *due = s_e.base + ((int64_t)ph + (t - s_ma.epoch)) * s_hz / 1000000LL;
    return true;
}

static void eng_downbeat(void)
{
    int64_t t;
    while ((t = whm_wifi_tsf_now()) > 0 && t < s_ma.epoch) {
        int64_t left = s_ma.epoch - t;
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
        whm_lts(); printf("[modeA] missed the downbeat by %lldms - "
               "catching up\n", (long long)(late / 1000));
    }
}

static void eng_master_measure(int64_t t)
{
    if (t <= 0 || t < s_e.servo_at) return;
    eng_ema((float)(((s_e.content - s_stage_n - s_e.base) * 1000000LL) /
                    s_hz - (t - s_ma.epoch)), t);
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
        whm_sync_play_send(0, s_ma.epoch, s_ma.start_us, s_ma.name,
                           s_ma.sha, 1);
    }
    eng_diag(t);
}

static void eng_follow_measure(int64_t t)
{
    if (t <= 0 || t < s_e.servo_at || s_e.drop || s_e.hold) return;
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
    if (!s_locked) {
        s_locked = true;
        if (s_eng_mode == ENG_FOLLOW_A) {
            whm_lts(); printf("[modeA] locked to %s's beacon (err %+.2fms)\n",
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
            whm_lts(); printf("[modeA] step: %s %.1fms (sustained %+.1fms)\n",
                   em > 0.0f ? "hold" : "drop", (double)(ae / 1000.0f),
                   (double)(em / 1000.0f));
            return;
        }
    } else {
        s_e.over_n = 0;
    }
    float raw = -MA_KP * em + s_e.integ;
    bool pinned = (raw > MA_PPM_LIM && em < 0.0f) ||
                  (raw < -MA_PPM_LIM && em > 0.0f);
    if (!pinned) {                    /* anti-windup: never integrate
                                         while the output is pinned */
        s_e.integ -= MA_KI * em * 0.1f;
        if (s_e.integ > MA_PPM_LIM) s_e.integ = MA_PPM_LIM;
        if (s_e.integ < -MA_PPM_LIM) s_e.integ = -MA_PPM_LIM;
    }
    float u = -MA_KP * em + s_e.integ;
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
            if (fl) eng_follow_measure(whm_wifi_tsf_now());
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
    if (fl) eng_follow_measure(whm_wifi_tsf_now());   /* write-RETURN */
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

static void parse_id3(FILE *f, track_t *t)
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

    static uint8_t work[3800];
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
        eng_write(out, samples);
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
    if (s_eng_mode != ENG_FOLLOW_B) s_eng_mode = ENG_OFF;
    s_awaiting = false;
    track_close();
    s_state = WHM_MP3_STOPPED;
    if (was && why) {
        whm_lts(); printf("[modeA] show over: %s\n", why);
    }
}

/* a SOLO verb on a unit in a show: walk out - and stay out (the
   conductor's 5 s re-announce must not drag it back in) */
static void sess_leave_solo(void)
{
    if (!s_ma.active) {
        if (s_eng_mode != ENG_FOLLOW_B) s_eng_mode = ENG_OFF;
        return;
    }
    portENTER_CRITICAL(&s_ma_mux);
    s_ma_left_epoch = s_ma.epoch;
    portEXIT_CRITICAL(&s_ma_mux);
    s_ma.active = false;
    ma_publish();
    s_eng_mode = ENG_OFF;
    s_awaiting = false;
    whm_lts(); printf("[modeA] left the show - this unit plays solo\n");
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
        whm_lts(); printf("[modeA] conducting '%s', downbeat in %dms\n",
               ns->name, (int)((ns->epoch - tn) / 1000));
    } else {
        whm_lts(); printf("[modeA] following %s: '%s', downbeat in %dms\n",
               ns->master_name, ns->name, (int)((ns->epoch - tn) / 1000));
    }
    if (track_open(idx)) s_state = WHM_MP3_PLAYING;
    else sess_end("could not open the track");
}

/* track index -> wire name + sha. With may_hash false this NEVER hashes
   (the player task must not stall on a first-time SHA-256). */
static bool ma_resolve(int idx, char name[64], char sha[65],
                       bool may_hash, char *msg, size_t mn)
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
    if (whm_http_media_sha_cached(name, sha) != ESP_OK) {
        long sz;
        sha[0] = 0;
        if (!may_hash || whm_http_media_lookup(name, sha, &sz) != ESP_OK)
            sha[0] = 0;               /* followers play by name */
    }
    return true;
}

/* the conductor at end of track: lead the whole fleet into the next */
static void ma_conduct_local(int idx)
{
    char name[64], sha[65], msg[96];
    if (!ma_resolve(idx, name, sha, false, msg, sizeof(msg))) {
        sess_end(msg);
        return;
    }
    ma_sess_t ns = { .active = true, .master = true, .start_us = 0 };
    ns.epoch = whm_wifi_tsf_now() + MA_LEAD_US;
    strlcpy(ns.master_name, whm_sync_node_name(), sizeof(ns.master_name));
    strlcpy(ns.name, name, sizeof(ns.name));
    strlcpy(ns.sha, sha, sizeof(ns.sha));
    whm_sync_play_send(0, ns.epoch, 0, name, sha, 3);  /* at EOF: the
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

static void player_task(void *arg)
{
    (void)arg;
    cmd_t c;
    for (;;) {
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
                whm_lts(); printf("[modeA] '%s' is not on this card - run: "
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
                    whm_lts(); printf("[modeA] '%s' differs from %s's copy - "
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
    portENTER_CRITICAL(&s_ma_mux);
    active = s_ma_pub.active;
    int cmp = strncasecmp(from, s_ma_pub.master_name, 16);
    same = active && start_tsf == s_ma_pub.epoch && cmp == 0;
    /* NEWEST SHOW WINS, deterministically: an older epoch is ignored,
       and two conductors who started in the same microsecond settle
       it by name - exactly one of them yields */
    older = active && (start_tsf < s_ma_pub.epoch ||
                       (start_tsf == s_ma_pub.epoch && cmp > 0));
    walked = start_tsf == s_ma_left_epoch;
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
            whm_lts(); printf("[modeA] %s %s the show\n", from,
                   (flags & WHM_PLAY_F_PAUSE) ? "paused" : "stopped");
            post(OP_SESSION_END, (flags & WHM_PLAY_F_PAUSE) ? 1 : 0);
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

/* the conductor's verbs (console / fleet_exec task - may block ~120 ms
   for the x3 send, and on a first-time hash) */
esp_err_t whm_mp3_fleet(const char *verb, int arg, char *msg, size_t mn)
{
    msg[0] = 0;
    int64_t t0 = whm_wifi_tsf_now();
    if (t0 <= 0) {
        snprintf(msg, mn, "fleet: no show clock (wifi TSF) - join a "
                 "flock first");
        return ESP_ERR_INVALID_STATE;
    }
    ma_sess_t p;
    portENTER_CRITICAL(&s_ma_mux);
    p = s_ma_pub;
    portEXIT_CRITICAL(&s_ma_mux);
    if (!strcmp(verb, "stop")) {
        whm_sync_play_send(WHM_PLAY_F_STOP, t0, 0, p.name, NULL, 3);
        portENTER_CRITICAL(&s_ma_mux);
        s_ma_paused.valid = false;
        portEXIT_CRITICAL(&s_ma_mux);
        post(OP_SESSION_END, 2);
        snprintf(msg, mn, "fleet: stopped on every unit");
        return ESP_OK;
    }
    if (!strcmp(verb, "pause")) {
        if (!p.active) {
            snprintf(msg, mn, "fleet: no show playing - nothing to pause");
            return ESP_ERR_INVALID_STATE;
        }
        int64_t pos = p.start_us + (t0 > p.epoch ? t0 - p.epoch : 0);
        whm_sync_play_send(WHM_PLAY_F_STOP | WHM_PLAY_F_PAUSE, t0, pos,
                           p.name, NULL, 3);
        portENTER_CRITICAL(&s_ma_mux);
        s_ma_paused.valid = true;
        strlcpy(s_ma_paused.name, p.name, sizeof(s_ma_paused.name));
        s_ma_paused.pos_us = pos;
        portEXIT_CRITICAL(&s_ma_mux);
        post(OP_SESSION_END, 3);
        snprintf(msg, mn, "fleet: paused '%.40s' at %d:%02d on every unit "
                 "- 'mp3 fleet resume'", p.name, (int)(pos / 60000000LL),
                 (int)(pos / 1000000LL % 60));
        return ESP_OK;
    }
    if (s_count == 0) whm_mp3_scan();
    int idx;
    int64_t start_us = 0;
    if (!strcmp(verb, "resume")) {
        bool v;
        char nm[64];
        int64_t pos;
        portENTER_CRITICAL(&s_ma_mux);
        v = s_ma_paused.valid;
        strlcpy(nm, s_ma_paused.name, sizeof(nm));
        pos = s_ma_paused.pos_us;
        portEXIT_CRITICAL(&s_ma_mux);
        if (!v) {
            snprintf(msg, mn, "fleet: nothing paused - 'mp3 fleet play [n]'");
            return ESP_ERR_INVALID_STATE;
        }
        idx = track_by_fname(nm);
        start_us = pos;
    } else if (!strcmp(verb, "play")) {
        idx = arg >= 0 ? arg : (p.active ? track_by_fname(p.name) : s_cur);
        if (idx < 0) idx = 0;
    } else if (!strcmp(verb, "next") || !strcmp(verb, "prev")) {
        if (!s_count) {
            snprintf(msg, mn, "fleet: no tracks on this card ('mp3 scan')");
            return ESP_ERR_NOT_FOUND;
        }
        bool nx = !strcmp(verb, "next");
        int cur = p.active ? track_by_fname(p.name) : s_cur;
        if (cur < 0) cur = nx ? -1 : 0;
        idx = (cur + (nx ? 1 : s_count - 1) + s_count) % s_count;
    } else {
        snprintf(msg, mn, "fleet: unknown verb '%s' ('mp3 help')", verb);
        return ESP_ERR_INVALID_ARG;
    }
    char name[64], sha[65];
    if (!ma_resolve(idx, name, sha, true, msg, mn)) return ESP_ERR_NOT_FOUND;
    ma_sess_t ns = { .active = true, .master = true, .start_us = start_us };
    ns.epoch = whm_wifi_tsf_now() + MA_LEAD_US;   /* AFTER any hashing:
                                                     v3 once stamped the
                                                     downbeat 49 s in the
                                                     past */
    strlcpy(ns.master_name, whm_sync_node_name(), sizeof(ns.master_name));
    strlcpy(ns.name, name, sizeof(ns.name));
    strlcpy(ns.sha, sha, sizeof(ns.sha));
    if (whm_sync_play_send(0, ns.epoch, start_us, name, sha, 3) != ESP_OK) {
        snprintf(msg, mn, "fleet: network not up - the show was not sent");
        return ESP_ERR_INVALID_STATE;
    }
    ma_handover(&ns);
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
    portEXIT_CRITICAL(&s_ma_mux);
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
    else if (s_state == WHM_MP3_PAUSED)
        whm_mp3_toggle();                 /* a solo pause resumes solo */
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
    s_q = xQueueCreate(8, sizeof(cmd_t));
    if (!s_q) return ESP_ERR_NO_MEM;
    /* minimp3's decode locals + the codec-open call chain need real
       headroom: 12K overflowed on the first frame. 20K is comfortable -
       and it now lives in PSRAM: this stack was the single biggest
       internal-RAM consumer and helped starve the REPL at boot. TCB
       stays internal (required); SD/I2S/decode are all PSRAM-stack
       safe. */
    static StaticTask_t s_mp3_tcb;
    StackType_t *stk = heap_caps_malloc(20480,
                                        MALLOC_CAP_SPIRAM |
                                        MALLOC_CAP_8BIT);
    if (stk) {
        xTaskCreateStaticPinnedToCore(player_task, "whm_mp3",
                                      20480 / sizeof(StackType_t), NULL,
                                      6, stk, &s_mp3_tcb, 0);
    } else {
        ESP_LOGW(TAG, "PSRAM stack alloc failed; internal fallback");
        xTaskCreatePinnedToCore(player_task, "whm_mp3", 20480, NULL, 6,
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

const uint8_t *whm_mp3_art(void) { return s_art_valid ? s_art : NULL; }

void whm_mp3_progress(uint32_t *pos_s, uint32_t *dur_s)
{
    uint32_t kbps = s_kbps_n ? s_kbps_sum / s_kbps_n : 128;
    if (kbps == 0) kbps = 128;
    if (pos_s) *pos_s = s_pos_bytes / (kbps * 125);
    if (dur_s) *dur_s = s_audio_bytes / (kbps * 125);
}

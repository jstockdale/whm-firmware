/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * sync.c - WHM-LINK P2a: fleet roles, presence, and the fleet wall clock.
 *
 * See WHM-LINK.md for the full protocol design. This layer:
 *   - conductor: runs the SoftAP (existing wifi module) and announces at
 *     1Hz with an (epoch_us, tsf_us) anchor pair;
 *   - member: joins WHM-<conductor> as STA (TSF then hardware-locks to
 *     the conductor's beacons) and derives wall time from the anchor:
 *     epoch_now = anchor.epoch + (tsf_now - anchor.tsf) - microsecond-
 *     class, no NTP, because the transport IS the clock;
 *   - everyone: listens on UDP 7777 and keeps a peer table.
 *
 * Roles persist in NVS; the flock self-assembles on power-up (member
 * STA rejoin rides the wifi module's own saved credentials).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE                    /* fopencookie (rc6) */
#endif
#include "freertos/idf_additions.h"
#include "sync.h"
#include "whm_nap.h"
#include "crypto_id.h"
#include "whm_media.h"
#include "whm_live_audio.h"
#include "monocypher.h"
#include "nvs.h"
#include "esp_random.h"

#include <string.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include <errno.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "esp_rom_sys.h"
#include "esp_attr.h"
#include <stdint.h>

#include "wifi_tsf.h"
#include "timesync.h"
#include "settings.h"
#include "sensors_test.h"
#include "mdns.h"
#include "esp_console.h"
#include "esp_random.h"
#include "mp3_player.h"
#ifndef WHM_VERSION_STR
#define WHM_VERSION_STR "dev"
#endif
#include "ui.h"
#include "fire.h"          /* (0.76.0) the fire beacon, type 34 */
#include "fire_core.h"

static void fleet_exec_task(void *arg);   /* defined with the queue */
static TaskHandle_t s_fexec_task;           /* whm_sync_exec_ctx() */
static uint32_t s_ctr_cmd_rx, s_ctr_cmd_exec, s_ctr_drop_size,
                s_ctr_drop_dup, s_ctr_drop_self, s_ctr_drop_ver,
                s_ctr_drop_full,         /* (rc7) the queue was full */
                s_ctr_refused,           /* (rc7) unsigned; (rc9) all of them */
                s_ctr_unapproved,        /* (rc9) signed by a key not approved */
                s_ctr_badsig,            /* (rc9) a signature that fails */
                s_ctr_replay,            /* (rc9) counted, not only said */
                s_ctr_tunnel,            /* (rc9) lines signed for the watch */
                s_ctr_rx_ann, s_ctr_rx_life, s_ctr_rx_play;
static uint32_t s_ctr_rx_cmd_alias(void) { return s_ctr_cmd_rx; }

/* (rc9) ONE LINE PER KIND EVERY 10 s AT MOST, with how many were held back:
   what a forger can make this panel print - a refused line, a bad
   signature, an identity it does not know - it prints at that rate, not at
   the forger's. The receive task's alone. */
enum { SAY_UNSIGNED, SAY_UNAPPROVED, SAY_BADSIG, SAY_REPLAY, SAY_IDNEW,
       SAY_MISMATCH, SAY_XREF, SAY_IDBAD, SAY_BUSY, SAY_WRAP, SAY_N };
static bool say_ok(int k, uint32_t *held)
{
    static int64_t last[SAY_N];
    static uint32_t hold[SAY_N];
    int64_t now = esp_timer_get_time();
    int64_t gap = k == SAY_WRAP ? 60000000LL : 10000000LL;
    if (last[k] && now - last[k] < gap) { hold[k]++; return false; }
    last[k] = now;
    *held = hold[k];
    hold[k] = 0;
    return true;
}
static void say_held(uint32_t held)        /* the tail of a said line */
{
    if (held) printf(" (+%lu more like it)", (unsigned long)held);
    printf("\n");
}
/* (rc9) what a forger wrote, made printable before a log line shows it (an
   escape sequence in a name could rewrite the console) */
static void tame(char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || (unsigned char)*s > 0x7e) *s = '?';
}


#include <sys/time.h>
/* A TIMESTAMPED LINE IS ONE WRITE (0.74.2-rc12). Until rc11 whm_lts()
   printed the stamp and the caller printed the line after it: two writes,
   and another task's line could land between them - '[ts] brief: ...' on
   One, then '[Two] status brief -> ...' without its time (the virtual
   fleet's bench run, D27). Now the stamp and the line are written with
   this task's stdout held (flockfile: newlib's recursive FILE lock, IDF's
   own logger does the same), so another task's printf to it waits for the
   whole line. whm_ltsf: a line in one call. whm_lts_begin/_end: a line
   written in pieces - nothing between them may wait on another task. */
static void lts_stamp(FILE *f)
{
    struct timeval tv; struct tm lt;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &lt);
    fprintf(f, "[%02d:%02d:%02d.%03ld] ", lt.tm_hour, lt.tm_min,
            lt.tm_sec, (long)(tv.tv_usec / 1000));
}

void whm_ltsf(const char *fmt, ...)
{
    FILE *f = stdout;
    va_list ap;
    flockfile(f);
    lts_stamp(f);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    funlockfile(f);
}

void whm_lts_begin(void)
{
    flockfile(stdout);
    lts_stamp(stdout);
}

void whm_lts_end(void)
{
    funlockfile(stdout);
}

static const char *TAG = "whm_sync";

#define WHM_SYNC_PORT 7777
#define PEER_MAX 8

typedef struct __attribute__((packed)) {
    char magic[4];          /* 'WHML' */
    uint8_t ver;            /* 1 */
    uint8_t type;           /* 1 = ANNOUNCE */
    uint8_t role;           /* whm_sync_role_t */
    uint8_t rsv;
    uint16_t seq;
    char name[16];
    char fw[12];
    int64_t epoch_us;       /* anchor pair, sampled together */
    int64_t tsf_us;
    float temp_c;
    float rh;
} whm_ann_t;
/* the VERIFIED copy (0.74.2): the announce, this extension, then a 16-byte
   tag over both and the sender's IPv4 (see ann_tag) */
typedef struct __attribute__((packed)) {
    uint16_t owd_p95_q;     /* my p95 one-way delay, 0.1 ms; 0 = no data */
    uint16_t ap16;          /* (rc16) the access point I am on: its address's
                               last two bytes; 0 = not said (rc15 and before
                               sent 0 here: the field was reserved) */
} whm_annx_t;
#define ANNV_LEN ((int)(sizeof(whm_ann_t) + sizeof(whm_annx_t)))
_Static_assert(sizeof(whm_ann_t) == 62 && ANNV_LEN == 66, "announce wire");

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 1 */
    uint8_t type;           /* 2 = LIFE_EDGE */
    uint8_t idx;            /* sender's strip index */
    uint8_t side;           /* 0 = left edge, 1 = right edge */
    uint32_t gen;
    uint8_t cells[64];      /* ages */
} whm_life_edge_t;

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 1 */
    uint8_t type;           /* 3 = FLEET CMD */
    uint8_t rsv[2];
    uint32_t seq;
    char from[16];
    char target[16];        /* empty = every node */
    int64_t exec_at;        /* TSF deadline: everyone runs it together */
    char line[160];
} whm_cmd_t;

/* THE RESULT LINE (0.74.2-rc6; the owner, 19:32: "it worked the files
   synced i just didn't get informed of it" - and 19:33: "please have the
   panel send its results line to the console"). A fleet line ran on the
   panels that took it and printed there only; the console that sent it
   heard nothing. Now each panel that runs a line from another sends back
   the last line it printed and the command's return code, sealed with the
   fleet key, to the sender alone (unicast; broadcast while its address is
   unknown); the sender prints it. A line that reboots the panel ('ota',
   'reboot') sends it before it goes (whm_sync_fleet_result_now). (0.75.0)
   Each answer goes twice, 30 ms apart, one number: EVERY ANSWER GOES
   TWICE, at fres_send_text. */
typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2 */
    uint8_t type;           /* 19 = FLEET RESULT */
    int16_t rc;             /* the command's return code */
    uint32_t seq;           /* this sender's results, counted */
    char from[16];          /* the panel that ran it */
    char to[16];            /* the console that sent it */
    char line[48];          /* the line, as far as it fits */
    char out[160];          /* the last line it printed */
} whm_fres_t;
/* (rc7) rc of a line that never ran: the panel's queue was full
   (EX_TEMPFAIL - try again) */
#define WHM_FRES_DROPPED 75
/* (rc7) rc of an unsigned line this panel would not run (EX_NOPERM) */
#define WHM_FRES_REFUSED 77
typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2 */
    uint8_t type;           /* 6 = MODE-B DJ announce */
    uint8_t playing;        /* 1 = tune in, 0 = stop */
    uint8_t ch;
    uint32_t seq;
    uint32_t rate;
    char from[16];
    char title[64];
} whm_djb_t;
_Static_assert(sizeof(whm_djb_t) == 96, "djb wire");

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2 */
    uint8_t type;           /* 7 = NYE fleet takeover */
    uint16_t year;
    uint32_t seq;
    char from[16];
    char tz[8];
    int64_t start_tsf;      /* show T0 (initiator 23:55:00) */
} whm_nye_t;
_Static_assert(sizeof(whm_nye_t) == 44, "nye wire");

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2: the FAMILY version - the receive door
                               admits 1..2 only. THE DOOR SCAR (0.73.2):
                               0.73.0 wrote 3 here, so every beacon died
                               at the door on every follower - no lock,
                               no servo, free-run. The v3 LAYOUT is told
                               by SIZE (52 B; the 0.72 beacon was 44). */
    uint8_t type;           /* 8 = Mode-A conductor beacon */
    uint16_t rsv;
    uint32_t seq;
    char from[16];
    int64_t epoch;          /* which show: the session's downbeat TSF */
    int64_t tsf;            /* conductor's TSF at the measurement */
    int32_t phase_us;       /* conductor's smoothed phase vs epoch */
    int32_t rsv2;
} whm_mab_t;
_Static_assert(sizeof(whm_mab_t) == 52, "mab wire v3");

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2 */
    uint8_t type;           /* 9 = walker pose/ownership beacon */
    uint8_t owner;          /* strip idx that simulates */
    uint8_t st;
    int8_t dir;
    int8_t y;
    uint16_t timer;
    uint32_t seq;
    float x;                /* world-x */
    char from[16];
    int64_t tsf;
    float tgt;           /* complete-promise fields: a snap that */
    float vx;            /* omits these leaves the replica       */
                         /* chasing its own target               */
    float vy, spd;               /* THE WHOLE POSE: the partial
                                    keyframe re-injected divergence
                                    at every adopt (spd 0.75 vs
                                    0.55 alone = 12 px/s) */
    int8_t sdir;
    uint8_t phase, turn_cd, fresh;
} whm_wkb_t;
_Static_assert(sizeof(whm_wkb_t) == 64, "wkb wire");

typedef struct __attribute__((packed)) {
    uint8_t magic[4], ver, type, rsv[2];
    char    name[16];
    uint8_t pk[32];
    uint8_t xpk[32];                      /* x25519 exchange key */
} whm_idt_t;                              /* type-13 IDENT, 88 B */
_Static_assert(sizeof(whm_idt_t) == 88, "ident wire");

typedef struct __attribute__((packed)) {
    uint8_t magic[4], ver, type, rsv[2];
    char    from[16], to[16];
    uint8_t nonce[24], ct[32], mac[16];
} whm_kwrap_t;                            /* type-14 KEYWRAP */
_Static_assert(sizeof(whm_kwrap_t) == 112, "kwrap wire");

/* type-15 LIVE fragment, LAYOUT 4 (0.76.0-rc3; layout 3 was 0.74.1's;
   docs/MEDIA.md). The family version byte stays 2 (the door admits 1..2 -
   THE DOOR SCAR); the layout is told by 'lver', where 0.74.0's 24 B
   header had a zero. Layout 4 is layout 3 with 'flags' bit 0 the frame's
   coding (WHM_LIVE_ENC_*: 0 RLE, 1 JPEG) and every other bit 0: a frame
   the same size on the wire as layout 3's, but a layout-3 panel cannot
   tell a JPEG from an RLE, so the layouts do not mix (each door refuses
   the other's and says 'mixed firmware'). Every fragment of a frame
   carries the same due TSF: the ingest panel's arrival + WHM_LIVE_DUE_MS,
   the instant EVERY panel shows that frame. Then plen payload bytes at
   offset frag_i * WHM_LIVE_FRAG_PAY, then the 16 B seal over header +
   payload. */
typedef struct __attribute__((packed)) {
    uint8_t  magic[4], ver, type;          /* "WHML", 2, 15 */
    uint8_t  lver;                         /* T15_LVER */
    uint8_t  flags;                        /* bit 0: the coding; rest 0 */
    char     from[16];                     /* the ingest panel's name */
    uint32_t seq;                          /* frame number, per sender */
    uint8_t  frag_i, frag_n;               /* frag_i < frag_n */
    uint16_t plen;                         /* payload bytes here */
    uint16_t w, h;                         /* the frame: <= 512 x 64 */
    uint32_t total;                        /* the frame's coded bytes */
    int64_t  due;                          /* TSF: shown then, everywhere */
    uint32_t pts;                          /* sender's clock, ms (info) */
} whm_frame_t;
_Static_assert(sizeof(whm_frame_t) == 52, "frame wire layout 4");
#define T15_LVER 4
#define T15_F_ENC 0x01                     /* flags: the coding's bit */
static uint32_t s_t15_rx, s_t15_door, s_t15_tx, s_t15_txfail;
/* type-20 LIVE SOUND, layout 1 (0.76.0-rc4; docs/MEDIA.md, SEAL.md). One
   datagram is whole Opus packets of the cast's sound - 48 kHz stereo,
   20 ms each (whm_live_audio.h) - as npk x (u16 length, packet), plen
   bytes in all (<= WHM_LIVE_FRAG_PAY), then the 16 B seal. idx: the
   stream's sample index of the first packet's first sample; due: that
   sample's TSF on the lane's clock (the ingest's stamp: the frames' own
   anchor); the next packets follow every 20 ms. sid: the cast's stream
   (the sender's random number per start); skip: the encoder's pre-skip.
   The door is exact (whm_la_bundle_ok) - every packet's framing too. */
typedef struct __attribute__((packed)) {
    uint8_t  magic[4], ver, type;          /* "WHML", 2, 20 */
    uint8_t  lver;                         /* T20_LVER */
    uint8_t  npk;                          /* packets here */
    char     from[16];                     /* the ingest panel's name */
    uint32_t sid;
    uint16_t skip;
    uint16_t plen;
    int64_t  idx;
    int64_t  due;
} whm_aud_t;
_Static_assert(sizeof(whm_aud_t) == 48, "sound wire layout 1");
#define T20_LVER 1
static uint32_t s_t20_rx, s_t20_door, s_t20_tx, s_t20_txfail, s_t20_qdrop;
static void upeer_note(const char *name, uint32_t ip, bool ver,
                       uint16_t owd_q);
static bool ann_tag(const uint8_t *p, int n, uint32_t ip, uint8_t tag[16]);
static void defer_line(const char *line, int64_t at, const char *origin,
                       bool bcast, bool sig);


static uint8_t s_kf[32];                  /* fleet group key */
static bool s_kf_have, s_sec_strict;
static uint32_t s_seal_grace_warns;
/* THE KEY, READ WHOLE (0.74.2-rc8; the rc7 audit's M-8). The key has two
   writers - the announce task (an anchor's mint) and the receiver (the
   anchor's keywrap) - and readers on every task that seals or checks a
   seal: the sender (whm_net_tx), the announce and receive tasks, and the
   console, fleet and httpd tasks (fleet lines, the http token). The
   receiver copied a new key over the live one in place, so a seal racing
   it could hash with part of each key: a packet with a bad tag, or a wrong
   http token. The key and its flag are now read and written only through
   kf_get / kf_set / kf_have, under this lock and for the 32-byte copy
   alone: the hashing runs on the caller's copy, outside it, and the copy
   is wiped after. The flag only ever goes from false to true. */
static portMUX_TYPE s_kf_mux = portMUX_INITIALIZER_UNLOCKED;
static bool kf_get(uint8_t out[32])        /* the key, if there is one */
{
    portENTER_CRITICAL(&s_kf_mux);
    bool have = s_kf_have;
    if (have) memcpy(out, s_kf, 32);
    portEXIT_CRITICAL(&s_kf_mux);
    return have;
}
static void kf_set(const uint8_t k[32])
{
    portENTER_CRITICAL(&s_kf_mux);
    memcpy(s_kf, k, 32);
    s_kf_have = true;
    portEXIT_CRITICAL(&s_kf_mux);
}
static bool kf_have(void)
{
    portENTER_CRITICAL(&s_kf_mux);
    bool have = s_kf_have;
    portEXIT_CRITICAL(&s_kf_mux);
    return have;
}
/* (rc9) THE REKEY: a new fleet key, minted on the anchor and wrapped at
   once to the approved pins it hears - and only to them. 'keys forget' on
   the anchor runs it: a forgotten panel keeps the old key, and every packet
   sealed with it fails the members' tags from the moment they take the new
   one (each member's next wrap, within about a second). The http write
   token, derived from the key, changes with it. */
static volatile bool s_wrap_now;
esp_err_t whm_sync_rekey(const char *why)
{
    if (!whm_sync_is_conductor()) return ESP_ERR_INVALID_STATE;
    uint8_t nk[32];
    esp_fill_random(nk, 32);
    kf_set(nk);
    crypto_wipe(nk, 32);
    s_wrap_now = true;
    whm_ltsf("SEAL: fleet key replaced (%s) - wrapped to the approved "
             "panels at once; the http token changes with it\n", why);
    return ESP_OK;
}
/* STRICT ONCE KEYED (0.74.2-rc9; the owner: "we absolutely should not let
   just any udp packet change settings"). Until rc9 a panel took unsealed
   state packets - walker inputs, the mp3 show's, the live frames, a
   keyframe - from anyone unless 'secure strict on' was set, and no panel
   had it set. Now the mode is "auto" unless set: a panel with the fleet key
   drops every unsealed state packet; a panel without one takes them (it
   has no key to check them with - the bootstrap a new panel needs until
   its anchor's keywrap comes). 'secure strict on' drops them even without
   a key (rc8's strict); 'secure strict off' takes them even with one
   (rc8's grace, an explicit choice now). The mode lives at "sec/strictm"
   (0 auto, 1 on, 2 off), a new key: rc8's "sec/strict" is left for rc8 -
   every panel starts rc9 in auto, whatever it had. */
static uint8_t s_sec_mode;                 /* 0 auto, 1 on, 2 off */
static void sec_load(void)
{
    static bool done; if (done) return; done = true;
    nvs_handle_t hh; uint8_t v = 0;
    if (nvs_open("sec", NVS_READONLY, &hh) == ESP_OK) {
        if (nvs_get_u8(hh, "strictm", &v) != ESP_OK) v = 0;
        nvs_close(hh);
    }
    s_sec_mode = v <= 2 ? v : 0;
    s_sec_strict = s_sec_mode == 1;
}
static bool kf_have(void);
static bool sec_strict_now(void)           /* the mode, as it stands now */
{
    sec_load();
    return s_sec_mode == 1 || (s_sec_mode == 0 && kf_have());
}

static int seal_tx(uint8_t *buf, int len)
{
    uint8_t k[32];
    if (!kf_get(k)) return len;
    crypto_blake2b_keyed(buf + len, 16, k, 32, buf, len);
    crypto_wipe(k, 32);
    return len + 16;
}
/* one line per kind at most every 10 s, with what was held back (0.74.1
   review #11: a stream under the boot-election key mismatch printed a
   line per fragment - 300 lines for 300 datagrams) */
static void seal_say(int kind, const char *fmt, const char *what)
{
    static int64_t last[2];
    static uint32_t held[2];
    int64_t now = esp_timer_get_time();
    if (last[kind] && now - last[kind] < 10000000LL) { held[kind]++; return; }
    last[kind] = now;
    whm_lts_begin();
    printf(fmt, what);
    if (held[kind]) printf(" (+%lu more in the last 10 s)", (unsigned long)held[kind]);
    printf("\n");
    whm_lts_end();
    held[kind] = 0;
}

static bool seal_rx(const uint8_t *b, int n, int base,
                    const char *what)
{
    bool strict = sec_strict_now();
    if (n == base) {
        if (strict) {
            seal_say(0, s_sec_mode == 1 ? "SEAL: UNSEALED %s DROPPED (strict)"
                     : "SEAL: UNSEALED %s DROPPED (this panel has the fleet "
                       "key: sealed only)", what);
            return false;
        }
        if ((s_seal_grace_warns++ % 64) == 0) {
            whm_ltsf("SEAL: unsealed %s honored (%s)\n", what,
                     s_sec_mode == 2 ? "'secure strict off'"
                                     : "no fleet key here yet");
        }
        return true;
    }
    uint8_t k[32];
    if (n == base + 16 && kf_get(k)) {
        uint8_t t[16];
        crypto_blake2b_keyed(t, 16, k, 32, b, base);
        crypto_wipe(k, 32);
        if (crypto_verify16(b + base, t) == 0) return true;
        seal_say(1, "SEAL: BAD TAG on %s - DROPPED", what);
        return false;
    }
    return !strict && n == base + 16;       /* tagged, no key yet */
}
bool whm_sync_secure_status(bool *strict)
{ *strict = sec_strict_now(); return kf_have(); }
int whm_sync_secure_mode(void) { sec_load(); return s_sec_mode; }

/* THE HTTP WRITE TOKEN (0.74.2 - the owner: "the frame endpoint should be
   authenticated; it should be trivial to get a token"). POST /stream/frame
   and PUT /media/<f> need it. With a fleet key, every panel derives the
   SAME token from it - a keyed one-way hash, so the token never reveals
   the key - and one token drives the whole fleet; without a key, this
   panel keeps its own random token in NVS. 'http token' prints it, at the
   USB console or as `ssh <panel> http token`. 24 hex digits. */
/* ONE KEY-LESS TOKEN (0.74.2 review #14): two first uses that raced - a
   cast arriving while 'http token' ran - could each store a fresh token,
   and the one printed was not the one kept. The get-or-create and 'new'
   now hold one lock (made in whm_sync_init, before the http service). */
static SemaphoreHandle_t s_tok_mx;
bool whm_sync_http_token(char *out, size_t n)
{
    if (!out || n < 25) return false;
    uint8_t t[12], k[32];
    if (kf_get(k)) {
        static const char ctx[] = "whm http write token v1";
        crypto_blake2b_keyed(t, sizeof(t), k, 32, (const uint8_t *)ctx,
                             sizeof(ctx) - 1);
        crypto_wipe(k, 32);
    } else {
        nvs_handle_t h;
        size_t l = sizeof(t);
        bool ok = false;
        bool held = s_tok_mx &&
                    xSemaphoreTake(s_tok_mx, pdMS_TO_TICKS(2000)) == pdTRUE;
        if (nvs_open("sec", NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_get_blob(h, "http_tok", t, &l) == ESP_OK &&
                l == sizeof(t)) {
                ok = true;
            } else {
                esp_fill_random(t, sizeof(t));
                ok = nvs_set_blob(h, "http_tok", t, sizeof(t)) == ESP_OK &&
                     nvs_commit(h) == ESP_OK;
            }
            nvs_close(h);
        }
        if (held) xSemaphoreGive(s_tok_mx);
        if (!ok) return false;
    }
    for (int i = 0; i < 12; i++) snprintf(out + 2 * i, 3, "%02x", t[i]);
    return true;
}

/* a new token - only a key-less panel's own (a fleet's comes from its key) */
bool whm_sync_http_token_new(void)
{
    if (kf_have()) return false;
    /* the new token is written in one step - erasing first left a window
       in which a racing first use minted another (review #14) */
    uint8_t t[12];
    esp_fill_random(t, sizeof(t));
    bool held = s_tok_mx &&
                xSemaphoreTake(s_tok_mx, pdMS_TO_TICKS(2000)) == pdTRUE;
    bool ok = false;
    nvs_handle_t h;
    if (nvs_open("sec", NVS_READWRITE, &h) == ESP_OK) {
        ok = nvs_set_blob(h, "http_tok", t, sizeof(t)) == ESP_OK &&
             nvs_commit(h) == ESP_OK;
        nvs_close(h);
    }
    if (held) xSemaphoreGive(s_tok_mx);
    return ok;
}
void whm_sync_secure_set_mode(int m)       /* 0 auto, 1 on, 2 off */
{
    sec_load();
    s_sec_mode = m >= 0 && m <= 2 ? (uint8_t)m : 0;
    s_sec_strict = s_sec_mode == 1;
    nvs_handle_t hh;
    if (nvs_open("sec", NVS_READWRITE, &hh) == ESP_OK) {
        if (s_sec_mode) nvs_set_u8(hh, "strictm", s_sec_mode);
        else nvs_erase_key(hh, "strictm");
        nvs_commit(hh); nvs_close(hh);
    }
}
#define WHM_SEC_MODES 1                    /* (rc9) the harness asks */

_Static_assert(sizeof(whm_cmd_t) == 212,
               "cmd v2 wire format: 212 bytes on every unit");
typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2: Mode A v4 (v1 had no sender, no seal) */
    uint8_t type;           /* 4 = MODE A SESSION */
    uint8_t flags;          /* WHM_PLAY_F_* (sync.h) */
    uint8_t rsv;
    uint32_t seq;
    char from[16];          /* the conductor */
    int64_t start_tsf;      /* the downbeat = the session epoch */
    int64_t start_us;       /* track position at the downbeat (resume) */
    char name[64];
    char sha[64];
} whm_play_t;
_Static_assert(sizeof(whm_play_t) == 172, "play wire v2");
static uint32_t s_play_seen_seq[4];       /* type-4 (from,seq) dedupe */
static char s_play_seen_from[4][16];
static uint8_t s_play_seen_w;

static uint32_t s_cmd_seq;
/* ONE SEQUENCE for every sender task (0.73.3, the review's F23): the
   console, fleet-exec, player and DJ tasks all stamp packets, and a plain
   ++ from two of them can mint the same seq - a receiver's (from, seq)
   dedupe then drops a real STOP as "shot 2 of 3". */
static portMUX_TYPE s_seq_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t next_seq(void)
{
    uint32_t r0 = esp_random() | 1;       /* drawn outside the lock */
    portENTER_CRITICAL(&s_seq_mux);
    if (!s_cmd_seq) s_cmd_seq = r0;
    uint32_t v = ++s_cmd_seq;
    portEXIT_CRITICAL(&s_seq_mux);
    return v;
}
static uint32_t s_cmd_seen_seq[4];
static char s_cmd_seen_from[4][16];

typedef struct {
    uint32_t gen;
    int64_t rx_us;
    uint8_t cells[64];
    bool have;
} edge_store_t;
EXT_RAM_BSS_ATTR static edge_store_t s_edges[8][2];   /* PSRAM (0.74.2) */

typedef struct {
    char name[16];
    char fw[12];
    uint8_t role;
    uint8_t prio;
    int64_t last_us;        /* local esp_timer at receipt */
    float temp_c, rh;
    int64_t v_us;           /* (rc9) its last verified copy, 0 = none */
} peer_t;

typedef enum { SM_OFF = 0, SM_SOFTAP = 1, SM_AUTO = 2 } sync_mode_t;
static sync_mode_t s_smode = SM_OFF;
static uint8_t s_prio = 100;
static char s_anchor_name[16] = "";      /* current winner we follow */
static int64_t s_promote_at = 0;         /* jittered election deadline */
/* (rc7) THE ELECTION WAITS FOR THE NETWORK: was this panel ever on it, and
   when did it last become conductor (its claim must stand before it mints) */
static bool s_net_seen;
static int64_t s_net_since;               /* (rc13) on the network since, 0 off */
static int64_t s_cond_since;
#define ELECT_NET_WAIT_US 60000000LL   /* never on the network: elect anyway */
#define CLAIM_HOLD_US      3000000LL   /* a claim heard by all before a key:
                                          three announces, so one lost on the
                                          air still leaves two */
static whm_sync_role_t s_role = WHM_SYNC_OFF;
bool whm_sync_is_conductor(void)
{
    return s_role == WHM_SYNC_CONDUCTOR;
}
static char s_peer_name[16] = "";
/* (rc12) THE PIN, APART. s_peer_name is the panel this one follows (what
   'sync status' shows), and the election set it to every anchor it took -
   so claim_rank_gt, reading it as the 'sync follow <name>' pin, ranked the
   anchor a member had taken above any other claim. s_pin_name is the pin
   alone: set by 'sync follow <name>' and 'sync join' (and NVS sync_peer at
   boot), cleared by 'sync anchor', 'sync conduct' and 'sync off' */
static char s_pin_name[16] = "";
/* (rc13) A PANEL WITHOUT THE KEY WAITS FOR ITS FLEET'S. The fleet key lives
 * in RAM: an anchor that reboots alone comes back without it. Its members
 * hold the key, so they weigh verified claims alone (rc9, B-4) and do not
 * see its new, unsealed claim; it heard no claim (members do not claim),
 * elected itself and minted a key of its own 3 s later - while their own
 * election ran from its old claim going stale. When it minted before a
 * member's keywrap reached it, and a member claimed before its wrap reached
 * them, each half held a key the other could not check: two anchors, two
 * keys, and nothing healed it (a keyed panel takes a wrap from its own
 * anchor only). One split in 11 reboots on the virtual fleet at rc12; rc11
 * had the same race. Now a panel without the key that hears verified
 * copies (the announce sealed with the fleet key) from approved panels
 * neither claims, nor keeps a claim, nor mints: its fleet elects, that
 * anchor wraps it the key, and the takeover (rc12) gives the anchor back to
 * the higher prio - on the key the fleet had. KWAIT_MAX_US at most: a fleet
 * that never elects (every member at prio 0) is elected for, as before
 * (its members take this panel's wrap when it was their anchor). The copy
 * cannot be checked without the key, so a forger replaying one delays a
 * keyless panel's election by that much, no more. */
#define KWAIT_FRESH_MS  12000u          /* a member's copy comes every 5 s */
#define KWAIT_MAX_US    30000000LL
/* ... and an anchor on the network mints only once it has listened there
   MINT_LISTEN_US - a member's copy comes every 5 s. An election's claim
   comes 3 s or more after the network and stands 3 s before the mint, so
   this holds back 'sync anchor' typed on a panel without the key, alone:
   it claimed at once and minted 3 s later, before it could hear a keyed
   fleet there */
#define MINT_LISTEN_US   6000000LL
/* the receiver writes these two, the announce task reads them: 32 bits, so
   a read is never torn (an ESP32-S3 core reads 64 bits in two loads) - a
   millisecond clock, 0 = none */
static volatile uint32_t s_keyed_heard_ms;  /* such a copy, heard keyless */
static int64_t s_kwait_since;               /* when this panel began to wait */
static bool s_kwait_out;                    /* it waited KWAIT_MAX_US out */
static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000) | 1u; }
static bool keyed_heard(void)
{
    uint32_t h = s_keyed_heard_ms;
    return h && (uint32_t)(ms_now() - h) <= KWAIT_FRESH_MS;
}
/* (rc13) A NEW KEY'S FIRST TICKS DO NOT ELECT: a member that has just taken
   the key weighs verified claims alone, and its anchor's next verified copy
   is up to a tick away - its next tick found no claim, printed 'no anchor
   heard - election in ...' and started a countdown (rc9-rc12: each member
   as it took the key), and one whose countdown was already running elected
   itself in that tick */
#define KEY_SETTLE_MS    2000u
static volatile uint32_t s_key_rx_ms;       /* a keywrap gave this panel a key */
static bool key_settling(void)
{
    uint32_t r = s_key_rx_ms;
    return r && (uint32_t)(ms_now() - r) < KEY_SETTLE_MS;
}
static bool kwait_now(int64_t now)
{
    if (kf_have() || !keyed_heard()) {
        s_kwait_since = 0;
        s_kwait_out = false;
        return false;
    }
    if (!s_kwait_since) {
        s_kwait_since = now;
        ESP_LOGI(TAG, "election held: a keyed fleet is here and this panel "
                 "has no key - waiting for its anchor's keywrap (%lld s at "
                 "most)", (long long)(KWAIT_MAX_US / 1000000));
    }
    if (now - s_kwait_since < KWAIT_MAX_US) return true;
    if (!s_kwait_out) {
        s_kwait_out = true;
        ESP_LOGI(TAG, "no keywrap in %lld s: electing as before",
                 (long long)(KWAIT_MAX_US / 1000000));
    }
    return false;
}

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2 */
    uint8_t type;           /* 11 = walker input */
    uint8_t act;            /* 0 auto,1 left,2 right,3 stop,4 jump */
    uint8_t rsv;
    uint32_t exec_step;
    uint32_t seq;
    char from[16];
    float arg;
} whm_wki_t;
/* v3 (0.74.2): the input names its WINDOW - a receiver used to guess it
   from its own clock (and a show can hold a window open past 600 s) */
typedef struct __attribute__((packed)) {
    whm_wki_t k;
    int64_t anchor;
} whm_wki3_t;
_Static_assert(sizeof(whm_wki_t) == 36 && sizeof(whm_wki3_t) == 44,
               "walk input wire");
_Static_assert(sizeof(whm_wki_t) == 36, "wki wire");

static uint32_t s_wki_seq;
static uint32_t s_wki_seen_seq[4];
static char s_wki_seen_from[4][16];

/* L5 tunnel surface: a TAP sees every fleet-relevant datagram
 * (types 2/7/9) - inbound after the door gate, outbound at every
 * tx site - and INJECT feeds one in through the FRONT DOOR via UDP
 * loopback (full validation, dedupe, and handlers for free; the
 * (from,seq) cmd dedupe is the loop guard). */
static void (*s_tap)(const uint8_t *buf, int len);
static void sync_tap(const void *buf, int len)
{
    const uint8_t *b = (const uint8_t *)buf;
    if (!s_tap || len < 8) return;
    if (b[5] != 2 && b[5] != 7 && b[5] != 9 && b[5] != 10 &&
        b[5] != 11) return;
    s_tap(b, len);
}

void whm_sync_set_tap(void (*cb)(const uint8_t *, int))
{
    s_tap = cb;
}

EXT_RAM_BSS_ATTR static peer_t s_peers[PEER_MAX];      /* PSRAM (0.74.2) */
static uint16_t s_seq = 0;
static int s_sock = -1;

void whm_sync_inject(const uint8_t *buf, int len, bool rebroadcast)
{
    if (len < 8 || len > 512 || s_sock < 0) return;   /* (rc9) was !s_sock,
                                                         256 B: a signed
                                                         line is 284 */
    struct sockaddr_in lo = { 0 };
    lo.sin_family = AF_INET;
    lo.sin_port = htons(7777);
    lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(s_sock, buf, len, 0, (struct sockaddr *)&lo,
           sizeof(lo));                    /* front door, locally */
    if (rebroadcast) {
        struct sockaddr_in dst = { 0 };
        dst.sin_family = AF_INET;
        dst.sin_port = htons(7777);
        dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        sendto(s_sock, buf, len, 0, (struct sockaddr *)&dst,
               sizeof(dst));               /* the bridge role */
    }
}
static volatile bool s_wall_applied = false;
static int64_t s_last_cond_us = 0;

static void my_name(char *out, size_t n)
{
    out[0] = 0;
    whm_settings_get_str("node", out, n);
    if (!out[0]) strlcpy(out, "whm", n);
}

static void mdns_role_update(void);
static void election_tick(void);
static bool net_up(void);              /* (rc13) the mint's listen */

static const char *leader_word(void)
{
    return s_smode == SM_AUTO ? "anchor" : "conductor";
}

void whm_sync_status_brief(char *mode16, char *role16,
                           uint8_t *prio, char *anchor16)
{
    strlcpy(mode16, s_smode == SM_AUTO ? "auto" :
                    s_smode == SM_SOFTAP ? "softap" : "off", 16);
    strlcpy(role16, s_role == WHM_SYNC_CONDUCTOR ? leader_word() :
                    s_role == WHM_SYNC_MEMBER ? "member" : "off",
            16);
    *prio = s_prio;
    /* (rc7) the conductor names itself, as 'sync' does: 'sync anchor'
       clears the name it heard, and status said 'anchor -' */
    if (s_role == WHM_SYNC_CONDUCTOR) my_name(anchor16, 16);
    else strlcpy(anchor16, s_anchor_name[0] ? s_anchor_name : "-", 16);
}

int whm_sync_peer_iter(int i, char n16[16], char f12[12],
                       uint32_t *age_ms, uint8_t *role)
{
    int64_t now2 = esp_timer_get_time();
    int seen = 0;
    for (int k = 0; k < PEER_MAX; k++) {
        if (!s_peers[k].name[0]) continue;
        if (now2 - s_peers[k].last_us > 30000000LL) continue;
        if (seen++ == i) {
            strlcpy(n16, s_peers[k].name, 16);
            /* (rc7) the whole version the announce carries (11): 8 cut
               "0.74.2-rc6" to "0.74.2-" and status called it different */
            strlcpy(f12, s_peers[k].fw, 12);
            *age_ms = (uint32_t)((now2 - s_peers[k].last_us)
                                 / 1000);
            *role = s_peers[k].role;
            return 1;
        }
    }
    return 0;
}

const char *whm_sync_peer_fw(const char *name)
{
    int64_t now2 = esp_timer_get_time();
    for (int i = 0; i < PEER_MAX; i++)
        if (s_peers[i].name[0] &&
            strcasecmp(s_peers[i].name, name) == 0 &&
            now2 - s_peers[i].last_us < 30000000LL)
            return s_peers[i].fw;
    return NULL;
}

static const char *role_name(uint8_t r)
{
    if (r & 0x80) return "anchor";     /* elections-mode leader:
                                          the peer's own dialect
                                          travels in bit7 */
    return r == WHM_SYNC_CONDUCTOR ? leader_word()
         : r == WHM_SYNC_MEMBER ? "member" : "off";
}

/* --------------------------------------------------------------- announce */

static void fill_announce(whm_ann_t *p)
{
    memset(p, 0, sizeof(*p));
    memcpy(p->magic, "WHML", 4);
    p->ver = 1;
    p->type = 1;
    p->role = (uint8_t)s_role |
              ((s_role == WHM_SYNC_CONDUCTOR &&
                s_smode == SM_AUTO) ? 0x80 : 0);
    /* bit7 = elections-mode leader: peers print "anchor" not
       "conductor". Low bits stay wire-compat. */
    p->rsv = s_prio;                     /* election weight (wire-compat) */
    p->seq = s_seq++;
    my_name(p->name, sizeof(p->name));
    strlcpy(p->fw, WHM_VERSION_STR, sizeof(p->fw));

    struct timeval tv;
    gettimeofday(&tv, NULL);
    p->epoch_us = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
    p->tsf_us = whm_wifi_tsf_now();
    /* THE FLEET SKY CLOCK (0.74.1): the leader's sky is set from the very
       pair it announces, so every member computes the same offset from the
       same packet (whm_ui_sky_offset, sticky to whole seconds) */
    if (s_role == WHM_SYNC_CONDUCTOR && p->tsf_us > 0 &&
        p->epoch_us >= 1735689600LL * 1000000LL)
        whm_ui_sky_offset(p->epoch_us - p->tsf_us);
    float t = 0, rh = 0;
    if (whm_sensors_read_th(&t, &rh) == ESP_OK) {
        p->temp_c = t;
        p->rh = rh;
    }
}

/* ONE-WAY DELAY, measured (0.74.2): the TSF is the BSS's own clock, the
   same on every panel, so a datagram stamped with its send TSF tells its
   receiver the one-way delay exactly. Fleet lines (the signing nonce is
   the send TSF) and walker keyframes (their tsf) are sampled - the FIRST
   copy of each only, which is the unicast one - into a 32-deep ring.
   'walk lat' and 'sync' print it; the verified announce copy carries its
   p95 to the fleet, where it sets the adaptive fleet lead. */
static struct { uint16_t q[32]; uint8_t i, n; } s_owd;    /* 0.1 ms */
static portMUX_TYPE s_owd_mux = portMUX_INITIALIZER_UNLOCKED;
static void owd_note(int64_t sent_tsf)                        /* rx task */
{
    int64_t now = whm_wifi_tsf_now();
    if (sent_tsf <= 0 || now <= 0) return;
    int64_t d = now - sent_tsf;
    if (d < 0 || d > 2000000) return;      /* a clock step, not a delay */
    portENTER_CRITICAL(&s_owd_mux);
    s_owd.q[s_owd.i] = (uint16_t)(d / 100);
    s_owd.i = (uint8_t)((s_owd.i + 1) & 31);
    if (s_owd.n < 32) s_owd.n++;
    portEXIT_CRITICAL(&s_owd_mux);
}
static void owd_stats(uint16_t *med, uint16_t *p95, uint16_t *mx,
                      uint8_t *n)                  /* 0.1 ms units */
{
    uint16_t v[32];
    portENTER_CRITICAL(&s_owd_mux);
    uint8_t m = s_owd.n;
    memcpy(v, s_owd.q, sizeof(v));
    portEXIT_CRITICAL(&s_owd_mux);
    for (int i = 1; i < m; i++)
        for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
            uint16_t t9 = v[j]; v[j] = v[j - 1]; v[j - 1] = t9;
        }
    *n = m;
    *med = m ? v[m / 2] : 0;
    *p95 = m ? v[(m * 95) / 100] : 0;
    *mx = m ? v[m - 1] : 0;
}
void whm_sync_owd_stats(uint16_t *med_q, uint16_t *p95_q, uint16_t *max_q,
                        uint8_t *n)
{
    owd_stats(med_q, p95_q, max_q, n);
}

static bool tx_dgram(const void *b, int n, uint32_t ip);
static bool tx_once(const void *b, int n, uint32_t ip);
/* THE FAST PATH (0.74.2, the owner: "use unicast to push the state change
   to all of our peers when timing is critical"): a timing-critical
   datagram goes to every known peer by unicast - at the link rate, ACKed
   and retried by the MAC, at once (power save is off on every panel) -
   and by broadcast `bcast` times, the net under a peer the table does not
   hold yet (booting, off the subnet); with no peer known it is broadcast
   anyway. 0.74.1 sent these as bursts of three broadcasts, which the AP
   held, all together, for its next DTIM beacon (up to ~307 ms on the
   owner's AP). Every type sent this way is deduped by (from, seq) or is
   idempotent at its step, so a late broadcast copy of a unicast one is
   free. */
/* ONE TRY EACH (0.74.2, the 0.74.2 review's #3): the walker's keyframes
   and WORLD go out from the render task, and tx_dgram's ENOMEM backoff
   (40 x 500 us) held it ~20 ms per datagram whenever a destination could
   not be resolved - one bare announce from an unused address was enough.
   The fast path is best effort by design: the broadcast net and the next
   keyframe/WORLD cover a dropped copy. */
static int upeer_ips(uint32_t *out, int max);
/* FRESH COPIES ONLY (0.74.2 review #11): the tag binds a verified copy to
   its sender's address, not to a time - a recorded copy replayed from that
   address kept a departed panel's unicast entry and its old p95 alive, and
   could pin a low p95 that shortens the lead. A copy moves a name only if
   its TSF is within 2 s of mine and newer than the last copy taken from
   that name; a timeline that restarted (an AP reboot) starts over. The
   receive task alone calls this. */
static uint32_t s_ann_stale;
/* (rc8, the rc7 audit's M-7) why a copy was not fresh, for the log line:
   1 no shared clock, 2 more than 2 s off ours, 3 not after the last copy */
typedef struct { int why; int64_t tsf, now, last; } ann_why_t;
static bool ann_fresh(const char *nm, int64_t tsf, ann_why_t *w)
{
    EXT_RAM_BSS_ATTR static struct { char nm[16]; int64_t tsf; } vf[PEER_MAX];
    int64_t now = whm_wifi_tsf_now();
    w->tsf = tsf; w->now = now; w->last = 0;
    if (now <= 0 || tsf <= 0) { w->why = 1; return false; }  /* no shared clock */
    int64_t d = tsf - now;
    if (d > 2000000 || d < -2000000) { w->why = 2; return false; }
    int slot = -1, empty = -1, oldest = 0;
    for (int i = 0; i < PEER_MAX; i++) {
        if (vf[i].nm[0] && strncmp(vf[i].nm, nm, sizeof(vf[i].nm)) == 0) {
            slot = i;
            break;
        }
        if (!vf[i].nm[0] && empty < 0) empty = i;
        if (vf[i].tsf < vf[oldest].tsf) oldest = i;
    }
    if (slot >= 0) {
        int64_t last = vf[slot].tsf;
        bool same_line = last - now <= 10000000 && now - last <= 10000000;
        w->last = last;
        if (same_line && tsf <= last) { w->why = 3; return false; }  /* a replay */
    } else {
        slot = empty >= 0 ? empty : oldest;
        memcpy(vf[slot].nm, nm, sizeof(vf[slot].nm));
    }
    vf[slot].tsf = tsf;
    return true;
}

/* (0.76.0-rc16) ONE ACCESS POINT FOR THE FLEET. The show clock is the TSF
 * of the access point a panel is on. Panels on two radios of one network
 * (a mesh, an extender) hold one fleet key and two clocks: until rc16 each
 * dropped the other's verified announces as stale (ann_fresh: more than 2 s
 * from its own clock), saw no claim, and each radio's panels elected their
 * own anchor - the owner's split, 2026-12-08: One alone, Three the anchor
 * of Two, 310 s apart, and no reboot healed it. Now every verified copy
 * says the radio its panel is on (whm_annx_t.ap16), and:
 *  - a copy from another radio is kept apart ("elsewhere"): its claim, its
 *    wall clock and its delays are still not used - they are on a clock
 *    that is not this panel's - whatever its TSF happens to read;
 *  - THE BEST-RANKED PANEL STAYS, THE REST COME TO IT. Rank is the
 *    election's (a 'sync follow' pin, then prio, then name). A panel whose
 *    best-ranked verified panel - of itself, the panels on its own radio,
 *    and those elsewhere - is elsewhere moves to that panel's radio
 *    (whm_wifi_move_to: a scan, a pinned join) once that has held
 *    ELSE_HOLD_MS over three copies. On it, the election is the one there
 *    always was. A panel that does not hear that radio stays and says so,
 *    and asks again after a back-off (60 s, doubling to 10 min).
 * A copy from elsewhere cannot be checked for freshness against this
 * panel's clock; it is checked against its own: its TSF must advance from
 * copy to copy as this panel's timer does (2 s), so one recorded copy
 * replayed does not make three. A recorded run replayed in step would - and
 * move a panel to a radio of its own network that it hears, no further.
 * The receive task alone writes this; 'sync status' reads it as it reads
 * the peers. */
#define ELSE_FRESH_MS    15000u
#define ELSE_HOLD_MS     10000u
#define ELSE_HERE_MS     30000u        /* a panel on this radio counts so long */
#define MOVE_BACKOFF_MS  60000u
#define MOVE_BACKOFF_MAX 600000u
typedef struct {
    char nm[17];
    uint8_t prio, n;
    uint16_t ap;
    uint32_t first_ms, last_ms;
    int32_t d_ms;                      /* its clock from ours, ms (clamped) */
    int64_t base_tsf, base_us, last_tsf;
} else_t;
EXT_RAM_BSS_ATTR static else_t s_else[PEER_MAX];
static uint32_t s_move_ms, s_move_try;  /* the last move asked, and how many */
static char s_move_to[17];              /* ... toward whom */

static void else_forget(const char *nm)
{
    for (int i = 0; i < PEER_MAX; i++)
        if (s_else[i].nm[0] && strncmp(s_else[i].nm, nm, 16) == 0)
            memset(&s_else[i], 0, sizeof(s_else[i]));
}

static bool else_fresh(const else_t *e, uint32_t nowm)
{
    return e->nm[0] && (uint32_t)(nowm - e->last_ms) <= ELSE_FRESH_MS;
}

static void else_note(const char *nm, uint8_t prio, uint16_t ap, int64_t tsf)
{
    uint32_t nowm = ms_now();
    int64_t now = esp_timer_get_time();
    int slot = -1, old = 0;
    for (int i = 0; i < PEER_MAX; i++) {
        if (s_else[i].nm[0] && strncmp(s_else[i].nm, nm, 16) == 0) { slot = i; break; }
        if (!s_else[i].nm[0] ||
            (s_else[old].nm[0] && (int32_t)(s_else[i].last_ms - s_else[old].last_ms) < 0))
            old = i;
    }
    else_t *e = &s_else[slot >= 0 ? slot : old];
    int64_t mine = whm_wifi_tsf_now();
    int64_t d = mine > 0 ? (tsf - mine) / 1000 : 0;
    if (d > INT32_MAX) d = INT32_MAX;
    if (d < INT32_MIN) d = INT32_MIN;
    bool run = slot >= 0 && e->ap == ap && else_fresh(e, nowm) && tsf > e->last_tsf;
    if (run) {
        int64_t skew = (tsf - e->base_tsf) - (now - e->base_us);
        run = skew < 2000000 && skew > -2000000;
    }
    if (!run) {                        /* a new line of copies */
        memset(e, 0, sizeof(*e));
        size_t nl = strnlen(nm, 16);
        memcpy(e->nm, nm, nl);
        e->ap = ap;
        e->base_tsf = tsf;
        e->base_us = now;
        e->first_ms = nowm;
    }
    if (e->n < 250) e->n++;
    e->prio = prio;
    e->last_ms = nowm;
    e->last_tsf = tsf;
    e->d_ms = (int32_t)d;
}

static bool claim_rank_gt(uint8_t ap, const char *an, uint8_t bp, const char *bn);

/* the best-ranked panel this one has verified is elsewhere: go to it */
static void else_decide(void)
{
    if (s_smode != SM_AUTO || !whm_wifi_is_sta() || !whm_wifi_connected()) return;
    uint16_t here = whm_wifi_ap16();
    if (!here) return;
    uint32_t nowm = ms_now();
    int64_t now = esp_timer_get_time();
    char me[16];
    my_name(me, sizeof(me));
    uint8_t bp = s_prio;
    char bn[17];
    strlcpy(bn, me, sizeof(bn));
    const else_t *best = NULL;
    bool any = false;
    for (int i = 0; i < PEER_MAX; i++) {           /* the panels on this radio */
        if (!s_peers[i].name[0] || !s_peers[i].v_us ||
            now - s_peers[i].v_us > (int64_t)ELSE_HERE_MS * 1000)
            continue;
        if (claim_rank_gt(s_peers[i].prio, s_peers[i].name, bp, bn)) {
            bp = s_peers[i].prio;
            strlcpy(bn, s_peers[i].name, sizeof(bn));
        }
    }
    for (int i = 0; i < PEER_MAX; i++) {           /* and those elsewhere */
        const else_t *e = &s_else[i];
        if (!else_fresh(e, nowm)) continue;
        any = true;
        if (e->n < 3 || (uint32_t)(e->last_ms - e->first_ms) < ELSE_HOLD_MS) continue;
        if (claim_rank_gt(e->prio, e->nm, bp, bn)) {
            bp = e->prio;
            strlcpy(bn, e->nm, sizeof(bn));
            best = e;
        }
    }
    if (!any) { s_move_try = 0; return; }           /* one radio: nothing owed */
    if (!best) return;
    uint32_t back = MOVE_BACKOFF_MS;
    for (uint32_t k = 1; k < s_move_try && back < MOVE_BACKOFF_MAX; k++) back *= 2;
    if (back > MOVE_BACKOFF_MAX) back = MOVE_BACKOFF_MAX;
    if (s_move_try && (uint32_t)(nowm - s_move_ms) < back) return;
    if (!whm_wifi_move_to(best->ap)) return;
    s_move_ms = nowm;
    s_move_try++;
    strlcpy(s_move_to, best->nm, sizeof(s_move_to));
    whm_ltsf("FLEET: '%s' (prio %u) is on access point ..:%02x:%02x, this panel on "
             "..:%02x:%02x - one fleet, one access point: moving there (try %lu)\n",
             best->nm, (unsigned)best->prio, (unsigned)(best->ap >> 8),
             (unsigned)(best->ap & 255), (unsigned)(here >> 8), (unsigned)(here & 255),
             (unsigned long)s_move_try);
}

static void send_fast(const uint8_t *b, int n, int bcast)
{
    uint32_t ip[PEER_MAX];
    int np = upeer_ips(ip, PEER_MAX);
    for (int i = 0; i < np; i++) tx_once(b, n, ip[i]);
    if (!np && bcast < 1) bcast = 1;
    for (int i = 0; i < bcast; i++)
        tx_once(b, n, htonl(INADDR_BROADCAST));
}

static void announce_task(void *arg)
{
    (void)arg;
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    uint32_t tick = 0;
    whm_sync_role_t was = WHM_SYNC_OFF;
    for (;;) {
        election_tick();
        if (s_role == WHM_SYNC_CONDUCTOR && was != WHM_SYNC_CONDUCTOR)
            s_cond_since = esp_timer_get_time();   /* (rc7) the claim's start */
        was = s_role;
        bool due = (s_role == WHM_SYNC_CONDUCTOR) || (tick % 5 == 0);
        if (s_role != WHM_SYNC_OFF && s_sock >= 0 && due) {
            whm_ann_t p;
            fill_announce(&p);
            sendto(s_sock, &p, sizeof(p), 0,
                   (struct sockaddr *)&dst, sizeof(dst));
        sync_tap((const uint8_t *)&p, (int)sizeof(p));
            uint32_t me_ip = 0, me_mk = 0;
            if (kf_have() && whm_wifi_ip4(&me_ip, &me_mk) == ESP_OK &&
                me_ip) {                   /* the verified copy (0.74.2) */
                uint8_t vb[ANNV_LEN + 16];
                whm_annx_t vx = { 0 };
                uint16_t md, p95, mx2; uint8_t nn;
                owd_stats(&md, &p95, &mx2, &nn);
                vx.owd_p95_q = nn < 8 ? 0 : p95;   /* too few to stand on */
                vx.ap16 = whm_wifi_ap16();         /* (rc16) */
                memcpy(vb, &p, sizeof(p));
                memcpy(vb + sizeof(p), &vx, sizeof(vx));
                if (ann_tag(vb, ANNV_LEN, me_ip, vb + ANNV_LEN))
                    sendto(s_sock, vb, sizeof(vb), 0,
                           (struct sockaddr *)&dst, sizeof(dst));
            }
            if (tick % 3 == 0) {          /* IDENT rides along */
                /* (rc9) SIGNED: the 88 B IDENT, then its Ed25519
                   signature by this panel's own key - what binds the
                   exchange key to the identity (crypto_id.c). Signed once
                   per name, not every send (2.2 KB of stack: this task's
                   gate figure; the name changes at a console) */
                static uint8_t idt[sizeof(whm_idt_t) + 64];
                static char idt_nm[16];
                char nm[16];
                my_name(nm, sizeof(nm));
                if (!idt[0] || strncmp(idt_nm, nm, sizeof(idt_nm))) {
                    whm_idt_t id = { .magic = { 'W','H','M','L' },
                                     .ver = 2, .type = 13 };
                    strlcpy(id.name, nm, sizeof(id.name));
                    memcpy(id.pk, whm_id_pk(), 32);
                    memcpy(id.xpk, whm_id_xpk(), 32);
                    memcpy(idt, &id, sizeof(id));
                    whm_id_sign(idt, sizeof(id), idt + sizeof(id));
                    strlcpy(idt_nm, nm, sizeof(idt_nm));
                }
                sendto(s_sock, idt, sizeof(idt), 0,
                       (struct sockaddr *)&dst, sizeof(dst));
            }
            if (s_role == WHM_SYNC_CONDUCTOR) {
                /* (rc7) a new anchor mints only once its claim has stood
                   CLAIM_HOLD_US (3 s - three announces; a rival hears one
                   and steps down within its next 1 s election tick): two
                   panels that elected in the same second step one down
                   before either mints, instead of splitting the fleet
                   between two keys */
                int64_t nw0 = esp_timer_get_time();
                if (!kf_have() && nw0 - s_cond_since >= CLAIM_HOLD_US &&
                    (!keyed_heard() || s_kwait_out) &&   /* (rc13) and no
                                         keyed fleet heard - or waited out */
                    (!net_up() || (s_net_since &&
                                   nw0 - s_net_since >= MINT_LISTEN_US))) {
                    uint8_t nk[32];
                    esp_fill_random(nk, 32);
                    kf_set(nk);
                    crypto_wipe(nk, 32);
                    whm_ltsf("SEAL: fleet key minted (anchor)\n");
                }
                /* (rc8) THE WRAPS WAIT FOR THE KEY. An anchor that comes to
                   the role with no key has none until its mint hold is over
                   (rc7: 3-4 s into its claim), and the wraps sent meanwhile
                   carried s_kf as it stood - all zeros after a boot. A member
                   without a key takes a wrap from any panel, and one whose
                   anchor this already is takes its anchor's: they sealed with
                   the zero key until the real one came ("fleet key received",
                   then "updated"; the harness's boot-same showed it, an
                   announce copy failing its tag in between). Now: no key, no
                   wrap. */
                /* (rc9) wraps go to APPROVED pins only (whm_pinx_get: an
                   approved name with an exchange key - crypto_id.c); a
                   rekey ('keys forget', 'secure rekey') sends a round at
                   once instead of at the next third tick */
                uint8_t wk[32];
                bool now_w = s_wrap_now;
                if ((tick % 3 == 1 || now_w) && kf_get(wk)) {
                    s_wrap_now = false;              /* wraps ride along */
                    for (int pi = 0; ; pi++) {
                        char pn[16]; char pf[12]; uint32_t ag;
                        uint8_t prole2;
                        if (!whm_sync_peer_iter(pi, pn, pf, &ag,
                                                &prole2)) break;
                        uint8_t pxpk[32];
                        if (!whm_pinx_get(pn, pxpk)) continue;
                        whm_kwrap_t w = { .magic = {'W','H','M',
                                          'L'}, .ver = 2,
                                          .type = 14 };
                        strlcpy(w.from, whm_sync_node_name(),
                                sizeof(w.from));
                        strlcpy(w.to, pn, sizeof(w.to));
                        esp_fill_random(w.nonce, 24);
                        uint8_t kp[32];
                        whm_id_xshared(pxpk, kp);
                        crypto_aead_lock(w.ct, w.mac, kp,
                                         w.nonce, NULL, 0,
                                         wk, 32);
                        crypto_wipe(kp, 32);
                        sendto(s_sock, &w, sizeof(w), 0,
                               (struct sockaddr *)&dst,
                               sizeof(dst));
                    }
                    crypto_wipe(wk, 32);
                }
            }
        }
        tick++;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* ----------------------------------------------------------------- recv */

/* (rc9, B-4) THE CLAIMS A KEY CAN CHECK. A bare announce is anyone's: one
   naming itself "One", role anchor, prio 255, made every member follow a
   panel that was not there (and an anchor step down), and its epoch set
   every member's wall clock. A panel holding the fleet key now takes the
   election's claims, a peer's version and the wall clock from VERIFIED
   copies (sealed over the announce and its sender's address) alone: a bare
   announce still adds a name the table has not heard - a panel without the
   key must be heard to get its keywrap - but it changes nothing a verified
   copy spoke for in the last 20 s, and it never pushes such an entry out of
   the table. Without a key nothing can be checked: bare announces, as
   before (a booting fleet elects that way). The receive task's alone. */
#define PEER_VFRESH_US 20000000LL
static bool peer_vfresh(int i, int64_t now)
{
    return s_peers[i].v_us && now - s_peers[i].v_us < PEER_VFRESH_US;
}
static void note_peer(const whm_ann_t *p, bool ver)
{
    int64_t now = esp_timer_get_time();
    bool keyed = kf_have();
    int slot = -1, oldest = -1;
    for (int i = 0; i < PEER_MAX; i++) {
        if (s_peers[i].name[0] &&
            strncmp(s_peers[i].name, p->name, sizeof(p->name)) == 0) {
            slot = i;
            break;
        }
    }
    if (slot >= 0 && !ver && keyed && peer_vfresh(slot, now))
        return;                            /* its verified copy speaks */
    if (slot < 0) {
        for (int i = 0; i < PEER_MAX && slot < 0; i++)
            if (!s_peers[i].name[0]) slot = i;
        for (int i = 0; slot < 0 && i < PEER_MAX; i++) {
            if (!ver && keyed && peer_vfresh(i, now)) continue;
            if (oldest < 0 || s_peers[i].last_us < s_peers[oldest].last_us)
                oldest = i;
        }
        if (slot < 0) slot = oldest;
        if (slot < 0) return;              /* full of verified panels */
        memset(&s_peers[slot], 0, sizeof(s_peers[slot]));
    }
    /* (rc9) bounded copies: a wire name of 16 or a version of 12 has no
       NUL, and strlcpy read on past it to find one */
    size_t nl = strnlen(p->name, sizeof(p->name) - 1);
    memcpy(s_peers[slot].name, p->name, nl);
    s_peers[slot].name[nl] = 0;
    size_t fl = strnlen(p->fw, sizeof(p->fw) - 1);
    memcpy(s_peers[slot].fw, p->fw, fl);
    s_peers[slot].fw[fl] = 0;
    s_peers[slot].role = p->role;
    s_peers[slot].prio = p->rsv;
    s_peers[slot].last_us = now;
    s_peers[slot].temp_c = p->temp_c;
    s_peers[slot].rh = p->rh;
    if (ver) s_peers[slot].v_us = now;
}

static void maybe_take_wall_clock(const whm_ann_t *p, bool ver)
{
    if (!ver && kf_have()) return;         /* (rc9, B-4): see note_peer */
    /* (rc9) the role's low bits: an elected anchor's announce carries bit 7
       (the "anchor" label, fill_announce), and until rc9 this compared the
       whole byte - so no member ever took an elected anchor's sky clock or
       wall clock from it, only a SoftAP conductor's (read while writing
       rc9's verified-copy rule; each panel used its own clock instead) */
    if (s_role != WHM_SYNC_MEMBER ||
        (p->role & 0x7F) != WHM_SYNC_CONDUCTOR) return;
    if (s_smode == SM_AUTO && s_anchor_name[0] &&
        strncmp(p->name, s_anchor_name, sizeof(s_anchor_name)) != 0) {
        return;                            /* only the elected anchor */
    }
    s_last_cond_us = esp_timer_get_time();
    /* the fleet sky clock follows the anchor whether or not SNTP has set
       our own wall clock (0.74.1): the walker's world needs ONE time */
    if (p->tsf_us > 0 && p->epoch_us >= 1735689600LL * 1000000LL)
        whm_ui_sky_offset(p->epoch_us - p->tsf_us);
    if (whm_timesync_state() == WHM_TS_SYNCED) return;  /* SNTP outranks */
    if (p->epoch_us < 1735689600LL * 1000000LL) return; /* pre-2025: junk */

    int64_t our_tsf = whm_wifi_tsf_now();
    if (our_tsf <= 0 || p->tsf_us <= 0) return;
    int64_t epoch_now = p->epoch_us + (our_tsf - p->tsf_us);

    struct timeval cur;
    gettimeofday(&cur, NULL);
    int64_t cur_us = (int64_t)cur.tv_sec * 1000000LL + cur.tv_usec;
    if (llabs(cur_us - epoch_now) < 100000) return;     /* within 100ms */

    struct timeval tv = {
        .tv_sec = (time_t)(epoch_now / 1000000LL),
        .tv_usec = (suseconds_t)(epoch_now % 1000000LL),
    };
    settimeofday(&tv, NULL);
    whm_timesync_rtc_write_now();
    if (!s_wall_applied) {
        s_wall_applied = true;
        ESP_LOGI(TAG, "wall clock taken from %s '%.16s' (via shared TSF)",
                 leader_word(), p->name);
    }
}

/* ---- the unicast peer table (sync.h) ----------------------------------
   Broadcast on the owner's AP is held for the DTIM beacon (~307 ms), sent
   at the basic rate, never ACKed or retried: 10-30 fragments per live
   frame that way is fragile and eats airtime. Panels run with power save
   off, so a unicast frame reaches them at once, at the link rate, with
   MAC retries. */
EXT_RAM_BSS_ATTR static struct { char name[16]; uint32_t ip;
                int64_t last_us; bool ver; uint16_t owd_q; int64_t owd_us; }
                s_up[PEER_MAX];                   /* PSRAM (0.74.2) */
                /* owd_q: the peer's own p95 one-way delay of fast-path
                   datagrams, 0.1 ms units, from its verified copy at
                   owd_us (0 = never reported) */
static portMUX_TYPE s_up_mux = portMUX_INITIALIZER_UNLOCKED;

/* THE VERIFIED COPY (0.74.2, 0.74.1 review #3): an unsealed announce from
   .99 naming itself "Two" moved Two's entry to .99 - one packet a second
   took a real panel off the unicast fan-out. Every keyed 0.74.2 panel now
   sends, beside its announce, a copy sealed with the fleet key over the
   announce AND the IPv4 it sends from (never on the wire: the receiver
   puts in the source address it saw). A replay from another address fails
   the tag. A verified note moves a name; an unverified one (an unsealed
   announce, a tag-only beacon, any 0.74.1 peer) only refreshes the entry
   at its own address, adds a new name, or keeps a second address beside
   an unverified name until one expires - it never moves or evicts a
   verified entry. */
#define WHM_ANN_VERIFIED 1
static bool ann_tag(const uint8_t *p, int n, uint32_t ip, uint8_t tag[16])
{                                          /* false: no key, no tag */
    uint8_t k[32];
    if (!kf_get(k)) return false;
    crypto_blake2b_ctx c;
    crypto_blake2b_keyed_init(&c, 16, k, 32);   /* copies the key in */
    crypto_wipe(k, 32);
    crypto_blake2b_update(&c, p, (size_t)n);
    crypto_blake2b_update(&c, (const uint8_t *)&ip, 4);
    crypto_blake2b_final(&c, tag);              /* wipes c */
    return true;
}

static void upeer_note(const char *name, uint32_t ip, bool ver,
                       uint16_t owd_q)                    /* rx task */
{
    uint32_t me = 0, mask = 0;
    if (whm_wifi_ip4(&me, &mask) != ESP_OK || !me || !mask) return;
    uint32_t h = ntohl(ip), hm = ntohl(me), hk = ntohl(mask);
    if (ip == me || (h & hk) != (hm & hk) || !(h & ~hk) ||
        (h & ~hk) == ~hk) return;          /* off-subnet, net or bcast */
    char nm[16];
    size_t nl = strnlen(name, 15);         /* 16-char wire names: no NUL */
    memcpy(nm, name, nl);
    nm[nl] = 0;
    if (!nm[0]) return;
    int64_t now = esp_timer_get_time();
    const int64_t ttl = WHM_SYNC_UPEER_TTL_MS * 1000LL;
    portENTER_CRITICAL(&s_up_mux);
    int exact = -1, vname = -1, nsame = 0, oldsame = -1, atip = -1;
    for (int i = 0; i < PEER_MAX; i++) {
        if (s_up[i].name[0] && now - s_up[i].last_us >= ttl)
            s_up[i].name[0] = 0;               /* expired */
        if (!s_up[i].name[0]) continue;
        bool same = !strncmp(s_up[i].name, nm, 16);
        if (same && s_up[i].ip == ip) { exact = i; continue; }
        if (same) {
            nsame++;
            if (s_up[i].ver) vname = i;
            if (oldsame < 0 || s_up[i].last_us < s_up[oldsame].last_us)
                oldsame = i;
        } else if (s_up[i].ip == ip) {
            atip = i;
        }
    }
    int slot = exact;
    if (ver) {
        /* the truth: this name lives here and nowhere else, and nothing
           else lives at this address */
        for (int i = 0; i < PEER_MAX; i++)
            if (i != exact && s_up[i].name[0] &&
                (!strncmp(s_up[i].name, nm, 16) || s_up[i].ip == ip))
                s_up[i].name[0] = 0;
    } else if (exact < 0) {
        if (vname >= 0) goto out;          /* a verified name never moves */
        if (atip >= 0) {
            if (s_up[atip].ver) goto out;  /* ...nor loses its address */
            slot = atip;                   /* an unverified rename */
        } else if (nsame >= 2) {
            slot = oldsame;                /* at most two addresses a name */
        }
    }
    if (slot < 0) {                        /* a free entry, else the oldest */
        int oldest = -1;                   /* unverified one */
        for (int i = 0; i < PEER_MAX && slot < 0; i++)
            if (!s_up[i].name[0]) slot = i;
        for (int i = 0; slot < 0 && i < PEER_MAX; i++)
            if (!s_up[i].ver && (oldest < 0 ||
                                 s_up[i].last_us < s_up[oldest].last_us))
                oldest = i;
        if (slot < 0) slot = oldest;
        if (slot < 0 && ver) {             /* all verified: the oldest */
            for (int i = 0; i < PEER_MAX; i++)
                if (slot < 0 || s_up[i].last_us < s_up[slot].last_us)
                    slot = i;
        }
        if (slot < 0) goto out;            /* full of verified panels */
        s_up[slot].ver = false;
    }
    if (slot != exact || s_up[slot].ip != ip) {   /* a new entry */
        s_up[slot].owd_q = 0;
        s_up[slot].owd_us = 0;
    }
    strlcpy(s_up[slot].name, nm, sizeof(s_up[slot].name));
    s_up[slot].ip = ip;
    s_up[slot].last_us = now;
    if (ver) {
        s_up[slot].ver = true;
        s_up[slot].owd_q = owd_q;
        s_up[slot].owd_us = now;
    }
out:
    portEXIT_CRITICAL(&s_up_mux);
}

int whm_sync_upeers(whm_sync_upeer_t *out, int max)
{
    int64_t now = esp_timer_get_time();
    int n = 0;
    portENTER_CRITICAL(&s_up_mux);
    for (int i = 0; i < PEER_MAX && n < max; i++) {
        if (!s_up[i].name[0] ||
            now - s_up[i].last_us >= WHM_SYNC_UPEER_TTL_MS * 1000LL) continue;
        memcpy(out[n].name, s_up[i].name, sizeof(out[n].name));
        out[n].ip = s_up[i].ip;
        out[n].age_ms = (uint32_t)((now - s_up[i].last_us) / 1000);
        n++;
    }
    portEXIT_CRITICAL(&s_up_mux);
    return n;
}
/* the fresh peers' addresses only (0.74.2): 4 B a peer on the caller's
   stack, not 24 - the fleet line's send runs on 4 KB console stacks */
static int upeer_ips(uint32_t *out, int max)
{
    int64_t now = esp_timer_get_time();
    int n = 0;
    portENTER_CRITICAL(&s_up_mux);
    for (int i = 0; i < PEER_MAX && n < max; i++) {
        if (!s_up[i].name[0] ||
            now - s_up[i].last_us >= WHM_SYNC_UPEER_TTL_MS * 1000LL) continue;
        out[n++] = s_up[i].ip;
    }
    portEXIT_CRITICAL(&s_up_mux);
    return n;
}

/* (rc6) one fresh peer's address by its name, 0 if the table has none */
static uint32_t upeer_ip_named(const char *nm)
{
    int64_t now = esp_timer_get_time();
    uint32_t ip = 0;
    portENTER_CRITICAL(&s_up_mux);
    for (int i = 0; i < PEER_MAX; i++)
        if (s_up[i].name[0] && !strncasecmp(s_up[i].name, nm, 16) &&
            now - s_up[i].last_us < WHM_SYNC_UPEER_TTL_MS * 1000LL)
            ip = s_up[i].ip;
    portEXIT_CRITICAL(&s_up_mux);
    return ip;
}

/* one datagram; ENOMEM (8 static Wi-Fi TX buffers, lwIP pbufs) backs off
   and retries instead of losing it (#18) */
#define LIVE_TX_TRIES      40
#define LIVE_TX_BACKOFF_US 500
static bool tx_dgram(const void *b, int n, uint32_t ip)
{
    struct sockaddr_in d = { .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT), .sin_addr.s_addr = ip };
    for (int a = 0; a < LIVE_TX_TRIES; a++) {
        int r = sendto(s_sock, b, n, 0, (struct sockaddr *)&d, sizeof(d));
        if (r == n) return true;
        if (errno != ENOMEM) return false;
        whm_nap_us(LIVE_TX_BACKOFF_US);     /* blocks, never spins (#9) */
    }
    return false;
}
static bool tx_once(const void *b, int n, uint32_t ip)
{
    struct sockaddr_in d = { .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT), .sin_addr.s_addr = ip };
    return sendto(s_sock, b, n, 0, (struct sockaddr *)&d, sizeof(d)) == n;
}

int whm_sync_sendto_peers(const void *buf, int len)
{
    if (s_sock < 0) return -1;
    uint32_t ip[PEER_MAX];
    int np = upeer_ips(ip, PEER_MAX), ok = 0;
    if (!np) return tx_dgram(buf, len, htonl(INADDR_BROADCAST)) ? 0 : -1;
    for (int i = 0; i < np; i++) ok += tx_dgram(buf, len, ip[i]);
    return ok ? np : -1;
}

/* pacing: a burst no deeper than a receiver's UDP mailbox
   (CONFIG_LWIP_UDP_RECVMBOX_SIZE = 6), then a pause - hardware-tunable */
#define LIVE_TX_BURST  6
#define LIVE_TX_GAP_US 600

/* one datagram of a frame, counting the waits for a Wi-Fi buffer (as
   tx_dgram, which does not count them) */
static bool tx_frag(const void *b, int n, uint32_t ip, uint32_t *waits)
{
    struct sockaddr_in d = { .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT), .sin_addr.s_addr = ip };
    for (int a = 0; a < LIVE_TX_TRIES; a++) {
        int r = sendto(s_sock, b, n, 0, (struct sockaddr *)&d, sizeof(d));
        if (r == n) return true;
        if (errno != ENOMEM) return false;
        (*waits)++;
        whm_nap_us(LIVE_TX_BACKOFF_US);     /* blocks, never spins (#9) */
    }
    return false;
}

/* (rc4) one sound datagram to every fresh peer (broadcast when none) */
static void live_audio_send(const uint8_t *b, int n)
{
    uint32_t ip[PEER_MAX], w = 0;
    int np = upeer_ips(ip, PEER_MAX), nd = np;
    if (!nd) { ip[0] = htonl(INADDR_BROADCAST); nd = 1; }
    for (int d = 0; d < nd; d++) {
        if (tx_frag(b, n, ip[d], &w)) s_t20_tx++;
        else s_t20_txfail++;
    }
}

/* (rc4) THE SOUND'S QUEUE: sealed type-20 datagrams from httpd (the one
   producer) to the live sender (the one consumer), under s_lvq_mux. The
   consumer keeps its slot counted until it is out, so the producer never
   writes a slot being sent; a full queue (16: ~1.3 s of sound) refuses
   the new bundle - the old ones are nearer their due. */
#define LAQ_N   16
#define LAQ_MAX ((int)sizeof(whm_aud_t) + WHM_LIVE_FRAG_PAY + 16)
typedef struct { uint16_t n; uint8_t b[LAQ_MAX]; } laq_t;
static laq_t *s_laq;                       /* LAQ_N, PSRAM, once */
static uint8_t s_laq_t, s_laq_n;           /* under s_lvq_mux */
static portMUX_TYPE s_lvq_mux;             /* (defined with the queue) */
static TaskHandle_t s_lvq_task;
static void live_audio_send(const uint8_t *b, int n);

/* the sender (or httpd with no sender task): every queued datagram out */
static uint32_t live_audio_flush(void)
{
    int64_t t0 = esp_timer_get_time();
    bool any = false;
    for (;;) {
        portENTER_CRITICAL(&s_lvq_mux);
        int k = s_laq_n ? s_laq_t : -1;
        portEXIT_CRITICAL(&s_lvq_mux);
        if (k < 0) break;
        any = true;
        live_audio_send(s_laq[k].b, s_laq[k].n);
        portENTER_CRITICAL(&s_lvq_mux);
        s_laq_t = (uint8_t)((s_laq_t + 1) % LAQ_N);
        s_laq_n--;
        portEXIT_CRITICAL(&s_lvq_mux);
    }
    return any ? (uint32_t)(esp_timer_get_time() - t0) : 0;
}

int whm_sync_live_audio_put(uint32_t sid, int64_t idx, int64_t due,
                            uint16_t skip, const uint8_t *b, int len, int npk)
{
    if (s_sock < 0 || !b || len <= 0 || npk < 1) return 0;
    if (!s_laq) {                          /* once; kept (a cast's PSRAM) */
        s_laq = heap_caps_malloc(LAQ_N * sizeof(laq_t), MALLOC_CAP_SPIRAM);
        if (!s_laq) return -1;
    }
    int off = 0, k = 0, queued = 0;
    while (k < npk) {
        /* as many whole packets as fit one datagram */
        int k0 = k, o0 = off, pl = 0;
        while (k < npk) {
            int l = 2 + (b[off] | b[off + 1] << 8);
            if (pl + l > WHM_LIVE_FRAG_PAY && k > k0) break;
            pl += l;
            off += l;
            k++;
        }
        portENTER_CRITICAL(&s_lvq_mux);
        int slot = s_laq_n < LAQ_N ? (s_laq_t + s_laq_n) % LAQ_N : -1;
        portEXIT_CRITICAL(&s_lvq_mux);
        if (slot < 0) {                    /* full: this bundle's rest */
            s_t20_qdrop += (uint32_t)(npk - k0);
            return queued ? queued : -1;
        }
        laq_t *q = &s_laq[slot];
        whm_aud_t *h = (whm_aud_t *)q->b;
        memset(h, 0, sizeof(*h));
        memcpy(h->magic, "WHML", 4);
        h->ver = 2;
        h->type = 20;
        h->lver = T20_LVER;
        h->npk = (uint8_t)(k - k0);
        my_name(h->from, sizeof(h->from));
        h->sid = sid;
        h->skip = skip;
        h->plen = (uint16_t)pl;
        h->idx = idx + (int64_t)k0 * WHM_LA_PKT_SAMPLES;
        h->due = due + (int64_t)k0 * WHM_LA_PKT_SAMPLES * 1000000LL /
                       WHM_LA_RATE;
        memcpy(q->b + sizeof(*h), b + o0, (size_t)pl);
        q->n = (uint16_t)seal_tx(q->b, (int)sizeof(*h) + pl);
        if (!s_lvq_task) {                 /* no sender task: out now */
            live_audio_send(q->b, q->n);
            queued++;
            continue;
        }
        portENTER_CRITICAL(&s_lvq_mux);
        s_laq_n++;                         /* published: the sender's now */
        portEXIT_CRITICAL(&s_lvq_mux);
        queued++;
    }
    if (s_lvq_task && queued) xTaskNotifyGive(s_lvq_task);
    return queued;
}

void whm_sync_t20_stats(uint32_t *rx, uint32_t *door, uint32_t *tx,
                        uint32_t *txfail, uint32_t *qdrop)
{
    if (rx) *rx = s_t20_rx;
    if (door) *door = s_t20_door;
    if (tx) *tx = s_t20_tx;
    if (txfail) *txfail = s_t20_txfail;
    if (qdrop) *qdrop = s_t20_qdrop;
}

/* the fan-out itself: one task at a time (the live sender, or - with no
   sender task - the httpd task), so its datagram buffer is static */
/* (rc4) WHERE A FAN-OUT'S TIME GOES. The owner's rc3 bench: ~6.5 ms a
   datagram (a 2-fragment frame to two peers 22 ms, a 7-fragment one 92 ms,
   0 waits for a Wi-Fi buffer), at -47..-57 dBm. Nothing in this code
   accounts for that much, so it is measured: the seal (BLAKE2b over the
   datagram), the sendto()s (and the slowest one), the pauses. */
static int frame_fan(uint32_t seq, uint8_t enc, uint16_t w, uint16_t h,
                     uint32_t pts, int64_t due, const uint8_t *data,
                     uint32_t len, uint32_t *frags, uint32_t *waits,
                     whm_fan_split_t *sp)
{
    *frags = 0;
    memset(sp, 0, sizeof(*sp));
    if (s_sock < 0 || !data || !len || len > WHM_MEDIA_FRAME_MAX ||
        (enc & ~T15_F_ENC))
        return -1;
    uint32_t ip[PEER_MAX];
    int np = upeer_ips(ip, PEER_MAX), nd = np;
    if (!nd) { ip[0] = htonl(INADDR_BROADCAST); nd = 1; }
    EXT_RAM_BSS_ATTR static uint8_t ob[sizeof(whm_frame_t) +
                                       WHM_LIVE_FRAG_PAY + 16];   /* PSRAM */
    whm_frame_t *f = (whm_frame_t *)ob;
    memset(f, 0, sizeof(*f));
    memcpy(f->magic, "WHML", 4);
    f->ver = 2;
    f->type = 15;
    f->lver = T15_LVER;
    f->flags = enc;
    my_name(f->from, sizeof(f->from));
    f->seq = seq;
    f->w = w;
    f->h = h;
    f->total = len;
    f->due = due;
    f->pts = pts;
    uint32_t nfr = (len + WHM_LIVE_FRAG_PAY - 1) / WHM_LIVE_FRAG_PAY;
    f->frag_n = (uint8_t)nfr;
    int ok = 0, bad = 0, burst = 0;
    for (uint32_t i = 0; i < nfr; i++) {   /* fragment-major: each peer's */
        uint32_t off = i * WHM_LIVE_FRAG_PAY;  /* arrivals stay spread */
        uint16_t pl = (uint16_t)(len - off > WHM_LIVE_FRAG_PAY
                                 ? WHM_LIVE_FRAG_PAY : len - off);
        f->frag_i = (uint8_t)i;
        f->plen = pl;
        memcpy(ob + sizeof(*f), data + off, pl);
        int64_t t = esp_timer_get_time();
        int n = seal_tx(ob, (int)sizeof(*f) + pl);
        int64_t t2 = esp_timer_get_time();
        sp->seal_us += (uint32_t)(t2 - t);
        for (int d = 0; d < nd; d++) {
            t = t2;
            if (tx_frag(ob, n, ip[d], waits)) ok++;
            else bad++;
            t2 = esp_timer_get_time();
            uint32_t one = (uint32_t)(t2 - t);
            sp->send_us += one;
            if (one > sp->send_max_us) sp->send_max_us = one;
            if (++burst >= LIVE_TX_BURST) {
                burst = 0;
                whm_nap_us(LIVE_TX_GAP_US);
                int64_t t3 = esp_timer_get_time();
                sp->nap_us += (uint32_t)(t3 - t2);
                t2 = t3;
            }
        }
        /* (rc4) the sound between fragments: a bundle waits for at most
           one fragment, not for a 400 ms RLE frame */
        sp->aud_us += live_audio_flush();
    }
    *frags = nfr;
    s_t15_tx += (uint32_t)ok;
    s_t15_txfail += (uint32_t)bad;
    return ok ? np : -1;
}

/* ---- (0.76.0-rc6) THE TRANSPORT BENCH ('media txbench'). The owner, on
   rc5: "now are topping out at about 8-10fps. Can we hit 15fps+ without
   sacrificing quality?" The fan-out is the cast's pace (the page's next
   frame waits for it), and on the bench it costs ~6 ms a datagram (rc3: a
   9.6 KB JPEG frame, 7 fragments to 2 peers, 88-93 ms) with 0 waits for a
   Wi-Fi buffer - the radio was keeping up, so the time is spent before it.
   rc4's 'media status' splits a fan-out's time; this measures the
   candidates themselves, the cast stopped, on this panel and its peers:
   the same datagram as a frame's fragment sealed and not, a small one (the
   fixed part against the per-byte one), two and four fragments' worth in
   one sendto (IP fragmentation - fewer calls, as many frames on the air),
   and the peers from two tasks at once. Type 251 to the sync port: every
   panel's receiver passes an unknown type by (pre-rc6 too); a datagram
   above 1472 B is IP-fragmented, and with lwIP's reassembly off the
   receivers drop its pieces at the door - the sender's cost is what is
   measured. Runs in a task of its own as the live sender does (core 0,
   10), the caller waiting. */
#define TXB_TYPE   251
#define TXB_BUF    5600
typedef struct {
    const char *what;
    int bytes;                 /* the datagram */
    bool seal, par;
    uint32_t sends, fails, waits;
    uint64_t us;               /* the sendto()s, summed */
    uint32_t max_us;
    uint64_t seal_us;
    uint64_t wall_us;          /* the variant, start to end */
} txb_var_t;
typedef struct {
    uint32_t ip[PEER_MAX];
    int np, n;
    txb_var_t *v;
    int lo, hi;                /* the peers this task sends to: [lo, hi) */
    SemaphoreHandle_t done;
    TaskHandle_t caller;
} txb_job_t;
EXT_RAM_BSS_ATTR static uint8_t s_txb_buf[2][TXB_BUF + 16];   /* PSRAM */

static void txb_fill(uint8_t *b, int bytes)
{
    memset(b, 0, (size_t)bytes);
    memcpy(b, "WHML", 4);
    b[4] = 2;
    b[5] = TXB_TYPE;
    for (int i = 8; i < bytes; i++) b[i] = (uint8_t)(i * 131 + 7);
}

/* n datagrams of v->bytes to the peers [lo, hi), fragment-major, sealing
   each once first when v->seal (as frame_fan does) */
static void txb_run(txb_job_t *j, uint8_t *b, txb_var_t *v)
{
    for (int i = 0; i < j->n; i++) {
        int len = v->bytes;
        b[6] = (uint8_t)i;
        if (v->seal) {
            int64_t t = esp_timer_get_time();
            len = seal_tx(b, v->bytes);
            v->seal_us += (uint64_t)(esp_timer_get_time() - t);
        }
        for (int d = j->lo; d < j->hi; d++) {
            int64_t t = esp_timer_get_time();
            uint32_t w = 0;
            if (tx_frag(b, len, j->ip[d], &w)) v->sends++;
            else v->fails++;
            uint32_t one = (uint32_t)(esp_timer_get_time() - t);
            v->us += one;
            if (one > v->max_us) v->max_us = one;
            v->waits += w;
        }
    }
}

static void txb_helper(void *arg)          /* the second sender (par) */
{
    txb_job_t *j = (txb_job_t *)arg;
    txb_run(j, s_txb_buf[1], j->v);
    xSemaphoreGive(j->done);
    vTaskDeleteWithCaps(NULL);
}

static txb_var_t s_txb_v[7];
static int s_txb_nv;
static void txb_task(void *arg)
{
    txb_job_t *j = (txb_job_t *)arg;
    static const struct { const char *what; int bytes; bool seal, par; } V[] = {
        { "1400 B sealed, as a frame's fragment", 1400 + 52, true,  false },
        { "1400 B, not sealed",                   1400 + 52, false, false },
        { "300 B, not sealed",                    300,       false, false },
        { "2800 B in one sendto (2 IP fragments)",2800,      false, false },
        { "5600 B in one sendto (4 IP fragments)",TXB_BUF,   false, false },
        { "1400 B sealed, the peers from 2 tasks",1400 + 52, true,  true  },
    };
    s_txb_nv = (int)(sizeof(V) / sizeof(V[0]));
    for (int k = 0; k < s_txb_nv; k++) {
        txb_var_t *v = &s_txb_v[k];
        memset(v, 0, sizeof(*v));
        v->what = V[k].what;
        v->bytes = V[k].bytes;
        v->seal = V[k].seal;
        v->par = V[k].par && j->np > 1;
        txb_fill(s_txb_buf[0], v->bytes);
        txb_fill(s_txb_buf[1], v->bytes);
        vTaskDelay(pdMS_TO_TICKS(150));     /* the queues drain between */
        int64_t t0 = esp_timer_get_time();
        if (v->par) {
            static txb_job_t h;
            static txb_var_t hv;
            h = *j;
            hv = *v;
            memset(&hv.sends, 0, sizeof(hv) - offsetof(txb_var_t, sends));
            h.v = &hv;
            h.lo = 1;
            h.hi = j->np;
            if (xTaskCreatePinnedToCoreWithCaps(txb_helper, "whm_txb2", 4096, &h,
                                                10, NULL, tskNO_AFFINITY,
                                                MALLOC_CAP_SPIRAM) == pdPASS) {
                txb_job_t me = *j;
                me.lo = 0;
                me.hi = 1;
                txb_run(&me, s_txb_buf[0], v);
                xSemaphoreTake(j->done, pdMS_TO_TICKS(30000));
                v->sends += hv.sends; v->fails += hv.fails; v->waits += hv.waits;
                v->us += hv.us; v->seal_us += hv.seal_us;
                if (hv.max_us > v->max_us) v->max_us = hv.max_us;
            } else {
                v->par = false;
                j->lo = 0; j->hi = j->np;
                txb_run(j, s_txb_buf[0], v);
            }
        } else {
            j->lo = 0;
            j->hi = j->np;
            txb_run(j, s_txb_buf[0], v);
        }
        v->wall_us = (uint64_t)(esp_timer_get_time() - t0);
    }
    xTaskNotifyGive(j->caller);
    vTaskDeleteWithCaps(NULL);
}

int whm_sync_txbench(int n)
{
    if (s_sock < 0) { printf("txbench: no socket\n"); return 1; }
    if (n < 10) n = 10;
    if (n > 200) n = 200;
    static txb_job_t j;
    memset(&j, 0, sizeof(j));
    j.np = upeer_ips(j.ip, PEER_MAX);
    if (!j.np) { printf("txbench: no fresh peers to send to\n"); return 1; }
    j.n = n;
    j.caller = xTaskGetCurrentTaskHandle();
    static SemaphoreHandle_t done;
    if (!done) done = xSemaphoreCreateBinary();
    j.done = done;
    if (!j.done) { printf("txbench: no memory\n"); return 1; }
    printf("txbench: %d datagrams of each kind to each of %d peer%s, as the live "
           "sender sends (core 0, priority 10) - ~%d s\n", n, j.np,
           j.np == 1 ? "" : "s", 1 + n * j.np * 6 * 7 / 1000);
    (void)ulTaskNotifyTake(pdTRUE, 0);
    if (xTaskCreatePinnedToCoreWithCaps(txb_task, "whm_txb", 4096, &j, 10, NULL, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        printf("txbench: no task\n");
        return 1;
    }
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(120000))) {
        printf("txbench: no answer in 120 s\n");
        return 1;
    }
    printf("  %-40s %9s %9s %6s %6s %8s\n", "kind", "a sendto", "slowest",
           "waits", "fails", "seal");
    double per_frag = 0;
    for (int k = 0; k < s_txb_nv; k++) {
        const txb_var_t *v = &s_txb_v[k];
        uint32_t c = v->sends + v->fails;
        double a = c ? (double)v->us / c / 1000.0 : 0;
        double sl = v->seal ? (double)v->seal_us / (v->par ? 2 * n : n) / 1000.0 : 0;
        printf("  %-40s %6.2f ms %6.2f ms %6lu %6lu %5.2f ms  (all of it %lu ms)\n",
               v->what, a, v->max_us / 1000.0, (unsigned long)v->waits,
               (unsigned long)v->fails, sl, (unsigned long)(v->wall_us / 1000));
        if (k == 0) per_frag = (double)v->wall_us / n / 1000.0;
    }
    /* what a 9.6 KB frame (7 fragments) would take, each way */
    const txb_var_t *a = &s_txb_v[0], *b4 = &s_txb_v[4], *pp = &s_txb_v[5];
    double f_now = per_frag * 7;
    double f_ip = (double)b4->wall_us / n / 1000.0 * 2 +     /* 2 x 5600 B */
                  (double)a->seal_us / n / 1000.0 * 7;       /* 9.6 KB sealed */
    double f_par = (double)pp->wall_us / n / 1000.0 * 7;
    printf("  a 9.6 KB frame to these peers: %.0f ms as now (%.1f fps at most); "
           "%.0f ms in 4-fragment sendto()s (%.1f); %.0f ms from 2 tasks (%.1f)\n",
           f_now, f_now > 0 ? 1000.0 / f_now : 0, f_ip, f_ip > 0 ? 1000.0 / f_ip : 0,
           f_par, f_par > 0 ? 1000.0 / f_par : 0);
    return 0;
}

/* ---- (0.76.0-rc3) THE LIVE SENDER. Until rc3 the httpd task fanned each
   frame out before it replied, and the page and whmcast wait for the reply
   before the next frame: at 48 KB an RLE frame took ~410 ms to reach two
   peers, and that was the frame rate (2 fps; the owner's 21:59 screenshot)
   - and, the due being arrival + 400 ms, many frames reached the peers
   late and were dropped there (the peers 'lose the feed'). Now:
     - httpd takes a free buffer (whm_sync_live_take) - there are two, and
       at most one is going out - and receives the next frame into it while
       this task fans the one before out;
     - then it waits until that fan-out is done (whm_sync_live_idle, up to
       1 s) and only then stamps the frame's due, queues this panel's own
       copy and gives the buffer here (whm_sync_live_give), and replies.
   So a frame's due budget (400 ms) is spent on its own fan-out alone, never
   on waiting behind another (a frame queued behind a 410 ms fan-out would
   be late everywhere but here); the sender's pace is the fan-out's; and
   every frame this panel shows went to the fleet. A JPEG frame (3-10 KB) is
   out in a few ms - its datagrams sit in the Wi-Fi buffers - and the
   upload of the next overlaps the air. */
typedef struct {
    uint8_t *b;                    /* WHM_MEDIA_FRAME_MAX, PSRAM, kept */
    uint32_t seq, pts, len;
    uint16_t w, h;
    uint8_t enc;
    bool tsf_ok;                   /* httpd had a TSF when it gave it */
    int64_t due;
    int64_t tsf_off;               /* then: TSF - esp_timer */
} lvq_t;
static lvq_t s_lvq[2];
static uint8_t s_lvq_t, s_lvq_n;           /* given: the oldest; how many */
static uint8_t s_lvq_held;                 /* bit i: buffer i is httpd's */
static portMUX_TYPE s_lvq_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_lvq_task, s_lvq_waiter;

/* one given frame out (the sender task, or httpd with no sender task).
   The TSF is read once, by httpd as it gives the frame (wifi_tsf.c's
   esp_wifi call stays off this task's PSRAM stack and out of the Wi-Fi
   API lock's way here); this task carries it on the uptime clock - the
   two drift apart by ppm, microseconds over a frame. A frame whose due has
   passed is not sent (the peers would drop it as late) - httpd waits for
   the sender to be idle before it stamps, so that takes a stall of 400 ms
   between give and here. */
static void live_out(const lvq_t *q)
{
    int64_t t0 = esp_timer_get_time();
    if (!q->tsf_ok || q->due <= t0 + q->tsf_off) {
        whm_media_note_fanout(0, 0, -1, 0, q->tsf_ok
                              ? (int32_t)((q->due - (t0 + q->tsf_off)) / 1000)
                              : 0, NULL);
        return;
    }
    uint32_t frags, waits = 0;
    whm_fan_split_t sp;
    int np = frame_fan(q->seq, q->enc, q->w, q->h, q->pts, q->due, q->b,
                       q->len, &frags, &waits, &sp);
    int64_t t1 = esp_timer_get_time();
    whm_media_note_fanout((uint32_t)(t1 - t0), frags, np, waits,
                          (int32_t)((q->due - (t1 + q->tsf_off)) / 1000), &sp);
}

static void live_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            (void)live_audio_flush();      /* (rc4) the sound first */
            portENTER_CRITICAL(&s_lvq_mux);
            int k = s_lvq_n ? s_lvq_t : -1;
            portEXIT_CRITICAL(&s_lvq_mux);
            if (k < 0) break;
            live_out(&s_lvq[k]);           /* the buffer is this task's now */
            portENTER_CRITICAL(&s_lvq_mux);
            s_lvq_t = (uint8_t)((s_lvq_t + 1) % 2);
            s_lvq_n--;
            TaskHandle_t wk = s_lvq_waiter;
            portEXIT_CRITICAL(&s_lvq_mux);
            if (wk) xTaskNotifyGive(wk);   /* idle, or a buffer free */
        }
    }
}

/* under s_lvq_mux: a buffer neither given nor held, or -1 */
static int lvq_free(void)
{
    for (int i = 0; i < 2; i++) {
        bool given = s_lvq_n == 2 || (s_lvq_n == 1 && i == s_lvq_t);
        if (!given && !(s_lvq_held & (1u << i))) return i;
    }
    return -1;
}

/* wait until the sender is idle (idle) or a buffer is free (!idle), or
   wait_ms pass; the sender task wakes the waiter after each frame */
static bool lvq_wait(bool idle, uint32_t wait_ms)
{
    int64_t until = esp_timer_get_time() + (int64_t)wait_ms * 1000;
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    for (;;) {
        portENTER_CRITICAL(&s_lvq_mux);
        bool ok = idle ? s_lvq_n == 0 : lvq_free() >= 0;
        if (ok) {
            if (s_lvq_waiter == me) s_lvq_waiter = NULL;
        } else {
            s_lvq_waiter = me;
        }
        portEXIT_CRITICAL(&s_lvq_mux);
        if (ok) return true;
        int64_t left = until - esp_timer_get_time();
        if (left <= 0) break;
        TickType_t t = pdMS_TO_TICKS((uint32_t)((left + 999) / 1000));
        ulTaskNotifyTake(pdTRUE, t ? t : 1);   /* a stale wake: look again */
    }
    portENTER_CRITICAL(&s_lvq_mux);
    if (s_lvq_waiter == me) s_lvq_waiter = NULL;
    portEXIT_CRITICAL(&s_lvq_mux);
    return false;
}

uint8_t *whm_sync_live_take(uint32_t wait_ms, int *slot)
{
    *slot = -1;
    int k = -1;
    while (k < 0) {
        if (!lvq_wait(false, wait_ms)) return NULL;
        portENTER_CRITICAL(&s_lvq_mux);
        k = lvq_free();
        if (k >= 0) s_lvq_held |= (uint8_t)(1u << k);
        portEXIT_CRITICAL(&s_lvq_mux);
    }
    if (!s_lvq[k].b)                       /* once; kept (a cast's PSRAM) */
        s_lvq[k].b = heap_caps_malloc(WHM_MEDIA_FRAME_MAX, MALLOC_CAP_SPIRAM);
    if (!s_lvq[k].b) {
        whm_sync_live_drop(k);
        return NULL;
    }
    *slot = k;
    return s_lvq[k].b;
}

bool whm_sync_live_idle(uint32_t wait_ms)
{
    return lvq_wait(true, wait_ms);
}

void whm_sync_live_drop(int slot)
{
    if (slot < 0 || slot > 1) return;
    portENTER_CRITICAL(&s_lvq_mux);
    s_lvq_held &= (uint8_t)~(1u << slot);
    portEXIT_CRITICAL(&s_lvq_mux);
}

void whm_sync_live_give(int slot, uint32_t seq, uint8_t enc, uint16_t w,
                        uint16_t h, uint32_t pts, int64_t due, uint32_t len)
{
    if (slot < 0 || slot > 1) return;
    lvq_t *q = &s_lvq[slot];               /* held: nobody else's now */
    q->seq = seq; q->enc = enc; q->w = w; q->h = h;
    q->pts = pts; q->due = due; q->len = len;
    int64_t e = esp_timer_get_time(), tsf = whm_wifi_tsf_now();
    q->tsf_ok = tsf > 0;
    q->tsf_off = tsf > 0 ? tsf - e : 0;
    if (!s_lvq_task) {                     /* no sender task: send it here */
        live_out(q);
        whm_sync_live_drop(slot);
        return;
    }
    portENTER_CRITICAL(&s_lvq_mux);
    s_lvq_held &= (uint8_t)~(1u << slot);
    if (s_lvq_n == 0) s_lvq_t = (uint8_t)slot;   /* the FIFO starts here */
    s_lvq_n++;                             /* after idle() n was 0; were it 1,
                                              the other buffer is going out
                                              and this one is next */
    portEXIT_CRITICAL(&s_lvq_mux);
    xTaskNotifyGive(s_lvq_task);
}

void whm_sync_t15_stats(uint32_t *rx, uint32_t *door, uint32_t *tx,
                        uint32_t *txfail)
{
    if (rx) *rx = s_t15_rx;
    if (door) *door = s_t15_door;
    if (tx) *tx = s_t15_tx;
    if (txfail) *txfail = s_t15_txfail;
}

/* relocated above rx: sizeof needs the complete type */
typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver;            /* 2 */
    uint8_t type;           /* 10 = walker params */
    uint16_t rsv;
    int64_t anchor;         /* fleet epoch anchor (fleet time base) */
    float cam_speed;        /* the walk-speed dial */
    uint8_t wver;           /* walker/world version = 2 */
    uint8_t strips;         /* fleet strip count (parallax hint) */
    uint16_t rsv2;
    uint32_t step;          /* TIMELINE: cam joins the ordered world */
} whm_wkp_t;

/* relocated beside wkp for the same reason: rx sizeof needs the
   complete type before the send fn is ever reached */
typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t ver, type;      /* 2, 33 */
    uint16_t rsv;
    char from[16];
    uint8_t mode, seq;
    uint16_t rsv2;
} whm_mx_t;
_Static_assert(sizeof(whm_mx_t) == 28, "mx wire");

typedef struct __attribute__((packed)) {
    char magic[4]; uint8_t ver; uint8_t type;   /* 16 */
    uint8_t a8; uint8_t rsv;
    uint32_t step; uint64_t h; uint16_t hs; uint16_t rsv2;
} whm_org_t;
/* WORLD - whml type 18 (0.74.2): the owner's complete walker world at a
 * step, byte for byte (ui.c's wk_world_t, opaque here). A follower that
 * holds a different world at that step adopts it and re-simulates to
 * now: every divergence heals exactly, whatever caused it. Header 20 B +
 * the record; the door wants n == 20 + len (+16 sealed) exactly. */
typedef struct __attribute__((packed)) {
    char magic[4]; uint8_t ver; uint8_t type;   /* 2, 18 */
    uint8_t owner;                              /* sender's strip */
    uint8_t rsv;
    int64_t anchor;                             /* the window */
    uint16_t n_in;                              /* inputs it holds */
    uint16_t len;                               /* record bytes */
} whm_wld_t;
_Static_assert(sizeof(whm_wld_t) == 20, "world wire header");
#define WHM_WORLD_MAX 1024

/* THE SENDER (0.74.2-rc7; the owner, 20:51: "get the network sends off the
   display task"). On the rc6 bench the walker's owner flipped 1-2 frames a
   second late, 2-4 ms each, and only while it owned him: its keyframes went
   out from the display task, and that stage ('tx': seal and sendto) took up
   to 8.4 ms whenever lwIP or the Wi-Fi TX buffers made a send wait. A task
   that registers (whm_sync_tx_here - the display task) now builds its
   packet as before - every stamp in it is its own decision's time, which
   the walker's ownership arbitration compares - and copies it into a slot;
   whm_net_tx (core 0, beside Wi-Fi) seals it and sends it, unicast to
   every peer and/or broadcast, in order. The ring holds 8; full, the
   newest is dropped and counted (the keyframes come 30 a second). Any
   other task sends itself, as before. */
#define TXQ_N   8
#define TXQ_MAX ((int)(sizeof(whm_wld_t) + WHM_WORLD_MAX))  /* WORLD, 1044 */
typedef struct {
    uint16_t n;                /* bytes, unsealed */
    uint8_t fan;               /* 1: each peer by unicast, then 'bcast'
                                  broadcasts (send_fast); 0: 'bcast'
                                  broadcasts */
    uint8_t bcast;
    uint8_t seal, tap;         /* seal it first; mirror it to the tap */
    uint8_t rep, gap_ms;       /* sent rep times, gap_ms apart (NYE) */
    uint8_t b[TXQ_MAX + 16];   /* + the seal's tag */
} txq_t;
EXT_RAM_BSS_ATTR static txq_t s_txq[TXQ_N];        /* PSRAM, 8.4 KB */
static uint8_t s_txq_t, s_txq_n;    /* the oldest queued; how many */
static portMUX_TYPE s_txq_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_txq_task, s_txq_user;
static uint32_t s_txq_sent, s_txq_drop, s_txq_worst_us;
enum { TXQ_SELF, TXQ_TAKEN, TXQ_DROPPED };
static void send_fast(const uint8_t *b, int n, int bcast);
static bool tx_once(const void *b, int n, uint32_t ip);

void whm_sync_tx_here(void)
{
    s_txq_user = xTaskGetCurrentTaskHandle();
}

/* the registered task's packet into the ring (TXQ_TAKEN, or TXQ_DROPPED:
   full); any other task, or no sender yet: TXQ_SELF - send it yourself */
static int txq_put(const void *b, int n, uint8_t fan, uint8_t bcast,
                   uint8_t seal, uint8_t tap, uint8_t rep, uint8_t gap_ms)
{
    if (!s_txq_task || !s_txq_user || n <= 0 || n > TXQ_MAX ||
        xTaskGetCurrentTaskHandle() != s_txq_user)
        return TXQ_SELF;
    portENTER_CRITICAL(&s_txq_mux);
    int at = s_txq_n < TXQ_N ? (s_txq_t + s_txq_n) % TXQ_N : -1;
    portEXIT_CRITICAL(&s_txq_mux);
    if (at < 0) {
        s_txq_drop++;
        return TXQ_DROPPED;
    }
    txq_t *q = &s_txq[at];             /* not queued yet: the sender's */
    memcpy(q->b, b, (size_t)n);        /* never reads it until counted */
    q->n = (uint16_t)n;
    q->fan = fan; q->bcast = bcast; q->seal = seal; q->tap = tap;
    q->rep = rep ? rep : 1; q->gap_ms = gap_ms;
    portENTER_CRITICAL(&s_txq_mux);
    s_txq_n++;
    portEXIT_CRITICAL(&s_txq_mux);
    xTaskNotifyGive(s_txq_task);
    return TXQ_TAKEN;
}

/* (rc8) THE REPEATS WAIT ASIDE (the rc7 audit's M-10). The NYE beacon goes
   out three times, 40 ms apart, and until rc8 this task waited out the
   gaps with the beacon at the ring's head: every packet queued behind it -
   the walker's keyframes, 30 a second - left up to 80 ms late, once every
   5 s of the New Year's show. Now a packet's first copy goes at once and
   its later copies wait beside the ring, in s_rep: the task sleeps only
   until the next is due or the ring has work, and sends what the ring
   holds in between. One packet's copies wait at a time; another asking
   for repeats meanwhile sends its copies back to back (none does: the NYE
   beacon alone repeats, every 5 s). */
EXT_RAM_BSS_ATTR static uint8_t s_rep_b[TXQ_MAX + 16];  /* PSRAM; this task's */
static struct {
    uint16_t n, tap_n;
    uint8_t fan, bcast, tap, left, gap_ms;
    int64_t due;
} s_rep;                                   /* net_tx_task's own */

static void txq_copy(const uint8_t *b, int len, uint8_t fan, uint8_t bcast,
                     uint8_t tap, int tap_n)          /* one copy, sent */
{
    if (fan)
        send_fast(b, len, bcast);
    else
        for (int i = 0; i < bcast; i++)
            tx_once(b, len, htonl(INADDR_BROADCAST));
    if (tap) sync_tap(b, tap_n);
}
static void rep_due(void)                  /* a waiting copy, if it is time */
{
    if (!s_rep.left || esp_timer_get_time() < s_rep.due) return;
    txq_copy(s_rep_b, s_rep.n, s_rep.fan, s_rep.bcast, s_rep.tap, s_rep.tap_n);
    if (--s_rep.left) s_rep.due += (int64_t)s_rep.gap_ms * 1000;
}

static void net_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (s_rep.left) {                  /* until the next copy is due */
            int64_t d = s_rep.due - esp_timer_get_time();
            wait = d <= 0 ? 0 : pdMS_TO_TICKS((uint32_t)((d + 999) / 1000));
            if (d > 0 && !wait) wait = 1;  /* under a tick: one */
        }
        ulTaskNotifyTake(pdTRUE, wait);
        rep_due();
        for (;;) {
            portENTER_CRITICAL(&s_txq_mux);
            int k = s_txq_n ? s_txq_t : -1;
            portEXIT_CRITICAL(&s_txq_mux);
            if (k < 0) break;
            txq_t *q = &s_txq[k];
            int64_t t0 = esp_timer_get_time();
            int len = q->n;
            if (q->seal) len = seal_tx(q->b, len);
            txq_copy(q->b, len, q->fan, q->bcast, q->tap, q->n);
            for (int r = 1; r < q->rep; r++) {
                if (q->gap_ms && !s_rep.left) {   /* the rest wait aside */
                    memcpy(s_rep_b, q->b, (size_t)len);
                    s_rep.n = (uint16_t)len;
                    s_rep.tap_n = q->n;
                    s_rep.fan = q->fan; s_rep.bcast = q->bcast;
                    s_rep.tap = q->tap;
                    s_rep.gap_ms = q->gap_ms;
                    s_rep.due = esp_timer_get_time() +
                                (int64_t)q->gap_ms * 1000;
                    s_rep.left = (uint8_t)(q->rep - r);
                    break;
                }
                txq_copy(q->b, len, q->fan, q->bcast, q->tap, q->n);
            }
            uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
            if (us > s_txq_worst_us) s_txq_worst_us = us;
            s_txq_sent++;
            portENTER_CRITICAL(&s_txq_mux);
            s_txq_t = (uint8_t)((s_txq_t + 1) % TXQ_N);
            s_txq_n--;
            portEXIT_CRITICAL(&s_txq_mux);
            rep_due();                     /* between ring packets too */
        }
    }
}

void whm_sync_tx_stats(uint32_t *sent, uint32_t *drop, uint32_t *worst_us,
                       uint8_t *queued)
{
    if (sent) *sent = s_txq_sent;
    if (drop) *drop = s_txq_drop;
    if (worst_us) *worst_us = s_txq_worst_us;
    if (queued) *queued = s_txq_n;
}

esp_err_t whm_sync_world_send(int64_t anchor, uint8_t owner, uint16_t n_in,
                              const void *w, uint16_t len)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    if (len > WHM_WORLD_MAX) return ESP_ERR_INVALID_SIZE;
    EXT_RAM_BSS_ATTR static uint8_t sb[sizeof(whm_wld_t) + WHM_WORLD_MAX +
                                       16];                       /* PSRAM */
    whm_wld_t h = { .magic = { 'W', 'H', 'M', 'L' }, .ver = 2, .type = 18,
                    .owner = owner, .rsv = 0, .anchor = anchor,
                    .n_in = n_in, .len = len };
    memcpy(sb, &h, sizeof(h));
    memcpy(sb + sizeof(h), w, len);
    int q = txq_put(sb, (int)(sizeof(h) + len), 1, 1, 1, 0, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    int sl = seal_tx(sb, (int)(sizeof(h) + len));
    send_fast(sb, sl, 1);                  /* the fast path (0.74.2) */
    return ESP_OK;
}

esp_err_t whm_sync_oracle_send(uint8_t a8, uint32_t step,
                               uint64_t h, uint16_t hs)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_org_t k = { .magic = { 'W', 'H', 'M', 'L' }, .ver = 2,
                    .type = 16, .a8 = a8, .rsv = 0,
                    .step = step, .h = h, .hs = hs, .rsv2 = 0 };
    int q = txq_put(&k, (int)sizeof(k), 0, 1, 1, 0, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    struct sockaddr_in dst = { 0 };
    dst.sin_family = AF_INET;
    dst.sin_port = htons(7777);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    uint8_t sb[sizeof(k) + 16];
    memcpy(sb, &k, sizeof(k));
    int sl = seal_tx(sb, (int)sizeof(k));
    sendto(s_sock, sb, sl, 0, (struct sockaddr *)&dst,
           sizeof(dst));
    return ESP_OK;
}

static void recv_task(void *arg)
{
    (void)arg;
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    int one = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    struct sockaddr_in me = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    bind(s_sock, (struct sockaddr *)&me, sizeof(me));

    /* THE 76-BYTE BUG: this buffer was sized for the two original
       packet types and never grew when cmd (204) and play (144) joined
       the family - recvfrom truncated every fleet command and Mode A
       PLAY to a 76-byte stump. Sized for the whole family now, with
       slack for the next member. ...and the next member came: B-5
       (0.74.1) - 320 B kept 296 B of every 1124 B live fragment and
       called it complete, so no follower ever drew a real frame. A whole
       MTU now, static: 1.5 KB stays off this task's 6 KB stack (and a
       sealed WORLD, type 18 since 0.74.2, is ~460 B). */
    EXT_RAM_BSS_ATTR static uint8_t rbuf[1536];   /* PSRAM (0.74.2): lwIP
                                                     copies into it */
    _Static_assert(sizeof(whm_frame_t) + WHM_LIVE_FRAG_PAY + 16 <= 1536,
                   "grow rbuf");
    _Static_assert(sizeof(whm_aud_t) + WHM_LIVE_FRAG_PAY + 16 <= 1536,
                   "grow rbuf");                  /* (rc4) the sound */
    _Static_assert(sizeof(whm_cmd_t) <= 256, "grow rbuf");
    _Static_assert(sizeof(whm_play_t) <= 256, "grow rbuf");
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s_sock, rbuf, sizeof(rbuf), 0,
                         (struct sockaddr *)&from, &fl);
        if (n < 8 || memcmp(rbuf, "WHML", 4) != 0) continue;
        sync_tap(rbuf, n);
        if (rbuf[4] < 1 || rbuf[4] > 2) {
            /* THE DOOR GATE that silently ate every v2 cmd for three
               releases - now it counts and confesses instead */
            s_ctr_drop_ver++;
            whm_ltsf("fleet: DROP ver %u pkt type %u (%dB) - mixed "
                   "firmware?\n", rbuf[4], rbuf[5], n);
            continue;
        }
        /* (0.76.0) THE FIRE BEACON, type 34: the fire source's snapshot
           (fire.c). Sealed like every control input; this panel's own
           copy is applied where it is made. A 0.75 panel has no handler
           for 34 and passes it by. */
        if (rbuf[5] == 34) {
            if (n != (int)sizeof(fire_wire_t) && n != (int)sizeof(fire_wire_t) + 16)
                continue;
            if (!seal_rx(rbuf, n, (int)sizeof(fire_wire_t), "fire")) continue;
            char me34[17] = "";
            my_name(me34, sizeof(me34));
            if (strncmp((const char *)rbuf + offsetof(fire_wire_t, from), me34, 16) != 0)
                whm_fire_rx(rbuf, (int)sizeof(fire_wire_t));
            continue;
        }
        /* version-skew becomes a log line, not a mystery */
        if (rbuf[5] == 3 && n != (int)sizeof(whm_cmd_t) && n != 284) {
            s_ctr_drop_size++;
            whm_ltsf("fleet: DROP bad cmd size %d (want %d) - "
                   "mixed firmware? flash all units\n",
                   n, (int)sizeof(whm_cmd_t));
            continue;
        }
        if ((rbuf[5] == 3 && n != (int)sizeof(whm_cmd_t) && n != 284) ||
            (rbuf[5] == 4 && n != (int)sizeof(whm_play_t) &&
             n != (int)sizeof(whm_play_t) + 16) ||
            (rbuf[5] == 2 && n != (int)sizeof(whm_life_edge_t) &&
             n != (int)sizeof(whm_life_edge_t) + 16)) {   /* (rc9) sealed */
            s_ctr_rx_play++;
            s_ctr_rx_life++;
            static int64_t last_warn = 0;
            int64_t nw = esp_timer_get_time();
            if (nw - last_warn > 10000000LL) {
                ESP_LOGW(TAG, "type-%d size %d != expected (cmd=%d "
                              "play=%d life=%d) - version skew? "
                              "hdr: %02x%02x%02x%02x %02x%02x%02x%02x "
                              "%02x%02x%02x%02x",
                         rbuf[5], n, (int)sizeof(whm_cmd_t),
                         (int)sizeof(whm_play_t),
                         (int)sizeof(whm_life_edge_t),
                         rbuf[0], rbuf[1], rbuf[2], rbuf[3], rbuf[4],
                         rbuf[5], rbuf[6], rbuf[7], rbuf[8], rbuf[9],
                         rbuf[10], rbuf[11]);
                last_warn = nw;
            }
            continue;
        }
        if (rbuf[5] == 2 && (n == (int)sizeof(whm_life_edge_t) ||
                             n == (int)sizeof(whm_life_edge_t) + 16)) {
            /* (rc9) sealed, as the rest of the state plane: a life edge
               writes another panel's cells into this one's board */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_life_edge_t), "life edge"))
                continue;
            const whm_life_edge_t *e = (const whm_life_edge_t *)rbuf;
            if (e->idx < 8 && e->side < 2) {
                edge_store_t *st = &s_edges[e->idx][e->side];
                st->gen = e->gen;
                st->rx_us = esp_timer_get_time();
                memcpy(st->cells, e->cells, 64);
                st->have = true;
            }
            continue;
        }
        if (rbuf[5] == 4 && (n == (int)sizeof(whm_play_t) ||
                             n == (int)sizeof(whm_play_t) + 16)) {
            /* Mode A v4 session packet: sealed, sender-named, (from,seq)
               deduped. v1 carried no sender, so a receiver could never
               learn who conducted - and a unit that had EVER conducted
               stayed a self-declared master: two free-running units,
               both reporting perfect sync. */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_play_t), "play")) continue;
            whm_play_t pl;
            memcpy(&pl, rbuf, sizeof(pl));
            pl.from[15] = 0;
            pl.name[63] = 0;
            char sha[65];
            memcpy(sha, pl.sha, 64);
            sha[64] = 0;
            char me6[17] = "";
            my_name(me6, sizeof(me6));
            if (strncmp(pl.from, me6, 16) == 0) continue;   /* own echo */
            bool dup6 = false;
            for (int i = 0; i < 4; i++)
                if (s_play_seen_seq[i] == pl.seq &&
                    strncmp(s_play_seen_from[i], pl.from, 16) == 0)
                    dup6 = true;
            if (dup6) continue;                 /* shots 2-3 of the x3 */
            s_play_seen_seq[s_play_seen_w] = pl.seq;
            memcpy(s_play_seen_from[s_play_seen_w], pl.from, 16);
            s_play_seen_w = (uint8_t)((s_play_seen_w + 1) & 3);
            whm_mp3_on_play_pkt(pl.from, pl.flags, pl.start_tsf,
                                pl.start_us, pl.name, sha);
            continue;
        }
        if (rbuf[5] == 3 && (n == (int)sizeof(whm_cmd_t) || n == 284)) {
            whm_cmd_t c;
            memcpy(&c, rbuf, sizeof(c));
            c.from[15] = 0;
            c.line[159] = 0;
            c.target[15] = 0;
            char me[16];
            my_name(me, sizeof(me));
            /* (rc9) our own echo first: nothing to check (rc8 checked it
               against a pin of this panel's own name - one TOFU made) */
            if (strncmp(c.from, me, sizeof(me)) == 0) {
                s_ctr_drop_self++;            /* own broadcast: deferred */
                continue;                     /* when it was sent */
            }
            uint32_t held;
            uint32_t a3 = ntohl(from.sin_addr.s_addr);
            char src3[16];
            snprintf(src3, sizeof(src3), "%u.%u.%u.%u", (unsigned)(a3 >> 24),
                     (unsigned)((a3 >> 16) & 255), (unsigned)((a3 >> 8) & 255),
                     (unsigned)(a3 & 255));
            /* SIGNED OR NOTHING (0.74.2-rc9; the owner: "make sure we sign
               all of the fleet commands"). A 212-byte line carries no
               signature: one UDP datagram from any host on the LAN. rc7
               ran it if it only showed, played or read (B-2, interim); now
               none runs. Every panel's console has signed every line it
               sends since 0.74.1, and the watch's tunnel is signed by the
               panel it is paired with (whm_sync_tunnel_line). No result
               line goes back: its sender is whoever it says it is. */
            if (n != 284) {
                s_ctr_refused++;
                tame(c.from);
                tame(c.line);
                if (say_ok(SAY_UNSIGNED, &held)) {
                    whm_lts_begin();
                    printf("fleet: REFUSED an unsigned line from '%s' at %s: "
                           "'%.60s' - every fleet line runs signed (rc9)",
                           c.from, src3, c.line);
                    say_held(held);
                    whm_lts_end();
                }
                continue;
            }
            int64_t nn2;
            memcpy(&nn2, rbuf + 212, 8);
            uint8_t ppk[32];
            /* APPROVED SIGNERS ONLY (rc9): whm_pin_get knows approved pins
               alone - an identity merely heard is pending (crypto_id.c) */
            if (!whm_pin_get(c.from, ppk)) {
                s_ctr_unapproved++;
                tame(c.from);
                if (say_ok(SAY_UNAPPROVED, &held)) {
                    whm_lts_begin();
                    printf("fleet: a line from %s (%s) DROPPED - %s is not "
                           "approved here ('keys'; 'keys approve %s <fp>')",
                           c.from, src3, c.from, c.from);
                    say_held(held);
                    whm_lts_end();
                }
                continue;
            }
            /* PSRAM: 0.74.2 gave the internal heap back to BLE */
            EXT_RAM_BSS_ATTR static struct { char nm[16];
                int64_t seen[8], max, used; uint8_t w, n; } rt[4];
            int ri = -1;
            for (int q = 0; q < 4; q++)
                if (!strncmp(rt[q].nm, c.from, 16)) ri = q;
            /* THE REORDER WINDOW (0.74.2): a unicast copy now beats the
               broadcast ones by up to a DTIM, so line B's unicast can land
               before line A's broadcast copies - 'newer than the last'
               would call A's late copies replays. A copy of any of the last
               8 accepted nonces is a silent duplicate; a new nonce must be
               inside the +-10 s clock window and no more than 2 s older
               than the newest accepted (the reorder a DTIM can cause is
               ~0.3 s). (rc9) A copy is known by its nonce BEFORE its
               signature is checked: a line's later copies cost no check
               (only an accepted - checked - nonce is ever in the list, so a
               forged copy cannot make a real one a "duplicate") */
            if (ri >= 0) {
                bool seen2 = false;
                for (int q = 0; q < rt[ri].n; q++)
                    if (rt[ri].seen[q] == nn2) seen2 = true;
                if (seen2) continue;   /* burst / late copy: silent, so
                                          real replays stay visible */
            }
            if (!whm_id_verify_budget()) {
                if (say_ok(SAY_BUSY, &held)) {
                    whm_lts_begin();
                    printf("fleet: a line from %s not checked - more than 10 "
                           "signatures a second (a flood?)", c.from);
                    say_held(held);
                    whm_lts_end();
                }
                continue;
            }
            if (!whm_id_verify(ppk, rbuf, 220, rbuf + 220)) {
                s_ctr_badsig++;
                if (say_ok(SAY_BADSIG, &held)) {
                    whm_lts_begin();
                    printf("fleet: BAD SIGNATURE on a line from %s (%s) - "
                           "DROPPED", c.from, src3);
                    say_held(held);
                    whm_lts_end();
                }
                continue;
            }
            int64_t nw2 = whm_wifi_tsf_now();
            if (ri < 0) {
                /* a new signer takes a free slot, else the one heard
                   longest ago (B-16a: a fifth signer used to skip every
                   replay check); (rc9) only once its signature held */
                int lru = 0;
                for (int q = 0; q < 4; q++) {
                    if (!rt[q].nm[0]) { lru = q; break; }
                    if (rt[q].used < rt[lru].used) lru = q;
                }
                memset(&rt[lru], 0, sizeof(rt[lru]));
                strlcpy(rt[lru].nm, c.from, 16);
                ri = lru;
            }
            rt[ri].used = esp_timer_get_time();
            /* A NEW TIMELINE (0.74.2 review #4): after a router reboot the
               TSF restarts near 0, so every new nonce was "more than 2 s
               older than the newest" and every signed line was dropped
               until the receiver rebooted. A nonce inside +-10 s of MY
               clock but 30 s or more below the newest I took cannot be a
               replay of anything I took (those are on the old timeline, far
               outside +-10 s of my clock), so this signer's window starts
               over. */
            if (rt[ri].max && nn2 >= nw2 - 10000000LL &&
                nn2 <= nw2 + 10000000LL &&
                nn2 < rt[ri].max - 30000000LL) {
                whm_ltsf("fleet: %s's clock restarted (a new "
                       "TSF timeline) - its replay window starts "
                       "over\n", c.from);
                rt[ri].max = 0; rt[ri].w = 0; rt[ri].n = 0;
            }
            /* the oldest nonce the window still remembers: once the 8 are
               full, anything older may be one that fell out (review #10) */
            int64_t lo = INT64_MIN;
            if (rt[ri].n == 8) {
                lo = rt[ri].seen[0];
                for (int q = 1; q < 8; q++)
                    if (rt[ri].seen[q] < lo) lo = rt[ri].seen[q];
            }
            if (nn2 > nw2 + 10000000LL ||
                nn2 < nw2 - 10000000LL ||
                (rt[ri].max && nn2 < rt[ri].max - 2000000LL) ||
                nn2 < lo) {
                s_ctr_replay++;
                if (say_ok(SAY_REPLAY, &held)) {
                    whm_lts_begin(); printf("fleet: REPLAY/EXPIRED cmd from %s - "
                           "DROPPED", c.from);
                    say_held(held);
                    whm_lts_end();
                }
                continue;
            }
            rt[ri].seen[rt[ri].w++ & 7] = nn2;
            if (rt[ri].n < 8) rt[ri].n++;
            if (nn2 > rt[ri].max) rt[ri].max = nn2;
            owd_note(nn2);             /* the first copy: its one-way delay */
            char tgt2[16];
            strlcpy(tgt2, c.target, sizeof(tgt2));
            char *dot2 = strstr(tgt2, ".local");
            if (dot2) *dot2 = 0;         /* forgive @Two.local */
            if (tgt2[0] && strncasecmp(tgt2, me, sizeof(me)) != 0) {
                ESP_LOGD(TAG, "fleet: for '%s', not me ('%s')",
                         c.target, me);
                continue;
            }
            bool dup = false;
            for (int i = 0; i < 4; i++) {
                if (s_cmd_seen_seq[i] == c.seq &&
                    strncmp(s_cmd_seen_from[i], c.from, 16) == 0) {
                    dup = true;
                }
            }
            if (dup) {
                s_ctr_drop_dup++;
                ESP_LOGD(TAG, "fleet: dup seq %u from %s", (unsigned)c.seq,
                         c.from);
                continue;
            }
            s_ctr_cmd_rx++;
            static int wr = 0;
            s_cmd_seen_seq[wr] = c.seq;
            strlcpy(s_cmd_seen_from[wr], c.from, 16);
            wr = (wr + 1) % 4;
            printf("\n[fleet:%s] %s\n", c.from, c.line);
            /* deadline execution: run it when everyone runs it */
            defer_line(c.line, c.exec_at, c.from, c.target[0] == 0,
                       true);                  /* signed: whm_sync_exec_signed */
            continue;
        }
        if (rbuf[5] == 19 && (n == (int)sizeof(whm_fres_t) ||
                              n == (int)sizeof(whm_fres_t) + 16)) {
            /* THE RESULT LINE (rc6): a panel's answer to a line this
               console sent - sealed; for me alone; once */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_fres_t), "fleet result"))
                continue;
            whm_fres_t r;
            memcpy(&r, rbuf, sizeof(r));
            r.from[15] = 0; r.to[15] = 0; r.line[47] = 0; r.out[159] = 0;
            char me7[17] = "";
            my_name(me7, sizeof(me7));
            if (strncasecmp(r.to, me7, 16) != 0 ||
                strncmp(r.from, me7, 16) == 0) continue;
            EXT_RAM_BSS_ATTR static struct { char nm[16]; uint32_t seq; }
                seen7[8];
            static uint8_t w7;
            bool dup7 = false;
            for (int i = 0; i < 8; i++)
                if (seen7[i].seq == r.seq && !strncmp(seen7[i].nm, r.from, 16))
                    dup7 = true;
            if (dup7) continue;
            seen7[w7].seq = r.seq;
            strlcpy(seen7[w7].nm, r.from, 16);
            w7 = (uint8_t)((w7 + 1) & 7);
            for (char *p = r.out; *p; p++)      /* print what is printable */
                if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e) *p = '?';
            for (char *p = r.line; *p; p++)
                if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e) *p = '?';
            if (r.rc)
                whm_ltsf("[%s] %s -> rc %d: %s\n", r.from, r.line, (int)r.rc, r.out);
            else
                whm_ltsf("[%s] %s -> %s\n", r.from, r.line, r.out);
            continue;
        }
        if (rbuf[5] == 9 && (n == (int)sizeof(whm_wkb_t) || n == (int)sizeof(whm_wkb_t) + 16)) {
            if (!seal_rx(rbuf, n, (int)sizeof(whm_wkb_t), "keyframe")) continue;
            whm_wkb_t w;
            memcpy(&w, rbuf, sizeof(w));
            w.from[15] = 0;            /* 16-char names: no NUL on wire */
            char me6[17] = "";
            my_name(me6, sizeof(me6));
            if (strcmp(w.from, me6) != 0) {
                static char kf_from[16];
                static uint32_t kf_step;
                if (w.seq != kf_step || strncmp(kf_from, w.from, 16)) {
                    kf_step = w.seq;             /* the first copy of a */
                    memcpy(kf_from, w.from, 16); /* step: the unicast one */
                    owd_note(w.tsf);
                }
                whm_ui_wkb_rx(w.owner, w.x, w.y, w.st, w.dir,
                              w.timer, w.seq, w.tsf, w.tgt, w.vx,
                              w.vy, w.spd, w.sdir,
                              w.phase, w.turn_cd, w.fresh);
            }
            continue;
        }
        /* THE NESTING SCAR (architecture review B-1, 0.73.1): the type-10,
           -33 and -11 handlers below lived INSIDE the type-9 block above,
           after its sender check - where rbuf[5] is necessarily 9. The
           indentation hid it; none of them ever ran on any panel. Walk
           inputs (web, pad, console, watch) only moved the walker on the
           unit that owned it; no CAM SNAP ever applied; and a solo knock
           never reached another panel - 0.72.7 blamed firmware skew, and
           was wrong: its "rx audit" read each handler but never checked
           where it sat. */
        if (rbuf[5] == 10 &&
            (n == (int)sizeof(whm_wkp_t) ||
             n == (int)sizeof(whm_wkp_t) + 16)) {
            /* the 24/40 relic predates the int64 anchor in the
               struct - every cam packet size-dropped SILENTLY and
               the 1.5px belt never ran (field: 4.3px split, zero
               CAM SNAP prints). sizeof is the only law. */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_wkp_t),
                         "wkparams")) continue;
            float c10;
            int64_t a10;
            uint32_t s10;
            memcpy(&a10, rbuf + 8, 8);     /* the owner's window */
            memcpy(&c10, rbuf + 16, 4);    /* cam POSITION (owner) */
            memcpy(&s10, rbuf + 24, 4);    /* ...after s10 increments */
            /* posted, never applied here (0.74.0): the render task
               compares it at its step - see whm_ui_cam_set */
            whm_ui_cam_set(a10, s10, c10);
            continue;
        }
        if (rbuf[5] == 33 &&
            (n == (int)sizeof(whm_mx_t) ||
             n == (int)sizeof(whm_mx_t) + 16)) {
            if (!seal_rx(rbuf, n, (int)sizeof(whm_mx_t), "mx"))
                continue;
            whm_mx_t mx;
            memcpy(&mx, rbuf, sizeof(mx));
            char me9[17] = "";
            my_name(me9, sizeof(me9));
            if (strncmp(mx.from, me9, 16) != 0) {
                static uint8_t mx_seen[4];
                static char mx_who[4][16];
                bool dup = false;
                for (int i9 = 0; i9 < 4; i9++)
                    if (mx_seen[i9] == mx.seq &&
                        strncmp(mx_who[i9], mx.from, 16) == 0)
                        { dup = true; break; }
                if (!dup) {
                    static uint8_t mw9;
                    mx_seen[mw9] = mx.seq;
                    memcpy(mx_who[mw9], mx.from, 16);
                    mw9 = (uint8_t)((mw9 + 1) & 3);
                    extern void whm_ui_mx_net(uint8_t);
                    whm_ui_mx_net(mx.mode);
                }
            }
            continue;
        }
        if (rbuf[5] == 11 &&
            (n == (int)sizeof(whm_wki_t) || n == (int)sizeof(whm_wki_t) + 16 ||
             n == (int)sizeof(whm_wki3_t) ||
             n == (int)sizeof(whm_wki3_t) + 16)) {
            /* by EXACT size (0.74.2 review #5): a sealed v2 input is 52
               bytes, which ">= 44" took for v3 and dropped silently -
               a keyed 0.74.1 panel's inputs never reached the walker */
            bool v3 = n == (int)sizeof(whm_wki3_t) ||
                      n == (int)sizeof(whm_wki3_t) + 16;
            if (!seal_rx(rbuf, n, v3 ? (int)sizeof(whm_wki3_t)
                                     : (int)sizeof(whm_wki_t),
                         "wkinput")) continue;
            whm_wki_t ki;
            memcpy(&ki, rbuf, sizeof(ki));
            int64_t an3 = -1;                 /* v2: the receiver infers */
            if (v3) memcpy(&an3, rbuf + sizeof(whm_wki_t), sizeof(an3));
            char me2[16];
            my_name(me2, sizeof(me2));
            if (strncmp(ki.from, me2, sizeof(me2)) != 0) {
                bool dup = false;
                for (int i2 = 0; i2 < 4; i2++)
                    if (s_wki_seen_seq[i2] == ki.seq &&
                        strncmp(s_wki_seen_from[i2], ki.from,
                                16) == 0) { dup = true; break; }
                if (!dup) {
                    static uint8_t wr2;
                    s_wki_seen_seq[wr2] = ki.seq;
                    memcpy(s_wki_seen_from[wr2], ki.from, 16);
                    wr2 = (uint8_t)((wr2 + 1) & 3);
                    if (v3)
                        whm_ui_walk_input_rx2(ki.act, an3, ki.exec_step,
                                              ki.arg);
                    else
                        whm_ui_walk_input_rx(ki.act, ki.exec_step,
                                             ki.arg);
                }
            }
            continue;
        }
        if (rbuf[5] == 15) {
            /* LIVE fragment, layout 4: the door is exact - header + plen,
               or that + the 16 B seal - and so is every field after it
               (whm_media_live_frag). A short read, a v2 header (lver 0),
               another layout (rc2's 3), a flag this firmware does not know
               or a plen that disagrees with the datagram never gets in. */
            whm_frame_t fr = { 0 };
            int base = -1;
            if (n >= (int)sizeof(fr)) {
                memcpy(&fr, rbuf, sizeof(fr));
                base = (int)sizeof(fr) + fr.plen;
            }
            if (base < 0 || fr.lver != T15_LVER ||
                (fr.flags & ~T15_F_ENC) ||
                fr.plen > WHM_LIVE_FRAG_PAY ||
                (n != base && n != base + 16)) {
                s_t15_door++;
                static int64_t warn15;
                int64_t nw = esp_timer_get_time();
                if (nw - warn15 > 10000000LL) {
                    warn15 = nw;
                    whm_ltsf("fleet: DROP type-15 %dB, layout %u flags "
                           "0x%02x (this firmware's: %u) - mixed firmware? "
                           "flash all units\n", n, n > 6 ? rbuf[6] : 0,
                           n > 7 ? rbuf[7] : 0, (unsigned)T15_LVER);
                }
                continue;
            }
            if (!seal_rx(rbuf, n, base, "live")) { s_t15_door++; continue; }
            fr.from[15] = 0;
            char me15[17] = "";
            my_name(me15, sizeof(me15));
            if (strncmp(fr.from, me15, 16) == 0) continue;   /* own echo */
            s_t15_rx++;
            whm_media_live_frag(fr.from, fr.seq,
                                (uint8_t)(fr.flags & T15_F_ENC), fr.frag_i,
                                fr.frag_n, fr.w, fr.h, fr.total, fr.due,
                                rbuf + sizeof(fr), fr.plen);
            continue;
        }
        if (rbuf[5] == 20) {
            /* (rc4) LIVE SOUND, layout 1: the door is exact - header +
               plen, or that + the seal; 1..10 packets, each a whole Opus
               packet of 20 ms (whm_la_bundle_ok: framing, lengths, the
               bytes add up). Sealed or nothing once keyed (seal_rx). */
            whm_aud_t ah = { 0 };
            int base = -1;
            if (n >= (int)sizeof(ah)) {
                memcpy(&ah, rbuf, sizeof(ah));
                base = (int)sizeof(ah) + ah.plen;
            }
            if (base < 0 || ah.lver != T20_LVER ||
                ah.plen > WHM_LIVE_FRAG_PAY || (n != base && n != base + 16) ||
                ah.npk < 1 || ah.npk > WHM_LA_POST_MAX ||
                ah.skip > WHM_LA_SKIP_MAX || ah.idx < 0) {
                s_t20_door++;
                static int64_t warn20;
                int64_t nw = esp_timer_get_time();
                if (nw - warn20 > 10000000LL) {
                    warn20 = nw;
                    whm_ltsf("fleet: DROP type-20 %dB, layout %u (this "
                             "firmware's: %u) - mixed firmware? flash all "
                             "units\n", n, n > 6 ? rbuf[6] : 0,
                             (unsigned)T20_LVER);
                }
                continue;
            }
            if (!seal_rx(rbuf, n, base, "sound")) { s_t20_door++; continue; }
            if (!whm_la_bundle_ok(rbuf + sizeof(ah), ah.plen, ah.npk)) {
                s_t20_door++;
                continue;
            }
            ah.from[15] = 0;
            char me20[17] = "";
            my_name(me20, sizeof(me20));
            if (strncmp(ah.from, me20, 16) == 0) continue;   /* own echo */
            s_t20_rx++;
            whm_la_rx(ah.from, ah.sid, ah.idx, ah.due, ah.skip,
                      rbuf + sizeof(ah), ah.plen, ah.npk);
            continue;
        }
        if (rbuf[5] == 17 && (n == 12 || n == 12 + 16)) {
            /* the anchor's dayclock: its sky's minute of day - how a
               panel learns the fleet sky's zone (0.74.1, FS-6) */
            if (!seal_rx(rbuf, n, 12, "dayclock")) continue;
            uint16_t md;
            memcpy(&md, rbuf + 8, 2);
            whm_ui_sky_dayclock(md);
            continue;
        }
        if (rbuf[5] == 18 && n >= (int)sizeof(whm_wld_t)) {
            whm_wld_t h18;
            memcpy(&h18, rbuf, sizeof(h18));
            int base18 = (int)sizeof(whm_wld_t) + (int)h18.len;
            if (h18.len > WHM_WORLD_MAX ||
                (n != base18 && n != base18 + 16)) {
                s_ctr_drop_size++;
                continue;
            }
            /* SEALED OR NOTHING (0.74.2 review #2): WORLD is adopted byte
               for byte, and it was born sealed - no old sender depends on
               grace - so a keyed panel takes no unsealed one */
            if (n == base18 && kf_have()) {
                seal_say(0, "SEAL: unsealed %s refused (a keyed panel "
                         "takes it sealed only)", "WORLD");
                continue;
            }
            if (!seal_rx(rbuf, n, base18, "world")) continue;
            whm_ui_world_rx(h18.anchor, h18.owner, h18.n_in,
                            rbuf + sizeof(whm_wld_t), h18.len);
            continue;
        }
        if (rbuf[5] == 16 &&
            (n == (int)sizeof(whm_org_t) ||
             n == (int)sizeof(whm_org_t) + 16)) {
            /* sizeof is the only law - born obeying it */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_org_t),
                         "oracle")) continue;
            const whm_org_t *o9 = (const whm_org_t *)rbuf;
            whm_ui_oracle_rx(o9->step, o9->a8, o9->h, o9->hs);
            continue;
        }
        if (rbuf[5] == 14 && n == (int)sizeof(whm_kwrap_t)) {
            whm_kwrap_t wr; memcpy(&wr, rbuf, sizeof(wr));
            wr.from[15] = 0; wr.to[15] = 0;
            char me14[16];
            my_name(me14, sizeof(me14));
            if (strcasecmp(wr.to, me14) != 0) continue;    /* not for me */
            bool from_anchor =
                (strcasecmp(wr.from, s_anchor_name) == 0);
            /* the ANCHOR's wrap always wins - self-mints and stale keys
               yield (belt to the step-down wipe); a panel without a key
               takes one from any APPROVED panel (rc9: whm_pinx_get knows
               approved pins alone, and their exchange keys only from a
               signed IDENT or rc8's store - crypto_id.c) */
            if (kf_have() && !from_anchor) continue;
            uint8_t axpk[32], kp[32], nk[32];
            if (!whm_pinx_get(wr.from, axpk)) {
                uint32_t held;
                if (say_ok(SAY_WRAP, &held)) {
                    bool appr = whm_pin_approved(wr.from);   /* not held */
                    whm_lts_begin();
                    if (appr)
                        printf("SEAL: a keywrap from %s waits - its exchange "
                               "key comes with its next signed IDENT", wr.from);
                    else
                        printf("SEAL: a keywrap from %s ignored - %s is not "
                               "approved here ('keys'; 'keys approve %s <fp>')",
                               wr.from, wr.from, wr.from);
                    say_held(held);
                    whm_lts_end();
                }
                continue;
            }
            whm_id_xshared(axpk, kp);
            /* unlock into a TEMP - a failed unlock leaves the live key
               alone - and compare-before-adopt so the anchor's 3 s
               rebroadcast is silent when nothing changed (the x18 spam,
               retired). (rc8) The adopt is kf_set, under the key's lock:
               until rc8 it was a memcpy over the live key while other tasks
               sealed with it (M-8) */
            if (crypto_aead_unlock(nk, wr.mac, kp, wr.nonce, NULL, 0,
                                   wr.ct, 32) == 0) {
                uint8_t cur[32];
                bool had = kf_get(cur);
                bool chg = !had || memcmp(nk, cur, 32) != 0;
                crypto_wipe(cur, 32);
                if (chg) {
                    kf_set(nk);
                    s_key_rx_ms = ms_now();                 /* (rc13) */
                    whm_ltsf("SEAL: fleet key %s from %s\n",
                           had ? "updated" : "received", wr.from);
                }
            }
            crypto_wipe(nk, 32);
            crypto_wipe(kp, 32);
            continue;
        }
        if (rbuf[5] == 13 && (n == (int)sizeof(whm_idt_t) ||
                              n == (int)sizeof(whm_idt_t) + 64)) {
            /* IDENT: an identity, and (rc9) signed by it - pending until a
               person approves it; an approved pin's exchange key changes
               only through a signed one (crypto_id.c, whm_pin_ident) */
            whm_idt_t idr;
            memcpy(&idr, rbuf, sizeof(idr));
            if (!memchr(rbuf + offsetof(whm_idt_t, name), 0, 16))
                continue;                  /* the name signed is the one kept */
            char me13[16];
            my_name(me13, sizeof(me13));
            if (!strncmp(idr.name, me13, 16)) continue;   /* our own */
            bool sgn = n == (int)sizeof(whm_idt_t) + 64;
            int r = whm_pin_ident(idr.name, idr.pk, idr.xpk, rbuf,
                                  sizeof(whm_idt_t),
                                  sgn ? rbuf + sizeof(whm_idt_t) : NULL);
            char fp[17], fpo[17];
            whm_id_fp(idr.pk, fp);
            uint32_t held;
            switch (r) {
            case WHM_PI_PEND_NEW:
                if (say_ok(SAY_IDNEW, &held)) {
                    whm_lts_begin();
                    printf("identity: %s fp %s heard%s - not approved here; "
                           "'keys approve %s %s' once that matches 'keys' on "
                           "%s itself", idr.name, fp,
                           sgn ? "" : " (an unsigned rc8 IDENT)", idr.name, fp,
                           idr.name);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            case WHM_PI_PEND_FULL:
                if (say_ok(SAY_IDNEW, &held)) {
                    whm_lts_begin();
                    printf("identity: %s fp %s heard - not listed: %d "
                           "identities are pending already (a flood?); "
                           "approve it by its whole key ('keys' on %s prints "
                           "it)", idr.name, fp, WHM_PEND_MAX, idr.name);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            case WHM_PI_MISMATCH: {
                uint8_t pin[32];
                if (!whm_pin_get(idr.name, pin)) break;
                whm_id_fp(pin, fpo);
                if (say_ok(SAY_MISMATCH, &held)) {
                    whm_lts_begin();
                    printf("identity: MISMATCH for %s! approved fp %s, this "
                           "IDENT %s - REJECTED ('keys forget %s' only if you "
                           "re-keyed it on purpose)", idr.name, fpo, fp,
                           idr.name);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            }
            case WHM_PI_XREFUSED:
                if (say_ok(SAY_XREF, &held)) {
                    whm_lts_begin();
                    printf("identity: an unsigned IDENT for %s carries another "
                           "exchange key - ignored (rc9 takes one only "
                           "signed by %s's own key)", idr.name, idr.name);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            case WHM_PI_PEND_DISPUTED:
                if (say_ok(SAY_XREF, &held)) {
                    whm_lts_begin();
                    printf("identity: unsigned IDENTs for %s (fp %s) disagree "
                           "on its exchange key - an approval takes none; its "
                           "signed IDENT (rc9) will give it", idr.name, fp);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            case WHM_PI_BADSIG:
                if (say_ok(SAY_IDBAD, &held)) {
                    whm_lts_begin();
                    printf("identity: a signed IDENT for %s (fp %s) fails its "
                           "signature - ignored", idr.name, fp);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            case WHM_PI_BUSY:
                if (say_ok(SAY_BUSY, &held)) {
                    whm_lts_begin();
                    printf("identity: an IDENT for %s not checked - more than "
                           "10 signatures a second (a flood?)", idr.name);
                    say_held(held);
                    whm_lts_end();
                }
                break;
            case WHM_PI_XLEARNED:
                whm_ltsf("identity: %s's exchange key learned (signed IDENT)\n",
                         idr.name);
                break;
            case WHM_PI_XUPDATED:
                whm_ltsf("identity: %s's exchange key REPLACED (a signed IDENT "
                         "from its approved key)\n", idr.name);
                break;
            case WHM_PI_CONFIRMED:
                whm_ltsf("identity: %s's exchange key confirmed (signed IDENT)\n",
                         idr.name);
                break;
            default:
                break;                     /* same, seen, signed, bad name */
            }
            continue;
        }
        if (rbuf[5] == 8 && (n == (int)sizeof(whm_mab_t) || n == (int)sizeof(whm_mab_t) + 16)) {
            if (!seal_rx(rbuf, n, (int)sizeof(whm_mab_t), "beacon")) continue;
            whm_mab_t mb;
            memcpy(&mb, rbuf, sizeof(mb));
            mb.from[15] = 0;            /* 16-char names: no NUL on wire */
            char me5[17] = "";
            my_name(me5, sizeof(me5));
            if (strcmp(mb.from, me5) != 0) {
                if (n == (int)sizeof(whm_mab_t) + 16 && kf_have())
                    upeer_note(mb.from, from.sin_addr.s_addr,  /* tag ok, */
                               false, 0); /* but not bound to the address */
                whm_mp3_a_on_beacon(mb.from, mb.epoch, mb.tsf,
                                    mb.phase_us);
            }
            continue;
        }
        if (rbuf[5] == 7 && (n == (int)sizeof(whm_nye_t) ||
                             n == (int)sizeof(whm_nye_t) + 16)) {
            /* (rc9) sealed: it takes over every panel's display */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_nye_t), "NYE")) continue;
            whm_nye_t y;
            memcpy(&y, rbuf, sizeof(y));
            y.from[15] = 0;                /* 16-char names: no NUL on wire */
            y.tz[sizeof(y.tz) - 1] = 0;    /* (rc9) nor in a zone of 8 */
            char me4[17] = "";
            my_name(me4, sizeof(me4));
            if (strcmp(y.from, me4) != 0) {
                whm_ui_nye_join(y.from, y.tz, (int)y.year,
                                y.start_tsf);
            }
            continue;
        }
        if (rbuf[5] == 6 && (n == (int)sizeof(whm_djb_t) ||
                             n == (int)sizeof(whm_djb_t) + 16)) {
            /* (rc9) sealed: it makes every panel tune in to the sender */
            if (!seal_rx(rbuf, n, (int)sizeof(whm_djb_t), "DJ")) continue;
            whm_djb_t d;
            memcpy(&d, rbuf, sizeof(d));
            d.from[15] = 0;             /* 16-char fields: no NUL on wire - */
            d.title[63] = 0;            /* the follower strlcpy()s both */
            char me3[17] = "";
            my_name(me3, sizeof(me3));
            if (strcmp(d.from, me3) != 0) {
                whm_mp3_b_on_pkt(d.from, d.rate, d.ch,
                                 d.playing != 0, d.title);
            }
            continue;
        }
        if (rbuf[5] == 1 && n == ANNV_LEN + 16) {
            /* the verified copy (0.74.2): the announce and its extension,
               sealed with the fleet key over both and the address they
               came from */
            uint8_t t[16];
            if (!ann_tag(rbuf, ANNV_LEN, from.sin_addr.s_addr, t)) {
                /* (rc13) no key here: a keyed fleet is (election_tick's
                   kwait), if the name it carries is an approved one */
                char kn[17];
                memcpy(kn, rbuf + offsetof(whm_ann_t, name), 16);
                kn[16] = 0;
                if (whm_pin_approved(kn)) s_keyed_heard_ms = ms_now();
                continue;
            }
            if (crypto_verify16(rbuf + ANNV_LEN, t) != 0) {
                static int64_t warned;
                int64_t nw = esp_timer_get_time();
                if (!warned || nw - warned > 60000000LL) {
                    warned = nw;
                    uint32_t a = ntohl(from.sin_addr.s_addr);
                    whm_ltsf("SEAL: an announce copy from %u.%u.%u.%u fails "
                             "its tag (another key, or replayed from a new "
                             "address) - not trusted\n", (unsigned)(a >> 24),
                             (unsigned)((a >> 16) & 255),
                             (unsigned)((a >> 8) & 255), (unsigned)(a & 255));
                }
                continue;
            }
            whm_ann_t vp;
            whm_annx_t vx;
            memcpy(&vp, rbuf, sizeof(vp));
            memcpy(&vx, rbuf + sizeof(vp), sizeof(vx));
            char me6[16];
            my_name(me6, sizeof(me6));
            if (strncmp(vp.name, me6, sizeof(vp.name)) == 0) continue;
            /* (rc16) from another access point: another clock. Kept apart,
               and what else_decide moves this panel by */
            uint16_t ap_me = whm_wifi_ap16();
            if (vx.ap16 && ap_me && vx.ap16 != ap_me) {
                else_note(vp.name, vp.rsv, vx.ap16, vp.tsf_us);
                static uint32_t said_ms;
                uint32_t nm_ = ms_now();
                if (!said_ms || (uint32_t)(nm_ - said_ms) > 60000u) {
                    said_ms = nm_;
                    int64_t mt = whm_wifi_tsf_now();
                    whm_ltsf("FLEET: '%.16s' is on another access point (..:%02x:%02x; "
                             "this panel ..:%02x:%02x) - its clock is %+lld ms from "
                             "ours: its announces are not used here\n", vp.name,
                             (unsigned)(vx.ap16 >> 8), (unsigned)(vx.ap16 & 255),
                             (unsigned)(ap_me >> 8), (unsigned)(ap_me & 255),
                             (long long)(mt > 0 ? (vp.tsf_us - mt) / 1000 : 0));
                }
                else_decide();
                continue;
            }
            ann_why_t aw;
            if (!ann_fresh(vp.name, vp.tsf_us, &aw)) {     /* review #11 */
                static int64_t said;
                int64_t nw = esp_timer_get_time();
                s_ann_stale++;
                if (!said || nw - said > 60000000LL) {
                    said = nw;
                    /* (rc8, M-7) with what it was judged on */
                    if (aw.why == 1)
                        whm_ltsf("SEAL: a stale or repeated announce copy from "
                                 "'%.16s' - not used: no shared clock (its TSF "
                                 "%lld, ours %lld) (%lu so far)\n", vp.name,
                                 (long long)aw.tsf, (long long)aw.now,
                                 (unsigned long)s_ann_stale);
                    else if (aw.why == 2)
                        whm_ltsf("SEAL: a stale or repeated announce copy from "
                                 "'%.16s' - not used: its TSF is %+lld ms from "
                                 "ours (2 s at most) (%lu so far)\n", vp.name,
                                 (long long)((aw.tsf - aw.now) / 1000),
                                 (unsigned long)s_ann_stale);
                    else
                        whm_ltsf("SEAL: a stale or repeated announce copy from "
                                 "'%.16s' - not used: its TSF %lld is not after "
                                 "the last copy's %lld (%lu so far)\n", vp.name,
                                 (long long)aw.tsf, (long long)aw.last,
                                 (unsigned long)s_ann_stale);
                }
                continue;
            }
            else_forget(vp.name);                          /* (rc16) it is here */
            upeer_note(vp.name, from.sin_addr.s_addr, true, vx.owd_p95_q);
            /* (rc9, B-4) a panel with the key takes the election's claims
               and the wall clock from verified copies alone (note_peer,
               best_live_claim, maybe_take_wall_clock) */
            note_peer(&vp, true);
            maybe_take_wall_clock(&vp, true);
            continue;
        }
        if (rbuf[5] != 1 || n != (int)sizeof(whm_ann_t)) continue;
        s_ctr_rx_ann++;
        whm_ann_t p;
        memcpy(&p, rbuf, sizeof(p));
        char me_name[16];
        my_name(me_name, sizeof(me_name));
        if (strncmp(p.name, me_name, sizeof(p.name)) == 0) {
            continue;                       /* our own broadcast */
        }
        note_peer(&p, false);
        upeer_note(p.name, from.sin_addr.s_addr, false, 0); /* unicast table */
        maybe_take_wall_clock(&p, false);
    }
}

/* ------------------------------------------------------------- election
 * Bully-lite over announces, infra (SM_AUTO) mode only:
 *  - claim = a fresh announce with role==CONDUCTOR; rank = (prio, name),
 *    name lexical as the deterministic tiebreak; a `sync follow <name>`
 *    pin outranks everything while that name is alive.
 *  - no fresh claim for a while on the network and prio>0 -> self-promote:
 *    (rc12) 3 s, then 20 ms for each step of prio below 255, then up to
 *    2 s hashed from our name (equal prios don't stampede): 'sync anchor's
 *    200 waits 4.1-6.1 s, the default 100 6.1-8.1 s - a prio 100 steps
 *    higher always claims first. Until rc11 the wait was 3-6 s from the
 *    name alone, so a fleet powered up together took the anchor its names
 *    hashed to (Three, before One's 200).
 *  - claiming and a strictly better claim stays fresh -> step down.
 *  - (rc12) A HIGHER PRIO TAKES OVER. A member whose prio is strictly
 *    above the live anchor's, holding the fleet key (so the claim it
 *    weighs is verified, and it brings the fleet's own key: no mint, no
 *    split), on the network, not pinned to that anchor, claims once that
 *    has held PREEMPT_HOLD_US (+ the same 20 ms a step) - and the anchor
 *    steps down by the rule above. Until rc11 nothing did this (this
 *    comment said a better unit returning takes over; no path did): a
 *    member never claimed while any anchor was live. Equal prios keep the
 *    anchor they have.
 * SoftAP mode (SM_SOFTAP) never elects: the conductor IS the radio. */

#define CLAIM_FRESH_US   8000000LL
#define PREEMPT_HOLD_US 10000000LL       /* the anchor's claim stood longer
                                            than the freshness window */
static int64_t s_outrank_since;          /* when this member began to
                                            outrank the live anchor, 0 none */
static bool claim_rank_gt(uint8_t ap, const char *an,
                          uint8_t bp, const char *bn)
{
    if (s_pin_name[0]) {                  /* pin outranks while alive */
        bool a_pin = strncmp(an, s_pin_name, 16) == 0;
        bool b_pin = strncmp(bn, s_pin_name, 16) == 0;
        if (a_pin != b_pin) return a_pin;
    }
    if (ap != bp) return ap > bp;
    return strncmp(an, bn, 16) > 0;
}

static bool best_live_claim(uint8_t *prio, char *name, size_t nlen)
{
    int64_t now = esp_timer_get_time();
    bool have = false;
    uint8_t bp = 0;
    char bn[16] = "";
    bool keyed = kf_have();                /* (rc9, B-4) verified claims */
    for (int i = 0; i < PEER_MAX; i++) {
        if (!s_peers[i].name[0]) continue;
        if ((s_peers[i].role & 0x7F) != WHM_SYNC_CONDUCTOR)
            continue;      /* bit7 = anchor label; claims
                              rank on the low bits */
        int64_t seen = keyed ? s_peers[i].v_us : s_peers[i].last_us;
        if (!seen || now - seen > CLAIM_FRESH_US) continue;
        if (!have || claim_rank_gt(s_peers[i].prio, s_peers[i].name,
                                   bp, bn)) {
            bp = s_peers[i].prio;
            strlcpy(bn, s_peers[i].name, sizeof(bn));
            have = true;
        }
    }
    if (have) {
        *prio = bp;
        strlcpy(name, bn, nlen);
    }
    return have;
}

/* on the network: a station with an address (or this panel's own AP) */
static bool net_up(void)
{
    return !whm_wifi_is_sta() || whm_wifi_connected();
}

static void election_tick(void)
{
    if (s_smode != SM_AUTO) return;
    int64_t now = esp_timer_get_time();
    bool net = net_up();
    if (net) s_net_seen = true;
    if (!net) s_net_since = 0;
    else if (!s_net_since) s_net_since = now;
    char me[16];
    my_name(me, sizeof(me));
    uint8_t bp;
    char bn[16];
    bool claim = best_live_claim(&bp, bn, sizeof(bn));

    if (s_role == WHM_SYNC_CONDUCTOR) {
        if (kwait_now(now)) {                /* (rc13) it claimed before it
                                                heard them: no key of its own */
            s_role = WHM_SYNC_MEMBER;
            s_wall_applied = false;          /* as any step-down */
            s_promote_at = 0;
            mdns_role_update();
            ESP_LOGI(TAG, "stepping down: a keyed fleet is here - no key of "
                     "my own; waiting for its anchor's keywrap");
            return;
        }
        if (claim && claim_rank_gt(bp, bn, s_prio, me)) {
            s_role = WHM_SYNC_MEMBER;
            s_wall_applied = false;
            strlcpy(s_anchor_name, bn, sizeof(s_anchor_name));
            strlcpy(s_peer_name, bn, sizeof(s_peer_name));
            s_last_cond_us = now;    /* election stepdown now fills
                                        the member-view fields the
                                        follow path always set -
                                        no more "member of ?" */
            mdns_role_update();
            ESP_LOGI(TAG, "stepping down: '%s' (prio %u) outranks me",
                     bn, (unsigned)bp);
            /* ONE KEY TO BIND THEM: a lonely boot election let a panel
               mint before hearing the real anchor - two keys split the
               fleet (field log: every beacon BAD TAG, servo railed -150 on
               pure formula). Until rc7 the step-down wiped the key and
               waited for the anchor's keywrap (every 3 s) - a gap of up to
               3 s with no key even when it held the fleet's own, as after
               'sync anchor' on another panel. (rc7) The election now waits
               for the network and a new anchor mints only once its claim
               has stood (CLAIM_HOLD_US), so a stepping-down panel keeps
               the key it has: the anchor's wrap replaces it if it differs
               (the wrap from the anchor always wins, compared first). */
            if (kf_have()) {
                whm_ltsf("SEAL: stepping down - keeping the fleet key "
                       "until %s's keywrap (it replaces it if different)\n", bn);
            }
        }
        return;
    }
    if (claim) {
        s_kwait_since = 0;                 /* (rc13) an anchor heard */
        s_kwait_out = false;
        if (strncmp(s_anchor_name, bn, sizeof(s_anchor_name)) != 0) {
            strlcpy(s_anchor_name, bn, sizeof(s_anchor_name));
            strlcpy(s_peer_name, bn, sizeof(s_peer_name));
            s_wall_applied = false;
            ESP_LOGI(TAG, "anchor: '%s' (prio %u)", bn, (unsigned)bp);
        }
        s_last_cond_us = now;        /* any live claim = leader
                                        heard; keeps "heard Xs
                                        ago" honest for members */
        s_promote_at = 0;
        /* (rc12) a higher prio takes over (above) */
        bool pinned = s_pin_name[0] && strncmp(s_pin_name, bn, 16) == 0;
        if (s_prio > bp && net && kf_have() && !pinned) {
            int64_t hold = PREEMPT_HOLD_US + (int64_t)(255 - s_prio) * 20000LL;
            if (!s_outrank_since) {
                s_outrank_since = now;
                ESP_LOGI(TAG, "prio %u above anchor '%s' (%u) - taking over "
                         "after %lld.%lld s if it holds", (unsigned)s_prio, bn,
                         (unsigned)bp, (long long)(hold / 1000000),
                         (long long)(hold / 100000 % 10));
            } else if (now - s_outrank_since >= hold) {
                s_outrank_since = 0;
                s_role = WHM_SYNC_CONDUCTOR;
                strlcpy(s_anchor_name, me, sizeof(s_anchor_name));
                mdns_role_update();
                ESP_LOGI(TAG, "taking over from '%s': prio %u above its %u",
                         bn, (unsigned)s_prio, (unsigned)bp);
            }
        } else {
            s_outrank_since = 0;
        }
        return;
    }
    /* no live anchor */
    if (kf_have() && key_settling())
        return;                            /* (rc13) a new key's first ticks */
    s_outrank_since = 0;
    if (s_prio == 0) return;               /* follower-only */
    if (kwait_now(now)) {                  /* (rc13) its fleet's anchor's key */
        s_promote_at = 0;
        return;
    }
    /* (rc7) THE ELECTION WAITS FOR THE NETWORK. A panel that booted before
       its Wi-Fi was up heard no one, made itself anchor and minted a fleet
       key, then outranked the anchor it found (the rc6 bench: One, 8 s
       after a flash, before Wi-Fi - then seconds of BAD TAG). The count-
       down runs only on the network, so a panel listens there 3 s first
       (and more: rc12's wait above).
       Off it, a panel that has been on it waits (a router reboot elects no
       one); one never on it elects after 60 s, as a panel on its own. */
    if (!net && (s_net_seen || now < ELECT_NET_WAIT_US)) {
        if (s_promote_at)
            ESP_LOGI(TAG, "election held: not on the network");
        s_promote_at = 0;
        return;
    }
    if (!s_promote_at) {
        uint32_t h = 5381;
        for (const char *p = me; *p; p++) h = h * 33 + (uint8_t)*p;
        s_promote_at = now + 3000000LL + (int64_t)(255 - s_prio) * 20000LL
                       + (int64_t)(h % 2000) * 1000LL;      /* (rc12) */
        ESP_LOGI(TAG, "no anchor heard - election in %lldms",
                 (long long)((s_promote_at - now) / 1000));
        return;
    }
    if (now >= s_promote_at) {
        s_role = WHM_SYNC_CONDUCTOR;
        s_promote_at = 0;
        strlcpy(s_anchor_name, me, sizeof(s_anchor_name));
        mdns_role_update();
        ESP_LOGI(TAG, "promoted to anchor (prio %u)", (unsigned)s_prio);
    }
}

const char *whm_sync_anchor_name(void)
{
    if (s_role == WHM_SYNC_CONDUCTOR) {
        static char me[16];
        my_name(me, sizeof(me));
        return me;
    }
    return s_anchor_name[0] ? s_anchor_name : "?";
}

uint8_t whm_sync_prio(void) { return s_prio; }
int whm_sync_mode(void) { return (int)s_smode; }

/* --------------------------------------------------------------- public */

esp_err_t whm_sync_init(void)
{
    whm_nap_init();                        /* the fan-out's blocking waits */
    if (!s_tok_mx) s_tok_mx = xSemaphoreCreateMutex();   /* the token's */
    sec_load();                            /* (rc9) once, here: no task reads
                                              the mode from NVS later */
    uint8_t r = 0, m = 0, pr = 100;
    whm_settings_get_u8("sync_role", &r);
    whm_settings_get_u8("sync_mode", &m);
    whm_settings_get_u8("sync_prio", &pr);
    s_prio = pr;
    if (m <= SM_AUTO) s_smode = (sync_mode_t)m;
    if (!m && r) s_smode = SM_SOFTAP;      /* legacy role-only NVS */
    if (r <= WHM_SYNC_MEMBER) s_role = (whm_sync_role_t)r;
    if (s_smode == SM_AUTO) s_role = WHM_SYNC_MEMBER;  /* re-elect fresh */
    whm_settings_get_str("sync_peer", s_peer_name, sizeof(s_peer_name));
    strlcpy(s_pin_name, s_peer_name, sizeof(s_pin_name));   /* (rc12) */

    if (mdns_init() == ESP_OK) {
        char nm[16];
        my_name(nm, sizeof(nm));
        mdns_hostname_set(nm);
        mdns_instance_name_set(nm);
        mdns_txt_item_t txt[2] = {
            { "role", (char *)role_name((uint8_t)s_role) },
            { "fw", WHM_VERSION_STR },
        };
        mdns_service_add("WHM-LINK", "_whm-link", "_udp", WHM_SYNC_PORT,
                         txt, 2);
        ESP_LOGI(TAG, "mDNS: %s.local, _whm-link._udp/%d", nm,
                 WHM_SYNC_PORT);
    }

    /* rx back on PSRAM: its only flash touch (name lookups) now rides
       the NVS broker, so the doctrine below is satisfied - and the
       6K stays with internal heap where it belongs. */
    {   /* THE HIGH GROUND (owner: "I wish we could shim all the
           non-system calls so we didn't have to chase them one by
           one") - granted structurally: instead of shimming N call
           sites, the CALLER moves. recv_task ran on a PSRAM stack
           from the 24KB-internal era; depth-7 returned 81KB, so it
           now runs on internal RAM and every flash touch from this
           task - writes, reads, and the NVS library's own lazy page
           compaction (nvs_page:895, the READ that crashed us) - is
           safe by construction, forever. */
        BaseType_t rh = xTaskCreatePinnedToCore(recv_task,
                            "whm_sync_rx", 6144, NULL, 8, NULL, 0);
        if (rh != pdPASS) {
            printf("sync: rx task FAILED to start (internal=%u "
                   "free)\n",
                   (unsigned)heap_caps_get_free_size(
                       MALLOC_CAP_INTERNAL));
        }
    }

    /* DOCTRINE (learned via cache_utils assert): PSRAM stacks ONLY for
       tasks that never touch spi_flash/NVS - flash ops disable cache,
       making PSRAM unreachable mid-call. mp3 qualifies (SD+I2S only).
       rx and exec run console commands and name/NVS lookups: INTERNAL. */
    if (xTaskCreate(fleet_exec_task, "fleet_exec", 4608, NULL, 4,
                    &s_fexec_task)
        != pdPASS) {
        whm_ltsf("fleet: exec task FAILED to start (internal=%u free) - "
               "commands would queue forever\n",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    } else {
        printf("whmcast: cmd v2 (%d bytes), exec internal / rx PSRAM "
               "via NVS broker, deadline exec up "
               "(internal stack, flash-safe)\n",
               (int)sizeof(whm_cmd_t));
    }
    /* RAM AUDIT w1: PSRAM stack - UDP announce, no flash ops */
    xTaskCreateWithCaps(announce_task, "whm_sync_tx", 4096, NULL, 5,
                        NULL, MALLOC_CAP_SPIRAM);
    /* (rc7) THE SENDER: the display task's packets go out from here - core
       0 beside Wi-Fi, above the app tasks there (rx 8), below tcpip (18)
       and Wi-Fi (23). PSRAM stack: it seals and sends, no flash op */
    if (xTaskCreatePinnedToCoreWithCaps(net_tx_task, "whm_net_tx", 4096,
                                        NULL, 12, &s_txq_task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_txq_task = NULL;
        printf("sync: sender task FAILED to start - the display task "
               "sends for itself\n");
    }
    /* (0.76.0-rc3) THE LIVE SENDER: a cast's fan-out, off httpd - core 0
       beside Wi-Fi, below the sender (12), above the receiver (8) and
       httpd (5). PSRAM stack: it seals and sends, no flash op, no Wi-Fi
       API call (httpd reads the TSF for it) */
    if (xTaskCreatePinnedToCoreWithCaps(live_tx_task, "whm_live_tx", 4096,
                                        NULL, 10, &s_lvq_task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_lvq_task = NULL;
        printf("sync: live sender task FAILED to start - httpd fans each "
               "frame out before it replies\n");
    }

    if (s_smode == SM_SOFTAP && s_role == WHM_SYNC_CONDUCTOR) {
        whm_wifi_softap(NULL, NULL);       /* resume conducting the AP */
        ESP_LOGI(TAG, "resuming as SoftAP conductor");
    } else if (s_smode == SM_AUTO) {
        ESP_LOGI(TAG, "auto mode: prio %u, electing (STA rejoin via "
                      "saved wifi creds)", (unsigned)s_prio);
    } else if (s_role == WHM_SYNC_MEMBER) {
        ESP_LOGI(TAG, "member of '%s' (STA rejoin via saved wifi creds)",
                 s_peer_name[0] ? s_peer_name : "?");
    }
    return ESP_OK;
}

esp_err_t whm_sync_set_prio(uint8_t prio)
{
    s_prio = prio;
    whm_settings_set_u8("sync_prio", prio);
    if (prio == 0 && s_role == WHM_SYNC_CONDUCTOR && s_smode == SM_AUTO) {
        s_role = WHM_SYNC_MEMBER;          /* abdicate immediately */
        s_wall_applied = false;
        mdns_role_update();
    }
    return ESP_OK;
}

esp_err_t whm_sync_auto(void)
{
    s_smode = SM_AUTO;
    s_role = WHM_SYNC_MEMBER;
    s_promote_at = 0;
    s_anchor_name[0] = 0;
    whm_settings_set_u8("sync_mode", SM_AUTO);
    whm_settings_set_u8("sync_role", (uint8_t)s_role);
    mdns_role_update();
    ESP_LOGI(TAG, "auto mode: electing (prio %u)", (unsigned)s_prio);
    return ESP_OK;
}

esp_err_t whm_sync_anchor(void)
{
    /* conductor role WITHOUT touching wifi: for flocks living on shared
       infrastructure - every STA on the same house AP inherits that AP's
       TSF, so the anchor math holds with zero SoftAP */
    s_smode = SM_AUTO;
    s_role = WHM_SYNC_CONDUCTOR;
    if (s_prio < 200) whm_sync_set_prio(200);
    whm_settings_set_u8("sync_mode", SM_AUTO);
    whm_settings_set_u8("sync_role", (uint8_t)WHM_SYNC_MEMBER);
    whm_settings_erase("sync_peer");
    s_peer_name[0] = 0;
    s_pin_name[0] = 0;
    strlcpy(s_anchor_name, "", sizeof(s_anchor_name));
    mdns_role_update();
    ESP_LOGI(TAG, "anchoring (prio %u) on current network (wifi "
                  "untouched; elections may preempt)", (unsigned)s_prio);
    return ESP_OK;
}

esp_err_t whm_sync_follow(const char *conductor_name)
{
    /* member with optional PIN: pinned name outranks all claims while
       alive; normal election resumes on its death */
    s_smode = SM_AUTO;
    s_role = WHM_SYNC_MEMBER;
    whm_settings_set_u8("sync_mode", SM_AUTO);
    whm_settings_set_u8("sync_role", (uint8_t)s_role);
    if (conductor_name && conductor_name[0]) {
        whm_settings_set_str("sync_peer", conductor_name);
        strlcpy(s_peer_name, conductor_name, sizeof(s_peer_name));
        strlcpy(s_pin_name, conductor_name, sizeof(s_pin_name));
    }
    s_wall_applied = false;
    mdns_role_update();
    ESP_LOGI(TAG, "following '%s' on current network",
             s_peer_name[0] ? s_peer_name : "any conductor");
    return ESP_OK;
}

bool whm_sync_wall_from_flock(void) { return s_wall_applied; }

void whm_sync_name_refresh(void)
{
    char nm[16];
    my_name(nm, sizeof(nm));
    mdns_hostname_set(nm);
    mdns_instance_name_set(nm);
}

const char *whm_sync_peer(void)
{
    return s_peer_name[0] ? s_peer_name : "?";
}

int64_t whm_sync_conductor_age_us(void)
{
    if (s_role != WHM_SYNC_MEMBER || !s_last_cond_us) return -1;
    return esp_timer_get_time() - s_last_cond_us;
}

esp_err_t whm_sync_conduct(void)
{
    ESP_RETURN_ON_ERROR(whm_wifi_softap(NULL, NULL), TAG, "softap");
    s_smode = SM_SOFTAP;
    s_role = WHM_SYNC_CONDUCTOR;
    whm_settings_set_u8("sync_mode", SM_SOFTAP);
    whm_settings_set_u8("sync_role", (uint8_t)s_role);
    whm_settings_erase("sync_peer");
    s_peer_name[0] = 0;
    s_pin_name[0] = 0;
    mdns_role_update();
    ESP_LOGI(TAG, "conducting: SSID %s, announcing on udp/%d",
             whm_wifi_ssid(), WHM_SYNC_PORT);
    return ESP_OK;
}

esp_err_t whm_sync_join(const char *conductor_name)
{
    if (!conductor_name || !conductor_name[0]) return ESP_ERR_INVALID_ARG;
    /* the conductor's SoftAP SSID is its bare node name */
    ESP_RETURN_ON_ERROR(whm_wifi_join(conductor_name,
                                      whm_wifi_ap_default_psk()),
                        TAG, "join");
    s_role = WHM_SYNC_MEMBER;
    whm_settings_set_u8("sync_role", (uint8_t)s_role);
    whm_settings_set_str("sync_peer", conductor_name);
    strlcpy(s_peer_name, conductor_name, sizeof(s_peer_name));
    strlcpy(s_pin_name, conductor_name, sizeof(s_pin_name));
    s_wall_applied = false;
    mdns_role_update();
    ESP_LOGI(TAG, "joining flock of '%s'", conductor_name);
    return ESP_OK;
}

esp_err_t whm_sync_off(void)
{
    s_role = WHM_SYNC_OFF;
    s_smode = SM_OFF;
    whm_settings_set_u8("sync_mode", 0);
    whm_settings_set_u8("sync_role", 0);
    whm_settings_erase("sync_peer");
    s_pin_name[0] = 0;                     /* (rc12) its pin, gone with it */
    mdns_role_update();
    ESP_LOGI(TAG, "sync role cleared (wifi left as-is)");
    return ESP_OK;
}

whm_sync_role_t whm_sync_role(void) { return s_role; }

static void mdns_role_update(void)
{
    mdns_service_txt_item_set("_whm-link", "_udp", "role",
                              role_name((uint8_t)s_role));
}

void whm_sync_discover_print(void)
{
    printf("browsing _whm-link._udp (1.5s)...\n");
    mdns_result_t *res = NULL;
    esp_err_t err = mdns_query_ptr("_whm-link", "_udp", 1500, 10, &res);
    if (err != ESP_OK || !res) {
        printf("  no nodes found\n");
        return;
    }
    for (mdns_result_t *r = res; r; r = r->next) {
        char ip[16] = "?";
        if (r->addr) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&r->addr->addr.u_addr.ip4));
        }
        const char *role = "?";
        for (size_t i = 0; i < r->txt_count; i++) {
            if (strcmp(r->txt[i].key, "role") == 0) role = r->txt[i].value;
        }
        printf("  %-15s %s.local  %s:%u  role=%s\n",
               r->instance_name ? r->instance_name : "?",
               r->hostname ? r->hostname : "?", ip, r->port, role);
    }
    mdns_query_results_free(res);
}

esp_err_t whm_sync_play_send(uint8_t flags, int64_t start_tsf,
                             int64_t start_us, const char *name,
                             const char *sha, int shots)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_play_t p = { 0 };
    memcpy(p.magic, "WHML", 4);
    p.ver = 2;
    p.type = 4;
    p.flags = flags;
    p.seq = next_seq();
    my_name(p.from, sizeof(p.from));
    p.start_tsf = start_tsf;
    p.start_us = start_us;
    strlcpy(p.name, name ? name : "", sizeof(p.name));
    if (sha) memcpy(p.sha, sha, strnlen(sha, sizeof(p.sha)));
    uint8_t sb9[sizeof(p) + 16];
    memcpy(sb9, &p, sizeof(p));
    int sl9 = seal_tx(sb9, (int)sizeof(p));
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    if (shots < 1) shots = 1;
    for (int i = 0; i < shots; i++) {   /* opening: x3; re-announce: x1
                                           (the player task must never
                                           sleep mid-stream) */
        sendto(s_sock, sb9, (size_t)sl9, 0, (struct sockaddr *)&dst,
               sizeof(dst));
        if (i + 1 < shots) vTaskDelay(pdMS_TO_TICKS(60));
    }
    return ESP_OK;
}

esp_err_t whm_sync_fleet_send(const char *line)
{
    return whm_sync_fleet_send_to(NULL, line);
}

#define FQ_N 4
EXT_RAM_BSS_ATTR static struct { char line[160]; int64_t at; char origin[16];
                bool bcast, sig; } s_fq[FQ_N];
static int64_t s_fq_last_at;
static volatile uint8_t s_fq_n = 0;
static portMUX_TYPE s_fq_mux = portMUX_INITIALIZER_UNLOCKED;

void whm_sync_defer_line(const char *line, int64_t at)
{
    whm_sync_defer_line_ex(line, at, "", false);
}

/* origin = who sent the fleet line ("" for a local defer); bcast =
   it was sent to EVERY unit. The handler can ask (whm_sync_exec_ctx)
   - so 'fleet mp3 play 3' becomes ONE conducted show instead of N solo
   plays that start together and then drift apart. */
void whm_sync_defer_line_ex(const char *line, int64_t at,
                            const char *origin, bool bcast)
{
    defer_line(line, at, origin, bcast, true);  /* this unit's own line */
}

/* (0.75.0) how an answer's two copies go: the second later, from the exec
   task's loop; after a nap, before a reboot; at once (the receive task) */
enum { FRES_LATER, FRES_NAP, FRES_NOW };
static void fres_send_text(const char *to, const char *line, int rc,
                           const char *out, int how);
/* sig: the line came Ed25519-signed, or from this unit (0.74.1) */
static void defer_line(const char *line, int64_t at, const char *origin,
                       bool bcast, bool sig)
{
    int64_t now = whm_wifi_tsf_now();
    if (now <= 0) now = esp_timer_get_time();
    bool queued = false;
    portENTER_CRITICAL(&s_fq_mux);
    if (s_fq_n < FQ_N) {
        strlcpy(s_fq[s_fq_n].line, line, sizeof(s_fq[0].line));
        s_fq[s_fq_n].at = at;
        strlcpy(s_fq[s_fq_n].origin, origin ? origin : "",
                sizeof(s_fq[0].origin));
        s_fq[s_fq_n].bcast = bcast;
        s_fq[s_fq_n].sig = sig;
        s_fq_n++;
        queued = true;
    }
    portEXIT_CRITICAL(&s_fq_mux);
    if (!queued) {
        /* (rc7) FULL: the line is dropped - say so (it used to print
           'queued'), and a line from another panel tells its sender, who
           would otherwise wait for a result line that never comes */
        s_ctr_drop_full++;
        whm_ltsf("fleet: DROPPED '%s' - %d lines were already "
                 "waiting to run here\n", line, FQ_N);
        char me[17] = "";
        my_name(me, sizeof(me));
        if (origin && origin[0] && strncmp(origin, me, 16)) {
            char why[80];
            snprintf(why, sizeof(why), "dropped - %d lines were already "
                     "waiting here; it did not run", FQ_N);
            fres_send_text(origin, line, WHM_FRES_DROPPED, why, FRES_NOW);
        }
        return;
    }
    {
        int rem = (int)((at - now) / 1000);
        if (rem >= 0) {
            whm_ltsf("fleet: queued '%s' (T-%dms)\n", line, rem);
        } else {
            whm_ltsf("fleet: queued '%s' (late %dms at rx - running "
                   "now)\n", line, -rem);
        }
    }
}

/* Deadline lines run in THEIR OWN task - console handlers ran from
   the sync task for months (proven stack); 0.21.0 briefly moved them
   onto the UI task, whose stack was never sized for them. */
static char s_exec_origin[16];
static bool s_exec_bcast, s_exec_sig;
static int64_t s_exec_at;
static volatile bool s_exec_on;

static bool pop_due_ex(char *out, size_t olen, char *origin,
                       size_t on, bool *bcast, bool *sig, int64_t *at);

bool whm_sync_exec_ctx(char *origin, size_t n, bool *bcast)
{
    if (!s_exec_on || xTaskGetCurrentTaskHandle() != s_fexec_task ||
        !s_exec_origin[0])
        return false;
    if (origin) strlcpy(origin, s_exec_origin, n);
    if (bcast) *bcast = s_exec_bcast;
    return true;
}

int64_t whm_sync_exec_at(void)
{
    return whm_sync_exec_ctx(NULL, 0, NULL) ? s_exec_at : 0;
}

/* (rc9) the line running here came signed from this panel's anchor -
   what a 'keys approve' or 'keys forget' passed on over the fleet needs
   (console.c): the control model is the anchor's (the owner: "for now
   anchor only") */
bool whm_sync_exec_from_anchor(void)
{
    char org[16];
    if (!whm_sync_exec_ctx(org, sizeof(org), NULL) || !s_exec_sig)
        return false;
    char me[16];
    my_name(me, sizeof(me));
    if (!strncasecmp(org, me, sizeof(me)) || s_role == WHM_SYNC_CONDUCTOR)
        return false;                      /* its own line; or it anchors */
    const char *lead = s_anchor_name[0] ? s_anchor_name : s_peer_name;
    return lead[0] && !strncasecmp(org, lead, 16);
}

bool whm_sync_exec_signed(void)
{
    return whm_sync_exec_ctx(NULL, 0, NULL) && s_exec_sig;
}

/* THE RESULT LINE (rc6): while a line from another panel runs here, this
   task's stdout is a tee - every byte still goes to this console, and the
   last line printed is kept for the answer */
typedef struct { FILE *out; char cur[160]; size_t cn; char last[160];
                 bool sent, esc; char lb[160]; } fres_cap_t;
static fres_cap_t *s_fres_cap;          /* the line running now (exec task) */
static char s_fres_line[160];
static uint32_t s_fres_seq;
/* (rc7) the length of a log line's own time stamp, '[hh:mm:ss.mmm] '
   (lts_stamp), at the start of s[0..n) - 0 if it has none: it is not part of
   the answer, the sender stamps its own */
static size_t lts_len(const char *s, size_t n)
{
    return n > 15 && s[0] == '[' && s[3] == ':' && s[6] == ':' &&
           s[9] == '.' && s[13] == ']' && s[14] == ' ' ? 15 : 0;
}
static ssize_t fres_write(void *ck, const char *b, size_t n)
{
    fres_cap_t *c = ck;
    if (c->out) fwrite(b, 1, n, c->out);
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)b[i];
        if (c->esc) {                     /* an ESC [ ... m colour code */
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'))
                c->esc = false;
            continue;
        }
        if (ch == 0x1b) { c->esc = true; continue; }
        if (ch == '\n' || ch == '\r') {
            size_t e = c->cn, s0;
            while (e && c->cur[e - 1] == ' ') e--;
            s0 = lts_len(c->cur, e);
            if (e > s0) {
                memcpy(c->last, c->cur + s0, e - s0);
                c->last[e - s0] = 0;
            }
            c->cn = 0;
        } else if (ch >= 0x20 && ch < 0x7f && c->cn < sizeof(c->cur) - 1) {
            c->cur[c->cn++] = (char)ch;
        }
    }
    return (ssize_t)n;
}
/* EVERY ANSWER GOES TWICE (0.75.0; the owner approved it after the
   rc13 bench, where Two's answer to the first 'fleet status brief' after
   One's reboot never came - Two ran the next line and answered that). An
   answer was one datagram, sent once and without even tx_dgram's ENOMEM
   back-off: one lost, and the console showed a panel missing. Now each
   copy rides tx_dgram, and the same bytes go again FRES_AGAIN_US later:
   the same number, so the sender's filter (seen7, in the receive task)
   prints the first copy that comes and drops the other, as rc6-rc13
   panels already do. The second copy waits in s_fres_again for the exec
   task's loop, so a line due right behind an answered one is not held
   back; a line about to reboot the panel ('reboot', 'ota') sends both
   before it goes, and whatever still waits; the receive task's one answer
   ('dropped - ... it did not run') sends both at once - that task never
   waits. */
#define FRES_AGAIN_US 30000
#define FRES_AGAIN_N  4
typedef struct { uint8_t b[sizeof(whm_fres_t) + 16]; int n; uint32_t ip;
                 int64_t at; } fres_again_t;
EXT_RAM_BSS_ATTR static fres_again_t s_fres_again[FRES_AGAIN_N];
static uint8_t s_fres_again_n;          /* the exec task's alone */
static void fres_again_flush(bool all)  /* the second copies now due */
{
    int64_t now = esp_timer_get_time();
    uint8_t k = 0;
    for (uint8_t i = 0; i < s_fres_again_n; i++) {
        fres_again_t *a = &s_fres_again[i];
        if (all || now >= a->at) {
            tx_dgram(a->b, a->n, a->ip);
            continue;
        }
        if (k != i) s_fres_again[k] = *a;
        k++;
    }
    s_fres_again_n = k;
}
static void fres_send_text(const char *to, const char *line, int rc,
                           const char *out, int how)
{
    uint8_t b[sizeof(whm_fres_t) + 16];
    whm_fres_t r;
    memset(&r, 0, sizeof(r));
    memcpy(r.magic, "WHML", 4);
    r.ver = 2;
    r.type = 19;
    r.rc = (int16_t)(rc < -32768 ? -32768 : rc > 32767 ? 32767 : rc);
    /* (rc7) the count starts at a random value each boot: rc6 started at
       0, so the first answers after a reboot reused numbers the sender's
       duplicate filter still held - the bench lost Three's 'sync media'
       and Two's 'pattern walker' answers that way */
    if (!s_fres_seq) s_fres_seq = esp_random();
    r.seq = ++s_fres_seq;
    my_name(r.from, sizeof(r.from));
    strlcpy(r.to, to, sizeof(r.to));
    strlcpy(r.line, line, sizeof(r.line));
    strlcpy(r.out, out && out[0] ? out : "(printed nothing)", sizeof(r.out));
    memcpy(b, &r, sizeof(r));
    int n = seal_tx(b, (int)sizeof(r));
    uint32_t ip = upeer_ip_named(to);
    if (!ip) ip = htonl(INADDR_BROADCAST);
    if (how == FRES_NOW) {                 /* the receive task: no waiting */
        tx_once(b, n, ip);
        tx_once(b, n, ip);
        return;
    }
    tx_dgram(b, n, ip);
    if (how == FRES_LATER && s_fres_again_n < FRES_AGAIN_N) {
        fres_again_t *a = &s_fres_again[s_fres_again_n++];
        memcpy(a->b, b, (size_t)n);
        a->n = n;
        a->ip = ip;
        a->at = esp_timer_get_time() + FRES_AGAIN_US;
        return;
    }
    if (how == FRES_NAP) whm_nap_us(FRES_AGAIN_US);
    tx_dgram(b, n, ip);                    /* (FRES_LATER, all 4 waiting:
                                              the second copy at once) */
}
static void fres_send(const fres_cap_t *c, const char *to, const char *line,
                      int rc, int how)
{
    char tmp[160];
    const char *o = c->last;
    if (c->cn) {                  /* an unfinished last line is the last */
        size_t s0 = lts_len(c->cur, c->cn);
        memcpy(tmp, c->cur + s0, c->cn - s0);
        tmp[c->cn - s0] = 0;
        o = tmp;
    }
    fres_send_text(to, line, rc, o, how);
}
/* a line that is about to reboot this panel sends its result first (the
   rest of what it prints is lost with it); no-op outside a fleet line.
   (0.75.0) Both copies, and any second copy still waiting, before it goes */
void whm_sync_fleet_result_now(int rc)
{
    fres_cap_t *c = s_fres_cap;
    if (!c || c->sent || xTaskGetCurrentTaskHandle() != s_fexec_task) return;
    fflush(stdout);
    c->sent = true;
    fres_again_flush(true);
    fres_send(c, s_exec_origin, s_fres_line, rc, FRES_NAP);
}

/* WHAT THE BRIDGE SIGNS FOR THE WATCH (0.74.2-rc9; rc7-rc8: what an
   unsigned fleet line could run). A 212-byte fleet line carries no
   signature - one UDP datagram from any host on the LAN is one - and since
   rc9 no panel runs one (recv_task). The paired watch's tunnel (WHMCAST)
   can carry only that form, so the panel it is paired with signs the
   watch's lines as its own (whm_sync_tunnel_line) - these verbs only, the
   ones the watch's unsigned lines could run in rc7 and rc8: what changes
   what is shown or played, or only reads. The watch can do no more over
   the tunnel than it could before; anything else, and any verb added
   later, is refused (its CONSOLE messages run any verb on its own panel,
   as before). (rc8, the rc7 audit's I-4) What these verbs do, exactly:
   they save the settings they set (brightness, vol, clock 12|24 and label,
   hud, walk diag, the life palette, the timer default, mp3
   vol/layout/overlay); 'walk', 'fw test|nye', 'mp3 fleet <transport>' and
   the Matrix door make a panel send sealed packets to the fleet; and 'mp3
   fleet vol <n>', sent to one panel, makes it sign and send 'mp3 vol <n>'
   to every panel - fixed text, a verb this list has anyway. docs/SEAL.md
   has the full account. */
static bool tunnel_line_ok(const char *line)
{
    static const char *const any[] = {     /* with any arguments */
        "pattern", "walk", "media", "mp3", "vol", "brightness", "life",
        "text", "clock", "timer", "stopwatch", "hud", "chime", "tone",
        "oracle", "help", "status", "sysinfo", "mem", "tsf", "sensors",
        "audio", "fw", "screen",
        "knock", "red", "redpill", "take" };   /* the walker's door */
    static const char *const ro[] = {      /* exactly: verb [first word] */
        "wifi", "wifi status", "wifi scan", "sd", "sd info", "sd ls", "ntp",
        "ntp status", "rtc", "tz", "name", "ota status", "secure", "keys",
        "ssh", "ssh keys", "ble", "pad", "http", "sync", "sync status",
        "sync discover", "sync help" };
    char w0[16] = "", w1[16] = "", vv[40];
    if (sscanf(line, " %15s %15s", w0, w1) < 1) return true;   /* empty */
    for (char *p = w0; *p; p++) *p = (char)tolower((unsigned char)*p);
    for (char *p = w1; *p; p++) *p = (char)tolower((unsigned char)*p);
    for (size_t i = 0; i < sizeof(any) / sizeof(any[0]); i++)
        if (!strcmp(w0, any[i]))           /* a setting, not a show: */
            return strcmp(w0, "screen") || strcmp(w1, "bootmode");
    snprintf(vv, sizeof(vv), w1[0] ? "%s %s" : "%s", w0, w1);
    for (size_t i = 0; i < sizeof(ro) / sizeof(ro[0]); i++)
        if (!strcmp(vv, ro[i])) return true;
    return false;
}

static void fleet_exec_task(void *arg)
{
    (void)arg;
    char fl[160];
    for (;;) {
        fres_again_flush(false);       /* (0.75.0) answers' second copies */
        if (pop_due_ex(fl, sizeof(fl), s_exec_origin,
                       sizeof(s_exec_origin), &s_exec_bcast, &s_exec_sig,
                       &s_exec_at)) {
            int64_t nw = whm_wifi_tsf_now();
            if (nw <= 0) nw = esp_timer_get_time();
            /* (rc9) every line queued here came signed by an approved
               panel, or is this panel's own: an unsigned one is refused at
               the door (recv_task). A line without the mark is not run -
               defense in depth, never seen */
            bool refused = !s_exec_sig;
            if (refused) {
                s_ctr_refused++;
                whm_ltsf("fleet: REFUSED '%s' from %s - not "
                       "signed\n", fl, s_exec_origin[0] ? s_exec_origin : "?");
            } else {
                s_ctr_cmd_exec++;
                whm_ltsf("fleet: exec '%s' (%+dms vs deadline)\n",
                       fl, (int)((nw - s_fq_last_at) / 1000));
            }
            int frc = refused ? WHM_FRES_REFUSED : 0;
            /* a line from another panel: its answer is captured (rc6) */
            char me[17] = "";
            my_name(me, sizeof(me));
            bool answer = s_exec_origin[0] && strncmp(s_exec_origin, me, 16);
            EXT_RAM_BSS_ATTR static fres_cap_t cap;
            FILE *tee = NULL, *old = stdout;
            if (answer) {
                memset(&cap, 0, sizeof(cap));
                cap.out = old;
                tee = fopencookie(&cap, "w", (cookie_io_functions_t){
                                  .write = fres_write });
                if (tee) {
                    /* line-buffered, as the console itself: the tee is
                       handed whole lines (up to 160 B), not each piece of
                       every printf */
                    setvbuf(tee, cap.lb, _IOLBF, sizeof(cap.lb));
                    strlcpy(s_fres_line, fl, sizeof(s_fres_line));
                    s_fres_cap = &cap;
                    stdout = tee;
                }
            }
            s_exec_on = true;
            esp_err_t er = ESP_OK;
            if (!refused && !whm_ui_egg_line(fl))   /* fleet knock: both
                                               panels take the door
                                               at the same deadline */
                er = esp_console_run(fl, &frc);
            s_exec_on = false;
            if (tee) {
                fflush(tee);
                stdout = old;
                s_fres_cap = NULL;
                fclose(tee);
                if (refused) {
                    snprintf(cap.last, sizeof(cap.last), "refused - it came "
                             "unsigned");
                    cap.cn = 0;
                } else if (er == ESP_ERR_NOT_FOUND) {
                    snprintf(cap.last, sizeof(cap.last),
                             "unknown command '%.100s'", fl);
                    cap.cn = 0;
                    frc = 127;
                } else if (er != ESP_OK) {
                    frc = frc ? frc : 2;
                }
                if (!cap.sent) fres_send(&cap, s_exec_origin, fl, frc,
                                         FRES_LATER);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

bool whm_sync_pop_due(char *out, size_t olen)
{
    return pop_due_ex(out, olen, NULL, 0, NULL, NULL, NULL);
}

static bool pop_due_ex(char *out, size_t olen, char *origin,
                       size_t on, bool *bcast, bool *sig, int64_t *at)
{
    int64_t now = whm_wifi_tsf_now();
    bool tsf_ok = now > 0;
    if (!tsf_ok) now = esp_timer_get_time();
    bool got = false;
    char lost[FQ_N][48];
    int nlost = 0;
    portENTER_CRITICAL(&s_fq_mux);
    for (uint8_t i = 0; i < s_fq_n; i++) {
        /* (0.74.2, the 0.74.0 review's R10) only against a TSF that
           reads: one TSF=0 read fell back to uptime, every TSF deadline
           looked weeks away, and the whole queue was dropped - lines a
           brief reconnect would have run late */
        if (tsf_ok && s_fq[i].at > now + 30000000LL) {
            /* STRANDED (0.74.0, with FS-3): a deadline set on a clock
               this unit no longer reads - TSF lost, or a router reboot
               restarted it near 0 - would wait for weeks, and four of
               them filled the queue: every later fleet line silently
               refused. Leads are <= 1 s; nothing legitimate is 30 s
               out. Dropped, and said so below. */
            if (nlost < FQ_N) strlcpy(lost[nlost++], s_fq[i].line, 48);
            for (uint8_t j = i + 1; j < s_fq_n; j++) s_fq[j - 1] = s_fq[j];
            s_fq_n--;
            i--;
            continue;
        }
        if (s_fq[i].at <= now) {
            s_fq_last_at = s_fq[i].at;
            strlcpy(out, s_fq[i].line, olen);
            if (origin) strlcpy(origin, s_fq[i].origin, on);
            if (bcast) *bcast = s_fq[i].bcast;
            if (sig) *sig = s_fq[i].sig;
            if (at) *at = s_fq[i].at;
            for (uint8_t j = i + 1; j < s_fq_n; j++) s_fq[j - 1] = s_fq[j];
            s_fq_n--;
            got = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_fq_mux);
    for (int k = 0; k < nlost; k++) {          /* every one, said so */
        whm_ltsf("fleet: dropped '%s' - its deadline was set on a clock this "
                 "unit no longer has (TSF restarted)\n", lost[k]);
    }
    return got;
}

static uint32_t s_lead_us;          /* the configured lead: the ceiling */
static int8_t s_lead_adapt = -1;    /* 'sync lead adapt on|off' */

static uint32_t lead_cfg_us(void)
{
    if (!s_lead_us) {
        uint32_t ms = 333;   /* covers DTIM-3 worst (307ms) + path */
        whm_settings_get_u32("fl_lead", &ms);
        if (ms < 100) ms = 100;
        if (ms > 1000) ms = 1000;
        s_lead_us = ms * 1000;
    }
    return s_lead_us;
}

static bool lead_adapt_on(void)
{
    if (s_lead_adapt < 0) {
        uint8_t v = 1;
        whm_settings_get_u8("fl_adapt", &v);
        s_lead_adapt = v ? 1 : 0;
    }
    return s_lead_adapt == 1;
}

/* THE ADAPTIVE LEAD (0.74.2): a fleet line's deadline must clear the
   slowest panel's delivery. On the fast path that is the unicast delay,
   which every keyed 0.74.2 peer measures on the shared clock and reports
   in its verified announce copy (p95 of its last 32 first copies). When
   every peer heard in the last 30 s has reported within 30 s, the lead is
   3 x the worst p95 + 40 ms, never under 120 ms and never over the
   configured lead; otherwise - a 0.74.1 peer, a key-less one, a peer the
   unicast table does not hold, too few samples - it is the configured
   lead, as before. `why` (may be NULL) says which. */
#define LEAD_MIN_US 120000u
static uint32_t lead_eff_us(char *why, size_t wn)
{
    uint32_t cap = lead_cfg_us();
    if (why && wn) why[0] = 0;
    if (!lead_adapt_on()) {
        if (why) strlcpy(why, "adaptive off", wn);
        return cap;
    }
    int64_t now = esp_timer_get_time();
    uint32_t worst = 0;
    int n = 0;
    for (int i = 0; i < PEER_MAX; i++) {
        if (!s_peers[i].name[0] || now - s_peers[i].last_us > 30000000LL)
            continue;
        n++;
        bool rep = false;
        portENTER_CRITICAL(&s_up_mux);
        for (int k = 0; k < PEER_MAX; k++)
            if (s_up[k].name[0] && !strncmp(s_up[k].name, s_peers[i].name, 16) &&
                s_up[k].ver && s_up[k].owd_q &&
                now - s_up[k].owd_us <= 30000000LL &&
                now - s_up[k].last_us < WHM_SYNC_UPEER_TTL_MS * 1000LL) {
                rep = true;
                if (s_up[k].owd_q > worst) worst = s_up[k].owd_q;
            }
        portEXIT_CRITICAL(&s_up_mux);
        if (!rep) {
            if (why) snprintf(why, wn, "waiting on %.15s's delay report",
                              s_peers[i].name);
            return cap;
        }
    }
    if (!n) {
        if (why) strlcpy(why, "no peers", wn);
        return cap;
    }
    uint32_t l = worst * 100u * 3u + 40000u;   /* owd_q: 0.1 ms = 100 us */
    if (l < LEAD_MIN_US) l = LEAD_MIN_US;
    if (l > cap) l = cap;
    if (why) snprintf(why, wn, "adaptive: worst peer p95 %u.%u ms",
                      (unsigned)(worst / 10), (unsigned)(worst % 10));
    return l;
}

static uint32_t fleet_lead_us(void) { return lead_eff_us(NULL, 0); }

/* the CONFIGURED lead (ui.c sizes the keyframe promise horizon by it) */
uint32_t whm_sync_lead_ms(void) { return lead_cfg_us() / 1000; }

void whm_sync_set_lead_ms(uint32_t ms)
{
    if (ms < 100) ms = 100;
    if (ms > 1000) ms = 1000;
    whm_settings_set_u32("fl_lead", ms);
    s_lead_us = ms * 1000;
}

void whm_sync_set_lead_adapt(bool on)
{
    whm_settings_set_u8("fl_adapt", on ? 1 : 0);
    s_lead_adapt = on ? 1 : 0;
}

/* WK_INPUT - whml type 11 (P1: the input spine). Applies at its
 * STAMPED step on every replica; the ui keeps a step-stamped log
 * that both live stepping and replay consume - one mechanism, so
 * late or missed events self-heal through snap-storm -> replay.
 * 36 bytes packed LE; x3 burst; (from,seq) dedupe. */

/* ---- R2: the input law, measured at the true apply frame (25 ms until
   0.75.0; one frame - 33 ms - since, the owner: "33ms instead of 25ms is
   fine") ---- */
/* (0.75.0) the last 64 inputs (16 until then): the bench times 66 to
   judge the median - six would give one above 33 ms one run in four by
   chance, on the one-frame stamp's own spread (an input at a random time
   against the step and frame grids: 31% of them above 33 ms, the median
   27 - the walker harness's 600 inputs: 27.3) */
#define WHM_LAT_N 64
static int64_t s_lat_t0;
EXT_RAM_BSS_ATTR static uint16_t s_lat_ring[WHM_LAT_N];
static uint8_t s_lat_i, s_lat_n;
void whm_sync_lat_apply(void)
{
    if (!s_lat_t0) return;
    int64_t d = (esp_timer_get_time() - s_lat_t0) / 1000;
    s_lat_t0 = 0;
    if (d < 0 || d > 60000) return;
    s_lat_ring[s_lat_i] = (uint16_t)d;
    s_lat_i = (uint8_t)((s_lat_i + 1) % WHM_LAT_N);
    if (s_lat_n < WHM_LAT_N) s_lat_n++;
}
void whm_sync_lat_stats(uint16_t *med, uint16_t *p95,
                        uint16_t *mx, uint8_t *n)
{
    uint16_t v[WHM_LAT_N];
    uint8_t m = s_lat_n;
    memcpy(v, s_lat_ring, sizeof v);
    for (int i = 1; i < m; i++)
        for (int j = i; j > 0 && v[j] < v[j-1]; j--)
            { uint16_t t9 = v[j]; v[j] = v[j-1]; v[j-1] = t9; }
    *n = m;
    *med = m ? v[m / 2] : 0;
    *p95 = m ? v[(m * 95) / 100] : 0;
    *mx  = m ? v[m - 1] : 0;
}

/* type-33 MX beacon: the Matrix takes the whole theater. Panels
   emit on the two command events; every surface starts its OWN
   local t0 on receipt - identical durations keep lockstep. */
/* The owner's field audit made this packet grow up: the 8-byte
   beacon was the ONLY unsealed control input on 7777 - an
   unauthenticated runt could flip every screen. It now wears the
   house uniform: from[16], seal, dedupe. */
esp_err_t whm_sync_mx_send(uint8_t mode)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    static uint8_t mseq;
    whm_mx_t k = { .magic = { 'W', 'H', 'M', 'L' }, .ver = 2,
                   .type = 33, .mode = mode, .seq = ++mseq };
    my_name(k.from, sizeof(k.from));
    int q = txq_put(&k, (int)sizeof(k), 1, 2, 1, 0, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    /* every surface starts its own t0 ON RECEIPT: the fast path keeps
       the receipts together (DTIM held them up to ~307 ms apart) */
    uint8_t sb9[sizeof(k) + 16];
    memcpy(sb9, &k, sizeof(k));
    int sl9 = seal_tx(sb9, (int)sizeof(k));
    send_fast(sb9, sl9, 2);
    return ESP_OK;
}

esp_err_t whm_sync_walk_input_send(uint8_t act, int64_t anchor,
                                   uint32_t exec_step, float arg)
{
    whm_ui_walk_input_rx2(act, anchor, exec_step, arg);   /* self-apply */
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    s_lat_t0 = esp_timer_get_time();      /* the input law: local origin */
    whm_wki3_t k3 = { .k = { .magic = { 'W', 'H', 'M', 'L' }, .ver = 2,
                             .type = 11, .act = act,
                             .exec_step = exec_step,
                             .seq = ++s_wki_seq, .arg = arg },
                      .anchor = anchor };
    my_name(k3.k.from, sizeof(k3.k.from));
    int q = txq_put(&k3, (int)sizeof(k3), 1, 1, 1, 1, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    uint8_t sb9[sizeof(k3) + 16];
    memcpy(sb9, &k3, sizeof(k3));
    int sl9 = seal_tx(sb9, (int)sizeof(k3));
    send_fast(sb9, sl9, 1);                /* the fast path (0.74.2) */
    sync_tap((const uint8_t *)&k3, (int)sizeof(k3));
    return ESP_OK;
}

/* WK_PARAMS - whml type 10 (watch agent, TO-PANEL-AGENT §4): the
 * world seed a Tier-1 viewer cannot derive. anchor is the universe;
 * same step under a different anchor is different terrain. Low-rate
 * (every ~5 s from the owner + poked on a new subscriber), never
 * baked into keyframes. 24 bytes packed LE. */_Static_assert(sizeof(whm_wkp_t) == 28, "wkp wire");

esp_err_t whm_sync_wkparams_send(int64_t anchor, uint32_t cam_step,
                                 float cam, uint8_t strips)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    /* 'step' (0.74.0) = the camera increments summed into 'cam' - not
       the walker's step counter, which runs one ahead of it: the
       receiver compares its own camera at exactly this mark. The monitor
       only orders by it - unchanged for it. */
    whm_wkp_t k = { .magic = { 'W', 'H', 'M', 'L' }, .ver = 2,
                    .type = 10, .anchor = anchor,
                    .step = cam_step,
                    .cam_speed = cam, .wver = 2,
                    .strips = strips };
    {   /* rsv2 -> SCROLL Q8 (additive, letter 9): now | tgt<<8.
           Receivers integrate the shared ramp between snaps -
           the show-freeze lurch never gets born. Old readers
           see reserved bytes as before. */
        uint8_t sn, st2;
        whm_ui_scroll_q8(&sn, &st2);
        k.rsv2 = (uint16_t)sn | ((uint16_t)st2 << 8);
    }
    int q = txq_put(&k, (int)sizeof(k), 0, 1, 1, 1, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    struct sockaddr_in dst = { 0 };
    dst.sin_family = AF_INET;
    dst.sin_port = htons(7777);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    uint8_t sb[sizeof(k) + 16];
    memcpy(sb, &k, sizeof(k));
    int sl = seal_tx(sb, (int)sizeof(k));
    sendto(s_sock, sb, (size_t)sl, 0, (struct sockaddr *)&dst,
           sizeof(dst));
    sync_tap((const uint8_t *)&k, (int)sizeof(k));
    return ESP_OK;
}

typedef struct __attribute__((packed)) {
    char magic[4]; uint8_t ver; uint8_t type;      /* 17 */
    uint8_t f_q8;                 /* daylight, 0..255 */
    uint8_t rsv;
    uint16_t minod;               /* conductor local minutes-of-day */
    uint16_t rsv2;
} whm_wkday_t;
_Static_assert(sizeof(whm_wkday_t) == 12, "wkday wire");
esp_err_t whm_sync_dayclock_send(uint8_t f_q8, uint16_t minod)
{
    /* TYPE 17 - THE DAYCLOCK (owner: 'the web view has it dark
       already'). Observers were computing daylight from their
       HOST clocks - the browser inherited whatever timezone the
       laptop ran and drifted a whole day-phase from the glass.
       One Clock, extended: the conductor publishes f AND its
       local minutes-of-day at 1 Hz; every observer renders the
       conductor's sky - sun position, stars, moon and all. */
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_wkday_t d = { .magic = { 'W', 'H', 'M', 'L' }, .ver = 2,
                      .type = 17, .f_q8 = f_q8, .minod = minod };
    int q = txq_put(&d, (int)sizeof(d), 0, 1, 1, 1, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    struct sockaddr_in dst = { 0 };
    dst.sin_family = AF_INET;
    dst.sin_port = htons(7777);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    uint8_t sb[sizeof(d) + 16];
    memcpy(sb, &d, sizeof(d));
    int sl = seal_tx(sb, (int)sizeof(d));
    sendto(s_sock, sb, (size_t)sl, 0, (struct sockaddr *)&dst,
           sizeof(dst));
    sync_tap((const uint8_t *)&d, (int)sizeof(d));
    return ESP_OK;
}

esp_err_t whm_sync_wkb_send(uint8_t owner, float x, int8_t y,
                            uint8_t st, int8_t dir, uint16_t timer,
                            uint32_t step, float tgt, float vx,
                            float vy, float spd, int8_t sdir,
                            uint8_t phase, uint8_t turn_cd,
                            uint8_t fresh)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_wkb_t w = { 0 };
    memcpy(w.magic, "WHML", 4);
    w.ver = 2;
    w.type = 9;
    w.owner = owner;
    w.st = st;
    w.dir = dir;
    w.y = y;
    w.timer = timer;
    w.tgt = tgt;
    w.vx = vx;
    w.seq = step;                 /* seq REPURPOSED: step number */
    w.x = x;
    w.vy = vy; w.spd = spd; w.sdir = sdir;
    w.phase = phase; w.turn_cd = turn_cd; w.fresh = fresh;
    my_name(w.from, sizeof(w.from));
    w.tsf = whm_wifi_tsf_now();
    /* the fast path (0.74.2): 30 Hz to every peer by unicast; the
       broadcast net once in 30 (rc1 on the owner's AP: 866 of 1540
       broadcast keyframes arrived after their step) */
    static uint8_t kn;
    uint8_t bc = (kn++ % 30) == 0 ? 1 : 0;
    /* (rc7) the display task's keyframe goes to the sender: w.tsf above
       stays the owner's decision time, which ownership compares */
    int q = txq_put(&w, (int)sizeof(w), 1, bc, 1, 0, 1, 0);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    uint8_t sb9[sizeof(w) + 16];
    memcpy(sb9, &w, sizeof(w));
    int sl9 = seal_tx(sb9, (int)sizeof(w));
    send_fast(sb9, sl9, bc);
    return ESP_OK;
}

esp_err_t whm_sync_mab_send(int64_t epoch, int64_t tsf, int32_t phase_us)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_mab_t mb = { 0 };
    memcpy(mb.magic, "WHML", 4);
    mb.ver = 2;                       /* family version: the door admits
                                         1..2 (see whm_mab_t) */
    mb.type = 8;
    mb.seq = next_seq();
    my_name(mb.from, sizeof(mb.from));
    mb.epoch = epoch;
    mb.tsf = tsf;
    mb.phase_us = phase_us;
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    { uint8_t sb9[sizeof(mb) + 16];
      memcpy(sb9, &mb, sizeof(mb));
      int sl9 = seal_tx(sb9, (int)sizeof(mb));
      sendto(s_sock, sb9, (size_t)sl9, 0,
             (struct sockaddr *)&dst, sizeof(dst)); }
    sync_tap((const uint8_t *)&mb, (int)sizeof(mb));                  /* 2Hz stream: no burst */
    return ESP_OK;
}

esp_err_t whm_sync_nye_send(const char *tz, uint16_t year,
                            int64_t start_tsf)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_nye_t y = { 0 };
    memcpy(y.magic, "WHML", 4);
    y.ver = 2;
    y.type = 7;
    y.year = year;
    y.seq = next_seq();
    my_name(y.from, sizeof(y.from));
    strlcpy(y.tz, tz ? tz : "", sizeof(y.tz));
    y.start_tsf = start_tsf;
    /* (rc7) from the display task: the three copies' 80 ms of waits
       between them are the sender's now, not the frame's; (rc8) and they
       wait beside its ring, holding up nothing queued behind; (rc9)
       sealed, as the rest of the state plane */
    int q = txq_put(&y, (int)sizeof(y), 0, 1, 1, 1, 3, 40);
    if (q != TXQ_SELF) return q == TXQ_TAKEN ? ESP_OK : ESP_ERR_NO_MEM;
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    uint8_t sb[sizeof(y) + 16];
    memcpy(sb, &y, sizeof(y));
    int sl = seal_tx(sb, (int)sizeof(y));
    for (int i = 0; i < 3; i++) {
        if (i) vTaskDelay(pdMS_TO_TICKS(40));
        sendto(s_sock, sb, (size_t)sl, 0, (struct sockaddr *)&dst,
               sizeof(dst));
        sync_tap((const uint8_t *)&y, (int)sizeof(y));
    }
    return ESP_OK;
}

/* (0.76.0) THE FIRE BEACON, type 34: fire.c builds the whole snapshot;
   the sender's name and the seal are this module's. To every peer by
   unicast and once broadcast: 1,224 B + the tag. The fire poller's task
   alone sends it (the buffer is its own). */
esp_err_t whm_sync_fire_send(const void *wire, int len)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    if (len != (int)sizeof(fire_wire_t)) return ESP_ERR_INVALID_ARG;
    EXT_RAM_BSS_ATTR static uint8_t fb[sizeof(fire_wire_t) + 16];
    memcpy(fb, wire, (size_t)len);
    fire_wire_t *w = (fire_wire_t *)fb;
    memcpy(w->magic, "WHML", 4);
    w->ver = 2;
    w->type = 34;
    w->rsv = 0;
    char me[17] = "";
    my_name(me, sizeof(me));
    memset(w->from, 0, sizeof(w->from));
    memcpy(w->from, me, strnlen(me, sizeof(w->from)));
    int sl = seal_tx(fb, len);
    send_fast(fb, sl, 1);
    return ESP_OK;
}

esp_err_t whm_sync_djb_send(bool playing, uint32_t rate, uint8_t ch,
                            const char *title)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    whm_djb_t d = { 0 };
    memcpy(d.magic, "WHML", 4);
    d.ver = 2;
    d.type = 6;
    d.playing = playing ? 1 : 0;
    d.ch = ch;
    d.rate = rate;
    d.seq = next_seq();
    my_name(d.from, sizeof(d.from));
    strlcpy(d.title, title ? title : "", sizeof(d.title));
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    uint8_t sb[sizeof(d) + 16];            /* (rc9) sealed */
    memcpy(sb, &d, sizeof(d));
    int sl = seal_tx(sb, (int)sizeof(d));
    for (int i = 0; i < 3; i++) {
        if (i) vTaskDelay(pdMS_TO_TICKS(50));
        sendto(s_sock, sb, (size_t)sl, 0, (struct sockaddr *)&dst,
               sizeof(dst));
        sync_tap((const uint8_t *)&d, (int)sizeof(d));
    }
    return ESP_OK;
}

void whm_sync_brief(int *role, int *fresh, int *stale,
                    uint32_t *anchor_age_ms)
{
    int64_t now = esp_timer_get_time();
    int fr = 0, st = 0;
    uint32_t aage = 0xFFFFFFFFu;
    /* the lead's name lives in s_anchor_name under ELECTIONS and in
       s_peer_name under SOFTAP conduct/join - match either (the
       photo: 'member of One, heard 0s ago' wearing the red hollow) */
    const char *lead = s_anchor_name[0] ? s_anchor_name
                                        : s_peer_name;
    for (int i = 0; i < PEER_MAX; i++) {
        if (!s_peers[i].name[0]) continue;
        int64_t age = now - s_peers[i].last_us;
        if (age < 8000000) fr++;            /* 8s/20s: 2-3 missed
        else if (age < 20000000) st++;         announces before
                                               judgment */
        if (lead[0] &&
            strncmp(s_peers[i].name, lead, 16) == 0) {
            aage = (uint32_t)(age / 1000);
        }
    }
    if (role) {
        /* GLYPH TRUTH (owner's question found the bug): an
           elections ANCHOR carries internal s_role=CONDUCTOR (the
           pre-elections enum), so checking role first made the
           anchor glyph UNREACHABLE - every leader wore the baton.
           The dialect decides: SM_AUTO leader = anchor glyph (1),
           conduct/join leader = baton (2). */
        bool lead2 = (s_role == WHM_SYNC_CONDUCTOR);
        *role = lead2 ? (s_smode == SM_AUTO ? 1 : 2) : 0;
    }
    if (fresh) *fresh = fr;
    if (stale) *stale = st;
    if (anchor_age_ms) *anchor_age_ms = aage;
}

const char *whm_sync_node_name(void)
{
    static char n[16];
    my_name(n, sizeof(n));
    return n;
}

static esp_err_t fleet_send(const char *target, const char *line, bool self);
esp_err_t whm_sync_fleet_send_to(const char *target, const char *line)
{
    return fleet_send(target, line, true);
}
esp_err_t whm_sync_fleet_send_others(const char *target, const char *line)
{
    return fleet_send(target, line, false);
}
/* self: run it here too, at the same deadline, when it is for every panel
   or for this one */
static esp_err_t fleet_send(const char *target, const char *line, bool self)
{
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    /* the command and its signed envelope share one buffer (0.74.2): the
       copy cost 212 B of a 4 KB console stack (the stack gate) */
    union { whm_cmd_t c; uint8_t sc[284]; } u;
    memset(&u, 0, sizeof(u));
    whm_cmd_t *cp = &u.c;
    uint8_t *sc = u.sc;
    memcpy(cp->magic, "WHML", 4);
    cp->ver = 2;
    cp->type = 3;
    /* Lead budget is a per-rig DIAL ('sync lead <ms>', NVS): DTIM-3
       infra needs ~307ms worst-case; SoftAP flocks need almost none.
       Default 333ms: clears DTIM-3 worst-case; dial for other rigs. */
    cp->exec_at = whm_wifi_tsf_now() + (int64_t)fleet_lead_us();
    /* ONE TIMESTAMP, TWO CONSUMERS: the sender self-defers HERE with
       the exact exec_at stamped into the packet. (The console used to
       defer separately with a forgotten hardcoded +150ms - so the
       anchor always fired early and RAISING the lead WIDENED the skew:
       lead-150 = 100/183/350ms at 250/333/500, the exact lags seen.) */
    {
        char me[17] = "";
        my_name(me, sizeof(me));
        if (self && (!target || !target[0] || strcasecmp(target, me) == 0)) {
            whm_sync_defer_line_ex(line, cp->exec_at, me,
                                   !target || !target[0]);
        }
    }
    if (target && target[0]) strlcpy(cp->target, target, sizeof(cp->target));
    cp->seq = next_seq();
    my_name(cp->from, sizeof(cp->from));
    strlcpy(cp->line, line, sizeof(cp->line));
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    /* Burst x3 (0/60/120ms): broadcasts are unACKed at the lowest
       rate; the dedupe ring makes repeats free, so redundancy buys
       real delivery. ENOMEM (lwIP pbufs, seen on bench) gets a
       backoff-retry per shot. */
    /* SIGNED ENVELOPE (owner: "sign all our messages"): sign ONCE,
       burst the same 284 B [payload212][nonce8=tsf][Ed25519 sig64];
       type unchanged, receivers distinguish by SIZE. TOFU + replay
       window enforce at rx. Burst/ENOMEM behavior preserved. */
    {
        int64_t nn = whm_wifi_tsf_now();
        memcpy(sc + 212, &nn, 8);
        whm_id_sign(sc, 220, sc + 220);
    }
    /* THE FAST PATH FIRST (0.74.2): every known peer by unicast, at
       once - then the three broadcasts as before, the net under anyone
       the table does not hold. A unicast copy beats the DTIM; the dedupe
       ring drops whichever copies come after the first. */
    uint32_t ip3[PEER_MAX];
    int np3 = upeer_ips(ip3, PEER_MAX), nu3 = 0;
    for (int i = 0; i < np3; i++) nu3 += tx_once(sc, sizeof(u.sc), ip3[i]);
    int sent = 0;
    for (int shot = 0; shot < 3; shot++) {
        if (shot) vTaskDelay(pdMS_TO_TICKS(60));
        /* THE UNICAST TWICE (0.74.2 review #8): with the lead adapted down
           to 120 ms, a lost unicast copy left only the broadcasts, which
           the AP holds for its DTIM (up to ~307 ms): the line ran late.
           A second unicast copy at +60 ms is inside any lead; the replay
           window drops whichever copy comes second. */
        if (shot == 1)
            for (int i = 0; i < np3; i++)
                tx_once(sc, sizeof(u.sc), ip3[i]);
        int n = -1;
        for (int a = 0; a < 3; a++) {
            n = sendto(s_sock, sc, sizeof(u.sc), 0,
                       (struct sockaddr *)&dst, sizeof(dst));
            if (n == (int)sizeof(u.sc) || errno != ENOMEM) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (n == (int)sizeof(u.sc)) {
            sent++;
        } else {
            whm_ltsf("fleet: tx shot %d FAILED (%d/%d, errno %d)\n",
                     shot + 1, n, (int)sizeof(u.sc), errno);
        }
    }
    if (sent || nu3) {
        whm_ltsf("fleet: tx %dB cmd v3 SIGNED -> %d of %d peer%s by "
               "unicast + broadcast:7777 x%d\n", (int)sizeof(u.sc), nu3, np3,
               np3 == 1 ? "" : "s", sent);
        return ESP_OK;
    }
    return ESP_FAIL;
}

/* (rc9) THE BRIDGE SIGNS FOR THE WATCH (the owner: "the bridge signs and
   seals for an authorized app"). The watch reaches the fleet through the
   panel it is paired with (whlink_glue.c: WHMCAST, only over a paired,
   sealed link). It holds no fleet identity and no fleet key yet
   (docs/TO-WATCH-AGENT-10.md: it will), so until rc9 that panel put its
   datagrams on the LAN as they came - unsigned and unsealed, the very
   form every panel now refuses. Now the panel signs the watch's fleet
   lines as its own - the verbs the watch's lines could run before, and no
   more (tunnel_line_ok) - and seals its walk inputs with the fleet key. */
esp_err_t whm_sync_tunnel_line(const char *target, const char *line)
{
    if (!line || !tunnel_line_ok(line)) {
        whm_ltsf("whlink: the watch's fleet line '%.60s' refused - over the "
                 "tunnel it may change what is shown or played, or read (its "
                 "CONSOLE messages run any verb on this panel)\n",
                 line ? line : "");
        return ESP_ERR_NOT_ALLOWED;
    }
    s_ctr_tunnel++;
    whm_ltsf("whlink: the watch's fleet line '%.60s' - signed by this panel "
             "and sent\n", line);
    return fleet_send(target, line, true);
}
bool whm_sync_tunnel_state(const uint8_t *buf, int len)
{
    if (!buf || len < 8 || memcmp(buf, "WHML", 4) != 0 || buf[5] != 11 ||
        (len != (int)sizeof(whm_wki_t) && len != (int)sizeof(whm_wki3_t)))
        return false;                      /* a walk input, unsealed */
    uint8_t sb[sizeof(whm_wki3_t) + 16];
    memcpy(sb, buf, (size_t)len);
    int sl = seal_tx(sb, len);             /* as it is, without a key */
    whm_sync_inject(sb, sl, true);
    return true;
}
/* (rc9) THE TUNNEL'S DOOR, here rather than in whlink_glue.c so the video
   harness drives it whole (its planted bug - a walk input passed on
   unsealed - went unseen while the sorting lived in the BLE glue). A
   watch that signs and seals itself (docs/TO-WATCH-AGENT-10.md): its
   datagram goes on as it is, and every panel checks it as any other */
int whm_sync_tunnel_rx(const uint8_t *p, int len, char target[16],
                       char line[160])
{
    if (!p || len < 8 || memcmp(p, "WHML", 4) != 0) return WHM_TUN_NOT;
    if ((p[5] == 3 && len == 284) ||
        (p[5] == 11 && (len == (int)sizeof(whm_wki_t) + 16 ||
                        len == (int)sizeof(whm_wki3_t) + 16))) {
        whm_sync_inject(p, len, true);
        return WHM_TUN_VERBATIM;
    }
    if (p[5] == 11)
        return whm_sync_tunnel_state(p, len) ? WHM_TUN_SEALED : WHM_TUN_BADSIZE;
    if (p[5] == 3 && len == (int)sizeof(whm_cmd_t)) {
        memcpy(target, p + offsetof(whm_cmd_t, target), 15);
        target[15] = 0;
        memcpy(line, p + offsetof(whm_cmd_t, line), 159);
        line[159] = 0;
        return WHM_TUN_LINE;
    }
    return WHM_TUN_NOT;
}

/* (rc9) THE ANCHOR TELLS THE FLEET. 'keys approve' and 'keys forget' at the
   anchor's console pass the change on - signed lines every member runs
   only from its own anchor (console.c) - and an approval hands the newly
   approved panel the rest of the list ('keys push' does that on demand).
   The lines go out from a short-lived task of their own (4 KB, PSRAM: a
   signed send touches no flash): a signed send needs 2.7 KB of stack, and
   under the 'keys' verb the 4 KB console tasks have not that to spare
   (tools/gates/stackcheck.py). verb 1 approve, 2 forget, 3 push. */
typedef struct { uint8_t verb; char name[16], to[16]; uint8_t pk[32]; } keys_job_t;
static void keys_tx_task(void *arg)
{
    keys_job_t *j = arg;
    char line[160], hx[65];
    int sent = 0, tried = 0;
    if (j->verb == 1 || j->verb == 2) {
        if (j->verb == 1) {
            whm_id_hex(j->pk, hx);
            snprintf(line, sizeof(line), "keys approve %s %s", j->name, hx);
        } else {
            snprintf(line, sizeof(line), "keys forget %s", j->name);
        }
        tried++;
        sent += fleet_send(NULL, line, false) == ESP_OK;
    }
    if (j->verb == 1 || j->verb == 3) {     /* the list: to one, or to all */
        const char *to = j->verb == 1 ? j->name : j->to[0] ? j->to : NULL;
        whm_pin_info_t pi;
        for (int i = 0; whm_pin_at(i, &pi); i++) {
            if (to && !strcasecmp(pi.name, to)) continue;   /* its own */
            whm_id_hex(pi.pk, hx);
            snprintf(line, sizeof(line), "keys approve %s %s", pi.name, hx);
            tried++;
            sent += fleet_send(to, line, false) == ESP_OK;
        }
        crypto_wipe(&pi, sizeof(pi));
    }
    whm_ltsf("keys: %d of %d signed line%s sent%s%s - a panel takes them only "
             "from its own anchor, once it has approved this one\n", sent,
             tried, tried == 1 ? "" : "s", j->verb == 2 ? "" : " to ",
             j->verb == 2 ? "" : j->verb == 1 ? j->name
                           : j->to[0] ? j->to : "every panel");
    heap_caps_free(j);
    vTaskDeleteWithCaps(NULL);
}
esp_err_t whm_sync_keys_tell(int verb, const char *name, const uint8_t *pk,
                             const char *to)
{
    if (verb < 1 || verb > 3 || s_sock < 0) return ESP_ERR_INVALID_ARG;
    keys_job_t *j = heap_caps_calloc(1, sizeof(*j), MALLOC_CAP_SPIRAM);
    if (!j) j = calloc(1, sizeof(*j));
    if (!j) return ESP_ERR_NO_MEM;
    j->verb = (uint8_t)verb;
    if (name) strlcpy(j->name, name, sizeof(j->name));
    if (to) strlcpy(j->to, to, sizeof(j->to));
    if (pk) memcpy(j->pk, pk, 32);
    if (xTaskCreatePinnedToCoreWithCaps(keys_tx_task, "whm_keys_tx", 4096, j,
                                        4, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        heap_caps_free(j);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* (rc9) /fw by address: the peer at ip sent a verified announce copy - it
   holds the fleet key - in the last 20 s (owd_us: the time of the last
   verified note, which a bare announce never sets), and its name is an
   approved pin here */
bool whm_sync_peer_ok(uint32_t ip)
{
    if (!ip) return false;
    int64_t now = esp_timer_get_time();
    char nm[16] = "";
    portENTER_CRITICAL(&s_up_mux);
    for (int i = 0; i < PEER_MAX; i++)
        if (s_up[i].name[0] && s_up[i].ver && s_up[i].ip == ip &&
            s_up[i].owd_us && now - s_up[i].owd_us < 20000000LL) {
            memcpy(nm, s_up[i].name, sizeof(nm));
            break;
        }
    portEXIT_CRITICAL(&s_up_mux);
    nm[15] = 0;
    return nm[0] && whm_pin_approved(nm);
}

/* (rc9) a host 'ota' may send the write token to: an approved panel's name
   (mDNS names are any case; "one.local" is One), or an address the table
   verified for an approved panel. The token is the fleet's, derived from
   the key every approved panel holds: it goes nowhere else */
bool whm_sync_fleet_host(const char *host)
{
    if (!host) return false;
    char h[48];
    const char *p = strstr(host, "://");
    strlcpy(h, p ? p + 3 : host, sizeof(h));
    if (h[0] == '@') memmove(h, h + 1, strlen(h));
    char *e = strpbrk(h, "/:");
    if (e) *e = 0;
    size_t hl = strlen(h);
    if (hl > 6 && !strcasecmp(h + hl - 6, ".local")) h[hl - 6] = 0;
    if (!h[0]) return false;
    struct in_addr a;
    if (inet_aton(h, &a)) return whm_sync_peer_ok(a.s_addr);
    return whm_pin_approved_ci(h);
}

void whm_sync_life_send(uint8_t idx, uint8_t side, uint32_t gen,
                        const uint8_t *col64)
{
    if (s_sock < 0) return;
    whm_life_edge_t e;
    memcpy(e.magic, "WHML", 4);
    e.ver = 1;
    e.type = 2;
    e.idx = idx;
    e.side = side;
    e.gen = gen;
    memcpy(e.cells, col64, 64);
    /* (rc9) sealed, as the rest of the state plane */
    if (txq_put(&e, (int)sizeof(e), 0, 1, 1, 0, 1, 0) != TXQ_SELF) return;
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(WHM_SYNC_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    uint8_t sb[sizeof(e) + 16];
    memcpy(sb, &e, sizeof(e));
    int sl = seal_tx(sb, (int)sizeof(e));
    sendto(s_sock, sb, (size_t)sl, 0, (struct sockaddr *)&dst, sizeof(dst));
}

bool whm_sync_life_edge(uint8_t peer_idx, uint8_t side, uint8_t *out64,
                        uint32_t *gen)
{
    if (peer_idx >= 8 || side >= 2) return false;
    edge_store_t *st = &s_edges[peer_idx][side];
    if (!st->have) return false;
    memcpy(out64, st->cells, 64);
    if (gen) *gen = st->gen;
    return true;
}

void whm_sync_status_print(void)
{
    printf("fw:        %s (me)\n", WHM_VERSION_STR);
    printf("mode:      %s\n", s_smode == SM_SOFTAP ? "softap"
                              : s_smode == SM_AUTO ? "auto (elections)"
                                                   : "off");
    if (s_smode == SM_AUTO) {
        printf("prio:      %u%s\n", (unsigned)s_prio,
               s_prio == 0 ? " (follower-only)" : "");
        printf("anchor:    %s%s\n", whm_sync_anchor_name(),
               s_role == WHM_SYNC_CONDUCTOR ? " (me)" : "");
    }
    printf("role:      %s", role_name((uint8_t)s_role));
    if (s_role == WHM_SYNC_MEMBER) {
        printf(" of '%s'", s_peer_name[0] ? s_peer_name : "?");
    }
    printf("\n");
    if (s_role == WHM_SYNC_CONDUCTOR) {
        int st = whm_wifi_ap_stations();
        printf("ssid:      %s (%d station%s)\n", whm_wifi_ssid(),
               st < 0 ? 0 : st, st == 1 ? "" : "s");
    }
    int64_t tsf = whm_wifi_tsf_now();
    if (tsf > 0) printf("tsf:       %lld us\n", (long long)tsf);
    /* (rc16) the access point this panel is on, and the fleet's panels on
       another: one fleet, one access point */
    uint16_t ap16 = whm_wifi_ap16();
    if (ap16) {
        uint32_t mv, mf, dc; uint8_t rs, ch; bool pn;
        whm_wifi_ap_stats(&mv, &mf, &dc, &rs, &ch, &pn);
        printf("ap:        ..:%02x:%02x (channel %u%s); %lu move%s, %lu refused\n",
               (unsigned)(ap16 >> 8), (unsigned)(ap16 & 255), (unsigned)ch,
               pn ? "; the fleet's, pinned" : "", (unsigned long)mv, mv == 1 ? "" : "s",
               (unsigned long)mf);
        uint32_t nm0 = ms_now();
        for (int i = 0; i < PEER_MAX; i++) {
            if (!else_fresh(&s_else[i], nm0)) continue;
            printf("elsewhere: %s (prio %u) on ..:%02x:%02x, its clock %+ld ms from "
                   "ours, %u cop%s - not one fleet until one access point\n",
                   s_else[i].nm, (unsigned)s_else[i].prio, (unsigned)(s_else[i].ap >> 8),
                   (unsigned)(s_else[i].ap & 255), (long)s_else[i].d_ms,
                   (unsigned)s_else[i].n, s_else[i].n == 1 ? "y" : "ies");
        }
    }
    if (s_role == WHM_SYNC_MEMBER) {
        if (s_last_cond_us) {
            printf("%s: heard %llds ago; wall clock %s\n", leader_word(),
                   (long long)((esp_timer_get_time() - s_last_cond_us)
                               / 1000000),
                   s_wall_applied ? "taken from flock" : "own (SNTP)");
        } else {
            printf("%s: not heard yet\n", leader_word());
        }
    }
    int np = 0;
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < PEER_MAX; i++) {
        if (!s_peers[i].name[0]) continue;
        int64_t age = (now - s_peers[i].last_us) / 1000000;
        if (age > 30) continue;            /* stale */
        if (!np) printf("peers:\n");
        np++;
        printf("  %-15s %-9s fw %-8s %llds ago  %.1fC %.0f%%\n",
               s_peers[i].name, role_name(s_peers[i].role), s_peers[i].fw,
               (long long)age, s_peers[i].temp_c, s_peers[i].rh);
    }
    if (!np) printf("peers:     none heard in 30s\n");
    {
        whm_sync_upeer_t up[PEER_MAX];
        int nu = whm_sync_upeers(up, PEER_MAX);
        printf("unicast:   %d peer%s%s", nu, nu == 1 ? "" : "s",
               nu ? " (live video fan-out):" : " - live video broadcasts");
        for (int i = 0; i < nu; i++)
            printf(" %s@%u.%u.%u.%u", up[i].name,
                   (unsigned)(up[i].ip & 255), (unsigned)((up[i].ip >> 8) & 255),
                   (unsigned)((up[i].ip >> 16) & 255),
                   (unsigned)(up[i].ip >> 24));
        printf("\n");
    }
    if (s_smode == SM_OFF && s_role == WHM_SYNC_OFF) {
        int vis = 0;
        int64_t now2 = esp_timer_get_time();
        for (int i = 0; i < PEER_MAX; i++)
            if (s_peers[i].name[0] &&
                now2 - s_peers[i].last_us < 30000000LL) vis++;
        if (vis)
            printf("        (mode off: you can SEE the fleet; it "
                   "cannot see you - 'sync auto' to join)\n");
    }
    {
        char why[64];
        uint32_t le = lead_eff_us(why, sizeof(why));
        printf("lead:   %u ms (%s; configured %u ms - 'sync lead <ms>' "
               "100-1000, 'sync lead adapt on|off')\n", (unsigned)(le / 1000),
               why, (unsigned)(lead_cfg_us() / 1000));
        uint16_t md, p9, mx; uint8_t nn;
        owd_stats(&md, &p9, &mx, &nn);
        if (nn)
            printf("delay:  one-way, fast path, last %u: median %u.%u ms, "
                   "p95 %u.%u ms, max %u.%u ms\n", nn, md / 10, md % 10,
                   p9 / 10, p9 % 10, mx / 10, mx % 10);
    }
    printf("rx:     ann=%u life=%u cmd=%u play=%u\n",
           (unsigned)s_ctr_rx_ann, (unsigned)s_ctr_rx_life,
           (unsigned)s_ctr_rx_cmd_alias(), (unsigned)s_ctr_rx_play);
    printf("sender: %u sent for the display task, %u dropped (ring full), "
           "worst %u.%u ms, %u queued\n", (unsigned)s_txq_sent,
           (unsigned)s_txq_drop, (unsigned)(s_txq_worst_us / 1000),
           (unsigned)(s_txq_worst_us % 1000 / 100), (unsigned)s_txq_n);
    whm_ltsf("fleet:  exec=%u q=%u | drop: ver=%u size=%u dup=%u self=%u "
             "full=%u | refused unsigned=%u\n",
           (unsigned)s_ctr_cmd_exec, (unsigned)s_fq_n,
           (unsigned)s_ctr_drop_ver, (unsigned)s_ctr_drop_size,
           (unsigned)s_ctr_drop_dup, (unsigned)s_ctr_drop_self,
           (unsigned)s_ctr_drop_full, (unsigned)s_ctr_refused);
    /* (rc9) the door's refusals, and the identities - the LAST line, so
       'fleet sync status' brings every panel's back (a fleet line's answer
       is the last line printed, 159 characters): the unsigned count again,
       first, with the counts most needed */
    printf("trust:  unsigned=%u not approved=%u bad signature=%u replay=%u "
           "unchecked (flood)=%u | pins %d approved, %d pending | for the "
           "watch=%u | strict %s\n", (unsigned)s_ctr_refused,
           (unsigned)s_ctr_unapproved, (unsigned)s_ctr_badsig,
           (unsigned)s_ctr_replay, (unsigned)whm_id_verify_refused(),
           whm_pin_count(), whm_pend_count(), (unsigned)s_ctr_tunnel,
           s_sec_mode == 1 ? "on" : s_sec_mode == 2 ? "OFF"
           : kf_have() ? "auto (on: keyed)" : "auto (off: no key yet)");
}

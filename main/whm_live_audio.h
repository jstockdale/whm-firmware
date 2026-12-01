/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * whm_live_audio.h - the live lane's SOUND (0.76.0-rc4; docs/MEDIA.md).
 *
 * The /live page (and whmcast) send Opus - 48 kHz stereo, 20 ms packets -
 * beside the video: POST /stream/audio on the ingest panel, which stamps
 * each bundle's due on the video's own timeline (whm_media.c: one lane,
 * one clock), plays its own copy and fans the packets out to the other
 * panels (sync.c, type-20 datagrams, sealed). Every panel decodes them
 * (libopus, fixed point: components/opus) and plays each sample at its due
 * TSF on the mp3 player's sync engine (mp3_player.c, MODE L) - the engine
 * that holds the fleet's music together.
 *
 * The packet framing check is here (whm_la_pkt.c, pure C - the video
 * harness and the host tests build it); the receiver, the decoder and the
 * pump are mp3_player.c's (MODE L).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WHM_LA_RATE        48000  /* the lane's only rate (Opus's own) */
#define WHM_LA_PKT_SAMPLES 960    /* the lane's only packet: 20 ms */
#define WHM_LA_PKT_MAX     1275   /* bytes in one packet (RFC 6716 R2's
                                     frame limit; 510 kbit/s at 20 ms) */
#define WHM_LA_POST_MAX    10     /* packets in one POST (200 ms) */
#define WHM_LA_SKIP_MAX    2000   /* the encoder's pre-skip, samples */
#define WHM_LA_BODY_MAX    (WHM_LA_POST_MAX * (2 + WHM_LA_PKT_MAX))

/* One Opus packet's length in samples at 48 kHz, or -1 if its framing is
   invalid: RFC 6716 3.1-3.2 exactly as libopus's opus_packet_parse_impl
   judges a packet that is not self-delimited (the host test checks the
   two agree, packet for packet, on a million random ones). */
int  whm_la_pkt_samples(const uint8_t *p, int len);

/* A bundle: npk x (u16 little-endian length, that many bytes), exactly
   len bytes, every packet 1..WHM_LA_PKT_MAX bytes and WHM_LA_PKT_SAMPLES
   long. */
bool whm_la_bundle_ok(const uint8_t *b, int len, int npk);

/* A bundle for this panel to play (mp3_player.c, MODE L): from the ingest
   panel `from`, cast stream `sid`; its first packet starts at sample idx
   of the stream and is due at TSF `due` (the rest follow every 20 ms);
   `skip` is the encoder's pre-skip. Called by the sync receive task (the
   other panels) and by httpd (the ingest's own copy); copies and returns
   at once. The bundle must have passed whm_la_bundle_ok. */
void whm_la_rx(const char *from, uint32_t sid, int64_t idx, int64_t due,
               uint16_t skip, const uint8_t *b, int len, int npk);

typedef struct {
    int      state;               /* 0 off, 1 waiting, 2 playing, 3 busy */
    char     from[17];            /* the stream's ingest panel */
    char     busy[24];            /* why not playing (state 3) */
    uint32_t sid;
    uint32_t pkts_rx, pkts_played, pkts_plc, pkts_late, pkts_dup,
             pkts_drop;           /* rx: stored; played: decoded from a
                                     packet; plc: concealed (lost or late;
                                     a stream's end not counted); late:
                                     come after the pump passed it; dup:
                                     held already; drop: refused (muted,
                                     another lane) */
    uint32_t streams, rearms;     /* streams started; timeline re-arms */
    uint32_t dec_us, dec_us_max;  /* one packet's decode: last, worst */
    int32_t  lead_ms;             /* the newest packet's due - now, rx */
    int32_t  err_us;              /* the engine's smoothed error */
    int32_t  err_worst_us;        /* its worst |err_us| from 3 s after this
                                     stream started playing (settled) */
    float    ppm;                 /* the resampler's correction */
    uint32_t steps;               /* the engine's physical steps (these
                                     four: the last stream's, after it) */
    /* (0.76.0-rc6) the DAC's own instants (mp3_player.c, MODE L) */
    uint32_t dry;                 /* descriptors the DAC played that the
                                     pump had not written in time (5 ms of
                                     silence each) - each made up at once */
    uint32_t meas, meas_old;      /* measurements taken at the DAC's
                                     instant; on waking instead (rc5's way:
                                     the DAC's counts not known) */
    uint32_t wake_us, wake_us_max;/* how long after the DAC's instant the
                                     pump woke to measure, smoothed and
                                     worst: what rc4-rc5's measurement
                                     (taken on waking) was off by */
    int32_t  trim_us;             /* this panel's trim ('media trim') */
} whm_la_stats_t;
void whm_la_init(void);           /* app_main, before sync and http */
void whm_la_stats(whm_la_stats_t *o);
void whm_la_status_print(void);   /* 'media status': the sound's lines */
void whm_la_sound_line(void);     /* (rc6) 'media sound': one line, the
                                     last printed - a fleet line's answer */
int  whm_la_trim_cmd(int argc, char **argv);   /* (rc6) 'media trim' */

/* (0.76.0-rc6) THE DAC'S OWN INSTANTS (audio_test.c): the I2S DMA's end-
   of-descriptor interrupt counts the descriptors it has finished and
   stamps the newest (esp_timer, us); the driver's queue overflowing counts
   a descriptor it played that nobody had written in time (dry). */
typedef struct {
    uint32_t eof;                 /* descriptors finished since boot */
    uint32_t dry;                 /* ...of them played unwritten */
    int64_t  eof_us;              /* esp_timer when the newest finished */
} whm_dac_clock_t;

#ifdef __cplusplus
}
#endif

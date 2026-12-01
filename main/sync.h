/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WHM_SYNC_OFF = 0,
    WHM_SYNC_CONDUCTOR = 1,
    WHM_SYNC_MEMBER = 2,
} whm_sync_role_t;

esp_err_t whm_sync_init(void);                 /* resume role from NVS */
esp_err_t whm_sync_conduct(void);
esp_err_t whm_sync_join(const char *conductor_name);
esp_err_t whm_sync_auto(void);                /* join elections */
esp_err_t whm_sync_anchor(void);              /* claim now, prio>=200 */
esp_err_t whm_sync_set_prio(uint8_t prio);    /* 0 = follower-only */
const char *whm_sync_anchor_name(void);
uint8_t   whm_sync_prio(void);
int       whm_sync_mode(void);
esp_err_t whm_sync_follow(const char *name);  /* member, wifi untouched */
esp_err_t whm_sync_off(void);
bool      whm_sync_wall_from_flock(void);
const char *whm_sync_peer(void);
void whm_sync_name_refresh(void);
int64_t   whm_sync_conductor_age_us(void);    /* -1 when n/a */
whm_sync_role_t whm_sync_role(void);
void whm_sync_status_print(void);
void whm_sync_discover_print(void);
esp_err_t whm_sync_fleet_send(const char *line);
#define WHM_PLAY_F_STOP   0x01   /* end the show */
#define WHM_PLAY_F_PAUSE  0x02   /* ...remembering start_us as the spot */
#define WHM_PLAY_F_NEXT   0x04   /* the conductor's auto-advance: the SAME
                                    show's next track (a unit that walked
                                    out stays out) - 0.73.3 */
esp_err_t whm_sync_play_send(uint8_t flags, int64_t start_tsf,
                             int64_t start_us, const char *name,
                             const char *sha, int shots);
void whm_sync_lat_apply(void);
void whm_sync_lat_stats(uint16_t *med, uint16_t *p95,
                        uint16_t *mx, uint8_t *n);
/* 0.74.2: the input names its window; stamp with whm_ui_walk_send() */
esp_err_t whm_sync_walk_input_send(uint8_t act, int64_t anchor,
                                   uint32_t exec_step, float arg);
esp_err_t whm_sync_wkparams_send(int64_t anchor, uint32_t cam_step,
                                 float cam, uint8_t strips);
esp_err_t whm_sync_dayclock_send(uint8_t f_q8, uint16_t minod);
bool whm_sync_is_conductor(void);
/* WORLD (type 18, 0.74.2): the owner's complete walker world record */
esp_err_t whm_sync_world_send(int64_t anchor, uint8_t owner, uint16_t n_in,
                              const void *w, uint16_t len);
esp_err_t whm_sync_oracle_send(uint8_t a8, uint32_t step,
                               uint64_t h, uint16_t hs);
esp_err_t whm_sync_wkb_send(uint8_t owner, float x, int8_t y,
                            uint8_t st, int8_t dir, uint16_t timer,
                            uint32_t step, float tgt, float vx,
                            float vy, float spd, int8_t sdir,
                            uint8_t phase, uint8_t turn_cd,
                            uint8_t fresh);
esp_err_t whm_sync_mab_send(int64_t epoch, int64_t tsf, int32_t phase_us);
esp_err_t whm_sync_nye_send(const char *tz, uint16_t year,
                            int64_t start_tsf);
/* (0.76.0) the fire beacon (type 34): a fire_wire_t, sealed and sent to the
   fleet (fire.c's poller task) */
esp_err_t whm_sync_fire_send(const void *wire, int len);
esp_err_t whm_sync_djb_send(bool playing, uint32_t rate, uint8_t ch,
                            const char *title);
const char *whm_sync_node_name(void);
const char *whm_sync_peer_fw(const char *name);
void whm_sync_status_brief(char *mode16, char *role16,
                           uint8_t *prio, char *anchor16);
/* (0.76.0-rc3) type-15 LIVE frames (layout 4, docs/MEDIA.md), sent by
   the live sender task (sync.c, THE LIVE SENDER): a frame of coding enc
   (WHM_LIVE_ENC_*), cut into sealed fragments that all carry the same
   absolute due TSF, by unicast to every fresh peer (broadcast when none is
   known), with ENOMEM retry and burst pacing. One producer (httpd):
     take()  a buffer to receive a frame into (WHM_MEDIA_FRAME_MAX bytes;
             *slot set), waiting up to wait_ms for one; NULL: none free, or
             no PSRAM;
     idle()  then wait, up to wait_ms, until the frame before is out - true
             when it is; only then stamp the frame's due;
     give()  it to be sent (with no sender task, it is sent there and then),
             or drop() it unsent.
   Each fan-out is recorded in whm_media_note_fanout. */
uint8_t  *whm_sync_live_take(uint32_t wait_ms, int *slot);
bool      whm_sync_live_idle(uint32_t wait_ms);
void      whm_sync_live_give(int slot, uint32_t seq, uint8_t enc, uint16_t w,
                             uint16_t h, uint32_t pts, int64_t due,
                             uint32_t len);
void      whm_sync_live_drop(int slot);
void      whm_sync_t15_stats(uint32_t *rx, uint32_t *door, uint32_t *tx,
                             uint32_t *txfail);
/* (0.76.0-rc4) the lane's SOUND to the other panels: one bundle (npk Opus
   packets, whm_la_bundle_ok-checked) from httpd, cut into type-20
   datagrams of whole packets, each with its first packet's sample index
   and due, sealed, queued for the live sender (which sends them before
   and between a frame's fragments) - or sent here with no sender task.
   Returns the datagrams queued, -1 when the queue was full (dropped). */
int       whm_sync_live_audio_put(uint32_t sid, int64_t idx, int64_t due,
                                  uint16_t skip, const uint8_t *b, int len,
                                  int npk);
int       whm_sync_txbench(int n);          /* (rc6) 'media txbench' */
void      whm_sync_t20_stats(uint32_t *rx, uint32_t *door, uint32_t *tx,
                             uint32_t *txfail, uint32_t *qdrop);

/* ---- the unicast peer table (0.74.1; trust 0.74.2) --------------------
   Each peer's IPv4 is learned from the source address of its type-1
   announce, keyed by node name, kept only when it is on this unit's own
   subnet, one name per address, and expired after WHM_SYNC_UPEER_TTL_MS
   without a refresh. A keyed 0.74.2 panel also sends a VERIFIED copy of
   its announce: sealed with the fleet key over the announce and the
   address it is sent from, so a replay from anywhere else fails. Only a
   verified copy moves a name to a new address. An unverified note (the
   plain announce, a sealed beacon, a 0.74.1 peer) refreshes an entry at
   its own address, adds a new name, or keeps a second address beside an
   unverified name until one expires - never more than two - and never
   moves or evicts a verified entry. So a LAN host WITHOUT THE FLEET KEY
   can add a destination (a name the fleet has not verified) but cannot
   take a verified panel off the table. Until rc9 the key was not hard to
   get (0.74.2 review #1): the anchor wrapped it to any newly pinned name
   (B-3). Since 0.74.2-rc9 it wraps the key only to pins a person approved
   (crypto_id.c), so a verified entry is a panel holding the fleet key; a
   verified entry whose name is an approved pin is what /fw serves without
   the token (whm_sync_peer_ok). Use the table to send what would
   otherwise be a broadcast (held for DTIM, no ACK, basic rate) to each
   panel directly. */
#define WHM_SYNC_UPEER_TTL_MS 20000
typedef struct {
    char     name[16];
    uint32_t ip;                 /* network byte order */
    uint32_t age_ms;
} whm_sync_upeer_t;
int       whm_sync_upeers(whm_sync_upeer_t *out, int max);  /* fresh ones */
/* send buf to every fresh peer by unicast, or once by broadcast when none
   is known; returns the unicast count (0 = broadcast) or -1 on failure */
int       whm_sync_sendto_peers(const void *buf, int len);
bool whm_sync_secure_status(bool *strict);   /* keyed? *strict: as it is now */
int  whm_sync_secure_mode(void);             /* (rc9) 0 auto, 1 on, 2 off */
void whm_sync_secure_set_mode(int m);
/* (rc9) a new fleet key, on the anchor only (keys forget, secure rekey) */
esp_err_t whm_sync_rekey(const char *why);
/* (rc9) the peer at this IPv4 (network order) holds the fleet key (its
   verified announce copy came from there) and is an approved pin: /fw */
bool whm_sync_peer_ok(uint32_t ip4);
/* (rc9) host ("one.local", "One", "192.168.1.20") is a panel of this
   fleet: ota sends it the write token */
bool whm_sync_fleet_host(const char *host);
int whm_sync_peer_iter(int i, char n16[16], char f12[12],
                       uint32_t *age_ms, uint8_t *role);
void whm_sync_brief(int *role, int *fresh, int *stale,
                    uint32_t *anchor_age_ms);
void whm_sync_set_tap(void (*cb)(const uint8_t *, int));
void whm_sync_inject(const uint8_t *buf, int len, bool rebroadcast);
esp_err_t whm_sync_fleet_send_to(const char *target, const char *line);
/* (rc9) the same line, signed and sent, but not run here (an approval the
   anchor passes on) */
esp_err_t whm_sync_fleet_send_others(const char *target, const char *line);
/* (rc9) THE BRIDGE: a fleet line the paired watch tunneled, signed by this
   panel when it is one the watch could always send (shows, plays, reads),
   then sent; ESP_ERR_NOT_ALLOWED otherwise */
esp_err_t whm_sync_tunnel_line(const char *target, const char *line);
/* (rc9) a state packet the paired watch tunneled (a walk input, type 11),
   sealed with the fleet key, then injected here and broadcast */
bool whm_sync_tunnel_state(const uint8_t *buf, int len);
/* (rc9) THE TUNNEL'S DOOR: one datagram from the paired watch (a WHMCAST
   frame's payload), sorted and sent on - or not. WHM_TUN_LINE: an unsigned
   fleet line, its target and line copied out for the caller to sign on
   the console task (whm_sync_tunnel_line) */
enum { WHM_TUN_NOT = -1,         /* not forwarded: not a type the tunnel carries */
       WHM_TUN_VERBATIM = 0,     /* signed (284 B) or sealed (52/60 B): sent as is */
       WHM_TUN_SEALED = 1,       /* an unsealed walk input: sealed here, sent */
       WHM_TUN_LINE = 2,         /* an unsigned line: for the caller to sign */
       WHM_TUN_BADSIZE = 3 };    /* a walk input of another size: dropped */
int whm_sync_tunnel_rx(const uint8_t *p, int len, char target[16], char line[160]);
/* (rc9) inside a fleet line: it came signed from this panel's anchor */
bool whm_sync_exec_from_anchor(void);
/* (rc9) the anchor passes a pin change on: 1 approve (name, pk; then the
   rest of the list to that panel), 2 forget (name), 3 push the list (to a
   panel, or NULL: every panel) - signed lines, from a task of their own */
esp_err_t whm_sync_keys_tell(int verb, const char *name, const uint8_t *pk,
                             const char *to);
uint32_t  whm_sync_lead_ms(void);          /* the configured lead */
void      whm_sync_set_lead_ms(uint32_t ms);
void      whm_sync_set_lead_adapt(bool on);  /* adaptive lead (0.74.2) */
/* one-way delay of fast-path datagrams heard here, 0.1 ms units (0.74.2) */
void      whm_sync_owd_stats(uint16_t *med_q, uint16_t *p95_q,
                             uint16_t *max_q, uint8_t *n);
void      whm_sync_defer_line(const char *line, int64_t at);
void      whm_sync_defer_line_ex(const char *line, int64_t at,
                                 const char *origin, bool bcast);
/* true only inside a fleet-scheduled line, on the exec task */
bool      whm_sync_exec_ctx(char *origin, size_t n, bool *bcast);
/* the HTTP write token (0.74.2): 24 hex + NUL; the fleet's if keyed */
bool      whm_sync_http_token(char *out, size_t n);
bool      whm_sync_http_token_new(void);   /* key-less panels only */
/* inside a fleet-scheduled line: its shared deadline (the exec_at every
   unit received), else 0 - derive fleet-wide start times from this, never
   from the clock at execution (FS-12) */
int64_t   whm_sync_exec_at(void);
/* inside a fleet-scheduled line: it came Ed25519-signed (284 B) or from
   this unit; false for a legacy unsigned 212 B line, and outside */
bool      whm_sync_exec_signed(void);
/* (rc6) inside a fleet line from another panel: send its result line to
   that console now - for a line about to reboot this panel ('ota',
   'reboot'); a no-op anywhere else */
void      whm_sync_fleet_result_now(int rc);
/* (rc7) THE SENDER: the calling task's network sends (the walker's
   keyframes, params, oracle, WORLD, dayclock, NYE, life edges) go to
   whm_net_tx instead of blocking it - the display task registers */
void      whm_sync_tx_here(void);
void      whm_sync_tx_stats(uint32_t *sent, uint32_t *drop,
                            uint32_t *worst_us, uint8_t *queued);
bool      whm_sync_pop_due(char *out, size_t olen);
void whm_sync_life_send(uint8_t idx, uint8_t side, uint32_t gen,
                        const uint8_t *col64);
bool whm_sync_life_edge(uint8_t peer_idx, uint8_t side, uint8_t *out64,
                        uint32_t *gen);

#ifdef __cplusplus
}
#endif

/* a console line stamped with the local wall clock, [HH:MM:SS.mmm], the
   stamp and the line one write (0.74.2-rc12: this task's stdout held -
   another task's line cannot land between them) */
void whm_ltsf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* a stamped line written in pieces: the stamp, then printf... until the
   line's last piece, then _end - nothing between may wait on a task */
void whm_lts_begin(void);
void whm_lts_end(void);

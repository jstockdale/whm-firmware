/* Video harness - the simulator's own interface (sim.c <-> scen.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "hv.h"
#include "hv_contract.h"   /* the spec: limits, codes, the peer type */

/* ---- each panel's functions, by unit (weak: an older tree may lack
        some - scen.c reports a missing one as a failure) ------------- */
#if HV_LVL   /* 0.76.0-rc3: a fragment carries its frame's coding */
#define HV_FRAG_ARGS (const char *, uint32_t, uint8_t, uint8_t, uint8_t, \
        uint16_t, uint16_t, uint32_t, int64_t, const uint8_t *, uint16_t)
#else
#define HV_FRAG_ARGS (const char *, uint32_t, uint8_t, uint8_t, \
        uint16_t, uint16_t, uint32_t, int64_t, const uint8_t *, uint16_t)
#endif
#define UFNS(X) \
    X(void, whm_id_init, (void)) \
    X(bool, whm_ui_screen_set, (const char *)) \
    X(bool, whm_ui_pattern_set, (const char *)) \
    X(void, whm_ui_show_text, (const char *)) \
    X(int, whm_http_start, (void)) \
    X(int, whm_sync_init, (void)) \
    X(int, whm_media_live_frag, HV_FRAG_ARGS) \
    X(int, whm_media_play, (const char *, int64_t, int)) \
    X(void, whm_media_stop, (void)) \
    X(void, whm_media_live_begin, (void)) \
    X(void, whm_media_live_rx, (uint16_t, uint8_t, uint8_t, uint16_t, uint16_t, \
        uint32_t, const uint8_t *, uint16_t, int64_t)) /* 0.74.0's rx entry */ \
    X(void, whm_media_poll, (void)) \
    X(void, whm_media_tick, (int64_t)) \
    X(void, whm_media_after_present, (void)) \
    X(int, whm_sync_upeers, (hv_upeer_t *, int)) \
    X(bool, whm_sync_http_token, (char *, size_t)) \
    X(bool, whm_sync_http_token_new, (void)) \
    X(int, whm_settings_set_str, (const char *, const char *)) \
    X(int, whm_settings_set_u8, (const char *, uint8_t)) \
    X(void, hv_unit_init, (void)) \
    X(void, hv_console_loop, (void *)) \
    X(void, hv_httpd_loop, (void *)) \
    X(void, hv_ui_loop, (void *)) \
    X(int, hv_media_state, (void)) \
    X(int64_t, hv_media_shown_due, (void)) \
    X(uint32_t, hv_media_nidx, (void)) \
    X(uint32_t, hv_media_nframes, (void)) \
    X(int32_t, hv_media_shown_fi, (void)) \
    X(int, hv_media_file_open, (void)) \
    X(int64_t, hv_media_start, (void)) \
    X(int, hv_media_ring_alloc, (void)) \
    X(uint32_t, hv_media_drop, (int)) \
    X(uint32_t, hv_media_shown, (void)) \
    X(uint32_t, hv_media_reanchors, (void)) \
    X(int, hv_sync_keyed, (void)) \
    X(uint32_t, hv_sync_key_fp, (void)) \
    X(int, hv_sync_role, (void)) \
    X(void, hv_sync_strict, (int)) \
    X(void, hv_sync_t15, (uint32_t *, uint32_t *, uint32_t *, uint32_t *)) \
    X(int, hv_sync_seal, (uint8_t *, int)) \
    X(void, hv_sync_t20, (uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *)) \
    X(void, hv_sync_ann_tag, (const uint8_t *, int, uint32_t, uint8_t *)) \
    X(uint32_t, hv_sync_lead_eff, (char *, int)) \
    X(int, hv_ui_mode, (void)) \
    X(int, hv_ui_pattern, (void)) \
    X(int, hv_ui_screen, (void)) \
    X(int, hv_ui_is_screens, (void)) \
    X(int, hv_ui_pat_media, (void)) \
    X(int, hv_ui_pat_idx, (const char *)) \
    X(int, hv_ui_scr_idx, (const char *)) \
    X(int, hv_ui_wkq_n, (void)) \
    X(const char *, hv_http_live_page, (void)) \
    X(void, whm_sync_tx_here, (void)) /* (rc7) the sender */ \
    X(void, whm_sync_tx_stats, (uint32_t *, uint32_t *, uint32_t *, uint8_t *)) \
    X(int, whm_sync_dayclock_send, (uint8_t, uint16_t)) \
    X(int, whm_sync_oracle_send, (uint8_t, uint32_t, uint64_t, uint16_t)) \
    X(int, whm_sync_world_send, (int64_t, uint8_t, uint16_t, const void *, uint16_t)) \
    X(int, whm_sync_nye_send, (const char *, uint16_t, int64_t)) \
    X(void, whm_sync_status_print, (void)) /* (rc7) 'sync status' */ \
    X(void, whm_sync_status_brief, (char *, char *, uint8_t *, char *)) \
    X(int, whm_sync_peer_iter, (int, char *, char *, uint32_t *, uint8_t *)) \
    X(int, whm_pin_count, (void)) /* (rc9) the pin store */ \
    X(int, whm_pend_count, (void)) \
    X(bool, whm_pin_approved, (const char *)) \
    X(bool, whm_sync_tunnel_state, (const uint8_t *, int)) /* (rc9) the bridge */ \
    X(int, whm_sync_tunnel_rx, (const uint8_t *, int, char *, char *)) \
    X(int, whm_sync_tunnel_line, (const char *, const char *)) \
    X(void, whm_sync_inject, (const uint8_t *, int, bool)) \
    X(bool, whm_sync_peer_ok, (uint32_t)) \
    X(int, hv_sync_key, (uint8_t *)) /* the fleet key's bytes */ \
    X(void, hv_sync_anchor, (char *)) /* whom it follows */ \
    X(int64_t, hv_ui_sky_off, (void)) /* the sky clock's offset, s */ \
    X(int, hv_kv_count, (const char *)) /* NVS keys with a prefix */ \
    X(int, hv_dj_rx, (void)) /* DJ announces the player took */ \
    X(uint32_t, hv_ui_nye_seq, (void)) /* NYE joins */ \
    X(bool, whm_sync_life_edge, (uint8_t, uint8_t, uint8_t *, uint32_t *))

typedef struct {
#define HV_FIELD(ret, name, args) ret (*name) args;
    UFNS(HV_FIELD)
#undef HV_FIELD
} ufn_t;
extern ufn_t U[HV_UNITS];
bool ufn_have(int u, const char *what, const void *fp);   /* reports */

/* ---- the world ------------------------------------------------------ */
extern int64_t g_now;              /* sim time on the TSF timeline, us */
extern int g_nunits;
extern const char *k_names[HV_UNITS];
typedef struct {
    int dtim;                      /* broadcasts held for a 307.2 ms DTIM */
    double loss_b, loss_u;         /* per-receiver datagram loss */
    int64_t tsf_jump_at, tsf_jump_by;  /* router reboot: TSF steps back */
    int64_t tsf_drop_at, tsf_drop_len; /* a link dropout: TSF reads 0 ... */
    int tsf_drop_u;                    /* ...on this unit only */
    int64_t cmd_delay_us[HV_UNITS];    /* extra delay of type-3 to a unit */
    int drop_u_type, drop_u_n;         /* the MAC gives up on the next n
                                          unicast datagrams of this type */
    uint32_t seed;
    int air_us;                        /* (rc3) a panel's airtime a datagram,
                                          if set (else 54 Mbit/s) - see
                                          HV_BENCH_AIR_US */
} net_cfg_t;
extern net_cfg_t g_net;
/* (rc3) the bench's air, measured: rc2 fanned a 48 KB RLE frame (36
   fragments) to two peers - 72 datagrams - in ~410 ms ('media status',
   due +-12 ms left of 400; the owner's 2 fps): 5.7 ms a datagram, ENOMEM
   waits included. The default model (54 Mbit/s, ~0.3 ms) is 20 x faster
   and never showed it. */
#define HV_BENCH_AIR_US 5700
typedef struct {
    uint64_t sent, delivered, lost, mbox_drop, enomem, to_stranger, bcast,
             ucast, t15, t15_bcast;
} net_stats_t;
extern net_stats_t g_ns;

void sim_reset(int nunits, const char *sdroot);
void sim_boot_units(void);         /* identities, http, sync, ui tasks */
void sim_run(int64_t until);
void sim_run_for(int64_t us);
bool sim_run_until(bool (*cond)(void), int64_t timeout_us);
int64_t sim_tsf(int u);
void sim_inject(int to, uint32_t src_ip, const void *b, int n);  /* raw */
uint32_t sim_ip(int u);
int  sim_console(int u, const char *line);      /* runs it, returns rc */
int  sim_http(int u, int method, const char *uri, const uint8_t *body,
              size_t len, uint32_t client_ip, char *resp, size_t rn);
void sim_http_auth(const char *a);   /* "auto" (default), "" none, or literal */
/* (rc4) THE REPLY STALL: a reply is written in pieces (esp_http_server);
   on a socket the panel left without TCP_NODELAY, Nagle holds all but the
   first until the client's delayed ACK - the client has its answer this
   much later (default 40000: Linux's floor; 0 = not modelled) */
extern int64_t g_delack_us;
extern uint32_t g_delack_n;          /* replies that waited for it */
/* rc6: GET /fw-style - X-WHM-FW-Want sent, the binary body and the answer's
   X-WHM-FW-Len / Retry-After kept, with the sim times it took */
typedef struct {
    int status;
    uint8_t *body;                   /* malloc'd; the caller frees */
    size_t n;
    char x_len[16], x_retry[8];
    int64_t t_ask, t_first, t_last, t_done;
} sim_fw_rx_t;
int  sim_http_fw(int u, const char *uri, const char *want, sim_fw_rx_t *o);
extern uint32_t g_fw_client_ip;     /* (rc7) sim_http_fw's client address */
extern uint32_t g_fres_seq0[HV_UNITS]; /* (rc7) the first result line's number */
extern int g_fres_n[HV_UNITS];      /* (rc7) result lines sent, per panel */
/* (rc7) every datagram a panel sends while g_txrec_on: its type, length,
   the task that sent it, and (an oracle rung) its step; (rc8) when */
typedef struct { int u; uint8_t type; int n; uint32_t step; char task[24];
                 uint8_t b[128]; int64_t t; } txrec_t;   /* (rc9) 128: a keywrap */
extern txrec_t g_txrec[4096];
extern int g_ntxrec, g_txrec_on;
extern uint8_t hv_boot_prio[HV_UNITS]; /* (rc7) election prio set before boot */
/* (rc9) the identities the harness gives the panels (fixed, by index), and
   whether each panel has the others pinned as an rc8 fleet would (1, the
   default: rc9 keeps them approved) or none (0: a fresh fleet) */
extern int g_hv_seed_pins;
extern uint8_t g_hv_sk[HV_UNITS][64], g_hv_pk[HV_UNITS][32],
               g_hv_xsk[HV_UNITS][32], g_hv_xpk[HV_UNITS][32];
#define HV_T0 (7960187LL * 1000000LL)  /* the sim's first instant (T0_TSF) */
void sim_fake_server(const char *host, const char *path, const uint8_t *b,
                     size_t n);
void sim_set_hook(void (*fn)(int u, const char *op));
void sim_spawn(const char *name, void (*fn)(void *), void *arg);
void sim_sleep(int64_t us);         /* from a driver task */
const char *sim_cur_name(void);     /* "One/ui", "Two/console", ... */
const char *sim_log(int u);         /* everything panel u printed */
void sim_log_clear(int u);
uint64_t sim_unexpected(void);

/* ---- what each panel showed: one record per flip --------------------- */
enum { CL_BLACK = -1, CL_GARBAGE = -2, CL_SCREEN = -100, CL_PATTERN = -200 };
typedef struct { int64_t tsf; int cls; int strip; int mode; } shown_t;   /* mode: cls_add's */
typedef struct { shown_t *v; int n, cap; } shown_log_t;
extern shown_log_t g_shown[HV_UNITS];
void cls_reset(void);
void cls_add(const uint8_t *crop, int id, int strip);
int  cls_of(const uint8_t *fb, int *strip);
/* (rc3) the colour mode panel u's frames must be drawn in from settle_us on
   (1 dithered, 0 as sent; the firmware's default is 1); the counts of
   frames drawn in it and not */
void sim_expect_dither(int u, int on, int64_t settle_us);
extern int g_dith_want[HV_UNITS], g_dith_ok[HV_UNITS], g_dith_bad[HV_UNITS];
uint64_t fnv64(const void *p, size_t n);

/* type-15 seen on the wire (sender view): seq -> due */
typedef struct { uint32_t seq; int64_t due; uint16_t w, h; uint32_t total; } t15_t;
extern t15_t *g_t15;
extern int g_nt15;

/* (rc4) the sound each panel was handed to play (whm_la_rx, the stub of
   mp3_player.c's MODE L), one record per packet: who it came from, the
   stream, its sample index and due, the gate's verdict there (0 taken, or
   the WHM_LV_E_* refusing it), when it arrived, and a hash of its bytes */
typedef struct { char from[17]; uint32_t sid; int64_t idx, due, t; uint16_t skip;
                 int gate; uint64_t h; } la_rec_t;
extern la_rec_t *g_la[HV_UNITS];
extern int g_nla[HV_UNITS];
void sim_la_clear(void);
int  scen_main(int argc, char **argv);

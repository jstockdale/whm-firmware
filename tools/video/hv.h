/* Video harness - the interface between the simulator (sim.c, shared) and
 * each panel (the real firmware sources + stubs.c, renamed per panel).
 *
 * sim.c owns one TSF timeline, a cooperative scheduler (every firmware
 * task is a ucontext coroutine; a task runs until it delays or blocks),
 * a simulated Wi-Fi (station uplink with 8 TX buffers, an AP that relays
 * unicast at the link rate and broadcast at the basic rate, optionally
 * held for a 307.2 ms DTIM, per-receiver loss, a 6-deep UDP mailbox),
 * the HUB75 double buffer model and the scenarios. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define HV_UNITS 3
#define HV_SCR_R 17          /* screen sentinel: fill(17, screen, 34) */
#define HV_SCR_B 34
#define HV_PAT_R 51          /* other-pattern sentinel: fill(51, pat, 68) */
#define HV_PAT_B 68

/* ---- services sim.c provides to the per-panel stubs ------------------- */
int64_t hv_tsf(int u);                    /* 0 = no TSF */
int64_t hv_uptime(int u);
int64_t hv_wall_us(int u);
void    hv_sleep(int u, int64_t us);      /* the running task waits */
void    hv_crit(int u, int d);
void    hv_may_block(const char *what);  /* (rc2) dies inside a critical section */
void   *hv_spawn(int u, const char *name, void (*fn)(void *), void *arg);
void   *hv_cur_task(void);
void    hv_notify(void *task);            /* (rc7) xTaskNotifyGive */
uint32_t hv_notify_take(int clear, int64_t wait_us); /* (rc7) ulTaskNotifyTake; rc8: -1 forever */
void    hv_log(int u, const char *s);
void    hv_unexpected(int u, const char *sym);
uint8_t *hv_back(int u);                  /* 64*64*3 back buffer */
void    hv_flip(int u);
uint32_t hv_ip(int u);                    /* network byte order */
int     hv_sendto(int u, const void *b, size_t n, uint32_t ip, uint16_t port);
int     hv_recvfrom(int u, void *b, size_t n, uint32_t *src_ip);
const char *hv_sd_root(int u);
void    hv_file_hook(int u, const char *op);
uint32_t hv_rand(int u);
extern int hv_mask_host;                 /* 1: every peer is off-subnet */
int     hv_net_up(int u);                /* (rc7) Wi-Fi up: address, TSF, packets */
extern int64_t hv_net_down_until[HV_UNITS];
extern int hv_card_free_mb[HV_UNITS];    /* whm_storage_stats' free MB */
extern int hv_in_draw[HV_UNITS];         /* UI task: frame wait .. flip */

/* HTTP: one record per request, server and client side */
typedef struct hv_req {
    int unit;                   /* the panel serving it */
    int method;                 /* esp_http_server.h httpd_method_t */
    char uri[520];
    const uint8_t *body;
    size_t body_len, body_off;
    size_t chunk;               /* recv() delivers at most this per call */
    uint32_t client_ip;
    char range[48];
    char auth[96];              /* Authorization: (0.74.2 write token) */
    int status;                 /* response */
    char status_line[64];
    char ctype[48];
    uint8_t *resp;
    size_t resp_len, resp_cap;
    bool done;
    void *waiter;               /* the task waiting for it */
    /* rc6: the fleet's firmware (h_fw) */
    bool async;                 /* handed to a task: it completes it */
    char want[16];              /* request X-WHM-FW-Want: */
    char x_len[16];             /* answer X-WHM-FW-Len: */
    char x_retry[8];            /* answer Retry-After: */
    int64_t t_first, t_last;    /* sim time of the first / last body byte */
} hv_req_t;
/* rc6: the running slot the firmware serves at /fw (size 0: none, as
   before - esp_ota_get_running_partition() is NULL), and the sim time one
   httpd_resp_send_chunk() takes (0: none) */
typedef struct { const uint8_t *b; uint32_t size, image_len; int no_map; } hv_fw_t;
extern hv_fw_t hv_fw;
extern int64_t hv_send_us;
extern int64_t hv_recv_us, hv_recv_air_us;   /* (0.76.0-rc7) the upload's time */
void      hv_recv_chunk(int u);
hv_req_t *hv_httpd_wait(int u);           /* the httpd task blocks here */
void      hv_httpd_done(hv_req_t *r);
void      hv_nodelay(int u, int fd);         /* (rc4) TCP_NODELAY set on fd */
/* (rc4) a bundle handed to panel u's player (its whm_la_rx), with the
   lane gate's verdict there */
void      hv_la_note(int u, const char *from, uint32_t sid, int64_t idx, int64_t due,
                     uint16_t skip, const uint8_t *b, int len, int npk, int gate);
void      hv_resp_append(hv_req_t *r, const void *b, size_t n);
typedef void (*hv_dispatch_fn)(hv_req_t *r);
void      hv_register_dispatch(int u, hv_dispatch_fn fn);
/* esp_http_client: a request from panel u to host (a panel name, or a
   scripted fake server); filled synchronously */
int       hv_http_fetch(int u, const char *url, const char *range,
                        hv_req_t *out);
const char *hv_console_wait(int u);       /* the console task blocks here */
void      hv_console_done(int u, int rc);

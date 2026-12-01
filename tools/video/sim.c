/* Video harness - the simulator: one TSF timeline, a cooperative
 * scheduler for every firmware task, a simulated Wi-Fi, the HUB75 double
 * buffer, and HTTP/console plumbing. Scenarios live in scen.c.
 *
 * Network model (stated, not measured): a station uplink at 54 Mbit/s
 * with 8 TX buffers (CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM; a full queue
 * returns ENOMEM, as lwIP does); the AP relays unicast at 54 Mbit/s with
 * ~100 us per-frame overhead and broadcast at the 6 Mbit/s basic rate,
 * optionally held until the next DTIM beacon (307.2 ms, random phase) and
 * then sent back to back; independent per-receiver loss; a 6-deep UDP
 * mailbox per panel (CONFIG_LWIP_UDP_RECVMBOX_SIZE) and 40 us of rx work
 * per datagram. Panels' TSFs are identical (hardware-locked to the AP). */
#define _GNU_SOURCE
#include <ucontext.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include "sim.h"
#include "monocypher.h"         /* (rc9) the seeded identities */
#if HV_LVL
#include "whm_color.h"          /* (rc3) the dither each panel applies */
#endif

/* ------------------------------------------------------- unit tables */
#define HV_DECL(ret, name, args) \
    extern ret u0_##name args __attribute__((weak)); \
    extern ret u1_##name args __attribute__((weak)); \
    extern ret u2_##name args __attribute__((weak));
UFNS(HV_DECL)
ufn_t U[HV_UNITS];
static void ufn_setup(void)
{
#define HV_SET(ret, name, args) U[0].name = u0_##name; U[1].name = u1_##name; \
                                U[2].name = u2_##name;
    UFNS(HV_SET)
}
bool ufn_have(int u, const char *what, const void *fp)
{
    if (fp) return true;
    printf("  MISSING in this tree: %s (unit %d) - the feature does not exist\n",
           what, u);
    return false;
}

/* --------------------------------------------------------- the world */
int64_t g_now;
int g_nunits;
const char *k_names[HV_UNITS] = { "One", "Two", "Three" };
net_cfg_t g_net;
net_stats_t g_ns;
int hv_mask_host;
int hv_card_free_mb[HV_UNITS];
int hv_in_draw[HV_UNITS];
hv_fw_t hv_fw;                       /* rc6: the slot /fw serves */
int64_t hv_send_us;                  /* rc6: one chunk's time on the link */
/* (0.76.0-rc7) the sender's upload, a body piece (1460 B) at a time: its
   time at the panel (0: none - instant, as before) and on the AP's air,
   which the panels' own datagrams share */
int64_t hv_recv_us, hv_recv_air_us;
/* the client's Authorization header (0.74.2 write token): "auto" sends
   "Bearer <the serving panel's own token>" - an operator who ran 'http
   token' there; "" sends none; anything else is sent as typed */
static char g_auth[96] = "auto";
void sim_http_auth(const char *a) { snprintf(g_auth, sizeof(g_auth), "%s", a ? a : ""); }
int hv_unit_down[HV_UNITS];          /* 1: unplugged - nothing in or out */
/* (rc7) a panel whose Wi-Fi is not up yet: until this sim time nothing in
   or out, no address, no TSF - as a panel booting before the router lets
   it associate */
int64_t hv_net_down_until[HV_UNITS];
int hv_net_up(int u) { return !hv_unit_down[u] && g_now >= hv_net_down_until[u]; }
uint8_t hv_boot_prio[HV_UNITS];      /* (rc7) a panel's election prio at boot */
shown_log_t g_shown[HV_UNITS];
t15_t *g_t15;
int g_nt15;
static int g_cap15;
static char g_sdroot[512];
static int64_t g_boot;
static uint64_t g_unexp;
static uint32_t g_rng[HV_UNITS + 1];
static void (*g_hook)(int u, const char *op);
#define T0_TSF (7960187LL * 1000000LL)       /* ~92 days of router TSF */

static uint32_t xs(uint32_t *s) { uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return *s = x ? x : 1; }
static double rnd01(void) { return (xs(&g_rng[HV_UNITS]) >> 8) / 16777216.0; }

/* -------------------------------------------------------- scheduler */
typedef struct task {
    ucontext_t uc;
    void *stk;
    int unit;
    char name[24];
    void (*fn)(void *);
    void *arg;
    int64_t wake;
    int st;                        /* 0 runnable at wake, 1 blocked, 2 dead */
    uint64_t ord;
    int crit;
    uint32_t notif;                /* (rc7) its notification count */
    int nwait;                     /* (rc7) blocked in hv_notify_take */
} task_t;
#define NT_MAX 64
#define STK (1 << 20)
static task_t *T[NT_MAX];
static int NT;
static ucontext_t g_sched;
static task_t *g_cur;
static uint64_t g_ord;
static int g_main_crit;

static void die(const char *m)
{
    printf("HARNESS ABORT: %s (task %s, t=%lld)\n", m,
           g_cur ? g_cur->name : "-", (long long)g_now);
    fflush(stdout);
    _exit(3);
}

static void tramp(void)
{
    task_t *t = g_cur;
    t->fn(t->arg);
    t->st = 2;
    swapcontext(&t->uc, &g_sched);
}

void *hv_spawn(int u, const char *name, void (*fn)(void *), void *arg)
{
    if (NT >= NT_MAX) die("too many tasks");
    task_t *t = calloc(1, sizeof(*t));
    t->unit = u;
    snprintf(t->name, sizeof(t->name), "%s/%s", u >= 0 ? k_names[u] : "drv",
             name ? name : "?");
    t->fn = fn;
    t->arg = arg;
    t->stk = malloc(STK);
    getcontext(&t->uc);
    t->uc.uc_stack.ss_sp = t->stk;
    t->uc.uc_stack.ss_size = STK;
    t->uc.uc_link = NULL;
    makecontext(&t->uc, tramp, 0);
    t->wake = g_now;
    t->ord = ++g_ord;
    T[NT++] = t;
    return t;
}
void sim_spawn(const char *name, void (*fn)(void *), void *arg)
{
    hv_spawn(-1, name, fn, arg);
}
void *hv_cur_task(void) { return g_cur; }
const char *sim_cur_name(void) { return g_cur ? g_cur->name : ""; }

static void yield_now(void)
{
    if (g_cur->crit) die("a task yielded inside a critical section");
    g_cur->ord = ++g_ord;
    swapcontext(&g_cur->uc, &g_sched);
}
void hv_sleep(int u, int64_t us)
{
    (void)u;
    if (us < 0) us = 0;
    if (!g_cur) { g_now += us; return; }        /* direct mode */
    g_cur->wake = g_now + us;
    g_cur->st = 0;
    yield_now();
}
void sim_sleep(int64_t us) { hv_sleep(-1, us); }
static void block(void) { g_cur->st = 1; yield_now(); }
static void wake(task_t *t)
{
    if (t && t->st == 1) { t->st = 0; t->wake = g_now; t->ord = ++g_ord; }
}
/* (rc7) task notifications (the firmware's sender task waits on one): a
   give counts and wakes a task blocked taking; a take returns the count,
   cleared or decremented. (rc8) It waits forever (wait_us < 0), not at all
   (0), or up to wait_us - a give pulls a timed wait's wake-up in to now */
void hv_notify(void *t)
{
    task_t *k = t;
    if (!k) return;
    k->notif++;
    if (!k->nwait) return;
    if (k->st == 1) wake(k);
    else if (k->st == 0 && k->wake > g_now) { k->wake = g_now; k->ord = ++g_ord; }
}
uint32_t hv_notify_take(int clear, int64_t wait_us)
{
    task_t *c = g_cur;
    if (!c) return 0;
    if (!c->notif && wait_us < 0) {
        while (!c->notif) { c->nwait = 1; block(); c->nwait = 0; }
    } else if (!c->notif && wait_us > 0) {
        c->nwait = 1;
        c->wake = g_now + wait_us;
        c->st = 0;
        yield_now();
        c->nwait = 0;
    }
    uint32_t v = c->notif;
    if (v) c->notif = clear ? 0 : v - 1;
    return v;
}
void hv_crit(int u, int d)
{
    (void)u;
    int *c = g_cur ? &g_cur->crit : &g_main_crit;
    *c += d;
    if (*c < 0) die("critical section exited twice");
}

/* ------------------------------------------------------------ network */
typedef struct dg { int64_t at; uint64_t ord; int to; uint32_t src; int n; uint8_t b[1600]; } dg_t;
static dg_t **H;
static int Hn, Hcap;
static int dg_lt(dg_t *a, dg_t *b) { return a->at < b->at || (a->at == b->at && a->ord < b->ord); }
static void hpush(dg_t *d)
{
    if (Hn == Hcap) H = realloc(H, sizeof(*H) * (Hcap = Hcap ? Hcap * 2 : 1024));
    int i = Hn++;
    H[i] = d;
    while (i && dg_lt(H[i], H[(i - 1) / 2])) {
        dg_t *t = H[i]; H[i] = H[(i - 1) / 2]; H[(i - 1) / 2] = t; i = (i - 1) / 2;
    }
}
static dg_t *hpop(void)
{
    dg_t *r = H[0];
    H[0] = H[--Hn];
    for (int i = 0;;) {
        int l = 2 * i + 1, m = i;
        if (l < Hn && dg_lt(H[l], H[m])) m = l;
        if (l + 1 < Hn && dg_lt(H[l + 1], H[m])) m = l + 1;
        if (m == i) break;
        dg_t *t = H[i]; H[i] = H[m]; H[m] = t; i = m;
    }
    return r;
}
#define MBOX 6
#define RX_COST_US 40
static dg_t *g_mbox[HV_UNITS][MBOX];
static int g_mbn[HV_UNITS], g_mbh[HV_UNITS];
static task_t *g_rxw[HV_UNITS];
static int64_t g_txq[HV_UNITS][8];
static int64_t g_txfree[HV_UNITS], g_apu, g_apb, g_dtim_phase;

uint32_t hv_ip(int u) { return htonl(0xC0A8010Au + (uint32_t)u); }
uint32_t sim_ip(int u) { return hv_ip(u); }
static int unit_of_ip(uint32_t ip)
{
    for (int v = 0; v < g_nunits; v++) if (hv_ip(v) == ip) return v;
    return -1;
}
static void push_dg(int to, uint32_t src, const void *b, int n, int64_t at)
{
    dg_t *d = malloc(sizeof(*d));
    d->at = at; d->ord = ++g_ord; d->to = to; d->src = src;
    d->n = n > 1600 ? 1600 : n;
    memcpy(d->b, b, (size_t)d->n);
    hpush(d);
}
static int64_t air(int n, int mbps, int ovh) { return ovh + ((int64_t)(n + 40) * 8) / mbps; }
/* (rc7) the result lines each panel sends (type 19): how many, and the
   number the first one carried */
uint32_t g_fres_seq0[HV_UNITS];
int g_fres_n[HV_UNITS];
uint32_t g_fw_client_ip;
txrec_t g_txrec[4096];
int g_ntxrec, g_txrec_on;
static void taprec(int u, const uint8_t *b, size_t n)
{
    if (!g_txrec_on || g_ntxrec >= 4096 || n < 6) return;
    txrec_t *r = &g_txrec[g_ntxrec++];
    r->u = u; r->type = b[5]; r->n = (int)n; r->step = 0; r->t = g_now;
    if (b[5] == 16 && n >= 12) memcpy(&r->step, b + 8, 4);
    memcpy(r->b, b, n < sizeof(r->b) ? n : sizeof(r->b));
    snprintf(r->task, sizeof(r->task), "%s", sim_cur_name());
}
static void tap19(int u, const uint8_t *b, size_t n)
{
    if (n < 12 || b[5] != 19 || u < 0 || u >= HV_UNITS) return;
    uint32_t seq;
    memcpy(&seq, b + 8, 4);
    if (!g_fres_n[u]++) g_fres_seq0[u] = seq;
}
static void tap15(const uint8_t *b, size_t n)
{
    if (n < 52 || b[5] != 15 || b[6] != HV_T15_LVER) return;
    uint32_t seq; int64_t due; uint16_t w, h; uint32_t tot;
    memcpy(&seq, b + 24, 4); memcpy(&w, b + 32, 2); memcpy(&h, b + 34, 2);
    memcpy(&tot, b + 36, 4); memcpy(&due, b + 40, 8);
    if (g_nt15 && g_t15[g_nt15 - 1].seq == seq) return;
    for (int i = g_nt15 - 1; i >= 0 && i >= g_nt15 - 8; i--) if (g_t15[i].seq == seq) return;
    if (g_nt15 == g_cap15) g_t15 = realloc(g_t15, sizeof(*g_t15) * (g_cap15 = g_cap15 ? g_cap15 * 2 : 256));
    g_t15[g_nt15++] = (t15_t){ seq, due, w, h, tot };
}
/* (0.76.0-rc7) one piece of an upload to panel u (httpd_req_recv) */
void hv_recv_chunk(int u)
{
    int64_t t = g_now + hv_recv_us;
    if (hv_recv_air_us) {
        int64_t s = g_apu > g_now ? g_apu : g_now;
        g_apu = s + hv_recv_air_us;
        if (g_apu > t) t = g_apu;
    }
    if (t > g_now) hv_sleep(u, t - g_now);
}
int hv_sendto(int u, const void *b, size_t n, uint32_t ip, uint16_t port)
{
    g_ns.sent++;
    const uint8_t *p = b;
    if (port != 7777 || n < 6 || !hv_net_up(u)) return (int)n;
    if (ip == htonl(INADDR_LOOPBACK)) { push_dg(u, ip, b, (int)n, g_now); return (int)n; }
    int q = 0;
    for (int i = 0; i < 8; i++) if (g_txq[u][i] > g_now) q++;
    if (q >= 8) { g_ns.enomem++; errno = ENOMEM; return -1; }
    int64_t st = g_txfree[u] > g_now ? g_txfree[u] : g_now;
    g_txfree[u] = st + (g_net.air_us ? g_net.air_us : air((int)n, 54, 100));
    for (int i = 0; i < 8; i++) if (g_txq[u][i] <= g_now) { g_txq[u][i] = g_txfree[u]; break; }
    int64_t done = g_txfree[u];
    if (p[5] == 15) { g_ns.t15++; tap15(p, n); }
    if (p[5] == 19) tap19(u, p, n);
    taprec(u, p, n);
    int64_t extra_cmd = 0;
    if (ip == 0xFFFFFFFFu) {
        g_ns.bcast++;
        if (p[5] == 15) g_ns.t15_bcast++;
        int64_t rel = done;
        if (g_net.dtim) {
            int64_t k = (done - g_dtim_phase + 307200 - 1) / 307200;
            rel = g_dtim_phase + k * 307200;
        }
        int64_t bs = rel > g_apb ? rel : g_apb;
        g_apb = bs + air((int)n, 6, 50);
        for (int v = 0; v < g_nunits; v++) {
            if (rnd01() < g_net.loss_b) { g_ns.lost++; continue; }
            extra_cmd = p[5] == 3 ? g_net.cmd_delay_us[v] : 0;
            push_dg(v, hv_ip(u), b, (int)n, g_apb + 30 + extra_cmd);
        }
        return (int)n;
    }
    int v = unit_of_ip(ip);
    if (v < 0) { g_ns.to_stranger++; return (int)n; }
    g_ns.ucast++;
    int64_t us = done > g_apu ? done : g_apu;
    g_apu = us + air((int)n, 54, 100);
    if (rnd01() < g_net.loss_u) { g_ns.lost++; return (int)n; }
    if (g_net.drop_u_n > 0 && p[5] == g_net.drop_u_type) {
        g_net.drop_u_n--;
        g_ns.lost++;
        return (int)n;
    }
    extra_cmd = p[5] == 3 ? g_net.cmd_delay_us[v] : 0;
    push_dg(v, hv_ip(u), b, (int)n, g_apu + 30 + extra_cmd);
    return (int)n;
}
void sim_inject(int to, uint32_t src, const void *b, int n) { push_dg(to, src, b, n, g_now); }
static int64_t net_next(void) { return Hn ? H[0]->at : INT64_MAX; }
static void net_deliver(void)
{
    dg_t *d = hpop();
    int u = d->to;
    if (u < 0 || u >= g_nunits || !hv_net_up(u)) { free(d); return; }
    if (g_mbn[u] == MBOX) { g_ns.mbox_drop++; free(d); return; }
    g_mbox[u][(g_mbh[u] + g_mbn[u]++) % MBOX] = d;
    g_ns.delivered++;
    wake(g_rxw[u]);
}
int hv_recvfrom(int u, void *b, size_t n, uint32_t *src)
{
    while (!g_mbn[u]) {
        if (!g_cur) return -1;
        g_rxw[u] = g_cur;
        block();
        g_rxw[u] = NULL;
    }
    dg_t *d = g_mbox[u][g_mbh[u]];
    g_mbh[u] = (g_mbh[u] + 1) % MBOX;
    g_mbn[u]--;
    int c = d->n < (int)n ? d->n : (int)n;
    memcpy(b, d->b, (size_t)c);
    *src = d->src;
    free(d);
    hv_sleep(u, RX_COST_US);
    return c;
}

/* --------------------------------------------------------- the clocks */
int64_t sim_tsf(int u)
{
    (void)u;
    if (g_net.tsf_jump_at && g_now >= g_net.tsf_jump_at) return g_now - g_net.tsf_jump_by;
    return g_now;
}
int64_t hv_tsf(int u)
{
    if (g_net.tsf_drop_len && u == g_net.tsf_drop_u && g_now >= g_net.tsf_drop_at &&
        g_now < g_net.tsf_drop_at + g_net.tsf_drop_len)
        return 0;                       /* that panel's link is down */
    if (g_now < hv_net_down_until[u]) return 0;   /* (rc7) not associated yet */
    return sim_tsf(u);
}
int64_t hv_uptime(int u) { return g_now - g_boot + 1000000 + (int64_t)u * 1234; }
int64_t hv_wall_us(int u) { (void)u; return 1764000000LL * 1000000LL + (g_now - T0_TSF); }
uint32_t hv_rand(int u) { return xs(&g_rng[u < 0 ? HV_UNITS : u]); }

void sim_run(int64_t until)
{
    for (;;) {
        task_t *b = NULL;
        for (int i = 0; i < NT; i++) {
            task_t *t = T[i];
            if (t->st) continue;
            if (!b || t->wake < b->wake || (t->wake == b->wake && t->ord < b->ord)) b = t;
        }
        int64_t nd = net_next(), tb = b ? b->wake : INT64_MAX;
        int64_t nx = nd < tb ? nd : tb;
        if (nx > until) { if (until > g_now) g_now = until; return; }
        if (nd <= tb) { if (nd > g_now) g_now = nd; net_deliver(); continue; }
        if (tb > g_now) g_now = tb;
        g_cur = b;
        swapcontext(&g_sched, &b->uc);
        g_cur = NULL;
    }
}
void sim_run_for(int64_t us) { sim_run(g_now + us); }
bool sim_run_until(bool (*cond)(void), int64_t tmo)
{
    int64_t end = g_now + tmo;
    while (g_now < end) {
        if (cond()) return true;
        sim_run(g_now + 10000);
    }
    return cond();
}

/* --------------------------------------------------- display + classes */
static uint8_t g_fb[HV_UNITS][2][12288];
static int g_bk[HV_UNITS] = { 1, 1, 1 };
uint64_t fnv64(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ULL;
    return h;
}
#define CT_BITS 17
/* (rc3) each frame's crop is known twice: as it is (mode 0) and as the
   panel dithers it (mode 1, whm_color_dither64 at the strip's column) - the
   same bytes both ways: mode 2, either */
static struct { uint64_t k; int id, strip, mode; } g_ct[1 << CT_BITS];
void cls_reset(void) { memset(g_ct, 0, sizeof(g_ct)); }
static void ct_put(uint64_t k, int id, int strip, int mode)
{
    for (uint32_t i = (uint32_t)k & ((1 << CT_BITS) - 1);; i = (i + 1) & ((1 << CT_BITS) - 1)) {
        if (g_ct[i].k == k && g_ct[i].id == id && g_ct[i].strip == strip) {
            if (g_ct[i].mode != mode) g_ct[i].mode = 2;
            return;
        }
        if (!g_ct[i].k || g_ct[i].k == k) {
            g_ct[i].k = k; g_ct[i].id = id; g_ct[i].strip = strip; g_ct[i].mode = mode;
            return;
        }
    }
}
void cls_add(const uint8_t *crop, int id, int strip)
{
    ct_put(fnv64(crop, 12288) | 1, id, strip, 0);
#if HV_LVL
    static uint8_t d[12288];
    memcpy(d, crop, sizeof(d));
    whm_color_dither64(d, strip * 64);
    ct_put(fnv64(d, 12288) | 1, id, strip, 1);
#endif
}
static int g_cls_mode;                  /* the last cls_of match's mode */
int cls_of(const uint8_t *fb, int *strip)
{
    *strip = -1;
    g_cls_mode = -1;
    bool uni = true;
    for (int i = 3; i < 12288 && uni; i += 3)
        uni = fb[i] == fb[0] && fb[i + 1] == fb[1] && fb[i + 2] == fb[2];
    if (uni) {
        if (!fb[0] && !fb[1] && !fb[2]) return CL_BLACK;
        if (fb[0] == HV_SCR_R && fb[2] == HV_SCR_B) return CL_SCREEN - fb[1];
        if (fb[0] == HV_PAT_R && fb[2] == HV_PAT_B) return CL_PATTERN - fb[1];
    }
    uint64_t k = fnv64(fb, 12288) | 1;
    for (uint32_t i = (uint32_t)k & ((1 << CT_BITS) - 1); g_ct[i].k; i = (i + 1) & ((1 << CT_BITS) - 1))
        if (g_ct[i].k == k) { *strip = g_ct[i].strip; g_cls_mode = g_ct[i].mode; return g_ct[i].id; }
    return CL_GARBAGE;
}
/* (rc3) the colour each panel should draw its frames in: dithered (1, the
   default from rc3) or as sent (0) - from 'at' on; until then either */
int g_dith_want[HV_UNITS] = { HV_LVL, HV_LVL, HV_LVL };
static int g_dith_was[HV_UNITS] = { HV_LVL, HV_LVL, HV_LVL };
static int64_t g_dith_at[HV_UNITS];
int g_dith_ok[HV_UNITS], g_dith_bad[HV_UNITS];
void sim_expect_dither(int u, int on, int64_t settle_us)
{
    g_dith_was[u] = g_dith_want[u];
    g_dith_want[u] = on;
    g_dith_at[u] = g_now + settle_us;
}
uint8_t *hv_back(int u) { return g_fb[u][g_bk[u]]; }
void hv_flip(int u)
{
    g_bk[u] ^= 1;
    shown_log_t *L = &g_shown[u];
    if (L->n == L->cap) L->v = realloc(L->v, sizeof(*L->v) * (L->cap = L->cap ? L->cap * 2 : 4096));
    int strip;
    int c = cls_of(g_fb[u][g_bk[u] ^ 1], &strip);
    L->v[L->n++] = (shown_t){ sim_tsf(u), c, strip, g_cls_mode };
    if (c >= 0) {                       /* a frame: in the right colour? */
        bool ok = g_cls_mode == 2 || g_cls_mode == g_dith_want[u] ||
                  (g_now < g_dith_at[u] && g_cls_mode == g_dith_was[u]);
        if (ok) g_dith_ok[u]++;
        else g_dith_bad[u]++;
    }
}

/* -------------------------------------------------------- logs, misc */
static char *g_log[HV_UNITS];
static size_t g_logn[HV_UNITS], g_logc[HV_UNITS];
void hv_log(int u, const char *s)
{
    if (u < 0 || u >= HV_UNITS) { fputs(s, stdout); return; }
    size_t l = strlen(s);
    if (g_logn[u] + l + 1 > g_logc[u]) g_log[u] = realloc(g_log[u], g_logc[u] = (g_logn[u] + l + 1) * 2);
    memcpy(g_log[u] + g_logn[u], s, l + 1);
    g_logn[u] += l;
    if (getenv("HV_VERBOSE")) printf("[%s %lld] %s%s", k_names[u], (long long)(g_now / 1000),
                                     s, l && s[l - 1] == '\n' ? "" : "\n");
}
const char *sim_log(int u) { return g_log[u] ? g_log[u] : ""; }
void sim_log_clear(int u) { g_logn[u] = 0; if (g_log[u]) g_log[u][0] = 0; }
void hv_unexpected(int u, const char *sym)
{
    g_unexp++;
    if (g_unexp < 20) printf("  (unit %d called unstubbed %s)\n", u, sym);
}
uint64_t sim_unexpected(void) { return g_unexp; }
const char *hv_sd_root(int u)
{
    static char b[HV_UNITS][600];
    snprintf(b[u], sizeof(b[u]), "%s/u%d", g_sdroot, u);
    return b[u];
}
/* (0.76.0-rc2) a call that takes a FreeRTOS mutex on the panel may not
   run in a critical section - a task cannot block there. The TSF read is
   one (esp_wifi_get_tsf_time takes the Wi-Fi API's mutex): 0.74.1's live
   lane read it under its lock, and the first cast on the panels panicked
   One and Three within 20 s; this model had stubbed the read as a plain
   function and never saw it */
void hv_may_block(const char *what)
{
    if (g_cur ? g_cur->crit : g_main_crit) {
        static char b[200];
        snprintf(b, sizeof(b), "%s inside a critical section (it takes a mutex on "
                 "the panel)", what);
        die(b);
    }
}
void hv_file_hook(int u, const char *op)
{
    if (g_cur ? g_cur->crit : g_main_crit) die("file I/O inside a critical section");
    if (g_hook) g_hook(u, op);
}
void sim_set_hook(void (*fn)(int u, const char *op)) { g_hook = fn; }

/* ----------------------------------------------------------- HTTP */
static hv_dispatch_fn g_disp[HV_UNITS];
void hv_register_dispatch(int u, hv_dispatch_fn fn) { g_disp[u] = fn; }
static hv_req_t *g_hq[HV_UNITS][32];
static int g_hqn[HV_UNITS];
static task_t *g_hw[HV_UNITS];
hv_req_t *hv_httpd_wait(int u)
{
    while (!g_hqn[u]) { g_hw[u] = g_cur; block(); g_hw[u] = NULL; }
    hv_req_t *r = g_hq[u][0];
    memmove(&g_hq[u][0], &g_hq[u][1], sizeof(g_hq[u][0]) * (size_t)--g_hqn[u]);
    return r;
}
void hv_httpd_done(hv_req_t *r) { r->done = true; wake(r->waiter); }
/* (rc4) the sockets a panel set TCP_NODELAY on: the simulated client's
   connection is its address (httpd_req_to_sockfd's stand-in) */
la_rec_t *g_la[HV_UNITS];
int g_nla[HV_UNITS];
static int g_cla[HV_UNITS];
void sim_la_clear(void) { for (int u = 0; u < HV_UNITS; u++) g_nla[u] = 0; }
void hv_la_note(int u, const char *from, uint32_t sid, int64_t idx, int64_t due,
                uint16_t skip, const uint8_t *b, int len, int npk, int gate)
{
    int off = 0;
    for (int k = 0; k < npk && off + 2 <= len; k++) {
        int pl = b[off] | b[off + 1] << 8;
        off += 2;
        if (g_nla[u] == g_cla[u])
            g_la[u] = realloc(g_la[u], sizeof(la_rec_t) * (size_t)(g_cla[u] = g_cla[u] ? g_cla[u] * 2 : 1024));
        la_rec_t *r = &g_la[u][g_nla[u]++];
        memset(r, 0, sizeof(*r));
        strncpy(r->from, from, 16);
        r->sid = sid;
        r->idx = idx + (int64_t)k * 960;
        r->due = due + (int64_t)k * 20000;
        r->t = g_now;
        r->skip = skip;
        r->gate = gate;
        r->h = fnv64(b + off, (size_t)(pl > 0 && off + pl <= len ? pl : 0));
        off += pl;
    }
}
int64_t g_delack_us = 40000;
uint32_t g_delack_n;
static uint32_t g_nd[HV_UNITS][16];
static int g_ndn[HV_UNITS];
void hv_nodelay(int u, int fd)
{
    for (int i = 0; i < g_ndn[u]; i++) if (g_nd[u][i] == (uint32_t)fd) return;
    if (g_ndn[u] < 16) g_nd[u][g_ndn[u]++] = (uint32_t)fd;
}
static bool nodelay_on(int u, uint32_t ip)
{
    for (int i = 0; i < g_ndn[u]; i++) if (g_nd[u][i] == ip) return true;
    return false;
}
/* the client waits out the stall (a task sleeps; the driver runs the sim) */
static void reply_stall(int u, uint32_t ip)
{
    if (!g_delack_us || nodelay_on(u, ip)) return;
    g_delack_n++;
    if (g_cur) { hv_sleep(u, g_delack_us); return; }
    sim_run(g_now + g_delack_us);
}
void hv_resp_append(hv_req_t *r, const void *b, size_t n)
{
    if (n && !r->resp_len) r->t_first = g_now;
    if (n) r->t_last = g_now;
    if (r->resp_len + n + 1 > r->resp_cap) r->resp = realloc(r->resp, r->resp_cap = (r->resp_len + n + 1) * 2);
    memcpy(r->resp + r->resp_len, b, n);
    r->resp_len += n;
    r->resp[r->resp_len] = 0;
}
int sim_http(int u, int method, const char *uri, const uint8_t *body, size_t len,
             uint32_t client_ip, char *resp, size_t rn)
{
    hv_req_t *r = calloc(1, sizeof(*r));
    r->unit = u; r->method = method;
    strlcpy(r->uri, uri, sizeof(r->uri));
    r->body = body; r->body_len = len;
    r->chunk = 1460;
    r->client_ip = client_ip;
    if (!strcmp(g_auth, "auto")) {
        char t[40];
        if (U[u].whm_sync_http_token && U[u].whm_sync_http_token(t, sizeof(t)))
            snprintf(r->auth, sizeof(r->auth), "Bearer %s", t);
    } else {
        snprintf(r->auth, sizeof(r->auth), "%s", g_auth);
    }
    r->waiter = g_cur;
    if (g_hqn[u] == 32) die("http queue full");
    g_hq[u][g_hqn[u]++] = r;
    wake(g_hw[u]);
    if (g_cur) { while (!r->done) block(); }
    else {
        int64_t end = g_now + 30000000;
        while (!r->done && g_now < end) sim_run(g_now + 1000);
    }
    if (r->done) reply_stall(u, client_ip);
    int st = r->done ? r->status : -2;
    if (resp && rn) {
        snprintf(resp, rn, "%s", r->resp ? (char *)r->resp : "");
        size_t l = strlen(resp);
        while (l && (resp[l - 1] == '\n' || resp[l - 1] == '\r')) resp[--l] = 0;
    }
    free(r->resp);
    free(r);
    return st;
}
/* rc6: a GET with the firmware source's request header and a binary
   answer - the body (malloc'd, *body), the answer headers h_fw sets, and
   when the body's first and last bytes arrived (sim time) */
int sim_http_fw(int u, const char *uri, const char *want, sim_fw_rx_t *o)
{
    memset(o, 0, sizeof(*o));
    hv_req_t *r = calloc(1, sizeof(*r));
    r->unit = u; r->method = 1;
    strlcpy(r->uri, uri, sizeof(r->uri));
    if (want) strlcpy(r->want, want, sizeof(r->want));
    r->client_ip = g_fw_client_ip;      /* (rc7) the source logs who it fed */
    if (!strcmp(g_auth, "auto")) {      /* (rc9) /fw takes the token too */
        char t[40];
        if (U[u].whm_sync_http_token && U[u].whm_sync_http_token(t, sizeof(t)))
            snprintf(r->auth, sizeof(r->auth), "Bearer %s", t);
    } else {
        snprintf(r->auth, sizeof(r->auth), "%s", g_auth);
    }
    r->waiter = g_cur;
    o->t_ask = g_now;
    if (g_hqn[u] == 32) die("http queue full");
    g_hq[u][g_hqn[u]++] = r;
    wake(g_hw[u]);
    if (g_cur) { while (!r->done) block(); }
    else {
        int64_t end = g_now + 120000000;
        while (!r->done && g_now < end) sim_run(g_now + 1000);
    }
    if (r->done) reply_stall(u, r->client_ip);
    o->status = r->done ? r->status : -2;
    o->body = r->resp;
    o->n = r->resp_len;
    o->t_first = r->t_first;
    o->t_last = r->t_last;
    o->t_done = g_now;
    strlcpy(o->x_len, r->x_len, sizeof(o->x_len));
    strlcpy(o->x_retry, r->x_retry, sizeof(o->x_retry));
    free(r);
    return o->status;
}
static struct { char host[32], path[128]; uint8_t *b; size_t n; } g_fake[16];
static int g_nfake;
void sim_fake_server(const char *host, const char *path, const uint8_t *b, size_t n)
{
    strlcpy(g_fake[g_nfake].host, host, 32);
    strlcpy(g_fake[g_nfake].path, path, 128);
    g_fake[g_nfake].b = malloc(n + 1);
    memcpy(g_fake[g_nfake].b, b, n);
    g_fake[g_nfake++].n = n;
}
int hv_http_fetch(int u, const char *url, const char *range, hv_req_t *out)
{
    memset(out, 0, sizeof(*out));
    out->client_ip = hv_ip(u);          /* (rc7) who asks: the server logs it */
    const char *h = strstr(url, "://");
    h = h ? h + 3 : url;
    const char *sl = strchr(h, '/');
    char host[64];
    size_t hl = sl ? (size_t)(sl - h) : strlen(h);
    if (hl >= sizeof(host)) return -1;
    memcpy(host, h, hl); host[hl] = 0;
    char *dot = strstr(host, ".local"); if (dot) *dot = 0;
    const char *path = sl ? sl : "/";
    for (int v = 0; v < g_nunits; v++) {
        if (strcasecmp(host, k_names[v]) || !g_disp[v]) continue;
        out->unit = v; out->method = 1;
        strlcpy(out->uri, path, sizeof(out->uri));
        if (range) strlcpy(out->range, range, sizeof(out->range));
        out->waiter = g_cur;
        g_disp[v](out);
        if (out->async) {              /* rc6: a task of the server's answers */
            if (g_cur) { while (!out->done) block(); }
            else {
                int64_t end = g_now + 120000000;
                while (!out->done && g_now < end) sim_run(g_now + 1000);
            }
        }
        return out->status;
    }
    for (int i = 0; i < g_nfake; i++) {
        if (strcasecmp(g_fake[i].host, host) || strcmp(g_fake[i].path, path)) continue;
        size_t off = 0;
        if (range && sscanf(range, "bytes=%zu-", &off) == 1 && off < g_fake[i].n) out->status = 206;
        else { off = 0; out->status = 200; }
        hv_resp_append(out, g_fake[i].b + off, g_fake[i].n - off);
        return out->status;
    }
    out->status = 404;
    return 404;
}

/* -------------------------------------------------------- console */
static const char *g_cq[HV_UNITS];
static int g_crc[HV_UNITS];
static bool g_cdone[HV_UNITS];
static task_t *g_cw[HV_UNITS], *g_cwait[HV_UNITS];
const char *hv_console_wait(int u)
{
    while (!g_cq[u]) { g_cw[u] = g_cur; block(); g_cw[u] = NULL; }
    return g_cq[u];
}
void hv_console_done(int u, int rc)
{
    g_crc[u] = rc; g_cq[u] = NULL; g_cdone[u] = true;
    wake(g_cwait[u]);
}
int sim_console(int u, const char *line)
{
    static char buf[HV_UNITS][256];
    strlcpy(buf[u], line, sizeof(buf[u]));
    g_cdone[u] = false;
    g_cq[u] = buf[u];
    g_cwait[u] = g_cur;
    wake(g_cw[u]);
    if (g_cur) { while (!g_cdone[u]) block(); }
    else { int64_t end = g_now + 30000000; while (!g_cdone[u] && g_now < end) sim_run(g_now + 1000); }
    g_cwait[u] = NULL;
    return g_cdone[u] ? g_crc[u] : -99;
}

/* -------------------------------------------------------- boot */
static void mkd(const char *p) { mkdir(p, 0777); }
void sim_reset(int n, const char *sdroot)
{
    ufn_setup();
    sim_http_auth("auto");
    for (int u = 0; u < HV_UNITS; u++) hv_card_free_mb[u] = 900;
    g_nunits = n;
    g_now = T0_TSF;
    g_boot = g_now;
    for (int i = 0; i <= HV_UNITS; i++) g_rng[i] = 0x9E3779B9u * (uint32_t)(i + 1) ^ g_net.seed;
    g_dtim_phase = T0_TSF + (int64_t)(xs(&g_rng[HV_UNITS]) % 307200);
    snprintf(g_sdroot, sizeof(g_sdroot), "%s", sdroot);
    mkd(g_sdroot);
    for (int u = 0; u < n; u++) {
        char p[700];
        mkd(hv_sd_root(u));
        snprintf(p, sizeof(p), "%s/media", hv_sd_root(u));
        mkd(p);
    }
}
/* (rc9) THE FLEET THE HARNESS BOOTS: an upgraded one. Each panel's
   identity is fixed (seeded from its index) and each has the others pinned
   in rc8's own form - what an rc8 fleet's NVS holds after its TOFU - so rc9
   keeps them as approved (its first boot's rule) and an older tree finds
   them pinned, as before. g_hv_seed_pins = 0: the identities alone, a
   fleet whose panels trust nobody until a person approves. */
int g_hv_seed_pins = 1;
uint8_t g_hv_sk[HV_UNITS][64], g_hv_pk[HV_UNITS][32], g_hv_xsk[HV_UNITS][32],
        g_hv_xpk[HV_UNITS][32];
static void hexs(const uint8_t *b, int n, char *o)
{
    for (int i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]);
    o[2 * n] = 0;
}
static void seed_ids(void)
{
    char h[160];
    for (int u = 0; u < g_nunits; u++) {
        uint8_t seed[32];
        for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(u * 37 + i * 11 + 5);
        crypto_eddsa_key_pair(g_hv_sk[u], g_hv_pk[u], seed);
        for (int i = 0; i < 32; i++) g_hv_xsk[u][i] = (uint8_t)(u * 53 + i * 7 + 9);
        crypto_x25519_public_key(g_hv_xpk[u], g_hv_xsk[u]);
        hexs(g_hv_sk[u], 64, h); U[u].whm_settings_set_str("cid.sk", h);
        hexs(g_hv_pk[u], 32, h); U[u].whm_settings_set_str("cid.pk", h);
        hexs(g_hv_xsk[u], 32, h); U[u].whm_settings_set_str("cid.xsk", h);
        hexs(g_hv_xpk[u], 32, h); U[u].whm_settings_set_str("cid.xpk", h);
    }
    if (!g_hv_seed_pins) return;
    for (int u = 0; u < g_nunits; u++) {
        char reg[160] = "", k[40];
        for (int v = 0; v < g_nunits; v++) {
            if (v == u) continue;
            snprintf(reg + strlen(reg), sizeof(reg) - strlen(reg), "%s%s",
                     reg[0] ? "," : "", k_names[v]);
            snprintf(k, sizeof(k), "pin.%s", k_names[v]);
            hexs(g_hv_pk[v], 32, h); U[u].whm_settings_set_str(k, h);
            snprintf(k, sizeof(k), "pinx.%s", k_names[v]);
            hexs(g_hv_xpk[v], 32, h); U[u].whm_settings_set_str(k, h);
        }
        U[u].whm_settings_set_str("pin.idx", reg);
    }
}
void sim_boot_units(void)
{
    seed_ids();
    for (int u = 0; u < g_nunits; u++) {
        U[u].hv_unit_init();
        U[u].whm_settings_set_str("node", k_names[u]);
        U[u].whm_settings_set_u8("sync_mode", 2);         /* elections */
        U[u].whm_settings_set_u8("wand_idx", (uint8_t)u);
        U[u].whm_settings_set_u8("wand_n", (uint8_t)g_nunits);
        if (hv_boot_prio[u]) U[u].whm_settings_set_u8("sync_prio", hv_boot_prio[u]);
        U[u].whm_id_init();
        U[u].whm_ui_screen_set("home");
        U[u].whm_http_start();
        U[u].whm_sync_init();
        hv_spawn(u, "ui", U[u].hv_ui_loop, NULL);
        hv_spawn(u, "httpd", U[u].hv_httpd_loop, NULL);
        hv_spawn(u, "console", U[u].hv_console_loop, NULL);
        sim_run_for(137000 + 61000 * (int64_t)u);   /* panels never boot together */
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    return scen_main(argc, argv);
}

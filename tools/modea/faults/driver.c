/* driver.c - the Mode A FAULT SUITE driver (0.73.3 release gate).
 * Written by the 2026-11-27 adversarial review (its 'h2'): two REAL
 * engines extracted verbatim from main/mp3_player.c, a PCM-decoded ground
 * truth independent of the engines' counters, and fault injection
 * (beacon loss, jitter, TSF jumps, AP reboot, stalls, slow decode,
 * crystal extremes, track changes, late joins, resume). 0.73.3 adds:
 * a scenario ends - as the player task would end the show - when an
 * engine raises s_e.fault (clock jump, runaway phase), reported as
 * SHOW ENDED instead of PASS/FAIL. run_fault_suite.sh applies the
 * expectations. */
/* driver.c - adversarial Mode A harness (review of 6ced3a9).
 *  - TWO instances of the real engine (unit.c compiled twice): the conductor
 *    is the shipped ENG_MASTER path, beacons go through the shipped
 *    whm_mp3_a_on_beacon() filter.
 *  - DAC model identical in geometry to tools/modea/engine_harness.c
 *    (6 x 240, write blocks until whole descriptors free, write after an
 *    underrun lands in the next descriptor), per-unit crystal.
 *  - TRUTH decoded from the PCM actually written to each DAC: the source
 *    index is encoded in the samples (L = 512*(i%64), R = (i/64)%32768), so
 *    the truth never reads an engine counter. The shipped harness's
 *    bookkeeping truth (fed - s_stage_n) is computed alongside for comparison.
 *  - fault injection: beacon loss/jitter/dup/reorder, TSF jump/reset/loss,
 *    crystals, follower stall, decode cost, frame sizes, write-return
 *    scheduling jitter, conductor late start, conductor track change.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

/* ---- the two engines ---- */
#define DECL(P) \
    void P##_init(bool master, int64_t epoch, int64_t start_us, int hz); \
    int P##_write(const int16_t *pcm, int frames); \
    void P##_beacon(int64_t epoch, int64_t tsf, int32_t ph); \
    int32_t P##_err_us(void); float P##_ppm(void); float P##_integ(void); \
    uint32_t P##_steps(void); int P##_stage_n(void); bool P##_locked(void); \
    int64_t P##_drop(void); int64_t P##_hold(void); float P##_ema(void); \
    int64_t P##_servo_at(void); const char *P##_fault(void);
DECL(F)
DECL(M)

typedef struct {
    const char *name;
    double rf_ppm, rm_ppm;
    int64_t join_late_us, start_us;
    int minutes;
    int64_t bcn_lat_us, bcn_jit_us;
    double bcn_dup, bcn_reorder;
    int64_t loss_at, loss_len;
    int tsf_mode;                 /* 0 none, 1 jump J, 2 AP reboot, 3 TSF=0 window */
    int64_t tsf_at, tsf_J, tsf_gap;
    int64_t stall_at, stall_len;
    double dec_f_us, dec_m_us, skip_us;
    int frame_mode;               /* 0 = 1152, 1 = 576, 2 = random 1..576 */
    int64_t wake_jit_us;
    int64_t track_change_at;      /* relative to epoch, 0 = none */
    int64_t cond_late_us;
} scen_t;

static const scen_t *SC;
static int g_hz = 44100;
static int g_desc = 240, g_ndesc = 6;
int drv_desc(void) { return g_desc; }

typedef struct { double r; int64_t t0, O0, W; bool started; } dac_t;
static dac_t D[2];
static int64_t Tt[2];
#define RING (1 << 18)
static int16_t *ringbuf[2];
typedef struct { int64_t *w, *s; int n, cap; } curve_t;
static curve_t C[2];
static bool g_verbose;
static int g_catchups[2], g_steplog[2], g_locks[2], g_reann;
static long g_bcn_sent, g_bcn_lost, g_bcn_dlv;

static int64_t dac_consumed(const dac_t *d, int64_t t)
{ return (int64_t)floor((double)(t - d->t0) * d->r * g_hz / 1e6); }
static double dac_consumed_f(const dac_t *d, int64_t t)
{ return (double)(t - d->t0) * d->r * g_hz / 1e6; }
static int64_t dac_time_of(const dac_t *d, int64_t c)
{ return d->t0 + (int64_t)ceil((double)c * 1e6 / (d->r * g_hz)); }
static void dac_write(dac_t *d, int64_t *t, int64_t n)
{
    int64_t depth = (int64_t)g_ndesc * g_desc;
    int64_t c = dac_consumed(d, *t);
    if (!d->started || c >= d->O0 + d->W) {
        d->O0 = (c / g_desc + 1) * g_desc - d->W;
        d->started = true;
    }
    int64_t need = d->O0 + d->W + n - depth;
    if (need > 0) {
        int64_t k = (need + g_desc - 1) / g_desc;
        int64_t tk = dac_time_of(d, k * g_desc);
        if (tk > *t) *t = tk;
    }
    d->W += n;
}
static void curve_add(curve_t *c, int64_t w, int64_t s)
{
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 4096;
        c->w = realloc(c->w, sizeof(int64_t) * c->cap);
        c->s = realloc(c->s, sizeof(int64_t) * c->cap);
    }
    c->w[c->n] = w; c->s[c->n] = s; c->n++;
}
static double bk_src(int u, int64_t t)      /* the shipped harness's truth */
{
    const dac_t *d = &D[u]; const curve_t *c = &C[u];
    double o = (double)(dac_consumed(d, t) - d->O0);
    if (c->n == 0) return 0;
    int lo = 0, hi = c->n - 1;
    if (o >= c->w[hi]) return (double)c->s[hi];
    while (lo < hi) { int mid = (lo + hi) / 2; if (c->w[mid] > o) hi = mid; else lo = mid + 1; }
    double w0 = lo ? (double)c->w[lo - 1] : 0, s0 = lo ? (double)c->s[lo - 1] : 0;
    double w1 = (double)c->w[lo], s1 = (double)c->s[lo];
    if (o < w0) return s0;
    return w1 > w0 ? s0 + (o - w0) * (s1 - s0) / (w1 - w0) : s1;
}
#define SRC0 (64 * 1000)
#define RPER (64.0 * 32768.0)
static void fill(int16_t *b, int64_t i0, int n)
{
    for (int k = 0; k < n; k++) {
        int64_t i = i0 + k;
        b[2 * k] = (int16_t)(512 * (i & 63));
        b[2 * k + 1] = (int16_t)((i >> 6) & 32767);
    }
}
/* PCM truth: the source position the DAC of unit u is emitting at t */
static bool pcm_src(int u, int64_t t, double hint, double *pos)
{
    const dac_t *d = &D[u];
    double of = dac_consumed_f(d, t) - (double)d->O0;
    int64_t o = (int64_t)floor(of);
    if (o < 0 || o + 4 >= d->W || d->W - o > RING - 64) return false;
    double x[5]; bool ok[5];
    for (int j = 0; j < 5; j++) {
        int64_t idx = (o + j) & (RING - 1);
        int16_t L = ringbuf[u][2 * idx], R = ringbuf[u][2 * idx + 1];
        ok[j] = !(L == 0 && R == 0);
        x[j] = 64.0 * (double)(uint16_t)R + (double)L / 512.0;
    }
    for (int j = 0; j < 4; j++) {
        if (!ok[j] || !ok[j + 1]) continue;
        double dd = x[j + 1] - x[j];
        if (fabs(dd - 1.0) > 0.01) continue;
        double p = x[j] - (double)j * dd + (of - (double)o) * dd;
        double k = floor((hint - p) / RPER + 0.5);
        *pos = p + k * RPER;
        return true;
    }
    return false;
}

/* ---- clocks ---- */
static int64_t tsf_of(int64_t t)
{
    switch (SC->tsf_mode) {
    case 1: return t >= SC->tsf_at ? t + SC->tsf_J : t;
    case 2: if (t < SC->tsf_at) return t;
            if (t < SC->tsf_at + SC->tsf_gap) return 0;
            return t - SC->tsf_at - SC->tsf_gap + 1000000;
    case 3: if (t >= SC->tsf_at && t < SC->tsf_at + SC->tsf_gap) return 0;
            return t;
    default: return t;
    }
}
int64_t drv_tsf(int u) { return tsf_of(Tt[u]); }
int64_t drv_now(int u) { return Tt[u]; }
static double frand(void) { return rand() / (double)RAND_MAX; }

/* ---- beacons ---- */
#define BQ 4096
static struct { int64_t at, e, t; int32_t p; } bq[BQ];
static int bq_n;
static void bq_push(int64_t at, int64_t e, int64_t t, int32_t p)
{ if (bq_n < BQ) { bq[bq_n].at = at; bq[bq_n].e = e; bq[bq_n].t = t; bq[bq_n].p = p; bq_n++; } }
void drv_mab(int u, int64_t e, int64_t t, int32_t p)
{
    (void)u;
    int64_t now = Tt[1];
    g_bcn_sent++;
    if (SC->loss_len && now >= SC->loss_at && now < SC->loss_at + SC->loss_len) { g_bcn_lost++; return; }
    int64_t lat = SC->bcn_lat_us + (SC->bcn_jit_us ? rand() % SC->bcn_jit_us : 0);
    if (SC->bcn_reorder > 0 && frand() < SC->bcn_reorder) lat += 700000;
    bq_push(now + lat, e, t, p);
    if (SC->bcn_dup > 0 && frand() < SC->bcn_dup) bq_push(now + lat + 30000, e, t, p);
}
void drv_reann(int u) { (void)u; g_reann++; }
void drv_log(int u, const char *s)
{
    if (strstr(s, "catching up")) g_catchups[u]++;
    if (strstr(s, "[modeA] step:")) g_steplog[u]++;
    if (strstr(s, "locked to")) g_locks[u]++;
    if (g_verbose) printf("  %c@%.3fs %s", u ? 'M' : 'F', Tt[u] / 1e6, s);
}

/* ---- the conductor runs (real engine) up to the follower's time ---- */
static int64_t fed[2], srcbase[2], g_epoch, g_epoch2, g_tc_true;
static bool m_changed, f_changed;
static int fr_size(int u)
{
    if (u == 1 || SC->frame_mode == 0) return 1152;
    if (SC->frame_mode == 1) return 576;
    return 1 + rand() % 576;
}
static void reopen(int u, int64_t t)
{
    D[u].t0 = t - (rand() % 5000);
    D[u].O0 = D[u].W = 0; D[u].started = false;
    C[u].n = 0;
    fed[u] = 0;
}
static bool in_adv;
static void deliver(int64_t upto)
{
    int k = 0;
    for (int i = 0; i < bq_n; i++) {
        if (bq[i].at <= upto) { F_beacon(bq[i].e, bq[i].t, bq[i].p); g_bcn_dlv++; }
        else bq[k++] = bq[i];
    }
    bq_n = k;
}
static void advance_conductor(int64_t upto)
{
    if (in_adv) return;
    in_adv = true;
    static int16_t buf[1152 * 2];
    while (Tt[1] < upto) {
        if (M_fault()) break;           /* the conductor's show ended */
        if (SC->track_change_at && !m_changed && Tt[1] >= g_tc_true) {
            g_epoch2 = tsf_of(Tt[1]) + 750000;
            reopen(1, Tt[1]);
            srcbase[1] = SRC0 + 5000000;
            M_init(true, g_epoch2, 0, g_hz);
            m_changed = true;
        }
        int n = fr_size(1);
        Tt[1] += (int64_t)SC->dec_m_us;
        fill(buf, srcbase[1] + fed[1], n);
        int sk = M_write(buf, n);
        fed[1] += n;
        if (sk) Tt[1] += (int64_t)SC->skip_us;
        curve_add(&C[1], D[1].W, srcbase[1] + fed[1] - M_stage_n());
    }
    deliver(upto);
    in_adv = false;
}
void drv_spk_write(int u, const int16_t *d, int frames)
{
    for (int k = 0; k < frames; k++) {
        int64_t idx = (D[u].W + k) & (RING - 1);
        ringbuf[u][2 * idx] = d[2 * k];
        ringbuf[u][2 * idx + 1] = d[2 * k + 1];
    }
    dac_write(&D[u], &Tt[u], frames);
    if (SC->wake_jit_us) Tt[u] += rand() % SC->wake_jit_us;
    if (u == 0) advance_conductor(Tt[0]);
}
void drv_delay_us(int u, int64_t us)
{
    Tt[u] += us;
    if (u == 0) advance_conductor(Tt[0]);
}

/* ---- one scenario ---- */
static int run(const scen_t *sc, unsigned seed)
{
    SC = sc;
    srand(seed);
    memset(D, 0, sizeof(D));
    C[0].n = C[1].n = 0;
    bq_n = 0;
    g_catchups[0] = g_catchups[1] = g_steplog[0] = g_steplog[1] = 0;
    g_locks[0] = g_locks[1] = g_reann = 0;
    g_bcn_sent = g_bcn_lost = g_bcn_dlv = 0;
    m_changed = f_changed = false;
    int64_t t_open = 10000000;
    g_epoch = t_open + 750000;            /* TSF == true time before any fault */
    g_tc_true = g_epoch + sc->track_change_at;
    D[0].r = 1 + sc->rf_ppm * 1e-6;
    D[1].r = 1 + sc->rm_ppm * 1e-6;
    Tt[0] = t_open + sc->join_late_us;
    Tt[1] = t_open + sc->cond_late_us;
    reopen(0, Tt[0]); reopen(1, Tt[1]);
    srcbase[0] = srcbase[1] = SRC0;
    M_init(true, g_epoch, sc->start_us, g_hz);
    F_init(false, g_epoch, sc->start_us, g_hz);

    static int16_t buf[1152 * 2];
    int64_t end = g_epoch + (int64_t)sc->minutes * 60000000LL;
    int64_t next = g_epoch + 1000000;
    double off_max = 0, lie_max = 0, sumsq = 0, start_max = 0, bkdiff_max = 0;
    double lie_end = 0, off_end = 0, ppm_max = 0;
    int nsq = 0, nvalid = 0, ntried = 0;
    int64_t last_bad = 0;
    bool stalled = false;
    while (Tt[0] < end) {
        if (F_fault() || M_fault()) {
            printf("%-44s s%u | SHOW ENDED by %s fault at TSF-true +%.3f s: %s | steps %u | "
                   "hold/drop pending %lld/%lld\n", sc->name, seed, F_fault() ? "follower" : "conductor",
                   (Tt[0] - g_epoch) / 1e6, F_fault() ? F_fault() : M_fault(), (unsigned)F_steps(),
                   (long long)F_hold(), (long long)F_drop());
            return 2;                    /* reported apart from PASS/FAIL */
        }
        if (sc->stall_len && !stalled && Tt[0] >= g_epoch + sc->stall_at) {
            stalled = true;
            Tt[0] += sc->stall_len;
            advance_conductor(Tt[0]);
        }
        if (sc->track_change_at && m_changed && !f_changed && Tt[0] >= g_tc_true + 5000) {
            reopen(0, Tt[0]);
            srcbase[0] = SRC0 + 5000000;
            F_init(false, g_epoch2, 0, g_hz);
            f_changed = true;
        }
        int n = fr_size(0);
        Tt[0] += (int64_t)sc->dec_f_us;
        advance_conductor(Tt[0]);
        fill(buf, srcbase[0] + fed[0], n);
        int sk = F_write(buf, n);
        if (F_fault() || M_fault()) continue;   /* reported at loop top */
        fed[0] += n;
        if (sk) { Tt[0] += (int64_t)sc->skip_us; advance_conductor(Tt[0]); }
        curve_add(&C[0], D[0].W, srcbase[0] + fed[0] - F_stage_n());
        if (Tt[0] < next) continue;
        next += 100000;                                     /* sample at 10 Hz */
        int64_t t = Tt[0];
        bool track2 = sc->track_change_at && f_changed;
        if (sc->track_change_at && m_changed != f_changed) continue;
        if (sc->track_change_at && f_changed && t < g_tc_true + 2000000) continue;
        int64_t ep_true = track2 ? g_tc_true + 750000 : g_epoch;
        double hf = bk_src(0, t), hm = bk_src(1, t);
        double pf, pm;
        ntried++;
        if (!pcm_src(0, t, hf, &pf) || !pcm_src(1, t, hm, &pm)) continue;
        nvalid++;
        double off = (pf - pm) * 1e6 / g_hz;
        double bko = (hf - hm) * 1e6 / g_hz;
        if (fabs(off - bko) > bkdiff_max && t > ep_true + 2000000) bkdiff_max = fabs(off - bko);
        double settle0 = ep_true + 60000000.0 + (track2 ? 0 : sc->join_late_us);
        if (t > ep_true + 1000000 && t < settle0 && fabs(off) > start_max) start_max = fabs(off);
        if (t <= settle0) continue;
        double lie = fabs((double)F_err_us() - off);
        if (fabs(off) > off_max) off_max = fabs(off);
        if (F_locked() && lie > lie_max) lie_max = lie;
        if (fabs(F_ppm()) > ppm_max) ppm_max = fabs(F_ppm());
        if (fabs(off) > 1000.0) last_bad = t;
        sumsq += off * off; nsq++;
        if (t > end - 30000000) { if (fabs(off) > fabs(off_end)) off_end = off; if (lie > lie_end) lie_end = lie; }
    }
    double rms = nsq ? sqrt(sumsq / nsq) : 0;
    bool pass = nsq > 0 && off_max < 1000.0 && lie_max < 1000.0;
    printf("%-44s s%u | start<60s max %8.0fus | settled: off max %8.0fus rms %7.0fus lie max %8.0fus "
           "| last30s off %+7.0f lie %6.0f | integ %+6.1f steps %u catch %d | bk-vs-pcm %5.0fus | bcn %ld/%ld lost %ld "
           "| valid %d/%d | %s\n",
           sc->name, seed, start_max, off_max, rms, lie_max, off_end, lie_end, (double)F_integ(),
           (unsigned)F_steps(), g_catchups[0], bkdiff_max, g_bcn_dlv, g_bcn_sent, g_bcn_lost,
           nvalid, ntried, pass ? "PASS" : "FAIL");
    (void)last_bad; (void)ppm_max;
    return pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    ringbuf[0] = calloc((size_t)RING * 2, sizeof(int16_t));
    ringbuf[1] = calloc((size_t)RING * 2, sizeof(int16_t));
    const char *only = NULL;
    int seeds = 3;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_verbose = true;
        else if (!strcmp(argv[i], "-1")) seeds = 1;
        else only = argv[i];
    }
#define MIN_ 60000000LL
#define S_ 1000000LL
    const scen_t S[] = {
     /* name, rf, rm, late, start, min, lat, jit, dup, reord, loss_at, loss_len, tsfm, tsf_at, J, gap,
        stall_at, stall_len, dec_f, dec_m, skip, frame, wake_jit, track_change, cond_late */
     { "A0 baseline f+50 (shipped scenario)",     50,   0, 0, 0, 20, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "A1 baseline both off +30/-30",            30, -30, 0, 0, 20, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "B1 beacon loss 10 s @5min, cond +50",      0,  50, 0, 0, 10, 2000, 0, 0, 0, 10750000+5*MIN_, 10*S_, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "B2 beacon loss 120 s @5min, cond +50",     0,  50, 0, 0, 10, 2000, 0, 0, 0, 10750000+5*MIN_, 120*S_, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "B3 bcn jitter 0-80ms dup10% reorder10%",  50,   0, 0, 0, 20, 2000, 80000, 0.1, 0.1, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "T1 TSF jump +5 s @5min",                  20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 1, 10750000+5*MIN_, 5*S_, 0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "T2 TSF jump -5 s @5min",                  20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 1, 10750000+5*MIN_, -5*S_, 0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "T3 AP reboot: TSF 0 for 3 s, restarts",   20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 2, 10750000+5*MIN_, 0, 3*S_, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "T4 TSF=0 for 3 s (reassoc, same AP)",     20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 3, 10750000+5*MIN_, 0, 3*S_, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "C1 crystals +200/-200 ppm",              200,-200, 0, 0, 20, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "C2 crystals +250/-250 ppm",              250,-250, 0, 0, 20, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "S1 follower stall 300 ms @5min",          20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 5*MIN_, 300000, 0,0, 60, 0, 0, 0, 0 },
     { "S2 follower stall 2 s @5min",             20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 5*MIN_, 2*S_, 0,0, 60, 0, 0, 0, 0 },
     { "D1 follower decode 24 ms/frame",          20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 24000,0, 60, 0, 0, 0, 0 },
     { "D2 follower decode 27 ms/frame (>RT)",    20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 27000,0, 60, 0, 0, 0, 0 },
     { "F1 follower frames 576",                  50,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 1, 0, 0, 0 },
     { "F2 follower frames random 1..576",        50,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 2, 0, 0, 0 },
     { "J1 write-return wake jitter 0-1.5ms",     50,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 1500, 0, 0 },
     { "K1 conductor track change @3min (f+50)",  50,   0, 0, 0, 6, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 3*MIN_, 0 },
     { "L1 conductor opens 1.0 s late (chases)",  20,   0, 0, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 1000000 },
     { "R1 resume 1:30, both pre-roll (real M)",  25,   0, 0, 90000000, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
     { "R2 resume 1:30, skip 250us/frame",        25,   0, 0, 90000000, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 250, 0, 0, 0, 0 },
     { "L2 late join 45 s, -20ppm",              -20,   0, 45000000, 0, 10, 2000, 0, 0, 0, 0, 0, 0,0,0,0, 0,0, 0,0, 60, 0, 0, 0, 0 },
    };
    int fails = 0;
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        if (only && strncmp(S[i].name, only, strlen(only))) continue;
        for (int s = 1; s <= seeds; s++) fails += run(&S[i], (unsigned)s * 7919u + i);
    }
    printf("h2: %d FAIL(s)\n", fails);
    return 0;
}

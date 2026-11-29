/* THE PIN STORE (0.74.2-rc9): main/crypto_id.c - the approved pins in NVS,
 * the pending identities in RAM - on the host, around a fake NVS that cuts
 * every key to 15 characters as the panel's broker does (settings.c), a
 * clock the test sets, and FreeRTOS's spinlock and mutex as pthread mutexes.
 * Every case runs in a child of its own, from pristine statics, its stdout
 * captured so a case can read what the store printed.
 *
 *   races:   (ASan + UBSan) the store's rules, case by case
 *   threads: (ThreadSanitizer) IDENTs, approvals and forgets, and lookups,
 *            from three threads at once - every access to the RAM tables
 *            must be under the store's lock
 *
 * tools/pinstore/run.sh builds and runs both. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <ctype.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/wait.h>
#include "crypto_id.h"
#include "settings.h"
#include "monocypher.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/semphr.h"

/* ------------------------------------------------------------- fakes */
static int64_t t_now = 1000000;
static pthread_mutex_t t_clk = PTHREAD_MUTEX_INITIALIZER;
int64_t esp_timer_get_time(void)
{
    pthread_mutex_lock(&t_clk);
    int64_t v = t_now;
    pthread_mutex_unlock(&t_clk);
    return v;
}
static void clock_add(int64_t us)
{
    pthread_mutex_lock(&t_clk);
    t_now += us;
    pthread_mutex_unlock(&t_clk);
}
static uint32_t t_rng = 12345;
static pthread_mutex_t t_rngm = PTHREAD_MUTEX_INITIALIZER;
uint32_t esp_random(void)
{
    pthread_mutex_lock(&t_rngm);
    t_rng = t_rng * 1103515245u + 12345u;
    uint32_t v = t_rng;
    pthread_mutex_unlock(&t_rngm);
    return v;
}
void esp_fill_random(void *b, size_t n)
{
    for (size_t i = 0; i < n; i++) ((uint8_t *)b)[i] = (uint8_t)(esp_random() >> 16);
}
void whm_ltsf(const char *fmt, ...)
{
    va_list ap;
    printf("[lts] ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

struct t_sem { pthread_mutex_t m; };
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    SemaphoreHandle_t s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->m, NULL);
    return s;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t)
{
    (void)t;
    pthread_mutex_lock(&s->m);
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}

/* NVS: keys cut to 15 as the broker cuts them; values up to NVS's own 4000 */
#define KV_N 256
static struct { char k[16]; char *v; } kv[KV_N];
static pthread_mutex_t kvm = PTHREAD_MUTEX_INITIALIZER;
static int kv_writes;
static int kv_find(const char *k0, bool make)
{
    char k[16];
    snprintf(k, sizeof(k), "%s", k0);
    for (int i = 0; i < KV_N; i++) if (kv[i].v && !strcmp(kv[i].k, k)) return i;
    if (!make) return -1;
    for (int i = 0; i < KV_N; i++)
        if (!kv[i].v) { memcpy(kv[i].k, k, 16); return i; }
    return -1;
}
esp_err_t whm_settings_get_str(const char *k, char *o, size_t n)
{
    pthread_mutex_lock(&kvm);
    int i = kv_find(k, false);
    esp_err_t rc = ESP_ERR_NVS_NOT_FOUND;
    if (i >= 0) {
        /* the broker reads at most VAL_MAX (144) unless the caller asked
           for more (the direct path); too long for the buffer: an error,
           as nvs_get_str's */
        size_t cap = n;
        if (strlen(kv[i].v) + 1 > cap) rc = ESP_FAIL;
        else { memcpy(o, kv[i].v, strlen(kv[i].v) + 1); rc = ESP_OK; }
    }
    if (rc != ESP_OK && n) o[0] = 0;
    pthread_mutex_unlock(&kvm);
    return rc;
}
esp_err_t whm_settings_set_str(const char *k, const char *v)
{
    pthread_mutex_lock(&kvm);
    int i = kv_find(k, true);
    esp_err_t rc = ESP_ERR_NO_MEM;
    if (i >= 0) {
        free(kv[i].v);
        kv[i].v = strdup(v);
        kv_writes++;
        rc = ESP_OK;
    }
    pthread_mutex_unlock(&kvm);
    return rc;
}
esp_err_t whm_settings_erase(const char *k)
{
    pthread_mutex_lock(&kvm);
    int i = kv_find(k, false);
    if (i >= 0) { free(kv[i].v); kv[i].v = NULL; kv[i].k[0] = 0; kv_writes++; }
    pthread_mutex_unlock(&kvm);
    return ESP_OK;
}
esp_err_t whm_settings_init(void) { return ESP_OK; }
esp_err_t whm_settings_get_u8(const char *k, uint8_t *o) { (void)k; (void)o; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t whm_settings_set_u8(const char *k, uint8_t v) { (void)k; (void)v; return ESP_OK; }
esp_err_t whm_settings_get_u32(const char *k, uint32_t *o) { (void)k; (void)o; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t whm_settings_set_u32(const char *k, uint32_t v) { (void)k; (void)v; return ESP_OK; }
static const char *kv_get(const char *k)
{
    pthread_mutex_lock(&kvm);
    int i = kv_find(k, false);
    const char *v = i >= 0 ? kv[i].v : NULL;
    pthread_mutex_unlock(&kvm);
    return v;
}
static int kv_count(const char *pre)
{
    int n = 0;
    for (int i = 0; i < KV_N; i++) n += kv[i].v && !strncmp(kv[i].k, pre, strlen(pre));
    return n;
}

/* ------------------------------------------------------------- helpers */
static int g_fail;
#define CHECK(c, ...) do { if (c) { printf("  ok    " __VA_ARGS__); printf("\n"); } \
                           else { printf("  FAIL  " __VA_ARGS__); printf("\n"); g_fail = 1; } } while (0)
static FILE *g_out;            /* the real stdout: the cases report there */
static char g_cap[256];        /* the store's stdout, captured */
static const char *captured(void)
{
    static char buf[1 << 16];
    fflush(stdout);
    FILE *f = fopen(g_cap, "r");
    size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    return buf;
}
#undef CHECK
#define CHECK(c, ...) do { if (c) { fprintf(g_out, "  ok    " __VA_ARGS__); } \
                           else { fprintf(g_out, "  FAIL  " __VA_ARGS__); g_fail = 1; } \
                           fprintf(g_out, "\n"); } while (0)
typedef struct { uint8_t sk[64], pk[32], xsk[32], xpk[32]; } ident_t;
static void mk_id(ident_t *d, int tag)
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(tag * 7 + i * 13 + 1);
    crypto_eddsa_key_pair(d->sk, d->pk, seed);
    for (int i = 0; i < 32; i++) d->xsk[i] = (uint8_t)(tag * 11 + i * 3 + 5);
    crypto_x25519_public_key(d->xpk, d->xsk);
}
/* an IDENT's signed bytes, as sync.c's announce task builds them */
static void mk_idt(uint8_t m[88], const char *name, const uint8_t pk[32],
                   const uint8_t xpk[32])
{
    memset(m, 0, 88);
    memcpy(m, "WHML", 4); m[4] = 2; m[5] = 13;
    strncpy((char *)m + 8, name, 15);
    memcpy(m + 24, pk, 32);
    memcpy(m + 56, xpk, 32);
}
static int ident(const char *name, const ident_t *d, const uint8_t *xpk, bool sign)
{
    uint8_t m[88], sig[64];
    mk_idt(m, name, d->pk, xpk ? xpk : d->xpk);
    if (sign) crypto_eddsa_sign(sig, d->sk, m, 88);
    return whm_pin_ident(name, d->pk, xpk ? xpk : d->xpk, m, 88, sign ? sig : NULL);
}
static void hex(const uint8_t *b, int n, char *o)
{
    for (int i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]);
    o[2 * n] = 0;
}
static void put_rc8(const char *name, const ident_t *d)   /* rc8's own keys */
{
    char k[40], h[129];
    snprintf(k, sizeof(k), "pin.%s", name);
    hex(d->pk, 32, h); whm_settings_set_str(k, h);
    snprintf(k, sizeof(k), "pinx.%s", name);
    hex(d->xpk, 32, h); whm_settings_set_str(k, h);
}
/* rc9's key for a name (crypto_id.c nv_key: "p#"/"x#" + 13 hex of BLAKE2b-64) */
static void rc9_key(char out[16], int x, const char *name)
{
    uint8_t h[8];
    char hx[17];
    crypto_blake2b(h, 8, (const uint8_t *)name, strlen(name));
    hex(h, 8, hx);
    snprintf(out, 16, "%c#%.13s", x ? 'x' : 'p', hx);
}
static bool key_holds(const char *k, const uint8_t v[32])
{
    char h[65];
    hex(v, 32, h);
    const char *s = kv_get(k);
    return s && !strcmp(s, h);
}

/* ------------------------------------------------------------- cases */
static void c_fresh(void)
{
    whm_id_init();
    CHECK(whm_id_ready() && whm_pin_count() == 0, "a panel with no pins: the store is up, "
          "0 approved");
    CHECK(kv_get("cid.sk") && kv_get("cid.xpk"), "its identity is minted and kept");
    ident_t a;
    mk_id(&a, 1);
    int r = ident("Four", &a, NULL, false);
    CHECK(r == WHM_PI_PEND_NEW, "an unsigned IDENT for a new name: pending (%d)", r);
    r = ident("Four", &a, NULL, false);
    CHECK(r == WHM_PI_PEND_SEEN && whm_pend_count() == 1, "heard again: the same pending "
          "entry (%d, %d pending)", r, whm_pend_count());
    int w0 = kv_writes;
    for (int i = 0; i < 20; i++) ident("Four", &a, NULL, false);
    CHECK(kv_writes == w0, "pending identities write nothing to NVS (%d writes)",
          kv_writes - w0);
    uint8_t pk[32];
    r = whm_pin_approve("Four", NULL, false, pk, "");
    CHECK(r == 0 && whm_pin_approved("Four") && !memcmp(pk, a.pk, 32) &&
          whm_pend_count() == 0, "'keys approve Four': approved, not pending (%d)", r);
    uint8_t x[32];
    CHECK(!whm_pinx_get("Four", x), "its exchange key came unsigned: none carried into the "
          "approval");
    char k[16];
    rc9_key(k, 0, "Four");
    CHECK(key_holds(k, a.pk) && key_holds("pin.Four", a.pk) &&
          !kv_get("pinx.Four") && kv_get("pin.idx") && !strcmp(kv_get("pin.idx"), "Four") &&
          kv_get("pin.rv"), "NVS: its key at %s, rc8's copy at pin.Four, the list 'Four', "
          "the review mark", k);
    r = ident("Four", &a, NULL, true);
    CHECK(r == WHM_PI_XLEARNED && whm_pinx_get("Four", x) && !memcmp(x, a.xpk, 32),
          "its signed IDENT: the exchange key learned (%d)", r);
    rc9_key(k, 1, "Four");
    CHECK(key_holds(k, a.xpk) && key_holds("pinx.Four", a.xpk), "and kept (%s, pinx.Four)", k);
    ident_t f;
    mk_id(&f, 99);
    r = ident("Four", &a, f.xpk, false);
    CHECK(r == WHM_PI_XREFUSED && whm_pinx_get("Four", x) && !memcmp(x, a.xpk, 32),
          "an unsigned IDENT with Four's key and another exchange key: refused, unchanged "
          "(%d)", r);
    uint8_t m[88], sig[64];
    mk_idt(m, "Four", a.pk, f.xpk);
    crypto_eddsa_sign(sig, f.sk, m, 88);            /* signed by the forger */
    r = whm_pin_ident("Four", a.pk, f.xpk, m, 88, sig);
    CHECK(r == WHM_PI_BADSIG && whm_pinx_get("Four", x) && !memcmp(x, a.xpk, 32),
          "a 'signed' one the forger signed: bad signature, unchanged (%d)", r);
    r = ident("Four", &a, f.xpk, true);             /* Four itself, new xpk */
    CHECK(r == WHM_PI_XUPDATED && whm_pinx_get("Four", x) && !memcmp(x, f.xpk, 32),
          "Four's own signed IDENT with a new exchange key: replaced (%d)", r);
    r = ident("Four", &f, NULL, true);
    CHECK(r == WHM_PI_MISMATCH && whm_pin_get("Four", pk) && !memcmp(pk, a.pk, 32),
          "an IDENT for Four with another Ed25519 key, signed by it: MISMATCH, kept (%d)", r);
    r = ident("Fo,ur", &a, NULL, false);
    int r2 = ident("Four\x1b[2J", &a, NULL, false);
    CHECK(r == WHM_PI_BADNAME && r2 == WHM_PI_BADNAME, "names with a comma or an escape: "
          "not names (%d %d)", r, r2);
}

static void c_grandfather(void)
{
    ident_t one, two, three;
    mk_id(&one, 1); mk_id(&two, 2); mk_id(&three, 3);
    put_rc8("One", &one); put_rc8("Two", &two); put_rc8("Three", &three);
    whm_settings_set_str("pin.idx", "One,Two,Three");
    whm_id_init();
    uint8_t x[32];
    CHECK(whm_pin_count() == 3 && whm_pinx_get("Two", x) && !memcmp(x, two.xpk, 32),
          "rc8's three pins: approved, with the exchange keys rc8 kept (%d)", whm_pin_count());
    const char *o = captured();
    CHECK(strstr(o, "rc9 keeps the pins this panel had as 3 pins approved") &&
          strstr(o, "One ") && strstr(o, "Three "), "the first rc9 boot lists them for review");
    char k[16];
    rc9_key(k, 0, "Three");
    CHECK(key_holds(k, three.pk) && key_holds("pin.Three", three.pk), "moved to rc9's keys, "
          "rc8's left for a rollback");
    whm_pin_info_t pi;
    bool xs = true;
    for (int i = 0; whm_pin_at(i, &pi); i++) xs &= !pi.xs;
    CHECK(xs, "none of their exchange keys is 'signed' yet (rc8 stored them)");
    int r = ident("Two", &two, NULL, true);
    CHECK(r == WHM_PI_CONFIRMED, "Two's first signed IDENT confirms it (%d)", r);
}

/* (rc9) rc8 pinned its own IDENT - every rc8 panel heard its own
   broadcast and pinned its own name: that pin is not kept */
static void c_self_pin(void)
{
    ident_t me, two;
    mk_id(&me, 9); mk_id(&two, 2);
    char h[129];
    hex(me.sk, 64, h); whm_settings_set_str("cid.sk", h);
    hex(me.pk, 32, h); whm_settings_set_str("cid.pk", h);
    hex(me.xsk, 32, h); whm_settings_set_str("cid.xsk", h);
    hex(me.xpk, 32, h); whm_settings_set_str("cid.xpk", h);
    put_rc8("Me", &me); put_rc8("Two", &two);
    whm_settings_set_str("pin.idx", "Me,Two");
    whm_id_init();
    CHECK(!memcmp(whm_id_pk(), me.pk, 32), "the panel's own identity, from its keys");
    CHECK(whm_pin_count() == 1 && whm_pin_approved("Two") && !whm_pin_approved("Me"),
          "rc8's pin of this panel's own key is not kept: %d pin (Two)", whm_pin_count());
    const char *o = captured();
    CHECK(strstr(o, "the pin of Me is this panel's own key") != NULL, "and the boot says so");
    char k[16];
    rc9_key(k, 0, "Me");
    CHECK(!kv_get(k) && kv_get("pin.idx") && !strcmp(kv_get("pin.idx"), "Two") &&
          key_holds("pin.Me", me.pk), "none of it in rc9's keys or the list; rc8's copy left as it "
          "was ('%s')", kv_get("pin.idx") ? kv_get("pin.idx") : "-");
}

static void c_review_again(void)
{
    ident_t one;
    mk_id(&one, 1);
    put_rc8("One", &one);
    whm_settings_set_str("pin.idx", "One");
    /* a mark from an rc9 that saw "One" alone ... */
    uint8_t h[8];
    char hx[17];
    crypto_blake2b(h, 8, (const uint8_t *)"One", 3);
    hex(h, 8, hx);
    whm_settings_set_str("pin.rv", hx);
    whm_id_init();
    CHECK(!strstr(captured(), "review"), "the list as rc9 last saw it: no review again");
}
static void c_review_changed(void)
{
    ident_t one, two;
    mk_id(&one, 1); mk_id(&two, 2);
    put_rc8("One", &one); put_rc8("Two", &two);
    uint8_t h[8];
    char hx[17];
    crypto_blake2b(h, 8, (const uint8_t *)"One", 3);
    hex(h, 8, hx);
    whm_settings_set_str("pin.rv", hx);        /* rc9 saw "One" ... */
    whm_settings_set_str("pin.idx", "One,Two");   /* ... rc8 pinned Two since */
    whm_id_init();
    CHECK(strstr(captured(), "the pin list changed while rc9 was not running") != NULL &&
          whm_pin_count() == 2, "a list rc8 changed since (a rollback): listed for review "
          "again");
}

static void c_long_names(void)
{
    ident_t a, b, c;
    mk_id(&a, 12); mk_id(&b, 13); mk_id(&c, 14);
    /* what rc8 left: both 13-character names at one cut key; a third, of
       15, alone at its cut key */
    put_rc8("Livingroom-12", &a);       /* -> pin.Livingroom- */
    put_rc8("Livingroom-13", &b);       /* the same key: b's */
    put_rc8("Kitchen-Panel-1", &c);     /* -> pin.Kitchen-Pan, pinx.Kitchen-Pa */
    whm_settings_set_str("pin.idx", "Livingroom-12,Livingroom-13,Kitchen-Panel-1");
    whm_id_init();
    uint8_t pk[32], x[32];
    CHECK(!whm_pin_approved("Livingroom-12") && !whm_pin_approved("Livingroom-13"),
          "two names on one rc8 key: neither kept (either's key may be there)");
    CHECK(whm_pin_get("Kitchen-Panel-1", pk) && !memcmp(pk, c.pk, 32) &&
          whm_pinx_get("Kitchen-Panel-1", x) && !memcmp(x, c.xpk, 32),
          "a 15-character name alone at its cut keys: kept, both keys");
    CHECK(strstr(captured(), "Livingroom-12, Livingroom-13") != NULL, "the two are named in "
          "the log");
    CHECK(!strcmp(kv_get("pin.idx"), "Kitchen-Panel-1"), "the list rewritten: '%s'",
          kv_get("pin.idx"));
    int r1 = whm_pin_approve("Livingroom-12", NULL, false, NULL, "");
    char h[65];
    hex(a.pk, 32, h);
    int r2 = whm_pin_approve("Livingroom-12", h, false, NULL, "");
    hex(b.pk, 32, h);
    int r3 = whm_pin_approve("Livingroom-13", h, false, NULL, "");
    CHECK(r1 < 0 && r2 == 0 && r3 == 0 && whm_pin_get("Livingroom-12", pk) &&
          !memcmp(pk, a.pk, 32) && whm_pin_get("Livingroom-13", pk) && !memcmp(pk, b.pk, 32),
          "approved again by their whole keys: each at its own key (%d %d %d)", r1, r2, r3);
}

static void c_over8(void)
{
    char reg[400] = "";
    for (int i = 0; i < 12; i++) {
        char nm[16];
        snprintf(nm, sizeof(nm), "Panel-Name-%02d", i);     /* 13 characters */
        ident_t d;
        mk_id(&d, 40 + i);
        char k[16], h[65];
        rc9_key(k, 0, nm);                     /* stored the rc9 way */
        hex(d.pk, 32, h);
        whm_settings_set_str(k, h);
        snprintf(reg + strlen(reg), sizeof(reg) - strlen(reg), "%s%s", reg[0] ? "," : "", nm);
    }
    whm_settings_set_str("pin.idx", reg);      /* 167 characters */
    whm_id_init();
    CHECK(whm_pin_count() == 8, "a list of 12 (167 characters: past the broker's 143): 8 "
          "kept (%d)", whm_pin_count());
    CHECK(strstr(captured(), "4 pinned names not kept") != NULL, "and the 4 others named");
    CHECK(strlen(kv_get("pin.idx")) < 144, "the list rewritten to fit (%zu)",
          strlen(kv_get("pin.idx")));
}

static void c_reserved(void)
{
    ident_t one, idx;
    mk_id(&one, 1); mk_id(&idx, 7);
    put_rc8("One", &one);
    whm_settings_set_str("pinx.idx", "00");
    whm_settings_set_str("pin.idx", "idx,One");   /* rc8: "idx"'s key IS the list */
    whm_id_init();
    CHECK(whm_pin_approved("One") && !whm_pin_approved("idx"), "a panel named 'idx' (its "
          "rc8 key is the list itself): not kept; One is");
    char h[65];
    hex(idx.pk, 32, h);
    int r = whm_pin_approve("idx", h, false, NULL, "");
    CHECK(r == 0 && whm_pin_approved("idx") && !strncmp(kv_get("pin.idx"), "One", 3),
          "approved again: its key is rc9's own, the list stays a list ('%s')",
          kv_get("pin.idx"));
}

static void c_forget(void)
{
    ident_t one, two;
    mk_id(&one, 1); mk_id(&two, 2);
    put_rc8("One", &one); put_rc8("Two", &two);
    whm_settings_set_str("pin.idx", "One,Two");
    whm_id_init();
    ident_t p;
    mk_id(&p, 5);
    ident("Five", &p, NULL, false);
    int f1 = whm_pin_forget("Two");
    char k[16];
    rc9_key(k, 0, "Two");
    CHECK(f1 == WHM_FORGOT_APPROVED && !whm_pin_approved("Two") && !kv_get(k) &&
          !kv_get("pin.Two") && !kv_get("pinx.Two") && !strcmp(kv_get("pin.idx"), "One"),
          "'keys forget Two': gone from RAM, rc9's keys, rc8's copies and the list "
          "(said: approved, %d)", f1);
    /* a name only pending was never given the fleet key: the console mints
       no new key for it (console.c) - the store says which it dropped */
    int f2 = whm_pin_forget("Five"), f3 = whm_pin_forget("Nobody");
    CHECK(f2 == WHM_FORGOT_PENDING && f3 == WHM_FORGOT_NONE && whm_pend_count() == 0,
          "a pending name forgotten too, and said so (pending, not approved); an unknown "
          "one: nothing (%d %d)", f2, f3);
}

static void c_approve_rules(void)
{
    whm_id_init();
    ident_t a, b;
    mk_id(&a, 1); mk_id(&b, 2);
    ident("Six", &a, NULL, true);
    ident("Six", &b, NULL, true);              /* two keys claim one name */
    int r = whm_pin_approve("Six", NULL, false, NULL, "");
    CHECK(r < 0 && strstr(captured(), "2 identities heard for 'Six'"), "two pending keys "
          "for one name: approval needs the fingerprint (%d)", r);
    char fp[17];
    whm_id_fp(b.pk, fp);
    r = whm_pin_approve("Six", "0123456789abcdef", false, NULL, "");
    CHECK(r < 0, "a fingerprint neither has: refused (%d)", r);
    uint8_t pk[32], x[32];
    r = whm_pin_approve("Six", fp, false, pk, "");
    CHECK(r == 0 && !memcmp(pk, b.pk, 32) && whm_pinx_get("Six", x) && !memcmp(x, b.xpk, 32),
          "by its fingerprint: that key, and its signed exchange key (%d)", r);
    char h[65];
    hex(a.pk, 32, h);
    r = whm_pin_approve("Six", h, false, NULL, "");
    CHECK(r < 0 && whm_pin_get("Six", pk) && !memcmp(pk, b.pk, 32), "another key for an "
          "approved name: refused without 'replace' (%d)", r);
    r = whm_pin_approve("Six", h, true, NULL, "");
    CHECK(r == 0 && whm_pin_get("Six", pk) && !memcmp(pk, a.pk, 32) && !whm_pinx_get("Six", x),
          "with it (the anchor's line): replaced, its exchange key yet to come (%d)", r);
    r = whm_pin_approve("Six", h, true, NULL, "");
    CHECK(r == 1, "the same key again: 'approved already' (%d)", r);
    for (int i = 0; i < 64; i++) h[i] = (char)toupper((unsigned char)h[i]);
    r = whm_pin_approve("Seven", h, false, NULL, "");
    CHECK(r == 0, "a key typed in capitals (%d)", r);
    hex(whm_id_pk(), 32, h);
    r = whm_pin_approve("Me", h, false, NULL, "");
    CHECK(r < 0 && strstr(captured(), "this panel's own key"), "this panel's own key: "
          "refused (%d)", r);
    for (int i = 0; i < 6; i++) {
        ident_t d;
        mk_id(&d, 60 + i);
        char nm[16];
        snprintf(nm, sizeof(nm), "P%d", i);
        hex(d.pk, 32, h);
        whm_pin_approve(nm, h, false, NULL, "");
    }
    ident_t z;
    mk_id(&z, 77);
    hex(z.pk, 32, h);
    r = whm_pin_approve("Ninth", h, false, NULL, "");
    CHECK(whm_pin_count() == 8 && r < 0 && strstr(captured(), "the most this panel keeps"),
          "the 9th approval: refused, 8 is the most (%d)", r);
    r = whm_pin_approve("a,b", h, false, NULL, "");
    int r2 = whm_pin_approve("Sixteen-chars-xx", h, false, NULL, "");
    CHECK(r < 0 && r2 < 0, "names a pin cannot have: refused (%d %d)", r, r2);
}

static void c_pending(void)
{
    whm_id_init();
    ident_t d[9];
    for (int i = 0; i < 9; i++) mk_id(&d[i], 20 + i);
    for (int i = 0; i < 8; i++) {
        char nm[16];
        snprintf(nm, sizeof(nm), "N%d", i);
        ident(nm, &d[i], NULL, false);
        clock_add(1000000);
    }
    int r = ident("N8", &d[8], NULL, false);
    CHECK(r == WHM_PI_PEND_FULL && whm_pend_count() == 8, "a 9th name while 8 were heard "
          "in the last 30 s: not listed (%d)", r);
    clock_add(25000000);                       /* N0 quiet for 32 s */
    r = ident("N8", &d[8], NULL, false);
    CHECK(r == WHM_PI_PEND_NEW && whm_pend_count() == 8, "past 30 s: it takes the quietest "
          "one's place (%d)", r);
    whm_pend_info_t pe;
    bool n0 = false;
    for (int i = 0; whm_pend_at(i, &pe); i++) n0 |= !strcmp(pe.name, "N0");
    CHECK(!n0, "N0 (the quietest) is gone");
    clock_add(601000000);
    CHECK(whm_pend_count() == 0, "10 minutes unheard: none left (%d)", whm_pend_count());
    ident_t f;
    mk_id(&f, 98);
    ident("Disp", &d[0], NULL, false);
    r = ident("Disp", &d[0], f.xpk, false);
    CHECK(r == WHM_PI_PEND_DISPUTED, "two unsigned IDENTs, one key, two exchange keys: "
          "disputed (%d)", r);
    uint8_t x[32];
    r = whm_pin_approve("Disp", NULL, false, NULL, "");
    CHECK(r == 0 && !whm_pinx_get("Disp", x), "approved: no exchange key carried");
    r = ident("Disp", &d[0], NULL, true);
    CHECK(r == WHM_PI_XLEARNED && whm_pinx_get("Disp", x) && !memcmp(x, d[0].xpk, 32),
          "its signed IDENT brings the right one (%d)", r);
}

static void c_budget(void)
{
    int n = 0;
    for (int i = 0; i < 40; i++) n += whm_id_verify_budget();
    CHECK(n == 20 && whm_id_verify_refused() == 20, "20 checks at once, the rest refused "
          "and counted (%d, %u)", n, whm_id_verify_refused());
    clock_add(100000);
    n = whm_id_verify_budget() + whm_id_verify_budget();
    CHECK(n == 1, "100 ms on: one more (%d)", n);
    clock_add(1000000);
    n = 0;
    for (int i = 0; i < 30; i++) n += whm_id_verify_budget();
    CHECK(n == 10, "a second on: ten more (%d)", n);
    clock_add(60000000);
    n = 0;
    for (int i = 0; i < 30; i++) n += whm_id_verify_budget();
    CHECK(n == 20, "never more than 20 saved up (%d)", n);
}

/* ------------------------------------------------------------- threads */
static volatile int g_stop;
static ident_t g_t[4];
static void *th_ident(void *a)
{
    (void)a;
    static const char *nm[3] = { "One", "Two", "Three" };
    for (int i = 0; !g_stop && i < 4000; i++) {
        int k = i % 3;
        ident(nm[k], &g_t[k], NULL, (i & 1) != 0);
        ident("Spare", &g_t[3], NULL, (i & 3) == 0);
        if (i % 50 == 0) clock_add(1000);
    }
    return NULL;
}
static void *th_admin(void *a)
{
    (void)a;
    char h[65];
    hex(g_t[3].pk, 32, h);
    for (int i = 0; !g_stop && i < 600; i++) {
        whm_pin_approve("Spare", (i & 1) ? h : NULL, false, NULL, "");
        whm_pin_forget("Spare");
        if (i % 7 == 0) whm_pin_forget("Two");
        if (i % 7 == 3) {
            hex(g_t[1].pk, 32, h);
            whm_pin_approve("Two", h, true, NULL, "");
            hex(g_t[3].pk, 32, h);
        }
    }
    return NULL;
}
static void *th_read(void *a)
{
    (void)a;
    uint8_t k[32];
    whm_pin_info_t pi;
    whm_pend_info_t pe;
    long n = 0;
    for (int i = 0; !g_stop && i < 20000; i++) {
        n += whm_pin_get("One", k) + whm_pinx_get("Two", k) + whm_pin_approved("Spare") +
             whm_pin_approved_ci("three") + whm_pin_count() + whm_pend_count();
        for (int j = 0; whm_pin_at(j, &pi); j++) n++;
        for (int j = 0; whm_pend_at(j, &pe); j++) n++;
    }
    return (void *)n;
}
static void c_threads(void)
{
    for (int i = 0; i < 4; i++) mk_id(&g_t[i], 80 + i);
    put_rc8("One", &g_t[0]); put_rc8("Two", &g_t[1]); put_rc8("Three", &g_t[2]);
    whm_settings_set_str("pin.idx", "One,Two,Three");
    whm_id_init();
    pthread_t a, b, c;
    pthread_create(&a, NULL, th_ident, NULL);
    pthread_create(&b, NULL, th_admin, NULL);
    pthread_create(&c, NULL, th_read, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    pthread_join(c, NULL);
    CHECK(whm_pin_count() <= WHM_PIN_MAX && whm_pin_approved("One"), "IDENTs, approvals and "
          "forgets, and lookups, from three threads: the list holds (%d pins)",
          whm_pin_count());
}

/* ------------------------------------------------------------- main */
typedef struct { const char *name; void (*fn)(void); } case_t;
static const case_t k_races[] = {
    { "fresh", c_fresh }, { "grandfather", c_grandfather }, { "self-pin", c_self_pin },
    { "review-again", c_review_again }, { "review-changed", c_review_changed },
    { "long-names", c_long_names }, { "over8", c_over8 }, { "reserved", c_reserved },
    { "forget", c_forget }, { "approve-rules", c_approve_rules },
    { "pending", c_pending }, { "budget", c_budget },
};
int main(int argc, char **argv)
{
    bool threads = argc > 1 && !strcmp(argv[1], "threads");
    const case_t thr = { "threads", c_threads };
    const case_t *cs = threads ? &thr : k_races;
    int n = threads ? 1 : (int)(sizeof(k_races) / sizeof(k_races[0]));
    int bad = 0;
    for (int i = 0; i < n; i++) {
        printf("--- %s\n", cs[i].name);
        fflush(stdout);
        pid_t p = fork();
        if (!p) {
            g_out = fdopen(dup(1), "w");
            setvbuf(g_out, NULL, _IOLBF, 0);
            snprintf(g_cap, sizeof(g_cap), "/tmp/pinstore.%d.out", (int)getpid());
            if (!freopen(g_cap, "w", stdout)) _exit(3);
            cs[i].fn();
            fflush(stdout);
            fflush(g_out);
            unlink(g_cap);
            _exit(g_fail ? 1 : 0);
        }
        int st = 0;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            bad++;
            printf("  FAIL  case '%s' (%s %d)\n", cs[i].name,
                   WIFSIGNALED(st) ? "signal" : "exit",
                   WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
        }
    }
    printf("%s\n", bad ? "PIN STORE: FAILURES" : "PIN STORE: ALL PASS");
    return bad ? 1 : 0;
}

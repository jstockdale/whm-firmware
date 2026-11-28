/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* crypto_id.c - node identity (Ed25519 + X25519 via vendored Monocypher)
 * and the pin store.
 *
 * "Ed25519" in this firmware means Monocypher 4's crypto_eddsa_*: EdDSA on
 * edwards25519 with BLAKE2b-512 as its hash - NOT RFC 8032's Ed25519, which
 * hashes with SHA-512. Same keys and math, other signatures: a signer that
 * talks to a panel (the watch, a bench tool) must hash with BLAKE2b-512
 * (tools/bench/whm_bench.py: ed_sign, checked against this Monocypher).
 *
 * 0.55.1 REWRITE: all persistence now rides the NVS BROKER
 * (whm_settings_*) as hex strings. The direct nvs_* calls executed
 * flash writes from whatever task called pin_put - on Two that was
 * the sync rx task, PSRAM-adjacent, and the cache-disable assert
 * boot-looped the unit the moment it heard One's first IDENT. The
 * broker exists precisely so flash work happens on its own
 * internal-stack context; identity now uses the front door.
 *
 * THE PIN STORE, APPROVED (0.74.2-rc9; the owner: "we absolutely should
 * not let just any udp packet change settings"). Until rc9 the first IDENT
 * heard for a name pinned it (TOFU), and a later IDENT carrying a pinned
 * name's Ed25519 key replaced its X25519 key unchecked. One datagram could
 * pin any new name - and the anchor wrapped the fleet key to every pinned
 * name it heard - or swap a known panel's exchange key for the sender's
 * own: the anchor's next keywrap to that panel went to the sender, and a
 * wrap "from the anchor" made with the sender's key was adopted. Now:
 * - an APPROVED pin is a name, its Ed25519 key and (once known) its X25519
 *   key, kept in NVS. Only approved pins sign fleet lines that run, send or
 *   receive keywraps, or (http_svc.c) pull /fw by address. A person
 *   approves: 'keys approve' at a console, or the anchor's signed
 *   'keys approve' line (console.c);
 * - every IDENT heard for any other name or key is PENDING: RAM only, 8 at
 *   most, shown by 'keys' with its fingerprint, forgotten 10 minutes after
 *   it was last heard - a flood of IDENTs writes nothing to flash (B-7);
 * - an approved pin's X25519 key changes only through a SIGNED IDENT (rc9)
 *   from its own Ed25519 key; an unsigned one (rc8's) changes nothing;
 * - the pins rc8 kept are approved at the first rc9 boot (the owner's
 *   choice), listed in the log for review, with the X25519 keys rc8 stored;
 *   the list is printed again whenever it changed while rc9 was not running
 *   (a rollback to rc8 that pinned more). rc8 also pinned its own IDENT,
 *   heard back on the broadcast: a pin of this panel's own key is no one's
 *   approval and is not kept;
 * - forgetting a name only pending says so (WHM_FORGOT_PENDING): it never
 *   had the fleet key, so the anchor mints no new one for it (console.c).
 * The registry "pin.idx" and the keys "pin.<name>" / "pinx.<name>" keep
 * rc8's format, so rc8 reads the same pins after a rollback.
 *
 * The store lives in RAM (s_pin, s_pend) under one spinlock, for copies
 * only; NVS writes happen outside it, one at a time (s_pmx). Lookups - the
 * receive task's signature checks, the announce task's wraps, /fw - never
 * touch flash. */
#include "crypto_id.h"
#include "sync.h"
#include "monocypher.h"
#include "settings.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>

static uint8_t s_sk[64], s_pk[32];
static uint8_t s_xsk[32], s_xpk[32];
static bool s_up;

static void hexw(const uint8_t *b, int n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        out[2 * i] = hx[b[i] >> 4];
        out[2 * i + 1] = hx[b[i] & 15];
    }
    out[2 * n] = 0;
}
static bool hexr(const char *s, uint8_t *b, int n)
{
    for (int i = 0; i < 2 * n; i++) {
        char c = s[i]; int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;   /* (rc9) typed keys */
        else return false;
        if (i & 1) b[i >> 1] |= v; else b[i >> 1] = v << 4;
    }
    return s[2 * n] == 0;
}
static bool ld(const char *key, uint8_t *b, int n)
{
    char tmp[160];
    if (whm_settings_get_str(key, tmp, 144) != ESP_OK)
        /* <= VAL_MAX so the GET rides the broker too (hygiene;
           the internal stack above is the real guarantee) */
        return false;
    return hexr(tmp, b, n);
}
static void sv(const char *key, const uint8_t *b, int n)
{
    char tmp[160];
    hexw(b, n, tmp);
    whm_settings_set_str(key, tmp);
}
static void sv32(const char *key, const uint8_t b[32])   /* (rc9) pins */
{
    char tmp[65];
    hexw(b, 32, tmp);
    whm_settings_set_str(key, tmp);
}

static void pins_load(void);
void whm_id_init(void)
{
    if (ld("cid.sk", s_sk, 64) && ld("cid.pk", s_pk, 32) &&
        ld("cid.xsk", s_xsk, 32) && ld("cid.xpk", s_xpk, 32)) {
        s_up = true;
        pins_load();
        return;
    }
    uint8_t seed[32];
    esp_fill_random(seed, sizeof(seed));
    crypto_eddsa_key_pair(s_sk, s_pk, seed);
    esp_fill_random(s_xsk, 32);
    crypto_x25519_public_key(s_xpk, s_xsk);
    sv("cid.sk", s_sk, 64);
    sv("cid.pk", s_pk, 32);
    sv("cid.xsk", s_xsk, 32);
    sv("cid.xpk", s_xpk, 32);
    char fp[17]; whm_id_fp(s_pk, fp);
    whm_lts(); printf("identity: NEW keypair minted, fp %s\n", fp);
    s_up = true;
    pins_load();
}
const uint8_t *whm_id_pk(void) { return s_pk; }
const uint8_t *whm_id_xpk(void) { return s_xpk; }
void whm_id_xshared(const uint8_t their_xpk[32], uint8_t out[32])
{
    crypto_x25519(out, s_xsk, their_xpk);
}
void whm_id_sign(const uint8_t *m, size_t n, uint8_t sig[64])
{
    if (!s_up) { memset(sig, 0, 64); return; }
    crypto_eddsa_sign(sig, s_sk, m, n);
}
bool whm_id_verify(const uint8_t pk[32], const uint8_t *m, size_t n,
                   const uint8_t sig[64])
{
    return crypto_eddsa_check(sig, pk, m, n) == 0;
}
void whm_id_fp(const uint8_t pk[32], char out[17])
{
    hexw(pk, 8, out);
}
void whm_id_hex(const uint8_t k[32], char out[65])
{
    hexw(k, 32, out);
}
bool whm_id_unhex(const char *s, uint8_t k[32])
{
    return s && strlen(s) == 64 && hexr(s, k, 32);
}

/* THE VERIFY BUDGET (rc9). An Ed25519 check takes the receive task several
   milliseconds; a flood of forged IDENTs or fleet lines with garbage
   signatures - each check needed - could hold it from everything else it
   receives. 10 checks a second, 20 at once; past that the datagram that
   needed one is dropped and counted ('sync status'). The fleet needs far
   fewer: an approved panel's IDENT that changes nothing is not checked,
   and a fleet line's later copies are known by their nonce first. The
   receive task alone calls it. */
static uint32_t s_vrefused;
bool whm_id_verify_budget(void)
{
    static int64_t t;
    static int tok = 20;
    int64_t now = esp_timer_get_time();
    if (!t) t = now;
    int64_t add = (now - t) / 100000;      /* one every 100 ms */
    if (add > 0) {
        tok = tok + add > 20 ? 20 : tok + (int)add;
        t += add * 100000;
    }
    if (tok <= 0) {
        s_vrefused++;
        return false;
    }
    tok--;
    return true;
}
uint32_t whm_id_verify_refused(void) { return s_vrefused; }

/* ------------------------------------------------------------ the pins */
#define REG_KEY "pin.idx"                 /* rc8's registry: names, commas */
#define REV_KEY "pin.rv"                  /* (rc9) the list rc9 last saw */
#define PEND_TTL_US (600LL * 1000000LL)   /* pending: 10 min unheard, gone */
#define PEND_LIVE_US (30LL * 1000000LL)   /* ...and not evicted when heard
                                             in the last 30 s */
typedef struct { char name[16]; uint8_t pk[32], xpk[32]; bool x, xs; } pin_t;
typedef struct { char name[16]; uint8_t pk[32], xpk[32]; uint8_t xst;
                 int64_t first, last; uint32_t heard; } pend_t;
static pin_t s_pin[WHM_PIN_MAX];
static int s_npin;
static pend_t s_pend[WHM_PEND_MAX];
static portMUX_TYPE s_pmux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_pmx;           /* the NVS writes, one at a time */
static bool s_pins_up;

bool whm_id_ready(void) { return s_up && s_pins_up; }

/* a name a pin can have: 1-15 printable characters, no comma (the
   registry's separator) - an IDENT's name is anyone's choice */
static bool name_ok(const char *n)
{
    size_t l = strnlen(n, 16);
    if (l < 1 || l > 15) return false;
    for (size_t i = 0; i < l; i++)
        if ((unsigned char)n[i] < 0x21 || (unsigned char)n[i] > 0x7e ||
            n[i] == ',')
            return false;
    return true;
}

/* THE KEY OF A PIN (rc9; the rc7 audit's B-8). An NVS key is 15 characters
   at most, and the broker cut longer ones to 15 (settings.c's key[16]): rc8
   kept "pin." + a name of 12-15 characters, and "pinx." + one of 11-15, at
   a key two such names could share - one panel's key overwrote another's -
   and a panel named "idx" wrote its key over the registry ("pin.idx"). rc9
   keeps each pin at "p#" (Ed25519) or "x#" (X25519) and 13 hex digits of a
   hash of the name: 15 characters for any name, never shared (two names
   that hash alike - 52 bits - are refused, never stored on one key). rc8's
   keys are read once, to move a pin rc9 has not stored yet (pins_load),
   and only where no other name in the list shares them; rc9 writes them
   too where that is safe, so a rollback to rc8 reads what rc9 approved or
   forgot (rc8_copy). */
static void nv_key(char out[16], int x, const char *name)
{
    uint8_t h[8];
    char hx[17];
    crypto_blake2b(h, sizeof(h), (const uint8_t *)name, strnlen(name, 15));
    hexw(h, 8, hx);
    out[0] = x ? 'x' : 'p';
    out[1] = '#';
    memcpy(out + 2, hx, 13);
    out[15] = 0;
}
/* where rc8 stored it: the plain key, cut to 15 by its broker (the cut is
   the point: by hand, not snprintf, whose truncation check is an error) */
static void rc8_key(char out[16], int x, const char *name)
{
    const char *pre = x ? "pinx." : "pin.";
    size_t pl = strlen(pre), nl = strnlen(name, 15);
    if (pl + nl > 15) nl = 15 - pl;
    memcpy(out, pre, pl);
    memcpy(out + pl, name, nl);
    out[pl + nl] = 0;
}
/* another of these names has the same rc8 key (or it is a reserved one):
   what rc8 stored there may be either's */
static bool rc8_shared(int x, const char *name, const char (*names)[16],
                       int n)
{
    char a[16], b[16];
    rc8_key(a, x, name);
    if (!strcmp(a, REG_KEY) || !strcmp(a, REV_KEY)) return true;
    for (int j = 0; j < n; j++) {
        if (!strncmp(names[j], name, 16)) continue;
        rc8_key(b, x, names[j]);
        if (!strcmp(a, b)) return true;
    }
    return false;
}

static int pin_find(const char *name)              /* under s_pmux */
{
    for (int i = 0; i < s_npin; i++)
        if (!strncmp(s_pin[i].name, name, 16)) return i;
    return -1;
}
static void reg_build(char *out, size_t n)         /* under s_pmux */
{
    out[0] = 0;
    size_t o = 0;
    for (int i = 0; i < s_npin; i++) {
        size_t l = strlen(s_pin[i].name);
        if (o + l + 2 > n) break;          /* 8 x 15 + 7 = 127 < 144: never */
        if (o) out[o++] = ',';
        memcpy(out + o, s_pin[i].name, l);
        o += l;
        out[o] = 0;
    }
}
static void rev_of(const char *reg, char out[17])
{
    uint8_t h[8];
    crypto_blake2b(h, sizeof(h), (const uint8_t *)reg, strlen(reg));
    hexw(h, 8, out);
}
/* the registry and its review mark, as the RAM list stands (s_pmx held) */
static void reg_save(void)
{
    char reg[144], rv[17];
    portENTER_CRITICAL(&s_pmux);
    reg_build(reg, sizeof(reg));
    portEXIT_CRITICAL(&s_pmux);
    whm_settings_set_str(REG_KEY, reg);
    rev_of(reg, rv);
    whm_settings_set_str(REV_KEY, rv);
}
static void pmx_take(void) { if (s_pmx) xSemaphoreTake(s_pmx, portMAX_DELAY); }
static void pmx_give(void) { if (s_pmx) xSemaphoreGive(s_pmx); }

/* THE ROLLBACK COPY (rc9): a pin's key written (or erased) at rc8's key as
   well, where rc8 reads it right - its key not cut (a name of up to 11
   characters for "pin.", 10 for "pinx."), not reserved, and no other
   approved name's (s_pmx held; the names are a snapshot) */
static void rc8_copy(int x, const char *name, const uint8_t *k32)
{
    if (strlen(name) > (x ? 10u : 11u)) return;
    static char names[WHM_PIN_MAX][16];
    portENTER_CRITICAL(&s_pmux);
    int n = s_npin;
    for (int i = 0; i < n; i++) memcpy(names[i], s_pin[i].name, 16);
    portEXIT_CRITICAL(&s_pmux);
    if (rc8_shared(x, name, (const char (*)[16])names, n)) return;
    char k[16];
    rc8_key(k, x, name);
    if (k32) sv32(k, k32);
    else whm_settings_erase(k);
}

static void pins_load(void)
{
    if (s_pins_up) return;
    if (!s_pmx) s_pmx = xSemaphoreCreateMutex();
    /* a list longer than the broker's 143 can only have been written by
       rc8 (B-7, a flood of names): read it whole on this task's internal
       stack (whm_settings_get_str goes direct above VAL_MAX) */
    static char reg[640];
    if (whm_settings_get_str(REG_KEY, reg, sizeof(reg)) != ESP_OK) reg[0] = 0;
    static char names[40][16];
    int nn = 0, bad = 0, over = 0;
    for (char *p = reg; *p; ) {
        char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        char nm[16];
        if (l >= 1 && l <= 15) {
            memcpy(nm, p, l);
            nm[l] = 0;
            bool dup = false;
            for (int j = 0; j < nn; j++) dup |= !strcmp(names[j], nm);
            if (!name_ok(nm) || dup) bad++;
            else if (nn < 40) strlcpy(names[nn++], nm, 16);
            else over++;
        } else if (l) {
            bad++;
        }
        p = e ? e + 1 : p + l;
    }
    bool changed = bad > 0 || over > 0;
    int kept = 0, dropped = over, nself = 0;
    char dropped_names[160] = "", self_name[16] = "";
    for (int i = 0; i < nn; i++) {
        pin_t pn;
        memset(&pn, 0, sizeof(pn));
        strlcpy(pn.name, names[i], sizeof(pn.name));
        char k[16], k8[16];
        /* rc9's key; else rc8's, moved - unless another name shares it */
        nv_key(k, 0, pn.name);
        bool ok = ld(k, pn.pk, 32);
        if (!ok && !rc8_shared(0, pn.name, (const char (*)[16])names, nn)) {
            rc8_key(k8, 0, pn.name);
            if ((ok = ld(k8, pn.pk, 32))) { sv32(k, pn.pk); changed = true; }
        }
        nv_key(k, 1, pn.name);
        pn.x = ld(k, pn.xpk, 32);
        if (!pn.x && !rc8_shared(1, pn.name, (const char (*)[16])names, nn)) {
            rc8_key(k8, 1, pn.name);
            if ((pn.x = ld(k8, pn.xpk, 32))) sv32(k, pn.xpk);
        }
        if (ok && !memcmp(pn.pk, s_pk, 32)) {
            /* THIS PANEL'S OWN KEY (rc9). rc8 pinned every IDENT it heard
               - its own broadcast among them, so each rc8 panel pinned its
               own name. An approval of itself is no one's: not kept (rc9's
               keys for it erased; rc8's copy left - a rollback pins it
               again either way) */
            nv_key(k, 0, pn.name);
            whm_settings_erase(k);
            nv_key(k, 1, pn.name);
            whm_settings_erase(k);
            nself++;
            changed = true;
            strlcpy(self_name, pn.name, sizeof(self_name));
            continue;
        }
        if (ok && kept < WHM_PIN_MAX) {
            /* two names on one hashed key: neither is trusted */
            char ka[16], kb[16];
            nv_key(ka, 0, pn.name);
            bool clash = false;
            for (int j = 0; j < kept; j++) {
                nv_key(kb, 0, s_pin[j].name);
                clash |= !strcmp(ka, kb);
            }
            if (!clash) {
                s_pin[kept++] = pn;
                continue;
            }
        }
        dropped++;
        changed = true;
        size_t dl = strlen(dropped_names);
        snprintf(dropped_names + dl, sizeof(dropped_names) - dl, "%s%s",
                 dl ? ", " : "", pn.name);
    }
    portENTER_CRITICAL(&s_pmux);
    s_npin = kept;
    portEXIT_CRITICAL(&s_pmux);
    s_pins_up = true;
    if (nself) {
        whm_lts();
        printf("identity: the pin of %s%s is this panel's own key - rc8 pinned "
               "its own IDENT, heard back; not kept\n", self_name,
               nself > 1 ? " (and others)" : "");
    }
    if (dropped) {
        whm_lts();
        printf("identity: %d pinned name%s not kept (no key stored for it, "
               "a key rc8 cut and shared with another name, or more than %d): "
               "%s%s - approve %s again\n", dropped, dropped == 1 ? "" : "s",
               WHM_PIN_MAX, dropped_names, over ? " and names past the 40th" : "",
               dropped == 1 ? "it" : "them");
    }
    if (bad) {
        whm_lts();
        printf("identity: %d entr%s in the pin list %s not a name - dropped\n",
               bad, bad == 1 ? "y" : "ies", bad == 1 ? "was" : "were");
    }
    /* THE REVIEW (the owner: "keep them approved; I review"): the list as
       rc9 first finds it - and again whenever it changed while rc9 was not
       running - one line a pin, with its fingerprint */
    char cur[144], rv[17], was[24] = "";
    portENTER_CRITICAL(&s_pmux);
    reg_build(cur, sizeof(cur));
    portEXIT_CRITICAL(&s_pmux);
    rev_of(cur, rv);
    if (whm_settings_get_str(REV_KEY, was, sizeof(was)) != ESP_OK) was[0] = 0;
    bool review = strcmp(was, rv) != 0;
    if (changed || review) {
        pmx_take();
        reg_save();
        pmx_give();
    }
    if (review && kept) {
        whm_lts();
        printf("identity: %s %d pin%s approved - review %s ('keys'; 'keys "
               "forget <name>' for any you do not know):\n",
               was[0] ? "the pin list changed while rc9 was not running:"
                      : "rc9 keeps the pins this panel had as",
               kept, kept == 1 ? "" : "s", kept == 1 ? "it" : "them");
        for (int i = 0; i < kept; i++) {
            char fp[17];
            whm_id_fp(s_pin[i].pk, fp);
            printf("  %-15s fp %s%s\n", s_pin[i].name, fp,
                   s_pin[i].x ? "" : "  (no exchange key yet)");
        }
    } else {
        whm_lts();
        char fp[17];
        whm_id_fp(s_pk, fp);
        printf("identity: %d approved pin%s; this panel is fp %s\n", kept,
               kept == 1 ? "" : "s", fp);
    }
}

bool whm_pin_get(const char *name, uint8_t pk[32])
{
    if (!name) return false;
    portENTER_CRITICAL(&s_pmux);
    int i = pin_find(name);
    if (i >= 0) memcpy(pk, s_pin[i].pk, 32);
    portEXIT_CRITICAL(&s_pmux);
    return i >= 0;
}
bool whm_pinx_get(const char *name, uint8_t xpk[32])
{
    if (!name) return false;
    portENTER_CRITICAL(&s_pmux);
    int i = pin_find(name);
    bool ok = i >= 0 && s_pin[i].x;
    if (ok) memcpy(xpk, s_pin[i].xpk, 32);
    portEXIT_CRITICAL(&s_pmux);
    return ok;
}
bool whm_pin_approved(const char *name)
{
    uint8_t k[32];
    bool ok = whm_pin_get(name, k);
    crypto_wipe(k, 32);
    return ok;
}
bool whm_pin_approved_ci(const char *name)
{
    if (!name) return false;
    portENTER_CRITICAL(&s_pmux);
    bool ok = false;
    for (int i = 0; i < s_npin; i++)
        ok |= !strncasecmp(s_pin[i].name, name, 16);
    portEXIT_CRITICAL(&s_pmux);
    return ok;
}
int whm_pin_count(void)
{
    portENTER_CRITICAL(&s_pmux);
    int n = s_npin;
    portEXIT_CRITICAL(&s_pmux);
    return n;
}

/* an approved pin's exchange key, set (a signed IDENT, or an approval that
   carries one); NVS first, then RAM, both under s_pmx */
static int pin_set_x(const char *name, const uint8_t pk[32],
                     const uint8_t xpk[32])
{
    pmx_take();
    portENTER_CRITICAL(&s_pmux);
    int i = pin_find(name);
    bool same_pk = i >= 0 && !memcmp(s_pin[i].pk, pk, 32);
    bool had = same_pk && s_pin[i].x;
    bool same_x = had && !memcmp(s_pin[i].xpk, xpk, 32);
    portEXIT_CRITICAL(&s_pmux);
    int rc = !same_pk ? WHM_PI_MISMATCH
           : same_x ? WHM_PI_CONFIRMED
           : had ? WHM_PI_XUPDATED : WHM_PI_XLEARNED;
    if (same_pk && !same_x) {
        char k[16];
        nv_key(k, 1, name);
        sv32(k, xpk);
        rc8_copy(1, name, xpk);
    }
    if (same_pk) {
        portENTER_CRITICAL(&s_pmux);
        i = pin_find(name);
        if (i >= 0 && !memcmp(s_pin[i].pk, pk, 32)) {
            memcpy(s_pin[i].xpk, xpk, 32);
            s_pin[i].x = true;
            s_pin[i].xs = true;
        }
        portEXIT_CRITICAL(&s_pmux);
    }
    pmx_give();
    return rc;
}

static int pend_find(const char *name, const uint8_t pk[32])  /* s_pmux */
{
    for (int i = 0; i < WHM_PEND_MAX; i++)
        if (s_pend[i].name[0] && !strncmp(s_pend[i].name, name, 16) &&
            !memcmp(s_pend[i].pk, pk, 32))
            return i;
    return -1;
}

int whm_pin_ident(const char *name, const uint8_t pk[32],
                  const uint8_t xpk[32], const uint8_t *msg, size_t mlen,
                  const uint8_t *sig)
{
    if (!s_pins_up || !name || !name_ok(name)) return WHM_PI_BADNAME;
    uint8_t cpk[32], cx[32];
    bool have_x = false, xs = false;
    portENTER_CRITICAL(&s_pmux);
    int i = pin_find(name);
    if (i >= 0) {
        memcpy(cpk, s_pin[i].pk, 32);
        memcpy(cx, s_pin[i].xpk, 32);
        have_x = s_pin[i].x;
        xs = s_pin[i].xs;
    }
    portEXIT_CRITICAL(&s_pmux);
    if (i >= 0) {                                   /* approved */
        if (memcmp(cpk, pk, 32)) return WHM_PI_MISMATCH;
        bool same_x = have_x && !memcmp(cx, xpk, 32);
        if (same_x && (xs || !sig)) return WHM_PI_SAME;
        if (!sig) return WHM_PI_XREFUSED;   /* unsigned: changes nothing */
        if (!whm_id_verify_budget()) return WHM_PI_BUSY;
        if (!whm_id_verify(pk, msg, mlen, sig)) return WHM_PI_BADSIG;
        return pin_set_x(name, pk, xpk);
    }
    /* not approved: pending, in RAM */
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pmux);
    int p = pend_find(name, pk);
    uint8_t pst = p >= 0 ? s_pend[p].xst : WHM_XS_NONE;
    bool px_same = p >= 0 && !memcmp(s_pend[p].xpk, xpk, 32);
    if (p >= 0) {
        s_pend[p].last = now;
        s_pend[p].heard++;
    }
    portEXIT_CRITICAL(&s_pmux);
    if (p >= 0) {
        if (px_same && (!sig || pst == WHM_XS_SIGNED)) return WHM_PI_PEND_SEEN;
        if (!sig) {
            if (pst == WHM_XS_SIGNED) return WHM_PI_PEND_SEEN;   /* signed wins */
            portENTER_CRITICAL(&s_pmux);
            p = pend_find(name, pk);
            if (p >= 0) s_pend[p].xst = WHM_XS_DISPUTED;
            portEXIT_CRITICAL(&s_pmux);
            return pst == WHM_XS_DISPUTED ? WHM_PI_PEND_SEEN
                                          : WHM_PI_PEND_DISPUTED;
        }
        if (!whm_id_verify_budget()) return WHM_PI_BUSY;
        if (!whm_id_verify(pk, msg, mlen, sig)) return WHM_PI_BADSIG;
        portENTER_CRITICAL(&s_pmux);
        p = pend_find(name, pk);
        if (p >= 0) {
            memcpy(s_pend[p].xpk, xpk, 32);
            s_pend[p].xst = WHM_XS_SIGNED;
        }
        portEXIT_CRITICAL(&s_pmux);
        return WHM_PI_PEND_SIGNED;
    }
    if (sig) {
        if (!whm_id_verify_budget()) return WHM_PI_BUSY;
        if (!whm_id_verify(pk, msg, mlen, sig)) return WHM_PI_BADSIG;
    }
    int rc = WHM_PI_PEND_FULL;
    portENTER_CRITICAL(&s_pmux);
    if (pend_find(name, pk) < 0) {
        int slot = -1, lru = -1;
        for (int q = 0; q < WHM_PEND_MAX; q++) {
            if (s_pend[q].name[0] && now - s_pend[q].last >= PEND_TTL_US)
                s_pend[q].name[0] = 0;               /* gone quiet */
            if (!s_pend[q].name[0]) { if (slot < 0) slot = q; continue; }
            if (lru < 0 || s_pend[q].last < s_pend[lru].last) lru = q;
        }
        if (slot < 0 && lru >= 0 && now - s_pend[lru].last >= PEND_LIVE_US)
            slot = lru;              /* the least recently heard, if quiet */
        if (slot >= 0) {
            memset(&s_pend[slot], 0, sizeof(s_pend[slot]));
            strlcpy(s_pend[slot].name, name, sizeof(s_pend[slot].name));
            memcpy(s_pend[slot].pk, pk, 32);
            memcpy(s_pend[slot].xpk, xpk, 32);
            s_pend[slot].xst = sig ? WHM_XS_SIGNED : WHM_XS_UNSIGNED;
            s_pend[slot].first = s_pend[slot].last = now;
            s_pend[slot].heard = 1;
            rc = WHM_PI_PEND_NEW;
        }
    } else {
        rc = WHM_PI_PEND_SEEN;               /* another task added it */
    }
    portEXIT_CRITICAL(&s_pmux);
    return rc;
}

static bool is_hex(const char *s, size_t n)
{
    if (strlen(s) != n) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

/* (rc9) it prints what happened itself, then 'tail' and a newline: a
   message buffer under the console verb cost a 4 KB console task the stack
   its margin needed (tools/gates/stackcheck.py) */
#define SAY(...) do { printf(__VA_ARGS__); printf("%s\n", tail); } while (0)
int whm_pin_approve(const char *name, const char *key, bool replace,
                    uint8_t pk_out[32], const char *tail)
{
    if (!tail) tail = "";
    if (!whm_id_ready()) {
        SAY("keys: the identity is not loaded yet (booting)");
        return -1;
    }
    if (!name || !name_ok(name)) {
        SAY("keys: '%.20s' is not a name a pin can have (1-15 "
                 "printable characters, no comma)", name ? name : "");
        return -1;
    }
    uint8_t pk[32], xpk[32];
    bool have_pk = false, carry_x = false;
    if (key && key[0] && is_hex(key, 64)) {
        hexr(key, pk, 32);
        have_pk = true;
    } else if (key && key[0] && !is_hex(key, 16)) {
        SAY("keys: '%.20s' is neither a fingerprint (16 hex "
                 "digits) nor a key (64)", key);
        return -1;
    }
    /* the pending identity it names: by key, by fingerprint, or the one */
    int found = 0;
    portENTER_CRITICAL(&s_pmux);
    for (int q = 0; q < WHM_PEND_MAX; q++) {
        if (!s_pend[q].name[0] || strncmp(s_pend[q].name, name, 16)) continue;
        char fp[17];
        hexw(s_pend[q].pk, 8, fp);
        bool match = have_pk ? !memcmp(s_pend[q].pk, pk, 32)
                   : key && key[0] ? !strncasecmp(fp, key, 16) : true;
        if (!match) continue;
        found++;
        if (!have_pk || !memcmp(s_pend[q].pk, pk, 32)) {
            memcpy(pk, s_pend[q].pk, 32);
            /* an exchange key comes along only if a signed IDENT gave it */
            carry_x = s_pend[q].xst == WHM_XS_SIGNED;
            if (carry_x) memcpy(xpk, s_pend[q].xpk, 32);
        }
    }
    portEXIT_CRITICAL(&s_pmux);
    if (!have_pk) {
        if (found == 0) {
            SAY("keys: no identity heard for '%s'%s%s - wait for "
                     "its IDENT (up to 15 s), or give its whole key ('keys' on "
                     "that panel prints it)", name, key && key[0] ? " with fp " : "",
                     key && key[0] ? key : "");
            return -1;
        }
        if (found > 1) {
            SAY("keys: %d identities heard for '%s' - say which: "
                     "'keys approve %s <fp>' (compare with 'keys' on %s itself)",
                     found, name, name, name);
            return -1;
        }
        have_pk = true;
    }
    if (!memcmp(pk, s_pk, 32)) {
        SAY("keys: that is this panel's own key");
        return -1;
    }
    char fp[17];
    whm_id_fp(pk, fp);
    pmx_take();
    portENTER_CRITICAL(&s_pmux);
    int i = pin_find(name);
    bool same = i >= 0 && !memcmp(s_pin[i].pk, pk, 32);
    bool other = i >= 0 && !same;
    bool full = i < 0 && s_npin >= WHM_PIN_MAX;
    char ofp[17] = "";
    if (other) hexw(s_pin[i].pk, 8, ofp);
    /* (B-8) another approved name on the same hashed key */
    bool clash = false;
    char ka[16], kb[16];
    nv_key(ka, 0, name);
    for (int j = 0; j < s_npin && i < 0; j++) {
        nv_key(kb, 0, s_pin[j].name);
        clash |= !strcmp(ka, kb);
    }
    portEXIT_CRITICAL(&s_pmux);
    int rc = 0;
    if (same) {
        if (carry_x) {                      /* its signed exchange key too */
            pmx_give();
            pin_set_x(name, pk, xpk);
            pmx_take();
        }
        SAY("keys: %s is approved already (fp %s)", name, fp);
        rc = 1;
    } else if (other && !replace) {
        SAY("keys: %s is approved with another key (fp %s) - "
                 "'keys forget %s' first if it was re-keyed on purpose", name,
                 ofp, name);
        rc = -1;
    } else if (full) {
        SAY("keys: %d pins are approved, the most this panel "
                 "keeps - 'keys forget <name>' one first", WHM_PIN_MAX);
        rc = -1;
    } else if (clash) {
        SAY("keys: '%s' would be stored on another approved "
                 "name's key - rename one of the panels", name);
        rc = -1;
    } else {
        char k[16];
        nv_key(k, 0, name);
        sv32(k, pk);
        nv_key(k, 1, name);
        if (carry_x) sv32(k, xpk);
        else whm_settings_erase(k);
        rc8_copy(0, name, pk);              /* what rc8 reads, if it can */
        rc8_copy(1, name, carry_x ? xpk : NULL);
        portENTER_CRITICAL(&s_pmux);
        int j = pin_find(name);
        if (j < 0 && s_npin < WHM_PIN_MAX) j = s_npin++;
        if (j >= 0) {
            memset(&s_pin[j], 0, sizeof(s_pin[j]));
            strlcpy(s_pin[j].name, name, sizeof(s_pin[j].name));
            memcpy(s_pin[j].pk, pk, 32);
            if (carry_x) {
                memcpy(s_pin[j].xpk, xpk, 32);
                s_pin[j].x = s_pin[j].xs = true;
            }
        }
        for (int q = 0; q < WHM_PEND_MAX; q++)       /* not pending now */
            if (s_pend[q].name[0] && !strncmp(s_pend[q].name, name, 16))
                s_pend[q].name[0] = 0;
        portEXIT_CRITICAL(&s_pmux);
        reg_save();
        if (other)
            SAY("keys: %s re-approved - fp %s replaces %s%s", name,
                     fp, ofp, carry_x ? "" : " (its exchange key comes with "
                     "its next signed IDENT)");
        else
            SAY("keys: %s approved (fp %s)%s", name, fp,
                     carry_x ? "" : " - its exchange key comes with its next "
                     "signed IDENT (rc9)");
    }
    pmx_give();
    if (pk_out) memcpy(pk_out, pk, 32);
    return rc;
}
#undef SAY

int whm_pin_forget(const char *name)
{
    if (!name || !whm_id_ready()) return WHM_FORGOT_NONE;
    pmx_take();
    int was = WHM_FORGOT_NONE;
    portENTER_CRITICAL(&s_pmux);
    int i = pin_find(name);
    if (i >= 0) {
        crypto_wipe(&s_pin[i], sizeof(s_pin[i]));
        for (int j = i + 1; j < s_npin; j++) s_pin[j - 1] = s_pin[j];
        s_npin--;
        memset(&s_pin[s_npin], 0, sizeof(s_pin[s_npin]));
        was = WHM_FORGOT_APPROVED;
    }
    for (int q = 0; q < WHM_PEND_MAX; q++)
        if (s_pend[q].name[0] && !strncmp(s_pend[q].name, name, 16)) {
            s_pend[q].name[0] = 0;
            if (was == WHM_FORGOT_NONE) was = WHM_FORGOT_PENDING;
        }
    portEXIT_CRITICAL(&s_pmux);
    if (i >= 0) {
        char k[16];
        nv_key(k, 0, name);
        whm_settings_erase(k);
        nv_key(k, 1, name);
        whm_settings_erase(k);
        rc8_copy(0, name, NULL);           /* (after the list lost it: */
        rc8_copy(1, name, NULL);           /*  shared keys stay as they are) */
        reg_save();
    }
    pmx_give();
    return was;
}

int whm_pin_snapshot(whm_pin_info_t *out, int max)
{
    portENTER_CRITICAL(&s_pmux);
    int n = 0;
    for (int i = 0; i < s_npin && n < max; i++, n++) {
        memcpy(out[n].name, s_pin[i].name, 16);
        memcpy(out[n].pk, s_pin[i].pk, 32);
        out[n].x = s_pin[i].x;
        out[n].xs = s_pin[i].xs;
    }
    portEXIT_CRITICAL(&s_pmux);
    return n;
}
/* one entry at a time, by index (the console's 4 KB stacks: no arrays) */
bool whm_pin_at(int i, whm_pin_info_t *o)
{
    portENTER_CRITICAL(&s_pmux);
    bool ok = i >= 0 && i < s_npin;
    if (ok) {
        memcpy(o->name, s_pin[i].name, 16);
        memcpy(o->pk, s_pin[i].pk, 32);
        o->x = s_pin[i].x;
        o->xs = s_pin[i].xs;
    }
    portEXIT_CRITICAL(&s_pmux);
    return ok;
}
bool whm_pend_at(int i, whm_pend_info_t *o)    /* the i-th live one */
{
    int64_t now = esp_timer_get_time();
    bool ok = false;
    portENTER_CRITICAL(&s_pmux);
    for (int q = 0, k = 0; q < WHM_PEND_MAX && !ok; q++) {
        if (!s_pend[q].name[0] || now - s_pend[q].last >= PEND_TTL_US) continue;
        if (k++ != i) continue;
        memcpy(o->name, s_pend[q].name, 16);
        memcpy(o->pk, s_pend[q].pk, 32);
        o->xst = s_pend[q].xst;
        o->heard = s_pend[q].heard;
        o->first_us = s_pend[q].first;
        o->last_us = s_pend[q].last;
        ok = true;
    }
    portEXIT_CRITICAL(&s_pmux);
    return ok;
}
int whm_pend_count(void)
{
    int64_t now = esp_timer_get_time();
    int n = 0;
    portENTER_CRITICAL(&s_pmux);
    for (int q = 0; q < WHM_PEND_MAX; q++)
        n += s_pend[q].name[0] && now - s_pend[q].last < PEND_TTL_US;
    portEXIT_CRITICAL(&s_pmux);
    return n;
}
int whm_pend_snapshot(whm_pend_info_t *out, int max)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pmux);
    int n = 0;
    for (int q = 0; q < WHM_PEND_MAX && n < max; q++) {
        if (!s_pend[q].name[0] || now - s_pend[q].last >= PEND_TTL_US) continue;
        memcpy(out[n].name, s_pend[q].name, 16);
        memcpy(out[n].pk, s_pend[q].pk, 32);
        out[n].xst = s_pend[q].xst;
        out[n].heard = s_pend[q].heard;
        out[n].first_us = s_pend[q].first;
        out[n].last_us = s_pend[q].last;
        n++;
    }
    portEXIT_CRITICAL(&s_pmux);
    return n;
}

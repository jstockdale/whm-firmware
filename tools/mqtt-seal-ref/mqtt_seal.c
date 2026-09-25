/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 * See mqtt_seal.h and MQTT-SEAL-BRIEF.md.
 */
#include "mqtt_seal.h"
#include "monocypher.h"
#include <string.h>
#include <stdio.h>

/* ---- little-endian writers (wire is LE regardless of host) ---- */
static void w16(uint8_t *p, uint16_t v){ p[0]=v; p[1]=v>>8; }
static void w64(uint8_t *p, uint64_t v){ for(int i=0;i<8;i++) p[i]=(uint8_t)(v>>(8*i)); }
static uint64_t r64(const uint8_t *p){ uint64_t v=0; for(int i=7;i>=0;i--) v=(v<<8)|p[i]; return v; }

static int hdr_build(uint8_t out[MQS_HDR_LEN], uint8_t kind,
                     const char *dev_id, uint64_t ctr, uint64_t ts)
{
    size_t dl = strlen(dev_id);
    if (dl > MQS_DEVID_LEN) return -1;
    memcpy(out, MQS_MAGIC, 4);
    out[4] = kind; out[5] = 0;
    memset(out + 6, 0, MQS_DEVID_LEN);
    memcpy(out + 6, dev_id, dl);
    w64(out + 22, ctr);
    w64(out + 30, ts);
    out[38] = out[39] = 0;
    return 0;
}

/* ---- the ONE byte-string every auth covers (brief S3, D1):
        len16(topic) || topic || header || body ------------------- */
static void auth_hash(uint8_t tag16[16], const uint8_t key[32],
                      const char *topic,
                      const uint8_t *hdr, const uint8_t *body,
                      size_t body_len)
{
    crypto_blake2b_ctx c;
    crypto_blake2b_keyed_init(&c, 16, key, 32);
    uint8_t tl[2]; uint16_t tlen = (uint16_t)strlen(topic);
    w16(tl, tlen);
    crypto_blake2b_update(&c, tl, 2);
    crypto_blake2b_update(&c, (const uint8_t *)topic, tlen);
    crypto_blake2b_update(&c, hdr, MQS_HDR_LEN);
    crypto_blake2b_update(&c, body, body_len);
    crypto_blake2b_final(&c, tag16);
}
/* For signatures the message must be contiguous - assemble into a
 * caller buffer. Returns total length or 0 if it will not fit.   */
static size_t auth_bytes(uint8_t *scratch, size_t cap,
                         const char *topic, const uint8_t *hdr,
                         const uint8_t *body, size_t body_len)
{
    uint16_t tlen = (uint16_t)strlen(topic);
    size_t need = 2 + tlen + MQS_HDR_LEN + body_len;
    if (need > cap) return 0;
    w16(scratch, tlen);
    memcpy(scratch + 2, topic, tlen);
    memcpy(scratch + 2 + tlen, hdr, MQS_HDR_LEN);
    memcpy(scratch + 2 + tlen + MQS_HDR_LEN, body, body_len);
    return need;
}

int mqs_seal_telemetry(uint8_t *out, size_t cap, const char *topic,
                       const char *dev_id, uint64_t ctr,
                       uint64_t ts_ms, const uint8_t *body,
                       size_t body_len, const uint8_t key[32])
{
    if (cap < MQS_HDR_LEN + body_len + MQS_TAG_LEN) return MQS_E_SPACE;
    if (hdr_build(out, MQS_KIND_TELEM, dev_id, ctr, ts_ms))
        return MQS_E_KIND;
    memcpy(out + MQS_HDR_LEN, body, body_len);
    auth_hash(out + MQS_HDR_LEN + body_len, key, topic, out,
              body, body_len);
    return (int)(MQS_HDR_LEN + body_len + MQS_TAG_LEN);
}

int mqs_seal_control(uint8_t *out, size_t cap, const char *topic,
                     const char *dev_id, uint64_t ctr,
                     uint64_t ts_ms, const uint8_t *body,
                     size_t body_len, const uint8_t ed_sk[64])
{
    if (cap < MQS_HDR_LEN + body_len + MQS_SIG_LEN) return MQS_E_SPACE;
    if (hdr_build(out, MQS_KIND_CTRL, dev_id, ctr, ts_ms))
        return MQS_E_KIND;
    memcpy(out + MQS_HDR_LEN, body, body_len);
    uint8_t scratch[2048];
    size_t mlen = auth_bytes(scratch, sizeof scratch, topic, out,
                             body, body_len);
    if (!mlen) return MQS_E_SPACE;
    crypto_eddsa_sign(out + MQS_HDR_LEN + body_len, ed_sk,
                      scratch, mlen);
    return (int)(MQS_HDR_LEN + body_len + MQS_SIG_LEN);
}

mqs_rc mqs_verify(const uint8_t *buf, size_t len, const char *topic,
                  const uint8_t key32[32], const uint8_t ed_pk[32],
                  uint64_t now_ms, mqs_replay *rp, mqs_policy *pol,
                  mqs_hdr *h, const uint8_t **body,
                  size_t *body_len)
{
    /* -- unauthenticated input: the grace/strict gate (fleet law) */
    bool framed = len >= MQS_HDR_LEN &&
                  memcmp(buf, MQS_MAGIC, 4) == 0;
    if (!framed) {
        if (pol->strict) return MQS_E_UNSEAL;
        if ((pol->grace_warns++ % (pol->grace_warn_every ?
                                   pol->grace_warn_every : 64)) == 0)
            fprintf(stderr, "SEAL: unauthenticated msg on '%s' "
                    "honored (grace)\n", topic);
        h->kind = 0; h->dev_id[0] = 0; h->ctr = h->ts_ms = 0;
        *body = buf; *body_len = len;
        return MQS_OK_GRACE;
    }
    uint8_t kind = buf[4];
    size_t alen = kind == MQS_KIND_TELEM ? MQS_TAG_LEN :
                  kind == MQS_KIND_CTRL  ? MQS_SIG_LEN : 0;
    if (!alen) return MQS_E_KIND;
    if (len < MQS_HDR_LEN + alen) return MQS_E_SHORT;

    h->kind = kind; h->flags = buf[5];
    memcpy(h->dev_id, buf + 6, MQS_DEVID_LEN);
    h->dev_id[MQS_DEVID_LEN] = 0;
    h->ctr = r64(buf + 22); h->ts_ms = r64(buf + 30);
    *body = buf + MQS_HDR_LEN;
    *body_len = len - MQS_HDR_LEN - alen;
    const uint8_t *auth = buf + len - alen;

    /* -- auth first; a bad tag/sig is ALWAYS fatal (fleet law) --- */
    if (kind == MQS_KIND_TELEM) {
        if (!key32) return pol->strict ? MQS_E_NOKEY : MQS_OK_GRACE;
        uint8_t t[16];
        auth_hash(t, key32, topic, buf, *body, *body_len);
        if (crypto_verify16(auth, t) != 0) {
            fprintf(stderr, "SEAL: BAD TAG from %s on '%s' - "
                    "DROPPED\n", h->dev_id, topic);
            return MQS_E_BADTAG;
        }
    } else {
        if (!ed_pk) return pol->strict ? MQS_E_NOKEY : MQS_OK_GRACE;
        uint8_t scratch[2048];
        size_t mlen = auth_bytes(scratch, sizeof scratch, topic,
                                 buf, *body, *body_len);
        if (!mlen) return MQS_E_SPACE;
        if (crypto_eddsa_check(auth, ed_pk, scratch, mlen) != 0) {
            fprintf(stderr, "SEAL: BAD SIGNATURE from %s on '%s' - "
                    "DROPPED\n", h->dev_id, topic);
            return MQS_E_BADSIG;
        }
    }
    /* -- replay: counter is primary (brief D2) ------------------- */
    if (rp) {
        if (h->ctr == rp->high_water && h->ctr != 0)
            return MQS_OK_DUP;        /* QoS echo: silent by law   */
        if (h->ctr <= rp->high_water) {
            fprintf(stderr, "SEAL: REPLAY ctr %llu <= %llu from %s "
                    "- DROPPED\n", (unsigned long long)h->ctr,
                    (unsigned long long)rp->high_water, h->dev_id);
            return MQS_E_REPLAY;
        }
    }
    /* -- freshness: timestamp secondary -------------------------- */
    if (pol->ts_window_ms) {
        uint64_t d = now_ms > h->ts_ms ? now_ms - h->ts_ms
                                       : h->ts_ms - now_ms;
        if (d > pol->ts_window_ms) {
            fprintf(stderr, "SEAL: STALE ts (|dt|=%llums) from %s - "
                    "DROPPED\n", (unsigned long long)d, h->dev_id);
            return MQS_E_STALE;
        }
    }
    if (rp) rp->high_water = h->ctr;   /* adopt only after ALL gates */
    return MQS_OK;
}

/* ---- labeled KEYWRAP (brief S4.B) ------------------------------ */
static void kwrap_kdf(uint8_t kp[32], const uint8_t my_xsk[32],
                      const uint8_t their_xpk[32],
                      const char *dev_id)
{
    uint8_t shared[32];
    crypto_x25519(shared, my_xsk, their_xpk);
    crypto_blake2b_ctx c;
    crypto_blake2b_keyed_init(&c, 32, shared, 32);
    static const char lbl[] = "mqtt-kwrap-v1";
    crypto_blake2b_update(&c, (const uint8_t *)lbl, sizeof lbl - 1);
    crypto_blake2b_update(&c, (const uint8_t *)dev_id,
                          strlen(dev_id));
    crypto_blake2b_final(&c, kp);
    crypto_wipe(shared, 32);
}
void mqs_kwrap_make(uint8_t ct[32], uint8_t mac[16],
                    const uint8_t nonce[24],
                    const uint8_t my_xsk[32],
                    const uint8_t their_xpk[32],
                    const char *dev_id,
                    const uint8_t telemetry_key[32])
{
    uint8_t kp[32];
    kwrap_kdf(kp, my_xsk, their_xpk, dev_id);
    crypto_aead_lock(ct, mac, kp, nonce, NULL, 0,
                     telemetry_key, 32);
    crypto_wipe(kp, 32);
}
bool mqs_kwrap_open(uint8_t key_out[32], const uint8_t ct[32],
                    const uint8_t mac[16], const uint8_t nonce[24],
                    const uint8_t my_xsk[32],
                    const uint8_t their_xpk[32],
                    const char *dev_id)
{
    uint8_t kp[32];
    kwrap_kdf(kp, my_xsk, their_xpk, dev_id);
    int r = crypto_aead_unlock(key_out, mac, kp, nonce, NULL, 0,
                               ct, 32);
    crypto_wipe(kp, 32);
    return r == 0;
}

const char *mqs_rc_str(mqs_rc rc)
{
    switch (rc) {
    case MQS_OK:        return "OK";
    case MQS_OK_DUP:    return "OK-DUP";
    case MQS_OK_GRACE:  return "OK-GRACE";
    case MQS_E_SHORT:   return "SHORT";
    case MQS_E_MAGIC:   return "MAGIC";
    case MQS_E_KIND:    return "KIND";
    case MQS_E_BADTAG:  return "BAD-TAG";
    case MQS_E_BADSIG:  return "BAD-SIG";
    case MQS_E_REPLAY:  return "REPLAY";
    case MQS_E_STALE:   return "STALE";
    case MQS_E_NOKEY:   return "NO-KEY";
    case MQS_E_UNSEAL:  return "UNSEALED";
    case MQS_E_SPACE:   return "SPACE";
    }
    return "?";
}

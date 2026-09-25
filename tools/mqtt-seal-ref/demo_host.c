/* SPDX-License-Identifier: MIT
 * (c) 2026 John Stockdale - end-to-end demo of the WMS1 envelope.
 * Exercises every guarantee the brief claims. Exit 0 only if every
 * expectation holds; each line names the property proven.
 */
#include "mqtt_seal.h"
#include "monocypher.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int g_fail;
#define EXPECT(cond, name) do { \
    if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s\n", name); g_fail++; } } while (0)

static void rnd(uint8_t *b, size_t n)
{
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(b, 1, n, f) != n) { perror("urandom"); exit(2); }
    fclose(f);
}

int main(void)
{
    /* -- identities: device + control service (crypto_id model) - */
    uint8_t seed[32], dev_sk[64], dev_pk[32];
    rnd(seed, 32); crypto_eddsa_key_pair(dev_sk, dev_pk, seed);
    uint8_t dev_xsk[32], dev_xpk[32], svc_xsk[32], svc_xpk[32];
    rnd(dev_xsk, 32); crypto_x25519_public_key(dev_xpk, dev_xsk);
    rnd(svc_xsk, 32); crypto_x25519_public_key(svc_xpk, svc_xsk);

    /* -- provisioning: labeled KEYWRAP round-trip (brief S4.B) -- */
    uint8_t tkey[32], nonce[24], ct[32], mac[16], got[32];
    rnd(tkey, 32); rnd(nonce, 24);
    mqs_kwrap_make(ct, mac, nonce, svc_xsk, dev_xpk, "unit-7", tkey);
    EXPECT(mqs_kwrap_open(got, ct, mac, nonce, dev_xsk, svc_xpk,
                          "unit-7") && !memcmp(got, tkey, 32),
           "keywrap round-trip (labeled KDF)");
    uint8_t evil_xsk[32]; rnd(evil_xsk, 32);
    EXPECT(!mqs_kwrap_open(got, ct, mac, nonce, evil_xsk, svc_xpk,
                           "unit-7"),
           "keywrap rejects wrong recipient key");
    EXPECT(!mqs_kwrap_open(got, ct, mac, nonce, dev_xsk, svc_xpk,
                           "unit-8"),
           "keywrap label binds dev_id (cross-device wrap fails)");

    mqs_policy pol = { .strict = true, .ts_window_ms = 120000,
                       .grace_warn_every = 64 };
    mqs_replay rp_t = {0}, rp_c = {0};
    mqs_hdr h; const uint8_t *bd; size_t bl;
    uint8_t buf[512], buf2[512];
    uint64_t now = 1700000000000ULL;

    /* -- telemetry plane ---------------------------------------- */
    const char *T = "fleet/unit-7/telemetry";
    int n = mqs_seal_telemetry(buf, sizeof buf, T, "unit-7",
                               1, now, (const uint8_t *)"temp=21.4",
                               9, tkey);
    EXPECT(n > 0 && mqs_verify(buf, n, T, tkey, NULL, now, &rp_t,
                               &pol, &h, &bd, &bl) == MQS_OK &&
           bl == 9 && !memcmp(bd, "temp=21.4", 9),
           "telemetry seal+verify");
    EXPECT(mqs_verify(buf, n, T, tkey, NULL, now, &rp_t, &pol,
                      &h, &bd, &bl) == MQS_OK_DUP,
           "QoS echo of same ctr is silent OK-DUP");
    memcpy(buf2, buf, n); buf2[MQS_HDR_LEN + 2] ^= 1;
    EXPECT(mqs_verify(buf2, n, T, tkey, NULL, now, &rp_t, &pol,
                      &h, &bd, &bl) == MQS_E_BADTAG,
           "tampered body is FATAL (bad tag)");
    EXPECT(mqs_verify(buf, n, "fleet/unit-9/telemetry", tkey, NULL,
                      now, &rp_t, &pol, &h, &bd, &bl)
           == MQS_E_BADTAG,
           "cross-topic republish is FATAL (topic bound)");
    n = mqs_seal_telemetry(buf, sizeof buf, T, "unit-7", 1, now,
                           (const uint8_t *)"x", 1, tkey);
    /* fresh message, old counter */
    mqs_replay rp_hi = { .high_water = 5 };
    EXPECT(mqs_verify(buf, n, T, tkey, NULL, now, &rp_hi, &pol,
                      &h, &bd, &bl) == MQS_E_REPLAY,
           "counter replay is FATAL");

    /* -- control plane ------------------------------------------ */
    const char *C = "fleet/unit-7/cmd";
    n = mqs_seal_control(buf, sizeof buf, C, "svc", 10, now,
                         (const uint8_t *)"walk left", 9, dev_sk);
    EXPECT(n > 0 && mqs_verify(buf, n, C, NULL, dev_pk, now, &rp_c,
                               &pol, &h, &bd, &bl) == MQS_OK,
           "control sign+verify (pinned pk)");
    uint8_t other_pk[32], other_sk[64];
    rnd(seed, 32); crypto_eddsa_key_pair(other_sk, other_pk, seed);
    mqs_replay rp_c2 = {0};
    EXPECT(mqs_verify(buf, n, C, NULL, other_pk, now, &rp_c2, &pol,
                      &h, &bd, &bl) == MQS_E_BADSIG,
           "wrong identity is FATAL (bad signature)");
    n = mqs_seal_control(buf, sizeof buf, C, "svc", 11,
                         now - 600000, (const uint8_t *)"reboot",
                         6, dev_sk);
    EXPECT(mqs_verify(buf, n, C, NULL, dev_pk, now, &rp_c, &pol,
                      &h, &bd, &bl) == MQS_E_STALE,
           "stale timestamp is rejected (retained-cmd hazard)");
    EXPECT(rp_c.high_water == 10,
           "failed gates never advance the high-water mark");

    /* -- grace/strict policy ------------------------------------ */
    pol.strict = false;
    EXPECT(mqs_verify((const uint8_t *)"raw", 3, T, tkey, NULL, now,
                      NULL, &pol, &h, &bd, &bl) == MQS_OK_GRACE,
           "grace honors unauthenticated (loudly)");
    pol.strict = true;
    EXPECT(mqs_verify((const uint8_t *)"raw", 3, T, tkey, NULL, now,
                      NULL, &pol, &h, &bd, &bl) == MQS_E_UNSEAL,
           "strict drops unauthenticated");

    printf(g_fail ? "\nDEMO: %d FAILURE(S)\n" : "\nDEMO: ALL PASS\n",
           g_fail);
    return g_fail ? 1 : 0;
}

/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 *
 * mqtt_seal - authenticated envelope v1 ("WMS1") for MQTT control
 * and telemetry planes over untrusted brokers. Descended from the
 * WHM fleet SEAL (proven on ESP32-S3 silicon); adapted per the
 * accompanying MQTT-SEAL-BRIEF.md: topic-bound auth, per-device
 * keys, counter+timestamp freshness, grace/strict policy, and an
 * encrypt-later flag already in the wire format.
 *
 * Depends only on Monocypher (vendored, CC0/BSD-2). C99, no OS
 * assumptions - runs on MCU and host alike.
 */
#ifndef MQTT_SEAL_H
#define MQTT_SEAL_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MQS_MAGIC        "WMS1"
#define MQS_HDR_LEN      40
#define MQS_TAG_LEN      16
#define MQS_SIG_LEN      64
#define MQS_DEVID_LEN    16
#define MQS_KIND_TELEM   1     /* MAC'd  */
#define MQS_KIND_CTRL    2     /* signed */
#define MQS_FLAG_ENC     0x01  /* reserved: AEAD body (see brief S5) */

typedef enum {
    MQS_OK = 0,
    MQS_OK_DUP,          /* exact repeat of last ctr - QoS echo,
                            treat as delivered-already, silent   */
    MQS_OK_GRACE,        /* unauthenticated, honored under grace */
    MQS_E_SHORT   = -1,
    MQS_E_MAGIC   = -2,
    MQS_E_KIND    = -3,
    MQS_E_BADTAG  = -4,  /* ALWAYS fatal */
    MQS_E_BADSIG  = -5,  /* ALWAYS fatal */
    MQS_E_REPLAY  = -6,  /* ctr <= high-water (and != last)      */
    MQS_E_STALE   = -7,  /* |now - ts| beyond window             */
    MQS_E_NOKEY   = -8,  /* strict mode, no key/pin for dev      */
    MQS_E_UNSEAL  = -9,  /* strict mode, unauthenticated input   */
    MQS_E_SPACE   = -10,
} mqs_rc;

typedef struct {                 /* parsed header, host order */
    uint8_t  kind, flags;
    char     dev_id[MQS_DEVID_LEN + 1];
    uint64_t ctr, ts_ms;
} mqs_hdr;

/* Per-peer replay/freshness state. Persist high_water somewhere
 * wear-aware on MCU; zero-init = accept any first ctr >= 1. */
typedef struct {
    uint64_t high_water;
} mqs_replay;

typedef struct {
    bool     strict;             /* grace vs enforce              */
    uint64_t ts_window_ms;       /* 0 = disable timestamp check   */
    uint32_t grace_warn_every;   /* rate-limit unsigned warnings  */
    uint32_t grace_warns;        /* internal counter              */
} mqs_policy;

/* ---------- sealing (sender side) -------------------------------- */
/* Telemetry: out = header || body || tag16. Returns bytes or <0.  */
int  mqs_seal_telemetry(uint8_t *out, size_t cap,
                        const char *topic,
                        const char dev_id[/*<=16*/],
                        uint64_t ctr, uint64_t ts_ms,
                        const uint8_t *body, size_t body_len,
                        const uint8_t key[32]);
/* Control: out = header || body || sig64 (Ed25519 secret key 64B
 * in Monocypher layout, from crypto_eddsa_key_pair).             */
int  mqs_seal_control(uint8_t *out, size_t cap,
                      const char *topic,
                      const char dev_id[/*<=16*/],
                      uint64_t ctr, uint64_t ts_ms,
                      const uint8_t *body, size_t body_len,
                      const uint8_t ed_sk[64]);

/* ---------- verification (receiver side) ------------------------- */
/* Parses header into *h, points *body / *body_len into buf, checks
 * auth against topic+header+body, then replay ctr, then ts.
 * key32: telemetry MAC key for this dev (NULL = none held).
 * ed_pk: pinned Ed25519 pk for this dev  (NULL = none pinned).
 * On MQS_OK/MQS_OK_DUP the replay high_water is updated/held.    */
mqs_rc mqs_verify(const uint8_t *buf, size_t len,
                  const char *topic,
                  const uint8_t key32[32],  const uint8_t ed_pk[32],
                  uint64_t now_ms,
                  mqs_replay *rp, mqs_policy *pol,
                  mqs_hdr *h,
                  const uint8_t **body, size_t *body_len);

/* ---------- key provisioning: labeled KEYWRAP -------------------- */
/* kp = BLAKE2b-keyed(key = X25519(shared), msg = "mqtt-kwrap-v1"
 * || dev_id) - the labeled-KDF form of the fleet ceremony (brief
 * S4.B). Wrap: nonce24 fresh-random by caller; ct32+mac16 out.   */
void mqs_kwrap_make(uint8_t ct[32], uint8_t mac[16],
                    const uint8_t nonce[24],
                    const uint8_t my_xsk[32],
                    const uint8_t their_xpk[32],
                    const char dev_id[/*<=16*/],
                    const uint8_t telemetry_key[32]);
/* Returns true + fills key_out on tag success. Temp-buffer +
 * compare-before-adopt is the CALLER's job (see brief S1).       */
bool mqs_kwrap_open(uint8_t key_out[32],
                    const uint8_t ct[32], const uint8_t mac[16],
                    const uint8_t nonce[24],
                    const uint8_t my_xsk[32],
                    const uint8_t their_xpk[32],
                    const char dev_id[/*<=16*/]);

const char *mqs_rc_str(mqs_rc rc);

#ifdef __cplusplus
}
#endif
#endif /* MQTT_SEAL_H */

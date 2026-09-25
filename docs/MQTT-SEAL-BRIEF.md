# Securing an MQTT control + telemetry plane – handover brief
From: the WHM fleet project (John Stockdale). To: the agent building
the new MQTT-based system. 2026-09-25, r1.

You are receiving a PROVEN-ON-SILICON authentication architecture
(months in the field on an ESP32-S3 fleet), the verbatim fleet
sources for provenance, and a fresh host-compiled reference
implementation adapted to your transport. Read this brief top to
bottom before touching the code.

────────────────────────────────────────────────────────────────────
0. The one insight everything else hangs on
────────────────────────────────────────────────────────────────────
Your devices talk through an MQTT BROKER over the internet. The
broker is a PARTY, not a wire: it sees every payload, stores
retained messages, redelivers at QoS, and can – if compromised or
malicious – replay, reorder, drop, cross-post between topics, and
inject. TLS to the broker authenticates the PIPE. It does not
authenticate MESSAGES.

Therefore: application-layer signing is the security boundary.
TLS remains recommended as a belt (transport privacy + broker
authentication), but nothing in your threat analysis may assume it.
Every guarantee below holds with a fully hostile broker.

────────────────────────────────────────────────────────────────────
1. What you are inheriting (the shape that survived the field)
────────────────────────────────────────────────────────────────────
Two planes, two primitives – keep this split:

- CONTROL PLANE (commands that make devices DO things): per-device
  Ed25519 identities, every message individually signed, verifier
  requires a PINNED public key (TOFU or provisioned), per-sender
  replay counter + timestamp window. Origin proof + freshness where
  arbitrary actions execute.
- TELEMETRY PLANE (state, sensors, high rate): per-device 32-byte
  MAC key, 16-byte BLAKE2b keyed-MAC trailer. Cheap (one hash),
  constant 16-byte overhead, verifiable at line rate.

Field-proven policies you should copy verbatim:
- BAD TAG / BAD SIGNATURE is ALWAYS fatal, in every mode.
- Grace/strict switch: ship with unsigned-honored-loudly (rate-
  limited warning) for bring-up; one persisted flag flips the whole
  system to enforcement. Never let grace be silent.
- Duplicate-of-last is silent, real replays are loud: if you send
  redundant copies (we sent ×3 on lossy UDP; over MQTT/TCP you
  will NOT – drop the redundancy), the verifier treats an exact
  repeat of the last-accepted counter as expected noise and
  anything else as an attack worth a log line with a name.
- Named log strings ("SEAL: BAD TAG on X - DROPPED") – your future
  self debugs from these.
- Temp-buffer key adoption: never unwrap a new key over the live
  one (another thread reads it mid-verify); unlock into a temp,
  compare-before-adopt so re-broadcasts are silent.
- ESP-target lesson (crypto_id.c header, 0.55.1): flash/NVS writes
  from arbitrary task contexts can violate cache/stack constraints
  – route persistence through one dedicated context.

────────────────────────────────────────────────────────────────────
2. What MUST change for internet MQTT (the deltas)
────────────────────────────────────────────────────────────────────
D1. BIND THE TOPIC. On our LAN, message type lived inside the
    struct. On MQTT the topic is routing metadata the broker
    controls – a valid sealed payload republished on a DIFFERENT
    topic must fail. The reference therefore feeds
    `len16(topic) || topic` into every MAC and signature, ahead of
    the header. Cross-topic replay dies at the tag. Non-negotiable.

D2. CLOCK. Our command freshness used shared WiFi TSF (±10 s).
    Internet devices have no shared beacon clock. The reference
    uses BOTH: a strictly-monotonic per-device counter (primary –
    immune to clock trouble; persist the high-water mark wear-
    aware) AND a signed unix-ms timestamp with a configurable
    window (default ±120 s, assumes NTP; widen or disable per your
    fleet's reality – the counter still protects you).

D3. GROUP KEY → PER-DEVICE KEYS. Our telemetry used one fleet
    group key: fine on a closed LAN, wrong on the internet (any
    device forges as any device; no revocation). The reference
    keys telemetry PER DEVICE. Derive from a fleet root if you
    like (`key = KDF(root, dev_id)` server-side), but the device
    holds only its own.

D4. RETAINED + QoS ARE BUILT-IN REPLAY MACHINERY. Rules:
    - Control topics: NEVER retained. A retained command is a
      standing replay. The counter/timestamp will reject it, but
      don't create the hazard.
    - Telemetry retained: acceptable if consumers treat it as
      "stale-but-authentic" using the signed ts.
    - QoS redelivery: the duplicate-of-last-silent rule absorbs it.

D5. NO ×N REDUNDANCY. TCP delivers; send once.

D6. IDENT BROADCAST → PROVISIONING. Our devices shouted IDENTs on
    a shared segment and TOFU-pinned each other. Over the internet,
    provision explicitly (three workable options, §4).

────────────────────────────────────────────────────────────────────
3. Wire format v1 (implemented in ref/mqtt_seal.{h,c})
────────────────────────────────────────────────────────────────────
All little-endian. Envelope = HEADER || BODY || AUTH.

HEADER (40 bytes):
  magic   "WMS1"        4
  kind    u8            1   1=telemetry(MAC) 2=control(signature)
  flags   u8            1   bit0 reserved for ENC (see §5)
  dev_id  char[16]     16   NUL-padded sender identity
  ctr     u64           8   strictly monotonic per (dev, direction)
  ts_ms   u64           8   sender unix-ms
  rsv     u16           2

AUTH:
  kind=1: tag[16]  = BLAKE2b-keyed(key=devkey32,
                       msg = len16(topic)||topic||header||body)
  kind=2: sig[64]  = Ed25519(devkey) over the same byte string.

Verifier order (both kinds): magic/kind/len → topic+header+body
reconstructed → tag/sig (FATAL on mismatch, always) → ctr vs
per-device high-water (equal-to-last = silent dup; less = REPLAY;
adopt on success) → |now − ts_ms| ≤ window (STALE if exceeded;
window=0 disables). Unsigned/unMAC'd input: grace warns 1-in-N and
accepts; strict drops loudly.

Sizes: telemetry overhead 56 B/message; control 104 B. Both trivial
against MQTT+TCP framing.

────────────────────────────────────────────────────────────────────
4. Key provisioning – three options, one recommended
────────────────────────────────────────────────────────────────────
A (recommended for manufactured fleets): device mints its Ed25519 +
  X25519 keypairs ON DEVICE at first boot (never leaves flash;
  crypto_id.c is your template incl. hex-in-NVS persistence and the
  fingerprint helper). A claim flow (QR/serial/first-connect over
  TLS) registers dev_id→pk with your control service. Service
  issues the telemetry MAC key via KEYWRAP (below) on
  `dev/<id>/keywrap`.

B (KEYWRAP over MQTT – our ceremony, ported): service holds each
  device's pinned X25519 xpk; to (re)key telemetry it publishes
  {nonce24, ct32, mac16} = XChaCha20-Poly1305 of the 32-byte key
  under kp = KDF(X25519(svc_xsk, dev_xpk), "mqtt-kwrap-v1"||dev_id).
  The KDF label is the fix for a debt we carry (our fleet used the
  raw DH output – works, but label your derivations; the reference
  implements the labeled form via keyed-BLAKE2b; HKDF-SHA256 per
  RFC 5869 is the by-the-book alternative and ships ready-made in
  the included wh_link_ref_crypto.h if you prefer citations).
  Device rule: temp-buffer unlock, compare-before-adopt, only
  accept wraps from the pinned service identity. Rotation = publish
  a new wrap; revocation = rotate everyone else.

C (TOFU): first-seen pk per dev_id is pinned; later mismatch is
  screamed and rejected, never re-pinned (crypto_id.c's model).
  Acceptable for a lab, thin for the open internet – an attacker
  who races first-contact wins the pin. Prefer A.

Server side: libsodium (ISC) is wire-compatible with Monocypher
for Ed25519 / X25519 / XChaCha20-Poly1305 / BLAKE2b – verify our
demo's vectors against it as your first integration test.

────────────────────────────────────────────────────────────────────
5. "Eventually we may encrypt" – already designed in
────────────────────────────────────────────────────────────────────
Set flags.bit0=ENC and the SAME envelope becomes AEAD:
  - body → ciphertext (same length), AUTH tag16 comes from
    XChaCha20-Poly1305 with a fresh random nonce[24] inserted
    between header and body; AAD = len16(topic)||topic||header.
  - XChaCha chosen deliberately: 24-byte random nonces are safe
    without any counter coordination – no nonce-reuse footgun
    across reboots/replicas. (ChaCha20-Poly1305 with ctr-derived
    96-bit nonces, as wh-link does, is equally sound if you enjoy
    bookkeeping.)
  - Control messages can be sign-then-encrypt (sig inside the
    AEAD) when command CONTENTS become sensitive; the outer tag
    still authenticates topic+header for routing-integrity.
Zero re-architecture later: verifiers already parse flags.

────────────────────────────────────────────────────────────────────
6. What's in this bundle
────────────────────────────────────────────────────────────────────
ref/            mqtt_seal.h/.c – the v1 envelope, both planes,
                replay ctx, grace/strict, KEYWRAP helpers (labeled
                KDF). MIT, (c) 2026 John Stockdale.
                demo_host.c + Makefile – end-to-end demo, COMPILED
                AND RUN as part of producing this bundle: seal,
                verify, tamper→fatal, replay→fatal, cross-topic→
                fatal, stale→fatal, keywrap round-trip, wrong-key.
                monocypher.c/.h – vendored (CC0-1.0 OR BSD-2).
fleet_provenance/
                SEAL.md – the two-layer spec of record (fleet +
                wh-link) with file:line citations.
                fleet_excerpts.c – the exact production seal core,
                keywrap tx/rx, and command verify, extracted
                verbatim with commit+line provenance headers.
                crypto_id.c/.h – identity + TOFU pin store,
                verbatim. NOTE: GPL-3.0 header, John's own
                copyright – he may relicense for your project;
                until he does, treat as reference-only and use
                ref/ (MIT) as your base.
                wh_link_ref_crypto.h – RFC-cited SHA-256/HMAC/
                HKDF/ChaCha/Poly/X25519 single-header (BSD-3
                intended), if you want by-the-book KDFs.

────────────────────────────────────────────────────────────────────
7. Do / Don't (the short card)
────────────────────────────────────────────────────────────────────
DO   bind the topic into every MAC/sig.        DON'T trust TLS as
DO   fatal on bad tag, no exceptions.                 end-to-end.
DO   per-device keys + pinned identities.      DON'T retain control
DO   counter primary, timestamp secondary.            messages.
DO   ship grace, flip strict on one switch.    DON'T reuse the LAN
DO   temp-buffer + compare on key adoption.          group-key model.
DO   name every rejection in the log.          DON'T invent nonce
DO   verify libsodium interop day one.               schemes – XChaCha
                                                     random-24 exists.

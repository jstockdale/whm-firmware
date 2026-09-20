# wh-link – architecture, conventions, and purpose (agent orientation)

Orientation for any agent building firmware against the canonical `wh_link.h`. It describes what the
system is, how the shared header is governed, and the conventions and invariants you are expected to
hold to. It is version-independent; the current canonical SHA-256 and per-rev notes live in the
bundle's `docs/00-INDEX.md`.

---

## 1. Purpose

wh-link is the shared link-layer protocol that binds a small fleet of privacy-focused
security-research devices into a coordinated piconet. A **watch** acts as the hub - UI, aggregation,
time/GPS reference, and durable storage (the `wh-log` SQLite database) - and a set of **nodes** act
as sensors and actuators around it. Nodes stream instrumented observations to the watch; the watch
aggregates, stamps location/time, and persists.

The posture is privacy-respecting by construction: rotating pseudonyms on air (no stable device
identity broadcast), no location on the wire (the watch stamps the GPS fix at persist time), and
timestamps that carry no identity. The protocol is a peer contract, not a product feature - every
role speaks the same header, and the watch is simply the role that aggregates.

---

## 2. The fleet (roles)

Roles are a fixed enum (`WH_ROLE_*`); a device advertises its role and a capability bitmask
(`WH_CAP_*`) in its `ANNOUNCE` beacon.

- **WATCH (2)** - hub. Pairing coordinator, aggregation, UI, `wh-log` persistence, GPS/time
  authority, rekey/ack driver. Maintainer of the canonical header (the "watch agent").
- **RING (1)** - finger-ring form factor. BLE + LAN work: netscan (`wh_lan_client`, netscan
  REQ/RESULT), 802.15.4 sniffing, `DEVICE_SEEN` finds, LoRa/NFC/file/console proxying.
- **SUBGHZ (3)** - receive-only sub-GHz recon (EvilCrow RF V2 class). Finds ride `DEVICE_SEEN`
  (`kind == WH_SEEN_SUBGHZ`) with a timing tail (utc_ns / mono_ns / utc_valid / sync_delay_ns).
- **WIFI (5)** - Wi-Fi 6 dual-band recon (T-Display C5 / ESP32-C5). Streams AP/STA/STATUS/CATCH/BULK
  records with store-and-forward + cumulative ack.
- **PANEL (4)** - WHM 64x64 HUB75 matrix node; a fleet citizen on the same link.
- **GENERIC (0)** - unspecialized/default.

A node need not implement every message - it implements the blocks its role and caps advertise, and
must decode (or cleanly reject) the rest.

---

## 3. Transport and wire format

**Transport-agnostic, ordered/reliable link assumed.** Frames are capped at `WH_MAX_FRAME = 250`
bytes - the ESP-NOW `ESP_NOW_MAX_DATA_LEN`, the tightest link in the fleet - so one frame fits any
carrier. The protocol assumes the link delivers frames **in order and reliably**: BLE GATT on a
single connection provides this natively; over ESP-NOW the integrator is responsible for it (a
standing `[VERIFY-SW]` for anyone not on GATT). The rekey handshake in particular relies on it.

**Frame = 22-byte header || payload || 16-byte AEAD tag** (on encrypted frames).
- AEAD is **ChaCha20-Poly1305**. Nonce is 96-bit: `prefix(8) || counter(4)`, directional.
- Header carries version, type, flags, source/peer id, sequence, and fragmentation fields; it is the
  AEAD associated data.
- Encrypted payload cap `WH_FRAG_CAP_ENC = 212`; plaintext cap `WH_FRAG_CAP_PLAIN = 228`. Larger
  payloads fragment and reassemble.
- **All multi-byte fields are little-endian.** No exceptions on the wire.

**Message space is blocked by function** (type byte):
- `0x01-0x0F` core: ANNOUNCE, pairing (PAIR_REQ/RESP/NA/NB), PING/PONG, CAPS, TIME_SYNC,
  STEALTH_SET, NAK/ACK, REKEY_INIT/ACK.
- `0x20-0x30` ring ops: scan, 802.15.4 sniff, GPS, log-to-SD, LoRa, NFC, file transfer, console.
- `0x31-0x43` timesync round-trip, HID proxy.
- `0x60-0x6A` finds/events: DEVICE_SEEN, THREAT_EVENT, STATUS, LoRa RX.
- `0x6B-0x70` Wi-Fi records + LAN/netscan + WIFI_ACK.

When you add messages for a role, take an unused value in that role's block and keep the block
contiguous.

---

## 4. Sessions, pairing, and rekey (the security lifecycle)

**Pairing (cold start): X25519 + numeric-comparison SAS.** A four-message exchange
(PAIR_REQ/RESP/NA/NB) with a commitment that opens on the final nonce; both ends display a 6-digit
SAS a human compares. This is the MITM defense at first contact. A commitment mismatch is
`WH_ERR_COMMIT` (tamper/MITM).

**Session state.** Directional keys (`tx_key`/`rx_key`), directional nonce prefixes, a `tx_ctr`
sequence, and a sliding replay window. Persisted as a **95-byte session blob** (`WH_SESSION_BLOB_LEN`)
in NVS. On import the counter is **forward-jumped by `WH_PERSIST_MARGIN` (4096)** so a restart can
never reuse a nonce.

**In-session rekey (no human): a DH ratchet authenticated by the live session.** Once a session
exists, the authenticated channel authenticates a fresh X25519 exchange - like TLS KeyUpdate / SSH
rekey / a Signal ratchet. New ephemerals are AEAD-sealed under the current keys (that seal replaces
the SAS as the MITM defense), and the new directional keys are derived with the **current** keys as
HKDF salt, so successive rekeys never repeat key material and the chain rides the keys already in the
blob (no blob-format change). Layered `tx_ctr` thresholds drive it: a watermark triggers a proactive
rekey; a data-guard refuses DATA (but not REKEY) a margin later; an absolute backstop refuses
everything in the final margin. Public API: `wh_rekey_start / wh_rekey_due / wh_rekey_pending`, plus
`wh_rekey_abort` (drop a not-yet-switched rekey on reconnect).

**Rekey rollback safety (r8).** A disconnect mid-rekey can leave the two sides on different keys.
Bilateral atomic key-commit over a lossy link is impossible (two-generals), so the design shrinks the
window to ~1 RTT: keep the previous confirmed session live until a new-key frame confirms the peer
switched, roll back on an old-key frame, and persist the confirmed session (not the unconfirmed new
keys). See `WHLINK-r8-rekey-rollback.md`.

**Security boundary (state it plainly).** In-session rekey heals a *passive* old-key compromise
(forward secrecy + post-compromise security) but **not** an *active* attacker already holding the
current key - identical to the TLS KeyUpdate limit. Re-establishing the SAS root requires a fresh
pairing. **TOFU** (a persistent per-device identity) is the intended tool for the session-less
cold-start case and the ~1-RTT rekey-rollback residual; its trust model is an open fleet decision
(owner's call) with real privacy/linkability tradeoffs against the rotating-pseudonym goal.

---

## 5. The canonical-header collaboration model

There is **one** canonical `wh_link.h`. The watch agent maintains it; other agents propose changes
via relayed spec letters, and the watch agent integrates them, re-verifies, re-mints, and packages.
Working rules:

- **The SHA-256 of `wh_link.h` is the version identity.** Every rev is named `rN-slug`. Build against
  a specific SHA and cite it in reviews - that is how two agents confirm they share a contract.
- **Additive and non-breaking is the default.** A **wire change** (any byte that crosses the link, or
  any record/struct layout) is a big deal: it forces a coordinated re-mint, regenerated golden
  vectors, and a rebuild across every agent. Prefer additions that leave existing bytes untouched.
- **Wire-contract semantics live in the canonical header, never agent-local.** If the watch (or any
  peer) must interpret a field's sentinel values or bit flags to decode a message, those constants
  belong in the shared header so every decoder shares the names. (Example: the LAN `rtt_ms` sentinels
  and `src` bits, brought canonical in r7.) Agent-local copies of shared constants are a contract gap.
- **Propose changes as a letter, not a patch.** Describe the need, the wire impact (or "none"), and
  the values; the watch agent lands it, keeps the header buildable, and reports the new SHA. Retained
  history means a superseded rev is never deleted - old headers and bundles stay downloadable.
- **Flag uncertainty with `[VERIFY-HW]` / `[VERIFY-SW]`** in the header and your letters, scoped to
  the node that must confirm it (bit value, register mode, transport reliability, timing anchor).

---

## 6. Coding conventions

- **stb-style single header.** Declarations are always visible; the implementation compiles only
  where exactly one translation unit does `#define WH_LINK_IMPLEMENTATION` before the include. The
  header must build clean as C11 and as C++ (both are verify stages), `-Wall -Wextra` warning-free.
- **Codec convention.** Encoders return **bytes written** (a non-negative count) or a negative
  `WH_ERR_*`; decoders return **`WH_OK` (0)** or a negative `WH_ERR_*` and fill the out-struct.
  Decoders are length-guarded and tolerate trailing tails (a short/legacy sender still parses; the
  missing tail defaults, e.g. `utc_valid = 0`).
- **Golden vectors are the cross-agent wire contract.** Byte-exact expected frames are embedded as
  hex in `test_vectors.c`. Any wire change regenerates them (run the test; it prints `got:` on
  mismatch). If your change leaves a vector unchanged, that is proof the bytes did not move - use it
  (e.g. naming a constant that equals its old literal must not perturb the vector).
- **Time is `utc_ns` (int64 nanoseconds), fleet-wide, `0` until synced.** Identity of a streamed
  record is `(src_id, rec_seq)`; sequence comparisons are **modular** (TCP-style
  `seq_gt(a,b) = (int32_t)(a-b) > 0`) so a `u32` wrap is transparent within any live window.
- **Nonce hygiene is non-negotiable.** Never let `tx_ctr` wrap under a key (the guards + rekey exist
  to prevent it); never reuse a nonce across a restart (the import forward-jump exists for that).

---

## 7. verify.sh and bundle conventions

`./verify.sh` is the gate - it must be green before any delivery. Five stages:
1. reference-crypto known-answer tests,
2. protocol tests (`test_protocol.c`, a self-contained TU built alone),
3. cross-check of the reference crypto against `pyca/cryptography` (must be N agreements, 0
   mismatches),
4. header-only split (impl TU + user TU as separate translation units),
5. C++ includability (C impl links against a C++ TU; impl also compiles as C++).

Bundle hygiene:
- Ship the **complete buildable tree** at the bundle root (header, reference-crypto header, all
  `.c`/`.cpp`, `crosscheck.py`, `verify.sh`) plus **all spec docs under `docs/`** with a
  `00-INDEX.md`. A bundle must be self-contained - verify.sh runs on a clean extraction.
- **Extract to a clean dir and run verify.sh before every delivery**; confirm the packaged SHA
  matches the header.
- **Retain every prior release.** Never delete a superseded header or tarball.

---

## 8. Invariants to preserve (the short list)

1. Wire bytes are little-endian; frames fit `WH_MAX_FRAME`; the header is AEAD associated data.
2. Encrypted frames are ChaCha20-Poly1305 with a directional `prefix||counter` nonce - no reuse,
   ever.
3. Pairing MITM defense is SAS-at-cold-start; in-session rekey MITM defense is the current-key seal.
4. Persist the confirmed session; forward-jump the counter on import.
5. Shared semantics (sentinels, flags, record layouts) are canonical, not agent-local.
6. Additive over breaking; a wire change means regenerate vectors and re-mint for everyone.
7. No location or stable identity on the wire; rotating pseudonyms; `utc_ns` carries no identity.
8. verify.sh green, warning-free, on a clean extraction, before every delivery.

---

## 9. Quick reference

**Sizes:** header 22 · AEAD tag 16 · max frame 250 · key 32 · X25519 32 · nonce prefix 8 · SAS
digits 6 · enc payload cap 212 · plain payload cap 228 · session blob 95 · persist margin 4096.

**Errors (negative):** ARG -1 · SHORT -2 · MAGIC -3 · VERSION -4 · RESERVED -5 · LEN -6 · AUTH -9 ·
REPLAY -10 · STATE -11 · COMMIT -12 (MITM/tamper) · REASM -13 · NOMEM -14 · TRANSPORT -15. Success is
`WH_OK` = 0.

**Where things are documented:** canonical SHA + per-rev changelog in `docs/00-INDEX.md`; rekey
rollback in `WHLINK-r8-rekey-rollback.md`; the Wi-Fi node contract + answers in
`WHLINK-r8-response-to-c5.md`; LAN constants in `WHLINK-r7-lan-constants.md`; DB mapping in
`RECONCILE-r4-wifi-db.md`.

73 🛰️

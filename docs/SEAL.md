# SEAL – control-message authentication in wh-link and the WHM fleet
Spec + implementation of record. 2026-09-11. All line references are
to this repo at the commit that introduces this document.

Two distinct layers share the word "seal"; this document covers both
and their boundary:

- PART I  – the wh-link protocol proper (watch/ring BLE piconet):
  full AEAD envelope. SSOT: `docs/wh-link-spec/wh_link.h` (r11,
  canonical SHA `6413f0d0918279cabdb500632540a9bb0f69be2335364d81a
  640dcbb6f6b55e3`) + `wh_link_ref_crypto.h`.
- PART II – the WHM fleet LAN protocol (UDP :7777, "WHM-LINK"
  lineage): a keyed-MAC trailer ("the SEAL") on state-plane
  packets, plus a separate Ed25519 command plane. Implementation
  of record: `main/sync.c`, `main/crypto_id.c`,
  `main/monocypher.{c,h}`.
- Boundary: `WH_MSG_WHMCAST (0x68)` carries ONE verbatim fleet
  datagram opaquely inside a wh-link AEAD frame – Part II packets
  keep their own trailer even when bridged; wh-link adds its
  envelope around them.

Licensing (permissive throughout): wh-link spec BSD-3-Clause
(intended, per header); reference crypto same; Monocypher
dual CC0-1.0 / BSD-2-Clause.

────────────────────────────────────────────────────────────────────
PART I – wh-link control-plane sealing (SSOT summary with citations)
────────────────────────────────────────────────────────────────────

Envelope (`wh_link.h:10-16, 48-61, 247-259`)
- Fixed 22-byte header (`WH_HDR_LEN 22`, `wh_hdr` at :247) followed
  by payload, plus a 16-byte AEAD tag when `WH_FLAG_ENC` (:139) is
  set.
- Cipher: ChaCha20-Poly1305 (RFC 8439), per-direction session keys.
- Nonce: deterministic 96-bit = `prefix(8) || ctr(4)`; the counter
  IS `wh_hdr.seq`, the per-direction frame counter (:253) – one
  frame, one nonce, by construction.
- Associated data: the encoded header rides the AEAD's `aad`
  parameters (crypto-if at :862/:866); a tampered header fails the
  tag even though it travels in the clear.
- Plaintext fragment capacity 228 B (`WH_FRAG_CAP_PLAIN`), up to
  255 offset-addressed fragments per message.

Keys and pairing (AKE) (`wh_link.h:152-155, 164-165, 385, 415,
927-928, 1046`)
- X25519 ephemeral exchange with a commitment-based
  numeric-comparison SAS: `PAIR_REQ` carries PKi; `PAIR_RESP`
  carries PKr plus commitment Cr; `PAIR_NA`/`PAIR_NB` exchange the
  16-byte nonces (Nr opens Cr). The commitment ordering defeats a
  MitM choosing keys after seeing both nonces; the humans compare
  the short SAS once.
- Key schedule: HKDF-SHA256 (RFC 5869) from the X25519 shared
  secret into per-direction keys (reference implementation in
  `wh_link_ref_crypto.h:73-86`).
- In-session rekey: `REKEY_INIT/ACK (0x0E/0x0F)` carry fresh X25519
  ephemerals SEALED UNDER THE CURRENT SESSION – forward secrecy on
  demand without re-pairing.
- Persistence (r9): the AEAD session survives reboots; the watch
  resumes by MAC with no re-pair.

Replay (`wh_link.h:16, 90`)
- 64-entry sliding window per direction; out-of-window sequence ⇒
  `WH_ERR_REPLAY`. Combined with seq-as-nonce, a replayed frame is
  both window-rejected and nonce-stale.

Reference crypto (`wh_link_ref_crypto.h`)
- stb-style single header: SHA-256, HMAC-SHA256, HKDF (RFC 5869),
  ChaCha20 + Poly1305 + AEAD (RFC 8439 §2.8), X25519 (RFC 7748),
  constant-time compare, best-effort zeroize. This is the vector
  oracle `verify.sh` tests against; production ports may substitute
  hardware/mbedTLS backends behind `wh_crypto_if` (:846-872).

────────────────────────────────────────────────────────────────────
PART II – WHM fleet implementation of record (UDP :7777)
────────────────────────────────────────────────────────────────────

Trust model – two planes, two primitives
- STATE PLANE (telemetry + real-time control): one 32-byte FLEET
  GROUP KEY `s_kf` shared by all keyed members; packets carry a
  16-byte BLAKE2b keyed-MAC trailer ("the SEAL"). Symmetric: any
  keyed member can seal – integrity + membership, not per-node
  origin proof.
- COMMAND PLANE (`fleet …` v3): per-unit Ed25519 identities with
  TOFU pinning; every command individually signed. Origin proof +
  freshness here, where arbitrary code-paths execute.

Identity + pinning (types 13/14; `sync.c:171-185, 475-482`,
`crypto_id.c`)
- Each unit holds an Ed25519 keypair and an X25519 exchange key
  (`whm_id_pk/ xpk`, NVS-persisted in `crypto_id.c`).
- type-13 IDENT (88 B packed): `magic ver type rsv[2] name[16]
  pk[32] xpk[32]`. Broadcast on the housekeeping tick – anchor ~3 s,
  members ~15 s (the drop-log at :753 teaches the cadence).
- Receivers TOFU-pin `(name → pk, xpk)` via `whm_pin_get /
  whm_pinx_get`; `status` reports the count as `pins N`.

Group-key ceremony (KEYWRAP; `sync.c:483-513` tx, `:935-971` rx)
- GENESIS: on promotion, an anchor without a key mints one:
  `esp_fill_random(s_kf, 32)` → "SEAL: fleet key minted (anchor)".
- DISTRIBUTION: every third ident tick, the conductor iterates
  peers with pinned xpk and sends type-14 KEYWRAP (112 B):
  `from[16] to[16] nonce[24] ct[32] mac[16]` where
  `kp = X25519(my_xsk, peer_xpk)` and
  `crypto_aead_lock(ct, mac, kp, nonce, NULL, 0, s_kf, 32)` –
  Monocypher's XChaCha20-Poly1305 (24-byte nonce), fresh random
  nonce per wrap, `kp` wiped after use.
- ADOPTION: a unit unwraps only wraps addressed `to == me`, and
  only when keyless OR `from == current anchor` – the anchor's key
  always wins (belt to the step-down wipe). Unlock lands in a TEMP
  buffer (the live `s_kf` is read concurrently by the seal path),
  compare-before-adopt keeps the 3 s rebroadcast silent when
  nothing changed. Log: "SEAL: fleet key received/updated from X".

The SEAL itself (`sync.c:196-241`)
```c
static int seal_tx(uint8_t *buf, int len)
{
    if (!s_kf_have) return len;
    crypto_blake2b_keyed(buf + len, 16, s_kf, 32, buf, len);
    return len + 16;
}
```
- Tag = BLAKE2b keyed MAC: 16-byte output, 32-byte key, message =
  the packet's base bytes exactly. Appended trailer; base wire
  layouts never change (every struct keeps its `_Static_assert`).
- Senders emit ×3 for UDP loss; each shot is sealed independently
  (same bytes ⇒ same tag).

Verification policy (`seal_rx`, verbatim at :214-241) – the matrix:

| received            | key held | grace (default)              | strict (`secure strict on`) |
|---------------------|----------|------------------------------|------------------------------|
| base (unsealed)     | any      | ACCEPT, warn 1-in-64         | DROP + "UNSIGNED … DROPPED" |
| base+16, tag valid  | yes      | ACCEPT                       | ACCEPT                       |
| base+16, tag bad    | yes      | DROP + "BAD TAG … DROPPED"   | DROP                         |
| base+16             | no key   | ACCEPT (bootstrap window)    | DROP                         |

- `strict` persists in NVS (`sec/strict`); console: `secure`
  (status) / `secure strict on|off` (:1702); `status` ident line
  shows `seal keyed`. Bad tags are ALWAYS fatal regardless of mode.

Coverage – which packets carry the SEAL (call sites):

| type | packet          | seal_rx site | replay/dedupe consumer-side            |
|------|-----------------|--------------|-----------------------------------------|
| 9    | walker keyframe | :825         | seq-monotonic adopt in ui               |
| 10   | wkparams (cam)  | :838         | step drop-late (0.72.5 timeline law)    |
| 11   | walk input      | :850         | 4-slot (from,seq) dedupe ring           |
| 33   | MX beacon       | 0.72.7 block | 4-slot (from,seq) ring + self-skip      |
| 4    | Mode A session  | rx type-4    | 4-slot (from,seq) ring + self-skip (0.73) |
| 8    | Mode A beacon   | rx type-8    | current show's conductor + epoch only   |
| 15   | LIVE fragment   | rx type-15 (0.74.1) | exact geometry per fragment; one sender per lane until it idles 3 s; due no more than 1 s ahead and not past; per-fragment mask drops duplicates |

Deliberately outside the SEAL: type 3 (its own signed plane, below);
13/14 (self-authenticating by construction); and – flagged as open
debt – 1 announce, 2 life edge, 6 DJ, 7 NYE (4 PLAY joined the SEAL in
0.73, 15 LIVE in 0.74.1), which today ride magic/ver/size checks only.
Queued for the strict era.

Type 15 (0.74.1, docs/MEDIA.md). Each fragment is sealed on its own:
the tag covers the 52 B header and the payload that follows it, so the
door's size rule is `52 + plen` (unsealed, grace) or `52 + plen + 16`.
`whm_sync_frame_send` seals with `seal_tx`; the rx handler calls
`seal_rx(rbuf, n, 52 + plen, "live")` exactly as the other sealed types
do, then drops its own name (an AP echo) and hands the fragment to
`whm_media_live_frag`, which enforces the frame law in the table above.
A replayed sealed fragment is refused once its due has passed; before
that it is a duplicate of a frame still in the ring, or it re-completes
one already drawn, which is never drawn twice (a panel draws only a due
later than the last it drew). The unicast peer table it fans out to is learned
from type-1 announces, which are not sealed (B-4): a forged announce can
add a destination (one copy per address, same subnet only) but cannot
inject a frame.

Command plane v3 (284 B; tx `sync.c:1915` sign / `:745-783` verify)
- Layout: `whm_cmd_t` 212 B (`magic ver=1 type=3 rsv[2] seq u32
  from[16] target[16] exec_at i64 line[160]`; :99-109) ‖ `nonce i64`
  at 212 (sender's TSF now) ‖ `sig[64]` at 220 = Ed25519 over bytes
  `[0, 220)` – struct AND nonce are under the signature.
- Sign: `whm_id_sign(sc, 220, sc+220)` → `crypto_eddsa_sign`
  (crypto_id.c:90-93). Sent ×3; log "tx NB cmd v3 SIGNED x3".
- Verify, in order: pinned pk required (else drop with the
  idents-cadence hint) → `whm_id_verify(ppk, rbuf, 220, rbuf+220)`
  → per-sender replay table[4]: duplicate nonce is silent (that's
  shots 2–3 of our own burst – real replays stay visible),
  non-monotonic or outside ±10 s of local TSF ⇒
  "REPLAY/EXPIRED … DROPPED". Legacy 212 B unsigned commands are
  honored with a loud grace line ("signing enforced next release").
- Execution: `exec_at` TSF deadline – every unit runs the line at
  the same instant (this is why `fleet knock knock neo` opens every
  door on one beat).

Operational runbook
1. Boot fleet → idents flow → `status` shows `pins N` rising.
2. Anchor mints ("SEAL: fleet key minted"), wraps ride every 3rd
   tick → members log "fleet key received" → ident line reads
   `seal keyed` fleet-wide.
3. Bench passes T-suite → `fleet secure strict on` flips
   enforcement everywhere at one deadline. Thereafter: unsealed
   state packets drop loudly; unsigned commands remain grace-loud
   until the next-release enforcement.

Known limitations (stated, not hidden)
- Grace default is fail-open by design for bring-up; the downgrade
  window closes only when strict is set.
- Group key ⇒ any keyed member can forge state-plane packets;
  per-origin proof exists only on the command plane.
- KEYWRAP uses the raw X25519 shared secret as the AEAD key
  (no HKDF label). Roadmap: `HKDF-SHA256(shared, "whm-kwrap-v1")`
  to match wh-link discipline; wire-compatible bump when taken.
- The SEAL is a MAC without freshness; replay of sealed state
  outside each type's dedupe/ordering window is possible. The
  step/seq disciplines bound the impact; a per-packet counter under
  the tag is the strict-era upgrade path.
- 1/2/6/7 unauthenticated today (listed above); 4 sealed since 0.73,
  15 since 0.74.1.

Appendix – primary sources
- `main/sync.c` : seal core 196-241 · idents/wraps 475-513 ·
  unwrap 935-971 · cmd verify 745-783 · cmd sign 1915 · secure
  verb 936/1702.
- `main/crypto_id.c` : identities, pin store, `whm_id_sign/verify`,
  `whm_id_xshared`.
- `main/monocypher.{c,h}` : BLAKE2b keyed, XChaCha20-Poly1305
  lock/unlock, EdDSA, X25519, `crypto_verify16`, `crypto_wipe`.
- `docs/wh-link-spec/` : wh_link.h (SSOT r11) ·
  wh_link_ref_crypto.h · verify.sh (5-stage, rides release gates).

# WHM -> Watch: the fleet stops trusting strangers (0.74.2-rc9)

The owner's words: "make sure we sign all of the fleet commands and yes
we absolutely should not let just any udp packet change settings". rc9
does that. Nothing you send stops working - your paired bridge panel
now signs and seals on your behalf - but three things reach you, and one
choice is yours to make later.

## 1. What changed on the wire, as you see it
- Fleet lines (type 3): every panel runs a line only if it is SIGNED by
  an APPROVED panel (284 B; a person approves each panel's key). A
  212 B unsigned line is refused at every panel's door - counted, said,
  and no answer goes back.
- Your 212 B lines still work: the bridge (the panel you are paired
  with over wh-link) takes each one off the tunnel, and if its verb is
  one your lines could always run - the rc7 allowlist: pattern, walk,
  media, mp3, vol, life, text, clock, timer, stopwatch, screen (not
  `screen bootmode`), status and the other reads, exactly as
  docs/SEAL.md lists it - the bridge signs it AS ITSELF and sends it.
  Anything else (ota, wifi join, keys, secure strict, http token,
  fleet, ...) it does not sign, and says so on its console ("the
  watch's fleet line '...' refused"). A line it signs runs on the bridge
  too (unless it names a target), and every panel's answer comes back to
  the bridge's console, not to you. (Your CONSOLE messages, as before,
  run any verb on the bridge itself.)
- Your walk inputs (type 11, 36 or 44 B): the bridge seals them with the
  fleet key (+16 B) and sends them; every panel drops an unsealed one
  now that strict is AUTO (strict the moment a panel holds the key).
- Anything else you put in a WHMCAST frame is not forwarded (the bridge
  says so on its console). Before pairing, nothing is.
- The feed (types 2/7/9/10/11 to you): life edges (2) and NYE (7) are
  now SEALED on the LAN, like 9/10/11 were. What the bridge hears from
  another panel reaches you as it arrived - base + 16 B tag (92 B life
  edge, 60 B NYE); what the bridge sends itself reaches you unsealed
  (76 / 44 B). Accept both sizes; the last 16 B are a tag you cannot
  check (you hold no fleet key) - treat them as opaque. If your parser
  takes exact sizes, this is the one change you must make.

## 2. CORRECTION - the signature is not RFC 8032 Ed25519
If you ever sign natively (section 3), know this first: every panel
signs and checks with Monocypher 4's `crypto_eddsa_*` - EdDSA on
edwards25519 with **BLAKE2b-512** as its hash. Our own comments say
"Ed25519"; it is the same curve and key format, but RFC 8032's Ed25519
hashes with SHA-512, and its signatures do not verify on a panel. Key
pair: `crypto_eddsa_key_pair(sk[64], pk[32], seed[32])`; the secret
scalar is BLAKE2b-512(seed)[0:32], clamped as Ed25519 clamps; nonce r =
BLAKE2b-512(prefix ‖ msg) mod L; challenge = BLAKE2b-512(R ‖ A ‖ msg)
mod L. A pure-Python signer checked against the firmware's vectors is
in `tools/bench/whm_bench.py` (`ed_sign`, `_VECTORS`).

## 3. Your choice, later: sign and seal natively
The bridge forwards VERBATIM, and every panel then checks as it checks
any panel: a 284 B type-3 line (your own signature) and a 52 or 60 B
type-11 input (your own seal). To get there you need:
- your own identity: an EdDSA (BLAKE2b) key pair and an X25519 key,
  and a name; an IDENT for it - type 13, `magic "WHML" ver=2 type=13
  rsv[2] name[16]@8 pk[32]@24 xpk[32]@56` (88 B) ‖ your signature over
  the 88 (152 B);
- a person to approve it: `keys approve <your name> <fp>` on the anchor
  (fp = your pk's first 8 bytes, hex) - the anchor tells the fleet;
- the fleet key, for seals: the anchor wraps it (type 14, X25519 +
  XChaCha20-Poly1305 under the raw shared secret) to each approved name
  it HEARS on the LAN. You are not on the LAN: today the bridge forwards
  neither your IDENT nor a wrap to you. That needs one more bridge
  change (forward your type-13, and the anchor's type-14 addressed to
  you) - tell us when you want it, and we will design it with you. Until
  then the bridge's signing and sealing (section 1) is the path, as the
  owner chose: "the bridge signs and seals for an authorized app".
- the line itself: `whm_cmd_t` 212 B (`ver=2 type=3 rsv[2] seq u32@8
  from[16]@12 target[16]@28 exec_at i64@44 line[160]@52`) ‖ nonce i64
  @212 (a fresh TSF-like microsecond count, within ±10 s of the
  panels' TSF - you do not have their TSF over BLE, which is the other
  reason the bridge signs for now) ‖ signature over bytes [0, 220).

## 4. Clarifier - what you do not need to change
Pairing, the tunnel's framing (WHMCAST 0x68), the walker's inputs and
their shapes, the console you summon - all as they were. If the bridge
is not the anchor, nothing changes either: it signs as itself, and
every panel approved it.

The bench now checks the door from a laptop (`tools/bench/whm_bench.py`,
BENCH-PROTOCOL T17); a run with you paired would show your lines as the
bridge's. 73

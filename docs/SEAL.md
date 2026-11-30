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
- COMMAND PLANE (`fleet …` v3): per-unit EdDSA identities (below:
  edwards25519 with BLAKE2b-512) and, since 0.74.2-rc9, APPROVED pins -
  a person approves each panel's key (until rc8: TOFU, the first IDENT
  heard). Every command individually signed, and only an approved
  panel's signature runs. Origin proof + freshness here, where
  arbitrary code-paths execute.

The signature scheme, exactly: Monocypher 4's `crypto_eddsa_sign` /
`crypto_eddsa_check` - EdDSA on edwards25519 with **BLAKE2b-512** as its
hash. The firmware's comments call it Ed25519; it is not RFC 8032's
Ed25519 (SHA-512): the keys and the curve math are the same, the
signatures are not. A signer that talks to a panel must hash with
BLAKE2b-512 (a pure-Python one: `tools/bench/whm_bench.py`, `ed_sign`,
checked at start against vectors from the firmware's own Monocypher).

Identity and the approved pins (types 13/14; `crypto_id.c`, the IDENT
handler and the announce task in `sync.c`; 0.74.2-rc9)
- Each unit holds an EdDSA keypair and an X25519 exchange key
  (`whm_id_pk/ xpk`, NVS-persisted in `crypto_id.c`). `keys` prints its
  fingerprint (the key's first 8 bytes, hex) and the whole key.
- type-13 IDENT: `magic ver=2 type=13 rsv[2] name[16] pk[32] xpk[32]`
  (88 B) ‖ since rc9 `sig[64]`, the identity's own signature over the 88
  (152 B). Broadcast on the housekeeping tick - anchor ~3 s, members
  ~15 s. An rc8 panel sends the 88 B alone, and takes only those (a 152
  B one is ignored by rc8: it keeps the pin it has).
- The store (`crypto_id.c`): APPROVED pins - name, key, exchange key -
  in NVS, 8 at most, each at `p#`/`x#` + 13 hex digits of BLAKE2b-64 of
  the name (rc8's `pin.<name>` cut long names to one key); the list in
  `pin.idx` (rc8's format: a rollback reads the same pins); `pin.rv`
  marks the list a person last saw. Every other identity heard is
  PENDING: RAM only, 8 at most, shown by `keys` with its fingerprint,
  gone 10 minutes after it was last heard; a 9th name takes the
  quietest one's place only if that one was silent 30 s - a flood of
  IDENTs writes nothing to flash (B-7).
- An IDENT for an approved name with another key: MISMATCH, rejected.
  With the approved key and another exchange key: taken only if signed
  by that key - an unsigned one changes nothing ("carries another
  exchange key - ignored"). Pending: a signed IDENT's exchange key is
  carried into the approval; unsigned ones that disagree on it are
  "disputed", and an approval then takes none (the next signed IDENT
  brings it).
- Approving: `keys approve <name> [fp|key]` at a console - USB, SSH, or
  the paired watch's CONSOLE. On the anchor it also tells the fleet: a
  signed `keys approve <name> <key>` line every member runs only from
  its own anchor, and the anchor hands the newcomer its list (`keys
  push [@name]` does it again). A new panel approves its anchor first,
  itself: until then it trusts no one's lines or keywraps. `keys forget
  <name>`: an approved pin forgotten on the anchor mints a new fleet
  key (below) and tells the fleet; a name only pending was never given
  the key - dropped, no new key. Over the fleet a member never forgets
  its own anchor.
- The first rc9 boot keeps rc8's pins as approved (the owner's choice)
  and lists them for review, with the exchange keys rc8 stored ("stored
  (rc8)" in `keys` until that panel's signed IDENT confirms it); again
  whenever the list changed while rc9 was not running. rc8 also pinned
  its own IDENT, heard back on the broadcast: a pin of the panel's own
  key is not kept.
- Each signature check costs the receive task milliseconds: 10 a second,
  20 at once (`whm_id_verify_budget`); past that a datagram that needs
  one is dropped unchecked and counted (`sync status`, the trust line:
  `unchecked (flood)`).

Group-key ceremony (KEYWRAP; `sync.c:483-513` tx, `:935-971` rx)
- GENESIS: on promotion, an anchor without a key mints one:
  `esp_fill_random(s_kf, 32)` → "SEAL: fleet key minted (anchor)".
- DISTRIBUTION: every third ident tick, the conductor iterates the
  peers it hears that are APPROVED pins with an exchange key
  (`whm_pinx_get`; rc8: any pinned name) and sends type-14 KEYWRAP
  (112 B):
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
  Since rc9 a wrap is opened only from an approved pin, with its
  approved exchange key, and a keyed member opens one only from its
  anchor.
- A NEW KEY ON DEMAND (rc9): `secure rekey` on the anchor, and `keys
  forget <an approved name>` there, mint a new key and wrap it at once
  to the approved panels it hears (not at the next third tick). The
  forgotten panel keeps the old key - and with it nothing: every
  sealed packet and the write token follow the new one.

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

| received            | key held | auto (default since rc9) | `secure strict on` | `secure strict off` |
|---------------------|----------|--------------------------|--------------------|---------------------|
| base (unsealed)     | yes      | DROP + "UNSEALED … DROPPED (this panel has the fleet key: sealed only)" | DROP + "UNSEALED … DROPPED (strict)" | ACCEPT, warn 1-in-64 |
| base (unsealed)     | no       | ACCEPT, warn 1-in-64     | DROP               | ACCEPT, warn 1-in-64 |
| base+16, tag valid  | yes      | ACCEPT                   | ACCEPT             | ACCEPT              |
| base+16, tag bad    | yes      | DROP + "BAD TAG … DROPPED" | DROP             | DROP                |
| base+16             | no key   | ACCEPT (bootstrap window) | DROP              | ACCEPT              |

- The mode persists in NVS (`sec/strictm`: 0 auto, 1 on, 2 off; rc8's
  `sec/strict` on/off is not read). AUTO - strict as soon as the panel
  holds the fleet key - is rc9's default: until rc8 the default was
  grace, open until a person set strict. Console: `secure` (status) /
  `secure strict on|off|auto`; `status` ident line shows `seal keyed
  STRICT`. Bad tags are ALWAYS fatal regardless of mode. The refusals
  are said once in 10 s (with "+N more").

Coverage – which packets carry the SEAL (call sites):

| type | packet          | seal_rx site | replay/dedupe consumer-side            |
|------|-----------------|--------------|-----------------------------------------|
| 9    | walker keyframe | :825         | seq-monotonic adopt in ui               |
| 10   | wkparams (cam)  | :838         | step drop-late (0.72.5 timeline law)    |
| 11   | walk input      | :850         | 4-slot (from,seq) dedupe ring           |
| 33   | MX beacon       | 0.72.7 block | 4-slot (from,seq) ring + self-skip      |
| 4    | Mode A session  | rx type-4    | 4-slot (from,seq) ring + self-skip (0.73) |
| 8    | Mode A beacon   | rx type-8    | current show's conductor + epoch only   |
| 15   | LIVE fragment   | rx type-15 (0.74.1) | exact geometry per fragment; one sender per lane until it idles 3 s (0.74.2: the lower name wins a tie, on every panel); due no more than 1 s ahead and not past; per-fragment mask drops duplicates |
| 20   | LIVE SOUND (0.76.0-rc4) | rx type-20 | exact size per datagram (48 B header + plen, + the seal), layout 1, 1..10 packets each a whole 20 ms Opus packet (framing checked); then the lane's sender rule (one sender until it idles 3 s, the lower name wins, `media stop` mutes) before the player takes it; a packet already held is a duplicate, one the player has passed is late (both counted, neither kept nor played twice) |
| 16   | oracle rung     | rx type-16      | judged only at its step, final rungs only (0.74.2) |
| 17   | dayclock        | rx type-17      | latest wins (a minute of day, idempotent) |
| 18   | WORLD (0.74.2)  | rx type-18      | compared with this panel's own world at its step (byte for byte); a different one is adopted only from the panel it holds as owner (or while it holds none), and not while this panel holds a newer input the owner hasn't applied yet (~2 s) |
| 19   | fleet result (0.74.2-rc6) | rx type-19 | for this console only (`to`); 8-slot (from,seq) dedupe ring; printed, nothing else - the panel's last output line and return code for a fleet line this console sent. Since rc7: a panel numbers its result lines from a random start each boot (counting from 1, a rebooted panel's answers were taken for old ones by the ring); the text is what the line printed, without the panel's own `[hh:mm:ss.mmm]` stamp; rc 75 = dropped (4 lines were already waiting there), rc 77 = refused (it came unsigned, below), 127 = unknown verb |
| 1v   | announce, verified copy (0.74.2) | rx `n == ANNV_LEN + 16` | its own tag construction (below); moves a name in the unicast peer table; since rc9 a keyed panel takes the election's claims and the wall/sky clock from it alone |
| 2    | life edge (rc9) | rx type-2 | the latest per (strip index, side): its generation and 64 cells, written into the neighbour's board |
| 6    | DJ announce (rc9) | rx type-6 | tunes in to the sender (Mode B) |
| 7    | NYE takeover (rc9) | rx type-7 | the show's start; its zone ends at 8 characters |

Deliberately outside the SEAL: type 3 (its own signed plane, below);
13/14 (self-authenticating by construction); and 1, the bare announce
(62 B): it still adds a name and an address to the peer table and keeps
an unkeyed panel's election going, but since rc9 a panel with the key
takes neither a claim to the anchor nor a clock from it - only from the
verified copy - and it cannot override or evict a name a verified copy
refreshed in the last 20 s (B-4; rc8 took a role-0x81 claim, and the
wall clock, from any bare announce in the anchor's name).

Type 1, the verified copy (0.74.2, the 0.74.1 review's #3). A bare
announce from any LAN host naming itself "Two" used to move Two's entry
in the unicast peer table to the forger's address – one packet a second
took a real panel off every unicast fan-out. A keyed panel now sends,
beside each announce, a verified copy: the 62 B announce ‖ a 4 B
extension (`whm_annx_t`: its one-way-delay p95 in 0.1 ms, 0 with fewer
than 8 samples; reserved 2 B) ‖ a 16 B tag. The tag is BLAKE2b keyed with
the fleet key over the 66 B **and the sender's own IPv4 address** (4 B,
network order), which is not on the wire: the receiver supplies the
source address it saw. A copy replayed from another address fails ("…
fails its tag (another key, or replayed from a new address)", said once
per 10 s). Only a verified copy moves a name or evicts an address; a
bare announce refreshes an entry at its own address, adds a new name, or
keeps a second address beside an unverified name until one expires. The
p95 it carries feeds the adaptive fleet lead (`sync`). Since rc4 (the
0.74.2 review's #11) a copy is used only when it is fresh: its announce's
TSF within 2 s of the receiver's, and newer than the last copy taken
from that name (a restarted TSF timeline starts over) - a recording
replayed from the right address no longer keeps an entry alive.

The HTTP write token (0.74.2, docs/MEDIA.md) is derived from the fleet
key, not sent: `BLAKE2b-keyed(fleet key, "whm http write token v1")`,
first 12 bytes as 24 hex digits. Every keyed panel computes the same
token; a key rotation changes it. A panel without a key keeps a random
one in NVS (`sec/http_tok`).

**Both are only as strong as the fleet key (the 0.74.2 review's #1).**
Until rc8 the anchor wrapped the key to any name that pinned itself
(B-3): a LAN host that sent one IDENT and one announce had the key within
~3 s, and with it the token, verified copies and seals. rc9 closed it:
wraps go only to approved pins, with the exchange key a signed IDENT
gave (or rc8 stored, for the panels a person kept at the upgrade).

Type 15 (0.74.1, docs/MEDIA.md). Each fragment is sealed on its own:
the tag covers the 52 B header and the payload that follows it, so the
door's size rule is `52 + plen` (unsealed, grace) or `52 + plen + 16`.
The live sender (`frame_fan`, 0.76.0-rc3) seals with `seal_tx`; the rx handler calls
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

Type 20 (0.76.0-rc4, docs/MEDIA.md "The sound"). Like type 15: each
datagram sealed on its own over its 48 B header and its packets, the
door's size rule `48 + plen` (unsealed, grace) or `48 + plen + 16`; the
live sender's queue is filled with datagrams already sealed (`seal_tx`
in `whm_sync_live_audio_put`, on httpd), and the rx handler calls
`seal_rx(rbuf, n, 48 + plen, "sound")`, checks every packet's framing,
drops its own name and hands the bundle to the player (`whm_la_rx`),
which asks the lane's sender rule (`whm_media_live_audio_gate`) before
it stores anything. A replayed sealed bundle is counted, not played:
its packets are still held (duplicates) or already passed (late); a
replay of a stream that has ended starts no sound, its due being past
(the due is in the sealed header). The `due` itself is not
bounded at the door the way type 15's is: a sealed bundle due far ahead
waits in its slots and is overwritten by the stream's later packets –
the seal is what keeps a LAN host from sending one.

Command plane v3 (284 B; `fleet_send` signs, the type-3 door in
`recv_task` checks)
- Layout: `whm_cmd_t` 212 B (`magic ver=2 type=3 rsv[2] seq u32
  from[16]@12 target[16]@28 exec_at i64@44 line[160]@52`) ‖ `nonce i64`
  at 212 (sender's TSF now) ‖ `sig[64]` at 220 = the EdDSA signature
  (BLAKE2b, above) over bytes `[0, 220)` – struct AND nonce are under
  the signature.
- Sign: `whm_id_sign(sc, 220, sc+220)` → `crypto_eddsa_sign`
  (crypto_id.c:90-93). Sent by unicast to every peer in the table,
  then ×3 by broadcast (0.74.2); log "tx NB cmd v3 SIGNED -> N of M
  peers by unicast + broadcast:7777 x3".
- The door, in order (rc9): the panel's own echo (its own name) →
  dropped, nothing to check; 212 B (unsigned) → REFUSED, counted
  (`refused unsigned=`, and the trust line's `unsigned=`), said once in
  10 s with the sender's name and address, and no result line goes back
  (its sender is whoever it says it is); a signer that is not an
  approved pin → dropped, counted (`not approved=`); a copy of one of
  that signer's last 8 accepted nonces → silent, BEFORE the signature
  is checked (a forged copy cannot make a real line a "duplicate": only
  checked nonces enter the list); the verify budget (above); the
  signature → "BAD SIGNATURE … DROPPED", counted; then the window: a
  new nonce outside ±10 s of local TSF, more than 2 s older than the
  newest accepted, or older than every one of the 8 kept ⇒
  "REPLAY/EXPIRED … DROPPED", counted (`replay=`). A signer's slot in
  the 4-slot table is taken only once its signature held. (0.74.1
  required each nonce to be newer than the last; a unicast copy of line
  B can now overtake line A's broadcast copies by up to a DTIM.)
- The watch (wh-link, rc9): its paired bridge panel signs, as itself,
  the console lines the watch tunnels if they pass the list below
  (`tunnel_line_ok` - the rc7 allowlist, kept for this one use), and
  forwards the watch's own signed lines (284 B) and sealed walk inputs
  verbatim, and seals its unsealed walk inputs; anything else from the
  watch is not forwarded (`whm_sync_tunnel_rx` sorts each datagram;
  `docs/TO-WATCH-AGENT-10.md`).
- Until rc9 (history): legacy 212 B unsigned commands
  (0.74.2-rc7, B-2 interim, until 0.76's approved pins): an unsigned
  line runs only if it shows, plays or reads - its verb one of pattern,
  walk, media, mp3, vol, brightness, life, text, clock, timer, stopwatch,
  hud, chime, tone, oracle, help, status, sysinfo, mem, tsf, sensors,
  audio, fw, screen (not `screen bootmode`), knock, red, redpill, take
  (any arguments); or exactly one of wifi, wifi status, wifi scan, sd,
  sd info, sd ls, ntp, ntp status, rtc, tz, name, ota status, secure,
  keys, ssh, ssh keys, ble, pad, http, sync, sync status, sync discover,
  sync help (first two words; case ignored). Anything else - ota, wifi
  join, ssh addkey, sd format, secure strict, factory, `http token`,
  `fleet` (which this panel would then sign and send on), and any verb
  added later - is REFUSED: "fleet: REFUSED '<line>' from <name> - it
  came unsigned ...", counted (`sync status`: `refused unsigned=`), and
  a sender that is a panel hears rc 77. A panel's own console signs
  every fleet line it sends, so nothing typed at a panel changes; the
  watch's tunnel can carry only the unsigned form, so it keeps only
  these verbs. Until rc7 every verb ran from one datagram.
  "Shows, plays or reads" is the intent; exactly what those verbs do
  (0.74.2-rc8, the rc7 audit's I-4, read from the code - main/console.c,
  ui.c, mp3_player.c - and its compiled call graph):
  - they save the settings they set as they run: brightness
    (`brightness`), the system volume (`vol`), the clock's 12/24 h and
    its label (`clock 12|24`, `clock label`), the HUD (`hud`), the
    walker's diag lines (`walk diag`), the life palette (`life <name>`,
    `life next`), the timer's default (`timer default`), and the mp3
    volume, layout and art overlay (`mp3 vol`, `mp3 layout`,
    `mp3 overlay`);
  - some make the panel send packets to the fleet, sealed with the fleet
    key as every packet it sends is: walker inputs to every panel (`walk
    auto|left|right|stop|jump|to|ride|base`, and `fw test|nye` - a test
    show on every panel), the mp3 show's packets (`mp3 fleet
    play|next|prev|pause|resume|stop`: PLAY, and - while the panel
    conducts the show it started - its beacons, twice a second), the
    Matrix theater's (`knock knock neo`, `red pill`);
  - one makes it sign: `mp3 fleet vol <0-100>` sent to one panel makes
    it send the signed fleet line `mp3 vol <n>` to every panel (each
    saves it). Its text is fixed and `mp3 vol` runs unsigned anyway, so
    it lets through nothing an unsigned broadcast could not do - but it
    is the one exception to "never signs and sends on";
  - `wifi scan` is a radio scan (the station leaves its channel briefly);
    `sync discover`, `ota status` and the rest of the exact list print.
  `secure strict on` does not change this list: strict drops unsealed
  packets (the state plane), and unsigned fleet lines are filtered here
  whether or not it is on. Since rc9 no unsigned line runs at all, and
  the list above decides only which tunneled watch lines the bridge
  signs.
- Execution: `exec_at` TSF deadline – every unit runs the line at
  the same instant (this is why `fleet knock knock neo` opens every
  door on one beat).

Operational runbook (rc9)
1. Boot fleet → idents flow → `keys` lists the panels heard as
   PENDING, with fingerprints; compare each with `keys` on that panel
   and approve it on the anchor (`keys approve <name> <fp>`); a new
   panel approves its anchor at its own console first. `status`:
   `pins N approved, M pending`. (An upgrade from rc8 keeps rc8's pins
   approved and lists them once, for review.)
2. Anchor mints ("SEAL: fleet key minted"), wraps ride every 3rd
   tick → members log "fleet key received" → ident line reads
   `seal keyed` fleet-wide. Since 0.74.2-rc7 no panel elects itself
   off the network (one never on it waits 60 s), a new anchor mints
   only once its claim has stood 3 s (two claims that cross step one
   down first: one key, not two), and a panel stepping down keeps
   its key until the anchor's keywrap replaces it ("fleet key
   updated") - rc6 wiped it, leaving that panel keyless until the
   wrap came.
3. Strict is AUTO: each panel enforces the seal the moment it holds
   the key - unsealed state packets drop loudly, and no unsigned fleet
   line runs, key or not. `secure strict off` (per panel, saved)
   reopens the grace window for a bring-up; `secure strict auto`
   closes it again. The automated bench run (`tools/bench/whm_bench.py`,
   BENCH-PROTOCOL T17) checks the door from a laptop.

Known limitations (stated, not hidden)
- A panel without the fleet key (a new one, before its anchor wraps
  it the key) takes unsealed state packets (auto); `secure strict on`
  closes even that.
- Group key ⇒ any keyed member can forge state-plane packets;
  per-origin proof exists only on the command plane.
- KEYWRAP uses the raw X25519 shared secret as the AEAD key
  (no HKDF label). Roadmap: `HKDF-SHA256(shared, "whm-kwrap-v1")`
  to match wh-link discipline; wire-compatible bump when taken.
- The SEAL is a MAC without freshness; replay of sealed state
  outside each type's dedupe/ordering window is possible. The
  step/seq disciplines bound the impact; a per-packet counter under
  the tag is the strict-era upgrade path.
- 1, the bare announce, is unauthenticated (its verified copy since
  0.74.2; keyed panels take claims and clocks from the copy alone since
  rc9); 2/6/7 sealed since rc9, 4 since 0.73, 15 since 0.74.1, 18 since
  it was born (0.74.2).
- A pending identity is the panel's word for itself: compare its
  fingerprint with `keys` on that panel before approving it.

Appendix – primary sources
- `main/sync.c` : `seal_tx` / `seal_rx` · the announce task (IDENT,
  wraps) · the receive task's type-3 door, IDENT and KEYWRAP handlers ·
  `fleet_send` (sign) · `whm_sync_rekey` · `whm_sync_keys_tell`.
  (Line numbers moved too often to cite.)
- `main/crypto_id.c` : identities, pin store, `whm_id_sign/verify`,
  `whm_id_xshared`.
- `main/monocypher.{c,h}` : BLAKE2b keyed, XChaCha20-Poly1305
  lock/unlock, EdDSA, X25519, `crypto_verify16`, `crypto_wipe`.
- `docs/wh-link-spec/` : wh_link.h (SSOT r11) ·
  wh_link_ref_crypto.h · verify.sh (5-stage, rides release gates).

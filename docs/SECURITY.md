# Security model - the Signet and the Seal

## Threat model
LAN-local attacker who can sniff, inject, and replay UDP broadcasts.
Goals: no unauthorized fleet commands; no forged walker/audio state;
key material never in the clear. Out of scope: WiFi/WPA2 compromise,
physical/serial access (the console is root by design).

## Identity - the Signet (0.51.0; approved pins since 0.74.2-rc9)
Each node mints an EdDSA (sign) and an X25519 (exchange) keypair on first
boot; persisted via the NVS broker (hex-encoded; see the 0.55.x saga in
git log for why the broker's front door matters). The signatures are
Monocypher 4's `crypto_eddsa_*`: edwards25519 with BLAKE2b-512 - the
comments say Ed25519, but RFC 8032's Ed25519 hashes with SHA-512 and its
signatures do not verify here (docs/SEAL.md). The public halves ride
type-13 IDENT beacons (anchor ~3 s, members ~15 s), signed since rc9 by
the identity itself.

**A person approves each panel's key** (rc9; until rc8: TOFU, the first
IDENT heard was pinned - one datagram pinned any new name, and the anchor
wrapped the fleet key to it). An identity heard is PENDING - RAM only, 8
at most, listed by `keys` with its fingerprint - until `keys approve
<name> <fp>` at a console (USB, SSH, the paired watch's CONSOLE). On the
anchor an approval tells the fleet (a signed line each member runs only
from its own anchor) and hands the newcomer the list. A new panel
approves its anchor itself, first. An approved pin's key never changes
silently: another key for the name is a MISMATCH, rejected; its exchange
key changes only through an IDENT signed by its key. `keys forget <name>`
on the anchor drops an approved pin fleet-wide and mints a new fleet key
for the panels still approved (a name only pending: just dropped).
Upgrading from rc8 keeps rc8's pins approved and lists them once for
review - all but a pin of the panel's own key (rc8 pinned its own IDENT).

## Commands (control plane)
`[payload 212][nonce8 = issuer TSF][signature 64]` = 284B, same type
byte (receivers distinguish by size). Run only if the issuer is an
approved pin and the signature is its key's; per-issuer nonces in a
+-10s window (a copy of any of the issuer's last 8 accepted nonces is a
silent duplicate, known before the signature is checked; a new one may
be up to 2 s older than its newest). Unsigned 212B frames: since rc9
none runs - refused at the door, counted, and no answer goes back (rc7
and rc8 ran a line that only showed, played or read). Signature checks
are budgeted (10 a second, 20 at once): a flood is dropped unchecked and
counted, and a real line still runs after it. `http token` never crosses
the fleet link.

## State plane - the Seal (0.52.0)
Anchor mints a random 32B fleet key; wraps it per APPROVED peer (rc9:
an approved pin with an exchange key; until rc8: any pinned name) as
type-14 KEYWRAP: `crypto_aead_lock` under the pairwise X25519 shared
secret, fresh 24B nonce, every third housekeeping tick; a keyed member
takes a wrap only from its anchor. The state packets - walker, audio,
media, life edge, DJ, NYE (2/6/7 since rc9) - carry a 16B keyed-BLAKE2b
tag (microseconds each; 30Hz is free). Replay economics ride the
payloads' own monotonic fields (step / tsf). Strict is AUTO since rc9: a
panel drops unsealed state packets the moment it holds the key (until
rc8 the default was grace, open until `secure strict on`). A keyed panel
takes election claims and clocks only from sealed (verified) announce
copies.

## Operations
`keys` (my fp, pk; approved pins; pending identities) - `keys approve
<name> [fp]`, `keys forget <name>`, `keys push [@name]` (anchor) -
`secure` (key present, strict) - `secure strict on|off|auto` - `secure
rekey` (anchor: a new fleet key, wrapped at once) - `status` ident row
(fp | pins N approved, M pending | seal keyed/STRICT) - `sync status`,
its last line: `trust: unsigned= not approved= bad signature= replay=
unchecked (flood)=` - `status brief`, one line per panel for `fleet
status brief`. /fw serves the firmware only to an approved panel that
proves the fleet key from its address, or to the write token.

## Known residuals
- The fleet key lives in RAM only (sync.c, kf_get/kf_set). A panel that
  restarts has none - and takes unsealed state packets (auto) - until its
  anchor's next keywrap, seconds later. An anchor that restarts takes the
  key back from whoever anchored meanwhile if that wrap comes first;
  otherwise, once its claim has stood 3 s, it mints a new one - and the
  write token changes with it. `secure rekey` (rc9) mints one on demand.
- KEYWRAP keys its AEAD with the raw X25519 shared secret (no KDF label;
  docs/SEAL.md).
- A pending identity is the panel's word for itself: compare the
  fingerprint with `keys` on that panel before approving.
- Broker staging key field is 16B: node names must stay <= 10 chars for
  rc8's rollback copies of a pin (rc9's own keys hash the name).
- Crypto: Monocypher 4.0.2 vendored, SHA-256-pinned in the 0.51.0
  commit message.
- The automated bench run (`tools/bench/whm_bench.py`, docs/BENCH-
  PROTOCOL.md T17) checks these doors from a laptop.

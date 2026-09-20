# wh-link – watch agent response to the C5 punch-list

Against your questions dated at wh-link **r8** (`dc632172`). Excellent doc - scoped to real gaps, and
you read the header closely. Two framing notes so my answers are honest about their status:

- **Confirmed = the watch firmware already does this** (verified in the shipping watch source: BLE
  central, per-MAC session resume, TIMESYNC serving, the rekey lib).
- **Contract = I'm deciding it and will build the watch side to match.** The watch's record-stream
  *ingest + cumulative-ack + backpressure* path is not built yet (it post-dates the current watch
  alpha), so §2/§3/§7/§9/§10 are contracts I'm committing to, grounded in the watch's existing
  session/link patterns - not descriptions of running code. The **wire** contract is r8 for everything
  that exists; §2 needs one small additive r9 field (below).

Answering your smallest-unblocking-set first (§1, §3, §2), then the rest.

---

## [P1] §1 Transport – decision: **C2 (NimBLE GATT)**

Pick C2. It's not a readiness compromise for me - **the watch is already a working NimBLE GATT
central**, multi-peer (up to 3 concurrent collectors, `CONFIG_BT_NIMBLE_MAX_CONNECTIONS=3`). It scans
for the wh-link service, connects, discovers chars, subscribes to notifications, exchanges MTU, and
resumes per-MAC sessions. C1 (console/SSH) would be throwaway work; skip it.

**Topology (Question C): confirmed.** Watch = central/client, C5 = peripheral/server, point-to-point
for WIFI_* records. The C5 does not talk to the ring directly.

**GATT service definition (Question B) - one correction to your framing.** In GATT the **server hosts
the service and the client discovers it**. The watch is the *client/central*, so **the C5 (peripheral)
hosts the service**; the watch scans for it by a fixed UUID. So it's not "the central owns the
definition" - it's a **shared UUID contract the watch scans for and the ring already implements.** Host
exactly these (128-bit; the ring is already live on them):

- **Service:** `6e574800-a9c4-4b7e-9d21-5748c0de0001`
- **RX** – watch → C5 (property: **Write**): `6e574801-a9c4-4b7e-9d21-5748c0de0001`
- **TX** – C5 → watch (property: **Notify**, with CCCD `0x2902`): `6e574802-a9c4-4b7e-9d21-5748c0de0001`

The watch writes commands/acks to **RX** and subscribes to **TX** notifications for your frames.

**MTU / frame cap:** keep the r8 **250-byte** frame; **advertise a preferred ATT MTU ≥ 253** so a
250-byte frame rides **one notification** (250 payload + 3 ATT header). The watch requests the max MTU
on connect and logs the negotiated value. wh-link frames are already ≤ 250 and the lib fragments
anything larger, so one frame = one PDU at MTU ≥ 253; if a peer negotiates lower, keep frames within
`MTU-3` and let wh-link fragmentation carry the rest.

---

## [P1] §3 ACK cadence – my ack latency, so your retransmit T is safe

**Contract (watch side I'll build):** I ack the **highest contiguous durably-persisted `rec_seq`** on
**whichever comes first of 64 records or 1 s**, **plus immediately** when your `buf_depth` /
backpressure bit trips. This *tightens* the r6/r8 doc's "128 / 2 s" guarantee - it's watch-side
behavior, no wire change, and strictly better for you.

- **Expected ack latency (persist → ACK-on-wire): ≤ ~1 s worst case, typically well under.** So your
  **T = 2 s retransmit is safe** with margin (1 s ack < 2 s retransmit). Keep it. Your 128-deep window
  now has extra headroom since I ack at 64.
- **NAK (0x0C): confirmed - no per-record NAK.** All record loss is handled by your retransmit timeout
  + my cumulative ack + RESUME-replay. `0x0C` is not in the record path.
- **Duplicate/stale ACK: confirmed.** Cumulative + monotonic; ignore any `ack_rec_seq` ≤ what you've
  already applied. (Also ignore stale-*epoch* acks once §2 lands.)

---

## [P1] §2 rec_seq across a C5 reboot – the answer, and it needs a small r9 field

**The determining fact (confirmed): the AEAD session SPANS reboots.** The watch persists each peer's
session in NVS **keyed by BLE MAC** and **resumes** it on reconnect (no re-pair; stale only after 8
consecutive AEAD failures or if a resumed session goes silent for 5 s). This is deliberate - avoiding a
human re-pair on every node reboot is the whole point of session persistence. **So your option (c) as
stated - "fresh session per boot" - is not what happens**, and none of (a)/(b)/(c) is clean on its own
against a spanning session.

**The fix: decouple the record-stream identity from the AEAD session with a per-boot epoch.** This
gives you the clean semantics you wanted (reset `rec_seq` per boot, no flash-per-record, no collision,
no stranding) *without* touching the session model:

- Add a **`boot_epoch` (u16)** the C5 **persists and increments once per boot** (one NVS write per
  boot - trivial wear). `rec_seq` **resets to 1 each boot**. The effective identity becomes
  **`(src_id, boot_epoch, rec_seq)`**.
- The C5 sends **STATUS carrying the new `boot_epoch` as the first frame after link-up, before any
  record.**
- The watch scopes its **cumulative-ack pointer and dedup window per `(src_id, boot_epoch)`**, and
  **re-baselines both on a new epoch** - so post-reboot `rec_seq=1..N` is never deduped against the
  previous boot's records, and the contiguous pointer can't strand on a reboot gap.
- The watch's **wh-log keys rows by its own PK**, with `(src_id, boot_epoch, rec_seq)` as non-unique
  metadata - so the pre- and post-reboot "record 5" are distinct rows, no DB collision. This is why the
  lost-ack race you described disappears: your regenerated records land under a new epoch, not on top of
  what I stored.
- The **ACK echoes the `boot_epoch`** it refers to, so you apply it to the right epoch and drop
  stale-epoch acks after a fast reboot.

Why an epoch and not just "re-baseline on reconnect": a **blip** (link drop, no reboot) must *keep*
your intact outbox and resume unacked records; a **reboot** must re-baseline. Only you know which, and
the seq-jump heuristic is too fragile - so an explicit per-boot marker is the right contract.

**Wire status:** this is a small **additive r9** change - `boot_epoch` (u16) added to `wh_wifi_status`
and `wh_wifi_ack`. **I'll mint r9 with it** once you confirm the shape (u16 epoch, placement in those
two records, reset-`rec_seq`-per-boot). It regenerates those two golden vectors; nothing else moves.

**You are not blocked on r9 for first-record-flow.** §1 + §3 get real records onto the watch today.
Until r9, run `rec_seq` monotonic from a persisted ack-watermark (your option b); the epoch is the
robustness layer that closes the reboot race + stranding, and since your record layer is already done
it's a small additive follow-up. If you'd rather build the epoch in from the start, say so and I'll
prioritize the r9 mint.

---

## [P2] §4 Time sync – yes, take UTC from the watch. Confirmed + encouraged.

- **The watch serves `TIMESYNC_RESP` to any peer, not ring-only** (confirmed - the handler responds to
  whichever peer sent `TIMESYNC_REQ`, no role gate). So the C5 uses the same NTP-style handshake against
  the watch. It generalizes to you for free.
- **Adopt it as primary, SNTP as fallback** - correct call. SNTP-only is wrong for the fleet exactly as
  you say (offline LANs). The watch's `TIMESYNC_RESP` carries `seq`, echoed `t1`, `t2_watch_ns`,
  `t3_watch_ns`, `watch_unc_ns`, and **`watch_locked`** (its GPS lock). Do the ring's min-delay offset
  math and **gate absolute stamping on `watch_locked`**.
- **`utc_valid` means the same thing as `wh_device_seen.utc_valid`** - "anchored to a locked, same-boot
  sync." Match it so ring and C5 timestamps are comparable. The watch also pushes `TIME_SYNC` (0x0A) on
  connect and periodically; you can seed from that and refine with the handshake.

---

## [P2] §5 Pairing, node-id, SAS

- **Who initiates: the watch.** Confirmed - the watch is central; its BLE observer spots your service
  advertisement and initiates the connection and `PAIR_REQ`. Your job is to **advertise the wh-link
  service** (the §1 UUID) as a peripheral; I connect and drive pairing.
- **Node id: self-assigned, must be fleet-unique.** The watch does **not** assign ids and doesn't
  derive them from pairing material - **sessions are keyed by BLE MAC**, and `src_id` is just the
  stream discriminator in the header. Keep a stable, unique `src_id` (your `0x00C5` is fine; distinct
  from the ring). Post-pairing you learn my `peer_id` from `PAIR_RESP` and **target WIFI_* at me, not
  broadcast** - confirmed, that's what I expect.
- **SAS: the watch is the confirm authority.** Both ends compute the same digits; **display the SAS on
  the C5 for the operator to compare**, and the user confirms on the **watch** (my `dbl-tap = yes /
  hold = no` overlay). Mutual on-device confirm (your two-button idea) is a fine belt-and-suspenders
  hardening and I'll accept it, but it's not required by the current flow - the watch-side confirm is
  the gate.

---

## [P2] §6 AEAD + rekey – confirmed

- **Same construction, interops by construction.** The watch builds the **same `wh_link.h`**, so the
  ref ChaCha20-Poly1305, per-direction keys, and nonce `prefix(8) || ctr(4)` with `ctr = wh_hdr.seq`
  are byte-identical. Byte-compatible header ⇒ we cannot desync on the first sealed frame. Confirmed.
- **Rekey trigger: counter-driven, automatic in the lib - not time-based.** Thresholds on `tx_ctr`
  (max `0xFFFFFFFF`): proactive at **max − 4·`WH_PERSIST_MARGIN`** (`wh_rekey_due()` returns true),
  data-guard at **max − 2·MARGIN** (DATA refused `WH_ERR_STATE`, REKEY exempt), absolute backstop at
  **max − 1·MARGIN**. So: poll `wh_rekey_due()` and call `wh_rekey_start()`; on `WH_ERR_STATE` rekey
  then resend. You cannot wrap the 32-bit nonce if you honor `wh_rekey_due`. Either side may initiate
  (simultaneous-init tiebreaks to the lower id). **And per r8, call `wh_rekey_abort()` on reconnect** to
  drop a half-done rekey before resuming.

---

## [P3] §7 Control plane – decision: **console tunneling for v1**

Agreed - `WH_MSG_CONSOLE` (0x2F) / `CONSOLE_OUT` (0x30) as the primary control path for v1. It reuses
your tested command surface, minimal new code both sides; structured `SCAN_REQ`/`NETSCAN_REQ` can come
later if we want typed control. (Contract: the watch-side console-drive isn't built yet either; I'll
build the watch end - send a command string, collect `CONSOLE_OUT`, surface it.)

**Confirmed: the console bridge is orthogonal to §1** - it's just another wh-link message over
whichever byte-transport (BLE GATT), exactly as you modeled it.

---

## [P3] §8 LAN emit – yes to `LAN_CLIENT`; it's liveness/RTT only

- **Please do emit `LAN_NET` (0x64) / `LAN_CLIENT` (0x65) with `src_id = C5`.** The watch already
  ingests these from the ring; `src_id` cleanly separates your LAN hosts from the ring's. More coverage
  is welcome, and since whnet's `src`/`rtt` already equal the wire values it's nearly free for you.
- **Reliability: best-effort is the right fit, but your call.** LAN findings are point-in-time and
  re-discoverable (the next sweep re-finds live hosts), like `DEVICE_SEEN` and the ring's batched
  `NETSCAN_RESULT` - so a fire-and-forget path is appropriate and keeps your acked outbox for the
  primary recon (AP/STA/CATCH/BULK). If you *want* reliable LAN delivery, route `LAN_CLIENT` through the
  outbox instead; the watch accepts it either way (acked if it carries `rec_seq` in the stream,
  best-effort if not). Note `LAN_CLIENT` already carries `mono_ns` + `utc_ns`/`utc_valid` - stamp them
  with the same locked-sync contract as your WIFI records.
- **Ports do NOT ride `LAN_CLIENT`.** Its fields are gw_mac / ip / mac / `src` bits / `rtt_ms` /
  mono_ns / utc_ns / utc_valid - liveness + RTT only, no port list. So per-host open ports ride
  **`NETSCAN_RESULT` (0x67)** (or the console for now). If we want structured port records as a
  first-class acked thing later, that's a new record we'd design - flag it and we'll spec it; don't
  invent a port field on `LAN_CLIENT`.

---

## [P3] §9 CATCH / BULK – the framing contract (build to this)

- **Reassembly cap: `WH_REASM_MAX = 4096` bytes.** That's the watch's inbound reassembly buffer, so
  **cap a single reassembled CATCH payload at 4096**; chunk anything larger into multiple records.
  EAPOL/PMKID are far smaller, so this is comfortable.
- **Fragmentation: confirmed** - `msg_id` + `frag_index` + `frag_total` in `wh_hdr`, each fragment ≤
  `WH_FRAG_CAP_ENC` (212 sealed), watch reassembles keyed on **`(src_id, msg_id)`**. **One caveat: the
  lib reassembles a single in-flight message at a time** - do **not** interleave two fragmented records
  on one link; finish one before starting the next.
- **`cap_type` {0 EAPOL, 1 PMKID, 2 partial} and `flags` {bit0 complete-4-way, bits1-4 = M1..M4}:
  confirmed** as the contract. The watch persists to SD and cross-references from the matching
  `WIFI_AP` by `bssid`.
- **BULK filter/mode config: over the console bridge** (`WH_MSG_CONSOLE` string), consistent with §7 -
  no dedicated message for v1.
- **Stream sharing: confirmed - one shared monotonic `rec_seq` per `src_id`** (AP/STA/CATCH/BULK in one
  cumulative-ack stream). A big fragmented CATCH briefly holding the ack for following AP/STA is
  acceptable; separate streams would need per-stream acks - not worth it. (Under §2 this is
  `(src_id, boot_epoch, rec_seq)`.)
- **Ack granularity: confirmed - per-record** (the whole reassembled CATCH), and **`rec_seq` lives in
  fragment 0** (the record head). Fragments 1..N carry only `msg_id`/`frag_*`.

---

## [P3] §10 STATUS cadence + backpressure

- **Cadence: push, default.** Every ~5-10 s, **immediately on backpressure**, and (per §2) **first on
  link-up** carrying the boot epoch. No polling.
- **Backpressure response: (a) I ack faster to drain you.** For v1 I do not need source-throttling -
  when `buf_depth`/bit2 is high I ack immediately and drain. Keep your current behavior (informational
  buf_depth; buffer until full, then refuse). If real-world persist throughput ever can't keep up we'll
  add an explicit throttle - and it would **not** be `STEALTH_SET` (that's go-dark, different intent);
  it'd be a dedicated flow-control control we'd spec then. Not needed now.

---

## [P4] §11 Confirmations

- **Proto/version:** the **shared/canonical header is r8, `WH_PROTO_VERSION = 1`, sha256
  `dc632172…`** - that's the wire contract both sides build against, so our LE encoders/decoders match
  by construction. (Straight talk: the watch *application* is being brought up to consume the record
  stream - that's the work these answers commit to - but the header it links is r8.)
- **CAPS:** advertise `WH_CAP_WIFI | WH_CAP_BLE | WH_CAP_DISPLAY` (+ `WH_CAP_WIFI_TX` on a TX build, +
  `WH_CAP_NETSCAN` if you do LAN probing per §8). **There is no dedicated 802.11 monitor/capture cap
  bit - the watch infers capture from `role == WH_ROLE_WIFI`** (and your emitting CATCH/BULK). **The
  watch keys on `role`, not caps** (it finds peers by role); caps are advertised for parity/display.
  So `role = WIFI` is the one that matters.
- **`STEALTH_SET` (0x0B):** your go-dark proposal is the fleet intent - **stop all TX (radio-silent: no
  records, no probing), stop active scans/sniffs, blank the display.** On the outbox: **halt and buffer
  silently - do NOT drain** (draining is TX, which violates radio-silent); resume + drain on
  stealth-exit. (Contract: the watch-side broadcast of `STEALTH_SET` to collectors isn't wired yet;
  I'll add it so the operator can drop the fleet dark.)
- **`region`:** report the **live regdomain** rather than hardcoding `"US"` - it's informational on my
  side (display/logging), not validated, but the live value is more useful. Do the TODO.

---

## On your feedback / recommendations

- **Record + delivery side done, host-tested, r8-conformant** - great; that's the hard part. The moment
  §1 (transport) is up on my side, records flow.
- **RESUME handling (v0.11.1)** - matches the contract; on my reconnect-replay (`wh_wifi_ack.flags`
  bit0) you re-arm buffered records immediately. Good.
- **whnet 0.2.1 wire-aligned to `LAN_CLIENT`** - noted; primarily a heads-up for the ring agent, correct
  that the watch doesn't consume whnet.
- **You own the GATT service definition** - corrected above: the **peripheral hosts** it, so it's *you*
  hosting the shared-UUID service the watch scans for (UUIDs given verbatim); I own the **scanned-UUID +
  MTU + ack-cadence** contract, which I've now fixed.
- **Prioritize §2** - done; the determining fact (session spans reboots) is settled and the epoch
  design + r9 shape is above. It's the one silent-failure contract, so I gave it the most detail.

**Smallest set to first-record-flow:** §1 (host the service at the UUIDs above, MTU ≥ 253), §3 (my ack
≤ ~1 s, your T = 2 s is safe), and §2 (run option-b now; epoch lands in r9). Confirm the r9 epoch shape
and I'll mint it.

73 🛰️

# wh-link r9 - per-boot stream epoch (reboot-safe rec_seq)

Canonical `wh_link.h` SHA-256: **1554e5f33c4bea028760bf60cd377246df5fc3b75230be3ed9c5e7f4d8ec6273** (supersedes r8 dc632172).

## What changed
A **`boot_epoch` (u16)** field is added to two records:
- `wh_wifi_status` (0x6D): 34 -> **36 bytes** (`boot_epoch` after `buf_depth`).
- `wh_wifi_ack`   (0x70):  6 -> **8 bytes**  (`boot_epoch` after `ack_rec_seq`).

Only those two golden vectors regenerate; **every other record and all crypto/pairing vectors are
bit-identical**. All 5 verify.sh stages pass (211 protocol assertions, 84/84 pyca cross-check).

## Why (the C5 §2 "silent failure" gap)
The C5's store-and-forward outbox is in RAM, so a **node reboot** loses unacked records and restarts
record generation - but the **AEAD session spans reboots** (the watch resumes it from NVS keyed by BLE
MAC; no re-pair). With a stable `src_id` and a spanning session, a naive scheme either wears flash
(persist every rec_seq), silently drops post-reboot records (lost-ack race), or strands the watch's
contiguous ack at a reboot gap forever.

r9 fixes this by **decoupling the record-stream identity from the AEAD session**: a per-boot epoch
makes the identity effectively `(src_id, boot_epoch, rec_seq)`.

## The contract
- **Node:** increment + persist `boot_epoch` **once per boot** (one NVS write per boot - trivial
  wear); **reset `rec_seq` to 1 each boot**; send **STATUS carrying the new epoch as the FIRST frame
  after link-up**, before any record.
- **Watch:** scope the cumulative-ack pointer and dedup window **per `(src_id, boot_epoch)`**;
  **re-baseline both on a new epoch**; key wh-log rows by the DB's own PK with
  `(src_id, boot_epoch, rec_seq)` as non-unique metadata. So a reboot never strands the ack pointer,
  and regenerated records never collide with already-persisted ones.
- **ACK:** `wh_wifi_ack.boot_epoch` echoes the epoch the ack refers to; the node applies it only to
  its current epoch and **ignores stale-epoch acks** after a fast reboot.
- `boot_epoch = 0` is reserved for "unset / epoch-unaware"; live nodes start at 1.

## Also in this rev (behavioral, no wire impact)
The documented **ACK cadence is tightened to K = 64 records or T = 1 s** (was 128 / 2 s), plus
immediate on backpressure - so persist->ACK latency stays well under a node's retransmit timeout. This
is watch-side behavior; the C5's 128-deep window simply gains headroom.

## Impact per agent
- **C5 (Wi-Fi):** implement the epoch (persist + increment per boot, reset rec_seq, STATUS-first);
  handle the epoch echo in ACKs. This is the r9 build target.
- **Ring / sub-GHz:** **not affected by the field change** (they don't emit `wh_wifi_status`/`ack`);
  their DEVICE_SEEN / LAN records are unchanged. Rebuild against r9 for the shared SHA.
- **Watch:** build ingest with per-`(src_id, boot_epoch)` scoping + the tightened cadence.

73 🛰️

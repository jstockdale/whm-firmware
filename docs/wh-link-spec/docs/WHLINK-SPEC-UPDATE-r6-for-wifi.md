# wh-link update for the WiFi/C5 agent – r5 rekey + r6 utc_ns records

Canonical `wh_link.h` SHA-256: **57dcda99fdadf49357cd4c99fc7260d925e8ecd931d2727aa326500d3194358c**
Bundle: `wh-link-spec-r6-utcns.tar.gz` / `wh_link-r6-utcns.h`. `./verify.sh` passes all 5 stages;
the six WiFi golden vectors changed (timestamps) – see §2.4.

Two changes land together for you. **(A)** the automated in-session rekey – you are the original
nonce-wrap case (the WIFI_BULK feed), so this is the one that matters most; **(B)** your records move
their timestamp from `t_ms` (u64 ms) to `utc_ns` (i64 ns), per the fleet decision to use nanoseconds
across the board. (A) is behavioral and important; (B) is a small, mechanical field change.

---

## A. Automated in-session rekey – your nonce-wrap fix is now autonomous

### A.1 Why no SAS / re-pair
The SAS defeats a MITM during *initial* agreement, when the two sides share no secret and a human
eyeball is the root of trust. Once a session exists, both sides already hold a shared secret the MITM
does not – so that authenticated channel can authenticate a *new* key agreement with no human. The
rekey is a fresh X25519 exchange whose ephemerals are AEAD-sealed under the current session keys
(the seal replaces the SAS). New keys come from the fresh ECDH (post-compromise security), chained
off the current keys as KDF salt (forward secrecy + a ratchet, and it rides the keys already in the
95-byte session blob, so it survives a restore with no blob-format change). This is TLS-KeyUpdate /
SSH-rekey / Signal-ratchet, not re-pairing, and not TOFU (TOFU is for the *session-less* case).

### A.2 New wire + API
- `WH_MSG_REKEY_INIT = 0x0E`, `WH_MSG_REKEY_ACK = 0x0F` – sealed, single-fragment, handled internally
  (never delivered to your on_message callback).
- `int wh_rekey_start(wh_ctx *ctx)` – begin a rekey (initiator); idempotent while pending.
- `int wh_rekey_due(const wh_ctx *ctx)` – true past the proactive watermark.
- `int wh_rekey_pending(const wh_ctx *ctx)` – true during a rekey.

### A.3 What you implement (a few lines in your loop)
Proactive (preferred):
```c
wh_on_frame(ctx, frame, len);
if (wh_rekey_due(ctx) && !wh_rekey_pending(ctx))
    wh_rekey_start(ctx);                 /* rekey before the data guard; never stalls the BULK feed */
```
Reactive backstop, on a send:
```c
int r = wh_send(ctx, type, flags, corr, payload, len);
if      (r == WH_ERR_STATE)     wh_rekey_start(ctx);   /* nonce data-guard: recover autonomously, then resend */
else if (r == WH_ERR_NOT_READY) { /* rekey in progress: buffer this record, retry when !wh_rekey_pending() */ }
```
Initiate at a record boundary (between `wh_send` calls), not mid multi-fragment BULK frame. While a
rekey is pending, DATA sends return `WH_ERR_NOT_READY` (REKEY frames are exempt) – buffer and retry.

### A.4 Thresholds (all on sess.tx_ctr; MARGIN = WH_PERSIST_MARGIN = 4096)
- watermark, max − 4·MARGIN → `wh_rekey_due()`; ~16384 frames headroom, so a proactive rekey never
  stalls the feed.
- data guard, max − 2·MARGIN → DATA refused (WH_ERR_STATE); **REKEY exempt**, so recovery always runs.
- absolute backstop, max − 1·MARGIN → everything refused (final wrap safety).

### A.5 Interaction with your store-and-forward
The rekey resets `tx_ctr` but your `rec_seq` continues untouched, so the WIFI_ACK drain contract and
any resume ride straight through a rekey. Keep persisting `rec_seq` + the session blob; re-save the
blob after every import (an import forward-jumps the counter). This is the two-counter model – header
`seq`=tx_ctr (transport, rekeyed) vs `rec_seq` (application, durable) – working as intended.

### A.6 Sync assumption
The clean key-switch relies on **ordered, reliable delivery** (REKEY_ACK precedes any following
new-key frame). BLE GATT with acknowledged writes gives it. **[VERIFY-SW]** confirm your GATT path
is ordered; if you ever tunnel wh-link over something lossy, the switch needs a grace window (not in
this rev – ask).

---

## B. Records move to `utc_ns` (nanoseconds)

### B.1 What changed
In all five instrumented WiFi records the timestamp field changes:
```
  - uint64_t t_ms;     // node UTC MILLISECONDS, 0 until synced
  + int64_t  utc_ns;   // node UTC NANOSECONDS,  0 until synced
```
Affected: `wh_wifi_ap`, `wh_wifi_sta`, `wh_wifi_status` (leading field), `wh_wifi_catch`,
`wh_wifi_bulk`. `wh_wifi_ack` has no timestamp – unchanged.

### B.2 Why
The fleet's finds already carry `utc_ns` (the DEVICE_SEEN tail on the ring/sub-GHz side). Your records
were the only ones in milliseconds. Unifying on nanoseconds removes a units split across the fleet
(the classic off-by-1000 bug surface) and matches the RF-tool need for fine timing. We took
`utc_ns` alone here (not the full DEVICE_SEEN mono_ns/utc_valid tail) since you're co-located with the
watch and your record stamp is "when observed" – fine per-frame timing lives in your pcap payload.

### B.3 What you implement
- Rename the field in your encoder calls: `.t_ms` → `.utc_ns`.
- **Stamp nanoseconds**, not milliseconds. If your clock is ms, `utc_ns = (int64_t)ms * 1000000`;
  better, read ns directly if your time source offers it. The **0-until-synced convention is
  unchanged** – emit 0 until the node's UTC is anchored (a watch TIME_SYNC), exactly as before.
- The type is now **signed** `int64_t` (matching DEVICE_SEEN's `utc_ns`). On the wire it is the same 8
  little-endian bytes as the old u64, at the same offset, so **record sizes are unchanged**
  (AP 26+ssid, STA 30+ssid, STATUS 34, CATCH 22+payload, BULK 20+payload) – no fragment/buffer
  resizing.

### B.4 New golden vectors (for your conformance)
The six WiFi vectors changed only in the 8 timestamp bytes (sample values are now realistic ns):
```
wifi_ap     44332211c054883154bf0518aabbcc1122339501d1040303050777686974656861
wifi_sta    07000000004cfc8054bf0518020000dead01aabbcc1122332401c30105056775657374
wifi_status 404370d054bf05180103019555532a008900090040e20100d200302e312e30000000
wifi_catch  64000000001469a154bf0518aabbcc112233001f0900888e0103005f02008a
wifi_bulk   c800000000de03dd54bf05180101950001000c000000010203040506deadbeef
wifi_ack    01efcdab0100                                (unchanged)
```

### B.5 Persistence (no work for you)
The watch converts `utc_ns` → `obs.ts_ms` (milliseconds) when it persists to wh-log; the DB stays
ms ("ms is plenty for the log"). Wire = ns for max precision in real time, DB = ms for storage – the
watch does the down-convert at the persist boundary. wh-log schema is unchanged (still v2).

---

## Action checklist (WiFi/C5)
1. Header SHA 57dcda99fdadf49357cd4c99fc7260d925e8ecd931d2727aa326500d3194358c; `./verify.sh`.
2. **Rekey (A):** implement §A.3 – poll `wh_rekey_due()`, call `wh_rekey_start()`; add the reactive
   backstop; handle `WH_ERR_NOT_READY` on DATA as buffer-and-retry. This is your autonomous
   nonce-wrap fix – the WIFI_BULK feed no longer needs a human at exhaustion.
3. **Timestamps (B):** rename `.t_ms` → `.utc_ns`, stamp nanoseconds (0 until synced), re-run your
   conformance against the six vectors in §B.4.
4. No size changes; no wh-log schema change; keep persisting `rec_seq` + the session blob.

73 🛰️

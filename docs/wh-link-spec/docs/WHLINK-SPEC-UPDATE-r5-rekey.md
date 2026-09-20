# wh-link update r5 – AUTOMATED in-session rekey (ring + sub-GHz agents)

Canonical `wh_link.h` SHA-256: **12985e644ca4a374855b5a4ec1c23a95436ea89f69afb8ebd622570021238942**
Supersedes r4-wifi (d8e096c8). Bundle: `wh-link-spec-r5-rekey.tar.gz` / `wh_link-r5-rekey.h`.
`./verify.sh` passes all 5 stages; the pairing vectors are byte-identical to r4 (this change adds
messages + code paths, it does not alter any existing wire format, record, or the session blob).

**This revises the nonce-wrap story in the r4 spec (§2.3/§2.5).** r4 told you WH_ERR_STATE meant
"stopped until a human re-pairs (SAS)", with TOFU as the eventual fix for unattended nodes. That
caveat is now **resolved**: the session rekeys itself, no human, no SAS, no persistent identity.
The guard behavior for DATA is unchanged; what's new is a recovery path that was missing.

---

## 1. Why this needs no SAS (the crux)
The SAS (numeric comparison) exists to defeat a man-in-the-middle during the *initial* key
agreement, when the two sides share no secret yet – the human eyeball is the root of trust that
binds the two ephemerals. **Once a session is established, both sides already hold a shared secret
the MITM does not.** That existing authenticated channel can therefore authenticate a *new* key
agreement with no human in the loop – exactly what TLS 1.3 KeyUpdate, SSH rekey, and the Signal
double ratchet do. Re-pairing from scratch (and TOFU, which is about bootstrapping trust with *no*
prior session) is the wrong tool for nonce-wrap, because nonce-wrap happens on a *live* session.

So the rekey is a fresh contributory X25519 exchange whose ephemerals are **AEAD-sealed under the
current session keys**. The seal is the MITM defense (an attacker without the current keys cannot
inject or read the new ephemerals) – it replaces the SAS. The new keys come from the fresh ECDH
(post-compromise security: even if an old key leaked, the attacker doesn't have the new ephemeral
privates), chained off the current keys as the KDF salt (a ratchet: each rekey depends on the prior
session, and because the salt is the current keys – which are already in the persisted session blob
– a rekey survives a reboot/restore with no extra stored state).

Properties: forward secrecy, post-compromise security, and – the point – **autonomous**: no human,
no SAS, no long-term identity.

---

## 2. New wire + API
Two new control messages, both **sealed** (require an established session), single-fragment,
handled internally (never delivered to your on_message callback):
- `WH_MSG_REKEY_INIT = 0x0E` – initiator's fresh X25519 ephemeral (32 B).
- `WH_MSG_REKEY_ACK  = 0x0F` – responder's fresh X25519 ephemeral (32 B).

Three new calls:
- `int wh_rekey_start(wh_ctx *ctx)` – begin a rekey as initiator (generates the ephemeral, sends
  REKEY_INIT, quiesces DATA tx). Idempotent while a rekey is pending.
- `int wh_rekey_due(const wh_ctx *ctx)` – true once tx_ctr crosses the proactive watermark.
- `int wh_rekey_pending(const wh_ctx *ctx)` – true while a rekey is in flight.

The exchange completes on the next round-trip (REKEY_INIT → REKEY_ACK); both sides then switch to
the new keys and reset tx_ctr to 0.

---

## 3. The caller model (this is what you implement)
Two triggers, both trivial:

**(a) Proactive (preferred) – poll wh_rekey_due() in your event loop:**
```c
wh_on_frame(ctx, frame, len);           /* your normal receive path */
if (wh_rekey_due(ctx) && !wh_rekey_pending(ctx))
    wh_rekey_start(ctx);                 /* rekey well before the data guard; never stalls data */
```

**(b) Reactive (belt-and-suspenders) – on WH_ERR_STATE from a send:**
```c
int r = wh_send(ctx, type, flags, corr, payload, len);
if (r == WH_ERR_STATE) {                 /* nonce data-guard: session exhausted */
    wh_rekey_start(ctx);                 /* recover autonomously; resend after it completes */
} else if (r == WH_ERR_NOT_READY) {
    /* a rekey is in progress: hold this DATA and retry once wh_rekey_pending() clears */
}
```

While a rekey is pending, `wh_send` returns **WH_ERR_NOT_READY for DATA** (REKEY frames are exempt).
Buffer that data and retry when `wh_rekey_pending()` returns false. A rekey is one round-trip, so the
pause is brief. **Initiate at a message boundary** (between wh_send calls), not mid-multi-fragment
message.

That's it. No SAS callback, no user confirmation, no re-pair. On the ring and the sub-GHz node this
is a few lines in the main loop.

---

## 4. The three thresholds (why the rekey can always run)
All on `sess.tx_ctr`, all relative to the u32 max, MARGIN = `WH_PERSIST_MARGIN` = 4096:
- **watermark, max − 4·MARGIN** → `wh_rekey_due()` turns true. Proactive trigger; ~16384 frames of
  headroom remain, ample for the handshake, so a proactively-triggered rekey never stalls data.
- **data guard, max − 2·MARGIN** → DATA is refused with **WH_ERR_STATE**. REKEY frames are **exempt**,
  so even if you blew past the watermark, `wh_rekey_start()` still goes out and recovers you.
- **absolute backstop, max − 1·MARGIN** → *everything*, including REKEY, is refused. Final wrap
  safety; the MARGIN gap between it and the data guard bounds rekey retries. You should never reach
  this if you honor (a) or (b).

---

## 5. Synchronization (what the header guarantees, and the one assumption)
The initiator quiesces its DATA tx between REKEY_INIT and REKEY_ACK (§3), so there are no in-flight
initiator data frames to strand when the responder switches keys. The responder sends REKEY_ACK
under the *old* key, then switches; the initiator switches when it receives REKEY_ACK. This is clean
**provided the transport delivers in order and reliably** – REKEY_ACK must arrive before any
new-key frame that follows it. BLE GATT with acknowledged writes gives you this. **[VERIFY-SW]**
confirm your link is ordered/reliable; if you ever run wh-link over a lossy/unordered carrier, the
switch needs an added grace window (talk to me – it's not in this rev).

Simultaneous init (both sides cross the watermark and call `wh_rekey_start` at once) is handled: the
lower `local_id` wins as initiator, the other side adopts it as responder. Converges to one session
in a single round-trip. (Tested.)

---

## 6. Relevance to your node
- **SUB-GHZ (continuous collector): this is your resolution.** You were the material nonce-wrap case
  (~2–3 months at a few-hundred fps). With r5 you rekey autonomously: poll `wh_rekey_due()` in your
  loop, and you never re-pair, never need a human, never stall. Implement §3(a) – it's the whole fix
  for your unattended-uptime problem.
- **RING (interactive): trivial.** Add the §3(a) two lines for correctness; you'll effectively never
  hit the watermark, but the code path is there and costs nothing.

---

## 7. What did NOT change (so you don't churn)
- Your record wire formats (DEVICE_SEEN/LAN/NETSCAN and the sub-GHz `wh_subghz_seen` tail): unchanged.
- Timestamps: unchanged – keep your `utc_ns`/`mono_ns` tail (finer than the wifi records' ms; see the
  r4 spec §5). The wifi timestamp representation is under separate review; it does not touch you.
- The **session blob** (`WH_SESSION_BLOB_LEN` = 95): unchanged. The rekey deliberately chains off the
  keys already in the blob, so persistence/restore is unaffected and you do NOT need to migrate
  stored sessions.
- wh-log schema (still v2): unchanged.

---

## 8. TOFU – scope narrowed, not gone
r4 framed TOFU as the fix for unattended nonce-wrap. **It isn't needed for that anymore** – r5 solves
nonce-wrap. TOFU's remaining, narrower job is the genuinely *session-less* case: first-ever contact,
or recovery after a session is lost entirely (blob wiped, peer forgot us), where there is no current
key to authenticate a rekey and today a human must run the SAS. That's a real but separate item, and
it still needs the fleet trust-model decision (per-device identity keypair + pinned-peer store). It
is no longer on the critical path for keeping an unattended node alive.

---

## 9. Action items
**SUB-GHZ**
1. Header SHA 12985e644ca4a374855b5a4ec1c23a95436ea89f69afb8ebd622570021238942; `./verify.sh`.
2. Implement §3(a): poll `wh_rekey_due()`, call `wh_rekey_start()`. Add §3(b) as backstop.
3. Handle `WH_ERR_NOT_READY` on DATA as "rekey in progress, buffer + retry".
4. You can now drop any interim supervised-re-pair / reboot-cycling plan from the r4 spec – the node
   sustains itself.
5. No record, timestamp, blob, or DB changes.

**RING**
1. Header SHA 12985e644ca4a374855b5a4ec1c23a95436ea89f69afb8ebd622570021238942; `./verify.sh`.
2. Add the §3(a) two lines for completeness. Academic for you.
3. No other changes.

**Both:** the nonce guard is still the guarantee (it will not let a nonce repeat); r5 makes hitting
it *recoverable without a human*. Poll `wh_rekey_due()` and you'll rekey before you ever get refused.

73 🛰️

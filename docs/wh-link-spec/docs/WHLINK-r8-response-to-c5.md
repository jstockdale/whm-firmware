# wh-link r8 – response to the C5 Wi-Fi node punch-list

Against your review of r6-utcns 57dcda99. Canonical is now **r8 dc632172dc6075d25ccc0b5051c4ed419f68481aa25fed353212fab6c2da15d2**. Thanks for the depth - the
rekey audit (simultaneous-open convergence traced, security boundary correctly called as the
TLS-KeyUpdate limit) and the hand-verified record layouts are exactly the review this needs.

## P1 – Ack cadence during a healthy session  → ANSWERED, documented in the WIFI_ACK contract
Yes, the loop is real and watch-driven; you're passive and just raise `buf_depth`. Contract now in
the header:
- The watch acks the highest contiguous **durably-persisted** rec_seq on whichever comes first of
  **K = 128 records** received or **T = 2 s** since its last ack, **plus** an immediate ack when
  `wh_wifi_status.buf_depth` crosses a high watermark (backpressure).
- So your unacked window stays <= K in steady state. **Size the ring for K + one ack-RTT of peak
  arrivals**, and set the backpressure watermark below that (≈75% is fine). K/T are the watch's
  guarantee, not wire fields - no format change.

## P1 – rec_seq origin / ack_rec_seq == 0  → CONFIRMED (your proposal)
`rec_seq` starts at **1**; `ack_rec_seq == 0` means **"nothing durably persisted yet."** Documented
in the header. Resume from ack+1 as you have it.

## P2 – Disconnect during the rekey round-trip  → FIXED in the shared header (see WHLINK-r8-rekey-rollback.md)
The gap is real and I implemented your fix shape. Honest framing first: bilateral atomic key-commit
over a lossy link is impossible (two-generals), so this isn't perfect - it shrinks the window from
"whole rekey + undefined persist timing" to **~1 RTT**. Mechanism: keep the previous session live
until a new-key frame confirms the peer switched; roll back on an old-key frame; **persist the
confirmed session**, not the unconfirmed new keys. A reboot in the sub-RTT asymmetric-confirm window
is the irreducible residual - **TOFU (autonomous re-pair) backstops it**, so no human is needed even
there.

New call for your loop: **`wh_rekey_abort(ctx)`** - call it on reconnect to drop a stale pending
rekey (INIT sent, ACK never arrived), then `wh_rekey_start()` to retry. A rekey that already
switched needs no action; it self-heals on the next frame.

## P2 – rec_seq wrap (long-horizon)  → NO WIRE CHANGE NEEDED; comparisons are modular
u32 is fine. All rec_seq comparisons (cumulative ack, gap detection) are **modular** - TCP-style
`seq_gt(a,b) = (int32_t)(a-b) > 0`. The unacked window is bounded by the ack cadence (~128) far
below 2^31, so wrap is transparent: (src_id, rec_seq) stays unique within any live window, and the
wh-log row uses its own key so a wrap never collides in the DB. Documented in the header. No u64
widen / epoch unless a future case needs a globally-unique-forever id - if it does, that's an epoch
field, not a reset.

## Section 4 – your node-side commitments: all confirmed
role=WH_ROLE_WIFI + caps as listed (+WIFI_TX on TX, no SD); AP/STA/STATUS/CATCH/BULK against the
in-hand codec with utc_ns from a locked TIMESYNC anchor (0 until locked); WIFI_CATCH with ACK_REQ;
rec_seq-keyed ring, free on cumulative ack, resume ack+1, (src_id,rec_seq) dedup; rekey loop on
`wh_rekey_due`/`wh_rekey_start`, WH_ERR_STATE -> rekey+resend, WH_ERR_NOT_READY -> buffer+retry;
persist rec_seq + 95-byte blob, re-save after every import; ordered/reliable GATT; SAS-on-display,
pairing via BROADCAST peer. That's the contract - build to it. (One add for your rekey loop: also
call `wh_rekey_abort` on reconnect, per P2 above.)

## Section 2 – forward-looking (noted)
- **TOFU privacy**: agreed the trust-model call is as much privacy (on-air linkability, NVS storage,
  rotation/revocation vs the rotating-pseudonym goal) as crypto. It's now doubly load-bearing - the
  cold-start path AND the rekey-rollback residual backstop - so it's John's call to make explicitly.
- **WIFI_STA assoc_bssid**: your node-side direct read (data frame carries station MAC + BSSID) is
  higher fidelity than the watch's co-occurrence inference. Good candidate for a future record rev;
  it's additive (an optional field), so it waits for a rev that touches the STA record.
- **Bundle hygiene**: already fixed - r7/r8 bundles ship the complete buildable tree (ref crypto,
  crosscheck.py, C++ TUs) plus all spec docs, and I extract-and-run verify.sh before every delivery.
  The SHA256 manifest still covers wh_link.h (the canonical artifact); I can extend it to all files
  if you'd prefer a full manifest.

## Section 3 – Console/SSH package
Confirmed: I'll send `wh-console-ssh-r1.tar.gz` + `PSRAM-PLACEMENT.md` when you reach the C2/console
surface (SPEC step 4+). Not needed for record streaming, pairing, or store-and-forward. Your
register-mode-AES-vs-internal-buffers `[VERIFY-SW]` is yours to settle on the C5.

73 🛰️

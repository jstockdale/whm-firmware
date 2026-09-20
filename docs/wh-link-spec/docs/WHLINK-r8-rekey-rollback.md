# wh-link r8 – rekey rollback safety (shared-header; ring / sub-GHz / Wi-Fi)

Canonical `wh_link.h` SHA-256: **dc632172dc6075d25ccc0b5051c4ed419f68481aa25fed353212fab6c2da15d2** (supersedes r7-lanconst 2a07a28b).

## What changed and why
The autonomous in-session rekey (r5) switches the responder to the new keys when it processes
REKEY_INIT, and the initiator when it processes REKEY_ACK. A disconnect landing in the ~1-RTT
window *between* those two events left the sides on different keys, and recovery depended on
**undefined** watch-side persist timing - in the bad case it forced a re-pair (SAS), the exact
human-in-the-loop failure autonomous rekey exists to avoid. The C5 node flagged this (the BLE
instance of the lossy case the spec's A.6 defers).

**Bilateral atomic key-commit over a lossy channel is impossible** (two-generals), so this can't be
made perfect. r8 shrinks the vulnerable window from "the whole rekey + undefined persist timing" to
"~1 RTT," which is as good as the physics allows:

- On the key switch, the previous CONFIRMED session is **retained** (`rekey_prev`, `rekey_unconfirmed`).
- A frame that opens under the NEW keys proves the peer switched -> the rekey is **confirmed** and
  the retained session is dropped.
- A frame that opens under the PREVIOUS keys means the peer never switched (its ACK/our ACK was
  lost) -> **roll back** to the retained session. Both sides converge on the last good session, no
  re-pair. The rekey simply re-triggers later.
- **Persistence follows the confirmed session**: while unconfirmed, `wh_session_export` writes the
  retained session (not the new keys), so a reboot mid-rekey restores a session the peer still
  holds. Exception: a rekey triggered by nonce exhaustion leaves the old session past the import
  guard, so there the fresh session is persisted instead (the old one is spent anyway) and live
  recovery leans on the receive-path rollback.

## No wire change
REKEY_INIT / REKEY_ACK are byte-identical to r5. This is internal state + persist timing only. All
pairing and record golden vectors are unchanged; verify.sh is green (211 protocol assertions incl. a
new rollback suite: confirm-on-new-frame, responder-switch-then-rollback, reboot-in-window).

## API addition
```c
int wh_rekey_abort(wh_ctx *ctx);   /* drop a not-yet-switched rekey (INIT sent, no ACK) */
```
Call it on reconnect (or a rekey timeout) to clear a stale pending rekey so DATA flows again and a
fresh rekey can start. A rekey that already switched is NOT aborted - it self-heals on the receive
path (confirm or roll back). Existing `wh_rekey_start/due/pending` are unchanged.

## Residual (~1 RTT) and its backstop
If a reboot lands in the sub-RTT window where one side has confirmed+persisted the new session and
the other has not, their persisted blobs differ and they can't resync without a re-pair. This is the
irreducible two-generals residual (tens of ms, per rekey, months apart, per node). It is exactly the
case **TOFU** (autonomous re-pair from a persistent identity) backstops: rollback handles the common
cases, TOFU handles the rare residual without a human. Together they close the unattended failure.

73 🛰️

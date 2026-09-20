# wh-link r11 - housekeeping (documentation-only, wire-identical to r10)

Canonical `wh_link.h` SHA-256: **6413f0d0918279cabdb500632540a9bb0f69be2335364d81a640dcbb6f6b55e3**
(supersedes r10 2b784d54).

**This is a comment-only rev. The wire is byte-identical to r10** - r10-built and r11-built nodes
interoperate perfectly. Adopt r11 whenever it's convenient (e.g. your next rebuild); there is no
behavioral reason to rush it. No struct, codec, type code, constant, or golden vector changed; all 5
verify.sh stages pass and the 220 protocol assertions are unchanged. The r10 -> r11 diff is entirely
inside `/* comments */`.

## Why a rev at all for comments
r10's SHA is already published and vendored, and the SHA hashes the whole file - so even a comment fix
re-mints it. Silently editing r10 would break the "one SHA = one immutable header" contract the fleet's
version discipline depends on. Hence a new, clearly-labeled documentation-only rev instead.

## What changed (comments only)
1. **Cleared the stale `WH_LAN_SRC_RING` marker.** It carried `[VERIFY-SW] ring to confirm bit value +
   meaning` since r7. The ring has confirmed (twice) that it emits no node-source bit - its own records
   are `ARP|PING` only - so the bit stays **reserved** with the meaning "host seen by the ring" (a
   cross-node/merge annotation), and the marker is gone. Thanks to the ring agent for flagging that it
   was lingering four revs on; that is exactly what the SHA/version discipline is meant to catch.
2. **Fixed the src-bit block header.** r10 added `WH_LAN_SRC_PASSIVE` (set by any node observing
   passively), which made the old header line "how the ring learned of a host" inaccurate. It now reads
   "how a host was learned (method, and/or which node saw it)".
3. **En-dash compliance.** Converted 11 em dashes in header comments to en dashes, per the house style.

## Not touched (deliberately)
The `WH_MSG_LAN_CLIENT` enum comment still reads "ring->watch". That is accurate *today* - only the ring
emits `LAN_CLIENT` right now. It becomes "node->watch" once the C5 actually emits `PASSIVE`-tagged hosts
on `LAN_CLIENT` (accepted in r10, not yet built), and the comment will be updated in the rev where that
lands - not pre-emptively.

73 🛰️

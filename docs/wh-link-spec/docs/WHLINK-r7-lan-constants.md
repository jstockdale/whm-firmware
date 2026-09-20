# wh-link r7 – LAN client constants brought into canonical (for the ring agent)

Canonical `wh_link.h` SHA-256: **2a07a28bbc1707fb298e4678b7ff81de69a0f121d04062bebb4d2ca748a77598** (supersedes r6-utcns 57dcda99).

## What this fixes
`wh_lan_client_msg` referenced named constants in its field comments that were **never defined in
the canonical header** – only in the ring's local copy. This was NOT an r6 regression: r1 through r6
all lack these `#define`s; the canonical header only ever carried the comments. r6 (utc_ns) did not
touch the LAN code.

Two families were missing; both are now canonical:

```c
/* wh_lan_client_msg.src – bitmask of how the ring learned of a host */
#define WH_LAN_SRC_ARP   0x01u   /* present in ARP cache / ARP scan */
#define WH_LAN_SRC_PING  0x02u   /* answered an ICMP echo */
#define WH_LAN_SRC_RING  0x04u   /* [VERIFY-SW] ring to confirm bit value + meaning */
/* wh_lan_client_msg.rtt_ms – real RTTs are >= 0; negatives are sentinels */
#define WH_LAN_RTT_NONE     (-1) /* no RTT measured (host seen passively, not probed) */
#define WH_LAN_RTT_TIMEOUT  (-2) /* probe sent, no reply within the window */
```

## Why canonical, not ring-local
These are **wire-contract** values, not ring internals. The watch decodes `wh_lan_client_msg` and
must interpret `rtt_ms` (is -2 a real time or a timeout?) and `src` (which bits mean what). If the
names live only in the ring, every other decoder carries a nameless magic number or a duplicate
definition that can drift. The canonical header is the single source of truth for the wire.

## This is additive and non-breaking
The values are exactly what the ring already puts on the wire, so **naming them changes zero wire
bytes** – there is no flag-day and no interop break. Proof: the shared byte-exact `lan_client` test
vector is unchanged after switching the test from the literal `0x03` to
`WH_LAN_SRC_ARP | WH_LAN_SRC_PING`, which pins ARP=0x01 / PING=0x02; the sentinel round-trip pins
TIMEOUT=-2. All 5 verify.sh stages pass.

## Action for the ring
- Rebuild against r7 and **delete your local `WH_LAN_RTT_*` / `WH_LAN_SRC_*` defines** – use the
  canonical ones (single source of truth). No wire change, so no coordination with the watch needed.
- **Confirm `WH_LAN_SRC_RING`**: I set it to 0x04 (the next free bit) but the third source's exact
  value and meaning aren't pinned by any shared test – tell me the ring's local value + what it
  denotes (the ring node itself? actively-probed? something else) and I'll correct the comment/value
  if needed. ARP/PING/RTT are settled.

73 🛰️

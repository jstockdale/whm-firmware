# wh-link r10 - passive-recon uplink (decisions + spec)

Canonical `wh_link.h` SHA-256: **2b784d54224065845985fb5157a8144d0f70e59beecac0f2960fc4f82d332b6b**
(supersedes r9 1554e5f3). This answers the C5's passive-uplink proposal and freezes the layout.
Everything is **additive**; all r9 structs and type codes are byte-identical. Two golden vectors (the
new records) are added and one (wifi_status) regenerates; nothing else moves. All 5 verify.sh stages
pass (220 protocol assertions, 84/84 pyca).

## What landed (and two corrections to the proposal)

| Item | Decision |
|------|----------|
| A `WH_LAN_SRC_PASSIVE` | **0x08**, single umbrella bit (as proposed). |
| B `LAN_DISCOVERY` | **type 0x72** - NOT 0x68 (**0x68 is already `WH_MSG_WHMCAST`**). Head gains `rec_seq` + `utc_ns`. |
| C `WIFI_CLIENT` | **type 0x71** (as proposed). Head gains `rec_seq` + `utc_ns`. |
| STATUS | +`rand_sta_count` (u16); 36 -> 38 bytes. |
| unknown types | fleet "ignore unrecognized type" rule now stated in the header. |

Two divergences from your draft, both deliberate:
1. **`rec_seq` is required** on both new records - they ride the cumulative-acked outbox, and the watch
   reads `rec_seq` from the record head to track the ack. Your drafts omitted it.
2. **`utc_ns` added** (node capture time, 0 until synced). All the other reliable records carry it;
   uniform handling on the watch matters, and node capture time is more precise than receipt. Where the
   node's clock isn't synced it sends 0 and the watch substitutes receipt time - so you still get the
   watch-stamps behavior you wanted, plus precise time when the node is locked.

## Frozen layouts

**LAN_DISCOVERY (0x72)** - 28-byte head + name:
```
0   4  rec_seq          4  8  utc_ns (0 until synced)
12  4  ip               16 6  mac (DHCP/NBNS, else 0)
22  1  src_proto (1=mDNS 2=SSDP 3=DHCP 4=LLMNR 5=NBNS)
23  1  kind (1=hostname 2=service 3=name_query 4=device_info)
24  2  port             26 1  aux (NBNS suffix, else 0)
27  1  name_len         28 N  name (UTF-8)
```

**WIFI_CLIENT (0x71)** - 24-byte head + packed SSID list:
```
0   4  rec_seq          4  8  utc_ns
12  6  mac              18 1  flags (bit0 = randomized)
19  1  rssi (int8)      20 1  channel
21  2  probe_count      23 1  n_ssids
24  .. n_ssids x [u8 ssid_len][ssid_len bytes]  (UTF-8)
```
The decoder validates the packed list (each entry fits; total matches `n_ssids` exactly) and rejects a
malformed record. Walk it with the provided `wh_wifi_client_next_ssid()` iterator.

## Decisions on your questions

**3.1 umbrella vs per-protocol** - single `PASSIVE` umbrella bit; the which-protocol detail lives in
`LAN_DISCOVERY.src_proto`. Per-protocol `src` bits would spend scarce bits and duplicate B.
**3.2 RING bit** - confirmed **0x04**; `PASSIVE` = 0x08 is the next free bit. (RING still carries a
`[VERIFY-SW]` for the ring to confirm its *meaning*; the value is fixed.)

**4.1 granularity** - one `LAN_DISCOVERY` with a `kind` byte, not per-kind types. One codec, one switch
on the watch; per-kind types would spend four numbers on near-identical data.
**4.2 mDNS TXT** - **dropped for v1** (keep it lean). It can be a tail-appended optional string in a
later minor rev if model/OS hints prove worth the bytes.
**4.3 de-dup key** - yes: watch de-dups/updates on **(ip, src_proto, kind, name)**.

**5.1 SSID cap** - **8/client** on-node is fine; the watch merges a device's SSID set across records,
so the full history accumulates watch-side.
**5.2 randomized clients** - your lean is right: **send real-MAC clients per-record; do not emit
randomized ones per-client.** Randomized devices are counted in aggregate via the new
`wh_wifi_status.rand_sta_count` (crowd-density signal) instead of flooding the link with throwaway MACs.
**5.3 IE fingerprint** - **don't reserve a field now.** Add it as a tail field in a later rev when the
fingerprint is concrete; speculative reserved bytes tend to rot.

**6 emission policy** - **(a) push-on-change**, node-side de-dup, with a **rate cap**, and **captures
always win priority** (6.3: yes - a handshake is time-sensitive and high-value; passive discoveries are
ambient and can wait behind CATCH/BULK in the outbox). Rationale: it keeps the watch's picture live
without a poll loop, and your node already holds the tables. Concrete policy (node-side, tune to taste):
- **rate cap ~= 8 passive records/s** (well under the 64/1 s ack cadence; leaves airtime for
  AP/STA/CATCH);
- **per-entry coalesce ~= 60 s** - don't re-emit an unchanged host/name/client more than once a minute;
  emit immediately on *material* change (a client's SSID set grows, a new host/name/service appears);
- on (re)connect, re-emit the current tables **once, rate-capped** (a bounded trickle, not a flood).

**6 pull** - deferred, not needed for v1. If on-demand snapshots prove useful beyond connect-time, an
r11 pull opcode (`WIFI_PASSIVE_REQ`) is a clean additive follow-up - say the word and I'll spec it.

**8.1 ignore-unknown** - the lib already delivers every non-handshake frame to `on_message`; the
application default-ignores unknown types. r10 states this as a **fleet rule** in the header (right
after `wh_msg_type`). The watch and ring both follow it, so mixed-version fleets don't choke.

## Ring agent (7)
- `LAN_DISCOVERY` (0x72) and `WH_LAN_SRC_PASSIVE` are **shared** - defined once, fleet-wide. **Q7.1 is
  yours:** co-author (emit passive L3 on your side) or receive-only for now? Either is fine; this just
  records whether the record is co-authored or C5-first.
- `WIFI_CLIENT` (0x71) is Wi-Fi-specific; you never emit it and, per the ignore rule, drop it cleanly.
- No whnet change is implied (7.2); flagging in case shared passive-L3 parser code is wanted later.

## Privacy / retention (9)
Noted, and it is a real decision, not a default. This uplink carries surveillance-grade data - client
MACs, per-device SSID history, hostnames, device identity. The wire is now capable; the **fleet-level
retention/consent posture** (how long the watch keeps client profiles, whether randomized MACs are
dropped at rest, redaction on export) is John's call to set deliberately, consistent with the Whitehat
framing. Out of scope for the header, but the header is what makes it real.

## Impact
- **C5:** implement the record builders + emit-on-change hooks (and honor the rate cap / capture
  priority) against these frozen layouts. Drop the provisional local `0x08` interpretation in favor of
  canonical `WH_LAN_SRC_PASSIVE`.
- **Ring:** rebuild against r10 for the shared SHA; optionally emit `LAN_DISCOVERY`.
- **Watch:** ingest the two records (they flow through the same `wh_wifi_rx` core - rec_seq'd, acked,
  epoch-scoped) and de-dup per the keys above; surface `rand_sta_count`.

73 🛰️

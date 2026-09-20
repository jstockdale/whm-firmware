# wh-link r4-wifi + wh-log schema v2 – DB reconciliation (decisions applied)

Applies the four record/DB decisions. wh_link.h records are aligned to the watch's wh-log
schema; wh-log is bumped to v2. Both verified.

## Decisions applied
1. CIPHER: keep pairwise/group in WIFI_AP; add obs.cipher (TEXT) column.
2. PHY: WIFI_AP/STA carry a phy byte (WH_WIFI_PHY_*); add obs.phy (TEXT) column.
3. GPS: C5 collects co-located with the watch -> NO location on the wire; the watch stamps
   obs.gps/lat/lon from its own fix (same as the sub-GHz node).
4. TIMESTAMP: [REVISED in r6] every record with time carries utc_ns (i64 NANOSECONDS, 0 until
   synced), unifying with the DEVICE_SEEN utc_ns the ring/sub-GHz finds already use. The wh-log DB
   stays ms (obs.ts_ms); the watch down-converts utc_ns -> ms at persist. (r4 first moved these to
   u64 t_ms; r6 changed the WIRE unit to ns for fleet consistency. DB unchanged.)

## wh_link.h record changes (canonical SHA-256: d8e096c88f242156b986671160ede50fdb42e9f0c95697aadd7fed62417207a8)
- timestamp -> utc_ns (i64 ns) in WIFI_AP / WIFI_STA / WIFI_CATCH / WIFI_BULK, and a leading
  utc_ns on WIFI_STATUS. (r4: t_unix u32 s -> t_ms u64 ms; r6: t_ms -> utc_ns i64 ns. Same 8
  wire bytes as the u64, so record sizes are unchanged.)
- WIFI_AP: he (flag) -> phy (WH_WIFI_PHY_* enum). WIFI_STA: added phy.
- New sizes: WIFI_AP 26+ssid, WIFI_STA 30+ssid, WIFI_STATUS 34, WIFI_CATCH 22+payload,
  WIFI_BULK 20+payload, WIFI_ACK 6. New golden vectors + round-trips, verify.sh all green.

## wh-log schema v2 (verified: test_sqlite 22, test_csv 15, test_log 27)
- WH_LOG_SCHEMA_VERSION 1 -> 2.
- obs: + cipher TEXT, + phy TEXT (appended, so existing column order is preserved). Wired in
  the SQLite writer, the CSV writer, and the ndjson emitter. wh_cipher_str/wh_phy_str added.
- wh_obs_kind: + WH_OBS_WIFI_STA (station), "wifi_sta".
- wh_log_obs struct: + uint8_t cipher, + uint8_t phy.

## WIFI record -> wh-log mapping
WIFI_AP  -> obs kind=wifi_ap : ts<-utc_ns/1e6, dev<-hdr.src_id, addr<-bssid, name<-ssid, rssi, chan,
            freq<-f(band,chan), sec<-auth->wh_sec, cipher<-pairwise->wh_cipher, phy<-phy,
            rand<-watch detects from addr, gps/lat/lon<-watch fix.  [COMPLETE]
WIFI_STA -> obs kind=wifi_sta: ts<-utc_ns/1e6, dev<-src_id, addr<-mac, name<-probed ssid, rssi, chan,
            phy, rand<-from mac, gps<-watch.  Assoc bssid is not yet a first-class obs column
            (derivable by co-occurrence); a bssid column is a candidate v3 refinement.
WIFI_STATUS -> node health/status: soft. Maps to an event/health row (band-hop, counts,
            buf_depth, region). The exact table is a watch-side choice (event code, or a
            node_health table) - additive, not blocking the node.
WIFI_CATCH  -> a captures record + a .whcap file on SD, referenced by bssid. A captures table
            is proposed but NOT yet added to wh-log (watch-side glue, additive).
WIFI_BULK   -> a .whcap/.pcap file + reference. Same as above.

## Still watch-side (additive, non-blocking)
- captures table + WIFI_CATCH/BULK file write path.
- WIFI_STATUS -> health/event mapping.
- Optional obs.bssid column for station->AP association.

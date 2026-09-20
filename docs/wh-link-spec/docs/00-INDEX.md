# wh-link spec bundle - r11 (canonical SHA-256 6413f0d0918279cabdb500632540a9bb0f69be2335364d81a640dcbb6f6b55e3)

Canonical header: wh_link.h (root). Build/verify: ./verify.sh (5 stages, self-contained tree).

Protocol / rev docs (newest first):
- WHLINK-r11-housekeeping.md      - comment-only: cleared the resolved WH_LAN_SRC_RING marker; en-dash compliance; wire-identical to r10
- WHLINK-r10-passive-uplink.md    - passive-recon uplink: LAN_DISCOVERY (0x72) + WIFI_CLIENT (0x71) + WH_LAN_SRC_PASSIVE + rand_sta_count
- WHLINK-r9-boot-epoch.md         - per-boot stream epoch; reboot-safe rec_seq (wifi_status/ack +2B each)
- WHLINK-r8-response-to-c5.md     - answers to the C5 r6 punch-list
- WHLINK-r8-rekey-rollback.md     - rekey rollback safety + wh_rekey_abort() (all agents)
- WHLINK-r7-lan-constants.md      - LAN client constants into canonical (ring)
- WHLINK-SPEC-UPDATE-r6-for-wifi.md - r6 for the C5 (utc_ns records; carries rekey)
- WHLINK-SPEC-UPDATE-r5-rekey.md    - automated in-session rekey (ring/sub-GHz)
- RECONCILE-r4-wifi-db.md           - wifi records <-> wh-log DB mapping (utc_ns)
- WHLINK-watch-response-to-c5-v2.md - watch answers to the C5 transport/session/ack punch-list (r8->r9)

Reference (version-independent):
- WHLINK-ARCHITECTURE-AND-CONVENTIONS.md - system architecture, canonical-header model, conventions
- WHLINK-UI-STYLE-GUIDE.md               - fleet UI design language (palette/type/gestures) for node screens
- WHLINK-BOOT-FLOURISH.md                - the recon-sweep boot animation, for node bring-up

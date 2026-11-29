# Commit IDs before and after the history rewrite of 2026-11-28

The history was rewritten on 2026-11-28 to take a personal detail out of
it. Every commit from 999d194 (2026-09-09, formerly 1444de7) on got a new
ID - 99 of them; the 137 before it and the version tags (v0.31.1 to
v0.62.0) kept theirs. Nothing else changed: the same trees, authors,
dates and messages, apart from that detail.
Commit messages were updated to the new IDs; notes and docs written
before the rewrite (docs/AUDIT-2026-11-27.md, comments in
tools/gates/release_gates.sh and the harnesses) cite the old ones -
this table maps them, oldest first.

| date | old | new | subject |
|---|---|---|---|
| 2026-09-09 | 1444de7 | 999d194 | monitor: stage B scaffold - the wire proof (0.1.0) |
| 2026-09-09 | 18c9e65 | f1c4977 | monitor: stage C - First Light (0.2.0) |
| 2026-09-09 | 8d7dd54 | ecd4bee | monitor: 0.3.0 - the console, and creds leave the source |
| 2026-09-09 | 2da5766 | 0549498 | monitor: 0.4.0 - the World (second native consumer) |
| 2026-09-09 | c2b8cff | 0dcc475 | monitor: flash.sh - esptool-only flashing, no IDF required |
| 2026-09-10 | 30f79da | 35d2769 | monitor: 0.5.0 - true sky + the eye |
| 2026-09-10 | a3a49b3 | f102b4d | monitor: 0.5.0 - the glass convicts two races; the Eye + the Relay |
| 2026-09-10 | d3fb873 | df1e172 | fleet 0.62.1 + monitor 0.6.0 - one timeline, one crown, real PNG |
| 2026-09-10 | 16a3611 | 6f1cbd4 | viewer: full scenery parity behind a toggle (monitor 0.6.1 rides) |
| 2026-09-10 | 482de16 | 9dd1c91 | viewer: scenery toggle joins the HUD (right of lag); UTC labeled |
| 2026-09-10 | 46ca412 | 60a48ae | fleet 0.62.2 - clean test pair for the crown v4 sun |
| 2026-09-10 | 7d9c467 | 80e1353 | monitor: 0.7.0 - the flourish and the pages (D2 delivered) |
| 2026-09-10 | d659e32 | 344a212 | viewer: the canvases claim the dead space (monitor 0.7.1 rides) |
| 2026-09-10 | e4b36ad | e64cee2 | monitor: T-Display-S3 Pro spec banked + LoRa gateway design |
| 2026-09-10 | e2cb1d5 | b6005f3 | monitor: MVSRLora confirmed - LR1121 contract banked verbatim |
| 2026-09-10 | 3ae5723 | 4a4f22a | monitor: 0.8.0 - multi-board (AMOLED + S3 Pro/MVSRLora) |
| 2026-09-10 | 7154305 | c7fd8e8 | monitor: 0.8.1 - the console grows up (four bugs, one capture) |
| 2026-09-10 | 8d5bb84 | 9e01d77 | monitor: 0.8.2 - version command + the systemic repaint cure |
| 2026-09-10 | bfcd584 | 8877dc3 | monitor: 0.8.3 - FULL page joins the one true pipeline |
| 2026-09-10 | 1c5b404 | d56fc6a | fleet 0.62.3 + monitor 0.8.4 + viewer: the DAYCLOCK and the two lanes |
| 2026-09-10 | 8ce98f6 | 741d995 | fleet: flash.sh joins the dist (the monitor had one, the panels didn't) |
| 2026-09-10 | 56c12f0 | 20680e5 | monitor 0.8.5 + viewer: the inverted model confessed, smoothness restored |
| 2026-09-10 | b78f548 | e960610 | monitor: 0.9.0 - the fast path (owner: 'improve our frame rate') |
| 2026-09-10 | 54dcb0d | b670714 | viewer: app shell + history drawer (monitor 0.9.1 embeds) |
| 2026-09-10 | 1c87f64 | d9ec1e8 | viewer: width-driven sizing, natural scroll (monitor 0.9.2) |
| 2026-09-10 | 9d56d5f | 9c9a786 | viewer: HUD on rails + the pull-tab drawer (monitor 0.9.3) |
| 2026-09-10 | fb5ac22 | 99648a9 | viewer: native zoom - CSS rules, JS abdicates (monitor 0.9.4) |
| 2026-09-10 | 8b92016 | 8839ed5 | viewer: HISTORY toggle returns, drawer stands rigid (0.9.5) |
| 2026-09-10 | 1db3f1b | 8acdfbb | viewer: zoom-aware sizing - DPR discriminates (monitor 0.9.6) |
| 2026-09-10 | bea2eaa | 9b0716a | viewer: the geometry invariant - zoom finally obeys (0.9.7) |
| 2026-09-10 | 9cbb407 | fe4c570 | monitor: 0.9.8 - serve-swap retired, the wire testifies |
| 2026-09-10 | 2989b8f | e8af026 | viewer: the max-width verdict - CSS ends the sizing saga (0.9.9) |
| 2026-09-10 | 242d410 | ed5e94e | monitor: 0.9.10 - the age readout (the tree-splitter) |
| 2026-09-10 | 636013b | 59d25a2 | monitor: 0.9.11 - render-side truth (upd/s + drawn ring) |
| 2026-09-10 | a2ba7ec | aeaf10c | monitor: 0.10.0 - the ordered player (the owner's UDP directive) |
| 2026-09-10 | b2de9c0 | 0878ce5 | monitor: 0.10.1 - age moves under drop (the owner's placement) |
| 2026-09-10 | 5a36b85 | 20682f7 | walker rituals: the campfire and the hammock (Robin's) - specs banked |
| 2026-09-10 | f123edb | 543d49b | monitor: 0.10.2 - sparkline geometry unified + self-diagnosis |
| 2026-09-10 | 07432c2 | 0b0f713 | fleet 0.63.0 + monitors 0.10.3 + viewer: ROBIN'S CAMPFIRE lands |
| 2026-09-10 | 4b09a35 | 6197925 | fleet 0.64.0 + monitors 0.10.4 + viewer: ROBIN'S HAMMOCK swings |
| 2026-09-10 | d3503e5 | f7ae6bb | monitor: 0.10.5 - the boot card says what it IS |
| 2026-09-10 | cbbe10c | d911e7c | fleet 0.65.0 + monitors 0.10.6 + viewer: THE WORLDWIDE FOUR |
| 2026-09-10 | 94589a2 | 4a27c56 | fleet 0.66.0: SSH lands - the watch's console, the panel's bridge |
| 2026-09-10 | 5087a9b | b2debff | fleet 0.67.0 + monitors 0.10.7 + viewer: ANCHORS AND EMBERS |
| 2026-09-10 | 8bbf7bc | 86f2acb | fleet 0.68.0: MIDNIGHT IS A CELEBRATION |
| 2026-09-10 | 9079b37 | 71c2043 | fleet 0.68.0 + monitors 0.10.8 + viewer: two field convictions |
| 2026-09-10 | a4a6dda | 76de1ea | fleet 0.68.1: fw test fast - the grammar the owner specified |
| 2026-09-10 | 6bf5e51 | 82a7100 | fleet 0.68.2: MBOX LESSON v2 - construction beats probing |
| 2026-09-10 | 39e948b | a88b014 | fleet 0.68.3: THE CHIME CONVICTION - the vprintf hook's stack tax |
| 2026-09-10 | 145b680 | cce3440 | fleet 0.69.0: RAM AUDIT wave 1 - the movable middle goes to PSRAM |
| 2026-09-10 | 51d4ae6 | 6dd90db | fleet 0.69.1: the SD gaslight - addkey sd made real |
| 2026-09-10 | 5b41c25 | 60be170 | ROADMAP sync to 0.69.1: media status answered in-doc; 2026-09-10 arc recorded |
| 2026-09-10 | bd256a4 | 252dc9c | fleet 0.69.2: help ssh - one table, one truth (+ docs sweep) |
| 2026-09-10 | 99e5ae1 | 56b9cf8 | fleet 0.69.3: ed25519 joins - the first handshake's verdict |
| 2026-09-10 | c4d88ea | 1ca6b84 | docs: bench protocol T0-T6 + proposed next five rounds |
| 2026-09-10 | f845acb | 4601614 | fleet 0.70.0: R1 - a gamepad walks the fleet (whpad HOGP central) |
| 2026-09-10 | b6402e2 | a46f98c | docs: whbridge exploration - the parts drawer meets the radio truth |
| 2026-09-11 | e8b8080 | 0d31f35 | fleet 0.71.0: R2 - the walker answers the web (and the DualSense) |
| 2026-09-11 | ef18f88 | 10f6761 | fleet 0.72.0: there is no spoon |
| 2026-09-11 | c4a10df | 2be2cbb | fleet 0.72.1 + monitors 0.10.9 + viewer: the theater takes the pill |
| 2026-09-11 | 18f452f | 4516963 | fleet 0.72.2 + monitors 0.10.10 + viewer: anchors that never vanish |
| 2026-09-11 | 44e8a63 | 2fe35f0 | fleet 0.72.3: THE SD RACE - my mbox fix outran the card |
| 2026-09-11 | 0362a1d | d3c4e06 | fleet 0.72.4: THE BRIDGE'S TOLL - the first MOTD's crash, decoded |
| 2026-09-11 | 048f41f | f4545f7 | fleet 0.72.5 + monitors 0.10.11 + viewer: cam joins the timeline |
| 2026-09-20 | 081b7c6 | 6093ea5 | fleet 0.72.6: THE SPLICE WINDOW + wh-link r11 vendored |
| 2026-09-20 | 73fd72d | 483de5c | fleet 0.72.7 + monitors 0.10.12 + viewer: the guard scar + the beacon grows up |
| 2026-09-20 | bcef47f | 8526444 | monitors 0.10.13: RACING THE BEAM - TE wins the AMOLED |
| 2026-09-25 | 1fbed58 | 2c77e37 | docs: SEAL.md - the two-layer authentication spec of record |
| 2026-09-25 | c7afece | 5276de9 | docs+tools: MQTT-SEAL handover - the SEAL architecture crosses transports |
| 2026-11-27 | 6ced3a9 | e4014b7 | fleet 0.73.0: Mode A v4 - one show, one truth (the mp3 rewrite) |
| 2026-11-27 | 8ce786b | 6b40944 | fleet 0.73.1: three handlers that never ran, one clock, one bound |
| 2026-11-27 | d2a2619 | a90bf8f | fleet 0.73.2: THE DOOR SCAR - every beacon died at the door |
| 2026-11-27 | 0cd0f2c | bc959f8 | fleet 0.73.3: THE STACK SCAR - DJ followers, and the adversarial review |
| 2026-11-27 | d78c73d | f82dcec | fleet 0.74.0: THE LOCKSTEP - the walker on TSF again, and mp3 fleet vol |
| 2026-11-27 | fae5567 | 0102614 | fleet 0.74.1: THE VIDEO PATH – live, whmcast, SD files and uploads, end to end |
| 2026-11-27 | 936cf3c | 41bebac | WIP: walker round 0.74.2 (world record, rollback, WORLD, shows) - not a release |
| 2026-11-27 | 46c4218 | cc3e312 | WIP: merge 0.74.1 (video) into the walker round |
| 2026-11-27 | 310153c | 5283623 | WIP: W5 ownership (KF mailbox, declined baton, staggered seize, synced gate), R7 R8 R10, AWAY scenario |
| 2026-11-27 | a3111df | f27136f | WIP: NYE label row 0, media names with spaces, HTTP write token (frame + upload) |
| 2026-11-27 | e0766af | 95657c6 | WIP: the 0.74.1 review, the write token, the fast path, FS-5, the egg (review snapshot) |
| 2026-11-27 | e604147 | b113574 | WIP: base jump 1 in 10 (the owner, 13:29), the DEFER gate, egg asks must take |
| 2026-11-27 | da54063 | 3f332f8 | WIP: 0.74.2-rc2 - the bench build |
| 2026-11-27 | 73004df | 788c767 | 0.74.2-rc3: the draw at -O2, the frame's budget measured, internal RAM back |
| 2026-11-27 | 55fdbe0 | e35877e | 0.74.2-rc4: the waits sleep, the scene measured in four and drawn in rects, the review's rest |
| 2026-11-27 | 594b9e7 | 7fa16c8 | WIP 0.74.2-rc5: fewer pixel calls - the sun, the pines, the clouds, the wall clock |
| 2026-11-27 | a77acc1 | 5cfdc52 | WIP 0.74.2-rc5: 'walk diag off' is saved |
| 2026-11-27 | aa91343 | c31788d | WIP 0.74.2-rc5: the ground still holds him |
| 2026-11-27 | 5244842 | 40b2f3f | WIP 0.74.2-rc5: the wall clock's memo is pure (FS-7 gate) |
| 2026-11-27 | 23920aa | d4f5d13 | 0.74.2-rc5: the driver's fast paths, the walker draws direct, the ground holds, the parallax on the absolute world |
| 2026-11-27 | 28d4b98 | b64c3f6 | WIP 0.74.2-rc6: the fleet pulls together (OTA), the source says what it sent |
| 2026-11-27 | 7eea3c3 | 082f4fb | WIP 0.74.2-rc6: the curtain, the result line |
| 2026-11-27 | 24599ac | 0798065 | 0.74.2-rc6: the fleet pulls together, the result line, the curtain |
| 2026-11-27 | 1af1760 | 5f78492 | 0.74.2-rc7: the glide, the sender, three panels, the bench's bugs |
| 2026-11-28 | 93bacd3 | cab6eaf | 0.74.2-rc8: the SSH keys at the door, the fleet key whole, the audit's fixes |
| 2026-11-28 | 7b0a9a8 | 2525be5 | 0.74.2-rc9: every fleet line signed, approved pins, the bench run, the curtain near the turn |
| 2026-11-28 | 0bc6e64 | 491e092 | 0.74.2-rc10: the home row balanced, the music screen as one display, the screen simulator |
| 2026-11-28 | b62a9fd | f8daf87 | 0.74.2-rc11: help says every word, the NTP setting read once, the virtual fleet |
| 2026-11-28 | b984126 | bc995ad | tools/vfleet: slice 1 done - three virtual panels, provisioned, the bench's A-D |
| 2026-11-28 | d839384 | ee8f4a7 | docs: the roadmap brought up to 0.74.2-rc11 |

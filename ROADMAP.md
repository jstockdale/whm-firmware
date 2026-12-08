# WHM roadmap

Status: 0.76.0-rc6 on the fire-0760 branch - 0.75.0-rc1 (on
walker-0742-wip; main holds 0.74.1) and the fire. rc2: the fire drawn
cheaper to the same pixels and 10 ms ahead, `fire time`; the live lane's
panic on the first casts fixed (it is in 0.75.0-rc1 too, since 0.74.1);
the /live page rebuilt - Start/Stop, the crop and zoom. rc3: the casts at
their frame rate on every panel - JPEG frames (quality 90, 4:4:4) the
panels decode, the fan-out on a task of its own; video dithered below the
panels' 7-bit step; type-15 layout 4. rc4: the cast's sound on every
panel's speaker in step with the frames, and in the browser (Opus,
type 20); the replies without Nagle's stall (rc3's 6 fps); the page's
cast in a worker; SSH back (the decoder's tables in PSRAM). rc5: a film
whose sound the browser cannot decode (DTS, AC-3, E-AC-3, TrueHD) plays
with its sound through whmcast --serve, which converts it. rc6: the
panels' sound in lockstep (measured at the DAC's own instant, a dry
descriptor made up at once), the fan-out measured (`media txbench`), the
sound in full datagrams. 0.75.0 is 0.74.2's
rc1-rc13 and the work after the rc13 bench (the owner, 2026-11-29: "Lets
cut 0.75.0 on this next release cycle"); it is cut once 0.75.0-rc1
benches clean. 0.76.0 is the fire (below); it waits on that bench too.
Phase 0 long complete. Originals in
docs/. What each release found and fixed since 0.73:
docs/AUDIT-2026-11-27.md.

## Done since 0.69 (by release)

- 0.70.0 R1: Bluetooth gamepads walk the fleet (whpad, a HOGP central).
- 0.71.0 R2: the /walk page and the /walk/<verb> API (the DualSense rides
  the browser's Gamepad API).
- 0.72.x: star anchors that never vanish, the SD race, the first SSH MOTD
  crash decoded, the camera on the timeline, the splice window, wh-link
  r11 vendored; the viewer and the monitors kept in step.
- 0.73.0-0.73.3: Mode A v4 - one show, one truth (the mp3 rewrite); the
  architecture and adversarial reviews' fixes; every beacon admitted at
  the door again; the DJ followers' stack overflow, measured from the
  compiled code (tools/gates/stackcheck.py).
- 0.74.0: the walker in lockstep on the TSF again; `mp3 fleet vol`.
- 0.74.1: the video path end to end - live, whmcast, SD files, uploads.
- 0.75.0 (0.74.2-rc1 to rc13, then 0.75.0-rc1; benched on the three
  panels through 0.74.2-rc9 and at rc13): the
  walker's world as one record (rollback, WORLD, ownership); the draw at
  -O2 and the HUB75 driver's fast paths; fleet OTA that pulls together;
  every fleet line signed, approved pins, the write token, verified
  announces for the election and the clock; the bench run (tools/bench); the screen simulator
  (tools/screens); the music screen as one display; `help` listing every
  word; the virtual fleet (tools/vfleet: the release's firmware on virtual
  panels, the bench's A-D against them) and what it found: the higher
  `sync prio` the anchor after a power-up, and a takeover by a higher prio
  once keyed (rc12); a timestamped console line written whole (rc12); an
  anchor's reboot no longer splitting the fleet into two keys (rc13); then
  (0.75.0-rc1) an input typed at a panel taking the next frame - the law
  relaxed to one frame, 33 ms - with the rollback healing a panel that
  hears it late, every fleet answer sent twice, `walk speed` saying the
  speed asked for, 512 B more for the event task's stack, and a
  display-mode show drawn from each frame's own time (the walker harness,
  drawing ahead as the panels do, found two panels a frame apart).

- 0.76.0 (rc1): the fire - `pattern fire`, Naomi Most's fireplace (MIT)
  ported: a fire per live torrent, one across the strip, a rotation;
  her server's `/api/torrents` (a pull request offered to her) through
  one panel, a sealed beacon (type 34) to the rest; every panel's slice
  of one fire to the pixel; checked against her own furnace.js, her own
  server and the owner's live Transmission (docs/FIRE.md). A new display
  feature ahead of the scope guard below: the owner asked for it
  ("approved. please implement. be thorough and meticulous").

Next: the rounds in docs/AUDIT-2026-11-27.md section B that 0.75.0 did not
close (Round M's robustness items; a full stack audit - since rc12 the
main task is in the stack gate, but the gate is an estimate, not a
bound), and the slices 2 and 3 of the virtual fleet (music, media and
the walker; OTA, SSH, reboots).

## Media pipeline status (owner's question, answered in-doc)

- AUDIO computer->fleet: DONE and battle-tested. Load once (SD or
  a peer's /media), fleet fan-out bulk-fetch (bf_cli/bf_pump)
  pulls it everywhere; Mode A plays it TSF-locked across panels
  (rate-servo v3), Mode B DJ-streams live. Remaining items are
  bench VERDICTS (pristine-listen, premiere re-tests), not code.
- LIVE VIDEO computer->fleet: rebuilt in 0.74.1 after the video
  review found it had never worked on a follower (B-5 and 18 more,
  docs/AUDIT-2026-11-27.md section E). The ingest panel stamps a due
  TSF on every frame and fans sealed type-15 out by unicast; every
  panel draws each frame on the same grid line (host harness,
  tools/video). Screen share and camera need `whmcast.py --serve`
  (a secure context); the panel's own page plays video files.
  0.74.2: casts need the fleet's write token (`http token`), and two
  casters settle on one lane. 0.76.0-rc2: the first casts on the panels
  (a panic, fixed); 2 fps, the other panels losing the feed. 0.76.0-rc3:
  JPEG frames at quality 90 decoded on the panels, the fan-out on its own
  task (the host model on the bench's air: 15 fps on three panels, every
  frame), the dither. 0.76.0-rc3 on the bench (2026-11-30): every JPEG
  frame shown on One and reaching the peers with 190+ ms to spare, but
  ~6 fps taken of 15 - each reply held by Nagle for the client's delayed
  ACK. 0.76.0-rc4: TCP_NODELAY on the stream lanes; the sound (Opus,
  `POST /stream/audio`, type 20; every panel plays each sample at its
  due on the music's sync engine, the page in step through a delay for
  this device's output latency); `media status` splits a fan-out's time
  (rc3: ~6 ms a datagram, the cause unknown). rc4 on the bench: the
  page cast, but a film with DTS sound gave none - the browser cannot
  decode it, and sent the panels silence. 0.76.0-rc5: whmcast --serve
  converts such sound as the film plays (ffmpeg; the page lends it the
  file), and the page says when a browser decodes no sound from a file.
  rc5 on the bench: it works; the three panels' sound slightly out of
  step, and 8-10 fps. 0.76.0-rc6: MODE L measured where the DAC was on
  waking (a busy panel played early: 1.4-1.6 ms on the harness) and let a
  starved pump's dry descriptors leave a panel 5 ms late for seconds -
  now measured at the DMA's own end-of-descriptor instants and every dry
  descriptor made up at once; the pump at 10 on either core; `media
  sound` (one line, `fleet media sound`), `media trim`; `media txbench`
  measures the fan-out's ~6 ms a datagram on the panels; the sound in
  two full datagrams a POST. 0.76.0-rc7 (the owner's choice): the
  direct lane - whmcast (and --serve, for the page) sends every panel
  its frames and sound itself, the ingest only the clock; on the
  harness with the bench's air and upload, 20 and 30 fps of 11.3 KB
  frames where the relay took 7.2. rc7 on the bench: direct, 13.7 fps of
  15, 9.9 of 20 with the sound (One's uploads 34-44 ms; 54 of 100
  bundles late at it), 8.8 of 30; 7.8 relayed. 0.76.0-rc8 (the owner:
  "harden it and make it more stable and more performant"): each panel
  sent only its own 64 columns, the sound decoded as one channel, the
  panels' TCP window 8 segments, whmcast hardened (what waits for a panel
  kept while its due can be met; the name looked up once; each panel's
  figures), the counters over HTTP, 16 sockets (it was 10: six held
  from boot left four), ssh saying why it refused. rc8 on the bench: One
  the lane's one timestamp - its upload stalls (worst 1.3 s) made the
  sender skip 50-220 frames a cast for every panel, and its 5-11
  re-anchors a cast each started the sound over; ssh refused in wolfSSL's
  ESP32 big-number set-up. 0.76.0-rc9 (the owner: "continue and fix
  everything you can"): the sender keeps the clock - whmcast and --serve
  stamp every due on the panels' TSF (GET /stream/clock) and send every
  panel, One too, its own strip on its own queue, a lead ahead (800 ms;
  the page 600); each panel's JPEG quality following its link, with a
  byte cap; One riding out a stall when it stamps (a run of late frames
  re-anchors, not one; a skipped-frames jump on the line kept); the
  panel's own line (RAM, failed allocations, RSSI) and the re-anchors'
  reasons in media status; tools/whm_watch.py; TCP_INFO and a per-frame
  CSV in whmcast; ssh's key exchange in software math. On the harness:
  a 1 s stall of One's uploads costs Two and Three nothing (160 of 160,
  every packet of sound); 30 fps 240 of 240. rc9's probe: rc9's design
  held (internal RAM 42-43 KB, nothing re-anchored), but every panel's
  replies were held 1.0-1.5 s every ~1.5 s, all at once, the watcher's
  too, before any cast - the network between this computer and the
  panels; and each ssh took internal RAM to 10 KB (wolfCrypt_Init's memory
  tracker had replaced the crypto arena's allocators since the port).
  0.76.0-rc10: the lead as far as the panels' ring holds (1300 ms at
  10-20 fps, the sound 1300, the page 1000), a held reply not taken for a
  slow link, the byte cap from a fit, the page anchored on its frames, the
  arena's allocators after the tracker. rc10's probe, read request by
  request: the panel took each frame on time and its REPLY was lost on the
  air - of a panel's packets to the computer 10-25% in a bad run, the
  other way 0-3% - and came again only when lwIP's retransmission timer
  fired, 1.0-1.5 s later (its estimate counts round trips in 500 ms ticks:
  on a LAN it never leaves the start value); whmcast waited for every one.
  0.76.0-rc11: the stream - one long upload a panel, records, no reply a
  frame waits for (POST /stream/push); lwIP's timer 100 ms and first
  timeout 400; the end on the show clock; a live frame decoded ahead of
  its line; the panel's own transmissions counted (wifi air), the
  aggregation switchable for a test, the Wi-Fi buffers by Espressif's
  rule (static RX 6: the block-ack window). Open: WHY a panel's packets
  are lost (the computer's own Wi-Fi leg, the access point, the panel's
  radio beside the LED matrix, the aggregation) - rc11's probe counts each
  side; one run with the computer on a cable tells the first apart. If the
  upload itself proves lossy: UDP with the seal. Next, proposed: the seal's
  cost (~5.8 ms a 1400 B datagram, keyed BLAKE2b, measured by txbench) -
  a protocol change of its own; the panels' Wi-Fi RX buffers (4 static,
  reduced for RAM in September; 8 by default) if the probe shows uploads
  held by the receive side.
  0.76.0-rc12: the owner's probes on rc11 (2026-12-01) answered the
  first part - the lossy leg was this computer's own 2.4 GHz link (59% of
  its frames sent again; on 5 GHz 0 lost of ~52,000) - and left moments of
  0.3-2.5 s in which the gateway holds every panel's downlink at once
  (panels alive, releases on the beacon beat). Suspect: 40 MHz on 2.4 GHz
  (the gateway's setting; an ESP32-S3 station takes it). rc12: the panels
  ask for 20 MHz themselves and say the width in use; the gateway set to
  20 MHz by the owner. Open until his next probe: whether the holds go.
  If they stay: a second 2.4 GHz device pinged beside the panels
  (whm_blackout_check.sh), `wifi ampdu rx off` (the driver's reorder
  wait, 300-400 ms after one missing frame of an aggregate), channel 1 or
  6, then the audit's instruments inside the panel (a ping-by-ping
  timeline, the beacons heard, the Wi-Fi task's heartbeat). Also rc12:
  the page's volume is the cast's; the panels' speaker level from the
  page; the page says when a panel takes no frames. Noted, not done: the
  TSF read is a round trip through the Wi-Fi task (the audit, S1); the
  event task sleeps 1 s on a disconnect (S4).
  0.76.0-rc13: a converted film could not be scrubbed from an MP4 (the
  browser's clock from 0 after a seek): the remux says the film's length,
  and the page puts the clock at the stream's start itself. Not tried:
  HEVC, Firefox.
  0.76.0-rc14: the stereo across the panels (each panel sent its own
  one-channel mix by its place: L at the left end, R at the right, both
  in the middle; off unless asked for) and a film still downloading,
  read from the disk by whmcast (--media-dir). Open: how the stereo
  sounds at half a metre's width (a width beyond L and R is not built);
  whether a one-channel stream costs a panel less to decode; a torrent's
  pieces out of order (plays to the first gap).
  0.76.0-rc16: one fleet, one access point - the owner's split (One the
  anchor of itself, Three of Two): panels on two radios of one network
  have two TSFs. The join takes the strongest radio; the verified
  announce says the radio; every panel moves to the best-ranked panel's.
  vfleet.py split; whm_split_check.sh. Open: on the panels (BENCH 23); a
  best-ranked panel on a radio the others do not hear.
  0.76.0-rc15: the music's two channels - each panel mixes what it
  decodes: both channels on every panel (the one-channel codec played
  one of the two), or its share by its place in the strip (mp3 fleet
  spread on). The virtual fleet records what a panel writes to its codec
  (vfleet.py music: slice 2's first step). Open: by ear (BENCH 22).
  Bench verdict pending: BENCH-PROTOCOL T15 (steps 11-16).
- HTTPS on the panels (chosen 2026-11-30, the next build after rc4): a
  fleet certificate authority the owner installs once, each panel's
  certificate from it, `https://one.local/live` - a secure context, so
  screen share, camera and sound work on the panel's own page without
  `whmcast.py --serve`. esp_https_server; mbedTLS's buffers in PSRAM.
  Not built.
- THE PANELS' COLOUR, further (proposed, not built): the driver at 8 bits
  (`CONFIG_HUB75_BIT_DEPTH` 8: 256 steps instead of 128 - one more bit
  plane, a lower refresh or a faster clock, to be measured on the bench);
  a white balance (per-channel gains, where the panels' red, green and
  blue are unequal at the same level - not yet measured: a white and a
  grey filmed beside a reference); dithering over time as well as space (finer still, at the cost
  of a shimmer on a camera).
- RECORDED video (.whm on SD): plays fleet-wide from one start slot
  (0.74.1); files get there by `PUT /media` with the write token
  (0.74.2; names may have spaces) or by `sync media`. Bench verdict
  pending (T15). Not built: GIF/PNG on the panel, JPEG in .whm files,
  playlists, a power governor.
- P3 DDP/ArtNet ingest: backlog - the standards route for
  computer-driven pixels at scale.

## Next five working rounds (proposed 2026-09-10 - approve/reorder)

- R1  BLE gamepad (owner's amendment - GPIO dropped: wall-mount
      reality): whpad HOGP central - Xbox Series (current fw) /
      8BitDo / Stadia / generic BLE pads pair to a panel and drive
      the spine. DualSense = BT Classic; on S3 it rides R2's page
      via the browser Gamepad API. DONE 0.70.0 pending bench
      (T7). Cosmetic ack ripple folded into R2.
- R2  phone/web control: /walk page (thumb buttons + Gamepad API
      lane - the DualSense route) + /walk/<verb> API; ack ripple
      (panel-side) on every applied input; `walk lat` ring
      measured at the TRUE apply frame. DONE 0.71.0 pending
      bench (T8).
- R3  (process: iterate WITH the watch agent - trade specs both
      ways so the integration shines)  P1.5 wh-link L0-L2 on panels (presence adv/scan -> minimal
      ring join -> wrist verb -> type-11 bridge). GATED on T2
      BLE verdict green. Files: components/whlink adapt per
      docs/WH-LINK-ADAPT.md.
- R2.5 whbridge (owner's parts-drawer round): classic ESP32-WROOM
      + BluePad32 -> DualSense/DS4/Switch/Wiimote land on the
      fleet via R2's /walk API; bridge holds no fleet keys.
      docs/BRIDGE-EXPLORATION.md is the design of record.
      nRF52840 + micro:bit parked (BLE-only - wrong radio).

(R4/R5 deferred by owner until the R1-R3 push lands; reassess.)
- R4  LR1121 gateway smoke on the Pro monitor: SPI GetVersion,
      then type-32 digest beacon at 1 Hz (pins/RF table banked in
      docs/monitor-hw-pro.md). Gate: packet seen on a second radio.
- R5  Ship-hardening: .whm container audit/finish (media tail),
      THIRD_PARTY.md (incl wolfSSL GPLv2 note), minimal /fw token
      auth (P4 first slice). Gate: container round-trips a clip;
      /fw refuses tokenless.

Standing scope guard unchanged: Mode A/B verdicts, walker soak,
and the NYE rehearsal ride the bench protocol (docs/
BENCH-PROTOCOL.md) alongside these rounds.

## Flash headroom (owner's note, banked)

- The S3 module carries 32 MB; today's table uses two 3 MB OTA
  slots + 8 MB FAT with ~18 MB UNALLOCATED. When the app needs
  room (wolfSSL took us to ~59% of a slot), grow the slots via a
  custom partitions.csv - never diet the firmware first.

## The user's own sky (GPS constellations, future)

- Today: the worldwide four (Orion, Big Dipper, Cassiopeia,
  Cygnus) live in star-space, one per 512-cycle. Future:
  a user lat/lon (console-config; the LR1121 has no GNSS)
  plus dayclock time -> compute the ACTUAL visible
  constellations and place them - the fleet renders the
  owner's real night sky.

## Walker rituals (Robin's) - docs/walker-rituals.md

- THE CAMPFIRE: night-only by the DAYCLOCK; build (stone
  ring, wood, spark-to-flame), sit with glow halo +
  marshmallow beats, and the sacred ordering - DOUSE with
  the bucket (water arc, steam puff, dimming embers) before
  he ever leaves the scene. No new wire: states/phase carry
  it; fire anchors chair-style.
- THE HAMMOCK: day or night when the environment allows -
  anchors from the STRUCTURAL set only (ladders, trees,
  houses; never platforms), pairs 8-16 px apart, height
  wherever reachable (v1: one anchor a climbable ladder for
  elevated slings). Rope-throw, tie-offs, unfurl; sway /
  nap (floating z) / watch; roll-up takedown. Anchor
  discovery deterministic from chunk data - byte-free.
- Sequencing: after the monitor/Pro/LoRa arc; campfire
  first. Each ships fleet+monitor+viewer together.

## Monitor: multi-board + the LoRa gateway (planned)

- Second target: T-Display-S3 Pro (ST7796 SPI+DC, 49-col GRAM
  offset landmine banked, CST226SE touch, PWM backlight,
  SY6970) - docs/monitor-hw-pro.md is the spec. boards/
  abstraction + Kconfig MON_BOARD; per-board tarballs.
- LoRa telemetry gateway behind MON_HAS_LORA - HARDWARE
  CONFIRMED: owner's unit is the MVSRLora with an LR1121
  (915 MHz + 2.4 GHz LoRa; pins CS7/BUSY46/INT40/RST10 on
  shared SPI, DIO5/6 RF switch table banked verbatim, the
  camera port sacrificed for the radio). Plan: sub-32-byte type-32
  digests (pose + cam + rung + anchor/tsf echo) at 1-2 Hz -
  far monitors render the twin from digests; observers free
  at kilometer scale.

## Done 2026-09-08/09 - the convergence night (0.58.2 -> 0.62.0)

- Determinism trilogy: Pure Stream (stateless keyed rnd), Whole Pose
  (64B keyframes, six new fields), One Camera (pure f(anchor, step),
  rewind machinery deleted, type-10 belt resurrected via sizeof law)
- The court sighted: Near Horizon (K clamped inside the ring),
  materiality, retired watermark, soft-resync storm breaker, quiet
  replay + right clock + ordered epoch holding through live turns
- Gauges: the [W] ledger grew ok/or/snap/stale/wm/ms/pr/pn/tx/rx -
  and solved four roots in two captures
- The Oracle: type-16 state-hash ladder (strict core + soft tag),
  tools/whm_oracle_diff.py harness
- Fleet viewer v1-v3: UDP bridge + browser twin (verbatim world and
  sprite port), telemetry scope with reticle and panel legend,
  flight recorder with time-travel inspect and EXPORT
- docs/rsk-architecture.md: the library plan (laws, not code),
  extras adjudicated, milestones M1-M7
- Field: 10-minute verified run, then the overnight soak - synced by
  morning, pixel-perfect seam transits, multi-room observers

## Done since the import (by arc)

Walker synchronization (doctrines 13-15)
- Entry as forced replay point; step-time reward generator
- Shadow-sim keyframes at 3x sync-lead on unchanged-then-extended
  type-9 (52 B: future step, pose, tgt, vx)
- At-step verification (zero evidence age), complete-state snap,
  replay-resync as the sole realignment; snap-storm breaker
- TSF-ranked ownership claims; demotion grace; equal treatment of
  handoff and seizure; forensic snap dumps + transition trace;
  hidden walk pure bisection switch

Art suite
- Sun r11-15 living rim + orbiting ray; moon r9; three cloud
  species with dual running lights; flora 24-40 px at k=0.7 behind
  structures; V-beat gulls; synthwave pigeons; the synthwave hour;
  the comet registry (Encke first light Dec 2026)

Fleet & OTA
- Nightly ritual as fleet mini-takeover (type-7 year 0)
- fleet [@node] addressing hardened (case + .local forgiven);
  whm_sync_node_name(); sync prints own fw
- OTA: truncation law (partition-size truth), erase-before-connect
  (zero-window deadlock), status-screen takeover (quiesces load by
  construction), self-source guard, server abort logging
- First successful unit-to-unit OTA; first watched update

## Done 2026-09-10 - rituals, anchors, SSH, RAM (0.63.0 -> 0.69.1)

- Robin's rituals x3 surfaces: THE CAMPFIRE v2 (seat +5, 4-stone
  ring, three-log build, tall flame + licks, smoke on the wind,
  ember riders, douse law kept) and THE HAMMOCK v1 (structural
  anchors, distance-zero pick, sway/nap/watch).
- The sky at 3x: the worldwide four as ANCHOR features (Orion 21
  tall, Dipper 27 wide) with 4-neighbour halos; monitor Pro board
  DONE (multi-board half of that section complete; LoRa half
  planned as written).
- SSH landed (whole arc): wolfSSH server, pubkey-only, per-device
  NVS host key fail-closed, 128K PSRAM crypto arena (all four
  placement conditions), THE FLEET BRIDGE (per-task fopencookie
  stdout + esp_console_run = every fleet verb over SSH verbatim),
  live ESP_LOG tee, panel MOTD, SD-primary keystore
  (/sdcard/.ssh/authorized_keys) with NVS fallback. Field lessons
  banked: mbox v1/v2 (construction beats probing), the chime
  conviction (log hooks pack nothing they cannot carry in
  registers), the SD gaslight.
- RAM audit wave 1 (docs/RAM-AUDIT-2026-09-10.md): statics already
  lean; five stacks to PSRAM (~23K); wave-2 banked. Field ladder:
  three clean boots -> ble enable -> mem tasks.
- fw grammar complete: fw test|nye [fast], uniform.

## Bench queue

- The election from cold (0.75.0-rc1's bring-up block, step 5: `fleet
  reboot`, the whole fleet at once, no key anywhere): One (prio 200) is
  the anchor with no `sync anchor`, `fleet key minted` once and on One,
  both members keyed from One, no BAD TAG. A power cut on all three is
  the last variant, by hand. Done on the rc13 bench (twice): One rebooted
  alone - `election held: a keyed fleet is here`, the key from Two 12 and
  14.5 s into the hold, the anchor taken back 13.0 and 13.6 s after the
  key, one key; console lines whole through both bench runs (D27)
- The one-frame input (0.75.0-rc1): `walk lat` (E10) at most 33 ms
  median; LOOK: type at One while the walker is on Two or Three - a
  skip of a step there is an input re-run after it arrived late
- Matched-fw walker soak: walk stats verdict (ok climbing, snap ~0);
  seam jumps; reverse crossings; 10-min anchor rollover as non-event
- First full-theater OTA watch (ERASING -> ... -> REBOOTING)
- Mode A pristine-master listen + ppm settle + AP-burp immunity;
  Mode B premiere (delete-a-track, mid-song reboot re-tune)
- lead 500 zero-skew A/B; broadcast media sync courteous form
- fw test fleet-nightly premiere; fw nye fast review; real-rtc NYE
  takeover rehearsal
- Art tour by rtc: day / dusk / night / 03:30 synthwave; comet
  preview at 2027-01-25 evening; tree-parallax 0.7 verdict

## P1: controllable walker - IN FLIGHT (P1.1 landed v0.44.0)

P1.1, the input spine, is live: type-11 events applying at their
stamped step on every replica; a step-stamped log consumed by
wk_step itself so live stepping and replay are ONE consumer (late
or missed events self-heal via snap-storm -> replay); USER mode
suspends autonomy with a 300-step shake-off; jump = the charged
long-jump; console verbs walk left|right|stop|jump|auto; the
tunnel carries type 11 so watch viewers stay lockstep. Timing:
next-step-boundary-bound - 0..33 ms, mean 16.5 - meets <=25 in
expectation, worst one tick, stated honestly. The wrist drives it
TODAY through the L2 bridge. SEEK (act 5, walk to <x>, v0.44.1) makes the
watch-visit steerable today. Remaining (P1.2+): BOOT-button verbs,
BLE pads / USB-host HID / classic bridge, phone-HTTP, local
cosmetic ack at input instant, owner short-lead ramp.


Latency law: one frame - <=33 ms median scheduled input-to-motion
(`walk lat`); the owner relaxed it from 25 ms on 2026-11-29 ("33ms
instead of 25ms is fine"). 0.75.0-rc1: ~27 ms median in the walker
harness (600 inputs, none above 51 ms); 0.74.2-rc13 measured 44-57 ms on
the bench.
Down-payments already landed: the future-ref buffer IS the
input-invalidation substrate (flush s_wkf on input, owner re-emits
short-lead); authority-mode escape hatch = the ownership machinery.

Controller reality: ESP32-S3 is BLE-only; DualSense pairs Classic.
Paths: (a) BLE pads (Xbox Series, Stadia, 8BitDo BLE), (b) USB-host
HID - wired DualSense, the honest 10 ms path, (c) classic-ESP32
bridge. Type-11 input events (type 10 = WK_PARAMS, shipped v0.43.0), exec-at-step, UDP burst + TCP mirror
(events only - never the pose channel). Sources: pad, console
(walker left|right|jump), BOOT button, phone-over-HTTP.

## P1.5: wh-link BLE control channel (designed - docs/WH-LINK-ADAPT.md)

wh-link v1 adopted verbatim (conformance suite passes on the build
host); panels join the Whitehat piconet as NimBLE peripherals on
the ring's proven GATT contract. BLE = control/pairing/status only
- never data or timing; acceptance = walker soak stays snap~=0
with a session active. CONSOLE 0x2F tunnels the existing console
grammar (sealed-only); STATUS 0x62 puts the fleet indicator on a
wrist; SAS pairing renders on the panel with BOOT-button confirm.
v2 (owner direction): full piconet CITIZENSHIP - tiered timing
law (Tier 0 us/TSF untouched; Tier 1 ms via wh-link TIMESYNC,
connection-anchor refinable; Tier 2 bulk), WH_MSG_WHMCAST tunnel
(verbatim whmcast over BLE - replicas transport-blind), hybrid
bridge for WiFi-orphan panels, BLE-only fleet-in-a-field mode
(everything but Mode A), and panels as the piconet's display
surface (DEVICE_SEEN ticker, THREAT_EVENT flash, HID_PROXY into
P1 input). Phases L0-L8; upstream items: WH_ROLE_PANEL=4 +
WH_MSG_WHMCAST.

## Scope guard (owner directive)

Core before creep: P1 controllable walker (the one-frame law, 33 ms), the
Mode A/B listening verdicts, the walker soak verdict, and the NYE
rehearsal FINISH before new panel display features start. The
watch-integration SPECS ship now (docs/SPEC-panel-link.md,
docs/SPEC-walker-port.md, docs/TO-WATCH-AGENT.md) because specs
unblock the other project in parallel at document cost; the
piconet-stats/graphs display surface is explicitly GATED behind P1.
Watch ranking received (TO-PANEL-AGENT) = the build order: 1 threat
interrupt (0x61 reuse), 2 find ticker (0x60 reuse), 3 PANEL_STAT
rate graph (0x6A), 4 GPS/time, 5 battery glyph, 6 LoRa.

## Operator visit (INVERTED per owner - TO-WATCH-AGENT-4; panel side DONE)

The owner's inversion deletes the coex problem: panels BEACON
(the L4 pseudonyms, already ~1 Hz), the watch SCANS (its day
job). Per-bond keys give the watch panel IDENTITY for free; the
connected lead is ranged via session RSSI. OPKEY 0x6B withdrawn;
canonical batch back to four; the Tier-0 sniffing flag deleted
rather than gated. Election + policy live watch-side; actuation =
existing CONSOLE / SEEK. Panel implementation cost: zero lines -
everything shipped v0.41.0-v0.44.1. Type-12 reserved-optional.

## Backlog

Delights: walker easter eggs (summit flag, Meow cameo, balloon, 73
slab); self-playing fleet Pong; NYE music-egg hook; mp3 trim <ppm>
P3: DDP / ArtNet ingest
P4: whmcast HMAC; signed OTA; /fw auth
P5: WAV; ducking; visualizer; mic/line-in DJ; Mode B variable
rates; manual mp3 tune
Sync: unicast referee/keyframe transport (300 ms -> 5 ms detection)
Cosmetics & open: overlay blink 33 ms/10 s; ES7210 disable-E noise
(benign); sd ls LFN_HEAP suspicion unconfirmed; v1 Mode B assumes
48 k stereo

## Standing workflow

Every change is a commit; releases are tagged; tarballs remain the
flash artifacts; the release gate holds (zero diags, version string,
suffix-safe feature strings, symbol + hash verification). The
seventeen doctrines live in README.md.

# WHM — the Whitehat Matrix fleet

Synchronized 64x64 HUB75 LED panels that share one world, one clock, and one
song. Each node is a Waveshare ESP32-S3-Matrix (ESP32-S3, 16MB PSRAM, SD,
ES8311/ES7210 audio, IMU/RH/RTC) driving an FM6126A panel at 26.67MHz,
`lsbMsbTransitionBit=0`, 7-bit CIE1931 - full-weight bit planes at ~200Hz.

A tiny pixel walker lives across the fleet: he crosses bezels mid-stride,
leaps between platforms when physics allows, sits to watch the sun, and -
one day in four, in the golden hour - walks past the Golden Gate, the Taj,
or Stonehenge, depending on where his panel believes it lives.

And a fire burns across them when you ask (0.76.0): Naomi Most's
[fireplace](https://github.com/nthmost/fireplace), a torrent swarm as fire -
the download is the flame, the peers feeding it the heat - one fire per
live torrent, or one across the strip (docs/FIRE.md).

![the fire across three panels](docs/img/fire-live-one.png)

## Feature matrix

| Area | What ships |
|---|---|
| World | Deterministic walker sim (pure f(anchor, step)); flora, birds-in-formation, sun v3, World Wonders; platform hops + style hop-offs |
| Sync | WiFi TSF shared clock (+-us); elections (rc12: the higher prio claims first after a power-up, and a member above the anchor's prio takes over once it holds the fleet key; equal prios keep their anchor; higher-name tiebreak between two claims); the walker's whole world is one record, pure f(anchor, step, inputs); the owner's WORLD (type 18) every 16 steps is compared byte for byte and adopted on any difference; inputs name their window and step, and a late one re-runs the past into its step (64-step rollback); timing-critical packets go by unicast to every peer with a broadcast net, and the fleet lead follows the measured one-way delay (0.74.2) |
| Ownership | The Baton (grace-until-successor-heard), the Edge Law (closest-panel off-world), the Cold Open (deterministic strip-0 crown at every respawn) |
| Convergence | Exact: a follower holds the owner's world at the same step or adopts it and re-runs to now (`RESYNC`), whatever the cause - no thresholds, no deltas. Type-9 keyframes carry ownership and diagnostics (the promise court still judges them); every frame is drawn ahead of its 60 Hz grid line and flipped AT it (0.74.2); an input typed at a panel applies at its next walker step, 10-43 ms on (0.75.0: `walk lat` ~27 ms median, the law one frame - 33 ms), and a panel that hears it after drawing that step re-runs from it (the rollback) and draws the right pose at its next frame |
| Oracle | Type-16 state-hash rungs every 32 steps: canonical-manifest FNV64 strict core + soft tag over seen/visits; divergences confess with step, both hashes and the full manifest |
| Telemetry | 1Hz `[W]` ledger per unit; UTC-stamped SNAP tapes and ORACLE confessions; passive browser fleet viewer (tools/) - any number of silent observers ride the broadcast for free |
| Audio | Mode-A fleet SHOW: the issuing unit conducts (pristine, beacons its phase on type-8), every other unit resamples to hold it - closed-loop PI servo (+-400ppm, ~0.1ms RMS simulated), physical drop/hold steps, late-join catch-up, fleet pause/resume (docs/MP3.md); Mode-B DJ tee :7778; 1Hz `[A]` ledger; (0.76.0-rc4) Mode L: a cast's sound (Opus, libopus 1.5.2 fixed point) played on every panel with each sample at its due, on the same engine (docs/MEDIA.md, "The sound") |
| Media | `.whm` player (frame = f(TSF); `fleet media play` starts from the line's deadline); live lane: browser (`http://<panel>/live`: a source previewed, the crop and zoom chosen over it, then Start/Stop - 0.76.0-rc2) or `tools/whmcast.py` -> one panel -> sealed type-15 unicast fan-out, every panel drawing each frame on the same grid line; (0.76.0-rc3) the frames JPEG, quality 90, 4:4:4 (or lossless RLE), decoded on every panel, the fan-out on a task of its own; (0.76.0-rc4) the sound beside the frames on their clock - Opus 128/160 kbit/s, `POST /stream/audio`, sealed type-20 to every panel's speaker, and the page plays it in step for Bluetooth, speakers or headphones; the page's cast in a worker; (0.76.0-rc5) a film whose sound the browser cannot decode (DTS, AC-3, E-AC-3, TrueHD) converted by `whmcast.py --serve` as it plays; (0.76.0-rc6) the panels' sound in lockstep - measured at the DAC's own instant, a dry descriptor made up at once (`media sound`, `fleet media sound`, `media trim`), the fan-out measured (`media txbench`); (0.76.0-rc7) the direct lane - `whmcast.py` (and `--serve`, for the page) sends every panel its frames and sound itself, the ingest only stamping when each is due (`GET /stream/peers`; `--relay` through the ingest); (0.76.0-rc8) each panel sent only its own 64 columns, the sound decoded as one channel, a larger TCP window, whmcast hardened (what waits for a panel kept while its due can be met; the name looked up once), the counters over HTTP (`GET /stream/status`), 16 sockets (it was 10), and ssh saying why it refused; (0.76.0-rc9) the sender keeps the clock - `whmcast.py` and `--serve` stamp every due on the panels' shared TSF (`GET /stream/clock`) and send every panel, One too, its own strip on its own queue, so a panel's stall costs only its own frames; each panel's JPEG quality following its link; One riding out a stall when it stamps; the panel's own line in `media status` (RAM, failed allocations, RSSI); `tools/whm_watch.py`, the watcher; ssh's key exchange in software; (0.76.0-rc10) the cushion - whmcast's lead as far as the panels' ring holds (1300 ms at 10-20 fps, the sound 1300, the page 1000), a held reply not taken for a slow link, the byte cap from a fit of latency and bandwidth, the page's timeline anchored on its frames, ssh's crypto in its PSRAM arena (it had taken internal RAM); (0.76.0-rc11) the stream - a cast is one long upload a panel (`POST /stream/push`: records, no reply a frame waits for; rc10's stall was a lost reply, sent again only when lwIP's timer fired 1.0-1.5 s later), the panels back to their pattern at one instant (the last frame's due; the sender's end), a live frame decoded ahead of its line and flipped on it, the panel's own transmissions counted (`wifi air`); (0.76.0-rc12) a 20 MHz channel asked for whatever the access point offers (`wifi width`), the page's volume slider setting the panels' sound too (`whmcast.py --volume`), the panels' own speaker level shown and set from the page (`/stream/volume`), and the page saying when a panel takes no frames; (0.76.0-rc13) a converted film scrubs whatever its container (the remux says its length; the page puts the browser's clock at the stream's start); (0.76.0-rc14) the stereo across the panels - each panel its own one-channel mix by its place in the strip, the sender's work (the page's box, `whmcast.py --spread`) - and a film still downloading played as it arrives, read from the disk by `whmcast.py --serve --media-dir <folder>`; (0.76.0-rc15) the music's two channels - every panel plays both mixed (the codec played one of them), or with `mp3 fleet spread on` its share by its place in the strip; one lane fleet-wide; video dithered below the panels' 7-bit step (`media dither`); writes (casts, uploads) need the fleet's write token (`http token`) - docs/MEDIA.md |
| Security | EdDSA identity (edwards25519 + BLAKE2b, Monocypher) + APPROVED pins (0.74.2-rc9: a person approves each panel, `keys approve`; a heard identity is pending until then); signed IDENTs; signed command envelope (284B, replay-windowed) - only an approved panel's runs, never an unsigned one; X25519 fleet keywrap (type-14) to approved panels only; keyed-BLAKE2b tags on the state plane (the Seal; strict once keyed; only the bare announce rides unsealed - docs/SEAL.md, docs/SECURITY.md); `secure strict`, `secure rekey` |
| Fire | `pattern fire` (0.76.0): Naomi Most's fireplace, ported (MIT) - flame height the download speed, width the fastest yet, the coal bed the progress, the heat the peers feeding it, smoke the peers it feeds; a fire per live torrent, one across the strip, a rotation; fed by her server's `/api/torrents` through one panel and a sealed beacon (type 34) to the rest; every panel draws its slice of the same fire to the pixel; her demo scenarios with no server (docs/FIRE.md) |
| Ops | OTA (self-judging; the source feeds three panels at once, a panel retries - 0.74.2-rc6), HTTP media replicate + sidecar hash cache (the source logs each file it sends), a fleet line's result line back on the console that sent it (rc6; 0.75.0: each sent twice, 30 ms apart, printed once), console over USB-JTAG, status/keys/secure/audio diagnostics |

- SSH remote console — wolfSSH, public-key only, per-device NVS host
  key (fail-closed); the FULL fleet console over the channel plus the
  live ESP_LOG tee. Keys: SD primary (/sdcard/.ssh/authorized_keys),
  NVS fallback. docs/SSH.md.

## Quickstart

Prereqs: ESP-IDF **v5.5.2** exported.

    idf.py build            # release gate: zero diags + feature-string
                            # probes + components/whlink/verify.sh
    idf.py -p /dev/ttyACM0 flash monitor

Or flash a release tarball (bootloader + partition table + app included):

    tar xzf whm-bringup-p0_<ver>-flash.tar.gz && cd whm-flash
    # see FLASHING.md inside; then:
    python3 -m serial.tools.miniterm /dev/ttyACM0 115200

First boot: the panel mints an EdDSA+X25519 identity and comes up with
fleet sync OFF - it hears the fleet (each identity it hears is PENDING:
listed, not trusted), but sends nothing, so the fleet does not see it and
it gets no fleet key.

Adding a panel (each line is saved; on its USB console):

    name Three                       # unique: home screen, SSID, Three.local
    tz PST8PDT,M3.2.0,M11.1.0        # the fleet's zone
    wifi join "<ssid>" "<pass>"      # the fleet's network
    sync auto                        # join: announces, IDENT, elections
    wander 2 3                       # its strip: position (0 = left), of N

After `sync auto` it and its peers hear each other's IDENTs (~15 s) -
pending on both sides. Approve, comparing fingerprints (`keys` on each
panel prints its own): on the NEW panel `keys approve <anchor> <fp>`,
then on the anchor `keys approve <new> <fp>` - the anchor tells the fleet
and hands the new panel its list (0.74.2-rc9; until rc8 the first IDENT
heard was trusted). The anchor then wraps the fleet key to it (`SEAL:
fleet key received from <anchor>`; `status` says `seal keyed STRICT`).
Tell every panel the new size from the
anchor's console - `fleet` runs only on the anchor (`sync anchor` makes a
panel the anchor; another console answers "this node is a follower"):
`wander <its index> 3` for the anchor itself, `fleet @Two wander 1 3` for
each other panel.
With BLE on, internal RAM runs short (0.74.2: `status` `mem: int` under
~20K): `ble disable`, then `reboot`, unless the BLE pad is in use.

## What the panels show

Drawn by this release's firmware on the virtual fleet (`sudo python3
tools/vfleet/vfleet.py gallery` - the pictures in docs/img), 4x.

**The screens** (`screen <name>`, `screen auto` rotates them; the button
steps):

| home | clock | timer | stopwatch |
|---|---|---|---|
| ![home](docs/img/screen-home.png) | ![clock](docs/img/screen-clock.png) | ![timer](docs/img/screen-timer.png) | ![stopwatch](docs/img/screen-stopwatch.png) |
| **music** | **level** (the IMU) | **env** (T, RH) | **net** |
| ![music](docs/img/screen-music.png) | ![level](docs/img/screen-level.png) | ![env](docs/img/screen-env.png) | ![net](docs/img/screen-net.png) |
| **sys** | **sd** | **vu** | **life** |
| ![sys](docs/img/screen-sys.png) | ![sd](docs/img/screen-sd.png) | ![vu](docs/img/screen-vu.png) | ![life](docs/img/screen-life.png) |
| **oracle** (shake the panel) | | | |
| ![oracle](docs/img/screen-oracle.png) | | | |

**The walker** (`pattern walker`) and **wander** (`pattern wander`), across
three panels:

![the walker](docs/img/pattern-walker.png)

![wander](docs/img/pattern-wander.png)

**The fire** (`pattern fire`, 0.76.0 - docs/FIRE.md has every mode):

| `fire each`: a fire per live torrent | `fire one`: the liveliest, across the strip |
|---|---|
| ![each](docs/img/fire-live-each.png) | ![one](docs/img/fire-live-one.png) |
| **`fire rotate 6`**: the next torrent every 6 s, its name at the turn | **`fire frame off`**: edge to edge |
| ![rotate](docs/img/fire-live-one-rotate.png) | ![frame off](docs/img/fire-live-one-noframe.png) |
| **`fire span off`**: each panel its own copy | **embers**: nothing live |
| ![span off](docs/img/fire-live-one-nospan.png) | ![embers](docs/img/fire-embers.png) |
| **`fire demo healthy`** (her scenarios, no server) | **`fire demo flash`**: a flash crowd |
| ![healthy](docs/img/fire-demo-healthy.png) | ![flash](docs/img/fire-demo-flash.png) |

## Console (the greatest hits)

    help [verb]             # every verb and every word it takes (rc11: the
                            # whole table - a release gate reads each
                            # handler and fails on a word 'help' leaves out)
    status                  # sync, ident (fp/pins/seal), audio servo, heap;
                            # each peer's whole version (rc7: rc10 too)
    sync auto|anchor|prio   # elections; 'sync media <host>' replicates SD
                            # (rc12) the higher prio is the anchor: after
                            # a power-up its wait is 20 ms shorter for
                            # each step of prio (100 steps: always first
                            # when the panels reach the network together),
                            # and a member above the live anchor's prio,
                            # holding the fleet key, takes over after
                            # 10 s + 20 ms a step below 255 ('sync anchor'
                            # saves 200: 11.1 s); equal prios keep the
                            # anchor; a 'sync follow' pin holds. (rc13) A
                            # panel without the key that hears a keyed
                            # fleet - an anchor back from a reboot - claims
                            # and mints nothing until that fleet's anchor
                            # wraps it the key (30 s at most)
    sync status             # peers, counters - 'full=' (fleet lines
                            # dropped), 'refused unsigned=' - and the
                            # sender: the display task's packets sent by
                            # whm_net_tx, dropped (ring full), worst ms
    pattern walker          # the world (Cold Open decree on every entry)
    pattern fire            # (0.76.0) Naomi Most's fireplace - docs/FIRE.md
    fire source http://<host>:8673   # this panel asks her server (one
                            # panel is enough: the fleet follows it)
    fire each|one           # a fire per live torrent | the liveliest,
                            # across the strip ('fleet fire ...': all)
    fire rotate <s>|off     # step through the live torrents
    fire span|frame|names on|off     # one fire over panels; the stone
                            # furnace; the names at each change
    fire demo [<name>]|off  # her scenarios, no server
    fire maxrate <MB/s>     # the rate that reads as a full blaze (5)
    fire                    # what this panel shows, and where from
    fire time               # (rc2) where a frame's time goes, stage by stage
    walk to <x> | walk stop # summon him; the Edge Law owns off-world
    walk diag [on|off]      # the 1Hz [W] + [P] lines (saved; see below)
    hud on|off              # strip tags + top-right clock (persisted)
    mp3 list|play n|next    # THIS unit (solo); 'mp3 help' for all
    mp3 fleet play <n>      # EVERY unit, sample-synced; this unit conducts
    mp3 fleet next|prev|pause|resume|stop   # the whole show
    mp3 fleet vol <0-100>   # every unit's volume, one deadline (saved)
    mp3 fleet spread on|off # (rc15) the stereo across the panels for the
                            # music: each unit its share of the two
                            # channels by its place in the strip (saved;
                            # 'mp3 spread' says this unit's). Off: both
                            # channels mixed, on every unit
    mp3 layout full|art|info|wall  # the music screen (saved); wall
                            # (rc10): in a show, one screen across the
                            # strip - the art on its first panel
    mp3 span on|off         # (rc10) in a show, the music text is one
                            # display across the strip ('wander' sets
                            # it); solo, each panel its own. Every panel
                            # of the strip on it: 'fleet screen music'
    mp3 diag off            # silence the 1Hz [A] ledger
    keys                    # this panel's fp + key; approved; pending
    keys approve <name> [fp]  # trust a panel (anchor: the fleet too)
    keys forget <name>      # anchor: fleet-wide, and a new fleet key
    secure [strict on|off|auto] [rekey]  # the Seal (auto: strict once keyed)
    status brief            # one line: 'fleet status brief' asks every panel
    screen next|auto        # music/oracle/home; oracle shake
    media play <f.whm>      # this panel; 'fleet media play <f>' = every panel
    media stop|status       # back to the screen; lane + file counters
    media dither [on|off]   # (rc3) video's dark colours dithered (on) or as the 7-bit table shows them
    wifi air                # (0.76.0-rc11) this panel's own transmissions:
                            # sent, failed at the radio (its retries ran
                            # out); the aggregation; Bluetooth; the RSSI;
                            # (rc12) the channel's width in use, the
                            # channel, its changes and beacon timeouts.
    wifi width [20|40]      # (rc12) 20 MHz asked for whatever the access
                            # point offers (the default); 40: take it
                            # where offered, for a test (next boot)
                            # 'wifi ampdu tx|rx on|off' (from the next
                            # boot) for a test; 'wifi stats': the driver's
                            # own counters, to the console
    http token              # the write token for casts, uploads and (rc7)
                            # the walker's buttons at http://<panel>/walk
                            # (paste it there once, or open /walk#t=<token>;
                            # from a computer: ssh <panel> http token)
    walk lat | walk stats   # input latency (law: 33 ms median - one frame,
                            # 0.75.0) + one-way delay; states seen
    fleet [@<panel>] <line> # on the anchor only ('sync anchor' first):
                            # every panel (or one) runs it at one deadline;
                            # each answers here with its last output line:
                            # [Three] sync media @one.local -> sync media:
                            # 5 pulled, ... (rc6; a failed line adds rc N:
                            # 75 dropped - 4 were already waiting there;
                            # 77 refused; 127 unknown verb). rc7: a line
                            # that comes UNSIGNED (from anywhere but a
                            # panel's console - the watch's tunnel, a LAN
                            # host) runs only what shows, plays or reads,
                            # with the settings those verbs save and the
                            # walker/mp3 packets some send on (one, 'mp3
                            # fleet vol', makes the panel sign 'mp3 vol
                            # <n>'); the rest is refused (docs/SEAL.md
                            # has the exact list)
    fleet ota @one.local force   # (on the anchor) every panel pulls One's
                            # image (three at once, the rest retry);
                            # 'force': even the same version; One prints
                            # 'fw: served ... to <ip>'

  ssh                     server status; addkey [sd] / rmkey / keys / newkey
  mem [tasks]             heap pools + per-task stack high-water

## SSH (headless console)

Mint once over USB: `ssh addkey ssh-ed25519 <b64>` (or `addkey sd ...`
to write the card, the primary store). Then from any LAN host, any
username: `ssh whm@<panel-ip>` — the entire console verbatim (per-task
stdio bridged onto the channel), live colourised logs between
keystrokes, the watch's line editor, `exit` to leave. One session at a
time; passwords are refused in the auth callback. Details: docs/SSH.md.

## The [W] ledger (1Hz while the pattern runs; `walk diag off` to hush)

    [W] step= lag= st= own=N[/ME] sx= cam= kf ok= or= snap= stale=
        wm= ms= pr= pn= tx= rx= draw<= flip late= lost= [ REPLAY]

| Field | Meaning |
|---|---|
| step / lag | window step; want-steps (visible during replay) |
| st / own | 4-char state; owning strip, `/ME` if this unit |
| sx / cam | walker x minus cam (fleet-screen x); One Camera accumulator |
| ok / or | promise verdicts matched; oracle rungs matched (0.62.0+) |
| snap | MATERIAL corrections (position/state); cosmetics heal silently |
| stale | frames at/behind current step - latency cosmetic, ~50% of rx is normal |
| wm / ms | cross-epoch corridor strays; promises expired unverified |
| pr / pn | valid future promises banked; nearest promise delta (+1..+6 healthy, -1 none) |
| tx / rx | wire tallies (rx is ground truth for peer health) |
| draw / flip | longest draw in the last second (the frame is drawn ahead of its grid line; under 8 ms flips on time); flips more than 0.5 ms past their line since boot / the worst; flips made at once because the clock went or jumped (0.74.2) - the [P] line below has the same per second |

Healthy non-owner: ok +25-30/s, pn small-positive, snap resting, wm/ms ~0.
Any frozen gauge now arrives with its cause printed beside it.

## The [P] budget (beside every [W] line, 0.74.2-rc3)

    [P] F fps | draw p50 A p90 B max C ms | late N (worst D ms) |
        ms mean/worst: in sim post kf tx sky back land fig diag ovl |
        naps K, wake +E us worst, X past

One walker frame, from the frame wait's wake to ready-to-flip, split into
stages. Each stage counts only its own time: a send inside the keyframe
block is `tx`, not `kf`.

| Stage | What runs |
|---|---|
| in | the inputs and keyframe mailboxes, the sky clock |
| sim | rollback re-runs and the steps (an oracle send inside is tx) |
| post | ownership, the WORLD judge (and any re-run it starts) and send, the show and sky clocks |
| kf | the owner's shadow steps and its keyframe |
| tx | inside the network sends, wherever they happen |
| sky | the pixels, in four (rc4; rc3 had one `scene`): the sky - its fill, glow rows, stars, sun, moon, clouds, hills |
| back | the wonders, the flora, the birds, the fireworks behind the land |
| land | the ground, the houses, the platforms, the ladders and stairs |
| fig | the walker and his things (fire, hammock, chair), the shows, the labels |
| diag | the [W] and [P] lines' own formatting (once a second) |
| ovl | the text overlay |

`fps` counts frames presented over the interval; `late` counts this
interval's flips more than 0.5 ms past their line, and the worst. On the
60 fps grid a frame has the 8 ms lead to be drawn in: `draw p90` and
`max` against 8 ms say whether FS-5 holds, and the stage columns say
where the time is.

`naps` (0.74.2-rc4): the display task's waits - the frame wait, the
flip's wait for its line, and the 5.5 ms hold after each flip - sleep
on the task's own hardware alarm instead of spinning: up to three a
frame (the flip's wait naps only when the draw ends 0.9 ms or more
before its line), up to 180 a second at 60 fps. The frame wait and the
flip's wait wake
0.4 ms early and spin that tail: `wake +E us worst` is the latest such
wake after its arm time, and `X past` counts wakes that came after the
moment itself (E over 400 us) - a flip, or a draw's start, that the
nap made late. Expect E in the tens of microseconds and X at 0.

`walk bench` (rc4) times the frame's primitives once, on the display
task at the head of its next frame (that frame comes ~0.1 s late), and
prints one line:

    [B] fill F us | pixel: set_pixel A ns, wk_px B ns, direct K ns,
        off the glass C ns, in a row rect D ns | sinf E ns | floorf G ns |
        i64 div H ns | sky I us | wall_tm J ns

A full-screen fill; one pixel through the driver, through the walker's
wk_px, written straight into the bit planes (rc5; `direct (none) 0 ns`
when the build has no direct path), rejected off the glass, and as part
of a one-row rect; then sinf, floorf, a 64-bit divide, one whole sky at
the current time, and one wall-clock conversion. With the harness's
count of what a frame does, these say what the `sky`/`back`/`land`/`fig`
columns are made of. rc4 on the panel: fill 2,671 us, set_pixel 2,141 ns,
wk_px 2,279 ns, sky 7,266 us.

**The HUB75 driver is vendored** (0.74.2-rc5): `components/esp-hub75` is
esp-hub75 0.3.6 (MIT) plus `whm-fastpath.diff` - a row-wise `fill`, a
branch-free single pixel, and `direct()`, the frame's draw buffer for the
walker's own pixel writes (`whm_direct_px`, `main/display_hal.h`). Why,
what, and how to update it: `components/esp-hub75/WHM-PATCH.md`;
`sh tools/hub75/run.sh` proves the vendored copy is the published one
plus that diff and that every word it writes is the published driver's.

## Fleet viewer (tools/)

    python3 tools/whm_bridge.py        # UDP :7777 -> ws://host:8777
    # open tools/whm_viewer.html, connect - terrain twin, telemetry
    # scope with reticle, flight recorder with click-to-inspect + EXPORT
    python3 tools/whm_oracle_diff.py one.log two.log   # first-divergence finder

Phones/tablets: browse to http://<bridge-host>:8778/whm_viewer.html -
the bridge serves the page (iOS Quick Look and file previews render
HTML statically, no JS); served this way it prefills the WS address
from its own host and auto-connects.

Observers are free: the viewer never transmits - kitchen, bedroom, N rooms,
same broadcast. Full world+sprite ported verbatim from ui.c (pure f(chunk));
golden-hash lock lands with RSK M2.

## Wire protocol (UDP :7777 broadcast, magic WHML)

| Type | Size | Purpose |
|---|---|---|
| 1 | ann (62) / 82 verified | announce/election + telemetry; a keyed panel also sends a verified copy: ann + 4 B (its one-way delay p95) + a tag over both and its own IPv4 address - only that copy moves a name in the unicast peer table (0.74.2) |
| 3 | **284 signed** (212: refused) | fleet command (deadline-exec; EdDSA + nonce, an approved signer only); unicast to every peer, then 3 broadcasts |
| 4 | 172 +16 sealed | Mode-A show session (conductor, epoch, start position, track + sha; STOP / PAUSE flags) |
| 6 | 96 +16 sealed | Mode-B DJ announce (playing, rate, channels, sender, title); sealed since rc9 |
| 7 | 44 +16 sealed | NYE fleet takeover (sender, tz, year, show start TSF); sealed since rc9 |
| 8 | 52 +16 sealed | Mode-A conductor beacon (epoch, tsf, smoothed phase) |
| 9 | +16 sealed | walker keyframe (30Hz; ownership, diagnostics); unicast to every peer, a broadcast every 30th |
| 10 | +16 sealed | wkparams (anchor, cam position, scroll Q8) - for viewers; panels no longer correct from it (the camera belt retired in 0.74.2: WORLD carries the camera exactly) |
| 11 | 36 / 44 v3, +16 sealed | walker input; v3 names its window (anchor) and step; unicast + one broadcast |
| 13 | 152 signed (88: rc8) | IDENT (name + EdDSA + X25519 keys, signed by its key; pending until approved - rc9) |
| 14 | 112 | KEYWRAP (fleet key, per-peer X25519 AEAD; to approved panels only) |
| 15 | 52 + payload, +16 sealed | live video fragment, layout 4 (0.76.0-rc3: flags bit 0 the coding, JPEG or RLE; layout 3 refused) (sender, frame seq, fragment i/n, w, h, total, due TSF, pts; <=1400 B payload); unicast to each peer, broadcast when none is known (0.74.1, docs/MEDIA.md) |
| 16 | 24 / 40 sealed | oracle rung (anchor byte, step, core h64, soft h16); rx gates obey sizeof - the only law |
| 17 | 12 +16 sealed | dayclock: the anchor's daylight and minute of day (the fleet sky's zone) |
| 18 | 20 + record, +16 sealed | WORLD: the owner's complete walker world at a step (anchor, owner strip, inputs held); unicast + one broadcast (0.74.2) |
| 20 | 48 + packets, +16 sealed | live sound, layout 1 (0.76.0-rc4): 1..10 whole Opus packets of 20 ms (48 kHz stereo) from the ingest panel - stream, pre-skip, the first sample's index and due TSF; unicast to each peer beside the frames, broadcast when none is known (docs/MEDIA.md, "The sound") |
| 33 | 28 +16 sealed | display-mode beacon (sender, mode, seq; deduped); unicast + two broadcasts |
| 34 | 1,224 +16 sealed | the fire (0.76.0): the source panel's name, its newest snapshot and the one before (16 torrents each, fixed point), the names; once a second, unicast + one broadcast (docs/FIRE.md) |

Sealed = 16-byte keyed-BLAKE2b tag; a panel with the fleet key drops an
unsealed state packet (rc9: strict auto; `secure strict off` reopens the
grace window on one panel).

## Repository

    main/            first-party firmware (SPDX GPL-3.0-or-later)
    main/monocypher.*, main/minimp3.h   vendored (see THIRD_PARTY.md)
    components/whlink/                  BLE side-channel (verify.sh gate)
    docs/            SECURITY.md, rsk-architecture.md (library plan),
                     audits, watch-agent letters
    tools/           whm_bridge.py, whm_viewer.html, whm_oracle_diff.py;
                     the harnesses (walker, video, screens - the home and
                     music screens drawn by the real ui.c, pixel for
                     pixel - pinstore, ota, hub75) and the bench run;
                     vfleet (rc11) - the virtual fleet: the whole
                     firmware, main/*.c as released, on virtual panels on
                     this computer (tools/vfleet/README.md); fire (0.76.0)
                     - the fire's harness, fuzzer, her files for the tests,
                     the stand-in Transmission (tools/fire/README.md)
    docs/img/        the pictures above (vfleet gallery)
    dist-flash/      release-shaped flash set (flash.sh, FLASHING.md)

## Field record

0.61.1 soaked overnight unattended: pixel-perfect seam transits by
morning, dozens of live epoch turns, two passive browser observers in
other rooms. Divergences still occur - by design they now have a
ceiling and a half-life: detected within steps, converged within one,
storms ending in soft resync. Wrongness decays faster than it
accumulates; that inequality held for eight hours.

## Known gaps (the honest ledger)

- Oracle rungs need 0.62.0 on both units; `rung -` in the viewer means
  type-16 was never heard, not that anything is wrong.
- `stale` ~50% of rx is latency-vs-K cosmetics (tunable, harmless).
- The seen ring is part of the world record since 0.74.2 (WORLD heals
  it); the oracle soft tag still watches it.
- Viewer cam uses type-10 snaps + slope EMA (Q8 ramp scale unverified
  client-side; sub-0.7px between snaps). NYE plaza + fireworks are not
  simulated in the twin. One +-1px stride nuance pends the M2 golden lock.
- A fork now heals exactly at the next WORLD (<= 16 steps); a `RESYNC`
  line names the step it adopted. Between a broadcast-only (0.74.1)
  panel and a 0.74.2 one, inputs wait for the AP's DTIM as before.
- A member without the fleet key (approved by no one yet) never takes
  over a lower anchor, whatever its prio: it would mint a key of its own
  and split the fleet. Approve it; it takes over once keyed (rc12).
- A panel without the fleet key that hears a keyed fleet does not elect
  for up to 30 s, waiting for that fleet's keywrap (rc13 - the cure for
  an anchor's reboot splitting the fleet): an anchor that reboots alone
  leaves the fleet without an anchor until a member elects (about 15 s
  after), and takes the anchor back 11 s after it has the key; and the
  copies it goes by cannot be checked without the key, so one replayed by
  a forger delays a keyless panel's election that long, no more.
- An input typed at a panel takes the next frame (0.75.0); a panel that
  hears it after drawing that step - about one input in four, estimated
  from the one-way delays the rc13 bench measured (median 8.7 ms, p95 80,
  a tail to 287) - re-runs from it and shows the walker a step or two
  on: a skip on that panel, never a split. `fleet walk ...` lines keep
  their 1-2 steps after the deadline (the line already waited out the
  fleet's lead).

- The fire's coal bed is Transmission's `percentDone`: a daemon that
  reports 0 while data moves (seen on the owner's for two new torrents)
  leaves the coals dark under a burning flame. Her server is plain HTTP
  with no login: the torrent list, names included, is readable by anyone
  on the LAN who can reach it (docs/FIRE.md).

- wolfSSH first on-device handshake pending (the bundle's own
  [VERIFY-HW] marker) — the API paths meet real silicon at first login.

## License

GPL-3.0-or-later for all first-party code (see `LICENSE`); complete
third-party inventory and the BSD-3-relicense audit in `THIRD_PARTY.md`.
The fire (`main/fire_core.c`) is a port of Naomi Most's fireplace, MIT -
her notice is in the file, and her original files used by the tests are
in `tools/fire/naomi/` with her `LICENSE`.
Spoiler: nothing in the link graph is copyleft but us.

73

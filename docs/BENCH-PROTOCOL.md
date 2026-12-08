# WHM bench protocol — 2026-09-10 ladder (run top to bottom)
Record: serial snippets for every FAIL, photos for visual verdicts.
Prereq: both panels flashed 0.69.3, monitors 0.10.8, viewer 20111c94.

## T0 — flash + identity (5 min)
1. Co-flash One + Two (flash.sh). Boot both.
   PASS: banner 0.69.3; no resets; `status` shows fw 0.69.3 on both.
2. `help ssh` → usage row. `help` lists ssh + mem.
   PASS: no 'unknown command'.
3. `fw` grammar spot: `fw test fast` → "nightly show armed (10x)".
   (Let it run ~1.2 s; `fw` to disarm if needed.)

## T1 — SSH verification suite ([VERIFY-HW] closure, ~15 min)
Key already on card from your session (ed25519).
1. `ssh` on panel → "1 authorized key(s)".
2. From pikachu: `ssh jstockdale@192.168.1.175`.
   PASS: MOTD (version/ip/rssi/uptime/heap), prompt `whm> `.
   Client hostkey warning expected ONCE if newkey ever ran.
3. Over SSH: `help`, `status`, `version`, `mem` — output arrives
   on the channel; USB REPL stays silent for these.
4. Log tee: on USB run `fleet chime`; over SSH watch chime logs
   appear between keystrokes, colourised; USB keeps full feed.
   Then over SSH: `log debug` → telemetry streams; `log info`.
5. Editor: up-arrow history, ctrl-a/e/w/u, ctrl-l. PASS: no garbage.
6. `exit` → "bye", clean close. Reconnect works.
7. One-session law: hold session A open; second `ssh` attempt.
   PASS: refused/queued, session A unharmed; panel logs it.
8. Wrong key: `ssh -i /tmp/nokey ...` (fresh keypair) → refused,
   panel logs pubkey REJECTED with user.
9. Password probe: `ssh -o PubkeyAuthentication=no ...` → three
   refusals logged, never a prompt loop crash.
10. `ssh keys` list; `ssh rmkey <n>` on a scratch key; `ssh newkey`
    → reboot → client warns hostkey changed → accept, login OK.
11. ECDSA path (optional): ecdsa-sha2-nistp256 key addkey sd → login.
12. After first successful login: `mem` — record internal min-ever
    (the post-handshake number of record).

## T2 — RAM comfort ladder + BLE (the campaign goal, ~20 min)
1. Baseline: `mem tasks` BLE-off. Record min-ever + stacks for
   bf_cli/bf_pump/dj_srv/whm_sync_tx/ssh (now PSRAM).
2. Three clean boots (power-cycle, let each reach ui: alive).
   `status` → whlink line no longer 'fuse'.
3. `ble enable` → expect whlink up, NO chime loss, no reboot.
4. `chime` → plays. `fleet chime` → both panels.
5. `mem tasks` — PASS: internal min-ever ≥ 40 K (target ≥ 50 K).
6. Soak 10 min (pattern walker running, SSH session open, BLE on).
   `mem` again — PASS: min-ever stable (no slow leak).
7. Record the trio: post-wifi / post-bring-up / BLE-on min-ever.

## T3 — rituals + sky (fleet-dusk, eyes + camera)
1. Campfire v2 full arc: seat +5, 4 stones, THREE logs arriving
   one per fetch beat, flame 3-wide/3-tall, licks to -4, rare -5
   spark, smoke leaning with wind, two embers, mallow at flame's
   edge, douse + steam pair. PASS: all beats present, no stray px.
2. Hammock: pick between supports 8-16 apart, lie, sway, nap-z,
   watch phase, pack-out. PASS: anchors solid (no parallax slide).
3. Constellations 3x: identify Orion / Dipper / Cassiopeia /
   Cygnus with halos; one per cycle, in-sky, clears glow band.
4. Monitor parity (AMOLED + Pro side by side) + viewer parity:
   same beats same instants; walker + telemetry twin alive.

## T4 — fireworks grammar (dark panel, ~5 min)
`fw test fast` (~1.2 s full arc) → `fw test` (12 s) →
`fw nye fast` → `fw` off. PASS: staging → burst → fade each time;
'(10x)' suffix only on fast.

## T5 — media + live lane re-verify (roadmap tie, ~15 min)
1. Mode A: `mp3 fleet play <n>` → both panels in sync (walk near:
   no phase drift audible). Full Mode A suite: T12.
2. Bulk-fetch: drop new mp3 on One's card → `media rescan` (or
   reboot) → Two pulls; `status` audio shows it fleet-wide.
3. Live lane: the full procedure is T15 (0.74.2). Screen share needs
   the page from `whmcast.py --serve` (a secure context); the panel's
   own http page plays video files only, and says so.
4. Mode B DJ: the full check is T13.

## T6 — monitors (10 min)
1. Ordered player: upd/s ≈ drawn/s on both boards during walker.
2. Sparklines: n=/mx= sane on AMOLED and Pro; boot card correct.

## T7 - BLE gamepad (R1, ~10 min; needs T2 BLE-on green)
1. `pad` -> idle. `pad pair` -> window opens.
2. Xbox pad: hold pair button until fast-blink. Panel logs
   connect -> encrypt -> "pad ready: Xbox Wireless Controller".
3. Stick left/right/center -> walker obeys FLEET-WIDE (both
   panels; it rides the same type-11 spine as `walk`).
4. A button -> jump. Release/center -> stop on change only
   (no inject spam: `pad` shows injected count vs rx).
5. Power-cycle the pad -> reconnect works (bond persisted).
6. `pad forget` -> clean; re-pair works.
PASS: verbs land <=1 step; no BLE/whlink interference; `mem`
min-ever unchanged vs T2.

## T8 - web control + Gamepad lane + ack + latency (R2, ~10 min)
1. Phone/laptop on Manor -> http://192.168.1.175/walk
   PASS: dark page, five thumb buttons, and (0.74.2-rc7) a token field:
   the buttons take the write token (`http token` on a panel's console,
   or `ssh <panel> http token`). Paste it once - the page keeps it - or
   open http://192.168.1.175/walk#t=<token>. Without it a button reads
   'REFUSED HTTP 401 - paste the token above'.
2. Tap left/right/stop/jump/auto -> walker obeys FLEET-WIDE;
   'rt Nms' shows round-trip (expect < 30 ms LAN).
3. ACK RIPPLE: every applied input (button, console `walk`,
   pad) fires a 240 ms cyan ring at the walker on the PANEL.
   (Monitor/viewer parity deferred by choice - panel is the ack.)
4. DualSense lane: pair the DS to the phone (Bluetooth settings)
   -> reopen /walk -> page names the pad. Stick left/right ->
   walker; Cross -> jump; Options -> auto. THE PS5 PAD DRIVES
   THE FLEET - no bridge, browser does the Classic radio.
5. API sanity (rc7: the token in the header, or ?t=<token>):
   curl -H "Authorization: Bearer $TOK" http://<ip>/walk/jump
   -> {"ok":1,...}; the same for /walk/sideways -> 400 "verb?";
   curl http://<ip>/walk/jump (no token) -> 401, "token required".
6. Law check: burst ~10 inputs, then on USB: `walk lat`
   PASS: median <= 33 ms - one frame (0.75.0; 25 ms until then) -
   measured send -> TRUE apply frame.
7. `mem` - min-ever unmoved vs T2 baseline.

## T9 - the white rabbit (owner's memory serves; ~3 min)
Speak the words at any door (USB, ssh, or fleet-wide).
Watch: gentle rain -> the world in glimmering green (~5 s) ->
shades + coat on the little guy. The other phrase brings the
message on screen, then colour falls back into place column by
ragged column. All three surfaces answer together from a SOLO
knock at any door - no fleet command needed (the sealed
beacon takes the theater). Rain falls on EVERY strip,
walker or not; the exit words hold a steady 3 s
everywhere; only the costume travels with the sprite. Serial answers in kind. Nothing of this in
README or help - and the gates prove that absence.

## T10 - cam torture (the timeline verdict, ~5 min)
1. Long walks BOTH directions on the panels; watch monitors +
   viewer: platforms/clouds must TRACK smoothly - no lurch at
   the ~5 s param cadence, no leftward sawtooth.
2. Reboot the owner mid-walk: level PARKS (never sails), then
   GLIDES home <=4 px/frame on resync - no teleport.
3. Force an election flap: one glide, no strobe between cams.
PASS on all three surfaces or the round reopens.

## T11 - the splice window (tearing verdict, ~3 min)
1. `fw test fast` three times in a row: bursts + fades must be
   whole frames - no horizontal shear, no half-old/half-new.
2. Speak the words; STARE at the rain for 60 s: columns fall
   clean, world-green flips whole. Take the pill; the colour
   wipe lands column-whole.
3. `walk auto` + pad stick wiggling fast: sprite and terrain
   move as one surface.
PASS = zero shear on all three; any tear reopens the round.
4. MONITORS: repeat 1-3 watching the AMOLED - boot log must
   show 'TE sync armed on GPIO9'; zero shear expected (TE
   race won by arithmetic). The Pro has NO TE pad and its
   SPI push (~21 ms) exceeds one scan: expect REDUCED tear
   (fewer seams), not zero - physics, noted in-source.

## T12 - the fleet SHOW (Mode A v4, ~45 min incl. soak)
Both panels flashed 0.73.3 (mixed versions never form a show; 0.73.0
and 0.73.1 never lock - their beacons die at the receive door).
1. Grammar: `mp3 help` prints the solo/fleet model. On One:
   `mp3 fleet play 3` -> BOTH play track 3 ([3] in the reply);
   `mp3 fleet next` -> both on 4; `mp3 fleet prev` -> both on 3.
   `mp3 fleet play banana` -> refused, no music change.
2. Same verb via the executor: `fleet mp3 play 2` -> ONE show, One
   conducts ("conducting"), Two prints "One conducts this one".
3. Lock: on Two `mp3 diag on` -> "[modeA] locked to One's beacon"
   within ~1 s; `[A] F err=` settles inside +-1 ms within ~20 s;
   music screen bottom line green `S+0.x ...`.
4. SOAK (the owner's bug): let 3+ tracks play through (auto-advance
   is conducted: both change track together). Stand between the
   panels at 10/20/30 min: no flam, no echo. PASS: `mp3` on Two shows
   |err| < 1 ms and `steps` small (0-2 after the start).
5. Late join: power-cycle Two mid-song -> within ~6 s it hears the
   re-announce, prints "missed the downbeat by ...ms - catching up",
   and is in sync again (by ear).
6. Pause/resume: `mp3 fleet pause` -> both stop, reply names the spot;
   `mp3 fleet resume` -> both resume from it together.
7. Solo exits: on Two `mp3 next` -> "leaving One's show"; Two plays
   solo and is NOT pulled back - not 5 s later, and not when One's
   track ends and the show auto-advances (0.73.3). A NEW `mp3 fleet
   play` on One brings Two back in. On One (conductor) `mp3 stop`
   -> "the show stops on every unit".
8. Panel gestures (music screen) in a show: tap-2 pauses the fleet,
   tap-2 again resumes it; hold = fleet next. On a unit playing SOLO
   after a fleet pause, tap-2 pauses that unit only.
9. Stop: `mp3 fleet stop` from either unit -> both silent, including a
   unit that walked out and is playing solo.
10. Beacon lost (0.73.3): mid-show, power off One. Within ~2 s Two's
   music screen reads `S lost` (not green) and `mp3` says BEACON LOST
   ... holding N ppm; at track end Two waits 5 s, then "show over".
11. Clock jump (0.73.3, optional): reboot the access point mid-show.
   Both units print "[modeA] show over: the show's clock jumped" within
   a second of rejoining - no long silence, no runaway. Restart the
   show by hand.
12. Fleet volume (0.74.0): `mp3 fleet vol 30` on Two (any unit, not
   only the conductor) -> "30 on every unit at one deadline"; both
   panels print "mp3 vol: 30 (saved)" ~1/3 s later, together; `mp3` on
   each shows `vol 30`. Reboot one -> still 30. `fleet mp3 fleet vol 50`
   -> each unit sets 50 once (no second broadcast).

## T13 - the DJ stream (Mode B, ~15 min) - the 0.73.3 crash fix
Both panels flashed 0.73.3; use a **44.1 kHz** track (most MP3s are).
1. On One: `mp3 dj 0`. Two prints "mode B: tuned to One.local ...",
   then "locked to One at 44100 Hz, playing" (0.72-0.73.2 claimed
   48000 and played 8.8% fast). PASS: correct pitch, in step by ear.
2. Soak 10 min across a track change on One: Two keeps playing and
   never reboots (0.72-0.73.2 overflowed the pump stack on the first
   servo step). `mp3` on Two: "dj: listening to One at 44100 Hz".
3. Busy follower: on Two `mp3 play 2` BEFORE starting the DJ -> Two
   prints "One is on air - this unit is busy ('mp3 stop' to listen)"
   and keeps its own track; `mp3 stop` on Two -> it tunes in within ~2 s.
4. Walk-out: while Two listens, `mp3 play 1` on Two -> "left One's
   stream - back when it restarts"; Two plays track 1 cleanly (no
   garble: two writers on one engine was 0.73.2's other crash path).
5. `mp3 dj stop` on One -> Two prints "One stopped"; `mp3 dj 0` again
   -> Two (now idle) tunes back in.
6. Kill One's power mid-stream -> Two prints "stream from One ended"
   within ~2 s and goes quiet (never a hang).

## T14 - the walker in lockstep (0.74.0, ~15 min) - Round F1
Both panels flashed 0.74.0; `walk diag` on both; `fleet pattern walker`.
1. Stroll 5 min, standing at the bezel: ground, platform edges and
   houses cross it with no 1-px step and no beat between the panels;
   the walker's two halves line up whenever he straddles it.
   PASS: on the panel that is NOT the conductor, zero
   `walker: ORACLE DIVERGENCE` and `[W] or=` climbing ~1/s; zero
   `at-step SNAP`, zero `CAM SNAP`, zero `snap storm` on both.
   (0.73.3 on your router: ORACLE DIVERGENCE every rung, SNAPs of
   3-12 px, the follower's camera +0.05..-0.8 px off and moving.)
2. A 10-minute window turn (the [W] `step=` restarts near 0): both
   respawn him together, no SNAP afterwards.
3. Re-entry: on Two `screen clock`, wait 30 s, `pattern walker` -> Two
   prints "re-entry - listening for the owner" and draws the SAME
   walker as One from its first frame (no teleport, no divergence).
4. Inputs: `walk jump`, `walk right`, `walk to <x>` from either
   panel. The sending panel reacts at its next frame (0.75.0: the
   one-frame law, 33 ms); the other joins within your Wi-Fi's delay (up
   to ~0.3 s) - one that hears it after drawing that step re-runs from it,
   and the walker skips a step there - then the two are identical again:
   at most one SNAP per input, none afterwards.
5. Router reboot (FS-3, now safe): both displays keep running through
   the drop; the walker re-anchors ("RE-ANCHOR ... windows") and both
   panels agree again within seconds. (0.73.3: displays freeze.)

## T15 – video end to end (0.74.2, two panels, ~30 min)
Both panels on 0.74.2, same AP, `sync auto`, strips set (`wander 0 2`
on One, `wander 1 2` on Two). A camera that films both panels at 120 or
240 fps. On the laptop, from the repo root (edit the first lines):

    ONE=one.local            # the ingest panel (the anchor is fine)
    TWO=two.local
    CLIP="$HOME/Movies/clip.mp4"
    PORT=8090
    for t in python3 ffmpeg ssh; do command -v "$t" > /dev/null || echo "MISSING: $t"; done
    [ -f "$CLIP" ] || echo "MISSING: $CLIP"
    export WHM_TOKEN=$(ssh "$ONE" http token)    # or 'http token' at One's USB console
    echo "token: ${#WHM_TOKEN} chars (24 expected)"

0. The token. `ssh "$TWO" http token` prints the same 24 characters (one
   token per fleet key). `fleet http token` on One prints "http: not
   over the fleet link ..." and changes nothing anywhere.
1. Peers. `status` on One prints `unicast: 1 peer (live video fan-out):
   Two@<ip>`, and on Two `... One@<ip>`. `media status` on both: `off`,
   ring 0/16.
2. File cast, the screen behind it. Put One on `screen clock`, Two on
   `pattern walker`. On the laptop:

       python3 tools/whmcast.py --host "$ONE" --file "$CLIP" --fps 10

   PASS: both panels leave their screen within ~0.5 s and show the clip
   across the bezel; filmed and frame-stepped, every change of picture
   happens on the same camera frame on both (at 240 fps one camera frame
   is 4 ms; a grid line is 16.7 ms). whmcast ends `exit 0` (`echo $?`).
   On Two, `media status`: `frames ... shown` within a few of One's,
   drops `late 0 full 0 mismatch 0`; a non-zero `shape` or `sender`
   means a stray sender - note it. ~3 s after the clip ends, One is back
   on clock and Two on the walker.
3. `media stop` on Two in the middle of a second cast: Two returns to its
   screen at once and stays there; One keeps playing. After the cast,
   a third one engages Two again.
4. The panel's page, plain http. Open `http://$ONE/live` in a desktop
   browser. PASS: the orange line says screen share and camera need a
   secure context and names `whmcast.py --serve`; both buttons are
   greyed. Pick a video file: it is previewed, nothing is sent. Start
   casting with the token field empty: the red line shows `HTTP 401`,
   says where the token comes from, and the cast stops. Open
   `http://$ONE/live#t=<token>`: the field fills, the address bar drops
   the `#t=`, and Start casting sends to every panel; a reload keeps the
   token. (0.76.0-rc2) Stop, then Start again: the panels go back to
   their screens 3 s after Stop and come back on Start. The crop: drag
   the box, size it by its corner, zoom with the wheel or slider, press
   Fill, Fit, Center; the panels show what "What the panels show"
   shows, the dashed lines in the box at their edges. Choose 2 panels,
   then 3: the frame follows. No panel resets (`fleet status brief`:
   no `rst=PANIC`) - 0.76.0-rc1 panicked One and Three within 20 s.
5. Screen share and camera. On the laptop:

       python3 tools/whmcast.py --host "$ONE" --serve "$PORT"

   Open `http://localhost:8090/live` (the port above). Share screen
   30 s, then Camera 30 s. PASS: both panels in step as in 2; the
   status line counts frames; Ctrl-C ends the forwarder.
6. Refusals show. In that page set W to 600: it snaps to 512. From a
   second computer (another IP address - one client is one address)
   cast to `$ONE` while the first is casting: its page shows `REFUSED
   HTTP 409: another client is casting ...` and keeps it on the red
   line until the first stops for 3 s. One lane: while the laptop casts
   to One, start a second cast to `$TWO` - whmcast stops with `409 One
   is casting to the fleet - cast there, or wait until it idles 3 s`,
   and both panels keep showing One's frames. (Cast to both within a
   second of each other: both panels settle on the same one - the lower
   name - and the other caster gets the 409.)
7. Upload (no window any more - the token is the key):

       python3 tools/whmconv.py "$CLIP" /tmp/clip.whm --size 128x64 --fps 12
       cp /tmp/clip.whm "/tmp/My Clip.whm"
       python3 tools/whmcast.py --host "$ONE,$TWO" --upload /tmp/clip.whm "/tmp/My Clip.whm"

   PASS: `201` four times; `media list` shows both names on both panels.
   `WHM_TOKEN=000000000000000000000000 python3 tools/whmcast.py --host
   "$ONE" --upload /tmp/clip.whm` prints `refuses clip.whm ... 401` and
   the token's how-to, and exits 1. A file larger than the card's free
   space is refused with `507` before any of it is sent (the preflight).
8. Fleet play. On the anchor: `fleet media play clip.whm`. PASS: both
   print the same `downbeat in` slot (`media: ... downbeat in N ms`),
   stay on their screens until then, start on the same camera frame
   and end together, back on their screens. Then `fleet media play "My
   Clip.whm"`: both play it (the quotes cross the fleet link).
   `media play clip.whm loop` on One, then `media stop`: back on its
   screen.
9. Router reboot during a `.whm` (optional): both print `media: the show
   clock jumped (a new TSF timeline) - media stopped` and return to their
   screens; a live cast shows again in step once the TSF is back. A
   Wi-Fi blip that keeps the TSF (unplug the AP's uplink, not its power)
   only holds the picture.
10. With a phone joined to the AP in power save (DTIM buffering on),
    repeat 2. PASS: as before - video goes unicast; fleet commands still
    land on their deadline.

11. (0.76.0-rc3) JPEG, the frame rate, the colour. Three panels, all on
    rc3 (rc2 and rc3 refuse each other's type-15: flash all three). The
    script `whm_cast_test_rc3.sh` runs these with the clips it makes:
    - A cast as in 2, `--size 192x64 --fps 15` (JPEG quality 90 by
      default). PASS: whmcast's last line says ~15 fps of frames taken
      (`accepted` near `sent`), a few KB a frame; on every panel `media
      status`: `frames: N jpeg` with N near One's, `drops: late 0`,
      `decode 0`; on One `fan-out: ... due +3xx ms` (positive: the frames
      reach the peers in time). Record `decoded in X ms (worst Y)` on each
      panel - the decode time on the panels was estimated, not measured
      (5–10 ms).
    - The same at `--fps 30`: whmcast's accepted count, and One's
      fan-out waits, say how much of the air a quality-90 cast takes.
    - `--codec rle` (lossless) at 15 fps: ~2 fps, and whmcast says the
      frames reach the other panels too late - rc2's numbers, kept as
      the lossless choice.
    - The page (as in 4): the quality slider changes the KB a frame;
      `lossless` says what it costs; the setting survives a reload.
    - The colour: a dark gradient, dithered, then `fleet media dither
      off`, then on. PASS (filmed, close): with the dither the dark
      steps are gone and the colour holds; without it, bands. `media
      dither` on each panel says which; it survives a reboot.
12. (0.76.0-rc4) The frame rate again, the sound, SSH. Three panels, all
    on rc4 (rc3 shows rc4's frames but plays no sound). The script
    `whm_cast_test_rc4.sh` runs a-d with the clips it makes (one has a
    white flash and a click together once a second):
    a. SSH: `ssh <panel> status brief` on each of the three. PASS: all
       answer (rc3: `handshake failed: -1033`).
    b. The frame rate: a cast as in 11, `--fps 15`, then `--fps 30`.
       PASS: at 15 fps `accepted` near `sent` (rc3: 120 of 300 asked);
       at 30 fps, record the count. On One `media status`: record the
       fan-out line and `the last's time` under it (seals, sendto, the
       slowest, pauses, the sound) - where rc3's ~6 ms a datagram goes.
    c. The sound from whmcast: the clapper clip, `--fps 15`, sound on
       (128 kbps), then `--sound-kbps 160`. PASS: whmcast's last line
       `sound: N bundles, N taken, 0 refused`; by ear the three panels
       click as one (no echo, no flam); filmed, each panel's flash and
       its click together (a camera's own sound may lag its picture by a
       frame or two: compare the panels with each other first). On every
       panel `media status`: `sound: playing` while it runs; `packets:
       ... concealed` a handful at most, `late 0`; `on time` within
       +-1 ms and its worst under 2 ms (the engine's own view, the
       markers' noise in it), `steps 0`; record `decode X ms a packet
       (worst Y)` - not measured before (estimated 1.5-4 ms).
    d. The speaker's owner: during c, `mp3 play` on Two (a track on its
       card). PASS: Two plays the track; its `media status` says `sound:
       busy (mp3 playing)`; after `mp3 stop` the cast's sound comes back
       on Two by itself.
       Then `media stop` on Three: Three silent at once, its picture back
       to its screen; One and Two play on.
    e. The page (`whmcast.py --serve`, then http://localhost:<port>/live
       on the computer): a video file with sound, "on the panels" and
       "here, in step with them" ticked. PASS: the page's sound line
       counts bundles taken; with the computer's speakers, then
       headphones, then Bluetooth, the computer's sound and the panels'
       together - record where the earlier/later slider had to go for
       each (the page shows the delay it uses and the output latency the
       browser reports). Screen share of a tab with "share audio": the
       same. The panel's own page (plain http): the sound controls off,
       and it says why.
    f. (0.76.0-rc5) A film whose sound the browser cannot decode (DTS,
       AC-3; `ffprobe` says which), through the page served by rc5's
       `whmcast.py --serve`. PASS: under the file's controls the page says
       its sound is DTS (or AC3), that whmcast converts it; the film's
       sound on the panels and from the computer, together; a seek
       (the bar) lands where it was put and the sound follows within
       ~0.5 s; loop on, the end starts it again. Record whmcast's lines
       and `media status`'s sound lines on One during the film.
13. (0.76.0-rc6) The panels' sound in lockstep; the fan-out measured.
    Three panels on rc6. `whm_cast_test_rc6.sh` runs a-c:
    a. The transport bench, the cast stopped: `media txbench` on One.
       Record its table: a sendto's time for each kind, the waits, the
       seal, and what a 9.6 KB frame would take each way - the relay's
       cost, on record (rc7, the owner's choice: the computer sends
       every panel its frames itself; the relay stays the fallback).
    b. The sound in lockstep: the clapper clip, `--fps 15`, sound on.
       During it, `fleet media sound` on One (the three in one place).
       PASS: on each `on time` within +-0.5 ms and its worst under 1 ms,
       `0 dry` (or a handful, each made up), `steps 0`; `woke` is how late
       the pump came after the DAC's instant - what rc5 measured off by.
       By ear, standing as far from each panel: one click, no flam. If
       one panel still sounds early or late, measure the distances to
       where you listen and `media trim` the nearer panels (2.9 ms a
       metre), then listen again.
    c. The frame rate with the sound's full datagrams: the busy clip at
       `--fps 15` with sound. Record `accepted` against `sent` and One's
       `media status` (the fan-out and `the last's time`).
14. (0.76.0-rc7) The direct lane. Three panels on rc7 and rc7's
    whmcast. `whm_cast_test_rc7.sh` runs, after SSH:
    a. Every panel's `GET /stream/peers`. PASS: each answers `fw
       0.76.0-rc7` and hears the other two. (A 404: that panel is not
       on rc7, and whmcast relays through One.)
    b. 13a as in rc6: `media txbench` on One, the cast stopped - the
       relay's cost, on record.
    c. The frame rate on the direct lane: the busy clip (~9 KB a frame)
       at `--fps 15` without the sound, `--fps 20` and `--fps 30` with
       it; then `--fps 20` with `--relay` (rc6's way) for comparison.
       PASS: whmcast's first lines say `the cast goes direct: One
       stamps, whmcast sends to One, Two, Three`; `accepted` close to
       12 s x the fps asked at 15 and 20 (at 30 record it); its last
       line `direct to Two N frames ..., Three N frames ...` with none
       or few `dropped behind`; every panel's `frames shown` within a
       few of One's; One says `direct: N stamped here and sent to every
       panel by the sender` and no new `fan-out:`; Two and Three `direct:
       N sent here by the sender`. The relayed row: what rc6 gave
       (the owner's 8-10 fps).
    d. 13b on the direct lane: the clapper clip, `--fps 15`, sound on;
       `fleet media sound` during it; one click from every panel.
    Then the page: `whmcast.py --serve` and a film at its own rate. PASS:
    whmcast says `the page's cast goes direct: ...`; the film's frame
    rate on every panel, its sound together; at the next cast (10 s
    after the last) it prints what the last one took on each panel.
15. (0.76.0-rc8) The strips and the hardening. Three panels on rc8 and
    rc8's whmcast. `whm_cast_test_rc8.sh` takes the token from One's USB
    console and every panel's counters over HTTP (`GET /stream/status`);
    SSH is a check only. It looks each panel's name up once and keeps
    the address.
    a. Every panel's `GET /stream/peers`. PASS: `fw 0.76.0-rc8`, its
       strip (One 0, Two 1, Three 2), and it hears the other two.
    b. 13a as before: `media txbench` on One - the seal's cost, on
       record.
    c. The frame rate with each panel its own strip: the busy clip at
       `--fps 15` without the sound, `--fps 20` and `--fps 30` with it;
       then `--fps 20` with `--whole` (rc7's way) and with `--relay`
       (rc6's). PASS: whmcast says `the cast goes direct: ... each its
       own strip (One 0, Two 1, Three 2)`; `accepted` close to 12 s x
       the fps asked at 15 and 20 (at 30 record it), and above rc7's
       (13.7, 9.9, 8.8); few or no `past due before they went`; every
       panel's `frames shown` within a few of One's; One's sound
       bundles not late. Record whmcast's figures (each panel's upload
       and the due left) for every row, and `decode` in each panel's
       `media sound` (the one-channel decode; rc7: Two 11.5 ms, worst
       110).
    d. 13b with the strips: the clapper clip, `--fps 15`, sound on; one
       click from every panel.
    e. At the end, One's `ssh` (status): `last refused` and the memory
       then, if a connection was refused during the test.
    Then the page: `whmcast.py --serve` and a film. PASS: the page's
    status says `each panel its own strip`; the film's frame rate on
    every panel, its sound together.
16. (0.76.0-rc9) When does it work, when does it not. Three panels on
    rc9 and rc9's whmcast and watcher (`whm_rc9_update.sh` puts both
    where you run them). `whm_probe_rc9.sh` (~6 min) casts five clips
    with a tone under each – still (bars), moving, busy (moving plus
    noise), pure noise, scene cuts (bars and noise in turn, 2 s each),
    and a file of yours if `FILE=` is set – at 20 fps, quality 90 with
    the adaptive quality on and off, and noise at 60; each cast watched
    by `whm_watch.py`; then `ssh -v` on every panel and One's `ssh`
    status. It changes nothing on the panels.
    a. Every run: PASS: whmcast says `the cast goes stamped: whmcast
       keeps the clock ... each its own strip (One 0, Two 1, Three 2)`;
       `0 skipped (late)` or close; in the table every panel's
       drew/sent within a few frames, `cut 0s`, `snd -0` or close, and
       no `re` (re-anchors: stamped, none happen). Record the table, and
       for any run with cuts the panel's `watch-*.txt` line (what it
       lost, and why) and `cast-*.csv` (the uploads and the due left
       around it).
    b. The quality: with adapt on, a panel whose link is slow shows its
       quality range below 90 in the table; the noise runs the most.
       PASS: adapt on cuts no more than adapt off for the same clip.
    c. ssh: PASS: every panel `answers`, and One's status has no new
       `last refused`. Record each `(N s)` – the key exchange's time in
       software math – and One's `crypto arena` line.
    d. Then the page through `--serve` with `whm_watch.py` beside it (the
       update script prints the line). PASS: `the page's cast goes
       stamped: ...`; the watcher's summary: no panel cut for more than a
       second at a time, `re-arms` 0 or a few, `allocations failed 0`,
       internal RAM least above 8 KB.
17. (0.76.0-rc10) The cushion and the holds. Three panels on rc10 and
    rc10's whmcast and watcher (`whm_rc10_update.sh`); Three's key on its
    card (`fleet @Three ssh addkey sd ssh-ed25519 <base64>` from One).
    `whm_probe_rc10.sh` (~7 min) first says this computer's link (Wi-Fi,
    power save) and pings the router and every panel 10 s with nothing
    casting, then 16's matrix, busy at rc9's 800 ms lead beside rc10's,
    each run pinged beside.
    a. The network. PASS: no ping over 300 ms with nothing casting. If
       the router's pings hold too, the hold is this computer's link; if
       only the panels', the access point's side - record both.
    b. Every run: whmcast says `lead 1300 ms, the sound's 1300 - the
       panels' ring 34 frames, 1500 ms ahead`; in the table every panel's
       drew/sent within a few frames and `held` small. Where the replies
       were held, the run still keeps its quality (no fall to 35 from
       holds alone) and the busy run at rc10's lead draws more than at 800.
    c. ssh: PASS: every panel `answers` (Three with its key), and `heap=`
       in One's `status brief` the same before and after (rc9: 43 -> 10
       KB); One's `ssh` says `wolfSSL allocates there (rc10)`.
    d. The page through `--serve` (1000 ms) with the watcher beside: no
       cut over a second while the pings show no hold.
18. (0.76.0-rc11) The stream. Three panels on rc11 and rc11's whmcast
    and watcher (`whm_rc11_update.sh`). `whm_probe_rc11.sh` (~10 min):
    this computer's link (Wi-Fi or wired; no network name is read), 20 s
    with nothing casting (pings 5 a second to the router and every panel,
    the panels' own counters, this computer's), then the same clip a
    request a frame (rc10's way) and streamed, twice each, turn about;
    still, moving, busy, noise and cut clips streamed; busy at 30 fps -
    each watched by whm_watch.py and pinged; One's `wifi stats` before
    and after each; ssh on every panel; a table and what the numbers say.
    a. The fix. PASS: the streamed runs (B1, B2) draw 97% of their frames
       or more on every panel while the requests' runs (A1, A2) lose
       frames in the same minutes - or both hold (a quiet stretch: run it
       again when the picture stalls). whmcast says `streams (one upload
       a panel, no reply waited for)`; FAIL if a streamed run cuts for
       seconds while its pings are clean (record `waited` and `the way
       there` from its line).
    b. The end. Every panel goes back to its pattern in the same frame as
       a cast ends (by eye, or a phone's slow motion): `media: One's cast
       ended (its sender said when)` on One's console.
    c. The decode. `media status` on every panel: `lines: N decoded ahead
       of their line, M on it` - N all but a few at 20 fps; a clap
       (BENCH 12d) lands with its picture, not a decode after it.
    d. The air. The table's `txfail` per panel and the pings: record
       them. The counter itself is held against the pings (a panel that
       answered N pings counted N transmissions at least) - if the probe
       says it undercounts, its failed share is a floor, not the figure.
    e. Once more with this computer on a cable (or the router's 5 GHz
       band): the two tables side by side say whether the loss is on this
       computer's Wi-Fi leg or at the panels.
    f. Optional, after a-e: `AB_AMPDU_PANEL=Two` in the probe - two more
       casts with Two's aggregation off (it is rebooted twice and put
       back). Compare Two's pings lost and `txfail` with and without.
19. (0.76.0-rc12) Twenty megahertz; the volume; a quiet panel. Three
    panels on rc12 and rc12's whmcast and watcher (`whm_rc12_update.sh`).
    a. The width. `wifi air` on every panel (the update script prints
       them): PASS: each ends `20 MHz (ch <n>), 0 channel changes, 0
       beacon timeouts`. 40 MHz with the gateway offering it: FAIL - the
       pin did not hold (record the line and the boot log's `the channel
       width was not set`, if there).
    b. The holds. `whm_probe_rc12.sh` (~10 min; this computer on 5 GHz
       as in the third rc11 probe): `THE QUIET MOMENTS` in its last
       lines counts the moments with two panels or more held over 250 ms
       at once, against the third rc11 probe by the same count (30 in
       five minutes, 18 with every panel, the longest 0.7 s; the second
       probe 19, the longest 2.6 s). PASS: 7 or fewer in five minutes (a
       quarter). 8-15: fewer, not gone. More: the width was not it.
       Record the count, the longest, and `THE WIDTH` line (each panel's
       width and channel, the channel changes and beacon timeouts).
    c. The volume. The page through `--serve`, a film with sound: the
       slider at 100, 50, 20 - the panels and this computer go down
       together, in step. `panel speakers: max <n>` shows the panels'
       saved level; type another, Set: every panel's speaker follows
       (`mp3 fleet vol` on any panel's console says the same number),
       and the slider's range is under it.
    d. A quiet panel. Mid-cast, take one panel off the network for ten
       seconds (`wifi clear` is too much: pull its power, or block it at
       the router): within ~4 s the page says `NOT SHOWING: no frames
       taken by <panel>` in red and whmcast's terminal `<panel> takes no
       frames`; back on, the notice goes and the terminal says `takes
       frames again`.
20. (0.76.0-rc13) A film scrubs. The page through rc13's `--serve`, a
    film whose sound it converts (the note under the file says so) - an
    MP4 if there is one, and the film that could not be scrubbed on
    rc12. Drag the slider to the middle, then near the end, then back:
    PASS: each time the picture and the sound go on from the new place
    within ~2 s and the time beside the slider reads that place (not
    0:00), on the panels too. FAIL: the picture stands still, or the time
    counts from 0:00 - record the file's container and codecs (`ffprobe
    <file>`), and the browser's version.
21. (0.76.0-rc14) The stereo across the panels; a film still downloading.
    Three panels on rc14 in a row, their strips set; rc14's whmcast.
    a. The stereo. The page through `--serve`, a film with a wide mix (or
       a left-right test: `ffmpeg -f lavfi -i sine=f=440 -f lavfi -i
       sine=f=880 -filter_complex join=inputs=2:channel_layout=stereo
       -t 30 lr.wav`). The box clear: the same on every panel. Ticked:
       the left tone from the left panel alone, the right from the right,
       both from the middle; a voice in the centre from all three as
       before. The sound's line reads `(stereo across 3 panels)`. PASS by
       ear; record whether the separation is enough at the usual
       distance (a width control is the follow-up if not).
    b. Its cost. `media sound` on a panel with the box clear and ticked:
       record `decode ... ms a packet` both ways.
    c. A film still downloading. Start whmcast with `--media-dir
       ~/Downloads`, begin a download (sequential, if it is a torrent),
       and pick the film under the source buttons while it is marked
       `downloading`: PASS: it starts, the time reads `downloaded to
       about ...`, a seek stays inside that, and it plays on past what
       was there when it began. An MP4 that does not start: the note says
       why (its index is at its end). Record the film's container and
       how the download wrote it (in order, or pieces).
22. (0.76.0-rc15) The music's two channels. Three panels on rc15 in a
    row, their strips set, a left-right test track on every card (`ffmpeg
    -f lavfi -i sine=f=440 -f lavfi -i sine=f=880 -filter_complex
    join=inputs=2:channel_layout=stereo -t 60 -b:a 192k lr.mp3`, then
    `whmcast.py --upload lr.mp3`).
    a. Before flashing, on rc14 if a panel is still on it: `mp3 play` the
       track - record which tone is heard (the low one: the codec plays
       the left slot, as read from its driver; the high one: the right).
    b. Off (the default): `mp3 play` on each panel - both tones from each.
       A stereo track that sounded thin or one-sided before is whole.
    c. `mp3 fleet spread on`, then `mp3 fleet play <n>`: the low tone
       from the left panel alone, the high from the right alone, both
       from the middle; `mp3 spread` on each says its share (100/0,
       50/50, 0/100). The show stays in step (`mp3 fleet`: the
       followers' err under a millisecond, as before).
    d. `mp3 fleet spread off`: both tones from every panel again.
    PASS by ear on b-d; record a.
23. (0.76.0-rc16) One fleet, one access point. Three panels on rc16 on
    a network whose name two radios serve (the owner's: both on channel
    1), this computer on the same LAN.
    a. `bash whm_split_check.sh`: ONE KEY, ONE CLOCK, one anchor (One);
       each panel's `sync status` has `ap:` with the same two bytes.
    b. Power-cycle Two and Three (not One). Within a minute run the
       check again: ONE CLOCK. If either came back on the other radio,
       its console (or `ssh <panel> sync status`: `1 move`) says it
       moved; One's says `0 moves`. Record how long the fleet took to be
       whole and whether a cast running on One's side stuttered while a
       panel scanned.
    c. If a panel can be put where it hears only the far radio: it stays
       there, says `no move ... not heard from here`, and One's `sync
       status` names it `elsewhere:`. Skip if it cannot be arranged.
    d. A cast (`whmcast.py --file`) with the fleet whole: as before. If
       b caught a moment with two clocks, whmcast said THE PANELS ARE ON
       TWO CLOCKS and sent nothing.
    PASS: a, b. Record c, d, and each panel's reset reason (`status
    brief`: rst=) - Three said BROWNOUT on 2026-12-08.

Record: the whmcast exit codes, `media status` from both panels after
2 and 8, and the camera clips; (rc3) every panel's `media status` after
11, and the clip of the gradient; (rc4) every panel's `media status`
after 12b and 12c, the clapper clip, and the slider settings of 12e;
(rc5) the film's codec and what the page said in 12f; (rc6) the
txbench table, `fleet media sound` during 13b, the trims set, and 13c's
counts; (rc7) every panel's `/stream/peers`, whmcast's lines and every
panel's `media status` after each cast of 14c, and the relayed row;
(rc8) whmcast's figures and every panel's status after each cast of
15c, and One's `ssh` status at the end; (rc9) the probe's folder (the
table, every `watch-*` and `cast-*` file, `ssh-*.txt`) and the
watcher's summary from 16d; (rc10) the probe's folder with its `ping-*`
files, and One's `status brief` before and after the ssh step; (rc11) the
probe's folder from each run of 18 (as you are; on a cable), and whether
the panels went back to their pattern together.

## T16 – the walker to the pixel (0.74.2, two panels, ~20 min)
Both panels on 0.74.2; `fleet pattern walker`; `walk diag` on both (the
1 Hz `[W]` line, on by default).
1. Flip at the line. Watch `[W] ... draw<=X.Xms flip late=N/M.Mms
   lost=K` for 5 minutes on both, and the `[P]` line beside it (0.74.2-
   rc3: fps, the draw's p50/p90/worst, this second's late flips, and
   where the time went - in, sim, post, kf, tx, scene, diag, ovl; rc4:
   the waits' naps; see README). PASS: `draw` stays under 8 ms (the
   lead); `late` stays 0 or near it (a late flip is a draw that overran
   the 8 ms lead); `lost` stays 0 unless the link dropped; `[P]` holds
   ~60 fps with `naps` 120-180, `wake +` in the tens of us and `0 past`;
   no `task_wdt` lines on the console (core 1's idle task runs). Run
   `walk bench` once on the owner and once on a follower: the `[B]` line
   (rc4) is what the draw is made of; rc5 adds `direct` (a pixel written
   straight into the bit planes) - PASS (rc5): `fill` a few hundred us
   (rc4: 2,671), `wk_px` and `direct` under 1 us (rc4: 2.3 us), `sky`
   well under rc4's 7.3 ms. Film the
   bezel at 240 fps while he crosses it: his two halves change on the
   same camera frame (0.74.1: up to two frames apart).
2. Inputs. `walk jump`, `walk l`, `walk r` from either panel. PASS: the
   other panel joins within about 50 ms (unicast; 0.74.1 waited for the
   DTIM, up to ~0.3 s); `[W]` shows no `REPLAY` storm.
3. Delay and lead. After a few inputs, `walk lat` prints a `net:` line
   (one-way delay p50/p95 over the shared TSF). `sync` prints the fleet
   lead with its reason: `adaptive: worst peer p95 X ms` and a lead of
   at least 120 ms. `sync lead adapt off` puts it back on the set lead
   (`sync` says "adaptive off"); `sync lead adapt on` restores it.
4. Fleet lines with the fast path: `fleet screen clock`, then `fleet
   pattern walker` - `fleet: tx ... -> 1 of 1 peer by unicast +
   broadcast:7777 x3`, and both switch together.
5. `walk stats` on both: every state he has entered since boot, when
   last, and the walker time it covers.
6. A console that isn't reading: close the USB terminal on One for 2
   minutes (leave the cable in), reopen it. PASS: the walker never
   stutters meanwhile; on reopening, One may print `[console: N line(s)
   of the display task's output dropped - the console wasn't keeping
   up]` once.

Record: a `[W]` and a `[P]` line from each panel at the end of 1, as
owner and as follower, the `[B]` lines, `walk lat`, `sync`, `walk stats`
from both.

## T17 – the automated bench run (0.74.2-rc9, three panels, ~20 min)
All panels on 0.74.2-rc9, One the anchor and on USB (Three on USB too, if
you can: its log is kept). On the laptop, beside the flash files:

    python3 whm_bench.py --help                      # what it does
    python3 whm_bench.py --known-hosts ./whm-known_hosts
    python3 whm_bench.py --ask                       # y/n at each LOOK

It drives One's console (`fleet status brief` brings every panel's
one-line state back: version, uptime, why it last started, role, anchor,
fleet key, strict, pins, heap, the timeline, the link, what it shows),
sends from the laptop what a hostile LAN host could, and reads what the
panels say and count. Sections (`--only` / `--skip` take the letters):
- **A** One: `status`, `status brief` (it claims the anchor if it is not -
  from rc12, after a power-up One at prio 200, saved by `sync anchor`, is
  the anchor already),
  `keys` (every member approved, each exchange key signed), `secure`,
  the token, `sync status` (both members in the unicast table), stack
  headroom (`mem tasks`), and 32 read-only verbs answering as they should.
- **B** the fleet: every panel's brief (rc9, keyed, strict, following
  One, the TSF locked, no crash reset, pins = the rest of the fleet, heap
  at worst >= 40 KB - T2's floor - as a warning), the trust lines, the
  walker's speed alike everywhere, `fleet @Two http token` refused.
- **C** the door, from the laptop's address: unsigned lines (refused,
  counted - One drops the one in its own name as its own echo); a line
  signed by a key nobody approved; one in Two's name with a bad
  signature; a line One signed minutes ago, replayed (counted), and a
  copy of one just run (nothing runs twice); forged IDENTs (another
  exchange key unsigned: ignored, and Two's unchanged in `keys`; a bad
  signature; Two's name with another key: MISMATCH; a new name 'Bench':
  pending); 10 s of One's keywraps (to the approved panels, none to
  Bench); `keys forget Bench` (no new key: the token is the same); a
  claim to the anchor from 'Mallory' at prio 255 and announces in One's
  own name (nothing moves, the answers still come to One); unsealed NYE,
  DJ and walk input (each dropped and said); HTTP - the pages 200, the
  walker input and frame and upload 401 without the token, 200 with it,
  /fw 401 to the laptop and One says why, an image with the token; SSH
  (`status brief`, `keys`, `http token` over ssh). Needs UDP 7777 free on
  the laptop (to hear the IDENTs, lines and keywraps); without it the
  checks that need them are skipped.
- **D** display: 9 patterns and 13 screens, each confirmed on every panel
  by its brief, `screen auto`, a text, a spanning text, an overlay,
  `pattern cycle` and `wander`, a life palette on One (put back).
- **E** walker: `pattern walker`; right, left, jump, stop, to the strip's
  middle (from the camera in `status`), auto; `fleet walk speed 1.5` and
  back - (0.75.0, E13) each panel's answer names the speed asked for;
  `walk bench` ([B]), the references; then (0.75.0, E10) 60 more inputs
  typed at One, left and right in turn, and `walk lat` over the last 64:
  <= 33 ms median - one frame (25 until 0.75.0; over E's six alone a
  median missed 33 ms one run in four by chance).
- **F** media and music: `media list`, `mp3 list`; `--media` plays the
  first .whm on every panel, `--music` track 1 for 15 s. (rc10) The music
  screen's look: every panel's read (`fleet mp3 layout` - each answers
  with its look line), `fleet mp3 span on` and `fleet mp3 layout wall`
  (each says so); with `--music`, in a show on the music screen, every
  panel says it draws one display across the strip, each its own place in
  it - LOOK at the wall (the art once, the rest one screen) and at span's
  line under the art; then each panel's own look put back, and checked.
- **G** sound: a tone on One, a tone and the chime on every panel at once,
  `audio`. LISTEN.
- **H** `fleet ota @one.local` without force: One is the source, the
  members are "already at" the release they run - the version check, no
  download.
- **I** `fleet @Two reboot`: Two back within 150 s - `rst=sw`, its fleet
  key, strict and pins as before; One heard nothing wrong of it
  (`--no-reboot` skips).
- **K** always, even after a failure or Ctrl-C: text cleared, walker on
  auto at the speed found, `fleet pattern walker` on every panel, every
  panel's uptime (an unexpected reboot fails), the trust counts over the
  run, and no crash, panic or watchdog line on any watched console.

PASS: report.txt ends `FAIL 0` (exit 0). WARNs are worth a look; each LOOK
and LISTEN is listed with its time at the end, for the camera or your
eyes. The folder holds one.log (and each watched console's), udp.log
(what the laptop heard, by type and size) and report.txt; the write
token is kept out of the logs. The bench's own checks are tested without
hardware: `python3 tools/bench/test_bench.py` runs it against a model of
the fleet and 12 planted faults (rc10: 15, and a `--music` run; a release
gate). The screens themselves - what the music screen and the home row
draw, pixel for pixel - are the screen simulator's (tools/screens, a
release gate); the bench is where a camera sees them. (rc11) The whole
firmware on a virtual panel - main/*.c as released, its console, screens
and settings, no hardware - is tools/vfleet's smoke run (a release gate);
this bench run's sections A-D against three virtual panels on this
computer: `sudo python3 tools/vfleet/vfleet.py bench` (106 PASS at rc11,
and at rc12 in four runs of four - One the anchor from each power-up;
A15's stack figures there are the host's, not the board's - see
tools/vfleet/README.md). (rc13) An anchor that reboots alone, there:
`sudo python3 tools/vfleet/vfleet.py reboot` (its link held down 0-12 s
after the restart; the fleet WHOLE or SPLIT after each).

Verdict sheet: T0..T6 PASS/FAIL + the three min-ever numbers +
photos. FAILs route straight into the next working round.

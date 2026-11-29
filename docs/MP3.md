# MP3 playback and the fleet SHOW (Mode A v4) – spec of record

fleet 0.74.0 · 2026-11-27 · owner: John Stockdale

## 1. The model (one sentence each)

- **Solo verbs** (`mp3 play|next|prev|pause|stop`) act on *this unit*.
- **Fleet verbs** (`mp3 fleet play|next|prev|pause|resume|stop`) act on
  *every unit* as one sample-synced **show**, conducted by whoever issued
  the verb. `mp3 fleet stop` stops **every** unit – solo and walked-out
  units too.
- `fleet mp3 <verb>` (the generic fleet executor) runs on every unit at
  one deadline. `play|next|prev` become the show (the sender conducts,
  everyone else follows); `stop` stops every unit; `pause|resume|toggle`
  act on the show when there is one, and solo otherwise; `fleet mp3 fleet
  status` prints status on every unit.
- A solo verb on a unit that is in a show takes that unit **out of the
  show** – across the conductor's auto-advance, until that conductor
  starts a new show with an explicit fleet verb (or another unit does).
  On the **conductor**, a solo verb (including `mp3 dj`) ends the show
  for everyone.
- Panel gestures on the music screen (tap-2 = pause/resume, hold = next)
  act on the show when the unit is in one, solo otherwise.
- **Fleet volume** (0.74.0): `mp3 fleet vol <0-100>` sets every unit's
  volume at one deadline – the signed fleet line `mp3 vol <n>`, the
  sender included; each unit saves it. Volume is per unit and not part
  of the show, so any unit may issue it, as any unit may conduct. A copy
  that arrives as a broadcast (`fleet mp3 fleet vol <n>`) sets that unit
  only and never re-broadcasts. With sync off it sets this unit and says
  so. `fleet mp3 vol <n>` (the generic executor) still works the same way.

`mp3 help` prints the full grammar. `mp3 fleet 3` (the pre-0.73 numeric
form) still works.

The sender of a broadcast fleet line is its conductor. If the sender is
not a panel (for example, a hand-built unsigned type-3), there is no
conductor: every panel prints "… conducts this one" and nothing plays.
Start shows from a panel's console: serial, SSH, or the watch's console
tunnel, which runs the line on the bridged panel.

## 2. Roles

**Conductor.** Plays the track pristine (no resampling) on its own DAC
crystal. That crystal *is* the show's clock. It publishes its **phase**
(below) at 2 Hz on type-8, and re-announces the session on type-4 every
5 s so units that boot or join late catch up on their own. At end of
track it starts the next track for everyone (new session, 750 ms lead,
flagged as the same show's next track).

**Follower.** Resamples continuously (`step = 1 + ppm`, linear
interpolation, no discontinuities) to hold the conductor's phase. At end
of track it waits up to 5 s for the conductor's next session; it never
auto-advances on its own clock.

## 3. The laws (each cures a field failure)

| law | statement | failure it cures |
|---|---|---|
| 1 | `content` counts **source** samples consumed (played or dropped) – including a real frame that decodes to **nothing** (0.73.3: it counts as a frame of silence). | v3 counted **output** samples. Output is clocked by the DAC (writes block on DMA space), so the counter could not see the resampler the servo was steering: an open loop. The servo railed and *drove* the drift its own readout called small – the owner's "in sync on screen, drifting apart audibly". **And** (found by the adversarial review): after a header-only skip, the first frames decoded normally can yield 0 samples (their bit reservoir was skipped); v4 consumed them uncounted, so a late joiner played **26–78 ms ahead** of its own counter and screen. |
| 2 | Every correction is **physical**: drop source samples, or insert silence. No counter is ever rebased to hide an offset. | v3's 400 ms "prime + rebase" and its 120 ms "hard resync" moved the *number*, never the audio. Every offset they "fixed" became permanent and invisible – including late starts (below). |
| 3 | Phase is measured at **write-return** on both ends (the DAC-paced instant), EMA-smoothed (τ = 1 s), in µs against the session epoch: `phase = (content − base)/hz − (t − epoch)`. | Pipeline depth is identical on both ends and cancels. The random 0–5 ms DMA start phase between boards does **not** cancel – so it is now seen and corrected; v3's rebase baked it in. |
| 3a | Audio reaches the DAC only in **whole DMA descriptors** (240 frames, read from the I2S channel config); the remainder is staged, and position = `content − staged`. Silence (holds, Mode B underruns) goes through the same stager. | IDF's `i2s_channel_write` acquires buffers lazily and returns when its last byte is copied. 1152-frame MP3 writes left the last buffer part-filled, so the ring held 1200+(1..240) frames at return: ±2.7 ms of measurement jitter, and a *different average* on the conductor (fixed 1152s) than on a follower (resampled ~1151s) – a 0.5–1 ms bias. Whole-descriptor writes leave the ring exactly full at every return, on every unit. (Found by the host harness, §7.) |
| 3b | The resampler position is **Q32.32 fixed point**, floored with an arithmetic shift. | v3 kept it in a float that reaches ~1152 per frame, where float spacing is 122 ppm of a sample: the commanded ratio was partly rounded away (the servo's ppm readout was wrong by up to ~15 ppm). And `(int)p` truncated toward zero, so the carried-sample path was dead and the first output of every call *extrapolated* across the frame seam (~38×/s). |
| 4 | The session is owned by the **player task**. Other tasks hand it a pending session under a lock and post `OP_SESSION`; beacons land in a locked slot. The **speaker and the engine have one owner at a time**: a DJ stream (Mode B) tunes in only while the player is idle, and the player takes both back before it opens anything. | v3 wrote engine state from the rx task while the player read them; and until 0.73.3 a DJ stream and the player could both drive the engine – two writers racing the stager's `memmove`. |

## 4. Servo, and when a show ends

PI at 10 Hz on the smoothed error `e` (µs, follower ahead > 0):
`u = −Kp·e + I`, `I −= Ki·e·0.1`, with **Kp = 0.10 ppm/µs**,
**Ki = 0.004 ppm/µs/s**, conditional-integration anti-windup (no
integration while the output is pinned), clamp **±400 ppm** (0.7 cent –
inaudible). If `|e| > 8 ms` for 5 consecutive ticks → **physical step**
(hold `e` of silence if ahead, drop `e` of source if behind), EMA
re-initialised.

**Safety rails (0.73.3, from the adversarial review):**
- **Beacon lost.** No beacon for 2 s → the follower is *not locked*: it
  holds its last ppm (the crystal estimate), integrates and steps
  nothing, and says so (`S lost` on screen, `BEACON LOST` in `mp3`). v4
  kept steering to – and showing – the last beacon forever.
- **Clock jump.** Measuring instants are 5–26 ms apart, so TSF running
  backwards by > 1 s or forwards by > 10 s between them is a jump (an AP
  reboot restarts TSF near 0; a roam swaps clocks). So is a conductor
  phase or a follower error beyond **2 s**. The show **ends**, saying
  why; a conductor sends STOP in the new clock. v4 froze its timers, held
  up to 267 s of silence, or "stepped" by seconds. Re-anchoring a show
  across a jump is future work.
- **Downbeat too far ahead.** A session whose downbeat is more than 2 s
  in the future is refused at receipt, and the downbeat wait itself is
  bounded – a bad epoch parked the player task, deaf to its queue.

**Host harness on the real C engine** (§7) – ground truth is the source
sample each simulated DAC is emitting, never the engine's own counters:

| scenario (3 seeds each) | truth RMS | truth max | readout vs truth | integrator |
|---|---|---|---|---|
| follower ±50 ppm, 20 min | 5–29 µs | ≤ 340 µs | ≤ 37 µs | lands on ∓50.00 |
| both off (+30/−30), 20 min | 40–47 µs | ≤ 277 µs | ≤ 55 µs | −60.00 |
| late join 3 s / 45 s (reboot) | 4–42 µs | ≤ 340 µs | ≤ 32 µs | ∓40.00 / +20.00 |
| resume at 1:30 | 8–34 µs | ≤ 272 µs | ≤ 28 µs | −25.00 |

The adversarial review's fault-injection harness (two real engines,
PCM-decoded truth), run on 0.73.3: 120 s of beacon loss with the
conductor at +50 ppm stays within **0.76 ms** with the readout within
0.42 ms of truth (v4: 6.1 ms off behind a green ~0); TSF jumps of ±5 s
and an AP reboot end the show **7–18 ms** after the jump (v4: a 4.3 s
excursion, or a 267 s hold); beacon jitter/duplication/reordering, track
changes, late conductors, resumes and 45 s late joins all pass as
before.

Earlier plant-level simulation (§7), `de/dt = crystal + u`, ±50 ppm,
±2.5 ms uniform measurement noise on both ends:

| law | 20-min offset @ +50 ppm | 20-min offset @ +5 ppm | steady RMS | servo jitter | worst settle |
|---|---|---|---|---|---|
| v3 (shipped) | **−86 ms** and growing | **−64 ms** and growing | – | rails ±150 | never |
| v4 | ±0.7 ms max | ±0.7 ms max | 78 µs | 23 ppm | 18 s |

(Real measurement noise is far below ±2.5 ms because write-return is
phase-locked to descriptor completion; the numbers are conservative.)

## 5. Starts, late joins, resume

- **Downbeat:** every unit waits for `epoch` (TSF) before its first write:
  sleeps the bulk in ticks, spins the last ≤25 ms (v3's `pdMS_TO_TICKS(1)`
  was 0 ticks at 100 Hz – a 750 ms busy-yield that starved core 0).
- **Late** (missed the downbeat by > 20 ms – slow SD, a dropped first
  packet, a reboot): drop `(now − epoch)·hz` source samples, then
  re-check and repeat until within 8 ms; the servo does the rest. Large
  drops use minimp3's header-only frame skip (`pcm = NULL`). The frames
  that follow decode normally; any that come out empty (their bit
  reservoir was skipped) are counted as silence – law 1.
- **Resume** (`mp3 fleet resume`): the session carries `start_us`; every
  unit pre-rolls to it during the 750 ms lead and starts on the downbeat
  when the skip is fast enough, else chases (a slow SD card at
  ~250 µs/skipped frame misses a 1:30 downbeat by ~130 ms and catches
  up).
- **Verification** of the track uses only the cached hash sidecar
  (`whm_http_media_sha_cached`) – never a SHA-256, on any unit. The
  conductor sends the sha when its cache has it (`sync media` from the
  conductor fills it); otherwise followers play by name. (v3 rebuilt the
  media manifest inside the sync rx task on the first show after boot;
  until 0.73.3 the conductor hashed on the console's 4 KB stack – a
  5–10 s stall and a stack overflow risk, §7.)

## 6. Wire (UDP :7777, both SEALed – see SEAL.md)

The header `ver` byte is the packet **family** version, and the receive
door admits only 1–2. Layouts are told apart by **size**. (0.73.0 and
0.73.1 wrote `ver=3` in the beacon, so every follower dropped every
beacon at the door, never locked, and free-ran. Fixed in 0.73.2; a gate
now checks every sender's `ver` against the door.)

**type-4 SESSION**, layout v2, 172 B (+16 SEAL):
`magic[4] ver=2 type=4 flags rsv | seq u32 | from[16] | start_tsf i64 |
start_us i64 | name[64] | sha[64]`.
flags: `0x01` STOP, `0x02` PAUSE (with STOP; `start_us` = the spot),
`0x04` NEXT (0.73.3: the conductor's auto-advance – the same show's next
track; its re-announces carry it too). For STOP/PAUSE, `start_tsf` is the
**issue time**, and receivers honour it only within ±10 s (a captured,
sealed STOP replayed later used to end whatever show was on).
Opening send ×3 (60 ms apart); re-announce ×1 every 5 s from the
conductor's player task. Receivers: SEAL check, own-echo skip,
`(from, seq)` dedupe (one atomic sequence for every sending task since
0.73.3). **Newest show wins**: an older epoch is ignored; equal epochs
settle by name, so exactly one of two same-instant conductors yields. A
unit that walked out of a show ignores that conductor's re-announces and
NEXT sessions until it starts a new show.

**type-8 BEACON**, layout v3, 52 B (+16 SEAL):
`magic[4] ver=2 type=8 rsv | seq u32 | from[16] | epoch i64 | tsf i64 |
phase_us i32 | rsv i32`. Followers accept only the current show's
conductor and epoch. (The 0.72 beacon was 44 B, so the size gates keep
the two apart.)

Neither type is consumed by the monitors or the viewer. v1/v2 packets
fail the size gates on 0.73 units (and vice versa) – **co-flash the
panels**; a mixed fleet simply doesn't form a show.

## 7. Tools and release gates

`tools/gates/release_gates.sh` runs everything below (plus the standing
laws). Each gate probes a cure, and each new one was run against the code
it cures and failed there.

`tools/modea/`:
- `run_engine_harness.sh` – extracts the engine verbatim from
  `main/mp3_player.c` and runs it on the host against an I2S model with
  the shipped DMA geometry (6 × 240, lazy buffer acquisition,
  write-after-underrun lands in the next descriptor), a simulated
  conductor using the same writer and phase EMA, 2 ms beacon latency, and
  random DMA start phases. Six scenarios × 3 seeds; fails unless truth
  < 1 ms AND the on-screen error agrees with truth within 1 ms. It found
  laws 3a and 3b. (It feeds beacons below `sync.c`, so the wire has its
  own gate.)
- `run_law1_harness.sh` (0.73.3) – the shipped playback path
  (`track_open/refill/pump`) plus the engine, extracted verbatim, decoding
  **real MP3s** made on the spot with ffmpeg (LAME CBR/VBR, Info tag or
  not, MPEG-1 and MPEG-2; shine as a control); after every `pump()`
  `content` must equal the frames actually consumed. 48 runs. Adapted
  from the adversarial review's h3; v4 failed it 27–33 times.
- `modea_old_vs_new.py` – the open-loop proof (plant level): v3's counter
  integrates the crystal but never the servo.
- `modea_gains.py` – the sweep that chose Kp/Ki, the anti-windup and the
  8 ms step threshold.

`tools/gates/stackcheck.py` (0.73.3) – worst-case stack of every mp3/DJ
task, and of every console task through the mp3 verbs, **measured from
the compiled objects** (Xtensa `entry` frames plus the call graph), with
1 KB to spare. It found the DJ crash (§8) and the console hashing risk.

## 8. Mode B (DJ stream)

`mp3 dj [n]` on one unit plays track n locally and serves its decoded PCM
on TCP :7778 in 100 ms blocks (a `WHMT` header: TSF + absolute sample
index + **the stream's sample rate**), announcing itself on type-6 every
2 s once the track is open. Idle units tune in on the announce, buffer
150 ms, and feed the same engine as Mode A, closed loop: a stream has no
absolute origin, so Mode B keeps exactly one sanctioned rebase, at
engage. `mp3 dj stop` releases everyone.

0.73.3 fixed the follower crash and what surrounded it:
- **The crash** – a stack overflow. The pump task ran a 4 KB PSRAM stack
  with a 2,304 B sample buffer on it; any `printf` the engine reached (a
  servo step, the `[A]` ledger) overran it (5,024 B worst, measured). The
  buffer lives with the ring now; stacks are 8 KB (pump) and 6 KB
  (client, server).
- **The rate** – the console announced before the track had opened,
  rate hard-coded 48000, and a follower tunes on the first announce: a
  44.1 kHz track played 8.8% fast, starved, and stepped the servo
  (which then hit the overflow). The rate now rides in every block; a
  follower re-locks if it changes.
- **One owner** (law 4) – a follower tunes in only while its player is
  idle (no track, no show); otherwise it prints, at most every 30 s,
  that the DJ is on air and `mp3 stop` to listen. Any local verb takes
  the speaker back first; a unit taken off a DJ's set this way stays off
  it until that DJ stops. The pump never writes to – or closes – a
  speaker it didn't open, and never spins on failed writes.
- **Lifetime** – a silent DJ ends the set after 2 s (receive timeout);
  a new tune-in waits until the previous set's tasks have exited; the
  64-bit stream indices are read under a lock.
- Underrun silence goes through the stager (law 3a) and never counts as
  stream content.

## 9. Observability

- `mp3` / `mp3 fleet status` – role, conductor, smoothed error, servo,
  steps, beacon age; `BEACON LOST … holding N ppm` when lost; `dj: ON
  AIR` or `dj: listening to <dj> at <rate> Hz`.
- `status` – one `audio:` line.
- Music screen, bottom line: `M conduct` · `S lock..` (no beacon yet) ·
  `S lost` (beacons stopped) · `S next..` · `S+0.3 +12p` (green within
  ±1 ms).
- `mp3 diag on|off` – 1 Hz `[A]` ledger (conductor phase; follower err,
  ppm, integrator, steps, beacon count/age).

## 9a. The music screen across the strip (0.74.2-rc10)

The owner: "we should allow the user to choose ... whether the music
display text area is used as one big display or not", and a music mode
"that uses the display as one big screen instead of many small ones".
Two settings, each panel's own and saved (`fleet mp3 ...` sets every
panel):

- `mp3 span on|off` (default off) – the text of the full, art and info
  layouts is **one display across the strip**. Full and art: under (or
  over) each panel's art, one line – `title - artist` together, the
  strip is wide enough – centred when it fits, else scrolling across all
  the panels at the music screen's reading pace (1.2 s at the start, 45
  ms a pixel, 1.2 s at the end, again); one progress bar. Info: the
  title, the artist, the bar and the time across the strip.
- `mp3 layout wall` – **one screen across the strip**: the art once, on
  the strip's first panel; the title, the artist, the bar and the time
  across the others. Solo it is the full layout. Back to each panel's
  own picture: `mp3 layout full` (or `art`, `info`) – `fleet mp3 layout
  full` for every panel; span keeps its own setting (`mp3 span off`).
  `help mp3` lists every word (0.74.2-rc11).

When: while the panel plays a fleet show (conducting or following) or
holds its pause, on the fleet clock, in a strip of more than one panel
(`wander <idx> <n>`, as the walker's). Solo – or a strip of 1, or no
fleet clock – each panel is its own, exactly as with span off: the
setting can stay on. `mp3 status` (and `mp3 layout` or `mp3 span` with no
word) ends on a line saying the look and whether this panel draws the
one display now, or why not. Only a panel showing the music screen
draws it: `mp3 fleet play` switches the conductor to the music screen
(as before), the followers stay on what they show – `fleet screen music`.

How the panels agree without talking: every element is a pure function
of the frame's line time on the fleet clock (TSF) and of the show – its
downbeat and the track position at it, the same on every unit (rc10
adds them to `whm_mp3_show_t`). The scroll's phase is the time since the
downbeat; the bar and the time come from the show's clock, not the
unit's own player (its byte count, its play state); each panel draws its
own 64 px of the picture. A panel that joins late draws the slice it
would have drawn anyway. Before the downbeat, and while a unit has not
yet opened the show's track (a session is published before its track
opens), the line and the bar are not drawn – one unit with the new
title beside one still showing the last would be two titles in one
line. The art and the sync line (`M conduct`, `S+0.3 +12p`) stay each
panel's own.

Residual: the duration is each unit's own estimate (the track's bytes
over the mean bitrate of the frames it has decoded so far). On a CBR
file every unit has the same; on a VBR file two units can differ by a
second early in the track, until their means settle - and then the
readout's total, where it straddles a seam, and the bar's end, where it
crosses one, can differ between neighbours by a digit or a pixel.

Tested by the screen simulator (`tools/screens`, a release gate): the
real ui.c and gfx5x7.c on the host, one process per panel, against an
oracle - the same code drawing the whole strip on one glass - at the
lead-in, the downbeat, every phase of the scroll, the pause, past the
end; strips of 2, 3 and 5; a late joiner; a unit whose own player lags
the show; each panel its own when solo, in a strip of 1 and without the
fleet clock; console.c's own `mp3` verb (extracted at build time). Every
per-panel frame is the same as rc9's (9,504 cases). Found writing it,
and fixed in gfx5x7.c: a scale-2 block straddling the left edge of the
glass was dropped whole, so `text --span` (and the new one display)
lost the column at x = 0 right of a seam.

## 10. Known limits (reviewed, not yet changed)

From the 2026-11-27 adversarial review (docs/AUDIT-2026-11-27.md §C):
- **Track starts** – each track reopens the DAC with a new random DMA
  phase and resets the integrator, so the first ~3 s (worst 12 s) of a
  track can carry up to 4.4 ms of offset while the servo slews it out.
- **±400 ppm rail** – relative crystal error at the clamp (two boards
  200 ppm apart in opposite directions) leaves ~3 ms of offset; real
  crystals are ±10–50 ppm.
- **Slow decode** – a unit decoding at 23–25 ms per 26 ms frame reads up
  to +0.8 ms early (its flushes stop blocking).
- **Small biases** – about −22 µs (resampler carry plus a truncating
  multiply) and −1.3 µs per ppm of the conductor's crystal (the phase is
  held between beacons).
- **Stalls** – a 300 ms stall is corrected in two steps (~1.2 s): the
  step size reads the lagging EMA.
- Newest-show-wins is judged against the published show, not a pending
  one (a unit can follow the yielding show for up to 5 s).

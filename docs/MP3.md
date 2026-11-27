# MP3 playback and the fleet SHOW (Mode A v4) – spec of record

fleet 0.73.2 · 2026-11-27 · owner: John Stockdale

## 1. The model (one sentence each)

- **Solo verbs** (`mp3 play|next|prev|pause|stop`) act on *this unit*.
- **Fleet verbs** (`mp3 fleet play|next|prev|pause|resume|stop`) act on
  *every unit* as one sample-synced **show**, conducted by whoever issued
  the verb.
- `fleet mp3 <transport verb>` (the generic fleet executor) is the same
  thing as `mp3 fleet <verb>`: the sender conducts, everyone else follows.
- A solo verb on a unit that is in a show takes that unit out of the
  show; on the **conductor** it ends the show for everyone.
- Panel gestures on the music screen (tap-2 = pause/resume, hold = next)
  act on the show when the unit is in one, solo otherwise.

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
track it starts the next track for everyone (new session, 750 ms lead).

**Follower.** Resamples continuously (`step = 1 + ppm`, linear
interpolation, no discontinuities) to hold the conductor's phase. At end
of track it waits up to 5 s for the conductor's next session; it never
auto-advances on its own clock.

## 3. The four laws (each cures a field failure in v3)

| law | statement | v3 failure it cures |
|---|---|---|
| 1 | `content` counts **source** samples consumed (played or dropped). | v3 counted **output** samples. Output is clocked by the DAC (writes block on DMA space), so the counter could not see the resampler the servo was steering: an open loop. The servo railed and *drove* the drift its own readout called small – the owner's "in sync on screen, drifting apart audibly". |
| 2 | Every correction is **physical**: drop source samples, or insert silence. No counter is ever rebased to hide an offset. | v3's 400 ms "prime + rebase" and its 120 ms "hard resync" moved the *number*, never the audio. Every offset they "fixed" became permanent and invisible – including late starts (below). |
| 3 | Phase is measured at **write-return** on both ends (the DAC-paced instant), EMA-smoothed (τ = 1 s), in µs against the session epoch: `phase = (content − base)/hz − (t − epoch)`. | Pipeline depth is identical on both ends and cancels. The random 0–5 ms DMA start phase between boards does **not** cancel – so it is now seen and corrected; v3's rebase baked it in. |
| 3a | Audio reaches the DAC only in **whole DMA descriptors** (240 frames, read from the I2S channel config); the remainder is staged, and position = `content − staged`. | IDF's `i2s_channel_write` acquires buffers lazily and returns when its last byte is copied. 1152-frame MP3 writes left the last buffer part-filled, so the ring held 1200+(1..240) frames at return: ±2.7 ms of measurement jitter, and a *different average* on the conductor (fixed 1152s) than on a follower (resampled ~1151s) – a 0.5–1 ms bias. Whole-descriptor writes leave the ring exactly full at every return, on every unit. (Found by the host harness, §7.) |
| 3b | The resampler position is **Q32.32 fixed point**, floored with an arithmetic shift. | v3 kept it in a float that reaches ~1152 per frame, where float spacing is 122 ppm of a sample: the commanded ratio was partly rounded away (the servo's ppm readout was wrong by up to ~15 ppm). And `(int)p` truncated toward zero, so the carried-sample path was dead and the first output of every call *extrapolated* across the frame seam (~38×/s). |
| 4 | The session is owned by the **player task**. Other tasks hand it a pending session under a lock and post `OP_SESSION`; beacons land in a locked slot. | v3 wrote engine state (`s_fs_start`, `s_due_fn`, 64-bit refs) from the rx task while the player read them. |

## 4. Servo

PI at 10 Hz on the smoothed error `e` (µs, follower ahead > 0):
`u = −Kp·e + I`, `I −= Ki·e·0.1`, with **Kp = 0.10 ppm/µs**,
**Ki = 0.004 ppm/µs/s**, conditional-integration anti-windup (no
integration while the output is pinned), clamp **±400 ppm** (0.7 cent –
inaudible). If `|e| > 8 ms` for 5 consecutive ticks → **physical step**
(hold `e` of silence if ahead, drop `e` of source if behind), EMA
re-initialised.

**Host harness on the real C engine** (§7) – ground truth is the source
sample each simulated DAC is emitting, never the engine's own counters:

| scenario (3 seeds each) | truth RMS | truth max | readout vs truth | integrator |
|---|---|---|---|---|
| follower ±50 ppm, 20 min | 5–29 µs | ≤ 340 µs | ≤ 37 µs | lands on ∓50.00 |
| both off (+30/−30), 20 min | 40–47 µs | ≤ 277 µs | ≤ 55 µs | −60.00 |
| late join 3 s / 45 s (reboot) | 4–42 µs | ≤ 340 µs | ≤ 32 µs | ∓40.00 / +20.00 |
| resume at 1:30 | 8–34 µs | ≤ 272 µs | ≤ 28 µs | −25.00 |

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
  drops use minimp3's header-only frame skip (`pcm = NULL`); the last ~3
  frames decode normally so the bit reservoir is warm.
- **Resume** (`mp3 fleet resume`): the session carries `start_us`; every
  unit pre-rolls to it during the 750 ms lead, then starts on the
  downbeat.
- **Verification** of the track on followers uses only the cached hash
  sidecar (`whm_http_media_sha_cached`) in the player task – never a
  SHA-256, never in the rx task. (v3 rebuilt the media manifest inside
  the sync rx task on the first show after boot – long enough to miss
  the downbeat, which the rebase then hid.)

## 6. Wire (UDP :7777, both SEALed – see SEAL.md)

The header `ver` byte is the packet **family** version, and the receive
door admits only 1–2. Layouts are told apart by **size**. (0.73.0 and
0.73.1 wrote `ver=3` in the beacon, so every follower dropped every
beacon at the door, never locked, and free-ran. Fixed in 0.73.2; a gate
now checks every sender's `ver` against the door.)

**type-4 SESSION**, layout v2, 172 B (+16 SEAL):
`magic[4] ver=2 type=4 flags rsv | seq u32 | from[16] | start_tsf i64 |
start_us i64 | name[64] | sha[64]`.
flags: `0x01` STOP, `0x02` PAUSE (with STOP; `start_us` = the spot).
Opening send ×3 (60 ms apart); re-announce ×1 every 5 s from the
conductor's player task. Receivers: SEAL check, own-echo skip,
`(from, seq)` dedupe. **Newest show wins**: an older epoch is ignored;
equal epochs settle by name, so exactly one of two same-instant
conductors yields. A unit that walked out of a show ignores that show's
re-announces.

**type-8 BEACON**, layout v3, 52 B (+16 SEAL):
`magic[4] ver=2 type=8 rsv | seq u32 | from[16] | epoch i64 | tsf i64 |
phase_us i32 | rsv i32`. Followers accept only the current show's
conductor and epoch. (The 0.72 beacon was 44 B, so the size gates keep
the two apart.)

Neither type is consumed by the monitors or the viewer. v1/v2 packets
fail the size gates on 0.73 units (and vice versa) – **co-flash the
panels**; a mixed fleet simply doesn't form a show.

## 7. Reproducing the simulation

`tools/modea/`:
- `run_engine_harness.sh` – **the release gate.** Extracts the engine
  verbatim from `main/mp3_player.c` and runs it on the host against an
  I2S model with the shipped DMA geometry (6 × 240, lazy buffer
  acquisition, write-after-underrun lands in the next descriptor), a
  simulated conductor using the same writer and phase EMA, 2 ms beacon
  latency, and random DMA start phases. Six scenarios × 3 seeds; fails
  unless truth < 1 ms AND the on-screen error agrees with truth within
  1 ms. It found laws 3a and 3b.
- `modea_old_vs_new.py` – the open-loop proof (plant level): v3's counter
  integrates the crystal but never the servo.
- `modea_gains.py` – the sweep that chose Kp/Ki, the anti-windup and the
  8 ms step threshold.

## 8. Mode B (DJ stream) – unchanged semantics, fixed engine

Mode B shares the engine. It inherits law 1 (it also counted output
samples) and laws 2–3; a stream has no absolute origin, so Mode B keeps
exactly one sanctioned rebase, at engage. Underrun silence no longer
counts as stream content.

## 9. Observability

- `mp3` / `mp3 fleet status` – role, conductor, smoothed error, servo,
  steps, beacon age.
- `status` – one `audio:` line.
- Music screen, bottom line: `M conduct` · `S lock..` · `S next..` ·
  `S+0.3 +12p` (green within ±1 ms).
- `mp3 diag on|off` – 1 Hz `[A]` ledger (conductor phase; follower err,
  ppm, integrator, steps, beacon count/age).

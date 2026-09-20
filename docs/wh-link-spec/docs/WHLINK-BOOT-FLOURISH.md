# wh-link fleet – the boot flourish (for the C5 node agent)

What the watch plays at power-on, and how to build the same thing on the C5 so the fleet boots with
one identity. Derived from the watch firmware (`main/splash.c` / `splash.h`, alpha snapshot
2026-08-23). Palette and type come from `WHLINK-UI-STYLE-GUIDE.md` – this reuses that language.

---

## 1. What it is

A **recon radar sweep**. On black: three concentric rings and a faint crosshair, a green sweep line
rotating with a fading trail wedge, **contact blips that light up as the sweep crosses their bearing
and then fade**, a bright hub dot at center, and the `WHITEHAT` wordmark + version beneath. Everything
is one "recon green" `(90,255,170)` scaled by intensity – pure green-on-black, no other hue. It reads
as a radar acquiring contacts, which is exactly what the device does.

---

## 2. The idea that matters: it overlaps init, so it costs no boot time

The flourish is **not a fixed splash delay**. It runs on its own transient task and animates *while*
the heavy subsystems come up (on the watch: SD, SQLite, GPS, WiFi, BLE, link). The frame-paced delay
yields the CPU to `app_main`'s init, so the animation fills the boot wait instead of adding to it. Its
**duration is boot-driven** – it spins for as long as init takes, with a small floor so it's always
seen, then plays a short outro and hands off. This is the part to copy faithfully; a dumb fixed-time
splash would just make the C5 slower to start.

Lifecycle (three calls, in this order):
1. bring up display + gfx;
2. `wh_splash_begin()` – panel goes dark, the splash task starts, brightness fades in;
3. do all your heavy init (for the C5: WiFi/BLE/link/timesync) – the sweep spins through it;
4. `wh_splash_finish_and_wait()` – signals boot-ready (triggers the outro), then **blocks** for the
   outro to finish and the panel to be handed over at full brightness;
5. start the UI/first face.

The handoff is bounded: `finish_and_wait` waits up to ~1.5 s for a clean outro, then force-stops the
task so a stalled animation can never wedge boot. It always leaves the panel at full brightness for
the UI.

---

## 3. The animation, element by element

Reference geometry is the watch's 410x502 panel with the radar centered at `(205,200)`, outer radius
`R=162`. **Re-center and re-scale to your panel** (see §6) – the *elements and their behavior* are the
spec, the pixel numbers are the watch's.

- **Rings** – three circles at `r = 54, 108, R`, drawn dim (intensity ~0.18), blooming brighter
  through the outro.
- **Crosshair** – full-width horizontal + vertical lines through the center, very dim (~0.10).
- **Sweep + trail** – a line from the hub to the rim at the current bearing, advancing `8°/frame`
  (~1.5 s per rotation at 33 ms/frame). Behind the leading edge, a wedge of ~26 short segments spaced
  `1.6°` apart, drawn **dim→bright toward the leading edge** so the front of the sweep is brightest –
  the classic radar afterglow. Draw the trail back-to-front so the leading edge wins the overlap.
- **Contact blips** – a handful of fixed contacts (the watch uses 6) at fixed bearing+radius scattered
  through the rings. When the sweep's bearing crosses a contact, it snaps to full illumination, then
  **decays ~0.90/frame** (fades after the sweep passes). Draw each as a small filled circle (r 3–4,
  bigger while bright), green scaled by its illumination. The wrap case (sweep crossing 360→0) has to
  count as a crossing.
- **Hub** – a small full-green filled circle at the center.
- **Wordmark** – `W H I T E H A T` (letter-spaced) centered in the body font at ~95% green, with
  `recon  v<version>` in the small font at ~50% beneath it. The letter-spacing is deliberate – it
  reads as a wordmark, not a word.

**Fade-in:** brightness ramps linearly 0 → max over the first ~12 frames (~0.4 s), so the sweep
emerges from black rather than snapping on.

**Outro (~16 frames, ~0.5 s):** a "ring bloom" – the rings and crosshair brighten (a 0→1 bloom factor
lifts their intensity) as a settle/finish beat, then the task ends and hands off.

---

## 4. Timing & tuning (watch reference values)

| Constant            | Value      | Meaning |
|---------------------|------------|---------|
| frame period        | 33 ms      | ~30 fps |
| sweep rate          | 8°/frame   | ~1.5 s per revolution |
| trail segments      | 26         | length of the fading wedge |
| trail spacing       | 1.6°       | gap between trail segments |
| blip decay          | 0.90/frame | how fast a lit contact fades |
| brightness fade-in  | 12 frames  | ~0.4 s, 0 → max |
| min frames          | 12         | floor so the sweep is always visible |
| outro frames        | 16         | ~0.5 s ring-bloom + settle |
| max brightness      | 200 (0–255)| handoff brightness |
| contacts            | 6          | fixed bearing/radius blips |

Keep the *feel* (a ~1.5 s sweep, a visible fade-in, a short bloom outro); nudge the numbers to your
frame rate and panel.

---

## 5. Structure – pure core + thin task wrapper (host-testable)

Same discipline as the rest of the UI: the animation is a **pure state machine with no RTOS/IDF
dependency**, and the task is a thin wrapper you can `#ifdef` out for host tests.

- Pure core over a `wh_splash_state` struct: `init(s)`, `step(s, boot_ready)` (advance one frame),
  `draw(s)` (render to the gfx framebuffer), `brightness(s, max)` (the fade-in curve). These are
  math + gfx only – host-testable, and portable to the C5 verbatim.
- Firmware wrapper (guarded, e.g. `#if !defined(WH_SPLASH_HOST)`): the FreeRTOS task that loops
  step → draw → flush → set-brightness → frame-delay, plus `begin()` / `finish_and_wait()` and the
  boot-ready flag + done-semaphore. This is the only part you re-implement for your RTOS setup.

Reuse `gfx.h`'s primitives (`wh_circle`, `wh_line`, `wh_hline`/`wh_vline`, `wh_fill_circle`) and the
font renderer – they're pure C over an RGB565 framebuffer with no IDF dependency.

---

## 6. Adapting to the C5

- **Keep:** the radar concept, green-on-black intensity-scaled drawing, sweep+trail, cross-to-light
  blips, hub, letter-spaced `WHITEHAT` wordmark, the fade-in and bloom-outro beats, and – above all –
  the **overlap-with-init, boot-driven duration** pattern and the `begin → init → finish_and_wait`
  handoff.
- **Re-scale geometry** to the C5's smaller rectangular panel: recenter on your `W/2, H/2`, set `R` to
  fit the shorter axis with margin, and drop the ring/crosshair counts if they crowd a small screen
  (two rings can be enough). On a narrow portrait panel, a smaller radar sitting above the wordmark
  reads fine; you don't need to fill the width.
- **Your init sequence differs** (WiFi/BLE/link/timesync, no SD/SQLite/GPS), but the shape is
  identical: `wh_splash_begin()` → your init → `wh_splash_finish_and_wait()` → first face. The sweep
  simply spins for however long the C5's bring-up takes.
- **Wordmark/version:** same `WHITEHAT` letter-spaced wordmark; put your own build string in the
  sub-line (e.g. `recon · wifi vX.Y`).
- **Port the pure core** (`init/step/draw/brightness`) as-is; only rewrite the task wrapper for your
  RTOS. Host-test the core the same way the watch does.

---

## 7. Short list

1. Recon radar sweep, green-on-black, intensity-scaled – same palette as every screen.
2. Runs on its own task **overlapped with init** – boot-driven duration, **zero added latency**.
3. `begin()` (dark → fade in) → do init → `finish_and_wait()` (outro + bounded handoff at full
   brightness) → UI.
4. Rings + crosshair (dim) · rotating sweep with a bright-edged fading trail · contacts that light on
   cross then fade · hub dot · letter-spaced `WHITEHAT` wordmark.
5. Fade-in ~0.4 s, sweep ~1.5 s/rev, bloom outro ~0.5 s, small min-frames floor so it's always seen.
6. Pure host-testable core + thin RTOS task wrapper; reuse the gfx primitives.
7. Re-scale the geometry to the C5 panel; keep the behavior and the timing feel.

73 🛰️

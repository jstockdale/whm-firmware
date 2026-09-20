# wh-link fleet – UI design principles & style guide (for node agents)

Purpose: give a node agent (initially the C5 Wi-Fi node) a design and interaction language to build a
user-facing screen that reads as part of the same fleet as the watch. It is **derived from the watch
firmware** - the reference implementation on the LilyGo T-Watch Ultra - so the whole fleet speaks one
visual and interaction dialect.

**Provenance / how to read this.** This is extracted from the watch alpha snapshot (`main/ui.c`,
`gfx.c`, `font.*`, `display.c`, `touch.c`, dated 2026-08-23). The live watch has evolved since
(status-bar icons, font coverage), so treat the **palette, state-color semantics, type hierarchy,
component patterns, and interaction grammar as the stable contract** - confirm exact pixel geometry
with the watch agent if you need it byte-for-byte. Your panel is not the watch's panel: **adapt the
system, do not copy coordinates.** The watch is a 410x502 round-cornered AMOLED; the C5 is a smaller
rectangular LCD, so re-scale geometry to your resolution and keep the language.

---

## 1. Ethos - what it should feel like

A **tactical field instrument**, not a consumer smartwatch. Dark, high-contrast, data-forward, calm.
The lineage is green-phosphor-on-black - a recon/radio terminal you read at a glance in the field.
Numbers are the hero; chrome is minimal; nothing decorative competes with the data. Personality lives
in the *copy*, not the styling (ham-radio voice - "pipe up (linked)", honest terse states, `73`). If a
screen looks like it belongs on a stock smartwatch, it's wrong.

---

## 2. The canvas - black by default (and why)

The watch is AMOLED, so **true black = pixels off**: maximum contrast and lower power. **There is no
light theme.** Everything is light-on-black. The C5's LCD isn't emissive in the same way, but hold the
convention anyway - a black background is the fleet's identity and keeps the palette below meaningful.
Background is `rgb(0,0,0)`.

---

## 3. Color system - the core convention

Seven colors, and - more important than the values - a **fixed mapping from state to color** that must
be identical fleet-wide, so a green icon means the same thing on every device.

| Token       | RGB              | Role |
|-------------|------------------|------|
| `COL_BG`    | `0,0,0`          | background (AMOLED black) |
| `COL_WHITE` | `242,247,244`    | primary values / readable data (a cool off-white, not pure `#FFF`) |
| `COL_GREEN` | `90,255,170`     | **primary accent**: active / connected / good / live |
| `COL_DIM`   | `46,82,68`       | inactive / absent / labels / secondary text (desaturated green) |
| `COL_BLUE`  | `77,166,255`     | **idle / seen-but-not-linked - calm, NOT a problem** |
| `COL_AMBER` | `250,190,40`     | attention / warning / timers |
| `COL_RED`   | `240,80,66`      | alert / error / destructive / "no" |
| selection   | `18,40,31`       | tinted row background for the selected list item |

**State → color (the rule to hold to):**
- **dim** = off / absent / not connected / a label. Never use pure grey; dim is a dark green.
- **green** = active / connected / healthy / a live rate.
- **blue** = idle or seen-but-not-linked. Blue is deliberate: an idle radio is *calm, not an error* -
  don't alarm the user with red or amber for a normal quiescent state.
- **amber** = needs attention, or a running timer.
- **red** = genuine alert, failure, or a destructive confirmation ("hold = no").
- **white** = the actual value the user reads (the number, the IP, the count).

Example from the watch, same rule everywhere: a subsystem tile is `GREEN` when linked, `BLUE` when it
has finds but isn't linked, `DIM` when absent - and its value text is `WHITE` when live, `DIM` when not.

---

## 4. Typography - monospace, always

**Monospace is non-negotiable.** Hex, MACs, channels, IPs, and counts must align in columns; a
proportional font breaks the wardriving screens. The watch bakes **Liberation Mono** (SIL OFL) into
anti-aliased 8-bit-alpha bitmap glyphs via `tools/genfont.py`, full Latin-1 (0x20-0xFF), and blends
them over the RGB565 framebuffer.

Type scale (reference metrics - re-scale to your DPI, keep the *hierarchy* of exactly two body sizes
plus one hero):
- **body** - 11x21 cell (Liberation Mono @ 18px), ascent 15. Labels, values, list rows.
- **small** - 8x15 cell (@13px). Substatus, hints, dense lists.
- **hero** - a large segmented/oversized style for the one number that owns a screen (the clock; a
  headline count). Big, white, centered.

Conventions: labels in `DIM`, values in `WHITE`, live/rate text in `GREEN`. Use the middot `·`
(UTF-8 `\xC2\xB7`) as the separator in hint lines and inline lists - it needs the UTF-8-aware renderer,
which the baked Latin-1 face supports. You can reuse `genfont.py` directly; if you render your own,
match these two metrics so text sizes read as the same family.

---

## 5. Layout & spacing

- **Chrome once, content per screen.** The watch draws common chrome - clear, status bar, page dots,
  flush - *around* each face; a face function only draws its own body. Mirror this: one place owns the
  frame, screens own their content. Adding a screen should be one table row.
- **Generous vertical rhythm.** Tiles/rows are widely pitched (watch list rows ~44px, menu rows ~74px,
  on a 502px-tall panel) with real breathing room - legibility at a glance beats density. Scale the
  pitch to your panel but keep it airy.
- **Safe-area / edge margins.** The watch's bezel clips a ~126px-radius rounded corner, so it insets
  every row by a `safe_left(y)` arc - critical content never rides the extreme edge (an early build
  lost a corner icon entirely). Your rectangular LCD won't clip corners, but **keep an edge margin** and
  never park a glyph one pixel from the border.
- Center hero numbers and single-value screens; left-align lists and label/value tiles on a consistent
  left gutter (icon at the gutter, text to its right).

---

## 6. Iconography

Icons are **hand-drawn line-art from the gfx primitives** (not a glyph font): thin (~1px) mint strokes,
small, geometric, and **colored by the state rule above** (a `DIM` icon = that subsystem is absent). The
watch vocabulary: satellite (GPS), signal-fan (WiFi), concentric-ring (BLE / the ring device),
sub-GHz, hosts, SD, timer, stopwatch, battery (outline + charging bolt). Reuse the same silhouettes for
the same concepts so an icon is recognizable across devices; draw them with `wh_circle` / `wh_line` /
`wh_fill_rect` etc. Keep them monochrome + state-colored, never multi-color or filled illustration.

---

## 7. Component patterns

- **Status bar** - a top row of state-colored icons (one per subsystem) plus battery. Single source of
  truth per state → color (the watch centralizes e.g. GPS color so bar, tile, and panel always agree).
- **Tile** - `[icon] LABEL` with up to two substatus lines beneath. Label white/dim by liveness,
  substatus dim or white. Tap selects (tinted bg); double-tap opens its detail. This is the workhorse.
- **Hero metric** - a dim label over a large white number, optionally a green rate line
  (`~12 / sec`) and a green status line (`scanning, online`). The Recon face is the model.
- **List** - monospace rows, N visible with scroll (watch shows 6), selected row gets the `18,40,31`
  tint; columns align because the font is monospace.
- **Page dots** - the face-carousel position indicator: one dot per screen, current = green, others
  dim. Derive the count from the screen table.
- **Detail panel** - a full-screen view for one subsystem; swipe left/right cycles panels, swipe down
  or tap closes. It runs its own gestures and never triggers face-level drags.
- **Modal / confirm** - `dbl-tap = yes` / `hold = no`, shown literally on screen in green/red. For
  destructive actions use **arm-then-confirm**: first double-tap arms, a second within a few seconds
  commits (the watch's Reboot).

---

## 8. Interaction grammar - keep this identical fleet-wide

The gesture vocabulary is a contract; a user moving between devices should not relearn it.
- **Swipe left / right** - page between top-level screens (faces).
- **Tap** - select (a tile, a row, an icon).
- **Double-tap** - open / run (open a detail, run a menu item, open the row picker).
- **Hold (long-press)** - back / cancel / "no". A hardware button (the watch's GPIO0/BOOT) shares this
  exact path - if the C5 has a button, wire it to the same back/home action.
- **Swipe down** - close a panel / dismiss.
- **Drag (continuous)** - live adjustment: brightness, or stepping a grid selection cell-by-cell as the
  finger moves. A drag re-issues its effect without a full redraw.
- **Redraw discipline** - redraw on *change* or on a 1 Hz tick, **never per input poll**; continuous
  drags must not force full-frame redraws. This keeps a battery device calm and flicker-free.

---

## 9. Copy & voice

Terse and honest. Labels are short and uppercase (`GPS`, `WIFI`, `RING`, `SUB-GHZ`); substatus is
lowercase and factual (`3D fix, 9 sats`, `192.168.1.64`, `100%, charging`). States are plain words the
field values: `LINKED` / `SEEN` / `ABSENT`, not euphemisms. Personality is dry and radio-flavored
(`pipe up (linked)`, `73`), never cute. Hints sit at the bottom in `DIM` with middots:
`dbl-tap run · hold back`.

---

## 10. Adapting to the C5 specifically

- **Keep:** the palette, the state → color rule, the two-body-sizes-plus-hero type hierarchy, the icon
  silhouettes, the component patterns, the gesture grammar, the copy voice.
- **Re-scale:** all geometry to the C5's rectangular resolution (fill in your own panel's W×H; the
  watch's pixel constants are watch-specific). Fewer, larger elements if the panel is small.
- **Drop:** the rounded-corner `safe_left()` arc (you're rectangular) - but keep a plain edge margin.
- **Scope:** the C5 is a focused Wi-Fi node, not a general watch. It likely needs far fewer screens - a
  **Recon-style hero face** (APs / STAs / total obs / rate / link state) plus a **detail or list**
  (recent APs/STAs, link + buffer status) is probably the whole surface. Map your live data
  (`wh_wifi_*` records, `buf_depth`, rekey/link state) onto the hero + tile + list patterns.
- **Reuse:** `tools/genfont.py` and the `gfx.h` primitive set port cleanly (pure C, RGB565, no IDF
  dependency); match the two font metrics if you bake your own.
- **Look at the reference:** rendered watch faces are in the watch repo under
  `firmware/watch/docs/` (`face-signals.png`, `face-recon.png`, `face-menu.png`, `font-preview.png`,
  `icons.png`) - build to that look, adapted to your panel.

---

## 11. The short list (what actually makes it "fleet")

1. Black background, light-on-dark, no light theme.
2. The seven-color palette and - above all - the **state → color rule** (dim/green/blue/amber/red/white).
3. Monospace everywhere; two body sizes + one hero; labels dim, values white, live green.
4. Icon + label + substatus tiles; hero numbers for headline metrics; tinted selection.
5. Gesture grammar: swipe pages · tap selects · dbl-tap opens · hold backs · swipe-down closes · drag
   adjusts; destructive = arm-then-confirm.
6. Redraw on change or 1 Hz, never per poll.
7. Terse, honest, radio-flavored copy with middot separators.
8. Keep critical content off the extreme edge.

73 🛰️

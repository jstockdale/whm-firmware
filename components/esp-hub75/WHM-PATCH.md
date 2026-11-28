# esp-hub75, vendored and patched (0.74.2-rc5)

This directory is **esp-hub75 0.3.6** by Stuart Parmenter (MIT, see
`LICENSE`), the HUB75 panel driver from
<https://github.com/esphome-libs/esp-hub75>, until 0.74.2-rc4 pulled from
the Espressif registry as `esphome/esp-hub75` (component hash
`202ba936d1b18780903b734ce9e40b9ec04114dba7420714743018b3047753a8`).
It lives here because the walker's frame needed two drawing paths the
published driver does not have, and a managed component cannot carry a
patch.

## Why

`walk bench` on the panel (0.74.2-rc4, One, 17:26): a full-screen `fill`
took 2,671 us and one `set_pixel` 2.1 us. The walker's frame drew in
~9.5 ms against its 8 ms budget, 7.3 ms of it the sky. In the published
code:

- `fill` works pixel by pixel: for each pixel, a read-modify-write of one
  16-bit word in each of the 7 bit planes, with the upper/lower-half
  branch inside the plane loop (~22 cycles a plane);
- `set_pixel` is four calls deep (`Hub75Driver::set_pixel`, a 1x1
  `draw_pixels`, the virtual call into the DMA layer, its general loop
  with rotation, layout and pixel-format handling) for one pixel.

## The patch (`whm-fastpath.diff`, 6 files)

For the configuration the panels run - no rotation, no layout or scan
remap, at most 8 bit planes - and only there:

1. **`GdmaDma::fill`, row by row.** A physical row's words hold the pixel
   at `y = row` (bits 0-2) and at `y = row + num_rows` (bits 3-5); a row
   the rect covers in both halves is one pass, and each plane's run of
   words is written 32 bits at a time (keep the driver's bits, set the
   colour's). The words come out as the per-pixel loop leaves them.
2. **`GdmaDma::set_pixel`** (a new virtual in `PlatformDma`, default: the
   old 1x1 `draw_pixels`): `spread_[v]` holds bit k of the
   gamma-corrected value of v at bit 4k (rebuilt when `init()` has made
   the LUT final), so the three channels' bits for plane k are one 3-bit
   field of `spread[r] | spread[g] << 1 | spread[b] << 2`; the plane loop
   is unrolled and branch-free. `Hub75Driver::set_pixel` calls it.
3. **`Hub75Driver::direct()` / `GdmaDma::direct()`** hand out the CPU's
   draw buffer (`Hub75Direct`, `hub75_types.h`) for callers that write
   pixels themselves - the walker (`main/display_hal.h`,
   `whm_direct_px`). Valid until the next `flip_buffer()`.

Anything else - another rotation, a remap, deeper colour - takes the
driver's own code, unchanged. Cost: 1 KB (`spread_`) in the driver
object, a few hundred bytes of IRAM.

## The proof

`tools/hub75/run.sh` rebuilds the published 0.3.6 by reversing this diff,
checks every file against the registry's checksums
(`tools/hub75/CHECKSUMS-esp-hub75-0.3.6.json`), then compiles both
drivers' drawing code on the host and runs them side by side on the same
buffers: random starting words (the driver's control bits included), the
panels' gamma table, the tables the BCM correction makes, random ones;
fills of every shape and alignment, pixels on and off the glass, both
halves, both buffers, the rotations. Every word of both DMA buffers is
compared after every call (gate: HUB75 FAST PATHS).

## Updating the driver

1. Put the new upstream release in a scratch directory.
2. Apply `whm-fastpath.diff` to it (`patch -p1`), resolve what does not
   apply, regenerate the diff against the new upstream (`a/` = upstream,
   `b/` = patched, no timestamps).
3. Replace this directory with the result (keep this file and the diff),
   replace `tools/hub75/CHECKSUMS-esp-hub75-0.3.6.json` with the new
   release's `CHECKSUMS.json` (renamed for its version) and update the
   version in `tools/hub75/run.sh`.
4. `sh tools/hub75/run.sh` must say THE SAME WORDS before the panels see
   it.

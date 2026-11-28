// One copy of esp-hub75's GDMA drawing code, for the host (tools/hub75/run.sh):
// PFX=up - the driver as published (0.3.6, rebuilt from the vendored copy by
// reversing whm-fastpath.diff), PFX=pt - components/esp-hub75 as the panels
// build it. Each copy's namespace is renamed (-Dhub75=hub75_<PFX>) so both
// link into one program; the test sees them only through these C calls.
#include <sdkconfig.h>   // first, as the IDF build has it: the bit depth
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <algorithm>
#include <array>
#include <variant>
#define private public
#define protected public
#include "src/platforms/gdma/gdma_dma.h"
#undef private
#undef protected
#include "util/drawing_profiler.h"
#include "color/color_convert.h"
#include "panels/scan_patterns.h"
#include "panels/panel_layout.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
static const char *const TAG = "GdmaDma";
#include EXTRACT
#if PATCHED
#include "display_hal.h"   // main/: the walker's whm_direct_px, as built
#endif
#define CAT2(a, b) a##_##b
#define CAT(a, b) CAT2(a, b)
#define F(n) CAT(PFX, n)
using hub75::GdmaDma;
extern "C" {
void *F(make)(void) {
  Hub75Config c{};
  c.panel_width = 64;
  c.panel_height = 64;
  c.scan_wiring = Hub75ScanWiring::STANDARD_TWO_SCAN;
  c.shift_driver = Hub75ShiftDriver::FM6126A;
  c.layout_rows = 1;
  c.layout_cols = 1;
  c.layout = Hub75PanelLayout::HORIZONTAL;
  c.rotation = Hub75Rotation::ROTATE_0;
  c.output_clock_speed = Hub75ClockSpeed::HZ_27M;
  c.min_refresh_rate = 95;
  c.latch_blanking = 1;
  c.double_buffer = true;
  c.brightness = 128;
  GdmaDma *d = new GdmaDma(c);
  if (!d->allocate_row_buffers()) return nullptr;
  return d;
}
uint8_t *F(buf)(void *p, int i, size_t *size) {
  GdmaDma *d = (GdmaDma *) p;
  *size = (size_t) d->num_rows_ * d->row_buffers_[i][0].buffer_size;
  return d->dma_buffers_[i];
}
int F(active)(void *p) { return ((GdmaDma *) p)->active_idx_; }
void F(set_active)(void *p, int i) { ((GdmaDma *) p)->active_idx_ = i; }
void F(set_lut)(void *p, const uint16_t *lut) {
  GdmaDma *d = (GdmaDma *) p;
  memcpy(d->lut_, lut, sizeof(d->lut_));
#if PATCHED
  d->build_spread();
#endif
}
const uint16_t *F(lut)(void *p) { return ((GdmaDma *) p)->lut_; }
void F(fill)(void *p, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
  ((GdmaDma *) p)->fill((uint16_t) x, (uint16_t) y, (uint16_t) w, (uint16_t) h, r, g, b);
}
/* one pixel the way Hub75Driver::set_pixel sends it */
void F(px)(void *p, int x, int y, uint8_t r, uint8_t g, uint8_t b) {
#if PATCHED
  ((GdmaDma *) p)->set_pixel((uint16_t) x, (uint16_t) y, r, g, b);
#else
  uint8_t rgb[3] = {r, g, b};
  ((GdmaDma *) p)->draw_pixels((uint16_t) x, (uint16_t) y, 1, 1, rgb, Hub75PixelFormat::RGB888,
                               Hub75ColorOrder::RGB, false);
#endif
}
void F(blit)(void *p, int x, int y, int w, int h, const uint8_t *rgb) {
  ((GdmaDma *) p)->draw_pixels((uint16_t) x, (uint16_t) y, (uint16_t) w, (uint16_t) h, rgb,
                               Hub75PixelFormat::RGB888, Hub75ColorOrder::RGB, false);
}
void F(clear)(void *p) { ((GdmaDma *) p)->clear(); }
void F(rotate)(void *p, int r) { ((GdmaDma *) p)->rotation_ = (Hub75Rotation) r; }
#if PATCHED
/* the walker's write: the driver's direct() mapped as whm_display_direct()
   maps it (main/display_hal.cpp), then whm_direct_px for (x, y) on the
   glass, as wk_px calls it */
int F(direct_px)(void *p, int x, int y, uint8_t r, uint8_t g, uint8_t b) {
  Hub75Direct hd{};
  if (WHM_DIRECT_PLANES == 0 || !((GdmaDma *) p)->direct(&hd) || hd.planes != WHM_DIRECT_PLANES) return 0;
  whm_direct_t d{};
  d.base = hd.base;
  d.row_words = hd.row_words;
  d.plane_words = hd.plane_words;
  d.rows = hd.num_rows;
  d.w = hd.width;
  d.h = hd.height;
  d.planes = hd.planes;
  d.spread = hd.spread;
  d.ok = 1;
  if (x < 0 || y < 0 || x >= d.w || y >= d.h) return 1;
  whm_direct_px(&d, x, y, r, g, b);
  return 1;
}
#endif
}

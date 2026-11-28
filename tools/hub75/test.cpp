// THE DRIVER'S WORDS, UNCHANGED: esp-hub75's GDMA drawing code as published
// (up) and with the whm fast paths (pt), on the same buffers, the same LUT
// and the same calls - every word of both DMA buffers compared after every
// call. Random starting words (the driver's control bits included), the
// panels' own LUT, the LUTs the BCM correction makes, random LUTs; fills of
// every shape and alignment, pixels on and off the glass, both halves, both
// buffers, the rotations (where the fast paths must stand aside).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#define DECL(p)                                                                      \
  void *p##_make(void);                                                              \
  uint8_t *p##_buf(void *, int, size_t *);                                           \
  int p##_active(void *);                                                            \
  void p##_set_active(void *, int);                                                  \
  void p##_set_lut(void *, const uint16_t *);                                        \
  const uint16_t *p##_lut(void *);                                                   \
  void p##_fill(void *, int, int, int, int, uint8_t, uint8_t, uint8_t);              \
  void p##_px(void *, int, int, uint8_t, uint8_t, uint8_t);                          \
  void p##_blit(void *, int, int, int, int, const uint8_t *);                        \
  void p##_clear(void *);                                                            \
  void p##_rotate(void *, int);
DECL(up)
DECL(pt)
int pt_direct_px(void *, int, int, uint8_t, uint8_t, uint8_t);
}

static uint64_t s_r = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) {
  s_r ^= s_r << 13;
  s_r ^= s_r >> 7;
  s_r ^= s_r << 17;
  return (uint32_t) (s_r >> 16);
}
static int rn(int n) { return (int) (rnd() % (uint32_t) n); }

static void *U, *P;
static size_t SZ;
static long s_cmp, s_ops[8];

static bool same(const char *what, long step) {
  s_cmp++;
  for (int i = 0; i < 2; i++) {
    size_t a, b;
    uint8_t *x = up_buf(U, i, &a), *y = pt_buf(P, i, &b);
    if (a != b || memcmp(x, y, a) != 0) {
      size_t k = 0;
      while (k < a && x[k] == y[k]) k++;
      size_t rs = a / 32;  // 32 rows; planes of 64 words
      printf("DIFFER after %s (call %ld): buffer %d, byte %zu (row %zu, plane %zu, x %zu): "
             "%02x%02x vs %02x%02x\n",
             what, step, i, k, k / rs, (k % rs) / 128, (k % 128) / 2, x[k | 1], x[k & ~(size_t) 1],
             y[k | 1], y[k & ~(size_t) 1]);
      return false;
    }
  }
  return true;
}

static void scramble(void) {  // the same random words in both copies
  for (int i = 0; i < 2; i++) {
    size_t a, b;
    uint8_t *x = up_buf(U, i, &a), *y = pt_buf(P, i, &b);
    for (size_t k = 0; k < a; k++) x[k] = (uint8_t) rnd();
    memcpy(y, x, a);
  }
}

// the BCM monotonicity correction, as color_lut.cpp makes it
static void bcm_adjust(uint16_t *lut, int bit_depth, int t) {
  const int max_val = (1 << bit_depth) - 1;
  int prev = 0;
  for (int i = 0; i < 256; i++) {
    int best = lut[i];
    while (best <= max_val) {
      int w = 0;
      for (int bit = 0; bit < bit_depth; bit++)
        if (best & (1 << bit)) w += (bit <= t) ? 1 : (1 << (bit - t - 1));
      if (w >= prev) {
        prev = w;
        break;
      }
      best++;
    }
    lut[i] = (uint16_t) (best > max_val ? max_val : best);
  }
}

static int one_lut(const char *name, const uint16_t *lut, long calls) {
  up_set_lut(U, lut);
  pt_set_lut(P, lut);
  long step = 0;
  for (long c = 0; c < calls; c++) {
    if (c % 2000 == 0) {
      scramble();
      int rot = rn(10) < 7 ? 0 : 90 * rn(4);  // mostly the panels' own
      up_rotate(U, rot);
      pt_rotate(P, rot);
    }
    if (rn(50) == 0) {
      int a = rn(2);
      up_set_active(U, a);
      pt_set_active(P, a);
    }
    int op = rn(100);
    uint8_t r = (uint8_t) rnd(), g = (uint8_t) rnd(), b = (uint8_t) rnd();
    if (rn(8) == 0) r = 0;
    if (rn(8) == 0) g = 255;
    const char *what;
    if (op < 35) {  // a rect: any shape, on, across and off the glass
      int x, y, w, h;
      switch (rn(8)) {
        case 0: x = 0; y = 0; w = 64; h = 64; break;          // the screen
        case 1: x = rn(64); y = rn(64); w = 1; h = 1; break;  // one pixel
        case 2: x = rn(70); y = rn(70); w = 1 + rn(70); h = 1; break;   // a row
        case 3: x = rn(70); y = rn(70); w = 1; h = 1 + rn(70); break;   // a column
        case 4: x = 0; y = rn(64); w = 64; h = 1 + rn(64); break;      // bands
        case 5: x = rn(3); y = rn(3); w = 61 + rn(6); h = 61 + rn(6); break;
        case 6: x = rn(2000); y = rn(2000); w = rn(2000); h = rn(2000); break;
        default: x = rn(66); y = rn(66); w = rn(66); h = rn(66); break;
      }
      up_fill(U, x, y, w, h, r, g, b);
      pt_fill(P, x, y, w, h, r, g, b);
      what = "fill";
      s_ops[0]++;
    } else if (op < 70) {  // a pixel through the driver
      int x = rn(10) ? rn(64) : rn(300), y = rn(10) ? rn(64) : rn(300);
      up_px(U, x, y, r, g, b);
      pt_px(P, x, y, r, g, b);
      what = "set_pixel";
      s_ops[1]++;
    } else if (op < 95) {  // the walker's direct write (the panels' own setup)
      int x = rn(64), y = rn(64);
      up_px(U, x, y, r, g, b);
      if (!pt_direct_px(P, x, y, r, g, b)) pt_px(P, x, y, r, g, b);  // stood aside
      what = "direct";
      s_ops[2]++;
    } else if (op < 99) {  // a blit (unchanged code: the copies agree)
      static uint8_t rgb[64 * 64 * 3];
      int w = 1 + rn(16), h = 1 + rn(16), x = rn(70), y = rn(70);
      for (int k = 0; k < w * h * 3; k++) rgb[k] = (uint8_t) rnd();
      up_blit(U, x, y, w, h, rgb);
      pt_blit(P, x, y, w, h, rgb);
      what = "draw_pixels";
      s_ops[3]++;
    } else {
      up_clear(U);
      pt_clear(P);
      what = "clear";
      s_ops[4]++;
    }
    step++;
    if (!same(what, step)) {
      printf("LUT %s: FAIL\n", name);
      return 0;
    }
  }
  // every value of every channel, both halves, both buffers
  for (int a = 0; a < 2; a++) {
    up_set_active(U, a);
    pt_set_active(P, a);
    up_rotate(U, 0);
    pt_rotate(P, 0);
    for (int ch = 0; ch < 3; ch++)
      for (int v = 0; v < 256; v++)
        for (int half = 0; half < 2; half++) {
          uint8_t c[3] = {(uint8_t) rnd(), (uint8_t) rnd(), (uint8_t) rnd()};
          c[ch] = (uint8_t) v;
          int x = rn(64), y = rn(32) + 32 * half;
          up_px(U, x, y, c[0], c[1], c[2]);
          pt_px(P, x, y, c[0], c[1], c[2]);
          int x2 = rn(64), y2 = rn(32) + 32 * half;
          up_px(U, x2, y2, c[0], c[1], c[2]);
          if (!pt_direct_px(P, x2, y2, c[0], c[1], c[2])) pt_px(P, x2, y2, c[0], c[1], c[2]);
          if (!same("every value", ++step)) {
            printf("LUT %s: FAIL\n", name);
            return 0;
          }
          s_ops[5] += 2;
        }
  }
  printf("LUT %-28s %8ld calls, identical\n", name, step);
  return 1;
}

int main(int argc, char **argv) {
  long calls = argc > 1 ? atol(argv[1]) : 40000;
  U = up_make();
  P = pt_make();
  if (!U || !P) {
    printf("no driver\n");
    return 2;
  }
  size_t a, b;
  up_buf(U, 0, &a);
  pt_buf(P, 0, &b);
  if (a != b) {
    printf("buffer sizes differ\n");
    return 1;
  }
  SZ = a;
  if (memcmp(up_lut(U), pt_lut(P), 512) != 0) {
    printf("the copies start with different LUTs\n");
    return 1;
  }
  uint16_t base[256], lut[256];
  memcpy(base, up_lut(U), sizeof(base));
  int ok = 1;
  ok &= one_lut("the panels' (CIE1931, 7 bits)", base, calls);
  for (int t = 1; t <= 3; t++) {
    memcpy(lut, base, sizeof(lut));
    bcm_adjust(lut, 7, t);
    char nm[48];
    snprintf(nm, sizeof(nm), "BCM-corrected, transition %d", t);
    ok &= one_lut(nm, lut, calls / 2);
  }
  for (int k = 0; k < 256; k++) lut[k] = (uint16_t) (k >> 1);
  ok &= one_lut("linear", lut, calls / 4);
  for (int k = 0; k < 256; k++) lut[k] = (uint16_t) rn(128);
  ok &= one_lut("random 7-bit values", lut, calls / 2);
  for (int k = 0; k < 256; k++) lut[k] = (uint16_t) (rn(2) ? 127 : 0);
  ok &= one_lut("all or nothing", lut, calls / 4);
  printf("calls: fill %ld, set_pixel %ld, direct %ld, draw_pixels %ld, clear %ld, every-value "
         "pixels %ld; %ld comparisons of both %zu-byte buffers\n",
         s_ops[0], s_ops[1], s_ops[2], s_ops[3], s_ops[4], s_ops[5], s_cmp, SZ);
  printf("HUB75 FAST PATHS: %s\n", ok ? "THE SAME WORDS" : "DIFFERENT WORDS");
  return ok ? 0 : 1;
}

/*
 * Host-side regression tests for the pure decoder/dirty-render helpers.
 * Build (from repository root):
 *   g++ -std=c++11 -Wall -Wextra -I src test/test_lcd_decode_render.cpp -o test_decode_render
 *   ./test_decode_render
 * If g++ is unavailable, a Zig toolchain works too:
 *   zig c++ -std=c++11 -Wall -Wextra -I src test/test_lcd_decode_render.cpp -o test_decode_render.exe
 */

#include <cstdio>
#include <cstring>

#include "lcd_decoder.h"
#include "lcd_render.h"

static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

static void testIndependentCsAndOneSideOnlyUpdate() {
  LcdHalfDecoder cs1(0, CS2_X_OFFSET);
  LcdHalfDecoder cs2(CS2_X_OFFSET, ORIGINAL_LCD_WIDTH - CS2_X_OFFSET);

  // Only CS1 receives commands/data so far.
  CHECK(!cs1.feed(false, 0xB0).has_pixel);
  LcdHalfDecoder::Result r = cs1.feed(true, 0xAA);
  CHECK(r.has_pixel);
  CHECK(r.x == 0);
  CHECK(r.page == 0);
  CHECK(r.value == 0xAA);

  // CS2 must be completely independent of CS1.
  CHECK(!cs2.feed(false, 0xB5).has_pixel);
  LcdHalfDecoder::Result r2 = cs2.feed(true, 0x55);
  CHECK(r2.has_pixel);
  CHECK(r2.x == CS2_X_OFFSET);
  CHECK(r2.page == 5);
  CHECK(r2.value == 0x55);

  // CS1's next write advances its own column only.
  r = cs1.feed(true, 0xBB);
  CHECK(r.has_pixel && r.x == 1 && r.page == 0 && r.value == 0xBB);
  // CS2's next write advances its own column only.
  r2 = cs2.feed(true, 0xCC);
  CHECK(r2.has_pixel && r2.x == CS2_X_OFFSET + 1 && r2.page == 5 && r2.value == 0xCC);

  // One side cannot spill into the other half, even with extra data words.
  LcdHalfDecoder left(0, CS2_X_OFFSET);
  CHECK(!left.feed(false, 0xB0).has_pixel);
  for (uint16_t i = 0; i < 130; ++i) {
    LcdHalfDecoder::Result p = left.feed(true, (uint8_t)i);
    if (i < CS2_X_OFFSET) {
      CHECK(p.has_pixel && p.x == i);
    } else {
      CHECK(!p.has_pixel);
    }
  }

  LcdHalfDecoder right(CS2_X_OFFSET, ORIGINAL_LCD_WIDTH - CS2_X_OFFSET);
  CHECK(!right.feed(false, 0xB0).has_pixel);
  for (uint16_t i = 0; i < 130; ++i) {
    LcdHalfDecoder::Result p = right.feed(true, (uint8_t)i);
    if (i < CS2_X_OFFSET) {
      CHECK(p.has_pixel && p.x == CS2_X_OFFSET + i);
    } else {
      CHECK(!p.has_pixel);
    }
  }
}

static void testDiscontinuityInvalidatesUntilResync() {
  LcdHalfDecoder d(0, CS2_X_OFFSET);
  CHECK(!d.feed(false, 0xB0).has_pixel);
  LcdHalfDecoder::Result r = d.feed(true, 0x01);
  CHECK(r.has_pixel && r.x == 0 && r.page == 0);

  // Mid-line discontinuity: subsequent data must not be placed with stale x.
  d.invalidate();
  CHECK(!d.synchronized());
  CHECK(!d.feed(true, 0x02).has_pixel);

  // A single column nibble is not enough to resync.
  CHECK(!d.feed(false, 0x11).has_pixel);
  CHECK(!d.feed(true, 0x03).has_pixel);
  CHECK(!d.synchronized());

  // Column nibbles alone are not enough either: the page (row) is unknown
  // after a discontinuity, so data must still be ignored.
  CHECK(!d.feed(false, 0x05).has_pixel);
  CHECK(!d.synchronized());
  CHECK(!d.feed(true, 0x04).has_pixel);

  // A page command re-establishes both row and column and resets column to 0.
  CHECK(!d.feed(false, 0xB2).has_pixel);
  CHECK(d.synchronized());
  r = d.feed(true, 0x05);
  CHECK(r.has_pixel && r.x == 0 && r.page == 2 && r.value == 0x05);

  // After the page sync, explicit column nibbles in either order work.
  CHECK(!d.feed(false, 0x11).has_pixel);
  CHECK(!d.feed(false, 0x05).has_pixel);
  r = d.feed(true, 0x06);
  CHECK(r.has_pixel && r.x == 0x15 && r.page == 2 && r.value == 0x06);

  // Low nibble first, then high nibble (old low nibble is kept until replaced).
  CHECK(!d.feed(false, 0x03).has_pixel);
  CHECK(!d.feed(false, 0x12).has_pixel);
  r = d.feed(true, 0x07);
  CHECK(r.has_pixel && r.x == 0x23 && r.page == 2 && r.value == 0x07);

  d.invalidate();
  CHECK(!d.feed(false, 0xB2).has_pixel);
  CHECK(!d.feed(false, 0x12).has_pixel); // high nibble 2, low reset 0 by page
  r = d.feed(true, 0x07);
  CHECK(r.has_pixel && r.x == 0x20 && r.page == 2 && r.value == 0x07);
}

static void testOutOfPageAndHiddenColumnsDoNotOOB() {
  LcdHalfDecoder d(0, CS2_X_OFFSET);

  // Pages 12..15 are outside the 96-line (12-page) display.
  for (uint8_t page = Y_PACKED_BYTES_LENGTH; page < 16; ++page) {
    CHECK(!d.feed(false, (uint8_t)(0xB0 | page)).has_pixel);
    for (uint16_t i = 0; i < 130; ++i) {
      LcdHalfDecoder::Result r = d.feed(true, 0xAB);
      CHECK(!r.has_pixel);
    }
    CHECK(d.column() == 130);
  }

  // Valid page, explicit column in the hidden area (>=120): column advances
  // without producing any visible pixel.
  CHECK(!d.feed(false, 0xB0).has_pixel);
  CHECK(!d.feed(false, 0x17).has_pixel); // column high = 7
  CHECK(!d.feed(false, 0x08).has_pixel); // column low = 8 -> 120
  CHECK(d.column() == 120);
  for (uint16_t i = 0; i < 10; ++i) {
    CHECK(!d.feed(true, 0xCD).has_pixel);
  }
  CHECK(d.column() == 130);

  // Reposition to column 118: two visible pixels, then hidden again.
  CHECK(!d.feed(false, 0x17).has_pixel);
  CHECK(!d.feed(false, 0x06).has_pixel);
  LcdHalfDecoder::Result r = d.feed(true, 0x11);
  CHECK(r.has_pixel && r.x == 118);
  r = d.feed(true, 0x22);
  CHECK(r.has_pixel && r.x == 119);
  CHECK(!d.feed(true, 0x33).has_pixel);

  // CS2 hidden columns must not wrap into CS1 or past x=239.
  LcdHalfDecoder right(CS2_X_OFFSET, ORIGINAL_LCD_WIDTH - CS2_X_OFFSET);
  CHECK(!right.feed(false, 0xB0).has_pixel);
  CHECK(!right.feed(false, 0x17).has_pixel);
  CHECK(!right.feed(false, 0x08).has_pixel); // 120 -> x=240, outside
  CHECK(!right.feed(true, 0x44).has_pixel);

  // Last visible CS2 column is 119 (absolute x=239); the next write is hidden.
  CHECK(!right.feed(false, 0x17).has_pixel);
  CHECK(!right.feed(false, 0x07).has_pixel); // column 119
  LcdHalfDecoder::Result last = right.feed(true, 0x55);
  CHECK(last.has_pixel && last.x == ORIGINAL_LCD_WIDTH - 1 && last.page == 0);
  CHECK(!right.feed(true, 0x66).has_pixel);
  CHECK(right.column() == 121);
}

static void testExplicitColumnAndB0ResetCompatibility() {
  LcdHalfDecoder cs2(CS2_X_OFFSET, ORIGINAL_LCD_WIDTH - CS2_X_OFFSET);

  // Historical B0..BF behaviour: set page and reset column to the half start.
  CHECK(!cs2.feed(false, 0xB3).has_pixel);
  LcdHalfDecoder::Result r = cs2.feed(true, 0x11);
  CHECK(r.has_pixel && r.x == CS2_X_OFFSET && r.page == 3);

  // Explicit column set 0x10..0x1F / 0x00..0x0F.
  CHECK(!cs2.feed(false, 0x10).has_pixel);
  CHECK(!cs2.feed(false, 0x05).has_pixel);
  r = cs2.feed(true, 0x22);
  CHECK(r.has_pixel && r.x == CS2_X_OFFSET + 5 && r.page == 3);

  // Partial line update at column 16.
  CHECK(!cs2.feed(false, 0x11).has_pixel);
  CHECK(!cs2.feed(false, 0x00).has_pixel);
  r = cs2.feed(true, 0x33);
  CHECK(r.has_pixel && r.x == CS2_X_OFFSET + 16 && r.page == 3);

  // Page command resets column to 0 again (do not drop this compatibility).
  CHECK(!cs2.feed(false, 0xB3).has_pixel);
  r = cs2.feed(true, 0x44);
  CHECK(r.has_pixel && r.x == CS2_X_OFFSET && r.page == 3);

  // Other instructions (display on/off, ADC select, etc.) are ignored and do
  // not disturb the current page/column state.
  CHECK(!cs2.feed(false, 0xAE).has_pixel);
  r = cs2.feed(true, 0x55);
  CHECK(r.has_pixel && r.x == CS2_X_OFFSET + 1 && r.page == 3);
}

static void testDirtyGridRunsAndPartialUpdates() {
  DirtyGrid g;
  CHECK(!g.any());

  // Out-of-range marks are ignored safely.
  g.mark(ORIGINAL_LCD_WIDTH, 0);
  g.mark(0, Y_PACKED_BYTES_LENGTH);
  CHECK(!g.any());

  g.mark(5, 1);
  g.mark(6, 1);
  g.mark(7, 1);
  g.mark(10, 1);

  DirtyGrid::Run run;
  CHECK(g.takeRun(run, 2));
  CHECK(run.page == 1 && run.x == 5 && run.len == 2);
  // Leftover of the split run must stay dirty.
  CHECK(g.takeRun(run, 16));
  CHECK(run.page == 1 && run.x == 7 && run.len == 1);
  CHECK(g.takeRun(run, 16));
  CHECK(run.page == 1 && run.x == 10 && run.len == 1);
  CHECK(!g.takeRun(run, 16));
  CHECK(!g.any());

  // Lowest page wins, then lowest x.
  g.mark(200, 0);
  g.mark(0, 2);
  CHECK(g.takeRun(run, 16));
  CHECK(run.page == 0 && run.x == 200 && run.len == 1);
  CHECK(g.takeRun(run, 16));
  CHECK(run.page == 2 && run.x == 0 && run.len == 1);

  // markAll covers exactly WIDTH * PAGES cells, in bounded runs.
  g.markAll();
  uint32_t total = 0;
  uint8_t expected_page = 0;
  uint16_t expected_x = 0;
  while (g.takeRun(run, 17)) {
    CHECK(run.page == expected_page);
    CHECK(run.x == expected_x);
    CHECK(run.len <= 17);
    total += run.len;
    expected_x = (uint16_t)(run.x + run.len);
    if (expected_x == ORIGINAL_LCD_WIDTH) {
      expected_x = 0;
      ++expected_page;
    }
  }
  CHECK(total == (uint32_t)ORIGINAL_LCD_WIDTH * Y_PACKED_BYTES_LENGTH);
  CHECK(expected_page == Y_PACKED_BYTES_LENGTH);
  CHECK(expected_x == 0);

  // Decoder + dirty grid: a partial line update only marks those cells.
  uint8_t fb[ORIGINAL_LCD_WIDTH][Y_PACKED_BYTES_LENGTH];
  std::memset(fb, 0, sizeof(fb));
  g.clear();
  LcdHalfDecoder d(0, CS2_X_OFFSET);
  d.feed(false, 0xB0);
  for (uint16_t i = 0; i < 8; ++i) {
    LcdHalfDecoder::Result p = d.feed(true, (uint8_t)(0x10 + i));
    fb[p.x][p.page] = p.value;
  }
  g.clear();
  // Explicit column 2, update two cells mid-line.
  d.feed(false, 0x10);
  d.feed(false, 0x02);
  for (uint16_t i = 0; i < 2; ++i) {
    LcdHalfDecoder::Result p = d.feed(true, (uint8_t)(0x80 + i));
    CHECK(p.has_pixel && p.x == 2 + i && p.page == 0);
    fb[p.x][p.page] = p.value;
    g.mark(p.x, p.page);
  }
  CHECK(g.takeRun(run, 16));
  CHECK(run.page == 0 && run.x == 2 && run.len == 2);
  CHECK(!g.any());
  CHECK(fb[2][0] == 0x80 && fb[3][0] == 0x81 && fb[1][0] == 0x11 && fb[4][0] == 0x14);

  // Render-unit bound: draining a fully dirty grid in bounded strips takes a
  // fixed number of chunks and never exceeds the strip buffer.
  std::memset(fb, 0, sizeof(fb));
  fb[ORIGINAL_LCD_WIDTH - 1][Y_PACKED_BYTES_LENGTH - 1] = 0x81;
  uint16_t strip[MAX_PARALLEL_STRIP_CELLS * ZOOM_X * 8 * ZOOM_Y];
  g.markAll();
  uint32_t drained = 0;
  uint16_t chunks = 0;
  while (g.takeRun(run, MAX_PARALLEL_STRIP_CELLS)) {
    CHECK(run.len >= 1 && run.len <= MAX_PARALLEL_STRIP_CELLS);
    CHECK(run.x + run.len <= ORIGINAL_LCD_WIDTH);
    CHECK(run.page < Y_PACKED_BYTES_LENGTH);
    buildParallelStrip(strip, fb, run.x, run.len, run.page, 0x0000, 0xFFFF,
                       ZOOM_X, ZOOM_Y);
    drained += run.len;
    ++chunks;
  }
  CHECK(drained == (uint32_t)ORIGINAL_LCD_WIDTH * Y_PACKED_BYTES_LENGTH);
  CHECK(chunks == ((ORIGINAL_LCD_WIDTH + MAX_PARALLEL_STRIP_CELLS - 1) / MAX_PARALLEL_STRIP_CELLS) * Y_PACKED_BYTES_LENGTH);
  CHECK(!g.any());

  // The last strip covers the final cell without reading past the buffer.
  buildParallelStrip(strip, fb, ORIGINAL_LCD_WIDTH - 1, 1,
                     Y_PACKED_BYTES_LENGTH - 1, 0x0000, 0xFFFF, ZOOM_X, ZOOM_Y);
  CHECK(strip[0] == 0x0000); // bit 0 set -> top pixel is foreground
  CHECK(strip[(8 * ZOOM_Y - 1) * ZOOM_X] == 0x0000); // bit 7 set -> bottom too
}

static void testParallelStripColorCoordinatesAndZoom() {
  uint8_t fb[ORIGINAL_LCD_WIDTH][Y_PACKED_BYTES_LENGTH];
  std::memset(fb, 0, sizeof(fb));
  fb[10][2] = 0x01; // bit 0 -> top logical pixel
  fb[10][2] |= 0x80; // bit 7 -> bottom logical pixel
  fb[11][2] = 0x04; // bit 2 -> third logical pixel from top

  const uint16_t fg = 0x1234;
  const uint16_t bg = 0xABCD;
  const uint16_t cells = 2;
  const uint16_t width = cells * ZOOM_X;
  const uint16_t height = 8 * ZOOM_Y;
  uint16_t dst[MAX_PARALLEL_STRIP_CELLS * ZOOM_X * 8 * ZOOM_Y];
  for (uint16_t i = 0; i < width * height; ++i) dst[i] = 0xDEAD;

  buildParallelStrip(dst, fb, 10, cells, 2, fg, bg, ZOOM_X, ZOOM_Y);

  for (uint16_t row = 0; row < height; ++row) {
    const uint8_t logical_y = (uint8_t)(row / ZOOM_Y);
    for (uint16_t x = 0; x < width; ++x) {
      const uint8_t cell = (uint8_t)(x / ZOOM_X);
      const uint8_t value = fb[10 + cell][2];
      const uint16_t color = (((value >> logical_y) & 1u) != 0) ? fg : bg;
      CHECK(dst[row * width + x] == color);
    }
  }

  // Explicitly check vertical zoom repetition and top/bottom bit orientation.
  for (uint16_t row = 0; row < ZOOM_Y; ++row) {
    CHECK(dst[row * width + 0] == fg); // cell 10 bit0 at top
    CHECK(dst[row * width + ZOOM_X] == bg); // cell 11 bit0 clear
  }
  for (uint16_t row = ZOOM_Y; row < 2 * ZOOM_Y; ++row) {
    CHECK(dst[row * width + ZOOM_X] == bg);
  }
  for (uint16_t row = 2 * ZOOM_Y; row < 3 * ZOOM_Y; ++row) {
    CHECK(dst[row * width + ZOOM_X] == fg); // cell 11 bit2
  }
  for (uint16_t row = 7 * ZOOM_Y; row < 8 * ZOOM_Y; ++row) {
    CHECK(dst[row * width + 0] == fg); // cell 10 bit7 at bottom
    CHECK(dst[row * width + ZOOM_X] == bg);
  }
}

int main() {
  testIndependentCsAndOneSideOnlyUpdate();
  testDiscontinuityInvalidatesUntilResync();
  testOutOfPageAndHiddenColumnsDoNotOOB();
  testExplicitColumnAndB0ResetCompatibility();
  testDirtyGridRunsAndPartialUpdates();
  testParallelStripColorCoordinatesAndZoom();

  if (g_failures == 0) {
    std::puts("all decoder/render tests passed");
    return 0;
  }
  std::fprintf(stderr, "%d test(s) failed\n", g_failures);
  return 1;
}

/*
 * Pure (hardware independent) dirty tracking and parallel strip builder for
 * the Juno-G LCD renderer.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef LCD_RENDER_H
#define LCD_RENDER_H

#include <stdint.h>
#include "constants.h"

/*
 * One dirty bit per LCD data byte (an 8-pixel vertical cell): 240 x 12 cells.
 * A cell covers ZOOM_X by 8*ZOOM_Y real TFT pixels.
 */
class DirtyGrid {
public:
  static constexpr uint16_t WIDTH = ORIGINAL_LCD_WIDTH;
  static constexpr uint8_t PAGES = Y_PACKED_BYTES_LENGTH;
  static constexpr uint16_t WORDS_PER_ROW = (WIDTH + 15) / 16;

  struct Run {
    uint8_t page;
    uint16_t x;
    uint16_t len;
  };

  DirtyGrid() { clear(); }

  void clear() {
    for (uint8_t p = 0; p < PAGES; ++p) {
      for (uint16_t w = 0; w < WORDS_PER_ROW; ++w) {
        _bits[p][w] = 0;
      }
    }
  }

  void mark(uint16_t x, uint8_t page) {
    if (x < WIDTH && page < PAGES) {
      _bits[page][x >> 4] |= (uint16_t)(1u << (x & 0x0F));
    }
  }

  void markAll() {
    for (uint8_t p = 0; p < PAGES; ++p) {
      for (uint16_t w = 0; w < WORDS_PER_ROW; ++w) {
        _bits[p][w] = 0xFFFF;
      }
      // Mask off the padding bits when WIDTH is not a multiple of 16.
      if ((WIDTH & 0x0F) != 0) {
        _bits[p][WORDS_PER_ROW - 1] = (uint16_t)((1u << (WIDTH & 0x0F)) - 1u);
      }
    }
  }

  bool any() const {
    for (uint8_t p = 0; p < PAGES; ++p) {
      for (uint16_t w = 0; w < WORDS_PER_ROW; ++w) {
        if (_bits[p][w] != 0) return true;
      }
    }
    return false;
  }

  /*
   * Take the first contiguous horizontal run of dirty cells (lowest page,
   * then lowest x), clamped to max_cells.  Any remainder stays dirty for a
   * later call, which keeps each draw bounded without losing updates.
   */
  bool takeRun(Run &run, uint16_t max_cells) {
    if (max_cells == 0) return false;
    for (uint8_t p = 0; p < PAGES; ++p) {
      for (uint16_t x = 0; x < WIDTH; ++x) {
        if (!test(p, x)) continue;
        uint16_t len = 0;
        while (len < max_cells && (uint16_t)(x + len) < WIDTH && test(p, (uint16_t)(x + len))) {
          clear(p, (uint16_t)(x + len));
          ++len;
        }
        run.page = p;
        run.x = x;
        run.len = len;
        return true;
      }
    }
    return false;
  }

private:
  bool test(uint8_t page, uint16_t x) const {
    return (_bits[page][x >> 4] & (uint16_t)(1u << (x & 0x0F))) != 0;
  }

  void clear(uint8_t page, uint16_t x) {
    _bits[page][x >> 4] &= (uint16_t)~(1u << (x & 0x0F));
  }

  uint16_t _bits[PAGES][WORDS_PER_ROW];
};

/* Maximum number of dirty cells transferred in a single parallel pushImage. */
static constexpr uint16_t MAX_PARALLEL_STRIP_CELLS = 16;

/*
 * Build the RGB565 pixel buffer for a horizontal run of LCD data bytes in one
 * page.  Layout is row-major, matching TFT_eSPI::pushImage():
 *   width  = cells * zoom_x
 *   height = 8 * zoom_y
 * Bit 0 of a packed LCD byte is the top logical pixel (as in the original
 * drawPixels()).  A set bit is foreground (TFT_BLACK), a clear bit is the
 * current background colour.  Coordinates and zoom match drawPixels() exactly.
 */
inline void buildParallelStrip(uint16_t *dst,
                               const uint8_t back_buffer[][Y_PACKED_BYTES_LENGTH],
                               uint16_t start_x, uint16_t cells, uint8_t page,
                               uint16_t fg_color, uint16_t bg_color,
                               uint8_t zoom_x, uint8_t zoom_y) {
  const uint16_t out_width = (uint16_t)(cells * zoom_x);
  uint16_t row = 0;
  for (uint8_t bit = 0; bit < 8; ++bit) {
    for (uint8_t ry = 0; ry < zoom_y; ++ry) {
      uint16_t *out = dst + (uint32_t)row * out_width;
      for (uint16_t cell = 0; cell < cells; ++cell) {
        uint8_t packed = back_buffer[start_x + cell][page];
        uint16_t color = ((packed >> bit) & 1u) ? fg_color : bg_color;
        for (uint8_t rx = 0; rx < zoom_x; ++rx) {
          out[cell * zoom_x + rx] = color;
        }
      }
      ++row;
    }
  }
}

#endif

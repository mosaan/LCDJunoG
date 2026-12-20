/*
 * Pure (hardware independent) decoder for one CS half of the Juno-G LCD stream.
 *
 * The Juno-G writes to the two KS0713-like LCD controllers continuously.  A DMA
 * block is not a frame, so each stream must be decoded word by word while
 * keeping the controller state (page and column) for that CS only.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef LCD_DECODER_H
#define LCD_DECODER_H

#include <stdint.h>
#include "constants.h"

class LcdHalfDecoder {
public:
  struct Result {
    bool has_pixel;   // true only for a data write to a visible cell
    uint16_t x;       // absolute LCD x coordinate (0..ORIGINAL_LCD_WIDTH-1)
    uint8_t page;     // LCD RAM page (0..Y_PACKED_BYTES_LENGTH-1)
    uint8_t value;    // packed 8-pixel data byte
  };

  /*
   * base_x: first LCD x coordinate owned by this CS (0 for CS1, CS2_X_OFFSET
   * for CS2).  width: number of x coordinates owned by this CS.  A decoder can
   * therefore never produce an x coordinate belonging to the other CS.
   */
  LcdHalfDecoder(uint16_t base_x, uint16_t width)
      : _base_x(base_x), _width(width), _page(0), _col(0),
        _page_known(false), _col_high_known(false), _col_low_known(false) {}

  /*
   * Invalidate all state after a stream discontinuity.  Data writes are
   * ignored until the page is known again (a page command, which also resets
   * the column, matching the controller behaviour) and both column nibbles
   * are known.  Explicit column nibbles alone cannot make the stream
   * synchronized; a page command supplies the page and resets the column.
   */
  void invalidate() {
    _page = 0;
    _col = 0;
    _page_known = false;
    _col_high_known = false;
    _col_low_known = false;
  }

  /*
   * Feed one word: rs = false for an instruction, true for display data.
   * Returns the visible RAM cell written by this word, if any.
   */
  Result feed(bool rs, uint8_t value) {
    Result result = {false, 0, 0, 0};

    if (!rs) {
      if ((value & 0xF0) == 0xB0) {
        // Page address set.  Preserve the historical behaviour: selecting a
        // page also resets the column counter to the start of this half.
        _page = value & 0x0F;
        _page_known = true;
        _col = 0;
        _col_high_known = true;
        _col_low_known = true;
      } else if ((value & 0xF0) == 0x10) {
        // Column address upper nibble.
        _col = (uint16_t)(((uint16_t)(value & 0x0F) << 4) | (_col & 0x000F));
        _col_high_known = true;
      } else if ((value & 0xF0) == 0x00) {
        // Column address lower nibble.
        _col = (uint16_t)((_col & 0x00F0) | (value & 0x0F));
        _col_low_known = true;
      }
      return result;
    }

    const bool synced = _page_known && _col_high_known && _col_low_known;
    const uint16_t col = _col;

    // The column counter advances for hidden columns and out-of-range pages
    // too.  Saturate so it cannot wrap back into the visible area.  While the
    // state is unsynchronised leave it untouched so ignored data cannot shift
    // the explicit page/column sync that follows.
    if (synced && _col < 0xFFFF) {
      ++_col;
    }

    if (synced && _page < Y_PACKED_BYTES_LENGTH && col < _width &&
        col < ORIGINAL_LCD_WIDTH && (uint32_t)_base_x + col < ORIGINAL_LCD_WIDTH) {
      result.has_pixel = true;
      result.x = (uint16_t)(_base_x + col);
      result.page = _page;
      result.value = value;
    }
    return result;
  }

  uint16_t baseX() const { return _base_x; }
  uint8_t page() const { return _page; }
  uint16_t column() const { return _col; }
  bool synchronized() const {
    return _page_known && _col_high_known && _col_low_known;
  }

private:
  uint16_t _base_x;
  uint16_t _width;
  uint8_t _page;
  uint16_t _col;
  bool _page_known;
  bool _col_high_known;
  bool _col_low_known;
};

#endif

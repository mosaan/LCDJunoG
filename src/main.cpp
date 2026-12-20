/*
 * Copyright (c) 2022 Eddi De Pieri
 * Most code borrowed by Pico-DMX by Jostein Løwer
 * Modified for performance by bjaan
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Description:
 * Roland Juno G LCD Emulator
 */

// Define in setup to disable all #warnings in library (can be put in User_Setup_Select.h)
#define DISABLE_ALL_LIBRARY_WARNINGS
#ifdef DEBUG_SERIAL
#define DEBUG_PRINT(content) DEBUG_PRINT(content)
#else
#define DEBUG_PRINT(content) // do nothing.
#endif

#ifdef TFT_PARALLEL_8_BIT
// parallel mode does not need to call startWrite() and endWrite()
#define TFT_START_WRITE
#define TFT_END_WRITE
#else // SPI mode
#define TFT_START_WRITE tft.startWrite()
#define TFT_END_WRITE tft.endWrite()
#endif

#include <Arduino.h>

#include <SPI.h>
#include <TFT_eSPI.h> // Hardware-specific library
#ifdef DRAW_SPLASH
#include <LCDJunoG_splash.h>
#endif
#include <LCDJunoG_extra.h>

TFT_eSPI tft = TFT_eSPI();       // Invoke custom library

#include "LCDJunoG.h"
#include "constants.h"
#include "lcd_decoder.h"
#include "lcd_render.h"

LCDJunoG lcdJunoG_cs1;
LCDJunoG lcdJunoG_cs2;

uint tft_xoffset = 0;
uint tft_yoffset = 0;

/*
  back_buffer[x][y]: decoded pixel bytes for the whole 240x96 LCD.
  Each byte contains 8 vertical pixels (bit 0 = top).  The raw receive stream
  is owned by the LCDJunoG instances and consumed word by word.
*/
uint8_t back_buffer[ORIGINAL_LCD_WIDTH][Y_PACKED_BYTES_LENGTH];
volatile uint16_t pixel_x[ORIGINAL_LCD_WIDTH]; /* X location (pre-calculated) of actual pixel on new screen */
volatile uint16_t pixel_y[ORIGINAL_LCD_HEIGHT]; /* Y location (pre-calculated) of actual pixel on new screen */

// === raw word bit manipulation ===
// Extracts the value bits from a word returned by LCDJunoG::readNext()
#define VALUE_BITS(value) ((value) & 0xff)
// Extracts the RS bit from a word returned by LCDJunoG::readNext()
#define RS_BIT(value) (((value) >> RS_PIN_RELATIVE_POSITION) & 1)

// CS1 owns the left half, CS2 owns the right half.  Decoders never share state.
LcdHalfDecoder decoder_cs1(0, CS2_X_OFFSET);
LcdHalfDecoder decoder_cs2(CS2_X_OFFSET, ORIGINAL_LCD_WIDTH - CS2_X_OFFSET);
DirtyGrid dirty;

#define ADC_RESOLUTION 6
uint32_t tft_fgcolor = TFT_BLACK;
uint32_t tft_bgcolor = TFT_WHITE;
uint32_t tft_bgcolor_prev = TFT_BLACK;

/*
  Draws a packed_pixels byte on the TFT screen at x,y_index

  arguments:
  - packed_pixels: 8 pixels packed into 1 byte. MSB is the top pixel, LSB is the bottom pixel.
  - y_index: the y index of the pixel. packed_pixels is drawn at y_index*8 up to and including y_index*8+7, thus 0 <= y_index < 12 (= Y_PACKED_BYTES_LENGTH).
  - x: the x address of the pixel
*/
void drawPixels(uint8_t packed_pixels, uint8_t x, uint8_t y_index) {
  int16_t real_x = pixel_x[x];
  int8_t y = y_index * 8;
  //for (int b = 0; b < 8; b++ ) {
  //  if (((packed_pixels >> b) & 0x1) == 1) tft.drawPixel(real_x, pixel_y[y+b], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y+b], TFT_WHITE);
  //}
  //unrolled loop for performance:
#if (TFT_PARALLEL_8_BIT & !FORCE_INTERLACE) // 8-bit parallel mode. fill pixels with fillRect()
  if ((packed_pixels & 0x1) == 0x1)   tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x2) == 0x2)   tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x4) == 0x4)   tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x8) == 0x8)   tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x10) == 0x10) tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x20) == 0x20) tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x40) == 0x40) tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y++], ZOOM_X, ZOOM_Y, tft_bgcolor);
  if ((packed_pixels & 0x80) == 0x80) tft.fillRect(real_x, pixel_y[y  ], ZOOM_X, ZOOM_Y, TFT_BLACK); else tft.fillRect(real_x, pixel_y[y  ], ZOOM_X, ZOOM_Y, tft_bgcolor);
#else // SPI mode. SPI is too slow to draw all LCD pixels. So we draw interlaced pixels.
  if ((packed_pixels & 0x1) == 0x1)   tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x2) == 0x2)   tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x4) == 0x4)   tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x8) == 0x8)   tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x10) == 0x10) tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x20) == 0x20) tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x40) == 0x40) tft.drawPixel(real_x, pixel_y[y++], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y++], (uint16_t)tft_bgcolor);
  if ((packed_pixels & 0x80) == 0x80) tft.drawPixel(real_x, pixel_y[y  ], TFT_BLACK); else tft.drawPixel(real_x, pixel_y[y  ], (uint16_t)tft_bgcolor);
#endif
}

// Only used during setup (before the receive stream is started) and for the
// legacy SPI/interlace background sample pass.
void fillScreenWithBackgroundColor(uint32_t bgcolor) {
  TFT_START_WRITE;
#if (TFT_PARALLEL_8_BIT & !FORCE_INTERLACE) // 8-bit parallel mode. just fill screen with fillScreen().
  tft.fillScreen(bgcolor);
#else // SPI mode. SPI is too slow to draw all LCD pixels. So we draw interlaced pixels with bgcolor and all the rest filled with Black.
  tft.fillScreen(TFT_BLACK);
  for (uint x = 0; x < ORIGINAL_LCD_WIDTH; x++) {
    for (uint y = 0; y < Y_PACKED_BYTES_LENGTH; y++) {
        drawPixels(0, x, y);
    }
  }
#endif
  TFT_END_WRITE;
}

// convert hue to rgb565 value
// saturation and value are fixed to max value.
uint16_t inline rgb565FromHue(uint8_t hue) {
  uint8_t r = 0, g = 0, b = 0;
  if (hue < 85) {
    r = hue * 3;
    g = 255 - hue * 3;
  } else if (hue < 170) {
    hue -= 85;
    g = hue * 3;
    b = 255 - hue * 3;
  } else {
    hue -= 170;
    b = hue * 3;
    r = 255 - hue * 3;
  }
  return tft.color565(r, g, b);
}

// === Interleaved rendering state ===
#if (TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
// One bounded strip is at most MAX_PARALLEL_STRIP_CELLS cells wide.
static uint16_t parallel_strip_buffer[MAX_PARALLEL_STRIP_CELLS * ZOOM_X * 8 * ZOOM_Y];
#endif

// Bound the worst single background repaint slice. At 2 rows the parallel
// PIO bus needs about 0.12 ms for 2*480 RGB565 pixels, which keeps the receive
// ring drain margin comfortable while still completing a full repaint in 160
// interleaved loop iterations (more slices also means more receive service).
static const int16_t BG_FILL_STRIP_ROWS = 2;
static bool render_loop_running = false;
// 0 = idle, 1 = filling TFT background in strips,
// 2 = (SPI/interlace only) redrawing sparse background sample pixels.
static uint8_t bg_fill_phase = 0;
static int16_t bg_fill_y = 0;
#if !(TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
static uint16_t bg_fill_cell_x = 0;
static uint8_t bg_fill_cell_page = 0;
#endif

void startBackgroundFill() {
  bg_fill_phase = 1;
  bg_fill_y = 0;
#if !(TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
  bg_fill_cell_x = 0;
  bg_fill_cell_page = 0;
#endif
}

void tft_change_bgcolor(uint32_t analog_read) {
  // we use upper 1/4 value of the ADC resolution as a threshold to switch between black and white mode.
  uint8_t mode_val = (analog_read >> (ADC_RESOLUTION - 2));
  // 2 MSBits are ignored
  uint8_t color_val = (analog_read & ((1 << (ADC_RESOLUTION - 2)) - 1));
  if(mode_val == 0b11) { // white mode
    tft_bgcolor = TFT_WHITE;
  } else {
    uint8_t hue = map(color_val, 0, (1 << (ADC_RESOLUTION - 2)) - 1, 0, 255);
    tft_bgcolor = rgb565FromHue(hue);
  }

  if (tft_bgcolor != tft_bgcolor_prev) {
    DEBUG_PRINT("force redraw");
    tft_bgcolor_prev = tft_bgcolor;
    if (render_loop_running) {
      // Do not block the receive stream with a full-screen repaint.  Queue a
      // chunked background fill and mark every cell dirty so foreground pixels
      // are redrawn over it afterwards.
      dirty.markAll();
      startBackgroundFill();
    } else {
      fillScreenWithBackgroundColor(tft_bgcolor);
      for(uint8_t x = 0; x < ORIGINAL_LCD_WIDTH; x++) {
        for(uint8_t y = 0; y < Y_PACKED_BYTES_LENGTH; y++) {
          drawPixels(back_buffer[x][y], x, y);
        }
      }
    }
  }
}

// Draw at most one bounded piece of the pending background fill.
bool renderBackgroundChunk() {
  if (bg_fill_phase == 0) {
    return false;
  }
  TFT_START_WRITE;
  if (bg_fill_phase == 1) {
    int16_t remaining = (int16_t)tft.height() - bg_fill_y;
    int16_t rows = remaining < BG_FILL_STRIP_ROWS ? remaining : BG_FILL_STRIP_ROWS;
    if (rows > 0) {
#if (TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
      tft.fillRect(0, bg_fill_y, tft.width(), rows, tft_bgcolor);
#else
      tft.fillRect(0, bg_fill_y, tft.width(), rows, TFT_BLACK);
#endif
      bg_fill_y += rows;
    }
    if (bg_fill_y >= (int16_t)tft.height()) {
#if (TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
      bg_fill_phase = 0;
#else
      bg_fill_phase = 2;
#endif
    }
  } else {
#if !(TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
    for (uint8_t i = 0; i < MAX_PARALLEL_STRIP_CELLS; ++i) {
      drawPixels(0, (uint8_t)bg_fill_cell_x, bg_fill_cell_page);
      if (++bg_fill_cell_x >= ORIGINAL_LCD_WIDTH) {
        bg_fill_cell_x = 0;
        if (++bg_fill_cell_page >= Y_PACKED_BYTES_LENGTH) {
          bg_fill_cell_page = 0;
          bg_fill_phase = 0;
          break;
        }
      }
    }
#endif
  }
  TFT_END_WRITE;
  return true;
}

/*
  Draw one bounded dirty run.  In 8-bit parallel mode a run of adjacent dirty
  cells is sent as a single contiguous RGB565 strip with pushImage(); the SPI
  and forced-interlace modes keep the original per-pixel drawPixels() output.
*/
bool renderOneChunk() {
  if (bg_fill_phase != 0) {
    return renderBackgroundChunk();
  }

  DirtyGrid::Run run;
  if (!dirty.takeRun(run, MAX_PARALLEL_STRIP_CELLS)) {
    return false;
  }

  TFT_START_WRITE;
#if (TFT_PARALLEL_8_BIT & !FORCE_INTERLACE)
  buildParallelStrip(parallel_strip_buffer, back_buffer, run.x, run.len, run.page,
                     (uint16_t)TFT_BLACK, (uint16_t)tft_bgcolor, ZOOM_X, ZOOM_Y);
  tft.pushImage((int32_t)pixel_x[run.x], (int32_t)pixel_y[run.page * 8],
                (int32_t)(run.len * ZOOM_X), (int32_t)(8 * ZOOM_Y),
                parallel_strip_buffer);
#else
  for (uint16_t i = 0; i < run.len; ++i) {
    drawPixels(back_buffer[run.x + i][run.page], (uint8_t)(run.x + i), run.page);
  }
#endif
  TFT_END_WRITE;
  return true;
}

void applyDecoded(const LcdHalfDecoder::Result &pixel) {
  if (!pixel.has_pixel) {
    return;
  }
  if (back_buffer[pixel.x][pixel.page] != pixel.value) {
    back_buffer[pixel.x][pixel.page] = pixel.value;
    dirty.mark(pixel.x, pixel.page);
  }
}

// Consume a bounded number of words from one CS stream.  A short DMA block is
// consumed immediately; no full-frame size is assumed.
bool serviceReceiver(LCDJunoG &receiver, LcdHalfDecoder &decoder, uint8_t max_calls) {
  bool did_work = false;
  for (uint8_t i = 0; i < max_calls; ++i) {
    uint32_t word = 0;
    LCDJunoG::ReadResult result = receiver.readNext(word);
    if (result == LCDJunoG::ReadResult::Empty) {
      break;
    }
    did_work = true;
    if (result == LCDJunoG::ReadResult::Discontinuity) {
      // Contract: the marker comes before the next safe word.  Forget the
      // halves's page/column state and wait for a reliable sync command.
      decoder.invalidate();
      continue;
    }
    LcdHalfDecoder::Result pixel = decoder.feed(RS_BIT(word) != 0, (uint8_t)VALUE_BITS(word));
    applyDecoded(pixel);
  }
  return did_work;
}

void setup()
{
  analogReadResolution(ADC_RESOLUTION);
  uint32_t analog_read = analogRead(JUNO_BRGT);
#ifdef DEBUG_SERIAL
  Serial.begin(115200);
  delay(2000);
  Serial.setTimeout(50);
#endif

  DEBUG_PRINT("juno g lcd emulator");
  tft.init();
  tft.setRotation(1);
  // pushImage() must transmit the same RGB565 bytes as fillRect()/pushBlock().
  tft.setSwapBytes(true);
#ifdef TFT_PARALLEL_8_BIT
  tft.initDMA(); // Enable DMA transfer for parallel mode
#endif
  tft_xoffset = (tft.width() - ORIGINAL_LCD_WIDTH * ZOOM_X) / 2 - ((tft.width() - ORIGINAL_LCD_WIDTH * ZOOM_X) / 2 % ZOOM_X);
  tft_yoffset = (tft.height() - ORIGINAL_LCD_HEIGHT * ZOOM_Y) / 2 - ((tft.height() - ORIGINAL_LCD_HEIGHT * ZOOM_Y) / 2 % ZOOM_Y);

#ifdef DRAW_SPLASH
  tft_change_bgcolor(analog_read);
  drawBitmapZoom(0, 0, (const uint8_t *)junog, 240, 90, TFT_BLACK);
  delay(500);
#endif

  {  //precalculate new display pixel indices
    for (uint8_t x = 0; x < ORIGINAL_LCD_WIDTH; x++) {
      pixel_x[x] = tft_xoffset + x * ZOOM_X;
    }
    for (uint8_t y = 0; y < ORIGINAL_LCD_HEIGHT; y++) {
      pixel_y[y] = tft_yoffset + y * ZOOM_Y;
    }
  }
  { //initialize back buffer
    for (uint8_t x = 0; x < ORIGINAL_LCD_WIDTH; x++) {
      for (uint8_t y = 0; y < Y_PACKED_BYTES_LENGTH; y++) {
        back_buffer[x][y] = 0;
      }
    }
  }
  dirty.clear();

#define DRAW_INFO
#ifdef DRAW_INFO
#ifdef MODE_BGCOLOR
  tft_change_bgcolor(analog_read);
#endif
  tft.setTextColor(TFT_BLACK);
  tft.setCursor(0, tft.height()/2 -10  , 2);
  tft.setTextSize(2);

  tft.setTextDatum(TC_DATUM);
  tft.drawString("JunoG LCD replacement V2.1.3", tft.width() /2, tft.height() / 2 - 20 );
  //tft.drawString("CPU_FREQ:" + String(rp2040.f_cpu()), tft.width() /2, tft.height() / 2 + 10 );
  delay(500);
  fillScreenWithBackgroundColor(tft_bgcolor);
  tft_bgcolor_prev = tft_bgcolor;
#endif

#ifdef DRAW_PINOUT
  drawPinout(1000);
#endif

  tft.setCursor(0, 0, 2);
  tft.setTextSize(1);

  // Setup our DMX Input to read on GPIO 0, from channel 1 to 3
  // TFT_eSPI uses all of instruction memory of pio0 or pio1,
  // so we use pio1 for both(CS1/CS2) chip monitoring to keep enough memory for TFT_eSPI.
  // (TFT_eSPI consumes 32 PIO instructions. see ".pio/libdeps/pico/TFT_eSPI/Processors/pio_SPI.pio.h")
  lcdJunoG_cs1.begin(JUNO_D0, /* pio0 */ pio1, 1);
  lcdJunoG_cs2.begin(JUNO_D0, pio1, 2);
  lcdJunoG_cs1.read_async();
  lcdJunoG_cs2.read_async();
  render_loop_running = true;

  // Setup the onboard LED so that we can blink when we receives packets
  pinMode(LED_BUILTIN, OUTPUT);
  DEBUG_PRINT("Setup finished");
}

bool led_on = false;
unsigned long time_last_adc_read = 0;
unsigned long time_now = 0;
int period = 500;

static const uint8_t RECEIVE_CALLS_PER_CS_PER_TURN = 32;

void loop()
{
// TODO: Move the other core to handle bgcolor changes
#if MODE_BGCOLOR | DEBUG_READ
  time_now = millis();

  if(time_now - time_last_adc_read >= period) {
    DEBUG_PRINT("ADC read");
    time_last_adc_read = time_now;
    int analog_read = analogRead(JUNO_BRGT);
#ifdef MODE_BGCOLOR
    tft_change_bgcolor(analog_read);
#endif
#ifdef DEBUG_READ
    tft.fillRect(tft.width() / 2 - 40, 0, 80, 14, TFT_BLACK);
    tft.setTextColor(tft_bgcolor);
    tft.setCursor(tft.width() /2 - 40 , 0, 2);
    tft.setTextSize(1);

    tft.setTextDatum(TC_DATUM);
    tft.drawString(String(analog_read) + String("/") + String(time_last_adc_read), tft.width() /2, 0);
#endif
    DEBUG_PRINT("ADC read done");
  }
#endif // MODE_BGCOLOR | DEBUG_READ

  // Receive has priority: consume a bounded slice from each CS independently,
  // then draw one bounded render chunk and repeat.
  bool rx1 = serviceReceiver(lcdJunoG_cs1, decoder_cs1, RECEIVE_CALLS_PER_CS_PER_TURN);
  bool rx2 = serviceReceiver(lcdJunoG_cs2, decoder_cs2, RECEIVE_CALLS_PER_CS_PER_TURN);
  (void)renderOneChunk();

  // Blink the LED to indicate that a packet was received
  if (rx1 || rx2) {
    if (!led_on) digitalWrite(LED_BUILTIN, HIGH); else digitalWrite(LED_BUILTIN, LOW);
    led_on = !led_on;
  }
}

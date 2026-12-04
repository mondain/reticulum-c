// The status screen of the Seeed Studio Round Display for XIAO (GC9A01, 240 x 240, round) on a
// XIAO nRF52840 with no radio fitted. See display_mode.h and
// docs/superpowers/specs/2026-12-04-round-display-design.md.
//
// Pins (Seeed's Round Display pinout; XIAO D-pin = chip GPIO of the XIAO nRF52840): LCD_CS D1 = 3,
// LCD_DC D3 = 29, backlight D6 = 43, SCK D8 = 45, MISO D9 = 46, MOSI D10 = 47. D1 and D3 are the
// Wio-SX1262's DIO1 and BUSY pins, so the two cannot be fitted together as they are, and the firmware
// must not start the radio (serial mode, lora.mode off). The backlight is always lit when the
// display's DIP switches are on the numbered side (D6 is then not connected to it); the display's
// power switch must be ON. The panel's reset line is not in Seeed's pin tables; it is taken as tied
// to the XIAO's reset (-1), as in Seeed's own Setup501 for this display.
//
// Text size 2 is 12 x 16 pixels per character. The page is rnc_profile_round (16 columns x 9 rows,
// app/rnc_status.c): 16 columns are 192 pixels wide and fit the 240 pixel circle only between y = 48
// and y = 192. The block is centred from the profile. Rows are drawn over a black background (no
// clear of the whole screen), so a redraw does not flicker.
#include "display_mode.h"

#if defined(RNC_DISPLAY_GC9A01)
#include <Adafruit_GC9A01A.h>
#include <Adafruit_GFX.h>
#include <Arduino.h>
#include <SPI.h>

const rnc_status_profile display_profile = RNC_PROFILE_ROUND;
const unsigned display_min_interval_ms = 1000u, display_pin_interval_ms = 1000u, display_full_interval_ms = 0u;

#define LCD_CS 3
#define LCD_DC 29
#define LCD_BACKLIGHT 43
#define LCD_SCK 45
#define LCD_MISO 46
#define LCD_MOSI 47
#define LCD_RESET (-1)
#define SCREEN_PX 240
#define CELL_W 12 // text size 2
#define CELL_H 16
#define SPI_HZ 4000000 // the clock used on the bench; 20 MHz (the panel's limit is higher) was never tried

// SPIM2, the instance the radio uses on these same pins (the radio is off here). Adafruit_SPITFT
// starts only the board's default SPI objects itself, so g_spi.begin() is called in display_init
// (without it the first transfer waits forever on a peripheral that was never set up).
static SPIClass g_spi(NRF_SPIM2, LCD_MISO, LCD_SCK, LCD_MOSI);
static Adafruit_GC9A01A g_display(&g_spi, LCD_DC, LCD_CS, LCD_RESET);

bool display_init(void) {
  pinMode(LCD_BACKLIGHT, OUTPUT);
  digitalWrite(LCD_BACKLIGHT, HIGH);
  g_spi.begin();
  g_display.begin(SPI_HZ);
  g_display.setRotation(0);
  g_display.fillScreen(GC9A01A_BLACK);
  g_display.setTextSize(2);
  g_display.setTextColor(GC9A01A_WHITE, GC9A01A_BLACK);
  g_display.setTextWrap(false);
  return true; // the library reports no failure: a missing panel just shows nothing
}

void display_draw(const char lines[][RNC_STATUS_MAX_COLS + 1], unsigned rows, rnc_refresh_action) {
  const unsigned cols = display_profile.cols < RNC_STATUS_MAX_COLS ? display_profile.cols : RNC_STATUS_MAX_COLS;
  const unsigned page_rows = display_profile.rows < RNC_STATUS_MAX_ROWS ? display_profile.rows : RNC_STATUS_MAX_ROWS;
  const int16_t x = (int16_t)((SCREEN_PX - (int)cols * CELL_W) / 2);
  const int16_t y0 = (int16_t)((SCREEN_PX - (int)page_rows * CELL_H) / 2);
  char row[RNC_STATUS_MAX_COLS + 1];
  for (unsigned r = 0; r < page_rows; r++) {
    unsigned n = 0;
    if (r < rows)
      for (; n < cols && lines[r][n]; n++)
        row[n] = lines[r][n];
    for (; n < cols; n++)
      row[n] = ' ';
    row[cols] = '\0';
    g_display.setCursor(x, (int16_t)(y0 + (int)r * CELL_H));
    g_display.print(row);
  }
}
#endif

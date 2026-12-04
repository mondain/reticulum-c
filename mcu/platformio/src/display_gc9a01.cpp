// The status screen of the Seeed Studio Round Display for XIAO (GC9A01, 240 x 240, round) on a
// XIAO nRF52840 with no radio fitted. See display_mode.h and docs/superpowers/specs/2026-12-04-round-display-design.md.
//
// Pins (Seeed's Round Display pinout; XIAO D-pin = chip GPIO of the XIAO nRF52840): LCD_CS D1 = 3,
// LCD_DC D3 = 29, backlight D6 = 43 (lit only while the display's power switch is ON), SCK D8 = 45,
// MISO D9 = 46, MOSI D10 = 47. These are the Wio-SX1262's DIO1, BUSY and SPI pins, so the two
// cannot be fitted together, and the firmware must not start the radio (serial mode, lora.mode off).
// The panel's reset line is not in Seeed's pin tables; it is taken as tied to the XIAO's reset (-1).
//
// Text size 2 is 12 x 16 pixels per character. 16 columns are 192 pixels wide and fit the circle only
// between y = 48 and y = 192, which is 9 rows: rnc_profile_round in app/rnc_status.c. The block is
// centred at x = 24, y = 48. Rows are drawn over a black background (no clear of the whole screen),
// so a redraw does not flicker.
#include "display_mode.h"

#if defined(RNC_DISPLAY_GC9A01)
#include <Adafruit_GC9A01A.h>
#include <Adafruit_GFX.h>
#include <Arduino.h>
#include <SPI.h>

const rnc_status_profile display_profile = {16u, 9u};
const unsigned display_min_interval_ms = 1000u, display_pin_interval_ms = 1000u, display_full_interval_ms = 0u;

#define LCD_CS 3
#define LCD_DC 29
#define LCD_BACKLIGHT 43
#define LCD_SCK 45
#define LCD_MISO 46
#define LCD_MOSI 47
#define LCD_RESET (-1)
#define TEXT_X 24
#define TEXT_Y 48
#define CELL_H 16
#define PAGE_ROWS 9u
#define PAGE_COLS 16u

// SPIM2, the instance the radio uses on these same pins (the radio is off here). Adafruit_SPITFT
// starts only the board's default SPI objects itself, so g_spi.begin() is called in display_init
// (without it the first transfer waits forever on a peripheral that was never set up).
static SPIClass g_spi(NRF_SPIM2, LCD_MISO, LCD_SCK, LCD_MOSI);
static Adafruit_GC9A01A g_display(&g_spi, LCD_DC, LCD_CS, LCD_RESET);

#if defined(RNC_DISPLAY_SELFTEST)
// Bring-up progress on the XIAO's RGB LED (active low; red 26, green 30, blue 6): blue = display_init
// entered, + green = the panel's begin() returned, + red = the colour fills finished.
static void stage(int led) {
  pinMode(led, OUTPUT);
  digitalWrite(led, LOW);
}
#define STAGE(led) stage(led)
#else
#define STAGE(led) ((void)0)
#endif

bool display_init(void) {
  STAGE(6);
  pinMode(LCD_BACKLIGHT, OUTPUT);
  digitalWrite(LCD_BACKLIGHT, HIGH);
  g_spi.begin();
  g_display.begin(4000000);
  STAGE(30);
  g_display.setRotation(0);
#if defined(RNC_DISPLAY_SELFTEST)
  // Bring-up check, independent of the status page: red, green, blue, 600 ms each. A blank
  // screen here means the panel is not taking commands (SPI, power, reset).
  static const uint16_t colours[] = {0xF800, 0x07E0, 0x001F};
  for (unsigned i = 0; i < 3u; i++) {
    g_display.fillScreen(colours[i]);
    delay(600);
  }
#endif
  STAGE(26);
  g_display.fillScreen(GC9A01A_BLACK);
  g_display.setTextSize(2);
  g_display.setTextColor(GC9A01A_WHITE, GC9A01A_BLACK);
  g_display.setTextWrap(false);
  return true; // the library reports no failure: a missing panel just shows nothing
}

void display_draw(const char lines[][RNC_STATUS_MAX_COLS + 1], unsigned rows, rnc_refresh_action) {
  char row[PAGE_COLS + 1];
  for (unsigned r = 0; r < PAGE_ROWS; r++) {
    unsigned n = 0;
    if (r < rows)
      for (; n < PAGE_COLS && lines[r][n]; n++)
        row[n] = lines[r][n];
    for (; n < PAGE_COLS; n++)
      row[n] = ' ';
    row[PAGE_COLS] = '\0';
    g_display.setCursor(TEXT_X, (int16_t)(TEXT_Y + r * CELL_H));
    g_display.print(row);
  }
}
#endif

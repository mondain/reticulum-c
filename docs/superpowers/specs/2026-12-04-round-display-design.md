# Round Display status screen on the XIAO nRF52840: design (short)

Status: draft, awaiting approval.

## Intent

The owner has a Seeed XIAO nRF52840 with a Seeed Studio Round Display for XIAO and wants to try
the display, showing what the T-Echo shows (the status page of docs/display-status-design.md:
mode, radio state and settings, last signal, packet counts, airtime, host link, firmware version,
and the Bluetooth PIN only while it is needed).

## Goals

- A new environment `seeed_xiao_nrf52840_round` that builds the existing status page on the
  Round Display's GC9A01 (240 x 240, round), through the same `display_init` / `display_draw`
  interface the T-Echo, Supreme and Heltec V3 drivers use.
- First test is the XIAO alone: the Wio-SX1262 is removed.

## Non-goals

- Touch (CST816S), the RTC (PCF8563), the microSD slot, battery voltage and backlight dimming.
- Running the display together with the Wio-SX1262 (see Constraints). No change to the existing
  `seeed_xiao_nrf52840_wio` environment.

## Anti-goals

- A radio-less boot that hangs or reboots because no radio answers.
- The PIN rule broken (PIN shown only while Bluetooth is on and no authenticated link exists).
- Display code or libraries leaking into any other environment.

## Constraints

- Seeed's published pins (wiki.seeedstudio.com/seeedstudio_round_display_usage): LCD_CS D1,
  LCD_DC D3, backlight D6 (on only while the board's power switch is ON), touch INT D7, I2C D4/D5,
  SD CS D2, SPI D8 (SCK), D9 (MISO), D10 (MOSI). The LCD reset pin is not documented.
- These collide with the Wio-SX1262 as the firmware drives it (D1 DIO1, D3 BUSY, D2 RESET, D4 CS,
  D5 RXEN). Only the SPI lines can be shared, so the stacked arrangement needs rewiring and is a
  later step, after this one works.
- XIAO D-pin to chip GPIO (to check against the Seeed schematic): D1 = 3, D3 = 29, D6 = 43,
  D8 = 45, D9 = 46, D10 = 47.
- nRF52 core: SPIM0 and SPIM1 are unusable (they serve I2C), so the driver uses SPIM3 like the
  T-Echo. Text is drawn by Adafruit GFX.

## Approaches

1. Display alone first (chosen by the owner by removing the radio). Smallest and reversible.
2. Stacked with rewiring: moves LCD or radio signals to D0, D6 and D7 with cut pins and jumpers.
   Possible, but only worth doing once 1 works.
3. Software sharing of the colliding lines: not workable, they are dedicated chip-select and
   interrupt lines.

## Calls made (the owner can change any)

- Driver: Adafruit GC9A01A on Adafruit GFX (what the other boards use), not Seeed's TFT_eSPI
  fork, which Seeed lists as problematic on the nRF52840. Library versions pinned exactly, as in
  the existing environments. Not yet verified on this core.
- Page layout: same text as the T-Echo page, drawn in the middle of the circle, skipping the
  top and bottom rows and keeping lines short enough that no letters fall in the clipped corners.
- Flag `RNC_DISPLAY_GC9A01`, driver `src/display_gc9a01.cpp`, profile and refresh intervals
  suited to an LCD (fast, no e-paper full-refresh policy).
- Backlight pin driven high at init.

## Left to the builder

- LCD reset wiring (a pin, or tied to the XIAO reset: pass -1 then).
- Confirm the firmware's run mode on this board without a radio (display shows radio off).
- Host unit tests for any new layout code; hardware check by the owner (flash needs approval).

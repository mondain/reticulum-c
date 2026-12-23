# Round Display together with the Wio-SX1262 on a XIAO nRF52840: findings and open questions

Status: investigation notes, 2026-12-04. Nothing here is built. The display alone works (branch
`feat/round-display`, environment `seeed_xiao_nrf52840_round`, bench record in `mcu/README.md`). The question
left open is whether the display and the radio can run at the same time.

## Short answer

- As the boards plug together: no. Two XIAO pins carry different signals on each board (D1 and D3).
- With a few jumper wires: probably yes. The display's chip select and data/command lines are moved to the
  free pins D0 and D6, and the radio stays on the pins it already works on. This needs firmware changes and
  one fact from the bench that is still unknown (see "To find out").

## Pin comparison (XIAO nRF52840, chip GPIO in brackets)

The radio column is this repo's table (`mcu/radio/rnc_boards.c`, bench-verified on the Wio-SX1262 kit). The display
column is Seeed's Round Display pinout (wiki.seeedstudio.com, "seeedstudio_round_display_usage") and Seeed's
`Setup501_Seeed_XIAO_Round_Display.h`.

| Pin | Radio (Wio-SX1262) | Round Display | Verdict |
| --- | --- | --- | --- |
| D1 (3) | DIO1, radio output | LCD chip select, MCU output | hard conflict |
| D3 (29) | BUSY, radio output | LCD data/command, MCU output | hard conflict |
| D2 (28) | RESET, MCU output | microSD chip select | harmless if no card is inserted |
| D4 (4) | NSS (chip select) | I2C SDA, touch and RTC, with pull-ups | probably harmless: stray start/stop edges |
| D5 (5) | RX enable, held high | I2C SCL | harmless |
| D8, D9, D10 (45, 46, 47) | SPI SCK, MISO, MOSI | SPI | shareable with one SPI object and a lock |
| D0 (2) | not used | battery voltage sense | free when the KE switch is open |
| D6 (43) | not used | backlight | free when the KE switch is open |
| D7 (44) | not used | touch interrupt (driven by the touch chip) | free only if the touch chip stays unused |

The display's reset line is not in Seeed's pin tables. Seeed's own setup file uses -1 (tied to the XIAO's reset),
which is what the driver uses, and the screen works.

## The way that looks workable (not tried)

Keep the XIAO and the Wio-SX1262 as they are on the bench today. Connect the display only by jumper wires into its
female socket holes, so its chip select and data/command go to the free pins:

- display 3V3 and GND from the XIAO
- display SCK (D8 socket) from XIAO D8, display MOSI (D10 socket) from XIAO D10
- display LCD chip select (the D1 socket) from XIAO D0, display data/command (the D3 socket) from XIAO D6
- no other wire; the backlight stays always lit with the DIP switches on the numbered side

Firmware changes this would need:

1. Display pins overridable by build flags (chip select on GPIO 2, data/command on GPIO 43 for this wiring).
2. A new environment that has the radio and the display together (extending `seeed_xiao_nrf52840_wio` plus the
   display flag and library), run in a mode that starts the radio.
3. One shared SPI object (SPIM2, which the radio HAL already owns) and a lock around every transaction on both sides.
   The radio has a single place where it uses SPI, `hal_spi` in `mcu/platformio/src/radio_hal.cpp` (lines 44 to 54:
   begin transaction, chip select low, transfer, chip select high, end transaction). The display's draw call would take
   the same lock. A page redraw at 4 MHz is on the order of 100 ms, during which the radio waits; the radio
   receives into its own buffer, so this should be acceptable for a status page, but it would need checking in
   RNode mode.
4. A hardware check with the radio running (RNode or leaf mode) and the page showing live radio state.

Why not a plain plug-on stack: the only ways to separate D1 and D3 on a plugged stack are cutting or bending pins on
one board and soldering to the display board. The jumper layout avoids touching either board.

## What was checked and what was not

Checked on the bench (2026-12-04): the display alone, XIAO with the radio removed, shows the status page and is
readable with nothing cut off. The display's two DIP switches (ON/KE, 1 and 2) were both on the numbered side.

Found in Seeed's documentation: the pin tables above; the KE switch only decides whether A0 and D6 go to the display's
battery sense and backlight; the Round Display uses every XIAO digital pin D0 to D10.

Not found: any Seeed or community statement that the Round Display and a Wio-SX1262 can be combined, or that they
cannot. No Seeed wiki page was reachable for the nRF52840 Wio-SX1262 kit. The one Wio-SX1262 schematic that could be read
appears to be the ESP32-S3 kit's (it names GPIO47 and GPIO48, which do not exist on the nRF52840), so the radio pins
rely on this repo's own bench-verified table, not on that schematic.

Not verified:
- That "both switches on the numbered side" means the KE switch is open (D0 and D6 released). This is an
  interpretation of Seeed's description, not tested; test by checking D0 and D6 for continuity to the display, or by
  watching whether the backlight follows a pin.
- Whether the XIAO nRF52840's bottom pads (for example NFC pins P0.09 and P0.10) are usable as GPIO. They are not
  needed for the plan above.

## To find out before planning

1. How the three boards are physically attached: which board the XIAO plugs into, whether the Wio-SX1262 board has
   its own pin headers or passes the XIAO's pins through, and whether D0 and D6 are reachable on the XIAO while the radio
   is fitted. A photo would settle this. If D0 and D6 cannot be reached, the jumper layout does not work as described.
2. Whether the display must be removable without tools, or jumper wires are acceptable.
3. Which radio mode the combined build should run (RNode, leaf, gateway), since that sets how long the radio can
   wait during a redraw.

## Related

- `docs/superpowers/specs/2026-12-04-round-display-design.md` and `docs/superpowers/plans/2026-12-04-round-display.md`:
  the display-alone design and plan.
- `mcu/platformio/README.md`: the environment's notes, including the DIP switches and the stored-settings warning.
- `mcu/README.md`: the bench record row for the display.

# Round Display status screen on the XIAO nRF52840 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Show the existing status page on the Seeed Round Display (GC9A01, 240 x 240) fitted on a XIAO nRF52840 with the Wio-SX1262 removed.

**Architecture:** A new PlatformIO environment `seeed_xiao_nrf52840_round` builds the existing display task with a new driver, `display_gc9a01.cpp`, behind the unchanged `display_init` / `display_draw` interface. A new `rnc_profile_round` text profile, tested on the host, fits the page inside the circle.

**Tech Stack:** PlatformIO (nordicnrf52 10.10.0, Adafruit nRF52 core), Adafruit GC9A01A on Adafruit GFX, portable C status layout with host tests (`mcu/tests/test_status.c`).

**Spec:** docs/superpowers/specs/2026-12-04-round-display-design.md

## Global Constraints

- Display pins on the XIAO (Seeed's published Round Display pinout; D-pin to chip GPIO to be checked against the Seeed schematic, Task 2 step 1): LCD_CS D1 = GPIO 3, LCD_DC D3 = GPIO 29, backlight D6 = GPIO 43, SPI SCK D8 = 45, MISO D9 = 46, MOSI D10 = 47. The LCD reset pin is not documented.
- SPIM3 for the display, as on the T-Echo (SPIM0 and SPIM1 are unusable in the Adafruit nRF52 core).
- The firmware must run in serial mode with `lora.mode` off while the display is fitted. RNode mode and leaf/gateway modes call `rnc_radio_hal_init`, which sets D1 to D5 as the radio's pins and collides with the display.
- Library versions pinned exactly in `platformio.ini`, like the existing environments.
- Display code and libraries only in the new environment; no change to any existing environment's build flags or libraries.
- No new `.md` files other than this plan and the spec; edit existing docs. No commit-message emoji, no author tagline.

## Review Focus

- The layout must not put text in the clipped corners: no row over 16 columns and no more than 9 rows (Task 1 test).
- The Bluetooth PIN row stays the last row when rows run out, and never appears when the PIN rule says hidden (Task 1 test on the new profile).
- A screen that fails to start must not stop the firmware or the radio-less serial link (Task 2: `display_init` returns false on failure, and the build is checked with the existing task code).
- The board's power switch OFF gives a blank screen and a dark backlight; this is not a firmware fault (Task 3 docs line).
- Previously stored RNode or leaf settings on the board would make the firmware drive the display's pins as radio pins (Task 3 hardware check reads the mode first).
- The other nRF52 and ESP environments still build unchanged (Task 2 step 6).

---

### Task 1: The round text profile

**Files:**
- Modify: `mcu/app/rnc_status.h`, `mcu/app/rnc_status.c:5-6`
- Test: `mcu/tests/test_status.c`

**Interfaces:**
- Produces: `extern const rnc_status_profile rnc_profile_round;` and `#define RNC_PROFILE_ROUND rnc_profile_round`, 16 columns x 9 rows (text size 2, 12 x 16 pixels per cell). Geometry behind the numbers: a 16-column block is 192 px wide; it fits the 240 px circle only for rows between y = 48 and y = 192, which is 9 rows of 16 px.

- [ ] **Step 1: Write the failing test** `test_round_profile` in `mcu/tests/test_status.c`, modelled on `test_epaper_profile` and registered where the others are called. Assertions with `sample()` and `s.ble = RNC_BLE_ADVERTISING`, `s.pin = "246810"`: `n <= 9`; every line `strlen(l[r]) <= 16`; `!strcmp(l[n - 1], "BLE PIN 246810")`; `l[0]` is `"reticulum-c"`. With `s.ble = RNC_BLE_SECURE` and `s.pin` still filled, no line contains `"246810"` or `"PIN"`.
- [ ] **Step 2: Run to verify it fails.** Run: `mcu/tests/mcu_unit.sh .` Expected: build error, `RNC_PROFILE_ROUND` undeclared.
- [ ] **Step 3: Implement** the declaration and macro in `rnc_status.h` beside the epaper ones, and `const rnc_status_profile rnc_profile_round = {16u, 9u};` in `rnc_status.c`.
- [ ] **Step 4: Run to verify it passes.** Run: `mcu/tests/mcu_unit.sh .` Expected: `mcu unit tests passed`.
- [ ] **Step 5: Commit** `app: status profile for the round display`.

---

### Task 2: GC9A01 driver and environment

**Files:**
- Create: `mcu/platformio/src/display_gc9a01.cpp`
- Modify: `mcu/platformio/src/display_mode.h` (the guard and the header comment name the new flag), `mcu/platformio/platformio.ini`

**Interfaces:**
- Consumes: `display_init`, `display_draw`, `display_profile`, `display_min_interval_ms`, `display_pin_interval_ms`, `display_full_interval_ms` (display_mode.h); `RNC_STATUS_MAX_COLS`.
- Produces: environment `seeed_xiao_nrf52840_round`, flag `RNC_DISPLAY_GC9A01`.

- [ ] **Step 1: Settle the facts the spec left open.** Read Seeed's Round Display schematic or the Seeed_Arduino_RoundDisplay source for the LCD reset line, and confirm the XIAO nRF52840 D-pin to GPIO numbers in Global Constraints (the repo already confirms D1 = 3, D3 = 29, D8 to D10 = 45 to 47 from `mcu/radio/rnc_boards.c`). Run `pio pkg show "adafruit/Adafruit GC9A01A"` (via the pinned PlatformIO of `build-platformio.sh`) for the latest version and the constructor taking an `SPIClass *`. Put the pin numbers and any reset result in a comment at the top of the driver.
- [ ] **Step 2: Add the environment** to `platformio.ini` after `seeed_xiao_nrf52840_wio`: `extends = nrf52_base`, `board = seeed_xiao_nrf52840_wio`, the same `extra_scripts` (S140 v7 linker script), `lib_deps` with the exact-pinned `adafruit/Adafruit GC9A01A` and the same Adafruit GFX and BusIO versions as `lilygo_t_echo`, `build_flags` with `-DRNC_DISPLAY_GC9A01`. A comment states the radio must be removed and the firmware kept in serial mode.
- [ ] **Step 3: Implement the driver** in `display_gc9a01.cpp` under `#if defined(RNC_DISPLAY_GC9A01)`:
  - `display_profile = {16u, 9u}`; intervals `1000u, 1000u, 0u` as on the OLED.
  - `bool display_init(void)`: build an `SPIClass(NRF_SPIM3, 46, 45, 47)`, drive pin 43 high (backlight), start the panel at 20 MHz, set rotation 0, black screen, text size 2, white on black, wrap off. Return false if the start fails.
  - `void display_draw(const char lines[][RNC_STATUS_MAX_COLS + 1], unsigned rows, rnc_refresh_action)`: no `fillScreen`; draw each of at most 9 rows at x = 24, y = 48 + 16 * r with opaque text colours (`setTextColor(WHITE, BLACK)`), the line padded with spaces to 16 characters so old text is overwritten without flicker; blank the unused rows the same way.
- [ ] **Step 4: Extend the guard** in `display_mode.h` with `|| defined(RNC_DISPLAY_GC9A01)` and add the new driver file to its header comment.
- [ ] **Step 5: Build the new environment.** Run: `mcu/build-platformio.sh seeed_xiao_nrf52840_round /tmp/claude-1000/s/060019868181/scratchpad/pio-out`. Expected: build succeeds; `size.txt` shows flash and RAM within the board's limits.
- [ ] **Step 6: Build the neighbours.** Run: `mcu/build-platformio.sh seeed_xiao_nrf52840_wio lilygo_t_echo heltec_wifi_lora_32_V3 /tmp/claude-1000/s/060019868181/scratchpad/pio-out`. Expected: all succeed and the `seeed_xiao_nrf52840_wio` flash size equals its pre-change size (`git stash` comparison if unsure).
- [ ] **Step 7: Commit** `firmware: GC9A01 status screen for the XIAO Round Display`.

---

### Task 3: CI, docs and the hardware check

**Files:**
- Modify: `.github/workflows/ci.yml:53` (add the environment to the nrf52 group; not to `release.yml` or `pages.yml`, so it is compile-checked but not released), `mcu/platformio/README.md` (board table, one row), `mcu/README.md` (Bench record row after the check)

- [ ] **Step 1: CI.** Add `seeed_xiao_nrf52840_round` to the `platformio-nrf52` envs in `ci.yml`. Run `python3 tests/test_web_firmware.py` to confirm the web flasher tests still pass (they use `seeed_xiao_nrf52840_wio` fixtures only).
- [ ] **Step 2: Docs.** Add a row to the environment table in `mcu/platformio/README.md` and a paragraph: radio removed, serial mode with `lora.mode` off, the Round Display power switch must be ON, the page layout, and that stacking with the Wio-SX1262 needs rewiring and is not supported.
- [ ] **Step 3: Hardware check (owner approves the flash first).** Flash with the UF2 from the build output (XIAO in bootloader, `/dev/ttyACM0`). Before flashing, confirm with the owner that the board is not storing RNode or leaf settings, or reset the stored configuration; expected result after boot: the page appears (title, version, mode, radio off), nothing is clipped at the circle's edge, and with Bluetooth on and no phone the PIN row shows then hides after pairing.
- [ ] **Step 4: Record the result** as a row in the Bench record of `mcu/README.md` (date, board, firmware, what was shown, result). Record any clipping or flicker found.
- [ ] **Step 5: Commit** `docs: Round Display environment and bench record`.

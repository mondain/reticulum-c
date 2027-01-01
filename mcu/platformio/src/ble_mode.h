// Bluetooth LE transport for the RNode mode (docs/rnode-mode-design.md 6.6): one Nordic UART
// service, device name "RNode XXXX", passkey pairing with the operator's PIN (set ble.pin).
// Bluetooth stays off, and does not advertise, until a PIN is set. A PIN pairs one device and
// allows three attempts (mcu/app/rnc_ble_guard.h). nRF52840 boards use the
// Adafruit Bluefruit stack (ble_nrf.cpp); ESP32 boards use NimBLE-Arduino (ble_esp32.cpp).
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "rnc_mcu_net.h"
#include "rnc_rnode_io.h"
#include "rnc_status.h"

#if defined(ARDUINO_ARCH_NRF52) || defined(NRF52840_XXAA) || defined(ARDUINO_ARCH_ESP32)
#define RNC_HAVE_BLE 1
// Starts the service when a PIN is set; returns true when Bluetooth is on.
bool rnc_ble_start(const rnc_mcu_cfg *cfg);
// Forgets every paired device and the state of the PIN; called when settings without a PIN are
// saved (Bluetooth is not running then). False on a storage error.
bool rnc_ble_forget(void);
// Writes the state of the PIN when it has changed; called often, from the RNode task (the
// Bluetooth callbacks should not wait for the flash).
void rnc_ble_poll(void);
// True while another device can be paired with the PIN: only then is the PIN worth showing.
bool rnc_ble_pairing_open(void);
// The byte transport of the connected central (reads nothing, writes nothing when none).
extern const rnc_rnode_io rnc_ble_io;
// Bytes waiting from the central.
int rnc_ble_available(void);
// OFF until the service has started (a PIN is set), then ADVERTISING, CONNECTED (a central that
// is not yet authenticated) or SECURE (encrypted and authenticated); the screens use it to show
// the PIN only while it is needed.
rnc_ble_state_t rnc_ble_state(void);
#else
#define RNC_HAVE_BLE 0
static inline bool rnc_ble_start(const rnc_mcu_cfg *) { return false; }
static inline bool rnc_ble_forget(void) { return true; }
static inline void rnc_ble_poll(void) {}
static inline bool rnc_ble_pairing_open(void) { return false; }
static inline int rnc_ble_available(void) { return 0; }
static inline rnc_ble_state_t rnc_ble_state(void) { return RNC_BLE_OFF; }
static const rnc_rnode_io rnc_ble_io = {NULL, NULL, NULL}; // never used: no Bluetooth here
#endif

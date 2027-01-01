/* The rules for pairing over Bluetooth with the operator's PIN, in portable C so they can be
 * tested without a Bluetooth stack (the stacks are in mcu/platformio/src/ble_*.cpp).
 *
 * The PIN does not change between attempts, and Bluetooth's passkey entry is only safe for a
 * code that is used once: a failed attempt tells the other side part of the code (up to and
 * including the first wrong bit of its 20), and who listens to a successful pairing can work
 * out all of it. So a PIN
 *   - pairs one device, and
 *   - allows RNC_BLE_GUARD_ATTEMPTS attempts (somebody who does not know it gets through three
 *     in about 1 case of 5000).
 * After that only the paired device can connect, until the operator sets another PIN; that
 * also forgets the device paired with the old one. The count is kept over a restart. */
#ifndef RNC_BLE_GUARD_H
#define RNC_BLE_GUARD_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RNC_BLE_GUARD_ATTEMPTS 3u
#define RNC_BLE_GUARD_BYTES 12u

typedef struct rnc_ble_guard {
  char pin[7];      /* the PIN the rest is about */
  uint8_t attempts; /* started with this PIN */
  uint8_t paired;   /* a device has been paired with this PIN */
  uint8_t current;  /* what the present connection did: 0 no pairing, 1 pairing, 2 refused */
  volatile uint8_t changed; /* the record has to be written; the writer clears it first */
} rnc_ble_guard;

/* Starts from the stored record (NULL, 0: none). Returns 1 when the record is not about this
 * PIN (or missing or damaged): every paired device must then be forgotten, before the new
 * record is stored. */
int rnc_ble_guard_load(rnc_ble_guard *g, const char *pin, const uint8_t *record, size_t size);
void rnc_ble_guard_store(const rnc_ble_guard *g, uint8_t record[RNC_BLE_GUARD_BYTES]);
/* 1 while another device can be paired with the PIN. */
int rnc_ble_guard_open(const rnc_ble_guard *g);
/* A new connection. */
void rnc_ble_guard_connected(rnc_ble_guard *g);
/* A device asks to pair; 0: disconnect it. Without Secure Connections a listener can work out
 * the PIN and the keys, and a device without a keyboard cannot prove that it knows the PIN. */
int rnc_ble_guard_request(const rnc_ble_guard *g, int secure_connections, int has_keyboard);
/* The stack needs the code: 1 to use the PIN (this counts as an attempt), 0 to use a random
 * code that nobody is shown. */
int rnc_ble_guard_begin(rnc_ble_guard *g);
/* The link is encrypted and authenticated (ok), or pairing failed. Returns 1 when the link may
 * be used, 0 to disconnect it. */
int rnc_ble_guard_end(rnc_ble_guard *g, int ok);

#ifdef __cplusplus
}
#endif
#endif

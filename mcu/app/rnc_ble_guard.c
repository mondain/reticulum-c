#include "rnc_ble_guard.h"
#include <string.h>

/* The record: "BG", version, attempts, paired, the six digits, and the exclusive or of these. */
#define VERSION 1u
#define PIN_AT 5u

static uint8_t checksum(const uint8_t *record) {
  uint8_t sum = 0x5Au;
  size_t i;
  for (i = 0; i + 1u < RNC_BLE_GUARD_BYTES; i++)
    sum ^= record[i];
  return sum;
}

int rnc_ble_guard_load(rnc_ble_guard *g, const char *pin, const uint8_t *record, size_t size) {
  memset(g, 0, sizeof(*g));
  if (!pin || strlen(pin) != 6u)
    return 1; /* no PIN: nothing can be paired */
  memcpy(g->pin, pin, 6u);
  if (!record || size != RNC_BLE_GUARD_BYTES || record[0] != 'B' || record[1] != 'G' ||
      record[2] != VERSION || record[RNC_BLE_GUARD_BYTES - 1u] != checksum(record) ||
      memcmp(record + PIN_AT, pin, 6u) != 0)
    return 1;
  g->attempts = record[3];
  g->paired = record[4] != 0;
  return 0;
}

void rnc_ble_guard_store(const rnc_ble_guard *g, uint8_t record[RNC_BLE_GUARD_BYTES]) {
  record[0] = 'B';
  record[1] = 'G';
  record[2] = VERSION;
  record[3] = g->attempts;
  record[4] = g->paired;
  memcpy(record + PIN_AT, g->pin, 6u);
  record[RNC_BLE_GUARD_BYTES - 1u] = checksum(record);
}

int rnc_ble_guard_open(const rnc_ble_guard *g) {
  return g->pin[0] != 0 && !g->paired && g->attempts < RNC_BLE_GUARD_ATTEMPTS;
}

void rnc_ble_guard_connected(rnc_ble_guard *g) { g->current = 0; }

int rnc_ble_guard_request(const rnc_ble_guard *g, int secure_connections, int has_keyboard) {
  return secure_connections && has_keyboard && rnc_ble_guard_open(g);
}

int rnc_ble_guard_begin(rnc_ble_guard *g) {
  if (!rnc_ble_guard_open(g)) {
    g->current = 2;
    return 0;
  }
  g->current = 1;
  g->attempts++; /* now, not when it fails: an attempt that is broken off counts too */
  g->changed = 1;
  return 1;
}

int rnc_ble_guard_end(rnc_ble_guard *g, int ok) {
  if (g->current == 2)
    return 0; /* whoever hit the random code */
  if (ok && g->current == 1) {
    g->paired = 1;
    g->changed = 1;
  }
  g->current = 0;
  return ok != 0;
}

/* Unit test of the Bluetooth pairing rules (mcu/app/rnc_ble_guard.h): a PIN pairs one
 * device, three attempts are allowed, and both survive a restart. No Bluetooth stack.
 * Built in the mcu profile build. */
#include "rnc_ble_guard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                  \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static rnc_ble_guard fresh(void) {
  rnc_ble_guard g;
  CHECK(rnc_ble_guard_load(&g, "246813", NULL, 0) == 1);
  return g;
}

/* what a restart does: the record is written and read back with the PIN in the settings */
static int restart(rnc_ble_guard *g, const char *pin) {
  uint8_t record[RNC_BLE_GUARD_BYTES];
  rnc_ble_guard_store(g, record);
  return rnc_ble_guard_load(g, pin, record, sizeof(record));
}

static void test_success_uses_up_the_pin(void) {
  rnc_ble_guard g = fresh();
  CHECK(rnc_ble_guard_open(&g));
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(rnc_ble_guard_end(&g, 1));
  CHECK(!rnc_ble_guard_open(&g));
  CHECK(!rnc_ble_guard_begin(&g));
  CHECK(!rnc_ble_guard_end(&g, 1)); /* a lucky guess of the random code does not count */
  CHECK(!restart(&g, "246813"));    /* the same PIN: the paired device stays known */
  CHECK(!rnc_ble_guard_open(&g));
}

static void test_attempts_are_limited(void) {
  rnc_ble_guard g = fresh();
  unsigned i;
  for (i = 0; i < RNC_BLE_GUARD_ATTEMPTS; i++) {
    CHECK(rnc_ble_guard_open(&g));
    CHECK(rnc_ble_guard_begin(&g));
    CHECK(!rnc_ble_guard_end(&g, 0));
  }
  CHECK(!rnc_ble_guard_open(&g));
  CHECK(!rnc_ble_guard_begin(&g));
  CHECK(!restart(&g, "246813"));
  CHECK(!rnc_ble_guard_open(&g));
}

/* an attempt that is broken off (no result, or the power goes) has still been used */
static void test_an_attempt_counts_when_it_starts(void) {
  rnc_ble_guard g = fresh();
  unsigned i;
  for (i = 0; i < RNC_BLE_GUARD_ATTEMPTS; i++) {
    CHECK(rnc_ble_guard_begin(&g));
    CHECK(!restart(&g, "246813"));
  }
  CHECK(!rnc_ble_guard_open(&g));
  g = fresh();
  for (i = 0; i < RNC_BLE_GUARD_ATTEMPTS; i++)
    CHECK(rnc_ble_guard_begin(&g));
  CHECK(!rnc_ble_guard_begin(&g));
  CHECK(!rnc_ble_guard_end(&g, 1));
}

static void test_last_attempt_may_succeed(void) {
  rnc_ble_guard g = fresh();
  unsigned i;
  for (i = 1; i < RNC_BLE_GUARD_ATTEMPTS; i++) {
    CHECK(rnc_ble_guard_begin(&g));
    CHECK(!rnc_ble_guard_end(&g, 0));
  }
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(rnc_ble_guard_end(&g, 1));
}

/* a paired device that comes back is encrypted with its stored key: no attempt was made */
static void test_known_device_returns(void) {
  rnc_ble_guard g = fresh();
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(rnc_ble_guard_end(&g, 1));
  rnc_ble_guard_connected(&g);
  CHECK(rnc_ble_guard_end(&g, 1));
  CHECK(!rnc_ble_guard_end(&g, 0));
  CHECK(!rnc_ble_guard_begin(&g)); /* somebody else is refused ... */
  rnc_ble_guard_connected(&g);     /* ... and that does not stick to the next connection */
  CHECK(rnc_ble_guard_end(&g, 1));
}

/* returning is not pairing: it must not use up the PIN or reset the count */
static void test_return_changes_nothing(void) {
  rnc_ble_guard g = fresh();
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(!rnc_ble_guard_end(&g, 0));
  g.changed = 0;
  CHECK(rnc_ble_guard_end(&g, 1));
  CHECK(!g.changed && g.attempts == 1 && !g.paired);
}

static void test_new_pin_starts_over(void) {
  rnc_ble_guard g = fresh();
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(rnc_ble_guard_end(&g, 1));
  CHECK(restart(&g, "975310") == 1); /* 1: the devices paired before are to be forgotten */
  CHECK(rnc_ble_guard_open(&g));
  CHECK(!restart(&g, "975310"));
  CHECK(rnc_ble_guard_open(&g));
}

static void test_bad_records(void) {
  rnc_ble_guard g = fresh();
  uint8_t record[RNC_BLE_GUARD_BYTES], bad[RNC_BLE_GUARD_BYTES];
  size_t i;
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(rnc_ble_guard_end(&g, 1));
  rnc_ble_guard_store(&g, record);
  CHECK(!rnc_ble_guard_load(&g, "246813", record, sizeof(record)));
  CHECK(rnc_ble_guard_load(&g, "246813", record, sizeof(record) - 1) == 1);
  for (i = 0; i < sizeof(record); i++) { /* never "known devices stay" for a damaged record */
    memcpy(bad, record, sizeof(bad));
    bad[i] ^= 0x80u;
    CHECK(rnc_ble_guard_load(&g, "246813", bad, sizeof(bad)) == 1);
  }
  CHECK(rnc_ble_guard_load(&g, "", record, sizeof(record)) == 1); /* no PIN: nothing pairs */
  CHECK(!rnc_ble_guard_open(&g) && !rnc_ble_guard_begin(&g));
}

/* only Secure Connections, and only a device that can type the PIN */
static void test_requests(void) {
  rnc_ble_guard g = fresh();
  CHECK(rnc_ble_guard_request(&g, 1, 1));
  CHECK(!rnc_ble_guard_request(&g, 0, 1));
  CHECK(!rnc_ble_guard_request(&g, 1, 0));
  CHECK(g.attempts == 0); /* a refused request has not seen anything of the PIN */
  CHECK(rnc_ble_guard_begin(&g));
  CHECK(rnc_ble_guard_end(&g, 1));
  CHECK(!rnc_ble_guard_request(&g, 1, 1));
}

/* every change that must survive a restart is flagged for the writer */
static void test_changes_are_flagged(void) {
  rnc_ble_guard g = fresh();
  g.changed = 0;
  CHECK(rnc_ble_guard_begin(&g) && g.changed);
  g.changed = 0;
  CHECK(rnc_ble_guard_end(&g, 1) && g.changed);
  g.changed = 0;
  CHECK(!rnc_ble_guard_begin(&g) && !g.changed); /* refused attempts do not wear the flash */
}

int main(void) {
  test_success_uses_up_the_pin();
  test_attempts_are_limited();
  test_an_attempt_counts_when_it_starts();
  test_last_attempt_may_succeed();
  test_known_device_returns();
  test_return_changes_nothing();
  test_new_pin_starts_over();
  test_bad_records();
  test_requests();
  test_changes_are_flagged();
  puts("test_ble_guard: all checks passed");
  return 0;
}

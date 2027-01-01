// Bluetooth LE Nordic UART transport on ESP32 / ESP32-S3 (NimBLE-Arduino). See ble_mode.h.
// Nothing the host sends is accepted, and nothing is sent, until the link is encrypted and
// authenticated with the operator's PIN. Only LE Secure Connections: the build leaves the older
// pairing out (MYNEWT_VAL_BLE_SM_LEGACY=0 in platformio.ini).
#include "ble_mode.h"

#if RNC_HAVE_BLE && defined(ARDUINO_ARCH_ESP32)
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <esp_random.h>
#include <nvs.h>

#include "rnc_ble_guard.h"

#if MYNEWT_VAL(BLE_SM_LEGACY)
#error "the PIN needs LE Secure Connections: build with -DMYNEWT_VAL_BLE_SM_LEGACY=0"
#endif

#define NUS_SERVICE "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_RX "6E400002-B5A3-F393-E0A9-E50E24DCCA9E" // the central writes here
#define NUS_TX "6E400003-B5A3-F393-E0A9-E50E24DCCA9E" // notifications to the central

static NimBLECharacteristic *g_tx = NULL;
static volatile bool g_on = false; // the service has started
static volatile bool g_connected = false;
static volatile bool g_secure = false; // encrypted and authenticated (the PIN was used)
static uint16_t g_handle = BLE_HS_CONN_HANDLE_NONE;
static rnc_ble_guard g_guard;
static uint8_t g_ring[1024];
static volatile uint16_t g_head = 0, g_tail = 0; // written by the NimBLE task, read by ours
static portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

static void ring_push(const uint8_t *data, size_t size) {
  portENTER_CRITICAL(&g_mux);
  for (size_t i = 0; i < size; i++) {
    uint16_t next = (uint16_t)((g_head + 1u) % sizeof(g_ring));
    if (next == g_tail)
      break; // full: the rest is dropped (the host retries or times out)
    g_ring[g_head] = data[i];
    g_head = next;
  }
  portEXIT_CRITICAL(&g_mux);
}

#define GUARD_NAMESPACE "rnc_ble"
#define GUARD_KEY "state"
// NimBLE-Arduino asks onPassKeyRequest for the code only while its own one has this value.
#define ASK_FOR_THE_CODE 123456u

static size_t guard_read(uint8_t *record, size_t size) {
  Preferences prefs;
  if (!prefs.begin(GUARD_NAMESPACE, true))
    return 0;
  size_t n = prefs.getBytes(GUARD_KEY, record, size);
  prefs.end();
  return n;
}

static bool guard_write(void) {
  uint8_t record[RNC_BLE_GUARD_BYTES];
  Preferences prefs;
  g_guard.changed = 0; // first: a change during the write is written the next time
  rnc_ble_guard_store(&g_guard, record);
  if (!prefs.begin(GUARD_NAMESPACE, false))
    return false;
  size_t n = prefs.putBytes(GUARD_KEY, record, sizeof(record));
  prefs.end();
  return n == sizeof(record);
}

static bool erase_namespace(const char *name) {
  nvs_handle_t handle;
  if (nvs_open(name, NVS_READWRITE, &handle) != ESP_OK)
    return false;
  bool ok = nvs_erase_all(handle) == ESP_OK && nvs_commit(handle) == ESP_OK;
  nvs_close(handle);
  return ok;
}

bool rnc_ble_pairing_open(void) { return g_on && rnc_ble_guard_open(&g_guard); }

void rnc_ble_poll(void) {
  if (g_on && g_guard.changed)
    (void)guard_write();
}

bool rnc_ble_forget(void) {
  bool keys = erase_namespace("nimble_bond"); // NimBLE's own; it is not running now
  return erase_namespace(GUARD_NAMESPACE) && keys;
}

class RxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *characteristic) override {
    if (!g_secure)
      return; // not paired: ignored (the characteristic also requires authentication)
    std::string value = characteristic->getValue();
    ring_push((const uint8_t *)value.data(), value.size());
  }
};

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, ble_gap_conn_desc *desc) override {
    g_connected = true;
    g_secure = false;
    g_handle = desc->conn_handle;
    rnc_ble_guard_connected(&g_guard);
    NimBLEDevice::startSecurity(desc->conn_handle); // ask for pairing at once
  }
  void onDisconnect(NimBLEServer *) override {
    g_connected = false;
    g_secure = false;
    portENTER_CRITICAL(&g_mux);
    g_head = g_tail = 0; // nothing of the old connection is left for the next one
    portEXIT_CRITICAL(&g_mux);
    NimBLEDevice::startAdvertising();
  }
  // The code of a pairing that has begun: the PIN, or a random one that is shown nowhere.
  uint32_t onPassKeyRequest() override {
    if (rnc_ble_guard_begin(&g_guard))
      return (uint32_t)atol(g_guard.pin);
    NimBLEDevice::getServer()->disconnect(g_handle);
    return esp_random() % 1000000u;
  }
  void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
    g_secure = rnc_ble_guard_end(&g_guard, desc->sec_state.encrypted && desc->sec_state.authenticated &&
                                               desc->sec_state.key_size == 16);
    if (!g_secure)
      NimBLEDevice::getServer()->disconnect(desc->conn_handle);
  }
};

static int ble_read(void *, uint8_t *buffer, size_t capacity) {
  size_t n = 0;
  portENTER_CRITICAL(&g_mux);
  while (n < capacity && g_tail != g_head) {
    buffer[n++] = g_ring[g_tail];
    g_tail = (uint16_t)((g_tail + 1u) % sizeof(g_ring));
  }
  portEXIT_CRITICAL(&g_mux);
  return (int)n;
}

// Notifications are limited by the negotiated MTU; larger writes go out in chunks.
static int ble_write(void *, const uint8_t *data, size_t size) {
  size_t done = 0;
  if (!g_tx || !g_connected || !g_secure)
    return 0;
  size_t chunk = NimBLEDevice::getMTU() > 23 ? (size_t)(NimBLEDevice::getMTU() - 3) : 20u;
  while (done < size && g_connected) {
    size_t n = size - done < chunk ? size - done : chunk;
    g_tx->setValue(data + done, n);
    g_tx->notify(); // NimBLE-Arduino 1.4 returns nothing; a lost link ends the loop below
    done += n;
    delay(2); // give the stack time to send before the next chunk
  }
  return (int)done;
}

const rnc_rnode_io rnc_ble_io = {ble_read, ble_write, NULL};

int rnc_ble_available(void) {
  int n;
  if (!g_connected || !g_secure)
    return 0;
  portENTER_CRITICAL(&g_mux);
  n = (int)((g_head + sizeof(g_ring) - g_tail) % sizeof(g_ring));
  portEXIT_CRITICAL(&g_mux);
  return n;
}

rnc_ble_state_t rnc_ble_state(void) {
  if (!g_on)
    return RNC_BLE_OFF;
  if (!g_connected)
    return RNC_BLE_ADVERTISING;
  return g_secure ? RNC_BLE_SECURE : RNC_BLE_CONNECTED;
}

bool rnc_ble_start(const rnc_mcu_cfg *cfg) {
  char name[16];
  if (!rnc_mcu_cfg_ble_ready(cfg))
    return false; // no PIN: Bluetooth stays off
  snprintf(name, sizeof(name), "RNode %04X", (unsigned)((ESP.getEfuseMac() >> 32) & 0xFFFFu));
  NimBLEDevice::init(name);
  NimBLEDevice::setMTU(247);
  NimBLEDevice::setSecurityAuth(true, true, true);              // bonding, MITM, secure connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);      // the PIN is the operator's, shown elsewhere
  NimBLEDevice::setSecurityPasskey(ASK_FOR_THE_CODE);
  uint8_t record[RNC_BLE_GUARD_BYTES];
  if (rnc_ble_guard_load(&g_guard, cfg->ble_pin, record, guard_read(record, sizeof(record))))
    NimBLEDevice::deleteAllBonds(); // another PIN, or older firmware: everybody pairs again
  if (!guard_write()) {             // attempts could not be counted over a restart
    NimBLEDevice::deinit(true);
    return false;
  }
  NimBLEServer *server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  NimBLEService *service = server->createService(NUS_SERVICE);
  g_tx = service->createCharacteristic(NUS_TX, NIMBLE_PROPERTY::NOTIFY);
  NimBLECharacteristic *rx = service->createCharacteristic(
      NUS_RX, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC |
                  NIMBLE_PROPERTY::WRITE_AUTHEN);
  rx->setCallbacks(new RxCallbacks());
  service->start();
  NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
  advertising->addServiceUUID(NUS_SERVICE);
  advertising->setScanResponse(true);
  advertising->start();
  g_on = true;
  return true;
}
#endif

// Bluetooth LE Nordic UART transport on nRF52840 (Adafruit Bluefruit stack, the SoftDevice that
// the Adafruit bootloader keeps in place). See ble_mode.h.
#include "ble_mode.h"

#if RNC_HAVE_BLE && (defined(ARDUINO_ARCH_NRF52) || defined(NRF52840_XXAA))
#include <Arduino.h>
#include <InternalFileSystem.h>
#include <bluefruit.h>
#include <utility/bonding.h>

#include "rnc_ble_guard.h"

// BLEUart creates its characteristics open (its source says "TODO enable encryption"), so a
// PIN would protect nothing. This copy of its begin() asks for a link encrypted with a key from
// LE Secure Connections, authenticated (MITM, here the PIN), before the characteristics can be used: the CCCD write
// (turning notifications on) takes the TX characteristic's read permission, and the RX
// characteristic can only be written when paired.
class RncUart : public BLEUart {
public:
  err_t begin(void) {
    err_t r;
    _rx_fifo = new Adafruit_FIFO(1);
    _rx_fifo->begin(_rx_fifo_depth);
    r = BLEService::begin();
    if (r != ERROR_NONE)
      return r;
    uint16_t max_mtu = Bluefruit.getMaxMtu(BLE_GAP_ROLE_PERIPH);
    _txd.setProperties(CHR_PROPS_NOTIFY);
    _txd.setPermission(SECMODE_ENC_WITH_LESC_MITM, SECMODE_NO_ACCESS);
    _txd.setMaxLen(max_mtu);
    _txd.setUserDescriptor("TXD");
    r = _txd.begin();
    if (r != ERROR_NONE)
      return r;
    _rxd.setProperties(CHR_PROPS_WRITE | CHR_PROPS_WRITE_WO_RESP);
    _rxd.setWriteCallback(BLEUart::bleuart_rxd_cb, true);
    _rxd.setPermission(SECMODE_NO_ACCESS, SECMODE_ENC_WITH_LESC_MITM);
    _rxd.setMaxLen(max_mtu);
    _rxd.setUserDescriptor("RXD");
    return _rxd.begin();
  }
};
static RncUart g_uart;
static bool g_on = false; // the service has started

#define GUARD_FILE "/rnc_ble_state"
#define GUARD_TEMP "/rnc_ble_state.tmp"
static rnc_ble_guard g_guard;

static size_t guard_read(uint8_t *record, size_t size) {
  Adafruit_LittleFS_Namespace::File file(InternalFS);
  if (!file.open(GUARD_FILE, Adafruit_LittleFS_Namespace::FILE_O_READ))
    return 0;
  int n = file.read(record, (uint16_t)size);
  file.close();
  return n > 0 ? (size_t)n : 0;
}

// Renamed over the old one (atomic in LittleFS): a power cut leaves one of the two.
static bool guard_write(void) {
  uint8_t record[RNC_BLE_GUARD_BYTES];
  g_guard.changed = 0; // first: a change during the write is written the next time
  rnc_ble_guard_store(&g_guard, record);
  InternalFS.remove(GUARD_TEMP);
  Adafruit_LittleFS_Namespace::File file(InternalFS);
  if (!file.open(GUARD_TEMP, Adafruit_LittleFS_Namespace::FILE_O_WRITE))
    return false;
  size_t written = file.write(record, sizeof(record));
  file.close();
  return written == sizeof(record) && InternalFS.rename(GUARD_TEMP, GUARD_FILE);
}

// The code of the next pairing: the PIN, or (NULL) a random one that is shown nowhere. Set only
// between pairings; the SoftDevice may still be using the code during one.
static void set_code(void) {
  ble_opt_t opt;
  memset(&opt, 0, sizeof(opt));
  opt.gap_opt.passkey.p_passkey = rnc_ble_guard_open(&g_guard) ? (const uint8_t *)g_guard.pin : NULL;
  (void)sd_ble_opt_set(BLE_GAP_OPT_PASSKEY, &opt);
}

// In the library's callback task, after it has stored the keys of that pairing.
static void drop_pairing(uint16_t handle) {
  BLEConnection *connection = Bluefruit.Connection(handle);
  if (connection) {
    connection->removeBondKey();
    connection->disconnect();
  }
}

// Runs in the Bluetooth task, after the library has handled the event.
static void on_event(ble_evt_t *evt) {
  const ble_gap_evt_t *gap = &evt->evt.gap_evt;
  switch (evt->header.evt_id) {
  case BLE_GAP_EVT_CONNECTED:
    rnc_ble_guard_connected(&g_guard);
    set_code();
    break;
  case BLE_GAP_EVT_SEC_PARAMS_REQUEST: {
    // The library has already accepted the request; a disconnect now comes before anything that
    // depends on the PIN is sent, because that waits for the user to type it.
    const ble_gap_sec_params_t *peer = &gap->params.sec_params_request.peer_params;
    bool keyboard = peer->io_caps == BLE_GAP_IO_CAPS_KEYBOARD_ONLY ||
                    peer->io_caps == BLE_GAP_IO_CAPS_KEYBOARD_DISPLAY;
    if (!rnc_ble_guard_request(&g_guard, peer->lesc, keyboard))
      (void)sd_ble_gap_disconnect(gap->conn_handle, BLE_HCI_AUTHENTICATION_FAILURE);
    break;
  }
  case BLE_GAP_EVT_PASSKEY_DISPLAY:
    if (!rnc_ble_guard_begin(&g_guard))
      (void)sd_ble_gap_disconnect(gap->conn_handle, BLE_HCI_AUTHENTICATION_FAILURE);
    break;
  case BLE_GAP_EVT_AUTH_STATUS: {
    const ble_gap_evt_auth_status_t *status = &gap->params.auth_status;
    bool stored = status->auth_status == BLE_GAP_SEC_STATUS_SUCCESS;
    bool usable = rnc_ble_guard_end(&g_guard, stored && status->lesc && status->sm1_levels.lv4);
    set_code();
    if (!usable && stored)
      ada_callback(NULL, 0, drop_pairing, gap->conn_handle);
    else if (!usable)
      (void)sd_ble_gap_disconnect(gap->conn_handle, BLE_HCI_AUTHENTICATION_FAILURE);
    break;
  }
  default:
    break;
  }
}

bool rnc_ble_pairing_open(void) { return g_on && rnc_ble_guard_open(&g_guard); }

void rnc_ble_poll(void) {
  if (g_on && g_guard.changed)
    (void)guard_write();
}

bool rnc_ble_forget(void) {
  bond_clear_prph();
  InternalFS.remove(GUARD_FILE);
  return !InternalFS.exists(GUARD_FILE);
}

static int ble_read(void *, uint8_t *buffer, size_t capacity) {
  int n;
  if (!Bluefruit.connected())
    return 0;
  n = g_uart.available();
  if (n <= 0)
    return 0;
  if ((size_t)n > capacity)
    n = (int)capacity;
  return g_uart.read(buffer, (size_t)n);
}

// Takes what the central can receive; the rest is dropped and counted by the module.
static int ble_write(void *, const uint8_t *data, size_t size) {
  if (rnc_ble_state() != RNC_BLE_SECURE || !g_uart.notifyEnabled())
    return 0;
  return (int)g_uart.write(data, size);
}

const rnc_rnode_io rnc_ble_io = {ble_read, ble_write, NULL};

int rnc_ble_available(void) { return Bluefruit.connected() ? g_uart.available() : 0; }

rnc_ble_state_t rnc_ble_state(void) {
  if (!g_on)
    return RNC_BLE_OFF;
  if (!Bluefruit.connected())
    return RNC_BLE_ADVERTISING;
  BLEConnection *connection = Bluefruit.Connection(Bluefruit.connHandle());
  return connection && connection->getSecureMode().lv >= 4 ? RNC_BLE_SECURE : RNC_BLE_CONNECTED;
}

bool rnc_ble_start(const rnc_mcu_cfg *cfg) {
  char name[16];
  if (!rnc_mcu_cfg_ble_ready(cfg))
    return false; // no PIN: Bluetooth stays off
  Bluefruit.autoConnLed(false);
  Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);
  if (!Bluefruit.begin())
    return false;
  snprintf(name, sizeof(name), "RNode %04X", (unsigned)(NRF_FICR->DEVICEADDR[0] & 0xFFFFu));
  Bluefruit.setName(name);
  uint8_t record[RNC_BLE_GUARD_BYTES];
  if (rnc_ble_guard_load(&g_guard, cfg->ble_pin, record, guard_read(record, sizeof(record))))
    bond_clear_prph(); // another PIN, or older firmware: whoever was paired has to pair again
  if (!guard_write())
    return false; // attempts could not be counted over a restart: Bluetooth stays off
  // This device displays the code (the operator's PIN), the central types it. Not the library's
  // setPIN: that turns LE Secure Connections off, and then a listener can work out the PIN.
  Bluefruit.Security.setMITM(true);
  Bluefruit.Security.setIOCaps(true, false, false);
  set_code();
  Bluefruit.setEventCallback(on_event);
  if (g_uart.begin() != ERROR_NONE)
    return false;
  Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
  Bluefruit.Advertising.addTxPower();
  Bluefruit.Advertising.addService(g_uart);
  Bluefruit.ScanResponse.addName();
  Bluefruit.Advertising.restartOnDisconnect(true);
  Bluefruit.Advertising.setInterval(32, 244); // units of 0.625 ms
  Bluefruit.Advertising.setFastTimeout(30);
  Bluefruit.Advertising.start(0); // advertise until connected, again after a disconnect
  g_on = true;
  return true;
}
#endif

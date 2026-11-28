#ifndef RNC_HOST_BLE_H
#define RNC_HOST_BLE_H
/* An RNode over Bluetooth LE (the Nordic UART service), through BlueZ on the D-Bus system bus. The link is set up on a
 * thread of its own and then handed over as one stream socket: what is written to it goes to the radio, in pieces the
 * link can carry, and what the radio notifies can be read from it. Closing the socket ends the link. */
typedef struct rnc_ble_link rnc_ble_link;

/* `target`: "" for any paired device called "RNode ...", an address "AA:BB:CC:DD:EE:FF", or a device name. Only
 * paired devices are used; pair with bluetoothctl first. NULL when no thread could be started. */
rnc_ble_link *rnc_ble_open(const char *target);
/* 0 while connecting; 1 with the stream in *fd (once: the caller owns it); -1 with the reason in `why`. */
int rnc_ble_poll(rnc_ble_link *link, int *fd, char *why, unsigned why_size);
/* Gives up the link's record. A connection still being made is abandoned; one handed over lives as long as its
 * socket. */
void rnc_ble_release(rnc_ble_link *link);
#endif

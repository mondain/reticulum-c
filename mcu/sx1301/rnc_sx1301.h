#ifndef RNC_SX1301_H
#define RNC_SX1301_H
/*
 * An rnc_modem (mcu/radio/rnc_modem.h) on a Semtech SX1301 concentrator with SX1257 radios,
 * driven through Semtech's libloragw (lora_gateway 5.0.1, commit a955619), on Linux. Written
 * for the N3204S card in the Bobcat Miner 300 G280 (US915); other cards need their own GPIO
 * lines, RSSI offset and gain table.
 *
 * As in mcu/sx1302, the concentrator is a single-channel RNode-style radio: radio 0 sits
 * `if_offset_hz` below the configured frequency and only the "LoRa standard" IF chain (IF 8)
 * is enabled, with the exact bandwidth (125, 250 or 500 kHz) and spreading factor (7 to 12)
 * of the setting. Private sync word (0x12), CRC on, explicit header, standard IQ.
 *
 * To know:
 *   - Radio 1 supplies the concentrator's clock, so it is enabled too, without transmit. With
 *     it off the card starts normally but receives nothing.
 *   - libloragw opens the SPI device it was compiled for (SPI_DEV_PATH in
 *     loragw_spi.native.c); it cannot be given at run time.
 *   - carrier(): no preamble or header detection, so always a free channel: CSMA becomes a
 *     random backoff. rssi() and CAD are not supported (-1). It cannot hear while it sends.
 *   - init() blocks for about three seconds (calibration). A setting that changes only the
 *     coding rate or preamble does not restart the card. standby() does not stop it; sleep()
 *     does, and turns its power off.
 *   - After a failed start init() returns -16, without touching the card, for 5 s, doubling up
 *     to 60 s. Every start turns the card's power off and on.
 *   - Transmit power is the highest entry of the factory gain table at or below the request.
 */
#include "rnc_modem.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rnc_sx1301_config {
  const char *gpiochip; /* default "/dev/gpiochip3" */
  /* GPIO line offsets on gpiochip (not sysfs numbers). Bobcat 300 G280: 7, 8. */
  unsigned power_line, reset_line;
  int no_reset;         /* nonzero: the caller powers and resets the card */
  int32_t if_offset_hz; /* IF of the channel; 300000 fits every bandwidth */
  float rssi_offset;    /* board RSSI correction; Bobcat 300 G280: -166.0 */
  int verbose;
} rnc_sx1301_config;

typedef struct rnc_sx1301 {
  rnc_modem modem; /* first, so an rnc_sx1301 * is an rnc_modem * */
  rnc_sx1301_config cfg;
  uint64_t (*now_us)(void); /* monotonic; replaced by the tests */
  int gpio_fd;              /* the GPIO line request, held open so the lines stay driven */
  int started;
  rnc_lora_params running;  /* the setting the card was started with */
  unsigned failed_starts;   /* in a row */
  uint64_t retry_at_us;     /* no start before this, when failed_starts is not 0 */
  uint32_t last_counter;    /* the card's microsecond counter at the last health check */
  int have_counter;
  /* received frames not yet handed out */
  struct {
    uint8_t data[256];
    uint16_t size;
    uint8_t crc_ok;
    int16_t rssi, snr_q;
  } rxq[16];
  unsigned rx_head, rx_count;
  uint64_t last_fetch_us;
  /* transmission in flight */
  uint64_t tx_start_us, tx_toa_us;
  int tx_active;
  unsigned failed_sends; /* in a row */
  uint32_t fetch_errors, tx_errors;
} rnc_sx1301;

/* Prepares the modem; touches no hardware. */
void rnc_sx1301_init(rnc_sx1301 *d, const rnc_sx1301_config *cfg);
/* Stops the card, turns its power off and releases the GPIO lines. */
void rnc_sx1301_close(rnc_sx1301 *d);
/* Drops received frames still waiting in the card and in the local queue. */
void rnc_sx1301_flush(rnc_sx1301 *d);
/* Whether the card still answers, its clock runs and its last transmissions ended: 0 good (or not started), -1 failed. After
 * -1 the card counts as stopped, so the next init starts it again. Call it about once a second,
 * never twice within a few microseconds: the card's counter must have moved. */
int rnc_sx1301_health(rnc_sx1301 *d);

#ifdef __cplusplus
}
#endif
#endif

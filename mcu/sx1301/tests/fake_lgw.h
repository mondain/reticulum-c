/* Test double for Semtech's SX1301 libloragw (lora_gateway 5.0.1): records what the driver configures and
 * sends, delivers injected frames, and can be told to fail. Only the calls rnc_sx1301.c makes. */
#ifndef FAKE_LGW_H
#define FAKE_LGW_H
#include "loragw_hal.h"

typedef struct fake_lgw_state {
  int starts, stops, sends, config_calls;
  int start_fails;     /* the next N lgw_start calls fail */
  int version;         /* what the version register reads; 103 on the chip */
  int counter_stuck;   /* nonzero: the card's microsecond counter stands still */
  int gps_en;          /* set by lgw_start, as the library does: the counter then shows the last GPS pulse only */
  uint32_t counter;
  int started;         /* the library refuses every setconf call while the card runs */
  int tx_stuck;        /* nonzero: a transmission never ends */
  int tx_busy_polls;   /* lgw_status says "emitting" this many more times */
  struct lgw_conf_board_s board;
  struct lgw_conf_rxrf_s rf[LGW_RF_CHAIN_NB];
  struct lgw_conf_rxif_s chain[LGW_IF_CHAIN_NB];
  struct lgw_tx_gain_lut_s lut;
  struct lgw_pkt_tx_s tx[8];
  struct lgw_pkt_rx_s inject[8];
  int inject_count;
} fake_lgw_state;
extern fake_lgw_state fake;
/* when set, called with "start", "send" or "reg" before the call does its work */
extern void (*fake_event)(const char *what);
void fake_reset(void);
#endif

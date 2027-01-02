/* SX1301/SX1257 concentrator as an rnc_modem; see rnc_sx1301.h. Linux, libloragw 5.0.1. */
#define _GNU_SOURCE
#include "rnc_sx1301.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "loragw_hal.h"
#include "loragw_reg.h"

#define STANDARD_IF 8u /* the "LoRa standard" IF chain */
#define CHIP_VERSION 103
#define CLOCK_RADIO_STEP_HZ 700000u /* radio 1 above radio 0, as in the factory settings */
#define FETCH_INTERVAL_US 3000u
#define TX_SLACK_US 1000000u /* poll_tx gives up this long after the expected end */
#define FAILED_SENDS_MAX 3u /* in a row: the card counts as failed */
#define RETRY_FIRST_S 5u
#define RETRY_MAX_S 60u
#define RXQ_N (sizeof(((rnc_sx1301 *)0)->rxq) / sizeof(((rnc_sx1301 *)0)->rxq[0]))

/* Factory gain table of the N3204S US915 card. Left out: 11 dBm, whose gains equal those of
 * 13, and 24, which has more gain than 26. */
static const struct {
  int8_t dbm;
  uint8_t pa, mix, dig;
} GAIN[] = {{-6, 0, 10, 0}, {-3, 0, 12, 0}, {0, 1, 8, 0},   {3, 1, 10, 0},  {6, 1, 12, 0},
            {10, 2, 9, 0},  {12, 2, 11, 1}, {13, 2, 11, 0}, {14, 2, 12, 1}, {16, 2, 14, 1},
            {20, 3, 10, 1}, {23, 3, 11, 1}, {25, 3, 12, 0}, {26, 3, 14, 0}};
#define GAIN_N (sizeof(GAIN) / sizeof(GAIN[0]))

static uint64_t mono_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_ms(unsigned ms) {
  struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
}

static uint8_t bw_code(uint32_t bw_hz) {
  switch (bw_hz) {
  case 125000u: return BW_125KHZ;
  case 250000u: return BW_250KHZ;
  case 500000u: return BW_500KHZ;
  default: return BW_UNDEFINED;
  }
}

/* this library's spreading factors are a bit mask, not the number */
static uint32_t sf_code(uint8_t sf) {
  switch (sf) {
  case 7: return DR_LORA_SF7;
  case 8: return DR_LORA_SF8;
  case 9: return DR_LORA_SF9;
  case 10: return DR_LORA_SF10;
  case 11: return DR_LORA_SF11;
  case 12: return DR_LORA_SF12;
  default: return DR_UNDEFINED;
  }
}

/* ---- power and reset, on the GPIO character device ------------------------------------ */

enum { L_POWER = 0, L_RESET = 1 };

/* drives the power line, and the reset line too unless `reset` is negative: then it is an input */
static int gpio_drive(rnc_sx1301 *d, int power, int reset) {
  struct gpio_v2_line_config c;
  memset(&c, 0, sizeof(c));
  c.flags = GPIO_V2_LINE_FLAG_OUTPUT;
  c.num_attrs = 1;
  c.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
  c.attrs[0].attr.values = (power ? 1ull << L_POWER : 0u) | (reset > 0 ? 1ull << L_RESET : 0u);
  c.attrs[0].mask = 1ull << L_POWER;
  if (reset >= 0) {
    c.attrs[0].mask |= 1ull << L_RESET;
  } else {
    c.attrs[1].attr.id = GPIO_V2_LINE_ATTR_ID_FLAGS;
    c.attrs[1].attr.flags = GPIO_V2_LINE_FLAG_INPUT;
    c.attrs[1].mask = 1ull << L_RESET;
    c.num_attrs = 2;
  }
  return ioctl(d->gpio_fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &c);
}

static int gpio_open(rnc_sx1301 *d) {
  struct gpio_v2_line_request req;
  int chip;
  if (d->gpio_fd >= 0)
    return 0;
  chip = open(d->cfg.gpiochip, O_RDWR | O_CLOEXEC);
  if (chip < 0) {
    fprintf(stderr, "sx1301: %s: %s\n", d->cfg.gpiochip, strerror(errno));
    return -1;
  }
  memset(&req, 0, sizeof(req));
  req.offsets[L_POWER] = d->cfg.power_line;
  req.offsets[L_RESET] = d->cfg.reset_line;
  req.num_lines = 2;
  req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT; /* both low: power off */
  snprintf(req.consumer, sizeof(req.consumer), "rnc-sx1301");
  if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
    fprintf(stderr, "sx1301: GPIO lines %u/%u on %s: %s\n", d->cfg.power_line, d->cfg.reset_line,
            d->cfg.gpiochip, strerror(errno));
    close(chip);
    return -1;
  }
  close(chip);
  d->gpio_fd = req.fd;
  return 0;
}

static int board_reset(rnc_sx1301 *d) {
  if (d->cfg.no_reset)
    return 0;
  if (gpio_open(d) != 0)
    return -1;
  /* the factory sequence, after turning the power off so that a hung card recovers too */
  if (gpio_drive(d, 0, 0) || (sleep_ms(100), 0) || gpio_drive(d, 1, 0) || (sleep_ms(100), 0) ||
      gpio_drive(d, 1, 1) || (sleep_ms(100), 0) || gpio_drive(d, 1, 0) || (sleep_ms(100), 0) ||
      gpio_drive(d, 1, -1)) {
    fprintf(stderr, "sx1301: GPIO write: %s\n", strerror(errno));
    return -1;
  }
  sleep_ms(100);
  return 0;
}

/* ---- concentrator -------------------------------------------------------------------- */

static void forget_frames(rnc_sx1301 *d) {
  d->rx_head = d->rx_count = 0;
  d->tx_active = 0;
}

static void stop(rnc_sx1301 *d) {
  if (d->started)
    lgw_stop();
  d->started = 0;
  d->have_counter = 0;
  d->failed_sends = 0;
  forget_frames(d);
}

static int check(rnc_modem *m, const rnc_lora_params *p) {
  (void)m;
  if (!p || bw_code(p->bw_hz) == BW_UNDEFINED)
    return -2;
  if (sf_code(p->sf) == DR_UNDEFINED)
    return -3;
  if (p->cr < 5u || p->cr > 8u)
    return -4;
  if (p->txp_dbm < GAIN[0].dbm || p->txp_dbm > GAIN[GAIN_N - 1u].dbm)
    return -5;
  if (p->freq_hz < 862000000u || p->freq_hz > 1020000000u)
    return -6; /* the SX1257's range; the regional plan is the operator's responsibility */
  return 0;
}

/* the highest entry at or below the request, which check() has accepted */
static struct lgw_tx_gain_s gain_for(int8_t dbm) {
  struct lgw_tx_gain_s g;
  size_t i = GAIN_N - 1u;
  while (i > 0u && GAIN[i].dbm > dbm)
    i--;
  memset(&g, 0, sizeof(g));
  g.rf_power = GAIN[i].dbm;
  g.pa_gain = GAIN[i].pa;
  g.mix_gain = GAIN[i].mix;
  g.dig_gain = GAIN[i].dig;
  g.dac_gain = 3; /* the only value the library takes */
  return g;
}

static int start(rnc_sx1301 *d, const rnc_lora_params *p) {
  struct lgw_conf_board_s board;
  struct lgw_conf_rxrf_s rf;
  struct lgw_conf_rxif_s ifc;
  struct lgw_tx_gain_lut_s lut;
  uint8_t i;

  stop(d);
  if (board_reset(d) != 0)
    return -10;

  memset(&board, 0, sizeof(board));
  board.lorawan_public = false; /* private sync word 0x12, as an RNode */
  board.clksrc = 1;
  if (lgw_board_setconf(board) != LGW_HAL_SUCCESS)
    return -11;

  memset(&rf, 0, sizeof(rf));
  rf.enable = true;
  rf.freq_hz = (uint32_t)((int64_t)p->freq_hz - d->cfg.if_offset_hz);
  rf.rssi_offset = d->cfg.rssi_offset;
  rf.type = LGW_RADIO_TYPE_SX1257;
  rf.tx_enable = true;
  if (lgw_rxrf_setconf(0, rf) != LGW_HAL_SUCCESS)
    return -12;
  rf.freq_hz += CLOCK_RADIO_STEP_HZ;
  rf.tx_enable = false;
  if (lgw_rxrf_setconf(1, rf) != LGW_HAL_SUCCESS)
    return -12;

  for (i = 0; i < LGW_IF_CHAIN_NB; i++) {
    memset(&ifc, 0, sizeof(ifc));
    if (i == STANDARD_IF) {
      ifc.enable = true;
      ifc.rf_chain = 0;
      ifc.freq_hz = d->cfg.if_offset_hz;
      ifc.bandwidth = bw_code(p->bw_hz);
      ifc.datarate = sf_code(p->sf);
    }
    if (lgw_rxif_setconf(i, ifc) != LGW_HAL_SUCCESS)
      return -13;
  }

  memset(&lut, 0, sizeof(lut));
  lut.lut[0] = gain_for(p->txp_dbm);
  lut.size = 1;
  if (lgw_txgain_setconf(&lut) != LGW_HAL_SUCCESS)
    return -14;
  if (lut.lut[0].rf_power != p->txp_dbm)
    fprintf(stderr, "sx1301: %d dBm requested, using %d dBm (the next lower entry of the gain table)\n", p->txp_dbm,
            lut.lut[0].rf_power);

  if (d->cfg.verbose)
    fprintf(stderr, "sx1301: starting concentrator, %u Hz, bw %u, sf %u, %d dBm\n", (unsigned)p->freq_hz,
            (unsigned)p->bw_hz, p->sf, lut.lut[0].rf_power);
  if (lgw_start() != LGW_HAL_SUCCESS) {
    /* a start that failed half way leaves the SPI device open, and another start would close its handle twice */
    lgw_stop();
    fprintf(stderr, "sx1301: lgw_start failed (SPI device of the library build? GPIO lines? card power?)\n");
    return -15;
  }
  /* the library leaves the card's counter in GPS mode, where it moves only on a GPS pulse: rnc_sx1301_health needs
   * it running */
  (void)lgw_reg_w(LGW_GPS_EN, 0);
  d->started = 1;
  d->running = *p;
  return 0;
}

static int op_init(rnc_modem *m, const rnc_lora_params *p) {
  rnc_sx1301 *d = (rnc_sx1301 *)m;
  unsigned wait_s = RETRY_FIRST_S, n;
  int r = check(m, p);
  if (r != 0)
    return r;
  /* the coding rate and preamble are transmit settings only: no restart for them */
  if (d->started && d->running.freq_hz == p->freq_hz && d->running.bw_hz == p->bw_hz &&
      d->running.sf == p->sf && d->running.txp_dbm == p->txp_dbm) {
    d->running = *p;
    rnc_sx1301_flush(d);
    return 0;
  }
  /* the host asks again about once a second, and every attempt blocks for seconds */
  if (d->failed_starts && d->now_us() < d->retry_at_us)
    return -16;
  r = start(d, p);
  if (r == 0) {
    d->failed_starts = 0;
    return 0;
  }
  for (n = 0; n < d->failed_starts && wait_s < RETRY_MAX_S; n++)
    wait_s *= 2u;
  if (wait_s > RETRY_MAX_S)
    wait_s = RETRY_MAX_S;
  d->failed_starts++;
  d->retry_at_us = d->now_us() + (uint64_t)wait_s * 1000000u;
  fprintf(stderr, "sx1301: start failed (%d), next attempt in %u s\n", r, wait_s);
  return r;
}

static int op_start_rx(rnc_modem *m) {
  /* the concentrator receives whenever it runs and does not send */
  return ((rnc_sx1301 *)m)->started ? 0 : -1;
}

static void fetch(rnc_sx1301 *d) {
  struct lgw_pkt_rx_s pkts[8];
  int n, i;
  uint64_t now = d->now_us();
  if (now - d->last_fetch_us < FETCH_INTERVAL_US)
    return;
  d->last_fetch_us = now;
  n = lgw_receive(8, pkts);
  if (n < 0) {
    d->fetch_errors++;
    return;
  }
  for (i = 0; i < n; i++) {
    const struct lgw_pkt_rx_s *k = &pkts[i];
    unsigned slot;
    if (k->modulation != MOD_LORA || k->size == 0u || k->size > 255u)
      continue;
    if (d->rx_count >= RXQ_N) {
      d->rx_head = (d->rx_head + 1u) % (unsigned)RXQ_N;
      d->rx_count--; /* oldest frame dropped */
    }
    slot = (d->rx_head + d->rx_count) % (unsigned)RXQ_N;
    memcpy(d->rxq[slot].data, k->payload, k->size);
    d->rxq[slot].size = k->size;
    d->rxq[slot].crc_ok = k->status == STAT_CRC_OK;
    d->rxq[slot].rssi = (int16_t)(k->rssi < 0 ? k->rssi - 0.5f : k->rssi + 0.5f);
    d->rxq[slot].snr_q = (int16_t)(k->snr * 4.0f);
    d->rx_count++;
  }
}

static int op_poll_rx(rnc_modem *m, uint8_t *buf, size_t capacity, rnc_modem_rx_info *info) {
  rnc_sx1301 *d = (rnc_sx1301 *)m;
  unsigned slot;
  if (!d->started)
    return 0;
  if (!d->rx_count)
    fetch(d);
  if (!d->rx_count)
    return 0;
  slot = d->rx_head;
  d->rx_head = (d->rx_head + 1u) % (unsigned)RXQ_N;
  d->rx_count--;
  if (!d->rxq[slot].crc_ok || d->rxq[slot].size > capacity)
    return -1; /* bad CRC, or no CRC at all: an RNode always sends one */
  memcpy(buf, d->rxq[slot].data, d->rxq[slot].size);
  if (info) {
    info->rssi_dbm = d->rxq[slot].rssi;
    info->snr_quarter_db = d->rxq[slot].snr_q;
  }
  return d->rxq[slot].size;
}

static int op_start_tx(rnc_modem *m, const uint8_t *frame, size_t size) {
  rnc_sx1301 *d = (rnc_sx1301 *)m;
  struct lgw_pkt_tx_s t;
  if (!d->started || !frame || size == 0u || size > 255u)
    return -1;
  memset(&t, 0, sizeof(t));
  t.freq_hz = d->running.freq_hz;
  t.tx_mode = IMMEDIATE;
  t.rf_chain = 0;
  t.rf_power = gain_for(d->running.txp_dbm).rf_power;
  t.modulation = MOD_LORA;
  t.bandwidth = bw_code(d->running.bw_hz);
  t.datarate = sf_code(d->running.sf);
  t.coderate = (uint8_t)(d->running.cr - 4u); /* CR_LORA_4_5 = 1 .. CR_LORA_4_8 = 4 */
  t.invert_pol = false;
  t.preamble = d->running.preamble_symbols
                   ? d->running.preamble_symbols
                   : (uint16_t)rnc_lora_default_preamble(d->running.bw_hz, d->running.sf, d->running.cr);
  t.size = (uint16_t)size;
  memcpy(t.payload, frame, size);
  if (lgw_send(t) != LGW_HAL_SUCCESS) {
    d->tx_errors++;
    d->failed_sends++;
    return -1;
  }
  d->tx_toa_us = rnc_lora_toa_us(&d->running, size);
  d->tx_start_us = d->now_us();
  d->tx_active = 1;
  return 0;
}

static int op_poll_tx(rnc_modem *m) {
  rnc_sx1301 *d = (rnc_sx1301 *)m;
  uint8_t code = TX_STATUS_UNKNOWN;
  uint64_t elapsed;
  if (!d->tx_active)
    return 1;
  elapsed = d->now_us() - d->tx_start_us;
  /* the status may read FREE for a moment after lgw_send, before the emission starts */
  if (elapsed < d->tx_toa_us)
    return 0;
  if (lgw_status(TX_STATUS, &code) != LGW_HAL_SUCCESS)
    code = TX_STATUS_UNKNOWN;
  if (code == TX_FREE) {
    d->tx_active = 0;
    d->failed_sends = 0;
    return 1;
  }
  if (elapsed > d->tx_toa_us + TX_SLACK_US) {
    lgw_abort_tx();
    d->tx_active = 0;
    d->tx_errors++;
    d->failed_sends++;
    return -1;
  }
  return 0;
}

static int op_carrier(rnc_modem *m) {
  (void)m;
  return 0; /* not observable through libloragw; see rnc_sx1301.h */
}

static int op_rssi(rnc_modem *m, int *dbm) {
  (void)m;
  (void)dbm;
  return -1;
}

static int op_start_cad(rnc_modem *m) {
  (void)m;
  return -1;
}

static int op_poll_cad(rnc_modem *m) {
  (void)m;
  return 1; /* never started; report a free channel */
}

/* rnc_lora_if calls standby on every stop and reconfigure. Restarting the card costs seconds, so
 * standby only ends a transmission and drops what was received. */
static void op_standby(rnc_modem *m) {
  rnc_sx1301 *d = (rnc_sx1301 *)m;
  if (d->started && d->tx_active)
    lgw_abort_tx();
  forget_frames(d);
}

static void op_sleep(rnc_modem *m) {
  rnc_sx1301 *d = (rnc_sx1301 *)m;
  stop(d);
  if (d->gpio_fd >= 0)
    (void)gpio_drive(d, 0, 0);
}

static const rnc_modem_ops OPS = {op_init,    op_start_rx, op_poll_rx,   op_start_tx,
                                  op_poll_tx, op_carrier,  op_rssi,      op_start_cad,
                                  op_poll_cad, op_standby, op_sleep,     check};

void rnc_sx1301_init(rnc_sx1301 *d, const rnc_sx1301_config *cfg) {
  memset(d, 0, sizeof(*d));
  d->modem.ops = &OPS;
  d->now_us = mono_us;
  d->gpio_fd = -1;
  if (cfg)
    d->cfg = *cfg;
  if (!d->cfg.gpiochip)
    d->cfg.gpiochip = "/dev/gpiochip3";
}

void rnc_sx1301_flush(rnc_sx1301 *d) {
  struct lgw_pkt_rx_s pkts[8];
  unsigned rounds;
  d->rx_head = d->rx_count = 0;
  if (!d->started)
    return;
  for (rounds = 0; rounds < 8u && lgw_receive(8, pkts) > 0; rounds++) {
  }
}

int rnc_sx1301_health(rnc_sx1301 *d) {
  int32_t version = 0;
  uint32_t counter = 0;
  const char *why = NULL;
  if (!d->started)
    return 0;
  if (lgw_reg_r(LGW_VERSION, &version) != LGW_REG_SUCCESS || version != CHIP_VERSION)
    why = "does not answer";
  else if (lgw_get_trigcnt(&counter) != LGW_HAL_SUCCESS || (d->have_counter && counter == d->last_counter))
    why = "clock stands still";
  else if (d->failed_sends >= FAILED_SENDS_MAX)
    why = "transmissions do not end";
  if (!why) {
    d->last_counter = counter;
    d->have_counter = 1;
    return 0;
  }
  fprintf(stderr, "sx1301: failed: %s (version %d)\n", why, (int)version);
  stop(d);
  return -1;
}

void rnc_sx1301_close(rnc_sx1301 *d) {
  op_sleep(&d->modem);
  if (d->gpio_fd >= 0) {
    close(d->gpio_fd);
    d->gpio_fd = -1;
  }
}

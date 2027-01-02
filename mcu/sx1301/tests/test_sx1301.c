/* rnc_sx1301 against the libloragw test double, directly and through rnc_lora_if. */
#include "fake_lgw.h"
#include "rnc_lora_if.h"
#include "rnc_sx1301.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x)                                                                                                       \
  do {                                                                                                                 \
    if (!(x)) {                                                                                                        \
      printf("FAIL %s:%d %s\n", __func__, __LINE__, #x);                                                               \
      return 1;                                                                                                        \
    }                                                                                                                  \
  } while (0)

static uint64_t clock_us; /* the tests own the time */
static uint64_t test_now(void) { return clock_us; }
static uint64_t hal_now(void *c) {
  (void)c;
  return clock_us;
}
static uint32_t fixed_random(void *c) {
  (void)c;
  return 12345u;
}

static rnc_sx1301 dev;
static const rnc_lora_params BASE = {915000000u, 500000u, 8, 5, 20, 0};

static void setup(void) {
  rnc_sx1301_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.no_reset = 1;
  cfg.if_offset_hz = 300000;
  cfg.rssi_offset = -166.0f;
  fake_reset();
  clock_us = 1000000u;
  rnc_sx1301_init(&dev, &cfg);
  dev.now_us = test_now;
}
static int init(const rnc_lora_params *p) { return dev.modem.ops->init(&dev.modem, p); }

static int start_config(void) {
  int i;
  setup();
  CHECK(init(&BASE) == 0 && fake.starts == 1);
  CHECK(fake.board.lorawan_public == false && fake.board.clksrc == 1);
  CHECK(fake.rf[0].enable && fake.rf[0].tx_enable && fake.rf[0].type == LGW_RADIO_TYPE_SX1257);
  CHECK(fake.rf[0].freq_hz == 914700000u && fake.rf[0].rssi_offset == -166.0f);
  /* the clock comes from radio 1: with it off, the card starts but hears nothing */
  CHECK(fake.rf[1].enable && !fake.rf[1].tx_enable && fake.rf[1].type == LGW_RADIO_TYPE_SX1257);
  CHECK(fake.rf[1].freq_hz != 0u);
  for (i = 0; i < LGW_IF_CHAIN_NB; i++)
    CHECK(fake.chain[i].enable == (i == 8));
  CHECK(fake.chain[8].rf_chain == 0 && fake.chain[8].freq_hz == 300000);
  CHECK(fake.chain[8].bandwidth == BW_500KHZ && fake.chain[8].datarate == DR_LORA_SF8);
  return 0;
}

static int gain(void) {
  static const struct {
    int8_t ask, used;
    uint8_t pa, mix, dig;
  } T[] = {{20, 20, 3, 10, 1}, {22, 20, 3, 10, 1}, {12, 12, 2, 11, 1}, {11, 10, 2, 9, 0},
           {0, 0, 1, 8, 0},    {24, 23, 3, 11, 1}, {26, 26, 3, 14, 0}, {-6, -6, 0, 10, 0}};
  size_t i;
  for (i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
    rnc_lora_params p = BASE;
    setup();
    p.txp_dbm = T[i].ask;
    CHECK(init(&p) == 0 && fake.lut.size == 1);
    CHECK(fake.lut.lut[0].rf_power == T[i].used && fake.lut.lut[0].pa_gain == T[i].pa);
    CHECK(fake.lut.lut[0].mix_gain == T[i].mix && fake.lut.lut[0].dig_gain == T[i].dig);
    CHECK(fake.lut.lut[0].dac_gain == 3);
  }
  return 0;
}

static int refused(void) {
  rnc_lora_params p;
  setup();
  p = BASE, p.bw_hz = 62500u;
  CHECK(dev.modem.ops->check(&dev.modem, &p) == -2 && init(&p) == -2);
  p = BASE, p.sf = 6;
  CHECK(dev.modem.ops->check(&dev.modem, &p) == -3 && init(&p) == -3);
  p = BASE, p.cr = 9;
  CHECK(init(&p) == -4);
  p = BASE, p.txp_dbm = -7;
  CHECK(init(&p) == -5);
  p = BASE, p.txp_dbm = 27;
  CHECK(init(&p) == -5);
  p = BASE, p.freq_hz = 433000000u; /* the SX1257 covers the 900 MHz bands only */
  CHECK(init(&p) == -6);
  CHECK(fake.starts == 0 && fake.config_calls == 0);
  return 0;
}

static int restart_rules(void) {
  rnc_lora_params p = BASE;
  setup();
  CHECK(init(&p) == 0 && fake.starts == 1);
  p.cr = 7, p.preamble_symbols = 30;
  CHECK(init(&p) == 0 && fake.starts == 1);
  p.sf = 9;
  CHECK(init(&p) == 0 && fake.starts == 2 && fake.chain[8].datarate == DR_LORA_SF9);
  return 0;
}

static int split_and_loopback(void) {
  static rnc_lora_if li;
  rnc_radio_hal hal;
  rnc_lora_params p = BASE;
  uint8_t packet[300], out[600];
  size_t got = 0;
  int i;
  setup();
  memset(&hal, 0, sizeof(hal));
  hal.now_us = hal_now;
  rnc_lora_if_init(&li, &dev.modem, &hal, fixed_random, NULL, 10000u);
  CHECK(rnc_lora_if_start(&li, &p) == 0);
  for (i = 0; i < 300; i++)
    packet[i] = (uint8_t)i;
  CHECK(rnc_lora_if_send(&li, packet, sizeof(packet), clock_us) == 0);
  fake.tx_busy_polls = 3; /* still emitting when its computed air time is over: must wait */
  for (i = 0; i < 20000 && li.stats.tx_packets == 0; i++, clock_us += 1000u)
    rnc_lora_if_step(&li, clock_us);
  CHECK(li.stats.tx_packets == 1 && li.stats.tx_failures == 0 && fake.tx_busy_polls == 0);
  CHECK(fake.sends == 2 && fake.tx[0].size == 255 && fake.tx[1].size == 47);
  for (i = 0; i < 2; i++) {
    const struct lgw_pkt_tx_s *t = &fake.tx[i];
    CHECK(t->freq_hz == 915000000u && t->tx_mode == IMMEDIATE && t->rf_chain == 0 && t->modulation == MOD_LORA);
    CHECK(t->bandwidth == BW_500KHZ && t->datarate == DR_LORA_SF8 && t->coderate == CR_LORA_4_5);
    CHECK(!t->no_crc && !t->invert_pol && !t->no_header && t->rf_power == 20 && t->preamble >= 18);
    fake.inject[i].modulation = MOD_LORA;
    fake.inject[i].status = STAT_CRC_OK;
    fake.inject[i].size = t->size;
    memcpy(fake.inject[i].payload, t->payload, t->size);
    fake.inject[i].rssi = -87.6f;
    fake.inject[i].snr = 7.25f;
  }
  fake.inject_count = 2;
  for (i = 0; i < 100 && !got; i++, clock_us += 4000u) {
    rnc_lora_if_step(&li, clock_us);
    got = rnc_lora_if_recv(&li, out, sizeof(out));
  }
  CHECK(got == 300 && !memcmp(out, packet, 300));
  CHECK(li.stats.last_rssi_dbm == -88 && li.stats.last_snr_quarter_db == 29);
  return 0;
}

static int bad_frames_dropped(void) {
  static rnc_lora_if li;
  rnc_radio_hal hal;
  int i;
  setup();
  memset(&hal, 0, sizeof(hal));
  hal.now_us = hal_now;
  rnc_lora_if_init(&li, &dev.modem, &hal, fixed_random, NULL, 10000u);
  CHECK(rnc_lora_if_start(&li, &BASE) == 0);
  for (i = 0; i < 2; i++) {
    fake.inject[i].modulation = MOD_LORA;
    fake.inject[i].size = 10;
  }
  fake.inject[0].status = STAT_CRC_BAD;
  fake.inject[1].status = STAT_NO_CRC; /* an RNode always sends one */
  fake.inject_count = 2;
  for (i = 0; i < 5; i++, clock_us += 4000u)
    rnc_lora_if_step(&li, clock_us);
  CHECK(li.stats.rx_crc_errors == 2 && li.stats.rx_packets == 0);
  return 0;
}

static int health(void) {
  setup();
  CHECK(rnc_sx1301_health(&dev) == 0); /* not started: nothing to report */
  CHECK(init(&BASE) == 0);
  CHECK(rnc_sx1301_health(&dev) == 0 && rnc_sx1301_health(&dev) == 0);
  fake.version = 255; /* what a dead SPI bus reads */
  CHECK(rnc_sx1301_health(&dev) == -1);
  fake.version = 103;
  CHECK(init(&BASE) == 0 && fake.starts == 2); /* the same setting, but the card is started again */
  CHECK(rnc_sx1301_health(&dev) == 0);
  fake.counter_stuck = 1;
  CHECK(rnc_sx1301_health(&dev) == -1);
  fake.counter_stuck = 0;
  CHECK(init(&BASE) == 0 && fake.starts == 3);
  return 0;
}

/* sends one frame and waits for its end: what poll_tx says then */
static int send_one(void) {
  static const uint8_t frame[20] = {1};
  int i, r = 0;
  if (dev.modem.ops->start_tx(&dev.modem, frame, sizeof(frame)) != 0)
    return -2;
  for (i = 0; i < 5000 && r == 0; i++, clock_us += 1000u)
    r = dev.modem.ops->poll_tx(&dev.modem);
  return r;
}

static int dead_transmitter(void) {
  setup();
  CHECK(init(&BASE) == 0 && send_one() == 1);
  fake.tx_stuck = 1;
  CHECK(send_one() == -1 && send_one() == -1);
  CHECK(rnc_sx1301_health(&dev) == 0); /* may be chance */
  fake.tx_stuck = 0;
  CHECK(send_one() == 1);
  fake.tx_stuck = 1;
  CHECK(send_one() == -1 && send_one() == -1 && rnc_sx1301_health(&dev) == 0); /* not in a row */
  CHECK(send_one() == -1 && rnc_sx1301_health(&dev) == -1);
  fake.tx_stuck = 0;
  CHECK(init(&BASE) == 0 && fake.starts == 2 && rnc_sx1301_health(&dev) == 0 && send_one() == 1);
  return 0;
}

static int backoff(void) {
  static const unsigned WAIT[] = {5, 10, 20, 40, 60, 60};
  size_t i;
  setup();
  fake.start_fails = 7;
  CHECK(init(&BASE) == -15 && fake.starts == 1);
  CHECK(fake.stops >= 1); /* left open, the library would close its SPI handle twice at the next start */
  for (i = 0; i < sizeof(WAIT) / sizeof(WAIT[0]); i++) {
    int starts = fake.starts, calls = fake.config_calls;
    clock_us += WAIT[i] * 1000000u - 1u;
    CHECK(init(&BASE) == -16 && fake.starts == starts && fake.config_calls == calls);
    clock_us += 1u;
    CHECK(init(&BASE) == -15 && fake.starts == starts + 1);
  }
  clock_us += 60000000u;
  CHECK(init(&BASE) == 0);
  /* a good start forgets the failures */
  fake.version = 0;
  CHECK(rnc_sx1301_health(&dev) == -1);
  fake.start_fails = 1;
  CHECK(init(&BASE) == -15);
  clock_us += 5000000u;
  CHECK(init(&BASE) == 0);
  return 0;
}

int main(void) {
  static const struct {
    const char *name;
    int (*run)(void);
  } T[] = {{"start_config", start_config},   {"gain", gain},
           {"refused", refused},             {"restart_rules", restart_rules},
           {"split_and_loopback", split_and_loopback},
           {"bad_frames_dropped", bad_frames_dropped},
           {"health", health},               {"dead_transmitter", dead_transmitter},
           {"backoff", backoff}};
  size_t i;
  int failed = 0;
  for (i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
    int r = T[i].run();
    printf("%s %s\n", r ? "FAILED" : "ok    ", T[i].name);
    failed += r;
  }
  return failed != 0;
}

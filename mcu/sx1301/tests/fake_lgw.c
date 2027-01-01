#include "fake_lgw.h"
#include <stdio.h> /* loragw_reg.h needs FILE */
#include <string.h>

#include "loragw_reg.h"

fake_lgw_state fake;
void (*fake_event)(const char *what);

void fake_reset(void) {
  memset(&fake, 0, sizeof(fake));
  fake.version = 103;
}

int lgw_board_setconf(struct lgw_conf_board_s c) {
  fake.config_calls++;
  if (fake.started)
    return LGW_HAL_ERROR;
  fake.board = c;
  return LGW_HAL_SUCCESS;
}
int lgw_rxrf_setconf(uint8_t chain, struct lgw_conf_rxrf_s c) {
  fake.config_calls++;
  if (fake.started)
    return LGW_HAL_ERROR;
  if (chain >= LGW_RF_CHAIN_NB || (c.type != LGW_RADIO_TYPE_SX1255 && c.type != LGW_RADIO_TYPE_SX1257))
    return LGW_HAL_ERROR; /* as the library: the type is checked even for a disabled radio */
  fake.rf[chain] = c;
  return LGW_HAL_SUCCESS;
}
int lgw_rxif_setconf(uint8_t chain, struct lgw_conf_rxif_s c) {
  fake.config_calls++;
  if (fake.started)
    return LGW_HAL_ERROR;
  if (chain >= LGW_IF_CHAIN_NB)
    return LGW_HAL_ERROR;
  fake.chain[chain] = c;
  return LGW_HAL_SUCCESS;
}
int lgw_txgain_setconf(struct lgw_tx_gain_lut_s *c) {
  int i;
  fake.config_calls++;
  if (fake.started)
    return LGW_HAL_ERROR;
  if (c->size < 1 || c->size > TX_GAIN_LUT_SIZE_MAX)
    return LGW_HAL_ERROR;
  for (i = 0; i < c->size; i++) /* the limits loragw_hal.c enforces */
    if (c->lut[i].dig_gain > 3 || c->lut[i].dac_gain != 3 || c->lut[i].mix_gain > 15 || c->lut[i].mix_gain < 8 ||
        c->lut[i].pa_gain > 3)
      return LGW_HAL_ERROR;
  fake.lut = *c;
  return LGW_HAL_SUCCESS;
}
int lgw_start(void) {
  if (fake_event)
    fake_event("start");
  fake.starts++;
  if (fake.start_fails > 0) {
    fake.start_fails--;
    return LGW_HAL_ERROR;
  }
  fake.gps_en = 1;
  fake.started = 1;
  return LGW_HAL_SUCCESS;
}
int lgw_stop(void) {
  fake.stops++;
  fake.started = 0;
  return LGW_HAL_SUCCESS;
}
int lgw_receive(uint8_t max, struct lgw_pkt_rx_s *p) {
  int n = fake.inject_count < max ? fake.inject_count : max;
  memcpy(p, fake.inject, sizeof(*p) * (size_t)n);
  fake.inject_count = 0;
  return n;
}
int lgw_send(struct lgw_pkt_tx_s t) {
  if (fake_event)
    fake_event("send");
  if (fake.sends < 8)
    fake.tx[fake.sends] = t;
  fake.sends++;
  return LGW_HAL_SUCCESS;
}
int lgw_status(uint8_t select, uint8_t *code) {
  (void)select;
  *code = fake.tx_stuck || fake.tx_busy_polls > 0 ? TX_EMITTING : TX_FREE;
  if (fake.tx_busy_polls > 0)
    fake.tx_busy_polls--;
  return LGW_HAL_SUCCESS;
}
int lgw_abort_tx(void) { return LGW_HAL_SUCCESS; }
int lgw_get_trigcnt(uint32_t *us) {
  if (!fake.counter_stuck && !fake.gps_en)
    fake.counter += 1000u;
  *us = fake.counter;
  return LGW_HAL_SUCCESS;
}
int lgw_reg_w(uint16_t id, int32_t value) {
  if (id == LGW_GPS_EN)
    fake.gps_en = value;
  return 0; /* LGW_REG_SUCCESS */
}
int lgw_reg_r(uint16_t id, int32_t *value) {
  if (fake_event)
    fake_event("reg");
  *value = id == LGW_VERSION ? fake.version : 0;
  return 0; /* LGW_REG_SUCCESS */
}

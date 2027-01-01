/* The SX1301 as the chip of rnode_concentrator.c: reticulum-c-rnode-sx1301. */
#include "rnc_conc.h"
#include "rnc_sx1301.h"
#include <stdlib.h>

static rnc_sx1301 dev;
/* the N3204S card of the Bobcat Miner 300 G280 */
static rnc_sx1301_config cfg = {.power_line = 7, .reset_line = 8, .if_offset_hz = 300000, .rssi_offset = -166.0f};

enum { O_GPIOCHIP = 256, O_RESET, O_POWER, O_NO_RESET, O_IF_OFFSET, O_RSSI_OFFSET };

static const struct option OPTIONS[] = {{"gpiochip", required_argument, 0, O_GPIOCHIP},
                                        {"reset", required_argument, 0, O_RESET},
                                        {"power", required_argument, 0, O_POWER},
                                        {"no-reset", no_argument, 0, O_NO_RESET},
                                        {"if-offset", required_argument, 0, O_IF_OFFSET},
                                        {"rssi-offset", required_argument, 0, O_RSSI_OFFSET},
                                        {"once", no_argument, 0, RNC_CONC_OPT_ONCE},
                                        {0, 0, 0, 0}};

static const char USAGE[] =
    "  --gpiochip PATH     GPIO character device (/dev/gpiochip3)\n"
    "  --reset N           reset line offset (8, Bobcat Miner 300 G280)\n"
    "  --power N           power line offset (7)\n"
    "  --no-reset          do not drive the GPIO lines: the card is powered and reset already\n"
    "  --if-offset HZ      IF of the receive channel; radio 0 at freq - HZ (300000)\n"
    "  --rssi-offset DB    board RSSI correction (-166.0)\n"
    "  --once              exit if the card does not start at launch, instead of trying again\n"
    "                      (the SPI device is fixed in the library: SPI_DEV_PATH)\n";

static void option(int opt, const char *arg) {
  switch (opt) {
  case O_GPIOCHIP: cfg.gpiochip = arg; break;
  case O_RESET: cfg.reset_line = (unsigned)strtoul(arg, NULL, 0); break;
  case O_POWER: cfg.power_line = (unsigned)strtoul(arg, NULL, 0); break;
  case O_NO_RESET: cfg.no_reset = 1; break;
  case O_IF_OFFSET: cfg.if_offset_hz = (int32_t)strtol(arg, NULL, 0); break;
  case O_RSSI_OFFSET: cfg.rssi_offset = strtof(arg, NULL); break;
  }
}

static rnc_modem *open_modem(int verbose) {
  cfg.verbose = verbose;
  rnc_sx1301_init(&dev, &cfg);
  return &dev.modem;
}
static void close_modem(void) { rnc_sx1301_close(&dev); }
static int health(void) { return rnc_sx1301_health(&dev); }
static void errors(uint32_t *rx, uint32_t *tx) {
  *rx = dev.fetch_errors;
  *tx = dev.tx_errors;
}

const rnc_conc_backend rnc_conc = {
    .name = "sx1301",
    .limits = "862 to 1020 MHz; 125, 250 or 500 kHz; spreading factor 7 to 12; -6 to 26 dBm",
    .usage = USAGE, .options = OPTIONS, .sf_min = 7, .txp_max = 26, .stay_up = 1,
    .option = option, .open = open_modem, .close = close_modem, .health = health, .errors = errors};

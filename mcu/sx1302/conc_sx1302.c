/* The SX1302 as the chip of rnode_concentrator.c: reticulum-c-rnode-sx1302. */
#include "rnc_conc.h"
#include "rnc_sx1302.h"
#include <stdlib.h>

static rnc_sx1302 dev;
static rnc_sx1302_config cfg = {.reset_line = 17, .power_line = 18, .sx1261_reset_line = 5, .rssi_offset = -215.4f};

enum { O_SPI = 256, O_GPIOCHIP, O_RESET, O_POWER, O_SX1261_RESET, O_NO_RESET, O_IF_OFFSET, O_RSSI_OFFSET };

static const struct option OPTIONS[] = {{"spi", required_argument, 0, O_SPI},
                                        {"gpiochip", required_argument, 0, O_GPIOCHIP},
                                        {"reset", required_argument, 0, O_RESET},
                                        {"power", required_argument, 0, O_POWER},
                                        {"sx1261-reset", required_argument, 0, O_SX1261_RESET},
                                        {"no-reset", no_argument, 0, O_NO_RESET},
                                        {"if-offset", required_argument, 0, O_IF_OFFSET},
                                        {"rssi-offset", required_argument, 0, O_RSSI_OFFSET},
                                        {0, 0, 0, 0}};

static const char USAGE[] =
    "  --spi PATH          SX1302 SPI device (/dev/spidev0.0)\n"
    "  --gpiochip PATH     GPIO character device (/dev/gpiochip0)\n"
    "  --reset N           SX1302 reset line offset (17, WM1302 Pi HAT)\n"
    "  --power N           SX1302 power enable line offset (18)\n"
    "  --sx1261-reset N    SX1261 reset line offset (5)\n"
    "  --no-reset          do not drive the GPIO lines (reset_lgw.sh was run)\n"
    "  --if-offset HZ      IF of the receive channel; RF chain 0 at freq - HZ (0)\n"
    "  --rssi-offset DB    board RSSI correction (-215.4, WM1302)\n";

static void option(int opt, const char *arg) {
  switch (opt) {
  case O_SPI: cfg.spi_path = arg; break;
  case O_GPIOCHIP: cfg.gpiochip = arg; break;
  case O_RESET: cfg.reset_line = (unsigned)strtoul(arg, NULL, 0); break;
  case O_POWER: cfg.power_line = (unsigned)strtoul(arg, NULL, 0); break;
  case O_SX1261_RESET: cfg.sx1261_reset_line = (unsigned)strtoul(arg, NULL, 0); break;
  case O_NO_RESET: cfg.no_reset = 1; break;
  case O_IF_OFFSET: cfg.if_offset_hz = (int32_t)strtol(arg, NULL, 0); break;
  case O_RSSI_OFFSET: cfg.rssi_offset = strtof(arg, NULL); break;
  }
}

static rnc_modem *open_modem(int verbose) {
  cfg.verbose = verbose;
  rnc_sx1302_init(&dev, &cfg);
  return &dev.modem;
}
static void close_modem(void) { rnc_sx1302_close(&dev); }
static void errors(uint32_t *rx, uint32_t *tx) {
  *rx = dev.fetch_errors;
  *tx = dev.tx_errors;
}

const rnc_conc_backend rnc_conc = {
    .name = "sx1302",
    .limits = "150 to 1000 MHz; 125, 250 or 500 kHz; spreading factor 5 to 12; 0 to 27 dBm",
    .usage = USAGE, .options = OPTIONS, .sf_min = 5, .txp_max = 27, .option = option,
    .open = open_modem, .close = close_modem, .errors = errors};

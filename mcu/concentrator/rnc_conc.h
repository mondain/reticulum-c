#ifndef RNC_CONC_H
#define RNC_CONC_H
/*
 * What rnode_concentrator.c needs from a concentrator chip. Each program links exactly one
 * backend (mcu/sx1302/conc_sx1302.c, mcu/sx1301/conc_sx1301.c): Semtech's two libraries
 * share their symbol names, so one program cannot drive both chips.
 */
#include "rnc_modem.h"
#include <getopt.h>
#include <stdint.h>

typedef struct rnc_conc_backend {
  const char *name;
  const char *limits;           /* the settings the chip takes, in words, for the log */
  const char *usage;            /* the help lines of the chip's options */
  const struct option *options; /* the chip's long options, ended by a zero entry; values from 256 */
  uint8_t sf_min;
  int8_t txp_max;
  int stay_up;       /* nonzero: a failed start does not end the program; the host's next "radio on" tries again */
  void (*option)(int opt, const char *arg);
  rnc_modem *(*open)(int verbose); /* prepares the modem; touches no hardware */
  void (*close)(void);
  int (*health)(void); /* NULL: no check. 0 good, -1: the card failed and counts as stopped */
  void (*errors)(uint32_t *rx, uint32_t *tx);
} rnc_conc_backend;

/* value for the options table: exit if the start at launch fails, whatever stay_up says */
#define RNC_CONC_OPT_ONCE 255

extern const rnc_conc_backend rnc_conc;
#endif

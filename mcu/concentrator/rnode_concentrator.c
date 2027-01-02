#define _GNU_SOURCE
/*
 * A LoRa concentrator as an RNode on a pseudo terminal: the program of reticulum-c-rnode-sx1302
 * and reticulum-c-rnode-sx1301, each with its own chip behind rnc_conc.h. Any RNode host drives
 * it: this project's node with `type = RNodeInterface` (RNC_HOST_RNODE), or the reference rnsd.
 * The host sets the radio; this program never transmits before it has.
 *
 *   sudo reticulum-c-rnode-sx1302 --link /run/rnode-sx1302 \
 *        --freq 915000000 --bw 125000 --sf 8 --cr 5 --txp 17
 *
 * prints "pty=/dev/pts/N" and runs until stopped. --freq/--bw/--sf/--txp are optional: given,
 * the concentrator is started (receive only) at launch with them, so that a host asking for
 * the same setting is answered at once; without them, the first "radio on" from the host
 * blocks for the one to three seconds lgw_start() takes, which some hosts time out on.
 *
 * Under systemd with WatchdogSec= the main loop reports once a second, so that a program that hangs
 * (the library waits for the card without a limit in places) is restarted like one that ended.
 *
 * Uses the portable radio core (mcu/radio: air framing, CSMA, airtime budget, the RNode
 * device protocol). See the README.md of the chip's directory.
 */
#include "rnc_conc.h"
#include "rnc_rnode.h"
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define HEALTH_INTERVAL_US 10000000u
#define ALIVE_INTERVAL_US 1000000u

/* RESET from the device (0x55 0xf8): the host closes the port and sets the radio up again */
static const uint8_t DEVICE_RESET[] = {0xC0, 0x55, 0xF8, 0xC0};

static volatile sig_atomic_t stopping;
static void on_signal(int sig) {
  (void)sig;
  stopping = 1;
}

static uint64_t mono_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* sd_notify(3) "WATCHDOG=1" without its library; nothing when not run by a service manager */
static void tell_alive(void) {
  static const char message[] = "WATCHDOG=1";
  static int fd = -1;
  const char *path = getenv("NOTIFY_SOCKET");
  struct sockaddr_un to;
  size_t size = path ? strlen(path) : 0;
  if (!size || size >= sizeof(to.sun_path))
    return;
  if (fd < 0 && (fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) < 0)
    return;
  memset(&to, 0, sizeof(to));
  to.sun_family = AF_UNIX;
  memcpy(to.sun_path, path, size);
  if (path[0] == '@') /* an abstract address */
    to.sun_path[0] = '\0';
  (void)sendto(fd, message, sizeof(message) - 1u, MSG_NOSIGNAL, (const struct sockaddr *)&to,
               (socklen_t)(offsetof(struct sockaddr_un, sun_path) + size));
}

/* rnc_lora_if needs only the clock from the HAL; the concentrator is reached through libloragw */
static uint64_t hal_now(void *c) {
  (void)c;
  return mono_us();
}
static void hal_delay(void *c, uint32_t us) {
  (void)c;
  usleep(us);
}
static int hal_spi(void *c, const uint8_t *tx, uint8_t *rx, size_t n) {
  (void)c, (void)tx, (void)rx, (void)n;
  return -1;
}
static void hal_gpio(void *c, rnc_radio_pin p, int l) { (void)c, (void)p, (void)l; }

static uint32_t random32(void *c) {
  uint32_t v = 0;
  (void)c;
  if (getrandom(&v, sizeof(v), 0) != (ssize_t)sizeof(v))
    v = (uint32_t)mono_us() * 2654435761u;
  return v;
}

static int pty_read(void *c, uint8_t *buf, size_t cap) {
  ssize_t n = read(*(int *)c, buf, cap);
  if (n < 0)
    return (errno == EAGAIN || errno == EIO) ? 0 : -1; /* EIO: no host has it open */
  return (int)n;
}

static int pty_write(void *c, const uint8_t *data, size_t size) {
  int fd = *(int *)c;
  size_t done = 0;
  while (done < size) {
    ssize_t n = write(fd, data + done, size - done);
    if (n > 0) {
      done += (size_t)n;
    } else if (n < 0 && errno == EAGAIN) {
      struct pollfd pf = {fd, POLLOUT, 0};
      if (poll(&pf, 1, 50) <= 0)
        break; /* the host is not draining; the rest is dropped and counted */
    } else {
      break;
    }
  }
  return (int)done;
}

/* The host sends the same settings again every few seconds: each refused value is logged once, until it changes. */
static void on_refused(void *c, uint8_t command, int32_t value) {
  static const struct {
    const char *before, *after;
  } WORDS[] = {{"", " Hz"}, {"bandwidth ", " Hz"}, {"", " dBm"}, {"spreading factor ", ""}, {"coding rate 4/", ""}};
  static int32_t last[5];
  static uint8_t seen[5];
  const unsigned i = command - 1u;
  (void)c;
  if (i >= 5u || (seen[i] && last[i] == value))
    return;
  seen[i] = 1;
  last[i] = value;
  fprintf(stderr, "%s: setting refused: %s%d%s. This card takes %s\n", rnc_conc.name, WORDS[i].before, (int)value,
          WORDS[i].after, rnc_conc.limits);
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "%s"
          "  --airtime PERCENT   hourly airtime budget (1.0)\n"
          "  --link PATH         create a symlink to the pty at PATH\n"
          "  --freq HZ --bw HZ --sf N --cr N --txp DBM\n"
          "                      start the concentrator at launch (receive only)\n"
          "  -v                  verbose; repeat for statistics every minute\n",
          argv0, rnc_conc.usage);
}

int main(int argc, char **argv) {
  static rnc_lora_if li;
  static rnc_rnode rn;
  rnc_modem *modem;
  rnc_radio_hal hal = {NULL, hal_spi, hal_gpio, NULL, hal_delay, hal_now};
  rnc_lora_params pre;
  rnc_rnode_io io;
  const char *link_path = NULL;
  double airtime = 1.0;
  int master, slave, verbose = 0, was_on = 0, once = 0, opt;
  uint64_t last_stats = 0, last_health, last_alive = 0;
  struct termios tio;
  struct sigaction sa;
  static const struct option common[] = {
      {"airtime", required_argument, 0, 'A'}, {"link", required_argument, 0, 'L'}, {"freq", required_argument, 0, 'f'},
      {"bw", required_argument, 0, 'b'},      {"sf", required_argument, 0, 's'},   {"cr", required_argument, 0, 'c'},
      {"txp", required_argument, 0, 't'},     {"help", no_argument, 0, 'h'}};
  struct option opts[32];
  size_t n_opts = 0;

  while (rnc_conc.options[n_opts].name && n_opts < sizeof(opts) / sizeof(opts[0]) - sizeof(common) / sizeof(common[0]) - 1u) {
    opts[n_opts] = rnc_conc.options[n_opts];
    n_opts++;
  }
  memcpy(opts + n_opts, common, sizeof(common));
  memset(opts + n_opts + sizeof(common) / sizeof(common[0]), 0, sizeof(opts[0]));
  memset(&pre, 0, sizeof(pre));
  pre.cr = 5;
  while ((opt = getopt_long(argc, argv, "vh", opts, NULL)) != -1) {
    switch (opt) {
    case 'A': airtime = strtod(optarg, NULL); break;
    case 'L': link_path = optarg; break;
    case 'f': pre.freq_hz = (uint32_t)strtoul(optarg, NULL, 0); break;
    case 'b': pre.bw_hz = (uint32_t)strtoul(optarg, NULL, 0); break;
    case 's': pre.sf = (uint8_t)strtoul(optarg, NULL, 0); break;
    case 'c': pre.cr = (uint8_t)strtoul(optarg, NULL, 0); break;
    case 't': pre.txp_dbm = (int8_t)strtol(optarg, NULL, 0); break;
    case 'v': verbose++; break;
    case RNC_CONC_OPT_ONCE: once = 1; break;
    default:
      if (opt >= 256) {
        rnc_conc.option(opt, optarg);
        break;
      }
      usage(argv[0]);
      return opt == 'h' ? 0 : 2;
    }
  }
  if (airtime <= 0.0 || airtime > 100.0) {
    fprintf(stderr, "--airtime must be in (0, 100]\n");
    return 2;
  }

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);

  master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (master < 0 || grantpt(master) || unlockpt(master)) {
    perror("pty");
    return 1;
  }
  /* hold the slave open so the master does not report EIO between host sessions */
  slave = open(ptsname(master), O_RDWR | O_NOCTTY);
  if (slave < 0 || tcgetattr(slave, &tio) != 0) {
    perror("pty slave");
    return 1;
  }
  cfmakeraw(&tio);
  tcsetattr(slave, TCSANOW, &tio);
  if (link_path) {
    struct stat st;
    if (lstat(link_path, &st) == 0 && S_ISLNK(st.st_mode))
      unlink(link_path);
    if (symlink(ptsname(master), link_path) != 0) {
      fprintf(stderr, "symlink %s: %s\n", link_path, strerror(errno));
      return 1;
    }
  }

  modem = rnc_conc.open(verbose);
  rnc_lora_if_init(&li, modem, &hal, random32, NULL, (uint32_t)(airtime * 100.0 + 0.5));
  rnc_rnode_init(&rn, &li, 0x70, 0x71, 0x42);
  rnc_rnode_set_limits(&rn, rnc_conc.sf_min, rnc_conc.txp_max);
  rn.refused = on_refused;

  if (rnc_conc.stay_up) { /* a host may open the pty whatever becomes of the start below */
    printf("pty=%s\n", ptsname(master));
    fflush(stdout);
  }
  if (pre.freq_hz || pre.bw_hz || pre.sf || pre.txp_dbm) {
    int r;
    if (!pre.freq_hz || !pre.bw_hz || !pre.sf) {
      fprintf(stderr, "--freq, --bw and --sf go together (and --txp, default 0)\n");
      return 2;
    }
    pre.preamble_symbols = (uint16_t)rnc_lora_default_preamble(pre.bw_hz, pre.sf, pre.cr);
    r = modem->ops->init(modem, &pre);
    if (r != 0) {
      fprintf(stderr, "concentrator did not start (%d)\n", r);
      if (once || !rnc_conc.stay_up) {
        rnc_conc.close();
        return 1;
      }
    } else {
      fprintf(stderr, "concentrator listening on %u Hz bw %u sf %u; waiting for a host\n",
              (unsigned)pre.freq_hz, (unsigned)pre.bw_hz, pre.sf);
    }
  }

  if (!rnc_conc.stay_up) {
    printf("pty=%s\n", ptsname(master));
    fflush(stdout);
  }
  io.read = pty_read;
  io.write = pty_write;
  io.context = &master;

  last_health = mono_us();
  while (!stopping) {
    struct pollfd pf = {master, POLLIN, 0};
    uint64_t now;
    unsigned wait;
    now = mono_us();
    if (now - last_alive >= ALIVE_INTERVAL_US) {
      last_alive = now;
      tell_alive();
    }
    rnc_rnode_pump(&rn, &io, now);
    wait = rnc_rnode_step(&rn, now);
    rnc_rnode_pump(&rn, &io, now);
    if (rnc_rnode_reset_requested(&rn)) {
      if (verbose)
        fprintf(stderr, "host asked for a reset; settings cleared\n");
      rnc_rnode_reset(&rn);
    }
    if (rnc_conc.health && now - last_health >= HEALTH_INTERVAL_US) {
      last_health = now;
      if (rnc_conc.health() != 0) {
        const int in_use = rnc_rnode_radio_on(&rn);
        rnc_rnode_reset(&rn);
        if (in_use)
          (void)pty_write(&master, DEVICE_RESET, sizeof(DEVICE_RESET));
      }
    }
    if (rnc_rnode_radio_on(&rn) != was_on) {
      was_on = rnc_rnode_radio_on(&rn);
      if (was_on)
        fprintf(stderr, "radio on %u Hz bw %u sf %u cr %u txp %d\n", (unsigned)li.params.freq_hz,
                (unsigned)li.params.bw_hz, li.params.sf, li.params.cr, li.params.txp_dbm);
      else
        fprintf(stderr, "radio off\n");
    }
    if (verbose > 1 && now - last_stats > 60000000u) {
      uint32_t rx_errors = 0, tx_errors = 0;
      rnc_conc.errors(&rx_errors, &tx_errors);
      last_stats = now;
      fprintf(stderr,
              "stats: rx %u pkts/%u frames, crc %u, tx %u pkts/%u frames, fail %u, "
              "budget-deferred %u, dropped q%u s%u, rssi %d snr %.2f, lgw rx-err %u tx-err %u\n",
              (unsigned)li.stats.rx_packets, (unsigned)li.stats.rx_frames,
              (unsigned)li.stats.rx_crc_errors, (unsigned)li.stats.tx_packets,
              (unsigned)li.stats.tx_frames, (unsigned)li.stats.tx_failures,
              (unsigned)li.stats.tx_deferred_budget, (unsigned)li.stats.tx_dropped_queue,
              (unsigned)li.stats.tx_dropped_stale, li.stats.last_rssi_dbm,
              li.stats.last_snr_quarter_db / 4.0, (unsigned)rx_errors,
              (unsigned)tx_errors);
    }
    if (wait > 5u)
      wait = 5u; /* the concentrator is polled; frames wait in its FIFO meanwhile */
    (void)poll(&pf, 1, (int)wait);
  }

  rnc_lora_if_stop(&li);
  rnc_conc.close();
  if (link_path)
    unlink(link_path);
  close(slave);
  close(master);
  return 0;
}

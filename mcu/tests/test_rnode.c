/* Tests of the RNode KISS device side (rnc_rnode): framing, identity commands, radio
 * settings, data path and the boot window helper, against simulated boards.
 *
 * LIMIT: checks the logic against the command set the project's host adapter and the
 * reference RNodeInterface use; it is not a test on real hardware. */
#include "../radio/rnc_radio.h"
#include "../radio/rnc_rnode.h"
#include "../radio/rnc_axp2101.h"
#include "../radio/rnc_battery.h"
#include "radio/sim_board.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);    \
      failures++;                                                              \
    }                                                                          \
  } while (0)
#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    long long va_ = (long long)(a), vb_ = (long long)(b);                      \
    if (va_ != vb_) {                                                          \
      fprintf(stderr, "%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, va_, vb_); \
      failures++;                                                              \
    }                                                                          \
  } while (0)

#define FEND 0xC0
#define FESC 0xDB
#define TFEND 0xDC
#define TFESC 0xDD

/* feeds `n` bytes and returns what the device wants to send, in `out` */
static size_t exchange(rnc_rnode *rn, const uint8_t *in, size_t n, uint8_t *out, size_t cap) {
  rnc_rnode_feed(rn, in, n, 1000);
  return rnc_rnode_pull(rn, out, cap);
}
#define EXCHANGE(rn, out, ...)                                                 \
  exchange(rn, (const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}), out, sizeof(out))
#define CHECK_BYTES(out, n, ...)                                               \
  do {                                                                         \
    static const uint8_t want_[] = {__VA_ARGS__};                              \
    CHECK_EQ(n, sizeof(want_));                                                \
    CHECK((n) == sizeof(want_) && !memcmp(out, want_, sizeof(want_)));         \
  } while (0)

static void test_identity_commands(void) {
  rnc_rnode rn;
  uint8_t out[64];
  size_t n;
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0x42);
  n = EXCHANGE(&rn, out, FEND, 0x08, 0x73, FEND); /* DETECT */
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  n = EXCHANGE(&rn, out, FEND, 0x50, 0x00, FEND); /* firmware version */
  CHECK_BYTES(out, n, FEND, 0x50, RNC_RNODE_FW_MAJOR, RNC_RNODE_FW_MINOR, FEND);
  CHECK(RNC_RNODE_FW_MAJOR == 1 && RNC_RNODE_FW_MINOR == 74);
  n = EXCHANGE(&rn, out, FEND, 0x48, 0x00, FEND); /* platform */
  CHECK_BYTES(out, n, FEND, 0x48, 0x70, FEND);
  n = EXCHANGE(&rn, out, FEND, 0x49, 0x00, FEND); /* MCU */
  CHECK_BYTES(out, n, FEND, 0x49, 0x71, FEND);
  n = EXCHANGE(&rn, out, FEND, 0x47, 0x00, FEND); /* board */
  CHECK_BYTES(out, n, FEND, 0x47, 0x42, FEND);
  n = EXCHANGE(&rn, out, FEND, 0x08, 0x00, FEND); /* a DETECT without the request byte */
  CHECK_EQ(n, 0);
  n = EXCHANGE(&rn, out, FEND, 0xEE, 0x01, FEND); /* unknown command: ignored */
  CHECK_EQ(n, 0);
}

static void test_escaping(void) {
  rnc_rnode rn;
  uint8_t out[64];
  size_t n;
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0xC0); /* a board id that needs escaping */
  n = EXCHANGE(&rn, out, FEND, 0x47, 0x00, FEND);
  CHECK_BYTES(out, n, FEND, 0x47, FESC, TFEND, FEND);
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0xDB);
  n = EXCHANGE(&rn, out, FEND, 0x47, 0x00, FEND);
  CHECK_BYTES(out, n, FEND, 0x47, FESC, TFESC, FEND);
  /* an escaped payload byte is decoded on the way in */
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0x42);
  n = EXCHANGE(&rn, out, FEND, 0xEE, FESC, TFEND, FESC, TFESC, FEND);
  CHECK_EQ(n, 0);
  CHECK_EQ(rn.stats.last_cmd, 0xEE);
  CHECK_EQ(rn.stats.last_len, 2);
  CHECK_EQ(rn.stats.frames_bad, 0);
}

/* Review Focus 2: malformed input changes nothing and the parser resynchronises */
static void test_malformed_input(void) {
  rnc_rnode rn;
  uint8_t out[64], big[10000];
  size_t n;
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0x42);
  n = EXCHANGE(&rn, out, FEND, 0x08, FESC, 0x41, 0x73, FEND); /* bad escape */
  CHECK_EQ(n, 0);
  CHECK_EQ(rn.stats.frames_bad, 1);
  n = EXCHANGE(&rn, out, FEND, 0x08, 0x73, FEND);
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  /* a frame above the largest packet plus header */
  memset(big, 0x55, sizeof(big));
  big[0] = FEND;
  big[1] = 0x08;
  big[601] = FEND;
  n = exchange(&rn, big, 602, out, sizeof(out));
  CHECK_EQ(n, 0);
  CHECK_EQ(rn.stats.frames_bad, 2);
  n = EXCHANGE(&rn, out, FEND, 0x08, 0x73, FEND);
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  /* a flood with no closing delimiter, then a valid frame */
  big[0] = FEND;
  big[1] = 0x08;
  n = exchange(&rn, big, 10000, out, sizeof(out));
  CHECK_EQ(n, 0);
  n = EXCHANGE(&rn, out, FEND, 0x08, 0x73, FEND);
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  /* a setting command with a short payload: no reply, nothing applied */
  n = EXCHANGE(&rn, out, FEND, 0x01, 0x36, FEND);
  CHECK_EQ(n, 0);
  /* bytes outside a frame are ignored */
  n = EXCHANGE(&rn, out, 0x41, 0x42, FEND, 0x08, 0x73, FEND);
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
}

/* ---- radio settings (Task 3) ------------------------------------------------------ */

/* builds one KISS frame with escaping */
static size_t kiss(uint8_t *out, uint8_t cmd, const uint8_t *data, size_t n) {
  size_t i, k = 0;
  out[k++] = FEND;
  out[k++] = cmd;
  for (i = 0; i < n; i++) {
    if (data[i] == FEND) {
      out[k++] = FESC;
      out[k++] = TFEND;
    } else if (data[i] == FESC) {
      out[k++] = FESC;
      out[k++] = TFESC;
    } else {
      out[k++] = data[i];
    }
  }
  out[k++] = FEND;
  return k;
}
static size_t put32(uint8_t *b, uint32_t v) {
  b[0] = (uint8_t)(v >> 24);
  b[1] = (uint8_t)(v >> 16);
  b[2] = (uint8_t)(v >> 8);
  b[3] = (uint8_t)v;
  return 4;
}
/* sends one command with its payload and returns the reply frame bytes (without copying
 * them anywhere: `reply` receives them) */
static size_t send_cmd(rnc_rnode *rn, uint8_t cmd, const uint8_t *data, size_t n, uint8_t *reply, size_t cap) {
  uint8_t frame[64];
  size_t k = kiss(frame, cmd, data, n);
  return exchange(rn, frame, k, reply, cap);
}
/* a command whose reply must be the same command with the same payload */
static int echoed(rnc_rnode *rn, uint8_t cmd, const uint8_t *data, size_t n) {
  uint8_t reply[64], want[64];
  size_t r = send_cmd(rn, cmd, data, n, reply, sizeof(reply)), k = kiss(want, cmd, data, n);
  return r == k && !memcmp(reply, want, k);
}
static int silent(rnc_rnode *rn, uint8_t cmd, const uint8_t *data, size_t n) {
  uint8_t reply[64];
  return send_cmd(rn, cmd, data, n, reply, sizeof(reply)) == 0;
}
static int set_u32(rnc_rnode *rn, uint8_t cmd, uint32_t v) {
  uint8_t b[4];
  put32(b, v);
  return echoed(rn, cmd, b, 4);
}
static int set_u8(rnc_rnode *rn, uint8_t cmd, uint8_t v) { return echoed(rn, cmd, &v, 1); }

typedef struct fixture {
  sim_medium med;
  sim_board a;
  rnc_rnode rn;
} fixture;
static void fixture_init(fixture *f, int chip, int sf_min, int txp_max) {
  memset(f, 0, sizeof(*f));
  sim_medium_init(&f->med, 71);
  sim_board_init(&f->a, &f->med, chip, 1, 100);
  rnc_rnode_init(&f->rn, &f->a.li, 0x70, 0x71, 0x42);
  rnc_rnode_set_limits(&f->rn, (uint8_t)sf_min, (int8_t)txp_max);
}
static void configure_all(fixture *f) {
  CHECK(set_u32(&f->rn, 1, 915000000u)); /* the bytes contain 0xC0, so the escaping is used */
  CHECK(set_u32(&f->rn, 2, 125000u));
  CHECK(set_u8(&f->rn, 3, 10));
  CHECK(set_u8(&f->rn, 4, 8));
  CHECK(set_u8(&f->rn, 5, 5));
}

static void test_settings_and_state(void) {
  fixture f;
  fixture_init(&f, 1262, 5, 22);
  CHECK(!rnc_rnode_radio_on(&f.rn));
  /* state on with a parameter missing: no reply, the chip is never touched */
  CHECK(set_u32(&f.rn, 1, 915000000u));
  CHECK(set_u32(&f.rn, 2, 125000u));
  CHECK(set_u8(&f.rn, 3, 10));
  CHECK(set_u8(&f.rn, 4, 8));
  CHECK(silent(&f.rn, 6, (const uint8_t[]){1}, 1));
  CHECK(!rnc_rnode_radio_on(&f.rn));
  CHECK(!rnc_lora_if_up(&f.a.li));
  CHECK_EQ(f.a.m126.have_freq, 0);
  /* the last parameter, then state on */
  CHECK(set_u8(&f.rn, 5, 5));
  CHECK(!rnc_rnode_radio_on(&f.rn)); /* setting alone does not start the radio */
  CHECK(set_u8(&f.rn, 6, 1));
  CHECK(rnc_rnode_radio_on(&f.rn));
  CHECK(rnc_lora_if_up(&f.a.li));
  CHECK_EQ(f.a.li.params.freq_hz, 915000000u);
  CHECK_EQ(f.a.li.params.sf, 8);
  CHECK_EQ(f.a.li.params.txp_dbm, 10);
  /* a changed setting while running is applied at once */
  CHECK(set_u8(&f.rn, 4, 9));
  CHECK(rnc_rnode_radio_on(&f.rn));
  CHECK_EQ(f.a.li.params.sf, 9);
  /* state off stops it */
  CHECK(set_u8(&f.rn, 6, 0));
  CHECK(!rnc_rnode_radio_on(&f.rn));
  CHECK(!rnc_lora_if_up(&f.a.li));
  /* a query reports without changing anything */
  {
    uint8_t reply[16];
    size_t n = send_cmd(&f.rn, 6, (const uint8_t[]){0xFF}, 1, reply, sizeof(reply));
    CHECK_BYTES(reply, n, FEND, 6, 0, FEND); /* the state (0), not the query byte */
  }
}

/* Review Focus 3: values the chip or the protocol cannot take are not applied, not echoed */
static void test_invalid_values(void) {
  fixture f;
  uint8_t b[4];
  fixture_init(&f, 1262, 5, 22);
  configure_all(&f);
  CHECK(set_u8(&f.rn, 6, 1));
  put32(b, 12345u);
  CHECK(silent(&f.rn, 2, b, 4)); /* a bandwidth not in the table */
  put32(b, 136999999u);
  CHECK(silent(&f.rn, 1, b, 4)); /* below the supported band */
  put32(b, 1020000001u);
  CHECK(silent(&f.rn, 1, b, 4));
  CHECK(silent(&f.rn, 4, (const uint8_t[]){4}, 1));  /* spreading factor 4 */
  CHECK(silent(&f.rn, 4, (const uint8_t[]){13}, 1)); /* and 13 */
  CHECK(silent(&f.rn, 5, (const uint8_t[]){9}, 1));  /* coding rate 4/9 */
  CHECK(silent(&f.rn, 5, (const uint8_t[]){4}, 1));
  CHECK(silent(&f.rn, 3, (const uint8_t[]){23}, 1)); /* above the board limit */
  CHECK(silent(&f.rn, 3, (const uint8_t[]){0xF6}, 1)); /* -10 dBm */
  CHECK(silent(&f.rn, 1, (const uint8_t[]){0x36, 0x89}, 2)); /* wrong payload size */
  CHECK_EQ(f.a.li.params.freq_hz, 915000000u);
  CHECK_EQ(f.a.li.params.bw_hz, 125000u);
  CHECK_EQ(f.a.li.params.sf, 8);
  CHECK_EQ(f.a.li.params.cr, 5);
  CHECK_EQ(f.a.li.params.txp_dbm, 10);
  CHECK(rnc_rnode_radio_on(&f.rn));
  /* an SX127x board: spreading factor 5 is not available, the board's power limit is lower */
  fixture_init(&f, 1276, 7, 20);
  CHECK(silent(&f.rn, 4, (const uint8_t[]){5}, 1));
  CHECK(silent(&f.rn, 4, (const uint8_t[]){6}, 1)); /* SF6 needs implicit headers: not offered */
  CHECK(set_u8(&f.rn, 4, 7));
  CHECK(silent(&f.rn, 3, (const uint8_t[]){21}, 1));
  CHECK(set_u8(&f.rn, 3, 20));
  CHECK(silent(&f.rn, 3, (const uint8_t[]){0xF7}, 1)); /* -9 dBm: the chip's power table starts higher */
  CHECK(set_u8(&f.rn, 3, 2));
}

static void test_airtime_locks(void) {
  fixture f;
  uint8_t b[2];
  fixture_init(&f, 1262, 5, 22);
  CHECK_EQ(f.a.li.budget.budget_ms, 36000); /* the default: 1 percent of an hour */
  b[0] = 0;
  b[1] = 50; /* hundredths of a percent, big endian: 0.50 percent */
  CHECK(echoed(&f.rn, 0x0b, b, 2));
  CHECK_EQ(f.a.li.budget.budget_ms, 18000);
  b[1] = 0;
  CHECK(silent(&f.rn, 0x0b, b, 2)); /* 0 is not "unlimited": refused */
  CHECK_EQ(f.a.li.budget.budget_ms, 18000);
  b[0] = 0x27;
  b[1] = 0x11; /* 10001: above 100 percent */
  CHECK(silent(&f.rn, 0x0c, b, 2));
  b[1] = 0x10; /* 10000: 100 percent */
  CHECK(echoed(&f.rn, 0x0c, b, 2));
  CHECK_EQ(f.a.li.budget.budget_ms, 18000); /* the smaller of the two locks wins */
  fixture_init(&f, 1262, 5, 22); /* alone, the long lock can raise the budget to 100 percent */
  CHECK(echoed(&f.rn, 0x0c, b, 2));
  CHECK_EQ(f.a.li.budget.budget_ms, 3600000);
  b[0] = 0;
  b[1] = 100; /* a short lock of 1 percent now undercuts the long lock */
  CHECK(echoed(&f.rn, 0x0b, b, 2));
  CHECK_EQ(f.a.li.budget.budget_ms, 36000);
}

/* ---- data path, flow control, signal reports (Task 4) ------------------------------ */

/* two boards on one medium: `f.a` is driven through the RNode module, `peer` is a plain
 * LoRa interface */
typedef struct duo {
  fixture f;
  sim_board peer;
  uint8_t host_out[8192]; /* everything the module has said to the host */
  size_t host_out_len;
} duo;
static void duo_init(duo *d) {
  rnc_lora_params p = {0};
  fixture_init(&d->f, 1262, 5, 22);
  sim_board_init(&d->peer, &d->f.med, 1276, 2, 10000);
  sim_link_all(&d->f.med, 100);
  p.freq_hz = 915000000u;
  p.bw_hz = 125000u;
  p.sf = 8;
  p.cr = 5;
  p.txp_dbm = 10;
  CHECK_EQ(sim_board_start(&d->peer, &p), 0);
  d->host_out_len = 0;
  configure_all(&d->f);
  CHECK(set_u8(&d->f.rn, 6, 1));
  CHECK(rnc_rnode_radio_on(&d->f.rn));
}
static void duo_run(duo *d, unsigned ms) {
  unsigned t;
  for (t = 0; t < ms; t += 4) {
    d->f.med.now_us += 4000u;
    sim_medium_advance(&d->f.med);
    rnc_lora_if_step(&d->peer.li, d->f.med.now_us);
    rnc_rnode_step(&d->f.rn, d->f.med.now_us);
    d->host_out_len += rnc_rnode_pull(&d->f.rn, d->host_out + d->host_out_len, sizeof(d->host_out) - d->host_out_len);
  }
}
/* sends a data frame (command 0) to the module */
static void host_sends_packet(duo *d, const uint8_t *pkt, size_t n) {
  uint8_t frame[2048];
  size_t k = kiss(frame, 0x00, pkt, n);
  rnc_rnode_feed(&d->f.rn, frame, k, d->f.med.now_us);
}
/* the next KISS frame in `buf` from `*pos`: its command, and its unescaped payload */
static int next_frame(const uint8_t *buf, size_t len, size_t *pos, uint8_t *cmd, uint8_t *payload, size_t *plen) {
  size_t i = *pos, k = 0;
  int esc = 0;
  while (i < len && buf[i] != FEND)
    i++;
  while (i < len && buf[i] == FEND) /* the closing delimiter of one frame, the opening of the next */
    i++;
  if (i >= len)
    return 0;
  *cmd = buf[i++];
  for (; i < len && buf[i] != FEND; i++) {
    uint8_t b = buf[i];
    if (esc) {
      b = b == TFEND ? FEND : FESC;
      esc = 0;
    } else if (b == FESC) {
      esc = 1;
      continue;
    }
    payload[k++] = b;
  }
  if (i >= len)
    return 0;
  *plen = k;
  *pos = i; /* the closing delimiter is the next frame's opening one */
  return 1;
}
static void fill_pattern(uint8_t *p, size_t n) {
  size_t i;
  for (i = 0; i < n; i++)
    p[i] = (uint8_t)(i * 7u + 3u);
  p[5] = FEND; /* bytes that need escaping in both directions */
  p[6] = FESC;
  p[n - 1] = FEND;
}

static void test_data_path(void) {
  static duo d;
  uint8_t pkt[500], got[508], payload[600], cmd;
  size_t pos = 0, plen, n;
  int seen_rssi = 0, seen_snr = 0, seen_data = 0;
  duo_init(&d);
  /* host to air */
  fill_pattern(pkt, sizeof(pkt));
  host_sends_packet(&d, pkt, sizeof(pkt));
  duo_run(&d, 3000);
  n = rnc_lora_if_recv(&d.peer.li, got, sizeof(got));
  CHECK_EQ(n, 500);
  CHECK(n == 500 && !memcmp(got, pkt, 500));
  /* air to host: the signal figures first, then the packet */
  d.host_out_len = 0;
  fill_pattern(pkt, 300);
  CHECK_EQ(rnc_lora_if_send(&d.peer.li, pkt, 300, d.f.med.now_us), 0);
  duo_run(&d, 3000);
  while (next_frame(d.host_out, d.host_out_len, &pos, &cmd, payload, &plen)) {
    if (cmd == 0x23) {
      CHECK(!seen_snr && !seen_data);
      CHECK_EQ(plen, 1);
      CHECK_EQ(payload[0], d.f.a.li.stats.last_rssi_dbm + 157);
      seen_rssi = 1;
    } else if (cmd == 0x24) {
      CHECK(seen_rssi && !seen_data);
      CHECK_EQ(plen, 1);
      CHECK_EQ((int8_t)payload[0], d.f.a.li.stats.last_snr_quarter_db);
      seen_snr = 1;
    } else if (cmd == 0x00) {
      CHECK(seen_rssi && seen_snr);
      CHECK_EQ(plen, 300);
      CHECK(plen == 300 && !memcmp(payload, pkt, 300));
      seen_data = 1;
    }
  }
  CHECK(seen_rssi && seen_snr && seen_data);
}

/* ---- what the radio reports about the channel -------------------------------------- */
/* `n` looks at the channel, a tenth of a second apart */
static void looks(rnc_channel *c, uint64_t *now, unsigned n, int transmitting, int carrier, int dbm) {
  unsigned i;
  for (i = 0; i < n; ++i, *now += 100u)
    rnc_channel_sample(c, *now, transmitting, carrier, !transmitting, dbm);
}
static void test_channel_figures(void) {
  rnc_channel c;
  rnc_channel_report r;
  uint64_t now = 1000000u;
  rnc_channel_init(&c);
  rnc_channel_read(&c, now, &r);
  CHECK(!r.have_floor && !r.has_interference);
  CHECK_EQ(r.airtime_short, 0);
  CHECK_EQ(r.load_short, 0);
  /* a quiet channel at -100 dBm */
  looks(&c, &now, 100, 0, 0, -100);
  rnc_channel_read(&c, now, &r);
  CHECK(r.have_floor && !r.has_interference);
  CHECK_EQ(r.noise_floor_dbm, -100);
  CHECK_EQ(r.rssi_dbm, -100);
  CHECK_EQ(r.load_short, 0);
  /* then one second sending and two receiving: 13 s measured, 1 s of it our airtime, 3 s of it with the channel
   * taken (by others or by us) */
  looks(&c, &now, 10, 1, 0, 0);
  looks(&c, &now, 20, 0, 1, -60);
  rnc_channel_read(&c, now, &r);
  CHECK(r.airtime_short >= 760 && r.airtime_short <= 780);  /* 10 of 130 */
  CHECK(r.load_short >= 2290 && r.load_short <= 2320);      /* 30 of 130 */
  CHECK(r.load_long >= 7 && r.load_long <= 9); /* over the whole hour, as the hour's airtime: 30 of 36000 */
  CHECK_EQ(r.noise_floor_dbm, -100); /* signals do not raise the floor */
  CHECK(!r.has_interference);
  /* 20 s later those have left the short window but not the hour's */
  looks(&c, &now, 200, 0, 0, -100);
  rnc_channel_read(&c, now, &r);
  CHECK_EQ(r.airtime_short, 0);
  CHECK_EQ(r.load_short, 0);
  CHECK(r.load_long >= 7 && r.load_long <= 9);
  /* something loud that is not LoRa */
  looks(&c, &now, 5, 0, 0, -70);
  rnc_channel_read(&c, now, &r);
  CHECK(r.has_interference);
  CHECK_EQ(r.interference_dbm, -70);
  CHECK(r.noise_floor_dbm <= -97);
  looks(&c, &now, 5, 0, 0, -100);
  rnc_channel_read(&c, now, &r);
  CHECK(!r.has_interference);
  /* an hour on, nothing is left of it */
  now += 3600000u;
  rnc_channel_read(&c, now, &r);
  CHECK_EQ(r.load_long, 0);
}
/* the radio sends them to its host once a second while it is on */
static void test_channel_busy_hour(void) {
  rnc_channel c;
  rnc_channel_report r;
  uint64_t now = 1000000;
  unsigned i;
  rnc_channel_init(&c);
  for (i = 0; i < 60; ++i) { /* an hour, the channel taken for half of every minute */
    looks(&c, &now, 300, 0, 1, -60);
    looks(&c, &now, 300, 0, 0, -100);
  }
  rnc_channel_read(&c, now - 100u, &r);
  CHECK(r.load_long >= 4900 && r.load_long <= 5100);
}
static void test_channel_reports(void) {
  static duo d;
  uint8_t pkt[300], payload[600], cmd;
  size_t pos = 0, plen;
  int reports = 0, airtime_short = 0, airtime_long = 0;
  duo_init(&d);
  d.host_out_len = 0;
  duo_run(&d, 2100);
  fill_pattern(pkt, sizeof(pkt));
  host_sends_packet(&d, pkt, sizeof(pkt));
  duo_run(&d, 3000);
  while (next_frame(d.host_out, d.host_out_len, &pos, &cmd, payload, &plen))
    if (cmd == 0x25) {
      CHECK_EQ(plen, 11);
      if (plen == 11) {
        ++reports;
        airtime_short = payload[0] << 8 | payload[1];
        airtime_long = payload[2] << 8 | payload[3];
        CHECK(payload[9] > 0 && payload[9] < 157); /* a noise floor below 0 dBm */
      }
    }
  CHECK(reports >= 3 && reports <= 6);
  CHECK(airtime_short > 0 && airtime_long > 0);
  /* and none once the radio is off */
  CHECK(set_u8(&d.f.rn, 6, 0));
  d.host_out_len = 0;
  duo_run(&d, 2500);
  pos = 0;
  while (next_frame(d.host_out, d.host_out_len, &pos, &cmd, payload, &plen))
    CHECK(cmd != 0x25);
}

/* ---- temperature and battery ------------------------------------------------------- */
/* a LiPo cell read through a divider, as the T-Echo's */
static void test_battery_from_voltage(void) {
  unsigned state, percent;
  CHECK_EQ(rnc_lipo_percent(3000), 0);
  CHECK_EQ(rnc_lipo_percent(3300), 0);
  CHECK_EQ(rnc_lipo_percent(4150), 100);
  CHECK_EQ(rnc_lipo_percent(4300), 100);
  CHECK(rnc_lipo_percent(3700) > 20 && rnc_lipo_percent(3700) < 55);
  CHECK(rnc_lipo_percent(3900) > rnc_lipo_percent(3700));
  /* 12 bits of 3.0 V behind a divider of two: 2703 counts is 3.96 V */
  CHECK_EQ(rnc_adc_millivolts(2703, 12, 3000, 2), 3959);
  CHECK(rnc_lipo_battery(3800, 0, &state, &percent) == 0 && state == 1);  /* discharging */
  CHECK(rnc_lipo_battery(3800, 1, &state, &percent) == 0 && state == 2);  /* charging */
  CHECK(rnc_lipo_battery(4200, 1, &state, &percent) == 0 && state == 3 && percent == 100); /* charged */
  CHECK(rnc_lipo_battery(100, 0, &state, &percent) != 0); /* no cell there */
}
static uint8_t pmu_regs[256];
static int pmu_fails;
static int pmu_read(void *context, uint8_t reg, uint8_t *value) {
  (void)context;
  if (pmu_fails)
    return -1;
  *value = pmu_regs[reg];
  return 0;
}
static void test_battery_from_axp2101(void) {
  unsigned state = 9, percent = 9;
  pmu_fails = 0;
  memset(pmu_regs, 0, sizeof(pmu_regs));
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) != 0); /* no battery connected */
  pmu_regs[0x00] = 0x08; /* battery present */
  pmu_regs[0x01] = 0x40; /* discharging */
  pmu_regs[0xa4] = 76;
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) == 0 && state == 1 && percent == 76);
  pmu_regs[0x01] = 0x22; /* charging, constant current */
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) == 0 && state == 2);
  pmu_regs[0x01] = 0x04; /* standby, charge done */
  pmu_regs[0xa4] = 100;
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) == 0 && state == 3 && percent == 100);
  pmu_regs[0x01] = 0x05; /* standby, not charging: nothing to say about the direction */
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) == 0 && state == 0);
  pmu_regs[0xa4] = 200; /* not a percentage */
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) != 0);
  pmu_regs[0xa4] = 50;
  pmu_fails = 1;
  CHECK(rnc_axp2101_battery(NULL, pmu_read, &state, &percent) != 0);
}
static int fake_celsius, fake_have_temperature, fake_have_battery;
static int fake_temperature(void *context, int *celsius) {
  (void)context;
  *celsius = fake_celsius;
  return fake_have_temperature ? 0 : -1;
}
static int fake_battery(void *context, unsigned *state, unsigned *percent) {
  (void)context;
  *state = 1;
  *percent = 87;
  return fake_have_battery ? 0 : -1;
}
static void sensor_frames(const duo *d, int *temperature, int *battery_state, int *battery_percent) {
  uint8_t payload[600], cmd;
  size_t pos = 0, plen;
  *temperature = *battery_state = *battery_percent = -1;
  while (next_frame(d->host_out, d->host_out_len, &pos, &cmd, payload, &plen)) {
    if (cmd == 0x29 && plen == 1)
      *temperature = payload[0];
    if (cmd == 0x27 && plen == 2) {
      *battery_state = payload[0];
      *battery_percent = payload[1];
    }
  }
}
static void test_sensor_reports(void) {
  static duo d;
  static const rnc_rnode_sensors sensors = {fake_temperature, fake_battery, NULL};
  int temperature, state, percent;
  duo_init(&d);
  d.host_out_len = 0;
  duo_run(&d, 6000); /* a board without sensors says nothing */
  sensor_frames(&d, &temperature, &state, &percent);
  CHECK(temperature < 0 && state < 0);
  rnc_rnode_set_sensors(&d.f.rn, &sensors);
  fake_celsius = 41;
  fake_have_temperature = fake_have_battery = 1;
  d.host_out_len = 0;
  duo_run(&d, 6000);
  sensor_frames(&d, &temperature, &state, &percent);
  CHECK_EQ(temperature, 161); /* offset by 120 */
  CHECK_EQ(state, 1);
  CHECK_EQ(percent, 87);
  fake_celsius = 140; /* out of the range the protocol carries sensibly */
  fake_have_battery = 0;
  d.host_out_len = 0;
  duo_run(&d, 6000);
  sensor_frames(&d, &temperature, &state, &percent);
  CHECK(temperature < 0 && state < 0);
  fake_celsius = 20;
  fake_have_battery = 1;
  CHECK(set_u8(&d.f.rn, 6, 0)); /* and none while the radio is off */
  d.host_out_len = 0;
  duo_run(&d, 6000);
  sensor_frames(&d, &temperature, &state, &percent);
  CHECK(temperature < 0 && state < 0);
}

/* Review Focus 1 */
static void test_data_before_radio_on(void) {
  static duo d;
  uint8_t pkt[100];
  fixture_init(&d.f, 1262, 5, 22);
  sim_board_init(&d.peer, &d.f.med, 1276, 2, 10000);
  sim_link_all(&d.f.med, 100);
  d.host_out_len = 0;
  fill_pattern(pkt, sizeof(pkt));
  host_sends_packet(&d, pkt, sizeof(pkt)); /* nothing configured */
  configure_all(&d.f);                     /* settings made, state still off */
  host_sends_packet(&d, pkt, sizeof(pkt));
  duo_run(&d, 10000);
  CHECK_EQ(d.f.rn.stats.drops_radio_off, 2);
  CHECK_EQ(d.f.med.air_us[d.f.a.radio_id], 0);
  CHECK(!rnc_lora_if_up(&d.f.a.li));
}

/* Review Focus 4 */
static void test_reset_drops_everything(void) {
  static duo d;
  uint8_t pkt[100], out[64];
  size_t n;
  duo_init(&d);
  fill_pattern(pkt, sizeof(pkt));
  host_sends_packet(&d, pkt, sizeof(pkt));
  host_sends_packet(&d, pkt, sizeof(pkt));
  host_sends_packet(&d, pkt, sizeof(pkt));
  rnc_rnode_feed(&d.f.rn, (const uint8_t[]){FEND, 0x08, 0x73}, 3, 0); /* half a frame */
  rnc_rnode_reset(&d.f.rn);
  CHECK(!rnc_rnode_radio_on(&d.f.rn)); /* the radio is off until the next host configures it */
  CHECK(!rnc_lora_if_up(&d.f.a.li));
  duo_run(&d, 10000);
  CHECK_EQ(d.f.med.air_us[d.f.a.radio_id], 0);
  d.host_out_len = 0;
  n = EXCHANGE(&d.f.rn, out, FEND, 0x08, 0x73, FEND);
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  /* the next host starts from scratch: settings are gone, state on is refused */
  CHECK(silent(&d.f.rn, 6, (const uint8_t[]){1}, 1));
}

static void test_reset_restores_default_budget(void) {
  fixture f;
  fixture_init(&f, 1262, 5, 22);
  CHECK(echoed(&f.rn, 0x0c, (const uint8_t[]){0x27, 0x10}, 2)); /* a host raises it to 100 percent */
  CHECK_EQ(f.a.li.budget.budget_ms, 3600000);
  rnc_rnode_reset(&f.rn); /* the next host starts from the 1 percent default */
  CHECK_EQ(f.a.li.budget.budget_ms, 36000);
}

/* the reference sends LEAVE (0x0a, 0xff) when it exits and RESET (0x55, 0xf8) to restart the device */
static void test_leave_and_reset(void) {
  fixture f;
  fixture_init(&f, 1262, 5, 22);
  configure_all(&f);
  CHECK(set_u8(&f.rn, 6, 1));
  CHECK(rnc_rnode_radio_on(&f.rn));
  CHECK(silent(&f.rn, 0x0A, (const uint8_t[]){0x00}, 1)); /* wrong payload: ignored */
  CHECK(rnc_rnode_radio_on(&f.rn));
  CHECK(silent(&f.rn, 0x0A, (const uint8_t[]){0xFF}, 1)); /* the host left: radio off, settings gone */
  CHECK(!rnc_rnode_radio_on(&f.rn));
  CHECK(!rnc_lora_if_up(&f.a.li));
  CHECK(silent(&f.rn, 6, (const uint8_t[]){1}, 1));
  configure_all(&f);
  CHECK(set_u8(&f.rn, 6, 1));
  CHECK(silent(&f.rn, 0x55, (const uint8_t[]){0x00}, 1));
  CHECK(rnc_rnode_radio_on(&f.rn));
  CHECK_EQ(rnc_rnode_reset_requested(&f.rn), 0);
  CHECK(silent(&f.rn, 0x55, (const uint8_t[]){0xF8}, 1)); /* restart the device */
  CHECK(!rnc_rnode_radio_on(&f.rn));
  CHECK_EQ(rnc_rnode_reset_requested(&f.rn), 1); /* the owner reboots the board */
  CHECK_EQ(rnc_rnode_reset_requested(&f.rn), 0); /* reported once */
}

static size_t count_ready(const uint8_t *buf, size_t len) {
  size_t pos = 0, plen, count = 0;
  uint8_t cmd, payload[600];
  while (next_frame(buf, len, &pos, &cmd, payload, &plen))
    if (cmd == 0x0F)
      count++;
  return count;
}
static void test_flow_control(void) {
  static duo d;
  uint8_t pkt[500];
  unsigned i;
  size_t ready_before;
  const unsigned fit = RNC_LORA_TXQ_BYTES / sizeof(pkt);
  duo_init(&d);
  d.host_out_len = 0;
  fill_pattern(pkt, sizeof(pkt));
  /* READY follows each packet that leaves room for another of any size */
  for (i = 0; i < fit; i++)
    host_sends_packet(&d, pkt, sizeof(pkt));
  d.host_out_len += rnc_rnode_pull(&d.f.rn, d.host_out, sizeof(d.host_out));
  CHECK_EQ(count_ready(d.host_out, d.host_out_len), fit - 1u);
  CHECK_EQ(d.f.rn.stats.drops_queue, 0);
  /* a packet beyond the queue is dropped and counted, with no READY */
  ready_before = count_ready(d.host_out, d.host_out_len);
  host_sends_packet(&d, pkt, sizeof(pkt));
  d.host_out_len += rnc_rnode_pull(&d.f.rn, d.host_out + d.host_out_len, sizeof(d.host_out) - d.host_out_len);
  CHECK_EQ(count_ready(d.host_out, d.host_out_len), ready_before);
  CHECK_EQ(d.f.rn.stats.drops_queue, 1);
  /* once there is room for a full-size packet again (two of these have to go), READY comes */
  duo_run(&d, 10000);
  d.host_out_len += rnc_rnode_pull(&d.f.rn, d.host_out + d.host_out_len, sizeof(d.host_out) - d.host_out_len);
  CHECK(count_ready(d.host_out, d.host_out_len) > ready_before);
}

/* a host without flow control sends a burst: it is queued, not lost */
static void test_burst_without_flow_control(void) {
  static duo d;
  uint8_t pkt[118];
  unsigned i;
  duo_init(&d);
  fill_pattern(pkt, sizeof(pkt));
  for (i = 0; i < 20; i++)
    host_sends_packet(&d, pkt, sizeof(pkt));
  CHECK_EQ(d.f.rn.stats.drops_queue, 0);
  duo_run(&d, 30000);
  CHECK_EQ(d.f.rn.li->stats.tx_packets, 20);
}

/* ---- boot window and radio preparation (Task 6) ----------------------------------- */

static void test_boot_window(void) {
  rnc_rnode_window window;
  rnc_rnode rn;
  uint8_t out[64];
  size_t i, n;
  const uint8_t detect[] = {FEND, 0x08, 0x73, FEND};
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0x42);
  rnc_rnode_window_init(&window);
  /* a host's DETECT during the window is answered at once (a host that resets the board by
   * opening the port gives up after a fraction of a second) and is not a console request */
  for (i = 0; i < sizeof(detect); i++)
    CHECK_EQ(rnc_rnode_window_feed(&window, &rn, detect[i], 1000), 0);
  n = rnc_rnode_pull(&rn, out, sizeof(out));
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  /* the console line is recognised by its terminator; the module has seen only noise */
  for (i = 0; i < 10; i++)
    CHECK_EQ(rnc_rnode_window_feed(&window, &rn, (uint8_t)"rnc-config"[i], 1000), 0);
  CHECK_EQ(rnc_rnode_window_feed(&window, &rn, '\n', 1000), 1);
  CHECK_EQ(rn.stats.frames_bad, 0);
  n = EXCHANGE(&rn, out, FEND, 0x08, 0x73, FEND); /* and still answers a clean frame */
  CHECK_BYTES(out, n, FEND, 0x08, 0x46, FEND);
  /* a CR terminated line works too, a near miss and a too long line do not */
  rnc_rnode_window_init(&window);
  for (i = 0; i < 10; i++)
    (void)rnc_rnode_window_feed(&window, NULL, (uint8_t)"rnc-config"[i], 0);
  CHECK_EQ(rnc_rnode_window_feed(&window, NULL, '\r', 0), 1);
  rnc_rnode_window_init(&window);
  for (i = 0; i < 9; i++)
    (void)rnc_rnode_window_feed(&window, NULL, (uint8_t)"rnc-confi"[i], 0);
  CHECK_EQ(rnc_rnode_window_feed(&window, NULL, '\n', 0), 0);
  for (i = 0; i < 30; i++)
    (void)rnc_rnode_window_feed(&window, NULL, (uint8_t)"rnc-config"[i % 10], 0);
  CHECK_EQ(rnc_rnode_window_feed(&window, NULL, '\n', 0), 0);
}

static void test_prepare_for_host(void) {
  sim_medium med;
  sim_board a;
  rnc_radio r;
  const rnc_board *board = rnc_board_find("lilygo_t_echo");
  uint8_t sf_min = 0;
  int8_t txp_max = 0;
  CHECK(board && board->supported);
  sim_medium_init(&med, 7);
  sim_board_init(&a, &med, 1262, 1, 100);
  /* prepared for a host: the drivers are bound, nothing is started, the chip is not touched */
  CHECK_EQ(rnc_radio_prepare_host(&r, board, &a.m126.hal, 100, NULL, NULL), RNC_RADIO_OK);
  CHECK(!rnc_lora_if_up(&r.li));
  CHECK_EQ(a.m126.have_freq, 0);
  CHECK_EQ(r.li.budget.budget_ms, 36000);
  rnc_radio_limits(board, &sf_min, &txp_max);
  CHECK_EQ(sf_min, 5);
  CHECK_EQ(txp_max, board->max_txp_dbm);
  CHECK_EQ(rnc_radio_prepare_host(&r, board, NULL, 100, NULL, NULL), RNC_RADIO_BOARD_UNSUPPORTED);
  CHECK_EQ(rnc_radio_prepare_host(&r, NULL, &a.m126.hal, 100, NULL, NULL), RNC_RADIO_BOARD_UNSUPPORTED);
  {
    const rnc_board *sx1276 = rnc_board_find("heltec_wifi_lora_32_V2");
    CHECK(sx1276);
    rnc_radio_limits(sx1276, &sf_min, &txp_max);
    CHECK_EQ(sf_min, 7);
  }
}

/* ---- byte transports (Task 9) ------------------------------------------------------ */
typedef struct stub_io {
  uint8_t in[256], out[256];
  size_t in_len, in_pos, out_len;
} stub_io;
static int stub_read(void *ctx, uint8_t *buf, size_t cap) {
  stub_io *s = ctx;
  size_t n = s->in_len - s->in_pos < cap ? s->in_len - s->in_pos : cap;
  memcpy(buf, s->in + s->in_pos, n);
  s->in_pos += n;
  return (int)n;
}
static int stub_write(void *ctx, const uint8_t *data, size_t n) {
  stub_io *s = ctx;
  memcpy(s->out + s->out_len, data, n);
  s->out_len += n;
  return (int)n;
}
static void test_two_transports(void) {
  rnc_rnode rn;
  stub_io usb, ble;
  rnc_rnode_io iou = {stub_read, stub_write, &usb}, iob = {stub_read, stub_write, &ble};
  const uint8_t detect[] = {FEND, 0x08, 0x73, FEND, FEND, 0x50, 0x00, FEND};
  memset(&usb, 0, sizeof(usb));
  memset(&ble, 0, sizeof(ble));
  rnc_rnode_init(&rn, NULL, 0x70, 0x71, 0x42);
  memcpy(usb.in, detect, sizeof(detect));
  usb.in_len = sizeof(detect);
  CHECK_EQ(rnc_rnode_pump(&rn, &iou, 1000), 9); /* DETECT reply (4) + version reply (5) */
  CHECK_BYTES(usb.out, usb.out_len, FEND, 0x08, 0x46, FEND, FEND, 0x50, 1, 74, FEND);
  /* the same module, another transport: the same commands give the same replies, on that one */
  memcpy(ble.in, detect, sizeof(detect));
  ble.in_len = sizeof(detect);
  CHECK_EQ(rnc_rnode_pump(&rn, &iob, 2000), 9);
  CHECK_BYTES(ble.out, ble.out_len, FEND, 0x08, 0x46, FEND, FEND, 0x50, 1, 74, FEND);
  CHECK_EQ(usb.out_len, 9); /* nothing more went to the first transport */
  CHECK_EQ(rnc_rnode_pump(&rn, &iob, 3000), 0); /* idle */
}

/* Review fix 1: a radio the host was told is off never starts again by itself */
static void test_no_restart_after_refusal(void) {
  fixture f;
  uint8_t reply[64];
  size_t n;
  unsigned t;
  fixture_init(&f, 1262, 5, 22);
  configure_all(&f);
  f.a.m126.absent = 1; /* the chip does not answer */
  n = send_cmd(&f.rn, 6, (const uint8_t[]){1}, 1, reply, sizeof(reply));
  CHECK_BYTES(reply, n, FEND, 6, 0, FEND);
  f.a.m126.absent = 0; /* it comes back; nothing may restart the radio */
  for (t = 0; t < 20000; t += 10) {
    f.med.now_us += 10000u;
    sim_medium_advance(&f.med);
    rnc_rnode_step(&f.rn, f.med.now_us);
  }
  CHECK(!rnc_lora_if_up(&f.a.li));
  CHECK(!rnc_rnode_radio_on(&f.rn));
  /* the same while running: a change the chip refuses turns the radio off and says so */
  configure_all(&f);
  CHECK(set_u8(&f.rn, 6, 1));
  CHECK(rnc_rnode_radio_on(&f.rn));
  f.a.m126.absent = 1;
  n = send_cmd(&f.rn, 4, (const uint8_t[]){9}, 1, reply, sizeof(reply));
  CHECK_BYTES(reply, n, FEND, 4, 9, FEND, FEND, 6, 0, FEND);
  f.a.m126.absent = 0;
  for (t = 0; t < 20000; t += 10) {
    f.med.now_us += 10000u;
    sim_medium_advance(&f.med);
    rnc_rnode_step(&f.rn, f.med.now_us);
  }
  CHECK(!rnc_lora_if_up(&f.a.li));
  CHECK(!rnc_rnode_radio_on(&f.rn));
}

/* Review fix 5: a value the chip cannot do is not echoed */
static void test_chip_limits(void) {
  fixture f;
  uint8_t b[4];
  fixture_init(&f, 1262, 5, 22);
  put32(b, 140000000u); /* inside the generic band, below the SX1262's 150 MHz */
  CHECK(silent(&f.rn, 1, b, 4));
  put32(b, 970000000u); /* above its 960 MHz */
  CHECK(silent(&f.rn, 1, b, 4));
  CHECK(set_u32(&f.rn, 1, 868100000u));
  fixture_init(&f, 1276, 7, 20);
  CHECK(set_u32(&f.rn, 1, 140000000u)); /* an SX1276 takes the whole band */
}

/* Review fix 2: READY is owed whenever a full queue gets room again, whatever freed it */
static void test_ready_after_queue_wipe(void) {
  static duo d;
  uint8_t pkt[500];
  unsigned i;
  const unsigned fit = RNC_LORA_TXQ_BYTES / sizeof(pkt);
  duo_init(&d);
  fill_pattern(pkt, sizeof(pkt));
  for (i = 0; i < fit; i++)
    host_sends_packet(&d, pkt, sizeof(pkt));
  d.host_out_len = rnc_rnode_pull(&d.f.rn, d.host_out, sizeof(d.host_out));
  CHECK_EQ(count_ready(d.host_out, d.host_out_len), fit - 1u); /* the queue is full */
  CHECK(set_u8(&d.f.rn, 4, 9)); /* a new setting wipes the queue: it did not go out */
  d.host_out_len = 0;
  duo_run(&d, 20);
  CHECK_EQ(count_ready(d.host_out, d.host_out_len), 1);
}

int main(void) {
  test_identity_commands();
  test_escaping();
  test_malformed_input();
  test_settings_and_state();
  test_invalid_values();
  test_airtime_locks();
  test_data_path();
  test_channel_figures();
  test_channel_busy_hour();
  test_channel_reports();
  test_battery_from_voltage();
  test_battery_from_axp2101();
  test_sensor_reports();
  test_data_before_radio_on();
  test_reset_drops_everything();
  test_flow_control();
  test_burst_without_flow_control();
  test_reset_restores_default_budget();
  test_leave_and_reset();
  test_boot_window();
  test_prepare_for_host();
  test_two_transports();
  test_no_restart_after_refusal();
  test_chip_limits();
  test_ready_after_queue_wipe();
  if (failures) {
    fprintf(stderr, "test_rnode: %d failure(s)\n", failures);
    return 1;
  }
  puts("test_rnode: all checks passed");
  return 0;
}

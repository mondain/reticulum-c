#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <time.h>
#include <reticulum_c/rnc_host.h>
#include <reticulum_c/rnc_transfer.h>
#include <reticulum_c/rnc_log.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d %s errno=%d\n", __FILE__, __LINE__, #x, errno);   \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static rnc_result random_bytes(void *v, uint8_t *out, size_t n) {
  unsigned *s = v;
  size_t i;
  for (i = 0; i < n; ++i)
    out[i] = (uint8_t)(*s)++;
  return RNC_OK;
}
static void codecs(void) {
  uint8_t data[] = {0xc0, 0xdb, 0x7e, 0x7d, 1, 2}, frame[RNC_HOST_FRAME_MAX],
          out[100], command = 0;
  size_t n, m, i;
  unsigned mode;
  rnc_host_framer f = {0};
  for (mode = RNC_HOST_HDLC; mode <= RNC_HOST_KISS_FRAMING; ++mode) {
    memset(&f, 0, sizeof(f));
    CHECK(rnc_host_frame_encode((rnc_host_framing)mode, 0x05, data,
                                sizeof(data), frame, sizeof(frame),
                                &n) == RNC_OK);
    for (i = 0; i < n; ++i) {
      rnc_result r = rnc_host_frame_feed(&f, (rnc_host_framing)mode, frame[i],
                                         &command, out, sizeof(out), &m);
      CHECK(r == (i == n - 1 ? RNC_OK : RNC_AGAIN));
    }
    CHECK(m == sizeof(data) && !memcmp(data, out, m) &&
          command == (mode == RNC_HOST_HDLC ? 0 : 5));
    memset(out, 0xa5, sizeof(out));
    CHECK(rnc_host_frame_encode((rnc_host_framing)mode, 0, data, sizeof(data),
                                out, 1, &n) == RNC_NO_SPACE &&
          n == 0 && out[0] == 0xa5);
  }
  CHECK(rnc_host_auto_group("reticulum", out) == RNC_OK && out[0] == 0xff &&
        out[1] == 0x12 && out[2] == 0 && out[3] == 0);
  /* the multicast type and scope nibbles: permanent/temporary and link/admin/site/organisation/global */
  {
    uint8_t base[16];
    CHECK(rnc_host_auto_group("reticulum", base) == RNC_OK);
    CHECK(rnc_host_auto_group_ex("reticulum", 0, RNC_AUTO_SCOPE_LINK, out) == RNC_OK && !memcmp(out, base, 16));
    CHECK(rnc_host_auto_group_ex("reticulum", 1, RNC_AUTO_SCOPE_LINK, out) == RNC_OK && out[1] == 0x02 &&
          !memcmp(out + 2, base + 2, 14));
    CHECK(rnc_host_auto_group_ex("reticulum", 0, RNC_AUTO_SCOPE_ADMIN, out) == RNC_OK && out[1] == 0x14);
    CHECK(rnc_host_auto_group_ex("reticulum", 0, RNC_AUTO_SCOPE_SITE, out) == RNC_OK && out[1] == 0x15);
    CHECK(rnc_host_auto_group_ex("reticulum", 0, RNC_AUTO_SCOPE_ORGANISATION, out) == RNC_OK && out[1] == 0x18);
    CHECK(rnc_host_auto_group_ex("reticulum", 1, RNC_AUTO_SCOPE_GLOBAL, out) == RNC_OK && out[1] == 0x0e);
    CHECK(rnc_host_auto_group_ex("reticulum", 0, 3u, out) == RNC_INVALID);
  }
  /* device selection: `devices` restricts, `ignored_devices` excludes, lo0 is always skipped */
  CHECK(rnc_host_auto_device_allowed(NULL, NULL, "eth0") && rnc_host_auto_device_allowed("", "", "wlan0"));
  CHECK(rnc_host_auto_device_allowed("eth0, wlan0", NULL, "wlan0") &&
        !rnc_host_auto_device_allowed("eth0, wlan0", NULL, "eth1") &&
        !rnc_host_auto_device_allowed("eth0,wlan0", NULL, "eth"));
  CHECK(!rnc_host_auto_device_allowed(NULL, "docker0, veth1", "docker0") &&
        rnc_host_auto_device_allowed(NULL, "docker0, veth1", "eth0"));
  CHECK(!rnc_host_auto_device_allowed("eth0", "eth0", "eth0") && !rnc_host_auto_device_allowed(NULL, NULL, "lo0"));
  CHECK(rnc_host_auto_token("reticulum", "fe80::1", out) == RNC_OK);
  {
    uint8_t expected[32];
    CHECK(rnc_hash("reticulumfe80::1", 16, expected) == RNC_OK &&
          !memcmp(out, expected, 32));
  }
  CHECK(rnc_host_auto_token("reticulum", "garbage", out) == RNC_INVALID);
  puts("host codec tests passed");
}
/* The reference's shared instance listens on an abstract Unix socket "\0rns/<instance_name>": a listener and a
 * client on it exchange an announce like two TCP hosts, the name is claimed while it is listening, and bad names
 * are refused. */
static void unix_socket(void) {
#ifdef __linux__
  unsigned ar = 0, br = 90;
  uint8_t key[64] = {0}, dest[16];
  rnc_identity ai, bi;
  rnc_node *a, *b;
  rnc_host *ah, *bh, *ch;
  rnc_host_config cfg = {0};
  rnc_host_status st;
  rnc_route route;
  struct sockaddr_storage addr;
  char name[48];
  unsigned i;
  int found = 0;
  size_t len;
  /* the address: a leading NUL, "rns/<name><suffix>", and the length covers exactly that */
  len = rnc_host_abstract_address("default", "/rpc", &addr, sizeof(addr));
  CHECK(len == offsetof(struct sockaddr_un, sun_path) + 1 + strlen("rns/default/rpc"));
  CHECK(((struct sockaddr_un *)&addr)->sun_family == AF_UNIX && ((struct sockaddr_un *)&addr)->sun_path[0] == 0 &&
        !memcmp(((struct sockaddr_un *)&addr)->sun_path + 1, "rns/default/rpc", strlen("rns/default/rpc")));
  CHECK(rnc_host_abstract_address("default", NULL, &addr, sizeof(addr)) ==
        offsetof(struct sockaddr_un, sun_path) + 1 + strlen("rns/default"));
  CHECK(rnc_host_abstract_address("", "", &addr, sizeof(addr)) == 0 &&
        rnc_host_abstract_address(NULL, "", &addr, sizeof(addr)) == 0 &&
        rnc_host_abstract_address("default", "", &addr, 4) == 0);
  {
    char too_long[RNC_HOST_UNIX_NAME_MAX + 2];
    memset(too_long, 'n', sizeof(too_long));
    too_long[sizeof(too_long) - 1] = 0;
    CHECK(rnc_host_abstract_address(too_long, "", &addr, sizeof(addr)) == 0);
  }
  CHECK(snprintf(name, sizeof(name), "rnc-test-%d", (int)getpid()) > 0);
  CHECK(rnc_identity_from_private(&ai, key) == RNC_OK);
  key[0] = 3;
  CHECK(rnc_identity_from_private(&bi, key) == RNC_OK);
  a = rnc_node_new(&ai, 0, random_bytes, &ar);
  b = rnc_node_new(&bi, 0, random_bytes, &br);
  CHECK(a && b);
  ah = rnc_host_new(a);
  bh = rnc_host_new(b);
  ch = rnc_host_new(a);
  CHECK(ah && bh && ch);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.unix_name = name;
  CHECK(rnc_host_add(ah, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(ah, 1, &st) == RNC_OK && st.online && st.bound_port == 0);
  CHECK(rnc_host_add(ch, 3, &cfg) != RNC_OK); /* the name is taken while it is listening */
  cfg.kind = RNC_HOST_TCP_CONNECT;
  CHECK(rnc_host_add(bh, 2, &cfg) == RNC_OK);
  CHECK(rnc_node_add_destination(b, &bi, "reticulum_c.host.unix", NULL, 0, dest) == RNC_OK);
  for (i = 0; i < 1000 && !found; ++i) {
    rnc_host_event event;
    CHECK(rnc_host_step(ah, 0, 1700000000, 100 + i) == RNC_OK);
    CHECK(rnc_host_step(bh, 1, 1700000000, 100 + i) == RNC_OK);
    while (rnc_host_poll(ah, &event) == RNC_OK) {
    }
    while (rnc_host_poll(bh, &event) == RNC_OK) {
    }
    if (i == 5)
      CHECK(rnc_node_announce(b, dest, 1700000000, 105) == RNC_OK);
    found = rnc_node_lookup(a, dest, 100 + i, &route) == RNC_OK;
  }
  CHECK(found && route.interface_id >= 0x80000000u);
  /* a bad name is refused rather than listening somewhere else */
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.unix_name = "";
  cfg.address = "127.0.0.1"; /* an empty name falls back to the address */
  CHECK(rnc_host_add(ch, 4, &cfg) == RNC_OK);
  rnc_host_free(ch);
  {
    char too_long[RNC_HOST_UNIX_NAME_MAX + 2];
    rnc_host *dh = rnc_host_new(a);
    memset(too_long, 'n', sizeof(too_long));
    too_long[sizeof(too_long) - 1] = 0;
    cfg.unix_name = too_long;
    CHECK(dh && rnc_host_add(dh, 5, &cfg) == RNC_INVALID);
    rnc_host_free(dh);
  }
  rnc_host_free(bh);
  rnc_host_free(ah);
  /* the name is free again once the listener is gone */
  {
    rnc_host *again = rnc_host_new(a);
    cfg.unix_name = name;
    CHECK(again && rnc_host_add(again, 6, &cfg) == RNC_OK);
    rnc_host_free(again);
  }
  rnc_node_free(a);
  rnc_node_free(b);
  puts("host Unix socket tests passed");
#else
  rnc_host_config cfg = {0};
  rnc_node *n;
  rnc_host *h;
  rnc_identity id;
  uint8_t key[64] = {0};
  unsigned r = 0;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  n = rnc_node_new(&id, 0, random_bytes, &r);
  h = n ? rnc_host_new(n) : NULL;
  CHECK(h);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.unix_name = "default";
  CHECK(rnc_host_add(h, 1, &cfg) == RNC_UNSUPPORTED); /* abstract sockets are a Linux feature */
  rnc_host_free(h);
  rnc_node_free(n);
  puts("host Unix socket tests passed (unsupported here)");
#endif
}
/* ---- backpressure: ingress control on peers that connected to this host, and egress control ---- */
typedef struct bp {
  rnc_node *node;
  rnc_host *host;
  rnc_identity id;
  unsigned seed;
  uint64_t now;
  uint16_t port;
  uint8_t destination[16];
} bp;
static void bp_step(bp *b, unsigned ms) {
  rnc_host_step(b->host, 0, 1700000000, b->now += ms);
}
static void bp_setup(bp *b) {
  rnc_host_config cfg = {0};
  rnc_host_status st;
  uint8_t key[64] = {0};
  memset(b, 0, sizeof(*b));
  b->seed = 5;
  key[10] = key[40] = 9;
  CHECK(rnc_identity_from_private(&b->id, key) == RNC_OK);
  b->node = rnc_node_new(&b->id, 1, random_bytes, &b->seed); /* a transport node: it relays */
  b->host = b->node ? rnc_host_new(b->node) : NULL;
  CHECK(b->host);
  CHECK(rnc_node_add_destination(b->node, &b->id, "reticulum_c.bp.local", NULL, 0, b->destination) == RNC_OK);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  CHECK(rnc_host_add(b->host, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(b->host, 1, &st) == RNC_OK && st.bound_port);
  b->port = st.bound_port;
  b->now = 1000;
}
static int bp_connect(bp *b, int rcvbuf) {
  struct sockaddr_in a;
  int fd = socket(AF_INET, SOCK_STREAM, 0), flags;
  CHECK(fd >= 0);
  if (rcvbuf)
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)));
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(b->port);
  CHECK(!connect(fd, (struct sockaddr *)&a, sizeof(a)));
  flags = fcntl(fd, F_GETFL);
  CHECK(!fcntl(fd, F_SETFL, flags | O_NONBLOCK));
  bp_step(b, 10);
  bp_step(b, 10);
  return fd;
}
/* the interface the host made for the n-th peer that connected */
static uint32_t bp_peer(unsigned n) { return 0x80000000u + n; }
static void bp_send_data(int fd, const uint8_t destination[16], unsigned count, unsigned payload) {
  unsigned i;
  for (i = 0; i < count; ++i) {
    rnc_packet p = {0};
    uint8_t raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
    size_t n, m;
    memcpy(p.destination, destination, 16);
    p.data_size = payload;
    memset(p.data, (int)i, payload);
    CHECK(rnc_packet_encode(&p, raw, sizeof(raw), &n) == RNC_OK &&
          rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
    CHECK(write(fd, framed, m) == (ssize_t)m);
  }
}
static void bp_drain_events(bp *b) {
  rnc_host_event e;
  while (rnc_host_poll(b->host, &e) == RNC_OK) {
  }
}
static void ingress_control_test(void) {
  bp b;
  int a, quiet, idle;
  rnc_host_status sa, sq, si;
  uint64_t before, before_quiet;
  unsigned i;
  bp_setup(&b);
  a = bp_connect(&b, 0);
  quiet = bp_connect(&b, 0);
  idle = bp_connect(&b, 0);
  (void)idle;
  /* a floods, the second sends a few; nobody takes the events, so the queue behind the host deepens */
  bp_send_data(quiet, b.destination, 3, 20);
  bp_send_data(a, b.destination, 400, 20);
  for (i = 0; i < 60; ++i)
    bp_step(&b, 10); /* more than one 250 ms look */
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &sa) == RNC_OK && rnc_host_get_status(b.host, bp_peer(1), &sq) == RNC_OK &&
        rnc_host_get_status(b.host, bp_peer(2), &si) == RNC_OK);
  CHECK(sa.ingress_gated && sa.ingress_throttles == 1); /* the busiest producer is held */
  CHECK(!sq.ingress_gated && !si.ingress_gated && sq.ingress_throttles == 0);
  /* while it is held, what it sends is not read */
  before = sa.rx_packets;
  bp_send_data(a, b.destination, 50, 20);
  for (i = 0; i < 40; ++i) {
    struct timespec t = {0, 2000000};
    nanosleep(&t, NULL); /* let the bytes reach the host's socket, where they stay unread */
    bp_step(&b, 10);
  }
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &sa) == RNC_OK && sa.rx_packets == before);
  /* the application catches up: the peers that are not held are read again at once */
  bp_drain_events(&b);
  before_quiet = sq.rx_packets;
  bp_send_data(quiet, b.destination, 2, 20);
  for (i = 0; i < 200; ++i) { /* real time passes too: a socket may take a moment to hand its bytes over */
    struct timespec t = {0, 5000000};
    nanosleep(&t, NULL);
    bp_step(&b, 10);
    CHECK(rnc_host_get_status(b.host, bp_peer(1), &sq) == RNC_OK);
    if (sq.rx_packets >= before_quiet + 2)
      break;
  }
  CHECK(sq.rx_packets >= before_quiet + 2); /* more if one was waiting for room */
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &sa) == RNC_OK && sa.ingress_gated);
  /* below the low mark the hold is lifted, but only once its time is up */
  for (i = 0; i < 40; ++i) { /* 10 s: shorter than the hold, which is a window times 48 */
    bp_step(&b, 250);
    bp_drain_events(&b);
  }
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &sa) == RNC_OK && sa.ingress_gated);
  /* the hold is the window times 48 times 1.5, a little over 20 seconds here */
  for (i = 0; i < 160 && sa.ingress_gated; ++i) {
    bp_step(&b, 250);
    bp_drain_events(&b);
    CHECK(rnc_host_get_status(b.host, bp_peer(0), &sa) == RNC_OK);
  }
  CHECK(!sa.ingress_gated && sa.ingress_throttles == 1);
  for (i = 0; i < 40; ++i)
    bp_step(&b, 10);
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &sa) == RNC_OK && sa.rx_packets > before); /* reading went on */
  close(a);
  close(quiet);
  close(idle);
  rnc_host_free(b.host);
  rnc_node_free(b.node);
  rnc_identity_clear(&b.id);
  puts("host ingress control tests passed");
}
/* a peer that stops reading is first held for a while, then stalled (its packets dropped so the rest of the node
 * goes on), then dropped as a connection */
static void bp_flood(bp *b, int healthy, uint64_t *received, unsigned count, unsigned step_ms) {
  unsigned i;
  char buf[8192];
  for (i = 0; i < count; ++i) {
    rnc_packet p = {0};
    rnc_result r;
    p.flags = (uint8_t)(RNC_GROUP << 2); /* broadcast to every interface; no route or proof table is involved */
    memcpy(p.destination, b->destination, 16);
    p.data_size = 400;
    memset(p.data, (int)i, p.data_size);
    r = rnc_node_send(b->node, &p, 1700000000, b->now);
    CHECK(r == RNC_OK || r == RNC_AGAIN);
    bp_step(b, step_ms);
    bp_drain_events(b);
    for (;;) {
      ssize_t got = read(healthy, buf, sizeof(buf));
      if (got <= 0)
        break;
      *received += (uint64_t)got;
    }
  }
}
static void egress_control_test(void) {
  bp b;
  int stuck, healthy;
  rnc_host_status ss, hs;
  unsigned i;
  uint64_t received = 0, before;
  bp_setup(&b);
  stuck = bp_connect(&b, 2048); /* a small receive window: the host's side fills up quickly */
  healthy = bp_connect(&b, 0);
  /* a flood both of them are sent; only the healthy one reads. The stuck peer's queue fills, the node waits for it
   * a few seconds (the healthy peer sees nothing new meanwhile), then the peer counts as stalled and the node goes on */
  for (i = 0; i < 60 && !(rnc_host_get_status(b.host, bp_peer(0), &ss) == RNC_OK && ss.tx_stalled); ++i)
    bp_flood(&b, healthy, &received, 500, 2);
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &ss) == RNC_OK && ss.tx_stalled && ss.queued_frames >= 24);
  before = received;
  bp_flood(&b, healthy, &received, 100, 5);
  bp_step(&b, 10);
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &ss) == RNC_OK && ss.dropped_packets > 0); /* dropped, not held */
  CHECK(received >= before + 50u * 400u);                                                  /* the other kept receiving */
  CHECK(rnc_host_get_status(b.host, bp_peer(1), &hs) == RNC_OK && !hs.tx_stalled && hs.dropped_packets == 0);
  /* twelve seconds without a byte drained and the connection is dropped, the healthy one untouched */
  /* there is more to send all along: its socket may still take some */
  for (i = 0; i < 2000 && rnc_host_get_status(b.host, bp_peer(0), &ss) == RNC_OK; ++i)
    bp_flood(&b, healthy, &received, 10, 10);
  CHECK(rnc_host_get_status(b.host, bp_peer(0), &ss) != RNC_OK);
  CHECK(rnc_host_get_status(b.host, bp_peer(1), &hs) == RNC_OK && hs.online);
  close(stuck);
  close(healthy);
  rnc_host_free(b.host);
  rnc_node_free(b.node);
  rnc_identity_clear(&b.id);
  puts("host egress control tests passed");
}
/* ---- connections that take every place, or stop the node, without doing anything ---- */
static uint16_t bp_listen(bp *b, uint32_t id, int local) {
  rnc_host_config cfg = {0};
  rnc_host_status st;
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  cfg.local = local;
  CHECK(rnc_host_add(b->host, id, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(b->host, id, &st) == RNC_OK && st.bound_port);
  return st.bound_port;
}
/* a connection from a given loopback address (0: the usual one) to a port */
static int bp_connect_from(bp *b, uint16_t port, uint32_t from) {
  struct sockaddr_in a;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  if (from) {
    a.sin_addr.s_addr = htonl(from);
    CHECK(!bind(fd, (struct sockaddr *)&a, sizeof(a)));
  }
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(port);
  CHECK(!connect(fd, (struct sockaddr *)&a, sizeof(a)));
  CHECK(!fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK));
  bp_step(b, 10);
  bp_step(b, 10);
  return fd;
}
/* whether the host still holds its side of a connection */
static int bp_open(bp *b, int fd) {
  char buf[4096];
  ssize_t got;
  bp_step(b, 10);
  while ((got = read(fd, buf, sizeof(buf))) > 0) {
  }
  return got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}
static void bp_speak(bp *b, int fd) {
  bp_send_data(fd, b->destination, 1, 20);
  bp_step(b, 10);
  bp_step(b, 10);
  bp_drain_events(b);
}
static void bp_free(bp *b) {
  rnc_host_free(b->host);
  rnc_node_free(b->node);
  rnc_identity_clear(&b->id);
}
/* every place taken by connections that say nothing: the oldest of those makes way, one that has spoken does not */
static void idle_connections_test(void) {
  bp b;
  int fd[RNC_NODE_INTERFACES], more, i;
  const int n = (int)RNC_NODE_INTERFACES;
  bp_setup(&b);
  for (i = 0; i < n; ++i) {
    fd[i] = bp_connect(&b, 0);
    bp_drain_events(&b);
  }
  bp_speak(&b, fd[0]);
  more = bp_connect(&b, 0);
  CHECK(bp_open(&b, more));
  CHECK(bp_open(&b, fd[0]) && !bp_open(&b, fd[1]));
  for (i = 2; i < n; ++i)
    CHECK(bp_open(&b, fd[i]));
  /* however many of them come */
  for (i = 0; i < 3 * n; ++i) {
    int idle = bp_connect(&b, 0);
    bp_drain_events(&b);
    CHECK(bp_open(&b, idle) && bp_open(&b, fd[0]));
    close(idle);
  }
  /* all have spoken, and all from one address: there is no reason to prefer the newcomer */
  close(more);
  for (i = 1; i < n; ++i)
    close(fd[i]);
  for (i = 0; i < 5; ++i)
    bp_step(&b, 10);
  bp_drain_events(&b);
  for (i = 1; i < n; ++i) {
    fd[i] = bp_connect(&b, 0);
    bp_speak(&b, fd[i]);
  }
  more = bp_connect(&b, 0);
  CHECK(!bp_open(&b, more));
  for (i = 0; i < n; ++i)
    CHECK(bp_open(&b, fd[i]));
  close(more);
#ifdef __linux__ /* the whole of 127/8 is the loopback interface */
  /* a newcomer from another address is let in at the expense of the address that holds the most places... */
  more = bp_connect_from(&b, b.port, 0x7f000002);
  bp_speak(&b, more);
  CHECK(bp_open(&b, more) && !bp_open(&b, fd[0]));
  /* ...which does not win them back */
  close(fd[0]);
  fd[0] = bp_connect(&b, 0);
  CHECK(!bp_open(&b, fd[0]) && bp_open(&b, more));
  close(more);
#endif
  for (i = 0; i < n; ++i)
    close(fd[i]);
  bp_free(&b);
  puts("host idle connections tests passed");
}
static void bp_send_packet(int fd, const rnc_packet *p) {
  uint8_t raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  size_t n, m;
  CHECK(rnc_packet_encode(p, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
  CHECK(write(fd, framed, m) == (ssize_t)m);
}
static void bp_settle(bp *b) {
  unsigned i;
  for (i = 0; i < 100; ++i) {
    bp_step(b, 10);
    bp_drain_events(b);
  }
}
static rnc_packet bp_announce(bp *b) {
  rnc_identity id;
  rnc_packet p;
  CHECK(rnc_identity_generate(&id, random_bytes, &b->seed) == RNC_OK);
  CHECK(rnc_announce_create(&id, "reticulum_c.bp.peer", NULL, 0, 1700000000, random_bytes, &b->seed, &p) == RNC_OK);
  rnc_identity_clear(&id);
  return p;
}
/* more packets to pass on than the node can remember: every connection is still read */
static void full_tables_test(void) {
  bp b;
  int peer, other;
  unsigned i;
  rnc_packet far, p = {0}, late[2];
  rnc_route route;
  rnc_host_status st;
  bp_setup(&b);
  peer = bp_connect(&b, 0);
  other = bp_connect(&b, 0);
  far = bp_announce(&b);
  bp_send_packet(other, &far);
  bp_settle(&b);
  CHECK(rnc_node_lookup(b.node, far.destination, b.now, &route) == RNC_OK);
  p.flags = 0x40;
  memcpy(p.destination, far.destination, 16);
  memcpy(p.transport_id, b.id.hash, 16);
  p.data_size = 4;
  for (i = 0; i < 300; ++i) {
    memcpy(p.data, &i, 4);
    bp_send_packet(peer, &p);
  }
  for (i = 0; i < 4; ++i) /* one packet goes out a step, and none is lost */
    bp_settle(&b);
  CHECK(rnc_host_get_status(b.host, bp_peer(1), &st) == RNC_OK && st.tx_packets >= 300 && !st.dropped_packets);
  for (i = 0; i < 2; ++i) {
    late[i] = bp_announce(&b);
    bp_send_packet(i ? other : peer, &late[i]);
    bp_settle(&b);
    CHECK(rnc_node_lookup(b.node, late[i].destination, b.now, &route) == RNC_OK);
  }
  close(peer);
  close(other);
  bp_free(&b);
  puts("host full tables tests passed");
}
/* the programs of this machine are never shut out by peers from the network */
static void local_place_test(void) {
  bp b;
  int fd[RNC_NODE_INTERFACES], mine[2], i;
  const int n = (int)RNC_NODE_INTERFACES;
  uint16_t local;
  bp_setup(&b);
  local = bp_listen(&b, 2, 1);
  for (i = 0; i < n; ++i) {
    fd[i] = bp_connect(&b, 0);
    bp_speak(&b, fd[i]);
  }
  mine[0] = bp_connect_from(&b, local, 0);
  CHECK(bp_open(&b, mine[0]) && !bp_open(&b, fd[0]));
  bp_drain_events(&b);
  mine[1] = bp_connect_from(&b, local, 0);
  CHECK(bp_open(&b, mine[1]) && bp_open(&b, mine[0]) && !bp_open(&b, fd[1]));
  bp_drain_events(&b);
  close(fd[0]);
  fd[0] = bp_connect(&b, 0); /* and a peer does not take a place back from them, though they have said nothing */
  CHECK(!bp_open(&b, fd[0]) && bp_open(&b, mine[0]) && bp_open(&b, mine[1]));
  for (i = 0; i < n; ++i)
    close(fd[i]);
  close(mine[0]);
  close(mine[1]);
  bp_free(&b);
  puts("host local place tests passed");
}
/* a server with a small receive window that this host connects to; its side of the connection */
static int bp_outgoing(bp *b, uint32_t id, int *listener) {
  struct sockaddr_in a = {0};
  socklen_t size = sizeof(a);
  int small = 2048, fd;
  unsigned i;
  rnc_host_config cfg = {0};
  *listener = socket(AF_INET, SOCK_STREAM, 0);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(*listener >= 0 && !setsockopt(*listener, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)) &&
        !bind(*listener, (struct sockaddr *)&a, sizeof(a)) && !listen(*listener, 4) &&
        !getsockname(*listener, (struct sockaddr *)&a, &size));
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "127.0.0.1";
  cfg.port = ntohs(a.sin_port);
  CHECK(rnc_host_add(b->host, id, &cfg) == RNC_OK);
  fd = accept(*listener, NULL, NULL);
  CHECK(fd >= 0);
  for (i = 0; i < 5; ++i)
    bp_step(b, 10);
  return fd;
}
/* a local client, or a server this host connected to, that stops reading holds the node up no longer than a peer
 * that connected to it does (egress_control) */
static void stuck_stream_test(int outgoing) {
  bp b;
  int stuck, healthy, lfd = -1;
  uint32_t id;
  unsigned i;
  uint64_t received = 0, before;
  rnc_host_status ss, hs;
  bp_setup(&b);
  if (outgoing) {
    stuck = bp_outgoing(&b, 2, &lfd);
    id = 2;
  } else {
    stuck = bp_connect_from(&b, bp_listen(&b, 2, 1), 0);
    id = bp_peer(0);
  }
  healthy = bp_connect(&b, 0);
  for (i = 0; i < 60 && !(rnc_host_get_status(b.host, id, &ss) == RNC_OK && ss.tx_stalled); ++i)
    bp_flood(&b, healthy, &received, 500, 2);
  CHECK(rnc_host_get_status(b.host, id, &ss) == RNC_OK && ss.tx_stalled);
  before = received;
  bp_flood(&b, healthy, &received, 100, 5);
  CHECK(received >= before + 50u * 400u); /* the other kept receiving */
  /* there is more to send all along: its socket may still take some */
  for (i = 0; i < 2000 && rnc_host_get_status(b.host, id, &ss) == RNC_OK && ss.online; ++i)
    bp_flood(&b, healthy, &received, 10, 10);
  CHECK(i < 2000); /* dropped; the connection this host made is made again later */
  CHECK((rnc_host_get_status(b.host, id, &ss) == RNC_OK) == outgoing);
  CHECK(rnc_host_get_status(b.host, bp_peer(outgoing ? 0 : 1), &hs) == RNC_OK && hs.online);
  close(stuck);
  close(healthy);
  if (lfd >= 0)
    close(lfd);
  bp_free(&b);
  puts("host stuck stream tests passed");
}
/* A peer that does read, but slowly, loses what it cannot take; it does not bring the others down to its own rate. */
static void slow_reader_test(int outgoing) {
  bp b;
  int slow, healthy, lfd = -1;
  uint32_t id;
  unsigned i;
  uint64_t received = 0, taken = 0, before;
  rnc_host_status ss, hs;
  char buf[437];
  bp_setup(&b);
  if (outgoing) {
    slow = bp_outgoing(&b, 2, &lfd);
    id = 2;
  } else {
    slow = bp_connect(&b, 2048);
    id = bp_peer(0);
  }
  CHECK(!fcntl(slow, F_SETFL, fcntl(slow, F_GETFL) | O_NONBLOCK));
  healthy = bp_connect(&b, 0);
  /* until its queue is full for the first time */
  for (i = 0; i < 60 && !(rnc_host_get_status(b.host, id, &ss) == RNC_OK && ss.queued_frames == RNC_HOST_QUEUE_FRAMES); ++i)
    bp_flood(&b, healthy, &received, 500, 2);
  CHECK(ss.queued_frames == RNC_HOST_QUEUE_FRAMES);
  /* 10 s of 500 packets a second, of which the slow one reads 50 a second */
  before = received;
  for (i = 0; i < 500; ++i) {
    ssize_t got = read(slow, buf, sizeof(buf));
    taken += got > 0 ? (uint64_t)got : 0;
    bp_flood(&b, healthy, &received, 10, 2);
  }
  CHECK(received - before >= 4000u * 400u); /* four in five at the least */
  CHECK(taken > 300u * 400u);
  CHECK(rnc_host_get_status(b.host, id, &ss) == RNC_OK && ss.online && ss.dropped_packets > 0 && ss.tx_stalled);
  CHECK(rnc_host_get_status(b.host, bp_peer(outgoing ? 0 : 1), &hs) == RNC_OK && hs.online && hs.dropped_packets == 0);
  /* it catches up, and is sent everything again */
  for (i = 0; i < 200; ++i) {
    char big[65536];
    while (read(slow, big, sizeof(big)) > 0) {
    }
    bp_step(&b, 10);
  }
  CHECK(rnc_host_get_status(b.host, id, &ss) == RNC_OK && ss.online && !ss.tx_stalled && !ss.queued_frames);
  close(slow);
  close(healthy);
  if (lfd >= 0)
    close(lfd);
  bp_free(&b);
  puts("host slow reader tests passed");
}
static void network(void) {
  unsigned ar = 0, br = 90;
  uint8_t key[64] = {0}, dest[16];
  rnc_identity ai, bi;
  rnc_node *a, *b;
  rnc_host *ah, *bh;
  rnc_host_config cfg = {0};
  rnc_host_status st;
  rnc_route route;
  unsigned i;
  int found = 0;
  CHECK(rnc_identity_from_private(&ai, key) == RNC_OK);
  key[0] = 3;
  CHECK(rnc_identity_from_private(&bi, key) == RNC_OK);
  a = rnc_node_new(&ai, 0, random_bytes, &ar);
  b = rnc_node_new(&bi, 0, random_bytes, &br);
  CHECK(a && b);
  ah = rnc_host_new(a);
  bh = rnc_host_new(b);
  CHECK(ah && bh);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  cfg.mode = RNC_MODE_INTERNAL; /* every mode the node knows can be configured (this was refused) */
  CHECK(rnc_host_add(ah, 1, &cfg) == RNC_OK);
  cfg.mode = RNC_MODE_FULL;
  CHECK(rnc_host_get_status(ah, 1, &st) == RNC_OK && st.bound_port);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.port = st.bound_port;
  CHECK(rnc_host_add(bh, 2, &cfg) == RNC_OK);
  CHECK(rnc_node_add_destination(b, &bi, "reticulum_c.host.test", NULL, 0,
                                 dest) == RNC_OK);
  for (i = 0; i < 1000 && !found; ++i) {
    rnc_host_event event;
    CHECK(rnc_host_step(ah, 0, 1700000000, 100 + i) == RNC_OK);
    CHECK(rnc_host_step(bh, 1, 1700000000, 100 + i) == RNC_OK);
    while (rnc_host_poll(ah, &event) == RNC_OK) {
    }
    while (rnc_host_poll(bh, &event) == RNC_OK) {
    }
    if (i == 5)
      CHECK(rnc_node_announce(b, dest, 1700000000, 105) == RNC_OK);
    found = rnc_node_lookup(a, dest, 100 + i, &route) == RNC_OK;
  }
  CHECK(found && route.interface_id >= 0x80000000u);
  rnc_host_free(bh);
  for (i = 0; i < 20; ++i)
    CHECK(rnc_host_step(ah, 1, 1700000000, 1200 + i) == RNC_OK);
  CHECK(rnc_node_lookup(a, dest, 1300, &route) == RNC_AGAIN);
  rnc_host_free(ah);
  rnc_node_free(a);
  rnc_node_free(b);
  puts("host TCP tests passed");
}
/* `device` on TCP servers and UDP: the address comes from the named network device (the reference's
 * get_address_for_if). The loopback device has an address but no broadcast address. */
#ifdef __APPLE__
#define LOOPBACK_DEVICE "lo0"
#else
#define LOOPBACK_DEVICE "lo"
#endif
static void device_test(void) {
  char text[64];
  unsigned rng = 0;
  uint8_t private_key[64] = {0};
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  CHECK(rnc_host_device_address(LOOPBACK_DEVICE, 0, 0, text, sizeof(text)) == 0 && !strcmp(text, "127.0.0.1"));
  CHECK(rnc_host_device_address(LOOPBACK_DEVICE, 1, 0, text, sizeof(text)) != 0);
  CHECK(rnc_host_device_address("no-such-device0", 0, 0, text, sizeof(text)) != 0);
  CHECK(rnc_host_device_address(LOOPBACK_DEVICE, 0, 0, text, 4) != 0); /* too small for the address */
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  CHECK(host);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.device = LOOPBACK_DEVICE; /* no address: it comes from the device, which wins over one given */
  cfg.address = "203.0.113.9";
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.online && status.bound_port);
  cfg.device = "no-such-device0";
  cfg.address = "127.0.0.1";
  CHECK(rnc_host_add(host, 2, &cfg) != RNC_OK);
  rnc_host_free(host);
  rnc_node_free(node);
}
static void udp_test(void) {
  struct sockaddr_in address;
  socklen_t address_size = sizeof(address);
  int receiver;
  unsigned rng = 0, i;
  uint8_t private_key[64] = {0}, destination[16], data[RNC_MAX_FRAME];
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  int found = 0;
  receiver = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(receiver >= 0);
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(!bind(receiver, (struct sockaddr *)&address, sizeof(address)) &&
        !getsockname(receiver, (struct sockaddr *)&address, &address_size));
  close(receiver);
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_UDP;
  cfg.address = "127.0.0.1";
  cfg.target = "127.0.0.1";
  cfg.target_port = ntohs(address.sin_port);
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_node_add_destination(node, &id, "reticulum_c.host.udp", NULL, 0,
                                 destination) == RNC_OK);
  CHECK(rnc_node_announce(node, destination, 1700000000, 100) == RNC_OK);
  for (i = 0; i < 30; ++i)
    CHECK(rnc_host_step(host, 1, 1700000000, 100 + i) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.online);
  receiver = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(receiver >= 0 &&
        !bind(receiver, (struct sockaddr *)&address, sizeof(address)));
  CHECK(rnc_node_announce(node, destination, 1700000001, 300) == RNC_OK);
  for (i = 0; i < 100 && !found; ++i) {
    struct pollfd p = {receiver, POLLIN, 0};
    CHECK(rnc_host_step(host, 1, 1700000001, 300 + i) == RNC_OK);
    CHECK(poll(&p, 1, 1) >= 0);
    if (p.revents & POLLIN) {
      ssize_t size = recv(receiver, data, sizeof(data), 0);
      rnc_packet packet;
      rnc_announce announce;
      CHECK(size > 0 &&
            rnc_packet_decode(data, (size_t)size, &packet) == RNC_OK &&
            rnc_announce_verify(&packet, &announce) == RNC_OK &&
            !memcmp(packet.destination, destination, 16));
      found = 1;
    }
  }
  CHECK(found && rnc_host_get_status(host, 1, &status) == RNC_OK &&
        status.online);
  rnc_host_free(host);
  rnc_node_free(node);
  close(receiver);
  puts("host UDP recovery tests passed");
}
static void serial_test(void) {
  int master;
  char *device;
  unsigned rng = 0, i;
  uint8_t key[64] = {0}, dest[16], raw[RNC_MTU], frame[RNC_HOST_FRAME_MAX];
  size_t n, m;
  rnc_identity id;
  rnc_packet announce;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_route route;
  master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(master >= 0);
  CHECK(!grantpt(master) && !unlockpt(master));
  device = ptsname(master);
  CHECK(device);
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_SERIAL;
  cfg.address = device;
  cfg.serial_baud = 115200;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_announce_create(&id, "reticulum_c.host.serial", NULL, 0, 1700000000,
                            random_bytes, &rng, &announce) == RNC_OK);
  memcpy(dest, announce.destination, 16);
  CHECK(rnc_packet_encode(&announce, raw, sizeof(raw), &n) == RNC_OK);
  CHECK(rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, frame, sizeof(frame),
                              &m) == RNC_OK);
  { /* An unroutable transit packet cannot block a following announce. */
    rnc_packet unknown = {0};
    uint8_t raw_unknown[RNC_MAX_MTU], framed_unknown[RNC_HOST_FRAME_MAX];
    size_t un, uf;
    unknown.flags = 0x50;
    unknown.data_size = 1;
    unknown.data[0] = 1;
    memset(unknown.destination, 0x55, 16);
    memcpy(unknown.transport_id, id.hash, 16);
    CHECK(rnc_packet_encode(&unknown, raw_unknown, sizeof(raw_unknown), &un) ==
          RNC_OK);
    CHECK(rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw_unknown, un,
                                framed_unknown, sizeof(framed_unknown),
                                &uf) == RNC_OK);
    CHECK(write(master, framed_unknown, uf) == (ssize_t)uf);
  }
  CHECK(write(master, frame, m) == (ssize_t)m);
  for (i = 0; i < 20; ++i) {
    rnc_host_event event;
    CHECK(rnc_host_step(host, 1, 1700000000, 100 + i) == RNC_OK);
    while (rnc_host_poll(host, &event) == RNC_OK) {
    }
  }
  CHECK(rnc_node_lookup(node, dest, 120, &route) == RNC_OK &&
        route.interface_id == 1);
  rnc_host_free(host);
  rnc_node_free(node);
  close(master);
  puts("host PTY tests passed");
}
static void serial_pressure_test(void) {
  int master;
  char *device;
  unsigned rng = 0, i, expected = 0;
  uint8_t key[64] = {0}, raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX], last[16];
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_route route;
  master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(master >= 0);
  CHECK(!grantpt(master) && !unlockpt(master));
  device = ptsname(master);
  CHECK(device);
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_SERIAL;
  cfg.ingress.disabled = 1; /* exercise queue backpressure, not burst holds */
  cfg.address = device;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  for (i = 0; i < 125; ++i) {
    rnc_packet announce;
    char name[64];
    size_t n, m;
    CHECK(snprintf(name, sizeof(name), "reticulum_c.pressure.%u", i) > 0);
    CHECK(rnc_announce_create(&id, name, NULL, 0, 1700000000, random_bytes,
                              &rng, &announce) == RNC_OK);
    memcpy(last, announce.destination, 16);
    CHECK(rnc_packet_encode(&announce, raw, sizeof(raw), &n) == RNC_OK);
    CHECK(rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed,
                                sizeof(framed), &m) == RNC_OK);
    CHECK(write(master, framed, m) == (ssize_t)m);
    CHECK(rnc_host_step(host, 1, 1700000000, 100 + i) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    expected = i + 1;
    if (status.rx_packets < expected)
      break;
  }
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.online &&
        status.rx_packets < expected);
  for (i = 0; i < 10; ++i) {
    rnc_host_event event;
    while (rnc_host_poll(host, &event) == RNC_OK) {
    }
    CHECK(rnc_host_step(host, 1, 1700000000, 300 + i) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.online);
  }
  CHECK(status.rx_packets == expected &&
        rnc_node_lookup(node, last, 320, &route) == RNC_OK);
  rnc_host_free(host);
  rnc_node_free(node);
  close(master);
  puts("host PTY backpressure tests passed");
}
static void radio_test(void) {
  int master;
  char *device;
  unsigned rng = 0, i, commands = 0;
  uint8_t key[64] = {0}, bytes[256], decoded[RNC_IFAC_FRAME_MAX], command;
  size_t size;
  rnc_host_framer parser = {0};
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  const uint8_t expected_commands[] = {1, 2, 3, 4, 5, 6};
  master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(master >= 0);
  CHECK(!grantpt(master) && !unlockpt(master));
  device = ptsname(master);
  CHECK(device);
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_RNODE;
  cfg.address = device;
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = 7;
  cfg.coding_rate = 5;
  cfg.flow_control = 1;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  {
    rnc_host_status radio_status;
    /* reference: sf * (4/cr) / (2^sf / bw) = 5468.75 bit/s at SF7 BW125 CR5 */
    CHECK(rnc_host_get_status(host, 1, &radio_status) == RNC_OK);
    CHECK(radio_status.bitrate == 5469u);
  }
  for (i = 0; i < 1000 && commands < 6; ++i) {
    ssize_t n;
    size_t k;
    CHECK(rnc_host_step(host, 0, 1700000000, 100 + i) == RNC_OK);
    n = read(master, bytes, sizeof(bytes));
    if (n < 0) {
      CHECK(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
      continue;
    }
    for (k = 0; k < (size_t)n; ++k)
      if (rnc_host_frame_feed(&parser, RNC_HOST_KISS_FRAMING, bytes[k],
                              &command, decoded, sizeof(decoded),
                              &size) == RNC_OK) {
        if (command == 0x08 || command == 0x50 || command == 0x48 ||
            command == 0x49) { /* detection: answer detect and firmware */
          uint8_t reply[2] = {command == 0x08 ? 0x46 : 1, 74}, out[32];
          size_t out_size;
          if (command == 0x08 || command == 0x50) {
            CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, reply,
                                        command == 0x08 ? 1 : 2, out,
                                        sizeof(out), &out_size) == RNC_OK);
            CHECK(write(master, out, out_size) == (ssize_t)out_size);
          }
          continue;
        }
        CHECK(commands < 6 && command == expected_commands[commands]);
        if (command == 1) {
          uint8_t expected[] = {0x36, 0x89, 0xca, 0xc0};
          CHECK(size == 4 && !memcmp(decoded, expected, 4));
        } else if (command == 2) {
          uint8_t expected[] = {0, 1, 0xe8, 0x48};
          CHECK(size == 4 && !memcmp(decoded, expected, 4));
        } else
          CHECK(size == 1 && decoded[0] == (command == 3   ? 10
                                            : command == 4 ? 7
                                            : command == 5 ? 5
                                                           : 1));
        {
          uint8_t ack[RNC_HOST_FRAME_MAX];
          size_t ack_size;
          if (command == 1)
            decoded[3] =
                (uint8_t)(decoded[3] + 50u); /* normal PLL quantisation */
          CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, decoded,
                                      size, ack, sizeof(ack),
                                      &ack_size) == RNC_OK);
          CHECK(write(master, ack, ack_size) == (ssize_t)ack_size);
        }
        ++commands;
      }
  }
  CHECK(commands == 6);
  {
    uint8_t destination[16];
    rnc_host_status status;
    uint8_t ready[] = {0xc0, 0x0f, 1, 0xc0};
    CHECK(rnc_node_add_destination(node, &id, "reticulum_c.host.radio", NULL, 0,
                                   destination) == RNC_OK);
    CHECK(rnc_node_announce(node, destination, 1700000000, 1200) == RNC_OK);
    for (i = 0; i < 20; ++i) {
      CHECK(rnc_host_step(host, 1, 1700000000, 1200 + i) == RNC_OK);
      CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
      if (status.radio_ready && !status.queued_frames)
        break;
    }
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
          status.radio_ready && status.queued_frames == 0 &&
          status.tx_packets == 1);
    {
      rnc_packet plain = {0};
      plain.flags = 8;
      plain.data_size = 1;
      plain.data[0] = 0x11;
      CHECK(rnc_node_send(node, &plain, 1700000001, 4000) == RNC_OK);
    }
    CHECK(rnc_host_step(host, 0, 1700000001, 4000) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
          status.queued_frames == 1);
    CHECK(write(master, ready, sizeof(ready)) == (ssize_t)sizeof(ready));
    for (i = 0; i < 10; ++i)
      CHECK(rnc_host_step(host, 1, 1700000001, 4001 + i) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
          status.queued_frames == 0 && status.tx_packets == 2);
  }
  rnc_host_free(host);
  rnc_node_free(node);
  close(master);
  puts("host RNode PTY tests passed");
}
static void keys(void) {
  char directory[] = "/tmp/rnc-host-key-XXXXXX", path[256], linkpath[256],
       fifopath[256];
  rnc_identity first, second, snapshot;
  struct stat st;
  unsigned rng = 2;
  CHECK(mkdtemp(directory));
  CHECK(snprintf(path, sizeof(path), "%s/key", directory) > 0);
  CHECK(snprintf(linkpath, sizeof(linkpath), "%s/link", directory) > 0);
  CHECK(snprintf(fifopath, sizeof(fifopath), "%s/fifo", directory) > 0);
  CHECK(rnc_host_identity_load(path, random_bytes, &rng, &first) == RNC_OK);
  CHECK(!stat(path, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0600);
  CHECK(rnc_host_identity_load(path, random_bytes, &rng, &second) == RNC_OK);
  CHECK(!memcmp(first.private_key, second.private_key, 64));
  snapshot = second;
  CHECK(!chmod(path, 0644));
  CHECK(rnc_host_identity_load(path, random_bytes, &rng, &second) == RNC_AUTH &&
        !memcmp(&snapshot, &second, sizeof(second)));
  CHECK(!chmod(path, 0600) && !symlink(path, linkpath) &&
        !mkfifo(fifopath, 0600));
  CHECK(rnc_host_identity_load(linkpath, random_bytes, &rng, &second) !=
        RNC_OK);
  CHECK(rnc_host_identity_load(fifopath, random_bytes, &rng, &second) ==
        RNC_AUTH);
  CHECK(!unlink(linkpath) && !unlink(fifopath) && !unlink(path) &&
        !rmdir(directory));
  rnc_identity_clear(&first);
  rnc_identity_clear(&second);
  puts("host identity tests passed");
}
/* Identity.to_file and pub_to_file: raw keys, the private one at mode 0600. */
static void identity_files(void) {
  char directory[] = "/tmp/rnc-host-idsave-XXXXXX", path[256], pub[256];
  rnc_identity id, loaded, public_only;
  uint8_t key[64], bytes[64];
  struct stat st;
  unsigned rng = 5;
  size_t i;
  int fd;
  for (i = 0; i < 64; ++i)
    key[i] = (uint8_t)(i * 3u + 1u);
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  CHECK(rnc_identity_from_public(&public_only, id.public_key) == RNC_OK);
  CHECK(mkdtemp(directory));
  CHECK(snprintf(path, sizeof(path), "%s/key", directory) > 0);
  CHECK(snprintf(pub, sizeof(pub), "%s/key.pub", directory) > 0);
  CHECK(rnc_host_identity_save(path, &id, 0, 0) == RNC_OK);
  CHECK(!stat(path, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0600);
  CHECK(rnc_host_identity_load(path, random_bytes, &rng, &loaded) == RNC_OK &&
        !memcmp(loaded.private_key, id.private_key, 64) &&
        !memcmp(loaded.hash, id.hash, 16));
  /* an existing file is only replaced on request */
  CHECK(rnc_host_identity_save(path, &id, 0, 0) == RNC_STATE);
  CHECK(rnc_host_identity_save(path, &id, 0, 1) == RNC_OK);
  CHECK(!stat(path, &st) && (st.st_mode & 0777) == 0600);
  /* public key file */
  CHECK(rnc_host_identity_save(pub, &id, 1, 0) == RNC_OK);
  CHECK(!stat(pub, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0644);
  fd = open(pub, O_RDONLY);
  CHECK(fd >= 0 && read(fd, bytes, 64) == 64 && !memcmp(bytes, id.public_key, 64));
  close(fd);
  /* an identity without a private key can only save its public half */
  CHECK(rnc_host_identity_save(path, &public_only, 0, 1) == RNC_INVALID);
  CHECK(rnc_host_identity_save(pub, &public_only, 1, 1) == RNC_OK);
  CHECK(rnc_host_identity_save(NULL, &id, 0, 0) == RNC_INVALID &&
        rnc_host_identity_save(path, NULL, 0, 0) == RNC_INVALID);
  CHECK(!unlink(path) && !unlink(pub) && !rmdir(directory));
  puts("host identity file tests passed");
}
/* Transport.await_path: asks the network for a path and waits for it. The
 * callback runs for every host event and once per loop pass, which is how the
 * peer in this test is kept alive while the waiter blocks. */
typedef struct await_peer {
  rnc_host *host;
  rnc_node *node;
  uint8_t destination[16];
  rnc_identity identity;
  uint64_t announce_at, started;
  int announced, stop;
  unsigned events, idles;
} await_peer;
static uint64_t wall_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static int await_step(void *context, const rnc_host_event *event) {
  await_peer *p = context;
  rnc_host_event drop;
  if (event) {
    ++p->events;
    return 0;
  }
  ++p->idles;
  CHECK(rnc_host_step(p->host, 5, (uint64_t)time(NULL), wall_ms()) == RNC_OK);
  while (rnc_host_poll(p->host, &drop) == RNC_OK) {
  }
  if (!p->announced && p->announce_at && wall_ms() >= p->announce_at) {
    uint8_t made[16];
    p->announced = 1;
    /* the destination only comes into being now, so earlier path requests
     * go unanswered */
    CHECK(rnc_node_add_destination(p->node, &p->identity, "await.test", NULL, 0,
                                   made) == RNC_OK &&
          !memcmp(made, p->destination, 16));
    CHECK(rnc_node_announce(p->node, p->destination, (uint64_t)time(NULL),
                            wall_ms()) == RNC_OK);
  }
  return p->stop;
}
static void await_path_test(void) {
  uint8_t key_a[64] = {1}, key_b[64] = {2}, unknown[16] = {0x77};
  unsigned rng = 0;
  rnc_identity ida, idb;
  rnc_node *na, *nb;
  rnc_host *ha, *hb;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  await_peer peer = {0};
  uint64_t t0;
  CHECK(rnc_identity_from_private(&ida, key_a) == RNC_OK &&
        rnc_identity_from_private(&idb, key_b) == RNC_OK);
  na = rnc_node_new(&ida, 0, random_bytes, &rng);
  nb = rnc_node_new(&idb, 0, random_bytes, &rng);
  CHECK(na && nb);
  hb = rnc_host_new(nb);
  ha = rnc_host_new(na);
  CHECK(ha && hb);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  CHECK(rnc_host_add(hb, 1, &cfg) == RNC_OK &&
        rnc_host_get_status(hb, 1, &status) == RNC_OK && status.bound_port);
  memset(&cfg, 0, sizeof(cfg));
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "127.0.0.1";
  cfg.port = status.bound_port;
  CHECK(rnc_host_add(ha, 1, &cfg) == RNC_OK);
  {
    uint8_t name_hash[10];
    CHECK(rnc_destination_hash("await.test", &idb, name_hash,
                               peer.destination) == RNC_OK);
  }
  peer.identity = idb;
  peer.host = hb;
  peer.node = nb;
  peer.announce_at = wall_ms() + 400;
  /* the peer announces 400 ms in; the waiter returns once the path exists */
  t0 = wall_ms();
  CHECK(rnc_host_await_path(ha, peer.destination, 10000, await_step, &peer) ==
        RNC_OK);
  CHECK(wall_ms() - t0 >= 300 && wall_ms() - t0 < 6000 && peer.events > 0 &&
        peer.idles > 0);
  /* a path already known returns at once */
  t0 = wall_ms();
  CHECK(rnc_host_await_path(ha, peer.destination, 10000, NULL, NULL) == RNC_OK);
  CHECK(wall_ms() - t0 < 200);
  /* nobody knows this one */
  t0 = wall_ms();
  CHECK(rnc_host_await_path(ha, unknown, 600, await_step, &peer) == RNC_TIMEOUT);
  CHECK(wall_ms() - t0 >= 600 && wall_ms() - t0 < 3000);
  /* a callback can interrupt the wait */
  peer.stop = 1;
  t0 = wall_ms();
  CHECK(rnc_host_await_path(ha, unknown, 10000, await_step, &peer) == RNC_AGAIN);
  CHECK(wall_ms() - t0 < 1000);
  peer.stop = 0;
  CHECK(rnc_host_await_path(ha, unknown, 0, NULL, NULL) == RNC_INVALID &&
        rnc_host_await_path(NULL, unknown, 10, NULL, NULL) == RNC_INVALID);
  rnc_host_free(ha);
  rnc_host_free(hb);
  rnc_node_free(na);
  rnc_node_free(nb);
  puts("host await path test passed");
}
static void policy_test(void) {
  uint8_t private_key[64] = {0};
  unsigned rng = 0;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK);
  node = rnc_node_new(&id, 1, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_UDP;
  cfg.address = "127.0.0.1";
  cfg.mode = RNC_MODE_ROAMING;
  cfg.announce_cap_permille = 50;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
  CHECK(status.mode == RNC_MODE_ROAMING && status.announce_cap_permille == 50);
  cfg.mode = (rnc_interface_mode)77;
  CHECK(rnc_host_add(host, 2, &cfg) == RNC_INVALID);
  cfg.mode = RNC_MODE_FULL;
  cfg.announce_cap_permille = 2000;
  CHECK(rnc_host_add(host, 3, &cfg) == RNC_INVALID);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host interface policy tests passed");
}

/* Reads whatever the radio side of the PTY received and counts KISS frames by
 * command; data frames (command 0) are compared against the callsign. */
typedef struct radio_tap {
  int master;
  rnc_host_framer parser;
  unsigned data_frames, beacons, saw_st, saw_lt;
  uint8_t st[2], lt[2];
} radio_tap;
static void radio_drain(radio_tap *t) {
  uint8_t bytes[256], decoded[RNC_IFAC_FRAME_MAX], command;
  size_t size, k;
  ssize_t n = read(t->master, bytes, sizeof(bytes));
  if (n <= 0)
    return;
  for (k = 0; k < (size_t)n; ++k)
    if (rnc_host_frame_feed(&t->parser, RNC_HOST_KISS_FRAMING, bytes[k],
                            &command, decoded, sizeof(decoded),
                            &size) == RNC_OK) {
      uint8_t ack[RNC_HOST_FRAME_MAX];
      size_t ack_size;
      if (command == 0x08 || command == 0x50) { /* detect, firmware version */
        uint8_t reply[2] = {command == 0x08 ? 0x46 : 1, 74};
        CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, reply,
                                    command == 0x08 ? 1 : 2, ack, sizeof(ack),
                                    &ack_size) == RNC_OK);
        CHECK(write(t->master, ack, ack_size) == (ssize_t)ack_size);
      } else if (command == 0) {
        if (size == 6 && !memcmp(decoded, "N0CALL", 6))
          ++t->beacons;
        else
          ++t->data_frames;
      } else if (command == 0x0b && size == 2) {
        t->saw_st = 1;
        memcpy(t->st, decoded, 2);
      } else if (command == 0x0c && size == 2) {
        t->saw_lt = 1;
        memcpy(t->lt, decoded, 2);
      } else if (command >= 1 && command <= 6) {
        if (command == 1)
          decoded[3] = (uint8_t)(decoded[3] + 50u);
        CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, decoded,
                                    size, ack, sizeof(ack),
                                    &ack_size) == RNC_OK);
        CHECK(write(t->master, ack, ack_size) == (ssize_t)ack_size);
      }
    }
}
/* The reference detects the RNode and checks its firmware (at least 1.52)
 * before configuring the radio. */
typedef struct detect_tap {
  int master, mode; /* 0 silent, 1 answers detect, 2 also the firmware version */
  uint8_t fw[2];
  rnc_host_framer parser;
  unsigned detects, versions, platforms, mcus, config_frames;
} detect_tap;
static void detect_drain(detect_tap *t) {
  uint8_t bytes[256], decoded[RNC_IFAC_FRAME_MAX], command, out[64];
  size_t size, k, out_size;
  ssize_t n = read(t->master, bytes, sizeof(bytes));
  if (n <= 0)
    return;
  for (k = 0; k < (size_t)n; ++k)
    if (rnc_host_frame_feed(&t->parser, RNC_HOST_KISS_FRAMING, bytes[k],
                            &command, decoded, sizeof(decoded),
                            &size) == RNC_OK) {
      if (command == 0x08) {
        CHECK(size == 1 && decoded[0] == 0x73);
        ++t->detects;
        if (t->mode >= 1) {
          uint8_t resp = 0x46;
          CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, 0x08, &resp, 1,
                                      out, sizeof(out), &out_size) == RNC_OK);
          CHECK(write(t->master, out, out_size) == (ssize_t)out_size);
        }
      } else if (command == 0x50) {
        ++t->versions;
        if (t->mode >= 2) {
          CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, 0x50, t->fw, 2,
                                      out, sizeof(out), &out_size) == RNC_OK);
          CHECK(write(t->master, out, out_size) == (ssize_t)out_size);
        }
      } else if (command == 0x48) {
        ++t->platforms;
      } else if (command == 0x49) {
        ++t->mcus;
      } else if (command >= 1 && command <= 6) {
        ++t->config_frames;
        if (command == 1)
          decoded[3] = (uint8_t)(decoded[3] + 50u);
        CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, decoded,
                                    size, out, sizeof(out),
                                    &out_size) == RNC_OK);
        CHECK(write(t->master, out, out_size) == (ssize_t)out_size);
      }
    }
}
static void rnode_detect_run(int mode, uint8_t major, uint8_t minor,
                             uint64_t duration, detect_tap *tap,
                             rnc_host_status *status) {
  uint8_t key[64] = {0};
  unsigned rng = 0;
  uint64_t now = 100;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  memset(tap, 0, sizeof(*tap));
  tap->mode = mode;
  tap->fw[0] = major;
  tap->fw[1] = minor;
  tap->master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(tap->master >= 0 && !grantpt(tap->master) && !unlockpt(tap->master));
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  CHECK(host);
  cfg.kind = RNC_HOST_RNODE;
  cfg.address = ptsname(tap->master);
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = 7;
  cfg.coding_rate = 5;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  while (now < 100 + duration) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    detect_drain(tap);
  }
  CHECK(rnc_host_get_status(host, 1, status) == RNC_OK);
  rnc_host_free(host);
  rnc_node_free(node);
  close(tap->master);
}
static void rnode_detect_test(void) {
  detect_tap tap;
  rnc_host_status status;
  /* detected, firmware 1.74: the radio is configured */
  rnode_detect_run(2, 1, 74, 3000, &tap, &status);
  CHECK(tap.detects == 1 && tap.versions == 1 && tap.platforms == 1 &&
        tap.mcus == 1 && tap.config_frames >= 6 && status.radio_ready);
  /* the oldest firmware accepted, and a newer major version */
  rnode_detect_run(2, 1, 52, 3000, &tap, &status);
  CHECK(status.radio_ready);
  rnode_detect_run(2, 2, 0, 3000, &tap, &status);
  CHECK(status.radio_ready);
  /* nothing answers: the radio is never configured and the interface drops */
  rnode_detect_run(0, 0, 0, 5700, &tap, &status); /* dropped at 5 s, not yet retried */
  CHECK(tap.detects >= 1 && tap.config_frames == 0 && !status.radio_ready &&
        !status.online);
  /* firmware too old: refused, and not retried */
  rnode_detect_run(2, 1, 51, 70000, &tap, &status);
  CHECK(!status.radio_ready && !status.online && status.reconnects == 0 &&
        tap.detects == 1);
  rnode_detect_run(2, 0, 99, 20000, &tap, &status);
  CHECK(!status.radio_ready && !status.online);
  puts("host RNode detection tests passed");
}
/* RSSI, SNR and link quality: an RNode reports them just before each received
 * frame, and they travel with the host event for that packet. */
static void rnode_signal_run(unsigned sf, uint8_t rssi_byte, uint8_t snr_byte,
                             int want_rssi, double want_snr, double want_q) {
  uint8_t key[64] = {0}, key2[64] = {9}, raw[RNC_MAX_MTU], wire[RNC_HOST_FRAME_MAX],
          stats[8];
  unsigned rng = 0, i;
  uint64_t now = 100;
  size_t n, m;
  detect_tap tap;
  rnc_identity id, other;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_host_event event;
  rnc_packet announce;
  int found = 0;
  memset(&tap, 0, sizeof(tap));
  tap.mode = 2;
  tap.fw[0] = 1;
  tap.fw[1] = 74;
  tap.master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(tap.master >= 0 && !grantpt(tap.master) && !unlockpt(tap.master));
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK &&
        rnc_identity_from_private(&other, key2) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  CHECK(host);
  cfg.kind = RNC_HOST_RNODE;
  cfg.address = ptsname(tap.master);
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = sf;
  cfg.coding_rate = 5;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  for (i = 0; i < 1000; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    detect_drain(&tap);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    if (status.radio_ready)
      break;
  }
  CHECK(status.radio_ready && !status.has_signal);
  /* the statistics, then an announce from another node */
  CHECK(rnc_announce_create(&other, "signal.test", NULL, 0, 1700000000, random_bytes,
                            &rng, &announce) == RNC_OK);
  CHECK(rnc_packet_encode(&announce, raw, sizeof(raw), &n) == RNC_OK);
  stats[0] = 0xc0, stats[1] = 0x23, stats[2] = rssi_byte, stats[3] = 0xc0;
  stats[4] = 0xc0, stats[5] = 0x24, stats[6] = snr_byte, stats[7] = 0xc0;
  CHECK(write(tap.master, stats, sizeof(stats)) == (ssize_t)sizeof(stats));
  CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, 0, raw, n, wire,
                              sizeof(wire), &m) == RNC_OK);
  CHECK(write(tap.master, wire, m) == (ssize_t)m);
  for (i = 0; i < 200 && !found; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    while (rnc_host_poll(host, &event) == RNC_OK)
      if (event.type == RNC_HOST_NODE && event.node.type == RNC_NODE_ANNOUNCE) {
        CHECK(event.has_signal && event.rssi == want_rssi);
        CHECK(event.snr > want_snr - 0.001f && event.snr < want_snr + 0.001f);
        CHECK(event.quality > want_q - 0.01f && event.quality < want_q + 0.01f);
        /* the node event carries the same figures, which is all a link manager sees */
        CHECK(event.node.has_signal && event.node.rssi == event.rssi && event.node.snr == event.snr &&
              event.node.quality == event.quality);
        found = 1;
      }
  }
  CHECK(found);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.has_signal &&
        status.rssi == want_rssi);
  /* going away turns the radio off and says so, as the reference does: a radio left on keeps receiving, and answers
   * the next host's configuration too late for the reference */
  detect_drain(&tap);
  {
    /* a second descriptor on the terminal: macOS drops unread output when the last one closes */
    int keep = open(ptsname(tap.master), O_RDWR | O_NOCTTY | O_NONBLOCK);
    static const uint8_t leave[] = {0xc0, 0x06, 0x00, 0xc0, 0xc0, 0x0a, 0xff, 0xc0};
    uint8_t last[64];
    ssize_t got;
    CHECK(keep >= 0);
    rnc_host_free(host);
    got = read(tap.master, last, sizeof(last));
    CHECK(got == (ssize_t)sizeof(leave) && !memcmp(last, leave, sizeof(leave)));
    close(keep);
  }
  rnc_node_free(node);
  close(tap.master);
}
/* one report from the radio, and time for the host to read what was written */
static void stats_frame(int master, uint8_t command, const uint8_t *data, size_t size) {
  uint8_t wire[64];
  size_t m;
  CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, data, size, wire, sizeof(wire), &m) == RNC_OK);
  CHECK(write(master, wire, m) == (ssize_t)m);
}
static void stats_wait(rnc_host *host, uint64_t *now, unsigned steps) {
  unsigned i;
  for (i = 0; i < steps; ++i)
    CHECK(rnc_host_step(host, 1, 1700000000, *now += 10) == RNC_OK);
}
static void rnode_stats_test(void) {
  const unsigned sf = 8;
  uint8_t key[64] = {0}, key2[64] = {9}, raw[RNC_MAX_MTU], wire[RNC_HOST_FRAME_MAX],
          stats[8];
  unsigned rng = 0, i;
  uint64_t now = 100;
  size_t n, m;
  detect_tap tap;
  rnc_identity id, other;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_host_event event;
  rnc_packet announce;
  int found = 0;
  memset(&tap, 0, sizeof(tap));
  tap.mode = 2;
  tap.fw[0] = 1;
  tap.fw[1] = 74;
  tap.master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(tap.master >= 0 && !grantpt(tap.master) && !unlockpt(tap.master));
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK &&
        rnc_identity_from_private(&other, key2) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  CHECK(host);
  cfg.kind = RNC_HOST_RNODE;
  cfg.address = ptsname(tap.master);
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = sf;
  cfg.coding_rate = 5;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  for (i = 0; i < 1000; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    detect_drain(&tap);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    if (status.radio_ready)
      break;
  }
  CHECK(status.radio_ready);
  /* the settings as the radio reports them back: this one's frequency reads 50 Hz high, within what is accepted */
  CHECK(status.reported_settings == 0x1f && status.reported_frequency == 915000050 &&
        status.reported_bandwidth == 125000 && status.reported_tx_power == 10 &&
        status.reported_spreading_factor == sf && status.reported_coding_rate == 5);
  /* nothing is known until the radio says so */
  CHECK(!status.has_channel_stats && !status.has_noise_floor && !status.has_interference &&
        !status.has_temperature && status.battery_state == 0 && status.battery_percent == 0);
  /* airtime 1.92 % and 0.45 %, channel load 50 % and 2.5 %, current RSSI, noise floor -97 dBm, no interference.
   * 192 is the byte KISS has to escape. */
  {
    const uint8_t chtm[11] = {0x00, 0xc0, 0x00, 45, 0x13, 0x88, 0x00, 250, 100, 60, 0xff};
    const uint8_t battery[2] = {1, 87}, temperature[1] = {161};
    stats_frame(tap.master, 0x25, chtm, sizeof(chtm));
    stats_frame(tap.master, 0x27, battery, sizeof(battery));
    stats_frame(tap.master, 0x29, temperature, sizeof(temperature));
  }
  stats_wait(host, &now, 20);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
  CHECK(status.has_channel_stats && status.airtime_short > 1.9199 && status.airtime_short < 1.9201 &&
        status.airtime_long > 0.4499 && status.airtime_long < 0.4501 && status.channel_load_short == 50.0 &&
        status.channel_load_long == 2.5);
  CHECK(status.has_noise_floor && status.noise_floor == -97 && !status.has_interference &&
        !status.has_last_interference);
  CHECK(status.has_temperature && status.temperature == 41 && status.battery_state == 1 &&
        status.battery_percent == 87);
  /* interference seen, then gone: the last sighting is kept; a percentage over 100 reads as 100, and a
   * temperature outside -30 to 90 as unknown */
  {
    const uint8_t seen[11] = {0, 0, 0, 0, 0, 0, 0, 0, 100, 60, 80};
    const uint8_t gone[11] = {0, 0, 0, 0, 0, 0, 0, 0, 100, 60, 0xff};
    const uint8_t battery[2] = {2, 150}, temperature[1] = {255};
    stats_frame(tap.master, 0x25, seen, sizeof(seen));
    stats_wait(host, &now, 20);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    CHECK(status.has_interference && status.interference == -77 && status.has_last_interference &&
          status.last_interference == -77 && status.last_interference_time == 1700000000);
    stats_frame(tap.master, 0x25, gone, sizeof(gone));
    stats_frame(tap.master, 0x27, battery, sizeof(battery));
    stats_frame(tap.master, 0x29, temperature, sizeof(temperature));
    stats_frame(tap.master, 0x25, seen, 3); /* a short report is ignored */
  }
  stats_wait(host, &now, 20);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
  CHECK(!status.has_interference && status.has_last_interference && status.last_interference == -77);
  CHECK(status.battery_state == 2 && status.battery_percent == 100 && !status.has_temperature);
  rnc_host_free(host);
  rnc_node_free(node);
  close(tap.master);
  puts("host RNode statistics tests passed");
}
static void rnode_signal_test(void) {
  /* SF7: quality spans -9 to 6 dB; RSSI is the byte less 157 */
  rnode_signal_run(7, 100, 13, -57, 3.25, 81.7);
  /* SF9 shifts the lower end by 4 dB to -13; negative SNR is a signed byte */
  rnode_signal_run(9, 140, 0xf0, -17, -4.0, 47.4);
  /* clamped at both ends */
  rnode_signal_run(7, 157, 0x7f, 0, 31.75, 100.0);
  rnode_signal_run(12, 20, 0x80, -137, -32.0, 0.0);
  puts("host RNode signal tests passed");
}
static int tcp_listener(int family, uint16_t *port);
static int accept_within(rnc_host *host, int listener, uint64_t *now,
                         unsigned steps);
/* A WiFi RNode: the same KISS protocol over TCP (port 7633 unless configured),
 * with a detection ping when the line has been quiet. */
static void rnode_tcp_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  uint64_t now = 100;
  uint16_t port = 0;
  int listener, accepted;
  detect_tap tap;
  rnc_identity id, neighbour;
  rnc_packet heard;
  rnc_route route;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  memset(&tap, 0, sizeof(tap));
  tap.mode = 2;
  tap.fw[0] = 1;
  tap.fw[1] = 74;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  listener = tcp_listener(AF_INET, &port);
  CHECK(host && listener >= 0);
  cfg.kind = RNC_HOST_RNODE;
  cfg.address = "tcp://127.0.0.1";
  cfg.port = port;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = 7;
  cfg.coding_rate = 5;
  cfg.reconnect_wait_ms = 100;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 100);
  CHECK(accepted >= 0);
  CHECK(!fcntl(accepted, F_SETFL, fcntl(accepted, F_GETFL) | O_NONBLOCK));
  tap.master = accepted;
  /* detection, then the radio is configured and acknowledged */
  for (i = 0; i < 500; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    detect_drain(&tap);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    if (status.radio_ready)
      break;
  }
  CHECK(status.radio_ready && tap.detects == 1 && tap.config_frames >= 6);
  /* quiet for longer than 3.5 s: the host pings with a detection request */
  for (i = 0; i < 400; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    detect_drain(&tap);
  }
  CHECK(tap.detects >= 2 && status.radio_ready);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.radio_ready &&
        status.online);
  /* a neighbour on the radio is known */
  CHECK(rnc_identity_generate(&neighbour, random_bytes, &rng) == RNC_OK);
  CHECK(rnc_announce_create(&neighbour, "host.radio", NULL, 0, 1700000000, random_bytes, &rng, &heard) == RNC_OK);
  CHECK(rnc_node_input(node, 1, &heard, 1700000000, now) == RNC_OK);
  CHECK(rnc_node_lookup(node, heard.destination, now, &route) == RNC_OK);
  /* the line drops: the host reconnects and detects again */
  close(accepted);
  accepted = accept_within(host, listener, &now, 1000);
  CHECK(accepted >= 0);
  CHECK(!fcntl(accepted, F_SETFL, fcntl(accepted, F_GETFL) | O_NONBLOCK));
  memset(&tap, 0, sizeof(tap));
  tap.mode = 2;
  tap.fw[0] = 1;
  tap.fw[1] = 74;
  tap.master = accepted;
  for (i = 0; i < 500; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    detect_drain(&tap);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    if (status.radio_ready)
      break;
  }
  CHECK(status.radio_ready && tap.detects >= 1 && tap.config_frames >= 6);
  /* and the neighbour is known without a new announce */
  CHECK(rnc_node_lookup(node, heard.destination, now, &route) == RNC_OK && route.interface_id == 1);
  close(accepted);
  close(listener);
  /* an interface that is taken out takes its paths along, also while its line is down */
  for (i = 0; i < 100 && status.online; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, now += 10) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
  }
  CHECK(!status.online && rnc_host_remove(host, 1) == RNC_OK);
  CHECK(rnc_node_add_interface(node, 1, 10000) == RNC_OK);
  CHECK(rnc_node_lookup(node, heard.destination, now, &route) == RNC_AGAIN);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host RNode TCP tests passed");
}
static void radio_extras_test(void) {
  radio_tap tap = {0};
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_packet plain = {0};
  uint64_t now = 100;
  tap.master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(tap.master >= 0);
  CHECK(!grantpt(tap.master) && !unlockpt(tap.master));
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_RNODE;
  cfg.address = ptsname(tap.master);
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = 7;
  cfg.coding_rate = 5;
  cfg.airtime_limit_short = 25.5;
  cfg.airtime_limit_long = 10.0;
  cfg.id_callsign = "N0CALL";
  cfg.id_interval = 10;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  for (i = 0; i < 1000; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, ++now) == RNC_OK);
    radio_drain(&tap);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    if (status.radio_ready && tap.saw_st && tap.saw_lt)
      break;
  }
  CHECK(status.radio_ready && tap.saw_st && tap.saw_lt);
  CHECK(tap.st[0] == 0x09 && tap.st[1] == 0xf6); /* 25.5% in hundredths */
  CHECK(tap.lt[0] == 0x03 && tap.lt[1] == 0xe8); /* 10.0% */
  plain.flags = 8;
  plain.data_size = 1;
  plain.data[0] = 0x11;
  now = 5000;
  CHECK(rnc_node_send(node, &plain, 1700000001, now) == RNC_OK);
  for (i = 0; i < 20; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000001, ++now) == RNC_OK);
    radio_drain(&tap);
  }
  CHECK(tap.data_frames == 1 && tap.beacons == 0);
  /* first transmission at ~5000 ms starts the ID clock; 10 s later we ID */
  CHECK(rnc_host_step(host, 0, 1700000010, 14000) == RNC_OK);
  radio_drain(&tap);
  CHECK(tap.beacons == 0);
  CHECK(rnc_host_step(host, 0, 1700000011, 15100) == RNC_OK);
  CHECK(rnc_host_step(host, 0, 1700000011, 15200) == RNC_OK);
  radio_drain(&tap);
  CHECK(tap.beacons == 1);
  /* the beacon itself does not restart the clock: nothing until new traffic */
  CHECK(rnc_host_step(host, 0, 1700000040, 40000) == RNC_OK);
  radio_drain(&tap);
  CHECK(tap.beacons == 1);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
        status.tx_packets == 1);
  rnc_host_free(host);
  rnc_node_free(node);
  close(tap.master);
  puts("host RNode airtime and beacon tests passed");
}
static void pipe_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_packet plain = {0};
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_PIPE;
  cfg.address = "";
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_INVALID);
  cfg.address = "cat";
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  plain.flags = 8;
  plain.data_size = 1;
  plain.data[0] = 0x11;
  CHECK(rnc_node_send(node, &plain, 1700000000, 100) == RNC_OK);
  for (i = 0; i < 300; ++i) {
    CHECK(rnc_host_step(host, 10, 1700000000, 100 + i) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
    if (status.rx_packets)
      break;
  }
  /* cat echoes the HDLC frame back, so it arrives as input */
  CHECK(status.online && status.kind == RNC_HOST_PIPE);
  CHECK(status.tx_packets == 1 && status.rx_packets == 1);
  CHECK(status.bitrate == 1000000u);
  rnc_host_free(host);
  /* a command that exits is restarted after respawn_delay_ms */
  host = rnc_host_new(node);
  CHECK(host);
  cfg.address = "true";
  cfg.respawn_delay_ms = 50;
  CHECK(rnc_host_add(host, 2, &cfg) == RNC_OK);
  for (i = 0; i < 400; ++i) {
    CHECK(rnc_host_step(host, 10, 1700000001, 1000 + 10u * i) == RNC_OK);
    CHECK(rnc_host_get_status(host, 2, &status) == RNC_OK);
    if (status.reconnects)
      break;
  }
  CHECK(status.reconnects >= 1);
  CHECK(i < 60); /* respawn_delay_ms honoured, not the 1 s default */
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host pipe tests passed");
}
typedef struct tnc_frame {
  uint8_t command, data[RNC_HOST_FRAME_MAX];
  size_t size;
} tnc_frame;
static size_t tnc_read(int master, rnc_host_framer *parser, tnc_frame *out,
                       size_t count, size_t max) {
  uint8_t bytes[512];
  ssize_t n = read(master, bytes, sizeof(bytes));
  size_t k;
  for (k = 0; n > 0 && k < (size_t)n && count < max; ++k) {
    uint8_t decoded[RNC_IFAC_FRAME_MAX], command;
    size_t size;
    if (rnc_host_frame_feed(parser, RNC_HOST_KISS_FRAMING, bytes[k], &command,
                            decoded, sizeof(decoded), &size) == RNC_OK) {
      out[count].command = command;
      out[count].size = size;
      memcpy(out[count].data, decoded, size);
      ++count;
    }
  }
  return count;
}
/* ---- an interface that is too slow for its traffic (docs/slow-interface-design.md) ---- */
#define SLOW_ID 9u
typedef struct slow_rig {
  bp b;
  int healthy, sink; /* sink: the far end of a UDP interface with a low bit rate */
  uint64_t marks, asked;
  uint64_t broadcasts;
  int at_once;   /* nothing for the healthy connection may have to wait, see slow_run */
  unsigned late; /* times that something for the healthy connection had to wait */
  rnc_packet far; /* a destination whose path leads over the slow interface */
  /* what the sink received: the packets by their first data byte, and the announces */
  unsigned arrived[256], announces, total, out_of_order;
  uint32_t last[256];
} slow_rig;
static void slow_open(slow_rig *s) {
  memset(s, 0, sizeof(*s));
  bp_setup(&s->b);
  s->healthy = bp_connect(&s->b, 0);
  s->sink = -1;
}
/* mode and announce cap as given; the address the packets go to is the sink */
static void slow_udp(slow_rig *s, uint32_t bitrate, unsigned mode, uint32_t cap) {
  rnc_host_config cfg = {0};
  struct sockaddr_in a = {0};
  socklen_t n = sizeof(a);
  s->sink = socket(AF_INET, SOCK_DGRAM, 0);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(s->sink >= 0 && !bind(s->sink, (struct sockaddr *)&a, n) && !getsockname(s->sink, (struct sockaddr *)&a, &n));
  cfg.kind = RNC_HOST_UDP;
  cfg.target = "127.0.0.1";
  cfg.target_port = ntohs(a.sin_port);
  cfg.bitrate = bitrate;
  cfg.mode = (rnc_interface_mode)mode;
  cfg.announce_cap_permille = cap;
  CHECK(rnc_host_add(s->b.host, SLOW_ID, &cfg) == RNC_OK);
  s->far = bp_announce(&s->b);
  CHECK(rnc_node_input(s->b.node, SLOW_ID, &s->far, 1700000000, s->b.now) == RNC_OK);
  bp_settle(&s->b);
}
static void slow_sink_read(slow_rig *s) {
  uint8_t raw[RNC_MAX_MTU];
  ssize_t got;
  while (s->sink >= 0 && (got = recv(s->sink, raw, sizeof(raw), MSG_DONTWAIT)) > 0) {
    rnc_packet p;
    CHECK(rnc_packet_decode(raw, (size_t)got, &p) == RNC_OK);
    ++s->total;
    if ((p.flags & 3u) == RNC_ANNOUNCE)
      ++s->announces;
    else if (p.data_size >= 5) {
      uint32_t serial;
      memcpy(&serial, p.data + 1, 4);
      if (serial <= s->last[p.data[0]])
        ++s->out_of_order;
      s->last[p.data[0]] = serial;
      ++s->arrived[p.data[0]];
    }
  }
}
/* ms of time; the healthy connection is sent a packet every 10 ms */
static void slow_run(slow_rig *s, unsigned ms) {
  unsigned t;
  for (t = 0; t < ms; t += 10) {
    uint8_t want[16], tag[16] = {1};
    char buf[8192];
    ssize_t got, j;
    unsigned k;
    memset(want, 7, 16);
    ++s->asked;
    memcpy(tag + 1, &s->asked, 8);
    (void)rnc_node_request_path_ex(s->b.node, want, bp_peer(0), tag, 16, 0, s->b.now);
    for (k = 0; k < 5; ++k) {
      bp_step(&s->b, 2);
      bp_drain_events(&s->b);
    }
    do {
      struct pollfd arrives = {s->healthy, POLLIN, 0};
      while ((got = read(s->healthy, buf, sizeof(buf))) > 0)
        for (j = 0; j < got; ++j)
          s->marks += buf[j] == 0x7e;
      /* what the host has written may take a moment to arrive (macOS); its own clock stands still meanwhile */
      if (!s->at_once || s->late || s->marks / 2u >= s->asked + s->broadcasts || poll(&arrives, 1, 100) <= 0)
        break;
    } while (1);
    s->late += s->marks / 2u < s->asked + s->broadcasts;
    slow_sink_read(s);
  }
}
/* a packet to the far destination as a neighbour (or, with fd < 0, this node) sends it, `kind` in its first byte */
static void slow_send(slow_rig *s, int fd, unsigned kind, uint32_t serial, unsigned size) {
  rnc_packet p = {0};
  p.flags = fd < 0 ? 0 : 0x50;
  memcpy(p.destination, s->far.destination, 16);
  if (fd >= 0)
    memcpy(p.transport_id, s->b.id.hash, 16);
  p.data_size = size;
  p.data[0] = (uint8_t)kind;
  memcpy(p.data + 1, &serial, 4);
  if (fd >= 0)
    bp_send_packet(fd, &p);
  else
    (void)rnc_node_send(s->b.node, &p, 1700000000, s->b.now);
}
/* a packet for every interface */
static void slow_broadcast(slow_rig *s, unsigned i) {
  rnc_packet p = {0};
  p.flags = (uint8_t)(RNC_GROUP << 2);
  memcpy(p.destination, s->b.destination, 16);
  p.data_size = 400;
  memcpy(p.data, &i, sizeof(i));
  s->broadcasts += rnc_node_send(s->b.node, &p, 1700000000, s->b.now) == RNC_OK;
}
static rnc_host_status slow_status(slow_rig *s) {
  rnc_host_status st;
  CHECK(rnc_host_get_status(s->b.host, SLOW_ID, &st) == RNC_OK);
  return st;
}
static void slow_close(slow_rig *s) {
  close(s->healthy);
  if (s->sink >= 0)
    close(s->sink);
  bp_free(&s->b);
}
/* five packets a second for an interface that cannot take them: the other interface gets everything it is sent, and
 * at once, or `percent` of it */
static void slow_flood(slow_rig *s, unsigned seconds, unsigned percent) {
  uint64_t marks = s->marks, asked = s->asked, got, due;
  unsigned i, late = s->late;
  rnc_host_status st;
  s->at_once = percent == 100u;
  for (i = 0; i < seconds * 5u; ++i) {
    slow_broadcast(s, i);
    slow_run(s, 200);
  }
  s->at_once = 0;
  got = (s->marks - marks) / 2u;
  due = s->asked - asked + seconds * 5u;
  if (got * 100u < due * percent)
    fprintf(stderr, "the other interface got %llu of %llu packets\n", (unsigned long long)got, (unsigned long long)due);
  CHECK(got * 100u >= due * percent);
  CHECK(percent < 100u || s->late == late);
  st = slow_status(s);
  CHECK(st.online && st.dropped_packets > 0 && st.tx_stalled);
}
static int slow_pty(const char **name) {
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  CHECK(master >= 0 && !grantpt(master) && !unlockpt(master));
  *name = ptsname(master);
  CHECK(*name);
  return master;
}
static void slow_air_test(void) {
  slow_rig s;
  unsigned i;
  slow_open(&s);
  slow_udp(&s, 1200, RNC_MODE_FULL, 0);
  slow_flood(&s, 120, 100);
  CHECK(s.total >= 35); /* and the slow one is kept busy: 2.9 s for each packet */
  /* it catches up, and nothing is dropped any more */
  for (i = 0; i < 200 && slow_status(&s).queued_frames; ++i)
    slow_run(&s, 1000);
  CHECK(!slow_status(&s).queued_frames && !slow_status(&s).tx_stalled);
  slow_close(&s);
  puts("host slow interface tests passed");
}
/* devices: a radio that never says it is ready, a TNC likewise, and a serial line that is not read */
static void slow_device_test(void) {
  slow_rig s;
  rnc_host_config cfg = {0};
  radio_tap tap = {0};
  unsigned i;
  int line;
  slow_open(&s);
  cfg.kind = RNC_HOST_RNODE;
  tap.master = slow_pty(&cfg.address);
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = 7;
  cfg.coding_rate = 5;
  cfg.flow_control = 1;
  CHECK(rnc_host_add(s.b.host, SLOW_ID, &cfg) == RNC_OK);
  for (i = 0; i < 300; ++i) {
    bp_step(&s.b, 10);
    radio_drain(&tap);
  }
  CHECK(slow_status(&s).radio_ready);
  slow_flood(&s, 25, 100); /* shorter than the wait for a silent radio */
  slow_close(&s);
  close(tap.master);

  slow_open(&s);
  memset(&cfg, 0, sizeof(cfg));
  cfg.kind = RNC_HOST_KISS;
  line = slow_pty(&cfg.address);
  cfg.serial_baud = 9600;
  cfg.flow_control = 1;
  CHECK(rnc_host_add(s.b.host, SLOW_ID, &cfg) == RNC_OK);
  slow_flood(&s, 60, 100); /* a packet goes out every five seconds, when the wait ends */
  slow_close(&s);
  close(line);

  slow_open(&s);
  memset(&cfg, 0, sizeof(cfg));
  cfg.kind = RNC_HOST_SERIAL;
  line = slow_pty(&cfg.address);
  cfg.serial_baud = 115200;
  CHECK(rnc_host_add(s.b.host, SLOW_ID, &cfg) == RNC_OK);
  slow_flood(&s, 60, 85); /* fast, so the node waits for it, a tenth of the time at the most */
  CHECK(s.late);
  slow_close(&s);
  close(line);

  slow_open(&s);
  line = slow_pty(&cfg.address);
  cfg.serial_baud = 9600;
  CHECK(rnc_host_add(s.b.host, SLOW_ID, &cfg) == RNC_OK);
  slow_flood(&s, 90, 100);
  { /* the packet it was in the middle of is a minute old, and still sent to its end */
    rnc_host_framer parser = {0};
    unsigned frames = 0;
    for (i = 0; i < 500; ++i) {
      uint8_t bytes[512], decoded[RNC_IFAC_FRAME_MAX], command;
      size_t size;
      ssize_t k, got;
      bp_step(&s.b, 10);
      while ((got = read(line, bytes, sizeof(bytes))) > 0)
        for (k = 0; k < got; ++k)
          if (rnc_host_frame_feed(&parser, RNC_HOST_HDLC, bytes[k], &command, decoded, sizeof(decoded), &size) ==
              RNC_OK) {
            rnc_packet p;
            CHECK(rnc_packet_decode(decoded, size, &p) == RNC_OK && p.data_size == 400);
            ++frames;
          }
    }
    CHECK(frames > 2 && frames == slow_status(&s).tx_packets && !slow_status(&s).queued_frames);
  }
  slow_close(&s);
  close(line);
  puts("host slow device tests passed");
}
/* a station says its call sign on time, however much it has to send */
static void slow_callsign_test(void) {
  slow_rig s;
  rnc_host_config cfg = {0};
  radio_tap tap = {0};
  const uint8_t ready[] = {0xc0, 0x0f, 1, 0xc0};
  unsigned i, answered = 0, at = 0;
  slow_open(&s);
  cfg.kind = RNC_HOST_RNODE;
  tap.master = slow_pty(&cfg.address);
  cfg.serial_baud = 115200;
  cfg.frequency = 915000000;
  cfg.bandwidth = 125000;
  cfg.tx_power = 10;
  cfg.spreading_factor = 7;
  cfg.coding_rate = 5;
  cfg.flow_control = 1;
  cfg.id_callsign = "N0CALL";
  cfg.id_interval = 100;
  CHECK(rnc_host_add(s.b.host, SLOW_ID, &cfg) == RNC_OK);
  for (i = 0; i < 300; ++i) {
    bp_step(&s.b, 10);
    radio_drain(&tap);
  }
  CHECK(slow_status(&s).radio_ready);
  for (i = 0; i < 1100 && !at; ++i) { /* 110 s; a new packet waits whenever a place becomes free */
    unsigned k;
    char buf[8192];
    for (k = 0; k < 20; ++k) {
      slow_broadcast(&s, i * 20u + k);
      bp_step(&s.b, 5);
      bp_drain_events(&s.b);
      while (read(s.healthy, buf, sizeof(buf)) > 0) {
      }
      radio_drain(&tap);
      while (answered < tap.data_frames + tap.beacons) {
        CHECK(write(tap.master, ready, sizeof(ready)) == (ssize_t)sizeof(ready));
        ++answered;
      }
    }
    if (tap.beacons)
      at = i;
  }
  CHECK(tap.beacons == 1 && at >= 990 && at <= 1030); /* within two or three packets of its time */
  CHECK(tap.data_frames > 100 && slow_status(&s).tx_stalled);
  slow_close(&s);
  close(tap.master);
  puts("host slow interface call sign tests passed");
}
/* an interface that is not slow: what waits for its bit rate holds up the node a little, and nothing is lost on one
 * that only has a nominal rate */
static void slow_pace_test(void) {
  slow_rig s;
  uint64_t marks, asked;
  unsigned i;
  int peer;
  slow_open(&s);
  peer = bp_connect(&s.b, 0);
  slow_udp(&s, 250000, RNC_MODE_FULL, 0);
  marks = s.marks;
  asked = s.asked;
  for (i = 0; i < 2000; ++i) { /* 20 s at twice what it takes */
    slow_send(&s, peer, 1, 2 * i + 1, 450);
    if (i % 2)
      slow_send(&s, peer, 1, 2 * i + 2, 450);
    slow_run(&s, 10);
  }
  CHECK((s.marks - marks) / 2u * 100u >= (s.asked - asked) * 85u);
  CHECK(slow_status(&s).dropped_packets && s.arrived[1] > 1000);
  close(peer);
  slow_close(&s);

  slow_open(&s);
  peer = bp_connect(&s.b, 0);
  slow_udp(&s, 0, RNC_MODE_FULL, 0);
  for (i = 0; i < 4000; ++i) { /* two packets a millisecond for a second: one goes out */
    if (i < 1000) {
      slow_send(&s, peer, 2, 2 * i + 1, 100);
      slow_send(&s, peer, 2, 2 * i + 2, 100);
    }
    bp_step(&s.b, 1);
    bp_drain_events(&s.b);
    slow_sink_read(&s);
  }
  CHECK(!slow_status(&s).dropped_packets && s.arrived[2] == 2000 && !s.out_of_order);
  close(peer);
  slow_close(&s);
  puts("host interface pace tests passed");
}
/* announces are spaced by the node, as configured, and never stop it */
static unsigned slow_announce_run(unsigned mode, uint32_t cap, unsigned seconds) {
  slow_rig s;
  unsigned i;
  uint64_t marks, asked;
  slow_open(&s);
  slow_udp(&s, 1200, mode, cap);
  CHECK(!slow_status(&s).dropped_packets);
  marks = s.marks;
  asked = s.asked;
  for (i = 0; i < 20; ++i) {
    rnc_packet p = bp_announce(&s.b);
    CHECK(rnc_node_input(s.b.node, bp_peer(0), &p, 1700000000, s.b.now) == RNC_OK);
    slow_run(&s, 100);
  }
  slow_run(&s, seconds * 1000u);
  CHECK((s.marks - marks) / 2u >= s.asked - asked);
  CHECK(!slow_status(&s).dropped_packets);
  i = s.announces;
  slow_close(&s);
  return i;
}
static void slow_announces_test(void) {
  unsigned n;
  /* an announce is some 180 bytes, 1.2 s on the air at 1200 bit/s: one a minute at 2 %, one in 6 s at 20 % */
  n = slow_announce_run(RNC_MODE_FULL, 0, 130);
  CHECK(n >= 2 && n <= 4);
  n = slow_announce_run(RNC_MODE_FULL, 200, 130);
  CHECK(n >= 20 && n <= 23);
  n = slow_announce_run(RNC_MODE_INTERNAL, 0, 130); /* no spacing; some come late, held back as a new peer's */
  CHECK(n >= 20);
  puts("host slow interface announce tests passed");
}
/* the queue is shared by sender, and the senders take turns */
static void slow_share_test(void) {
  slow_rig s;
  int flooder, other, quiet;
  unsigned i, sent = 0;
  uint32_t serial = 0, before;
  slow_open(&s);
  flooder = bp_connect(&s.b, 0);
  other = bp_connect(&s.b, 0);
  quiet = bp_connect(&s.b, 0);
  slow_udp(&s, 1200, RNC_MODE_FULL, 0);
  for (i = 0; i < 3000; ++i) { /* 5 minutes: 30 packets a second, 2 a second, one every ten seconds */
    unsigned k;
    for (k = 0; k < 3; ++k)
      slow_send(&s, flooder, 1, ++serial, 400);
    if (i % 5 == 0)
      slow_send(&s, other, 2, ++serial, 400);
    if (i % 100 == 50) {
      slow_send(&s, quiet, 3, ++serial, 50);
      ++sent;
    }
    slow_run(&s, 100);
  }
  slow_run(&s, 10000);
  CHECK(sent == 30 && s.arrived[3] == sent);
  /* the two that send more than there is room for get the same */
  CHECK(s.arrived[1] >= 35 && s.arrived[2] >= 35);
  CHECK(s.arrived[1] <= s.arrived[2] + 2 && s.arrived[2] <= s.arrived[1] + 2);
  CHECK(!s.out_of_order);
  /* what the node sends itself does not make room for the others, and has its turn like them (20 turns in a minute) */
  slow_run(&s, 100000); /* nothing is left of the traffic so far */
  CHECK(!slow_status(&s).queued_frames);
  before = s.arrived[1];
  for (i = 0; i < 20; ++i)
    slow_send(&s, -1, 4, i + 1, 400);
  for (i = 0; i < 600; ++i) {
    slow_send(&s, flooder, 1, ++serial, 400);
    slow_run(&s, 100);
  }
  before = s.arrived[1] - before;
  CHECK(s.arrived[4] >= 8 && before >= 8 && s.arrived[4] <= before + 3 && before <= s.arrived[4] + 3);
  CHECK(!s.out_of_order);
  /* with its queue full of its own packets it gives none up */
  for (i = 0; i < 400 && slow_status(&s).queued_frames; ++i)
    slow_run(&s, 1000);
  {
    uint64_t dropped;
    slow_run(&s, 5000); /* the last one has left the air */
    dropped = slow_status(&s).dropped_packets;
    for (i = 0; i < RNC_HOST_QUEUE_FRAMES + 1u; ++i) { /* the first is on its way at once */
      slow_send(&s, -1, 5, i + 1, 20);
      bp_step(&s.b, 2);
    }
    CHECK(slow_status(&s).dropped_packets == dropped && slow_status(&s).queued_frames == RNC_HOST_QUEUE_FRAMES);
    for (i = 0; i < 5; ++i)
      slow_send(&s, flooder, 1, ++serial, 400);
    slow_run(&s, 100);
    CHECK(slow_status(&s).dropped_packets == dropped + 5u);
    slow_run(&s, 20000);
    CHECK(s.arrived[5] == RNC_HOST_QUEUE_FRAMES + 1u);
  }
  close(flooder);
  close(other);
  close(quiet);
  slow_close(&s);
  /* the busiest sender loses its newest packets: those that waited longest still go out */
  slow_open(&s);
  flooder = bp_connect(&s.b, 0);
  other = bp_connect(&s.b, 0);
  slow_udp(&s, 1200, RNC_MODE_FULL, 0);
  slow_run(&s, 5000); /* an announce has left the air */
  for (i = 0; i < RNC_HOST_QUEUE_FRAMES + 1u; ++i) {
    slow_send(&s, flooder, 1, i + 1, 200);
    slow_run(&s, 10);
  }
  CHECK(slow_status(&s).queued_frames == RNC_HOST_QUEUE_FRAMES && !slow_status(&s).dropped_packets);
  for (i = 0; i < 5; ++i) {
    slow_send(&s, other, 2, i + 1, 200);
    slow_run(&s, 10);
  }
  CHECK(slow_status(&s).queued_frames == RNC_HOST_QUEUE_FRAMES && slow_status(&s).dropped_packets == 5);
  slow_run(&s, 100000);
  CHECK(s.arrived[2] == 5 && s.arrived[1] == RNC_HOST_QUEUE_FRAMES + 1u - 5u && s.last[1] == s.arrived[1]);
  close(flooder);
  close(other);
  slow_close(&s);
  puts("host slow interface sharing tests passed");
}
/* a packet that has waited a minute is not sent */
static void slow_old_test(void) {
  slow_rig s;
  unsigned i;
  slow_open(&s);
  slow_udp(&s, 1200, RNC_MODE_FULL, 0);
  for (i = 0; i < 30; ++i)
    slow_send(&s, -1, 1, i + 1, 400);
  slow_run(&s, 120000); /* 30 packets need 84 s */
  CHECK(!slow_status(&s).queued_frames);
  CHECK(s.arrived[1] >= 20 && s.arrived[1] <= 23 && s.last[1] == s.arrived[1]); /* the first ones */
  CHECK(slow_status(&s).dropped_packets == 30u - s.arrived[1]);
  slow_close(&s);
  /* at 100 bit/s a full packet takes 40 s: the limit is the time of four of them */
  slow_open(&s);
  slow_udp(&s, 100, RNC_MODE_FULL, 0);
  for (i = 0; i < 4; ++i)
    slow_send(&s, -1, 1, i + 1, 450);
  slow_run(&s, 200000);
  CHECK(s.arrived[1] == 4);
  slow_close(&s);
  puts("host slow interface age tests passed");
}
/* Transfers between two hosts over UDP interfaces with the given bit rate. What one sends reaches the other after its
 * time on the air, as on a radio: the packets go to sockets of the test, which pass them on then. */
typedef struct air_way {
  int fd;
  struct sockaddr_in to;
  uint64_t busy_until;
  struct {
    uint64_t due;
    size_t size;
    uint8_t data[RNC_MAX_MTU];
  } packet[64];
  size_t head, count;
} air_way;
static void air_pass(air_way *a, uint32_t bitrate, uint64_t now) {
  ssize_t got;
  while (a->count < 64u) {
    size_t at = (a->head + a->count) % 64u;
    got = recv(a->fd, a->packet[at].data, sizeof(a->packet[at].data), MSG_DONTWAIT);
    if (got <= 0)
      break;
    a->busy_until = (a->busy_until > now ? a->busy_until : now) + (uint64_t)got * 8000u / bitrate + 1u;
    a->packet[at].due = a->busy_until;
    a->packet[at].size = (size_t)got;
    ++a->count;
  }
  while (a->count && a->packet[a->head].due <= now) {
    CHECK(sendto(a->fd, a->packet[a->head].data, a->packet[a->head].size, 0, (struct sockaddr *)&a->to,
                 sizeof(a->to)) == (ssize_t)a->packet[a->head].size);
    a->head = (a->head + 1u) % 64u;
    --a->count;
  }
}
typedef struct transfer_end {
  rnc_node *node;
  rnc_host *host;
  rnc_identity id;
  unsigned seed, got;
} transfer_end;
static rnc_result transfer_received(void *context, const uint8_t *who, const uint8_t *name, size_t name_size,
                                    const uint8_t *data, size_t size) {
  size_t i;
  (void)who;
  CHECK(name_size == 1);
  for (i = 0; i < size; ++i)
    CHECK(data[i] == (uint8_t)((i * 7919u >> 3) + name[0]));
  ++((transfer_end *)context)->got;
  return RNC_OK;
}
static unsigned transfer_run(uint32_t bitrate, unsigned files, size_t size, unsigned limit_s) {
  transfer_end e[2];
  rnc_transfer_config tc = {0};
  rnc_transfer_listener *listener;
  rnc_transfer_client *client;
  rnc_host_status st;
  rnc_packet announce;
  uint8_t destination[16], *data = malloc(size);
  uint16_t port[2];
  static air_way way[2];
  uint64_t now = 1000, began;
  unsigned i, k, done = 0;
  CHECK(data);
  memset(e, 0, sizeof(e));
  memset(way, 0, sizeof(way));
  for (i = 0; i < 2; ++i) { /* two free ports */
    struct sockaddr_in a = {0};
    socklen_t n = sizeof(a);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(fd >= 0 && !bind(fd, (struct sockaddr *)&a, n) && !getsockname(fd, (struct sockaddr *)&a, &n));
    port[i] = ntohs(a.sin_port);
    close(fd);
  }
  for (i = 0; i < 2; ++i) {
    rnc_host_config cfg = {0};
    e[i].seed = 11u + i;
    CHECK(rnc_identity_generate(&e[i].id, random_bytes, &e[i].seed) == RNC_OK);
    e[i].node = rnc_node_new(&e[i].id, 0, random_bytes, &e[i].seed);
    e[i].host = e[i].node ? rnc_host_new(e[i].node) : NULL;
    CHECK(e[i].host);
    cfg.kind = RNC_HOST_UDP;
    cfg.address = cfg.target = "127.0.0.1";
    cfg.port = port[i];
    {
      struct sockaddr_in a = {0};
      socklen_t n = sizeof(a);
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      way[i].fd = socket(AF_INET, SOCK_DGRAM, 0);
      CHECK(way[i].fd >= 0 && !bind(way[i].fd, (struct sockaddr *)&a, n) &&
            !getsockname(way[i].fd, (struct sockaddr *)&a, &n));
      cfg.target_port = ntohs(a.sin_port);
      way[i].to = a;
      way[i].to.sin_port = htons(port[!i]);
    }
    cfg.bitrate = bitrate;
    CHECK(rnc_host_add(e[i].host, 1, &cfg) == RNC_OK);
  }
  CHECK(rnc_node_add_destination(e[1].node, &e[1].id, "rncp.receive", NULL, 0, destination) == RNC_OK);
  tc.allow_all = 1;
  tc.received = transfer_received;
  tc.context = &e[1];
  listener = rnc_transfer_listener_new(e[1].node, &e[1].id, destination, &tc, random_bytes, &e[1].seed);
  client = rnc_transfer_client_new(e[0].node, 1u << 20, random_bytes, &e[0].seed);
  CHECK(listener && client);
  CHECK(rnc_announce_create(&e[1].id, "rncp.receive", NULL, 0, 1700000000, random_bytes, &e[1].seed, &announce) ==
            RNC_OK &&
        rnc_node_input(e[0].node, 1, &announce, 1700000000, now) == RNC_OK);
  rnc_transfer_client_set_compression(client, 0);
  for (k = 0; k < files; ++k) {
    uint8_t name = (uint8_t)('a' + k);
    for (i = 0; i < size; ++i)
      data[i] = (uint8_t)((i * 7919u >> 3) + name);
    CHECK(rnc_transfer_send(client, destination, &e[0].id, &name, 1, data, size, k + 1u, limit_s * 1000u, 1700000000,
                            now) == RNC_OK);
  }
  for (began = now; done < files && now < began + limit_s * 1000u + 1000u; now += 5) {
    rnc_transfer_result result;
    for (i = 0; i < 2; ++i) {
      rnc_host_event ev;
      air_pass(&way[i], bitrate, now);
      CHECK(rnc_host_step(e[i].host, 0, 1700000000, now) == RNC_OK);
      while (rnc_host_poll(e[i].host, &ev) == RNC_OK)
        if (ev.type == RNC_HOST_NODE)
          (void)(i ? rnc_transfer_listener_input(listener, &ev.node, 1700000000, now)
                   : rnc_transfer_client_input(client, &ev.node, 1700000000, now));
    }
    (void)rnc_transfer_listener_tick(listener, 1700000000, now);
    (void)rnc_transfer_client_tick(client, 1700000000, now);
    while (rnc_transfer_client_poll(client, &result, NULL, 0) == RNC_OK) {
      CHECK(result.status == RNC_TRANSFER_DONE);
      ++done;
    }
  }
  CHECK(done == files && e[1].got == files);
  CHECK(rnc_host_get_status(e[0].host, 1, &st) == RNC_OK);
  k = (unsigned)((now - began) / 1000u);
  printf("%u file(s) of %u bytes at %u bit/s: %u s, %u packets sent, %u dropped\n", files, (unsigned)size,
         (unsigned)bitrate, k, (unsigned)st.tx_packets, (unsigned)st.dropped_packets);
  free(data);
  rnc_transfer_listener_free(listener);
  rnc_transfer_client_free(client);
  for (i = 0; i < 2; ++i) {
    rnc_host_free(e[i].host);
    rnc_node_free(e[i].node);
    rnc_identity_clear(&e[i].id);
    close(way[i].fd);
  }
  return k;
}
/* Parts are dropped when more is under way than the queue holds; the receiver asks for them again. The bounds are a
 * half more than it took when this was written, which was no longer than when the node waited for the queue. */
static void slow_transfer_test(void) {
  CHECK(transfer_run(1200, 1, 8000, 600) < 130);
  CHECK(transfer_run(1200, 3, 8000, 900) < 700);
  CHECK(transfer_run(5469, 4, 12000, 900) < 170);
  CHECK(transfer_run(115200, 3, 300000, 600) < 130);
  CHECK(transfer_run(250000, 3, 300000, 300) < 75);
  puts("host slow transfer tests passed");
}
static void ax25_test(void) {
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  uint8_t key[64] = {0}, ready[RNC_HOST_FRAME_MAX], header[16];
  unsigned rng = 0, i;
  size_t count = 0, ready_size, k;
  tnc_frame frames[16];
  rnc_host_framer parser = {0};
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_packet plain = {0};
  const uint8_t setup[][2] = {{0x01, 35}, {0x04, 2}, {0x02, 64},
                              {0x03, 2},  {0x0f, 1}};
  const char dst[] = "APZRNS", src[] = "N0CALL";
  CHECK(master >= 0 && !grantpt(master) && !unlockpt(master));
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_AX25;
  cfg.address = ptsname(master);
  cfg.serial_baud = 115200;
  cfg.callsign = "ab";
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_INVALID);
  cfg.callsign = "n0call";
  cfg.ssid = 16;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_INVALID);
  cfg.ssid = 3;
  cfg.flow_control = 1;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  plain.flags = 8;
  plain.data_size = 1;
  plain.data[0] = 0x11;
  CHECK(rnc_node_send(node, &plain, 1700000000, 100) == RNC_OK);
  for (i = 0; i < 100 && count < 6; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, 100 + 100u * i) == RNC_OK);
    count = tnc_read(master, &parser, frames, count, 16);
  }
  CHECK(count == 6);
  for (k = 0; k < 5; ++k)
    CHECK(frames[k].command == setup[k][0] && frames[k].size == 1 &&
          frames[k].data[0] == setup[k][1]);
  CHECK(frames[5].command == 0 && frames[5].size > 16);
  for (k = 0; k < 6; ++k) {
    header[k] = (uint8_t)(dst[k] << 1);
    header[7 + k] = (uint8_t)(src[k] << 1);
  }
  header[6] = 0x60;
  header[13] = 0x60 | (3 << 1) | 1;
  header[14] = 0x03;
  header[15] = 0xf0;
  CHECK(!memcmp(frames[5].data, header, 16));
  /* with flow control, the next packet waits for the TNC's ready frame */
  CHECK(rnc_node_send(node, &plain, 1700000001, 1000) == RNC_OK);
  for (i = 0; i < 20; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000001, 1000 + 100u * i) == RNC_OK);
    count = tnc_read(master, &parser, frames, count, 16);
  }
  CHECK(count == 6);
  CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, 0x0f,
                              (const uint8_t[]){1}, 1, ready,
                              sizeof(ready), &ready_size) == RNC_OK);
  CHECK(write(master, ready, ready_size) == (ssize_t)ready_size);
  for (i = 0; i < 20; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000001, 3000 + 100u * i) == RNC_OK);
    count = tnc_read(master, &parser, frames, count, 16);
  }
  CHECK(count == 7 && frames[6].command == 0);
  /* a frame arriving from the TNC has its AX.25 header stripped */
  {
    uint8_t echo[RNC_HOST_FRAME_MAX];
    size_t echo_size;
    CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, 0, frames[6].data,
                                frames[6].size, echo, sizeof(echo),
                                &echo_size) == RNC_OK);
    CHECK(write(master, echo, echo_size) == (ssize_t)echo_size);
  }
  for (i = 0; i < 20; ++i)
    CHECK(rnc_host_step(host, 0, 1700000001, 5000 + 100u * i) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK);
  CHECK(status.kind == RNC_HOST_AX25 && status.rx_packets == 1 &&
        status.tx_packets == 2);
  rnc_host_free(host);
  rnc_node_free(node);
  close(master);
  puts("host AX.25 KISS tests passed");
}
static int flap_connect(uint16_t port) {
  struct sockaddr_in a = {0};
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
  CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
  return fd;
}
/* A fresh connection to the listener: 1 when it is served (still open), 0 when it is closed without service. */
static int served(rnc_host *host, uint16_t port, uint64_t *now, int *keep) {
  const int fd = flap_connect(port);
  uint8_t byte;
  ssize_t got = -1;
  unsigned i;
  for (i = 0; i < 20 && got < 0; ++i) {
    CHECK(rnc_host_step(host, 5, 1700000000, *now += 10) == RNC_OK);
    got = recv(fd, &byte, 1, 0);
  }
  if (got == 0 || !keep)
    close(fd);
  else
    *keep = fd;
  return got != 0;
}
/* BackboneInterface's client_limit and the blocked_ips list. */
static void listen_limits_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  uint64_t now = 100;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status, plain;
  char blocked[64];
  int a = -1, b = -1;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  cfg.client_limit = 2;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.bound_port);
  CHECK(served(host, status.bound_port, &now, &a));
  CHECK(served(host, status.bound_port, &now, &b));
  CHECK(!served(host, status.bound_port, &now, NULL)); /* a third is turned away */
  close(a);
  for (i = 0; i < 20; ++i)
    CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
  CHECK(served(host, status.bound_port, &now, &a)); /* a place has come free */
  close(a);
  close(b);
  /* blocked addresses: refused by the listeners that heed the list, not by others */
  CHECK(rnc_host_block_ip(host, "not an address") == RNC_INVALID);
  CHECK(rnc_host_block_ip(host, "192.0.2.7") == RNC_OK && rnc_host_block_ip(host, "127.0.0.1") == RNC_OK);
  cfg.client_limit = 0;
  cfg.refuse_blocked = 1;
  CHECK(rnc_host_add(host, 2, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(host, 2, &plain) == RNC_OK && plain.bound_port);
  CHECK(!served(host, plain.bound_port, &now, NULL));
  CHECK(served(host, status.bound_port, &now, NULL)); /* listener 1 does not heed the list */
  CHECK(rnc_host_get_status(host, 2, &plain) == RNC_OK && plain.blocked_ips == 2);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.blocked_ips == 0);
  CHECK(rnc_host_blocked_ip(host, 2, 0, blocked, sizeof(blocked)) == RNC_OK && !strcmp(blocked, "192.0.2.7"));
  CHECK(rnc_host_blocked_ip(host, 2, 1, blocked, sizeof(blocked)) == RNC_OK && !strcmp(blocked, "127.0.0.1"));
  CHECK(rnc_host_blocked_ip(host, 2, 2, blocked, sizeof(blocked)) == RNC_AGAIN);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host listener limits tests passed");
}
static void fast_flap_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i, round;
  uint64_t now = 100;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  cfg.fast_flap.enabled = 1;
  cfg.fast_flap.grace = 2;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.bound_port);
  /* three short-lived connections exceed a grace of two */
  for (round = 0; round < 3; ++round) {
    int fd = flap_connect(status.bound_port);
    uint8_t byte;
    for (i = 0; i < 10; ++i)
      CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
    CHECK(recv(fd, &byte, 1, 0) < 0 && errno == EAGAIN); /* accepted, open */
    close(fd);
    for (i = 0; i < 10; ++i)
      CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
  }
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
        status.blocked_ips == 1);
  {
    int fd = flap_connect(status.bound_port);
    uint8_t byte;
    ssize_t got = -1;
    for (i = 0; i < 20 && got < 0; ++i) {
      CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
      got = recv(fd, &byte, 1, 0);
    }
    CHECK(got == 0); /* refused: closed without service */
    close(fd);
  }
  /* the block lapses 12 h after the last flap */
  CHECK(rnc_host_step(host, 0, 1700000000, now + 12u * 3600u * 1000u + 1000u) ==
        RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
        status.blocked_ips == 0);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host fast-flap tests passed");
}
static int tcp_listener(int family, uint16_t *port) {
  struct sockaddr_storage a = {0};
  socklen_t n = sizeof(a);
  int fd = socket(family, SOCK_STREAM, 0), one = 1;
  CHECK(fd >= 0);
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  if (family == AF_INET) {
    struct sockaddr_in *v4 = (struct sockaddr_in *)&a;
    v4->sin_family = AF_INET;
    v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    v4->sin_port = htons(*port);
  } else {
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&a;
    v6->sin6_family = AF_INET6;
    v6->sin6_addr = in6addr_loopback;
    v6->sin6_port = htons(*port);
  }
  if (bind(fd, (struct sockaddr *)&a, family == AF_INET
                                          ? sizeof(struct sockaddr_in)
                                          : sizeof(struct sockaddr_in6)) < 0) {
    close(fd);
    return -1;
  }
  CHECK(listen(fd, 4) == 0);
  CHECK(getsockname(fd, (struct sockaddr *)&a, &n) == 0);
  *port = ntohs(family == AF_INET ? ((struct sockaddr_in *)&a)->sin_port
                                  : ((struct sockaddr_in6 *)&a)->sin6_port);
  CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
  return fd;
}
static int accept_within(rnc_host *host, int listener, uint64_t *now,
                         unsigned steps) {
  unsigned i;
  for (i = 0; i < steps; ++i) {
    int fd;
    CHECK(rnc_host_step(host, 5, 1700000000, *now += 10) == RNC_OK);
    fd = accept(listener, NULL, NULL);
    if (fd >= 0)
      return fd;
  }
  return -1;
}
/* An interface told to refuse this machine does not connect to a name that leads here, now or at a later lookup;
 * one that was not told does. */
static void refuse_local_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0;
  uint16_t port = 0;
  uint64_t now = 1000;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_status st;
  rnc_host_config cfg = {0};
  struct addrinfo hints = {0}, *found = NULL;
  int listener, accepted, refuse;
  hints.ai_socktype = SOCK_STREAM;
  CHECK(!getaddrinfo("localhost", "1", &hints, &found) && found);
  listener = tcp_listener(found->ai_family, &port); /* where a connection to the name arrives */
  freeaddrinfo(found);
  CHECK(listener >= 0 && rnc_identity_from_private(&id, key) == RNC_OK);
  CHECK((node = rnc_node_new(&id, 0, random_bytes, &rng)) != NULL);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "localhost";
  cfg.port = port;
  cfg.reconnect_wait_ms = 50;
  for (refuse = 0; refuse < 2; ++refuse) {
    host = rnc_host_new(node);
    CHECK(host && rnc_host_refuse_local(host, 1) == RNC_STATE);
    CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
    if (refuse)
      CHECK(rnc_host_refuse_local(host, 1) == RNC_OK);
    accepted = accept_within(host, listener, &now, 100);
    CHECK((accepted >= 0) == !refuse);
    CHECK(rnc_host_get_status(host, 1, &st) == RNC_OK);
    if (refuse)
      CHECK(!st.online && st.last_errno == EACCES);
    else
      close(accepted);
    rnc_host_free(host);
  }
  CHECK(rnc_host_refuse_local(NULL, 1) == RNC_INVALID);
  close(listener);
  rnc_node_free(node);
  puts("host refuse local tests passed");
}
/* A client added before the first step, on a clock far from zero (a real
 * monotonic clock), must connect at once, not after a reconnect wait. */
static void connect_late_clock_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  uint64_t now = 3000000;
  uint16_t port = 0;
  int listener, accepted;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  listener = tcp_listener(AF_INET, &port);
  CHECK(host && listener >= 0);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "127.0.0.1";
  cfg.port = port;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 50);
  CHECK(accepted >= 0);
  for (i = 0; i < 20; ++i)
    CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.online &&
        status.last_errno == 0);
  close(accepted);
  close(listener);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host late clock connect test passed");
}
/* outgoing = No: the interface still receives, but nothing is sent on it,
 * including on the connections a listener accepts. */
static void no_output_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  uint64_t now = 100;
  uint16_t port = 0;
  int listener, accepted, client;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_packet plain = {0};
  uint8_t bytes[64];
  ssize_t got = -1;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  plain.flags = 8;
  plain.data_size = 1;
  plain.data[0] = 0x11;
  /* client interface */
  host = rnc_host_new(node);
  listener = tcp_listener(AF_INET, &port);
  CHECK(host && listener >= 0);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "127.0.0.1";
  cfg.port = port;
  cfg.no_output = 1;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 50);
  CHECK(accepted >= 0);
  CHECK(rnc_node_send(node, &plain, 1700000000, now) == RNC_OK);
  for (i = 0; i < 50; ++i) {
    CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
    got = recv(accepted, bytes, sizeof(bytes), MSG_DONTWAIT);
    CHECK(got <= 0 && (got == 0 || errno == EAGAIN || errno == EWOULDBLOCK));
  }
  close(accepted);
  close(listener);
  rnc_host_free(host);
  /* the same interface with output enabled does send */
  host = rnc_host_new(node);
  listener = tcp_listener(AF_INET, &port);
  CHECK(host && listener >= 0);
  cfg.port = port;
  cfg.no_output = 0;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 50);
  CHECK(accepted >= 0);
  CHECK(rnc_node_send(node, &plain, 1700000000, now) == RNC_OK);
  got = -1;
  for (i = 0; i < 50 && got <= 0; ++i) {
    CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
    got = recv(accepted, bytes, sizeof(bytes), MSG_DONTWAIT);
  }
  CHECK(got > 0);
  close(accepted);
  close(listener);
  rnc_host_free(host);
  /* accepted connections of a listener inherit it */
  host = rnc_host_new(node);
  CHECK(host);
  memset(&cfg, 0, sizeof(cfg));
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  cfg.no_output = 1;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  {
    rnc_host_status status;
    struct sockaddr_in addr;
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && status.bound_port);
    client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(status.bound_port);
    CHECK(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  }
  for (i = 0; i < 20; ++i)
    CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
  CHECK(rnc_node_send(node, &plain, 1700000000, now) == RNC_OK);
  for (i = 0; i < 50; ++i) {
    CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
    got = recv(client, bytes, sizeof(bytes), MSG_DONTWAIT);
    CHECK(got <= 0 && (got == 0 || errno == EAGAIN || errno == EWOULDBLOCK));
  }
  close(client);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host no output test passed");
}
/* `i2p_tunneled`: a TCP interface that runs over an I2P tunnel uses the reference's I2P dead-peer timings
 * (probe after 10 s idle, every 9 s, 5 times; unacknowledged data aborts after 45 s). */
static void i2p_tunneled_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0;
  uint64_t now = 100;
  uint16_t port = 0;
  int listener, accepted, fd, found = 0, value;
  socklen_t n = sizeof(value);
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = node ? rnc_host_new(node) : NULL;
  CHECK(host);
  listener = tcp_listener(AF_INET, &port);
  CHECK(listener >= 0);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "127.0.0.1";
  cfg.port = port;
  cfg.i2p_tunneled = 1;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 50);
  CHECK(accepted >= 0);
  for (fd = 3; fd < 256; ++fd) {
    struct sockaddr_in peer;
    socklen_t peer_size = sizeof(peer);
    if (fd == listener || fd == accepted ||
        getpeername(fd, (struct sockaddr *)&peer, &peer_size) != 0 || peer.sin_family != AF_INET ||
        ntohs(peer.sin_port) != port)
      continue;
    found = 1;
#ifdef __linux__
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &value, &n) == 0 && value == 10);
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &value, &n) == 0 && value == 9);
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &value, &n) == 0 && value == 5);
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &value, &n) == 0 && value == 45000);
#else
    (void)value;
    (void)n;
#endif
  }
  CHECK(found);
  close(accepted);
  close(listener);
  rnc_host_free(host);
  rnc_node_free(node);
}
static void tcp_options_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  uint64_t now = 100;
  uint16_t port = 0, free_port = 0;
  int listener, accepted, one = 1, value;
  socklen_t n;
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_host_status status;
  rnc_packet plain = {0};
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  plain.flags = 8;
  plain.data_size = 1;
  plain.data[0] = 0x11;
  (void)one;
  /* keepalive and user timeout on the host's connected socket */
  host = rnc_host_new(node);
  CHECK(host);
  listener = tcp_listener(AF_INET, &port);
  CHECK(listener >= 0);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.address = "127.0.0.1";
  cfg.port = port;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 50);
  CHECK(accepted >= 0);
  {
    int fd, found = 0;
    for (fd = 3; fd < 256; ++fd) {
      struct sockaddr_in peer;
      socklen_t peer_size = sizeof(peer);
      if (fd == listener || fd == accepted ||
          getpeername(fd, (struct sockaddr *)&peer, &peer_size) != 0 ||
          peer.sin_family != AF_INET || ntohs(peer.sin_port) != port)
        continue;
      found = 1;
      n = sizeof(value);
      /* BSD kernels report boolean options as their flag bit, not 1 */
      CHECK(getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &value, &n) == 0 &&
            value != 0);
      /* small frames must not wait for an ACK (Nagle), as in the reference */
      CHECK(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &n) == 0 &&
            value != 0);
#ifdef __linux__
      CHECK(getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &value, &n) == 0 &&
            value == 5);
      CHECK(getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &value, &n) == 0 &&
            value == 2);
      CHECK(getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &value, &n) == 0 &&
            value == 12);
      CHECK(getsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &value, &n) == 0 &&
            value == 24000);
#endif
    }
    CHECK(found);
  }
  close(accepted);
  rnc_host_free(host);
  /* kiss_framing: data frames are FEND 0x00 ... FEND instead of HDLC */
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kiss_framing = 1;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  accepted = accept_within(host, listener, &now, 50);
  CHECK(accepted >= 0);
  CHECK(rnc_node_send(node, &plain, 1700000000, now) == RNC_OK);
  {
    uint8_t bytes[64];
    ssize_t got = -1;
    for (i = 0; i < 50 && got <= 0; ++i) {
      CHECK(rnc_host_step(host, 5, 1700000000, now += 10) == RNC_OK);
      got = recv(accepted, bytes, sizeof(bytes), MSG_DONTWAIT);
    }
    CHECK(got > 3 && bytes[0] == 0xc0 && bytes[1] == 0x00 &&
          bytes[got - 1] == 0xc0);
  }
  close(accepted);
  rnc_host_free(host);
  close(listener);
  /* max_reconnect_tries stops retrying; reconnect_wait_ms paces attempts */
  listener = tcp_listener(AF_INET, &free_port);
  CHECK(listener >= 0);
  close(listener); /* nothing listens on free_port now */
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kiss_framing = 0;
  cfg.port = free_port;
  cfg.reconnect_wait_ms = 50;
  cfg.max_reconnect_tries = 2;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  for (i = 0; i < 100; ++i)
    CHECK(rnc_host_step(host, 1, 1700000000, now += 10) == RNC_OK);
  listener = tcp_listener(AF_INET, &free_port);
  CHECK(listener >= 0);
  CHECK(accept_within(host, listener, &now, 100) < 0);
  CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && !status.online);
  close(listener);
  rnc_host_free(host);
  /* without a limit, the same client connects once the listener appears */
  host = rnc_host_new(node);
  CHECK(host);
  cfg.max_reconnect_tries = 0;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  for (i = 0; i < 20; ++i)
    CHECK(rnc_host_step(host, 1, 1700000000, now += 10) == RNC_OK);
  listener = tcp_listener(AF_INET, &free_port);
  CHECK(listener >= 0);
  accepted = accept_within(host, listener, &now, 100);
  CHECK(accepted >= 0);
  close(accepted);
  close(listener);
  rnc_host_free(host);
  /* prefer_ipv6 picks the IPv6 address of a name that has both */
  {
    struct addrinfo hints = {0}, *res = NULL;
    uint16_t port6 = 0;
    int listener6;
    int v4 = 0, v6 = 0;
    struct addrinfo *entry;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo("localhost", "1", &hints, &res) == 0)
      for (entry = res; entry; entry = entry->ai_next) {
        v4 |= entry->ai_family == AF_INET;
        v6 |= entry->ai_family == AF_INET6;
      }
    if (res)
      freeaddrinfo(res);
    /* needs a dual-stack "localhost"; skipped where the resolver has no ::1 */
    listener6 = v4 && v6 ? tcp_listener(AF_INET6, &port6) : -1;
    if (listener6 < 0)
      puts("prefer_ipv6 check skipped: localhost is not dual-stack here");
    if (listener6 >= 0) {
      host = rnc_host_new(node);
      CHECK(host);
      cfg.address = "localhost";
      cfg.port = port6;
      cfg.reconnect_wait_ms = 50;
      cfg.prefer_ipv6 = 1;
      CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
      accepted = accept_within(host, listener6, &now, 100);
      CHECK(accepted >= 0);
      close(accepted);
      close(listener6);
      rnc_host_free(host);
    }
  }
  /* a connect that never completes is abandoned after connect_timeout_ms. The
   * saturated accept queue that stalls the handshake is Linux behaviour; other
   * kernels complete or refuse the connection instead. */
#ifdef __linux__
  {
    uint16_t stuck_port = 0;
    int stuck = tcp_listener(AF_INET, &stuck_port), fillers[8], k;
    struct sockaddr_in a = {0};
    CHECK(stuck >= 0);
    CHECK(listen(stuck, 0) == 0);
    a.sin_family = AF_INET;
    a.sin_port = htons(stuck_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (k = 0; k < 8; ++k) { /* saturate the accept queue so SYNs are dropped */
      fillers[k] = socket(AF_INET, SOCK_STREAM, 0);
      CHECK(fcntl(fillers[k], F_SETFL, O_NONBLOCK) == 0);
      (void)connect(fillers[k], (struct sockaddr *)&a, sizeof(a));
    }
    host = rnc_host_new(node);
    CHECK(host);
    cfg.address = "127.0.0.1";
    cfg.port = stuck_port;
    cfg.prefer_ipv6 = 0;
    cfg.connect_timeout_ms = 200;
    cfg.reconnect_wait_ms = 100000;
    CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK && !status.online);
    CHECK(rnc_host_step(host, 0, 1700000000, now += 100) == RNC_OK);
    CHECK(rnc_host_step(host, 0, 1700000000, now += 250) == RNC_OK);
    CHECK(rnc_host_get_status(host, 1, &status) == RNC_OK &&
          status.last_errno == ETIMEDOUT);
    rnc_host_free(host);
    for (k = 0; k < 8; ++k)
      close(fillers[k]);
    close(stuck);
  }
#endif
  rnc_node_free(node);
  puts("host TCP option tests passed");
}
static void serial_params_test(void) {
  unsigned rng = 0;
  uint8_t key[64] = {0};
  rnc_identity id;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    rnc_node *node = rnc_node_new(&id, 0, random_bytes, &rng);
    rnc_host *host = rnc_host_new(node);
    rnc_host_config cfg = {0};
    CHECK(master >= 0 && !grantpt(master) && !unlockpt(master));
    cfg.kind = RNC_HOST_SERIAL;
    cfg.address = ptsname(master);
    cfg.serial_baud = 115200;
    cfg.serial_databits = 9;
    CHECK(rnc_host_add(host, 1, &cfg) == RNC_INVALID);
    cfg.serial_databits = 8;
    cfg.serial_parity = 'X';
    CHECK(rnc_host_add(host, 1, &cfg) == RNC_INVALID);
    cfg.serial_parity = 'N';
    cfg.serial_stopbits = 3;
    CHECK(rnc_host_add(host, 1, &cfg) == RNC_INVALID);
    cfg.serial_databits = 7;
    cfg.serial_parity = 'E';
    cfg.serial_stopbits = 2;
    CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
    rnc_host_free(host);
    rnc_node_free(node);
    close(master);
  }
  puts("host serial parameter tests passed");
}
static void kiss_test(void) {
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  uint8_t key[64] = {0}, ready[RNC_HOST_FRAME_MAX];
  unsigned rng = 0, i;
  size_t count = 0, ready_size, k;
  tnc_frame frames[16];
  rnc_host_framer parser = {0};
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  rnc_packet plain = {0};
  const uint8_t setup[][2] = {{0x01, 10}, {0x04, 2}, {0x02, 64},
                              {0x03, 2},  {0x0f, 1}};
  CHECK(master >= 0 && !grantpt(master) && !unlockpt(master));
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  CHECK(node);
  host = rnc_host_new(node);
  CHECK(host);
  cfg.kind = RNC_HOST_KISS;
  cfg.address = ptsname(master);
  cfg.serial_baud = 115200;
  cfg.preamble_ms = 100;
  cfg.flow_control = 1;
  cfg.id_callsign = "N0CALL";
  cfg.id_interval = 10;
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  plain.flags = 8;
  plain.data_size = 1;
  plain.data[0] = 0x11;
  CHECK(rnc_node_send(node, &plain, 1700000000, 100) == RNC_OK);
  for (i = 0; i < 100 && count < 6; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000000, 100 + 100u * i) == RNC_OK);
    count = tnc_read(master, &parser, frames, count, 16);
  }
  CHECK(count == 6);
  for (k = 0; k < 5; ++k)
    CHECK(frames[k].command == setup[k][0] && frames[k].size == 1 &&
          frames[k].data[0] == setup[k][1]);
  /* plain KISS carries the packet itself, with no AX.25 header */
  CHECK(frames[5].command == 0 && frames[5].size < 30 &&
        frames[5].data[0] == 0x08);
  CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, 0x0f,
                              (const uint8_t[]){1}, 1, ready, sizeof(ready),
                              &ready_size) == RNC_OK);
  CHECK(write(master, ready, ready_size) == (ssize_t)ready_size);
  for (i = 0; i < 5; ++i) {
    CHECK(rnc_host_step(host, 0, 1700000001, 11000 + 100u * i) == RNC_OK);
    count = tnc_read(master, &parser, frames, count, 16);
  }
  CHECK(count == 7 && frames[6].command == 0 && frames[6].size == 6 &&
        !memcmp(frames[6].data, "N0CALL", 6)); /* station ID after 10 s */
  rnc_host_free(host);
  rnc_node_free(node);
  close(master);
  puts("host KISS tests passed");
}
typedef struct host_journal {
  unsigned count;
  int level[16];
  char text[16][160];
} host_journal;
static void host_record(void *context, int level, const char *module,
                        const char *message) {
  host_journal *j = context;
  if (j->count < 16) {
    j->level[j->count] = level;
    snprintf(j->text[j->count], sizeof(j->text[0]), "%s: %s", module, message);
  }
  j->count++;
}
/* interface lifecycle shows up in the log */
static void log_test(void) {
  uint8_t key[64] = {0};
  unsigned rng = 0, i;
  host_journal j = {0};
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config cfg = {0};
  int up = -1, down = -1;
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  node = rnc_node_new(&id, 0, random_bytes, &rng);
  host = rnc_host_new(node);
  CHECK(node && host);
  rnc_log_set_handler(host_record, &j);
  rnc_log_set_level(RNC_LOG_INFO);
  cfg.kind = RNC_HOST_UDP;
  cfg.name = "Log Probe";
  cfg.address = "127.0.0.1";
  CHECK(rnc_host_add(host, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_remove(host, 1) == RNC_OK);
  for (i = 0; i < j.count && i < 16; ++i) {
    if (strstr(j.text[i], "host:") && strstr(j.text[i], "Log Probe") &&
        strstr(j.text[i], " up"))
      up = j.level[i];
    if (strstr(j.text[i], "host:") && strstr(j.text[i], "Log Probe") &&
        strstr(j.text[i], " down"))
      down = j.level[i];
  }
  CHECK(up == RNC_LOG_INFO && down == RNC_LOG_INFO);
  rnc_log_set_handler(NULL, NULL);
  rnc_log_set_level(RNC_LOG_NOTICE);
  rnc_host_free(host);
  rnc_node_free(node);
  puts("host log tests passed");
}
/* A TCP client announces a tunnel when it connects; the server's node learns it. */
static void tunnel_test(void) {
  uint8_t key_a[64] = {1}, key_b[64] = {2};
  unsigned ra = 0, rb = 0, i;
  rnc_identity ia, ib;
  rnc_node *a, *b;
  rnc_host *ah, *bh;
  rnc_host_config cfg = {0};
  rnc_host_status st;
  rnc_tunnel_info t;
  uint8_t material[96], expected[32];
  CHECK(rnc_identity_from_private(&ia, key_a) == RNC_OK);
  CHECK(rnc_identity_from_private(&ib, key_b) == RNC_OK);
  a = rnc_node_new(&ia, 1, random_bytes, &ra);
  b = rnc_node_new(&ib, 0, random_bytes, &rb);
  ah = rnc_host_new(a);
  bh = rnc_host_new(b);
  CHECK(a && b && ah && bh);
  cfg.kind = RNC_HOST_TCP_LISTEN;
  cfg.address = "127.0.0.1";
  CHECK(rnc_host_add(ah, 1, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(ah, 1, &st) == RNC_OK && st.bound_port);
  cfg.kind = RNC_HOST_TCP_CONNECT;
  cfg.port = st.bound_port;
  CHECK(rnc_host_add(bh, 2, &cfg) == RNC_OK);
  CHECK(rnc_host_get_status(bh, 2, &st) == RNC_OK);
  memcpy(material, ib.public_key, 64);
  memcpy(material + 64, st.hash, 32); /* the interface hash is its name hash */
  CHECK(rnc_hash(material, 96, expected) == RNC_OK);
  for (i = 0; i < 500 && !rnc_node_tunnel_count(a); ++i) {
    rnc_host_event e;
    CHECK(rnc_host_step(ah, 0, 1700000000, 100 + i) == RNC_OK);
    CHECK(rnc_host_step(bh, 1, 1700000000, 100 + i) == RNC_OK);
    while (rnc_host_poll(ah, &e) == RNC_OK) {
    }
    while (rnc_host_poll(bh, &e) == RNC_OK) {
    }
  }
  CHECK(rnc_node_tunnel_count(a) == 1);
  CHECK(rnc_node_tunnel_at(a, 0, &t) == RNC_OK && !memcmp(t.id, expected, 32));
  rnc_host_free(ah);
  rnc_host_free(bh);
  rnc_node_free(a);
  rnc_node_free(b);
  puts("host tunnel tests passed");
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  if (!strcmp(argv[1], "codecs"))
    codecs();
  else if (!strcmp(argv[1], "network"))
    network();
  else if (!strcmp(argv[1], "serial"))
    serial_test();
  else if (!strcmp(argv[1], "keys"))
    keys();
  else if (!strcmp(argv[1], "rnode"))
    radio_test();
  else if (!strcmp(argv[1], "rnode_detect"))
    rnode_detect_test();
  else if (!strcmp(argv[1], "rnode_stats"))
    rnode_stats_test();
  else if (!strcmp(argv[1], "rnode_signal"))
    rnode_signal_test();
  else if (!strcmp(argv[1], "rnode_tcp"))
    rnode_tcp_test();
  else if (!strcmp(argv[1], "rnode_extras"))
    radio_extras_test();
  else if (!strcmp(argv[1], "pipe"))
    pipe_test();
  else if (!strcmp(argv[1], "ax25"))
    ax25_test();
  else if (!strcmp(argv[1], "listen_limits"))
    listen_limits_test();
  else if (!strcmp(argv[1], "fast_flap"))
    fast_flap_test();
  else if (!strcmp(argv[1], "connect_late_clock"))
    connect_late_clock_test();
  else if (!strcmp(argv[1], "await_path"))
    await_path_test();
  else if (!strcmp(argv[1], "identity_files"))
    identity_files();
  else if (!strcmp(argv[1], "no_output"))
    no_output_test();
  else if (!strcmp(argv[1], "i2p_tunneled"))
    i2p_tunneled_test();
  else if (!strcmp(argv[1], "tcp_options"))
    tcp_options_test();
  else if (!strcmp(argv[1], "serial_params"))
    serial_params_test();
  else if (!strcmp(argv[1], "kiss"))
    kiss_test();
  else if (!strcmp(argv[1], "log"))
    log_test();
  else if (!strcmp(argv[1], "tunnel"))
    tunnel_test();
  else if (!strcmp(argv[1], "ingress_control"))
    ingress_control_test();
  else if (!strcmp(argv[1], "egress_control"))
    egress_control_test();
  else if (!strcmp(argv[1], "idle_connections"))
    idle_connections_test();
  else if (!strcmp(argv[1], "local_place"))
    local_place_test();
  else if (!strcmp(argv[1], "stuck_local"))
    stuck_stream_test(0);
  else if (!strcmp(argv[1], "slow_reader"))
    slow_reader_test(0);
  else if (!strcmp(argv[1], "refuse_local"))
    refuse_local_test();
  else if (!strcmp(argv[1], "slow_air"))
    slow_air_test();
  else if (!strcmp(argv[1], "slow_device"))
    slow_device_test();
  else if (!strcmp(argv[1], "slow_callsign"))
    slow_callsign_test();
  else if (!strcmp(argv[1], "slow_pace"))
    slow_pace_test();
  else if (!strcmp(argv[1], "slow_announces"))
    slow_announces_test();
  else if (!strcmp(argv[1], "slow_share"))
    slow_share_test();
  else if (!strcmp(argv[1], "slow_transfer"))
    slow_transfer_test();
  else if (!strcmp(argv[1], "slow_old"))
    slow_old_test();
  else if (!strcmp(argv[1], "slow_outgoing"))
    slow_reader_test(1);
  else if (!strcmp(argv[1], "stuck_outgoing"))
    stuck_stream_test(1);
  else if (!strcmp(argv[1], "full_tables"))
    full_tables_test();
  else if (!strcmp(argv[1], "pressure"))
    serial_pressure_test();
  else if (!strcmp(argv[1], "device"))
    device_test();
  else if (!strcmp(argv[1], "unix"))
    unix_socket();
  else if (!strcmp(argv[1], "udp"))
    udp_test();
  else if (!strcmp(argv[1], "policy"))
    policy_test();
  else
    CHECK(0);
  return 0;
}

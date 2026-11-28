/* The host's RNode over Bluetooth LE, against a stand-in for BlueZ on a private D-Bus bus: a bonded device that offers
 * the Nordic UART service with a simulated RNode behind it, and an unbonded one that must not be used.
 *
 *   test_ble CASE
 */
#include <reticulum_c/rnc_host.h>
#include <dbus/dbus.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x)                                                                                                    \
  do {                                                                                                              \
    if (!(x)) {                                                                                                     \
      fprintf(stderr, "%s:%d %s errno=%d\n", __FILE__, __LINE__, #x, errno);                                        \
      cleanup();                                                                                                    \
      exit(1);                                                                                                      \
    }                                                                                                               \
  } while (0)

#define MTU 23 /* the smallest a link can have: 20 bytes a write */
#define BONDED "/org/bluez/hci0/dev_CF_8B_98_DC_23_B8"
#define UNBONDED "/org/bluez/hci0/dev_11_22_33_44_55_66"
#define NUS "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_RX "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_TX "6e400003-b5a3-f393-e0a9-e50e24dcca9e"

static pid_t bus_pid, bluez_pid;
static void cleanup(void) {
  if (bluez_pid > 0)
    kill(bluez_pid, SIGKILL);
  if (bus_pid > 0)
    kill(bus_pid, SIGKILL);
  bluez_pid = bus_pid = 0;
}

static uint64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* ---- the stand-in -------------------------------------------------------- */

static int log_fd = -1; /* what happened, a line each, for the test */
static void note(const char *what, const char *detail) {
  char line[200];
  const int n = snprintf(line, sizeof(line), "%s %s\n", what, detail ? detail : "");
  if (n > 0 && write(log_fd, line, (size_t)n) < 0)
    _exit(3);
}

typedef struct radio {
  int from_host, to_host; /* our ends of the two sockets, -1 while not acquired */
  rnc_host_framer framer;
  size_t largest_write;
  unsigned long drop_after_ms;
  uint64_t on_since;
  int announced;
  uint8_t announce[RNC_MAX_MTU];
  size_t announce_size;
} radio;

static void radio_say(radio *r, uint8_t command, const uint8_t *data, size_t size) {
  uint8_t frame[RNC_HOST_FRAME_MAX];
  size_t n = 0, at;
  if (r->to_host < 0 || rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, data, size, frame, sizeof(frame), &n) != RNC_OK)
    return;
  for (at = 0; at < n; at += MTU - 3) /* a notification each */
    if (send(r->to_host, frame + at, n - at < MTU - 3 ? n - at : MTU - 3, MSG_NOSIGNAL) < 0)
      return;
}

static void radio_read(radio *r) {
  uint8_t in[600], data[RNC_MAX_FRAME], command;
  size_t size;
  const ssize_t got = recv(r->from_host, in, sizeof(in), 0);
  ssize_t i;
  if (got <= 0) {
    close(r->from_host);
    r->from_host = -1;
    note("released", NULL);
    return;
  }
  if ((size_t)got > r->largest_write) {
    char text[32];
    r->largest_write = (size_t)got;
    snprintf(text, sizeof(text), "%zd", got);
    note("write", text);
  }
  for (i = 0; i < got; ++i) {
    if (rnc_host_frame_feed(&r->framer, RNC_HOST_KISS_FRAMING, in[i], &command, data, sizeof(data), &size) != RNC_OK)
      continue;
    if (command == 0x08) {
      const uint8_t yes = 0x46;
      radio_say(r, 0x08, &yes, 1);
    } else if (command == 0x50) {
      const uint8_t version[2] = {1, 74};
      radio_say(r, 0x50, version, 2);
    } else if (command == 0x48 || command == 0x49) {
      const uint8_t kind = command == 0x48 ? 0x80 : 0x81;
      radio_say(r, command, &kind, 1);
    } else if (command >= 1 && command <= 6) {
      radio_say(r, command, data, size);
      if (command == 6)
        r->on_since = now_ms();
    } else if (command == 0) {
      char text[32];
      snprintf(text, sizeof(text), "%zu", size);
      note("data", text);
    }
  }
}

static void dict_open(DBusMessageIter *array, DBusMessageIter *entry, const char **key, int type) {
  dbus_message_iter_open_container(array, DBUS_TYPE_DICT_ENTRY, NULL, entry);
  dbus_message_iter_append_basic(entry, type, key);
}
static void property(DBusMessageIter *array, const char *name, int type, const void *value) {
  DBusMessageIter entry, variant;
  const char signature[2] = {(char)type, 0};
  dict_open(array, &entry, &name, DBUS_TYPE_STRING);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, signature, &variant);
  dbus_message_iter_append_basic(&variant, type, value);
  dbus_message_iter_close_container(&entry, &variant);
  dbus_message_iter_close_container(array, &entry);
}
static void uuid_list(DBusMessageIter *array, const char *uuid) {
  DBusMessageIter entry, variant, list;
  const char *name = "UUIDs";
  dict_open(array, &entry, &name, DBUS_TYPE_STRING);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &variant);
  dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "s", &list);
  dbus_message_iter_append_basic(&list, DBUS_TYPE_STRING, &uuid);
  dbus_message_iter_close_container(&variant, &list);
  dbus_message_iter_close_container(&entry, &variant);
  dbus_message_iter_close_container(array, &entry);
}
/* one object with one interface; `fill` adds the properties */
static void object(DBusMessageIter *objects, const char *path, const char *interface, DBusMessageIter *o,
                   DBusMessageIter *interfaces, DBusMessageIter *i, DBusMessageIter *properties) {
  dbus_message_iter_open_container(objects, DBUS_TYPE_DICT_ENTRY, NULL, o);
  dbus_message_iter_append_basic(o, DBUS_TYPE_OBJECT_PATH, &path);
  dbus_message_iter_open_container(o, DBUS_TYPE_ARRAY, "{sa{sv}}", interfaces);
  dbus_message_iter_open_container(interfaces, DBUS_TYPE_DICT_ENTRY, NULL, i);
  dbus_message_iter_append_basic(i, DBUS_TYPE_STRING, &interface);
  dbus_message_iter_open_container(i, DBUS_TYPE_ARRAY, "{sv}", properties);
}
static void object_end(DBusMessageIter *objects, DBusMessageIter *o, DBusMessageIter *interfaces, DBusMessageIter *i,
                       DBusMessageIter *properties) {
  dbus_message_iter_close_container(i, properties);
  dbus_message_iter_close_container(interfaces, i);
  dbus_message_iter_close_container(o, interfaces);
  dbus_message_iter_close_container(objects, o);
}
static void device(DBusMessageIter *objects, const char *path, const char *address, const char *name, dbus_bool_t paired) {
  DBusMessageIter o, ifs, i, p;
  object(objects, path, "org.bluez.Device1", &o, &ifs, &i, &p);
  property(&p, "Address", DBUS_TYPE_STRING, &address);
  property(&p, "Name", DBUS_TYPE_STRING, &name);
  property(&p, "Paired", DBUS_TYPE_BOOLEAN, &paired);
  uuid_list(&p, NUS);
  object_end(objects, &o, &ifs, &i, &p);
}
static void characteristic(DBusMessageIter *objects, const char *path, const char *uuid) {
  DBusMessageIter o, ifs, i, p;
  object(objects, path, "org.bluez.GattCharacteristic1", &o, &ifs, &i, &p);
  property(&p, "UUID", DBUS_TYPE_STRING, &uuid);
  object_end(objects, &o, &ifs, &i, &p);
}

static DBusMessage *managed(DBusMessage *call) {
  DBusMessage *reply = dbus_message_new_method_return(call);
  DBusMessageIter top, objects;
  dbus_message_iter_init_append(reply, &top);
  dbus_message_iter_open_container(&top, DBUS_TYPE_ARRAY, "{oa{sa{sv}}}", &objects);
  /* the unbonded one comes first, and is also called "RNode ..." */
  device(&objects, UNBONDED, "11:22:33:44:55:66", "RNode 0000", 0);
  device(&objects, BONDED, "CF:8B:98:DC:23:B8", "RNode 23B8", 1);
  characteristic(&objects, BONDED "/service000a/char000b", NUS_RX);
  characteristic(&objects, BONDED "/service000a/char000d", NUS_TX);
  dbus_message_iter_close_container(&top, &objects);
  return reply;
}

static DBusMessage *acquired(DBusMessage *call, int *ours) {
  DBusMessage *reply = dbus_message_new_method_return(call);
  int pair[2];
  dbus_uint16_t mtu = MTU;
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair))
    _exit(3);
  *ours = pair[0];
  dbus_message_append_args(reply, DBUS_TYPE_UNIX_FD, &pair[1], DBUS_TYPE_UINT16, &mtu, DBUS_TYPE_INVALID);
  close(pair[1]);
  return reply;
}

static void bluez_run(const char *address, radio *r, int ready) {
  DBusError error;
  DBusConnection *bus;
  int connected = 0;
  dbus_error_init(&error);
  bus = dbus_connection_open_private(address, &error);
  if (!bus || !dbus_bus_register(bus, &error) ||
      dbus_bus_request_name(bus, "org.bluez", 0, &error) != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER)
    _exit(3);
  if (write(ready, "R", 1) != 1)
    _exit(3);
  while (dbus_connection_read_write(bus, 10)) {
    DBusMessage *m;
    while ((m = dbus_connection_pop_message(bus)) != NULL) {
      DBusMessage *reply = NULL;
      const char *path = dbus_message_get_path(m);
      if (dbus_message_is_method_call(m, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects"))
        reply = managed(m);
      else if (dbus_message_is_method_call(m, "org.bluez.Device1", "Connect")) {
        note("connect", path);
        connected = 1;
        reply = dbus_message_new_method_return(m);
      } else if (dbus_message_is_method_call(m, "org.bluez.Device1", "Disconnect")) {
        note("disconnect", path);
        connected = 0;
        reply = dbus_message_new_method_return(m);
      } else if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get")) {
        DBusMessageIter top, variant;
        dbus_bool_t resolved = (dbus_bool_t)connected;
        reply = dbus_message_new_method_return(m);
        dbus_message_iter_init_append(reply, &top);
        dbus_message_iter_open_container(&top, DBUS_TYPE_VARIANT, "b", &variant);
        dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &resolved);
        dbus_message_iter_close_container(&top, &variant);
      } else if (dbus_message_is_method_call(m, "org.bluez.GattCharacteristic1", "AcquireWrite"))
        reply = acquired(m, &r->from_host);
      else if (dbus_message_is_method_call(m, "org.bluez.GattCharacteristic1", "AcquireNotify"))
        reply = acquired(m, &r->to_host);
      else if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_METHOD_CALL)
        reply = dbus_message_new_error(m, "org.bluez.Error.Failed", "not in the stand-in");
      if (reply) {
        dbus_connection_send(bus, reply, NULL);
        dbus_message_unref(reply);
      }
      dbus_message_unref(m);
    }
    dbus_connection_flush(bus);
    if (r->from_host >= 0) {
      struct pollfd p = {r->from_host, POLLIN, 0};
      while (poll(&p, 1, 0) > 0 && r->from_host >= 0)
        radio_read(r);
    }
    if (r->on_since && r->announce_size && !r->announced && now_ms() > r->on_since + 200u) {
      radio_say(r, 0, r->announce, r->announce_size);
      r->announced = 1;
    }
    if (r->drop_after_ms && r->on_since && now_ms() > r->on_since + r->drop_after_ms) {
      /* the link is lost: the sockets close, as BlueZ closes them */
      close(r->from_host);
      close(r->to_host);
      r->from_host = r->to_host = -1;
      r->on_since = 0;
      r->announced = 0;
      r->drop_after_ms = 0;
      connected = 0;
      note("lost", NULL);
    }
  }
  _exit(0);
}

/* ---- the test side ------------------------------------------------------- */

static int log_read = -1;
static char heard[16384];
static size_t heard_size;
static const char *logged(void) {
  ssize_t n;
  while (heard_size + 1 < sizeof(heard) && (n = read(log_read, heard + heard_size, sizeof(heard) - 1 - heard_size)) > 0)
    heard_size += (size_t)n;
  heard[heard_size] = 0;
  return heard;
}
static unsigned count_of(const char *text, const char *what) {
  unsigned n = 0;
  while ((text = strstr(text, what)) != NULL) {
    ++n;
    ++text;
  }
  return n;
}

static void start_bus(void) {
  int out[2];
  static char address[256];
  size_t used = 0;
  CHECK(!pipe(out));
  bus_pid = fork();
  CHECK(bus_pid >= 0);
  if (!bus_pid) {
    char fd[40];
    const int quiet_fd = open("/dev/null", O_WRONLY);
    close(out[0]);
    snprintf(fd, sizeof(fd), "--print-address=%d", out[1]);
    if (quiet_fd >= 0) { /* a daemon left behind must not hold the test runner's pipes */
      (void)dup2(quiet_fd, STDOUT_FILENO);
      (void)dup2(quiet_fd, STDERR_FILENO);
    }
    execlp("dbus-daemon", "dbus-daemon", "--session", "--nofork", fd, (char *)NULL);
    _exit(127);
  }
  close(out[1]);
  while (used + 1 < sizeof(address) && read(out[0], address + used, 1) == 1 && address[used] != '\n')
    ++used;
  address[used] = 0;
  close(out[0]);
  CHECK(used > 0);
  /* the host looks for BlueZ on the system bus */
  CHECK(!setenv("DBUS_SYSTEM_BUS_ADDRESS", address, 1));
}
static void start_bluez(radio *r) {
  int ready[2], lines[2];
  char c;
  CHECK(!pipe(ready) && !pipe(lines));
  bluez_pid = fork();
  CHECK(bluez_pid >= 0);
  if (!bluez_pid) {
    close(ready[0]);
    close(lines[0]);
    log_fd = lines[1];
    bluez_run(getenv("DBUS_SYSTEM_BUS_ADDRESS"), r, ready[1]);
  }
  close(ready[1]);
  close(lines[1]);
  CHECK(read(ready[0], &c, 1) == 1);
  close(ready[0]);
  log_read = lines[0];
  CHECK(!fcntl(log_read, F_SETFL, O_NONBLOCK));
}

static rnc_result random_bytes(void *v, uint8_t *out, size_t n) {
  unsigned *s = v;
  size_t i;
  for (i = 0; i < n; ++i)
    out[i] = (uint8_t)(*s)++;
  return RNC_OK;
}

typedef struct rig {
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  unsigned rng;
} rig;
static void rig_start(rig *g, const char *port) {
  uint8_t key[64] = {0};
  rnc_host_config c = {0};
  CHECK(rnc_identity_from_private(&g->id, key) == RNC_OK);
  g->node = rnc_node_new(&g->id, 0, random_bytes, &g->rng);
  g->host = g->node ? rnc_host_new(g->node) : NULL;
  CHECK(g->host);
  c.kind = RNC_HOST_RNODE;
  c.name = "Ble";
  c.address = port;
  c.frequency = 915000000;
  c.bandwidth = 125000;
  c.tx_power = 2;
  c.spreading_factor = 8;
  c.coding_rate = 5;
  CHECK(rnc_host_add(g->host, 1, &c) == RNC_OK);
}
static rnc_host_status status_of(rig *g) {
  rnc_host_status s;
  memset(&s, 0, sizeof(s));
  CHECK(rnc_host_get_status(g->host, 1, &s) == RNC_OK);
  return s;
}
/* real time: the Bluetooth work happens on a thread and on the bus */
static void run_for(rig *g, unsigned ms) {
  const uint64_t end = now_ms() + ms;
  while (now_ms() < end) {
    rnc_host_event event;
    CHECK(rnc_host_step(g->host, 5, 1700000000, now_ms()) == RNC_OK);
    while (rnc_host_poll(g->host, &event) == RNC_OK) {
    }
  }
}
static void run_until_ready(rig *g, unsigned ms) {
  const uint64_t end = now_ms() + ms;
  while (now_ms() < end && !status_of(g).radio_ready)
    run_for(g, 20);
  CHECK(status_of(g).radio_ready);
}
static void rig_stop(rig *g) {
  rnc_host_free(g->host);
  rnc_node_free(g->node);
}

static void make_radio(radio *r) {
  uint8_t key[64] = {0};
  unsigned seed = 5;
  rnc_identity other;
  rnc_packet announce;
  memset(r, 0, sizeof(*r));
  r->from_host = r->to_host = -1;
  key[0] = 9;
  CHECK(rnc_identity_from_private(&other, key) == RNC_OK);
  CHECK(rnc_announce_create(&other, "ble.test", NULL, 0, 1700000000, random_bytes, &seed, &announce) == RNC_OK);
  CHECK(rnc_packet_encode(&announce, r->announce, sizeof(r->announce), &r->announce_size) == RNC_OK);
}

/* The paired RNode is found and set up; packets pass both ways in pieces the link can carry. */
static void link_up(const char *port) {
  radio r;
  rig g;
  rnc_packet plain = {0};
  const char *text, *write_at;
  size_t largest = 0;
  make_radio(&r);
  start_bluez(&r);
  rig_start(&g, port);
  run_until_ready(&g, 5000);
  run_for(&g, 700);
  CHECK(status_of(&g).rx_announces == 1); /* an announce split over many notifications */
  plain.flags = 8;
  plain.data_size = 100;
  CHECK(rnc_node_send(g.node, &plain, 1700000000, now_ms()) == RNC_OK);
  run_for(&g, 500);
  text = logged();
  CHECK(strstr(text, "connect " BONDED) && !strstr(text, "connect " UNBONDED));
  CHECK(strstr(text, "data 119"));
  for (write_at = strstr(text, "write "); write_at; write_at = strstr(write_at + 1, "write ")) {
    const size_t n = (size_t)atoi(write_at + 6);
    if (n > largest)
      largest = n;
  }
  CHECK(largest == MTU - 3);
  rig_stop(&g);
  /* the link is given up with the interface */
  {
    const uint64_t end = now_ms() + 3000;
    while (now_ms() < end && !strstr(logged(), "disconnect " BONDED))
      usleep(20000);
  }
  CHECK(strstr(logged(), "disconnect " BONDED));
  puts("ble link test passed");
}

/* A lost link is made again, as after a dropped serial line. */
static void reconnect(void) {
  radio r;
  rig g;
  uint64_t end;
  make_radio(&r);
  r.drop_after_ms = 500;
  start_bluez(&r);
  rig_start(&g, "ble://");
  run_until_ready(&g, 5000);
  end = now_ms() + 3000;
  while (now_ms() < end && status_of(&g).online)
    run_for(&g, 20);
  CHECK(!status_of(&g).online);
  run_until_ready(&g, 12000);
  /* "disconnect X" holds "connect X" too */
  CHECK(count_of(logged(), "connect " BONDED) - count_of(logged(), "disconnect " BONDED) == 2 &&
        status_of(&g).reconnects >= 1);
  rig_stop(&g);
  puts("ble reconnect test passed");
}

/* An unpaired device is not used, and BlueZ not running is only a reason to try again. */
static void refused(void) {
  radio r;
  rig g;
  make_radio(&r);
  start_bluez(&r);
  rig_start(&g, "ble://11:22:33:44:55:66");
  run_for(&g, 1500);
  CHECK(!status_of(&g).online && !status_of(&g).radio_ready && !strstr(logged(), "connect "));
  rig_stop(&g);
  rig_start(&g, "ble://RNode FFFF");
  run_for(&g, 1000);
  CHECK(!status_of(&g).online && !strstr(logged(), "connect "));
  rig_stop(&g);
  kill(bluez_pid, SIGKILL);
  waitpid(bluez_pid, NULL, 0);
  bluez_pid = 0;
  rig_start(&g, "ble://");
  run_for(&g, 1000);
  CHECK(!status_of(&g).online);
  rig_stop(&g);
  puts("ble refusal tests passed");
}

static void stuck(int sig) {
  static const char text[] = "test_ble: timed out\n";
  (void)sig;
  if (write(STDERR_FILENO, text, sizeof(text) - 1) < 0)
    _exit(2);
  cleanup();
  _exit(2);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGALRM, stuck);
  alarm(60);
  start_bus();
  if (!strcmp(argv[1], "any"))
    link_up("ble://");
  else if (!strcmp(argv[1], "address"))
    link_up("ble://cf:8b:98:dc:23:b8");
  else if (!strcmp(argv[1], "name"))
    link_up("ble://RNode 23B8");
  else if (!strcmp(argv[1], "reconnect"))
    reconnect();
  else if (!strcmp(argv[1], "refused"))
    refused();
  else
    CHECK(0);
  cleanup();
  return 0;
}

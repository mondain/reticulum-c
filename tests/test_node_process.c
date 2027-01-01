#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE 1 /* wait4, to read a child's peak memory */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#endif
#include "i2p_vectors.h"
#include <arpa/inet.h>
#include <openssl/sha.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <reticulum_c/rnc_host.h>
#include <reticulum_c/rnc_discovery.h>
#include <reticulum_c/rnc_ipc.h>
#include <reticulum_c/rnc_link.h>
#include <reticulum_c/rnc_netstamp.h>
#include <reticulum_c/rnc_service.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d %s errno=%d\n", __FILE__, __LINE__, #x, errno);   \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static void plain_config_file(const char *path, const char *text) {
  FILE *f = fopen(path, "w");
  CHECK(f);
  CHECK(fputs(text, f) >= 0 && !fclose(f));
}
/* Most tests play peers that do not stamp, which the daemon refuses by default: a text that does not say whether to
 * enforce stamps gets a No. For the default itself there is plain_config_file. */
static void config_file(const char *path, const char *text) {
  char full[8192];
  const char *stamps = strstr(text, "[stamps]\n");
  const int at = stamps ? (int)(stamps - text) + 9 : (int)strlen(text);
  if (strstr(text, "enforce_stamps")) {
    plain_config_file(path, text);
    return;
  }
  CHECK(snprintf(full, sizeof(full), "%.*s%senforce_stamps = No\n%s", at, text, stamps ? "" : "\n[stamps]\n",
                 text + at) < (int)sizeof(full));
  plain_config_file(path, full);
}
/* Waits for a child that is expected to end. One that has not ended after 60 s is named, with what it was doing,
 * and killed, so a hang says which process hung instead of only running into the test's timeout. A reference
 * program is then let go; one of ours not stopping is a failure. */
static pid_t reap(pid_t pid, int *status) {
  unsigned waited;
  char path[64], cmd[600] = "", wchan[64] = "", state[600] = "";
  FILE *f;
  size_t n, i;
  for (waited = 0; waited < 6000; ++waited) {
    pid_t r = waitpid(pid, status, WNOHANG);
    struct timespec nap = {0, 10000000};
    if (r != 0)
      return r;
    nanosleep(&nap, NULL);
  }
  (void)snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid);
  if ((f = fopen(path, "r"))) {
    n = fread(cmd, 1, sizeof(cmd) - 1, f);
    for (i = 0; i + 1 < n; ++i)
      if (!cmd[i])
        cmd[i] = ' ';
    fclose(f);
  }
  (void)snprintf(path, sizeof(path), "/proc/%ld/wchan", (long)pid);
  if ((f = fopen(path, "r"))) {
    n = fread(wchan, 1, sizeof(wchan) - 1, f);
    wchan[n] = 0;
    fclose(f);
  }
  (void)snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
  if ((f = fopen(path, "r"))) {
    n = fread(state, 1, sizeof(state) - 1, f);
    state[n] = 0;
    fclose(f);
  }
  fprintf(stderr, "child %ld did not end in 60 s\n  command: %s\n  waiting in: %s\n  stat: %s\n", (long)pid, cmd, wchan, state);
  (void)kill(pid, SIGKILL);
  pid = waitpid(pid, status, 0);
  if (!strstr(cmd, "python")) {
    fprintf(stderr, "one of this project's programs did not stop\n");
    exit(1);
  }
  return pid;
}
static int run_check(const char *exe, const char *config) {
  pid_t p = fork();
  int status;
  CHECK(p >= 0);
  if (!p) {
    execl(exe, exe, "--config", config, "--check", (char *)NULL);
    _exit(127);
  }
  CHECK(reap(p, &status) == p && WIFEXITED(status));
  return WEXITSTATUS(status);
}
static const char *valid =
    "[reticulum]\nenable_transport = Yes\nshare_instance = "
    "No\n[interfaces]\n[[Local TCP]]\ntype = TCPServerInterface\nenabled = "
    "Yes\nlisten_ip = 127.0.0.1\nlisten_port = 0\n";
/* run exe with arguments, capturing standard output; returns the exit status */
static int run_args(const char *exe, char *const args[], char *out, size_t size) {
  int fds[2], status;
  pid_t p;
  size_t used = 0;
  ssize_t n;
  CHECK(!pipe(fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    int null = open("/dev/null", O_WRONLY);
    close(fds[0]);
    CHECK(null >= 0 && dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(null, STDERR_FILENO) >= 0);
    close(fds[1]);
    execv(exe, args);
    _exit(127);
  }
  close(fds[1]);
  while ((n = read(fds[0], out + used, size - 1 - used)) > 0)
    used += (size_t)n;
  out[used] = 0;
  close(fds[0]);
  CHECK(reap(p, &status) == p && WIFEXITED(status));
  return WEXITSTATUS(status);
}
static void cli(const char *exe) {
  char dir[] = "/tmp/rnc-node-cli-XXXXXX", path[256];
  CHECK(mkdtemp(dir));
  {
    /* rnsd's --version, --exampleconfig (a file this daemon accepts) and -i (there is no shell) */
    char out[8192], example[300];
    char *version[] = {(char *)exe, "--version", NULL}, *sample[] = {(char *)exe, "--exampleconfig", NULL},
         *interactive[] = {(char *)exe, "-i", NULL}, *unknown[] = {(char *)exe, "--no-such-option", NULL};
    CHECK(run_args(exe, version, out, sizeof(out)) == 0 && !strncmp(out, "reticulum-c-node ", 17) && strchr(out, '.'));
    CHECK(run_args(exe, sample, out, sizeof(out)) == 0 && strstr(out, "[reticulum]") && strstr(out, "[interfaces]"));
    CHECK(snprintf(example, sizeof(example), "%s/example", dir) > 0);
    config_file(example, out);
    CHECK(run_check(exe, example) == 0);
    CHECK(!unlink(example));
    /* RNS 1.6 stamping: the sample documents the section, and every option the reference reads is accepted */
    CHECK(run_args(exe, sample, out, sizeof(out)) == 0 && strstr(out, "[stamps]") && strstr(out, "destination_cost"));
    CHECK(snprintf(example, sizeof(example), "%s/stamps", dir) > 0);
    config_file(example, "[stamps]\nenforce_stamps = Yes\nstamp_destinations = Yes\nstamp_prs = Yes\n"
                         "always_stamp_lrs = No\ndestination_cost = 23.5\ndestination_value = 25.0\n"
                         "pr_cost = 15.8\npr_value = 15.8\nlr_cost = 12.5\nlr_stamp_timeout = 15\n"
                         "pr_stamp_timeout = 15\nmax_workers = 4\nworker_niceness = 10\n"
                         "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n"
                         "destination_cost = 8.5\npr_cost = 9\n");
    CHECK(run_check(exe, example) == 0);
    config_file(example, "[stamps]\ndestination_cost = 500\nlr_cost = 99\nmax_workers = 0\nworker_niceness = 99\n"
                         "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n");
    CHECK(run_check(exe, example) == 0); /* out of range values are clamped, as the reference does */
    config_file(example, "[stamps]\ndestination_cost = abc\n" "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n");
    CHECK(run_check(exe, example) != 0);
    config_file(example, "[stamps]\nenforce_stamps = maybe\n" "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n");
    CHECK(run_check(exe, example) != 0);
    config_file(example, "[stamps]\nno_such_option = 1\n" "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n");
    CHECK(run_check(exe, example) != 0);
    config_file(example, "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\npr_cost = x\n");
    CHECK(run_check(exe, example) != 0);
    /* the reference's static_transport_identity is accepted: this daemon's transport identity is always kept */
    config_file(example, "[reticulum]\nstatic_transport_identity = Yes\n" "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n");
    CHECK(run_check(exe, example) == 0);
    config_file(example, "[reticulum]\nstatic_transport_identity = maybe\n" "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 4242\n");
    CHECK(run_check(exe, example) != 0);
    CHECK(!unlink(example));
    CHECK(run_args(exe, interactive, out, sizeof(out)) == 2);
    CHECK(run_args(exe, unknown, out, sizeof(out)) == 2);
  }
  CHECK(snprintf(path, sizeof(path), "%s/config", dir) > 0);
  config_file(path, valid);
  CHECK(run_check(exe, path) == 0);
  config_file(
      path,
      "[interfaces]\n[[Broken]]\ntype=TCPServerInterface\nlisten_port=70000\n");
  CHECK(run_check(exe, path) != 0);
  config_file(path, "[reticulum]\nshare_instance=Yes\nshared_instance_type=bogus\n");
  CHECK(run_check(exe, path) != 0);
  config_file(path, "[reticulum]\nshare_instance=Yes\nshared_instance_type=tcp\nshared_instance_port=4242\n"
                    "instance_control_port=4242\n"); /* the two ports must differ */
  CHECK(run_check(exe, path) != 0);
  config_file(path, "[interfaces]\n[[Bad]]\ntype=UnknownInterface\n");
  CHECK(run_check(exe, path) != 0);
  config_file(path,
              "[reticulum]\nuse_implicit_proof = No\npanic_on_interface_error = "
              "No\n[interfaces]\n[[T]]\ntype = TCPServerInterface\n"
              "listen_port = 0\noutgoing = No\n");
  CHECK(run_check(exe, path) == 0);
  config_file(path,
              "[reticulum]\nshare_instance = No\nlink_mtu_discovery = No\n"
              "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_port = 0\n");
  CHECK(run_check(exe, path) == 0);
  config_file(path,
              "[reticulum]\nshare_instance = No\n[interfaces]\n[[WiFi RNode]]\n"
              "type = RNodeInterface\nport = tcp://rnode.local\nfrequency = 868000000\n"
              "bandwidth = 125000\ntxpower = 7\nspreadingfactor = 8\ncodingrate = 5\n");
  CHECK(run_check(exe, path) == 0);
  config_file(path, "[reticulum]\nlink_mtu_discovery = maybe\n");
  CHECK(run_check(exe, path) != 0);
  config_file(path, "[reticulum]\nuse_implicit_proof = maybe\n");
  CHECK(run_check(exe, path) != 0);
  config_file(path, "[reticulum]\npanic_on_interface_error = maybe\n");
  CHECK(run_check(exe, path) != 0);
  config_file(path,
              "[interfaces]\n[[T]]\ntype = TCPServerInterface\n"
              "listen_port = 0\noutgoing = maybe\n");
  CHECK(run_check(exe, path) != 0);
  /* the reference accepts interface_enabled as well as enabled on any interface */
  config_file(path,
              "[reticulum]\nshare_instance = No\n[interfaces]\n[[T]]\ntype = TCPServerInterface\n"
              "interface_enabled = yes\nlisten_port = 0\n");
  CHECK(run_check(exe, path) == 0);
  config_file(path,
              "[reticulum]\nshare_instance = No\n[interfaces]\n[[Off]]\ntype = TCPServerInterface\n"
              "interface_enabled = no\nlisten_port = 0\n[[On]]\ntype = TCPServerInterface\n"
              "enabled = yes\nlisten_port = 0\n");
  CHECK(run_check(exe, path) == 0);
  config_file(path,
              "[reticulum]\nshare_instance = No\n[interfaces]\n[[T]]\ntype = TCPServerInterface\n"
              "interface_enabled = maybe\nlisten_port = 0\n");
  CHECK(run_check(exe, path) != 0);
  CHECK(!unlink(path) && !rmdir(dir));
  puts("node CLI tests passed");
}
static pid_t start(const char *exe, const char *cfg, const char *key,
                   const char *admin, int *out) {
  int fds[2];
  pid_t p;
  CHECK(!pipe(fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0);
    close(fds[1]);
    execl(exe, exe, "--config", cfg, "--identity", key, "--admin", admin,
          (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  *out = fds[0];
  return p;
}
static void ready_line(int fd, char identity[33]) {
  char buf[4096];
  size_t n = 0;
  unsigned tries;
  for (tries = 0; tries < 100; ++tries) {
    struct pollfd p = {fd, POLLIN, 0};
    int r = poll(&p, 1, 100);
    CHECK(r >= 0);
    if (r > 0) {
      ssize_t got = read(fd, buf + n, sizeof(buf) - 1 - n);
      CHECK(got > 0);
      n += (size_t)got;
      buf[n] = 0;
      {
        char *id = strstr(buf, "Ready identity=");
        if (id) {
          CHECK(strlen(id + 15) >= 32);
          memcpy(identity, id + 15, 32);
          identity[32] = 0;
          return;
        }
      }
      CHECK(n < sizeof(buf) - 1);
    }
  }
  CHECK(0);
}
static unsigned admin_status(const char *path) {
  struct sockaddr_un addr;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  char buf[4096];
  ssize_t n;
  CHECK(fd >= 0);
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  CHECK(strlen(path) < sizeof(addr.sun_path));
  strcpy(addr.sun_path, path);
  CHECK(!connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
  CHECK(write(fd, "STATUS\n", 7) == 7);
  n = read(fd, buf, sizeof(buf) - 1);
  CHECK(n > 0);
  buf[n] = 0;
  CHECK(strstr(buf, "interface id=") && strstr(buf, "port="));
  close(fd);
  return (unsigned)strtoul(strstr(buf, "port=") + 5, NULL, 10);
}
static void stop(pid_t pid, int fd) {
  int status;
  CHECK(!kill(pid, SIGTERM));
  CHECK(reap(pid, &status) == pid && WIFEXITED(status) &&
        !WEXITSTATUS(status));
  close(fd);
}
static void network(const char *exe) {
  char dir[] = "/tmp/rnc-node-proc-XXXXXX", cfg[256], key[256], admin[256],
       first[33], second[33];
  int fd;
  pid_t p;
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  config_file(cfg, valid);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, first);
  CHECK(!stat(key, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0600);
  CHECK(!stat(admin, &st) && (st.st_mode & 0777) == 0600);
  admin_status(admin);
  CHECK(!kill(p, SIGHUP));
  {
    struct timespec t = {0, 100000000};
    nanosleep(&t, NULL);
  }
  admin_status(admin);
  stop(p, fd);
  CHECK(lstat(admin, &st) < 0 && errno == ENOENT);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, second);
  CHECK(!strcmp(first, second));
  admin_status(admin);
  stop(p, fd);
  CHECK(!unlink(cfg) && !unlink(key) && !rmdir(dir));
  puts("node process tests passed");
}

/* A port nothing is listening on, and none this process has handed out before: the sockets here are closed at once, so
 * the system may offer the same port again, and a test that asks for several would then give two listeners one port. */
static unsigned unused_port(void) {
  static uint8_t given[65536];
  unsigned port, tries;
  for (tries = 0; tries < 1000; ++tries) {
    struct sockaddr_in addr;
    socklen_t size = sizeof(addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(fd, (struct sockaddr *)&addr, sizeof(addr)) && !getsockname(fd, (struct sockaddr *)&addr, &size));
    port = ntohs(addr.sin_port);
    close(fd);
    if (!given[port]) {
      given[port] = 1;
      return port;
    }
  }
  CHECK(!"no unused port");
  return 0;
}
/* The environment of an oracle process: the reference checkout first, then what the test environment already carries,
 * which is where tests/oracle_env comes from, and how that is to treat stamps (RNC_ORACLE_STAMPS, see its
 * sitecustomize.py): "cheap" for one that announces and must not search for long, "full" for one whose stamps the
 * daemon validates against its required cost, "default" for the reference exactly as it is. */
static int set_oracle_path(const char *reference, const char *stamps) {
  const char *old = getenv("PYTHONPATH");
  char path[4096];
  if (snprintf(path, sizeof(path), "%s%s%s", reference, old && *old ? ":" : "", old ? old : "") >= (int)sizeof(path))
    return -1;
  return setenv("RNC_ORACLE_STAMPS", stamps, 1) || setenv("PYTHONPATH", path, 1);
}
static int set_announcer_path(const char *reference) { return set_oracle_path(reference, "cheap"); }
/* For the callers that pass a path on: more than the checkout alone means set_announcer_path's. A test that wants the
 * reference as it is sets given_stamps to "default". */
static const char *given_stamps;
static int set_given_path(const char *pythonpath) {
  return set_oracle_path(pythonpath, given_stamps ? given_stamps : strchr(pythonpath, ':') ? "cheap" : "full");
}
static int tcp_connect(unsigned port) {
  struct sockaddr_in addr;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((uint16_t)port);
  CHECK(!connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
  return fd;
}
/* a client of the reference's shared instance: the abstract Unix socket "\0rns/<name>" */
static int unix_connect(const char *name) {
  struct sockaddr_storage addr;
  size_t len = rnc_host_abstract_address(name, "", &addr, sizeof(addr));
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(fd >= 0 && len);
  CHECK(!connect(fd, (struct sockaddr *)&addr, (socklen_t)len));
  return fd;
}
static uint64_t now_ms(void) {
  struct timespec t;
  CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static rnc_result rng(void *context, uint8_t *out, size_t size) {
  unsigned *s = context;
  size_t i;
  for (i = 0; i < size; ++i)
    out[i] = (uint8_t)(*s)++;
  return RNC_OK;
}
static int contains(const uint8_t *data, size_t size, const char *needle) {
  size_t n = strlen(needle), i;
  if (n > size)
    return 0;
  for (i = 0; i <= size - n; ++i)
    if (!memcmp(data + i, needle, n))
      return 1;
  return 0;
}
static void rpc_client_test(unsigned port, const uint8_t key[32],
                            int valid_key) {
  int fd = tcp_connect(port), authenticated = 0, message = 0, closed = 0;
  unsigned random = 19, tries;
  rnc_rpc *rpc = rnc_rpc_new(key, 32, 0, rng, &random, RNC_RPC_MESSAGE_MAX);
  rnc_rpc_event event;
  CHECK(rpc && rnc_rpc_start(rpc, now_ms()) == RNC_OK);
  for (tries = 0; tries < 200 && !message && !closed; ++tries) {
    struct pollfd p = {fd, POLLIN, 0};
    uint8_t data[4096];
    ssize_t size;
    size_t offset = 0, consumed;
    while (rnc_rpc_poll(rpc, &event) == RNC_OK) {
      if (event.type == RNC_RPC_SEND) {
        size_t sent = 0;
        while (sent < event.size) {
          ssize_t n = write(fd, event.data + sent, event.size - sent);
          CHECK(n > 0);
          sent += (size_t)n;
        }
      } else if (event.type == RNC_RPC_AUTHENTICATED) {
        rnc_rpc_writer w;
        size_t n;
        authenticated = 1;
        rnc_rpc_writer_init(&w, data, sizeof(data));
        CHECK(rnc_rpc_write_map(&w, 1) == RNC_OK &&
              rnc_rpc_write_string(&w, "get") == RNC_OK &&
              rnc_rpc_write_string(&w, "interface_stats") == RNC_OK &&
              rnc_rpc_writer_finish(&w, &n) == RNC_OK);
        CHECK(rnc_rpc_send(rpc, data, n, now_ms()) == RNC_OK);
      } else if (event.type == RNC_RPC_MESSAGE) {
        CHECK(valid_key && authenticated &&
              contains(event.data, event.size, "interfaces") &&
              contains(event.data, event.size,
                       "LocalInterface[Shared Instance]") &&
              contains(event.data, event.size, "rxb") &&
              contains(event.data, event.size, "rssi") &&
              contains(event.data, event.size, "snr"));
        message = 1;
      } else if (event.type == RNC_RPC_CLOSED)
        closed = 1;
    }
    if (message || closed)
      break;
    CHECK(poll(&p, 1, 50) >= 0);
    if (p.revents & POLLIN) {
      size = read(fd, data, sizeof(data));
      if (!size) {
        closed = 1;
        break;
      }
      CHECK(size > 0);
      while (offset < (size_t)size) {
        rnc_result r = rnc_rpc_input(rpc, data + offset, (size_t)size - offset,
                                     &consumed, now_ms());
        offset += consumed;
        if (r != RNC_OK && r != RNC_AGAIN) {
          CHECK(!valid_key);
          closed = 1;
          break;
        }
        CHECK(consumed || r == RNC_AGAIN);
        if (!consumed)
          break;
      }
    }
    CHECK(rnc_rpc_tick(rpc, now_ms()) == RNC_OK);
  }
  CHECK(valid_key ? message : (!message && closed));
  rnc_rpc_free(rpc);
  close(fd);
}
static void shared_data_fds(int local, int world) {
  uint8_t private_key[64] = {7}, raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX],
          decoded[RNC_MAX_FRAME], command;
  size_t n, m, i;
  unsigned random = 12, tries;
  int found = 0;
  rnc_identity id;
  rnc_packet packet;
  rnc_announce announce;
  rnc_host_framer parser = {0};
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK &&
        rnc_announce_create(&id, "reticulum_c.shared.test", NULL, 0,
                            (uint64_t)time(NULL), rng, &random,
                            &packet) == RNC_OK);
  CHECK(rnc_packet_encode(&packet, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed),
                              &m) == RNC_OK);
  CHECK(write(local, framed, m) == (ssize_t)m);
  for (tries = 0; tries < 100 && !found; ++tries) {
    struct pollfd p = {world, POLLIN, 0};
    CHECK(poll(&p, 1, 50) >= 0);
    if (!(p.revents & POLLIN))
      continue;
    {
      ssize_t size = read(world, framed, sizeof(framed));
      CHECK(size > 0);
      for (i = 0; i < (size_t)size; ++i)
        if (rnc_host_frame_feed(&parser, RNC_HOST_HDLC, framed[i], &command,
                                decoded, sizeof(decoded), &n) == RNC_OK) {
          rnc_packet received;
          CHECK(rnc_packet_decode(decoded, n, &received) == RNC_OK);
          if ((received.flags & 3u) == RNC_ANNOUNCE &&
              !memcmp(received.destination, packet.destination, 16)) {
            CHECK(received.hops == 0 &&
                  rnc_announce_verify(&received, &announce) == RNC_OK);
            found = 1;
          }
        }
    }
  }
  CHECK(found);
  close(local);
  close(world);
  rnc_identity_clear(&id);
}
static void shared_data_test(unsigned local_port, unsigned world_port) {
  int world = tcp_connect(world_port), local = tcp_connect(local_port);
  shared_data_fds(local, world);
}
static void remove_tree(const char *path) {
  struct stat st;
  DIR *dir;
  struct dirent *entry;
  if (lstat(path, &st) < 0)
    return;
  if (!S_ISDIR(st.st_mode)) {
    CHECK(!unlink(path));
    return;
  }
  dir = opendir(path);
  CHECK(dir);
  while ((entry = readdir(dir)) != NULL) {
    char child[1024];
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
      continue;
    CHECK(snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) <
          (int)sizeof(child));
    remove_tree(child);
  }
  closedir(dir);
  CHECK(!rmdir(path));
}
static void rns_status(const char *python, const char *reference,
                       const char *dir) {
  int fds[2], status;
  pid_t child;
  char out[65536];
  size_t used = 0;
  unsigned tries;
  CHECK(!pipe(fds));
  child = fork();
  CHECK(child >= 0);
  if (!child) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    CHECK(!set_oracle_path(reference, "full"));
    execl(python, python, "-m", "RNS.Utilities.rnstatus", "--config", dir,
          "--json", (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  for (tries = 0; tries < 200; ++tries) {
    struct pollfd p = {fds[0], POLLIN, 0};
    int r = poll(&p, 1, 50);
    CHECK(r >= 0);
    if (p.revents & (POLLIN | POLLHUP)) {
      ssize_t n = read(fds[0], out + used, sizeof(out) - 1 - used);
      CHECK(n >= 0);
      if (!n)
        break;
      used += (size_t)n;
      CHECK(used < sizeof(out) - 1);
    }
  }
  CHECK(tries < 200);
  out[used] = 0;
  close(fds[0]);
  CHECK(reap(child, &status) == child);
  if (!WIFEXITED(status) || WEXITSTATUS(status) || !strstr(out, "interfaces") ||
      !strstr(out, "LocalInterface[Shared Instance]")) {
    fprintf(stderr, "RNS rnstatus output:\n%s\n", out);
    CHECK(0);
  }
}
static pid_t start_with_state(const char *exe, const char *cfg,
                              const char *key, const char *admin,
                              const char *state, int *out) {
  int fds[2];
  pid_t p;
  CHECK(!pipe(fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0);
    close(fds[1]);
    execl(exe, exe, "--config", cfg, "--identity", key, "--admin", admin,
          "--state", state, (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  *out = fds[0];
  return p;
}
static void admin_command(const char *path, const char *command, char *reply,
                          size_t size) {
  struct sockaddr_un addr;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  char line[256];
  ssize_t n;
  CHECK(fd >= 0 && size > 1);
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, path);
  CHECK(!connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
  CHECK(snprintf(line, sizeof(line), "%s\n", command) > 0);
  CHECK(write(fd, line, strlen(line)) == (ssize_t)strlen(line));
  n = read(fd, reply, size - 1);
  CHECK(n > 0);
  reply[n] = 0;
  close(fd);
}
/* Blackhole entries are managed from the admin socket and survive a restart. */
static void blackhole(const char *exe) {
  char dir[] = "/tmp/rnc-node-bh-XXXXXX", cfg[256], key[256], admin[256],
       state[256], file[300], reply[1024], id[33];
  const char *hash = "11111111111111111111111111111111";
  int fd;
  pid_t p;
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(state, sizeof(state), "%s/state", dir) > 0);
  CHECK(snprintf(file, sizeof(file), "%s.blackhole", state) > 0);
  config_file(cfg, valid);
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(!strncmp(reply, "EMPTY", 5));
  admin_command(admin, "BLACKHOLE 11111111111111111111111111111111 0 spam run",
                reply, sizeof(reply));
  CHECK(!strncmp(reply, "OK", 2));
  admin_command(admin, "BLACKHOLE 11111111111111111111111111111111", reply,
                sizeof(reply));
  CHECK(strstr(reply, "EXISTS"));
  admin_command(admin, "BLACKHOLE not-hex", reply, sizeof(reply));
  CHECK(strstr(reply, "ERROR"));
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(strstr(reply, hash) && strstr(reply, "reason=spam run"));
  CHECK(!stat(file, &st) && (st.st_mode & 0777) == 0600);
  stop(p, fd);
  /* restart: the entry is loaded back */
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(strstr(reply, hash) && strstr(reply, "reason=spam run"));
  admin_command(admin, "UNBLACKHOLE 11111111111111111111111111111111", reply,
                sizeof(reply));
  CHECK(!strncmp(reply, "OK", 2));
  admin_command(admin, "UNBLACKHOLE 11111111111111111111111111111111", reply,
                sizeof(reply));
  CHECK(strstr(reply, "NOT_FOUND"));
  stop(p, fd);
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(!strncmp(reply, "EMPTY", 5));
  stop(p, fd);
  remove_tree(dir);
  puts("node blackhole tests passed");
}
/* Runs a reference utility against the shared instance and returns its
 * output; fails the test if it exits non-zero. */
static void reference_tool(const char *python, const char *reference,
                           const char *module, char *const args[], char *out,
                           size_t size) {
  int fds[2], status;
  pid_t child;
  size_t used = 0;
  unsigned tries;
  char *argv[16];
  size_t k = 0, a;
  CHECK(!pipe(fds));
  argv[k++] = (char *)python;
  argv[k++] = "-m";
  argv[k++] = (char *)module;
  for (a = 0; args[a] && k < 14; ++a)
    argv[k++] = args[a];
  argv[k] = NULL;
  child = fork();
  CHECK(child >= 0);
  if (!child) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    CHECK(!set_oracle_path(reference, "full"));
    CHECK(!setenv("PYTHONUNBUFFERED", "1", 1)); /* so that a tool that hangs has shown how far it got */
    execv(python, argv);
    _exit(127);
  }
  close(fds[1]);
  for (tries = 0; tries < 300; ++tries) {
    struct pollfd p = {fds[0], POLLIN, 0};
    CHECK(poll(&p, 1, 50) >= 0);
    if (p.revents & (POLLIN | POLLHUP)) {
      ssize_t n = read(fds[0], out + used, size - 1 - used);
      CHECK(n >= 0);
      if (!n)
        break;
      used += (size_t)n;
      CHECK(used < size - 1);
    }
  }
  out[used] = 0;
  if (tries >= 300) {
    fprintf(stderr, "%s did not finish; its output so far:\n%s\n", module, out);
    (void)kill(child, SIGKILL);
    (void)reap(child, &status);
  }
  CHECK(tries < 300);
  close(fds[0]);
  CHECK(reap(child, &status) == child);
  if (!WIFEXITED(status) || WEXITSTATUS(status)) {
    fprintf(stderr, "%s failed:\n%s\n", module, out);
    CHECK(0);
  }
}
/* The reference's rnpath manages the blackhole list over the shared-instance
 * RPC: add with duration and reason, list, then lift. */
static void rns_blackhole(const char *python, const char *reference,
                          const char *dir, const char *admin) {
  const char *hash = "22222222222222222222222222222222";
  char out[8192], reply[1024];
  char *add[] = {"--config", (char *)dir, "-B", (char *)hash, "--duration",
                 "1",        "--reason", "oracle", NULL};
  char *list[] = {"--config", (char *)dir, "-b", NULL};
  char *lift[] = {"--config", (char *)dir, "-U", (char *)hash, NULL};
  reference_tool(python, reference, "RNS.Utilities.rnpath", add, out,
                 sizeof(out));
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(strstr(reply, hash) && strstr(reply, "reason=oracle") &&
        !strstr(reply, "until=0"));
  reference_tool(python, reference, "RNS.Utilities.rnpath", list, out,
                 sizeof(out));
  if (!strstr(out, "22222222") || !strstr(out, "oracle")) {
    fprintf(stderr, "rnpath -b output:\n%s\n", out);
    CHECK(0);
  }
  reference_tool(python, reference, "RNS.Utilities.rnpath", lift, out,
                 sizeof(out));
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(!strncmp(reply, "EMPTY", 5));
}
/* End-to-end remote management: a C client reaches the daemon's
 * rnstransport.remote.management destination over TCP, identifies, and asks
 * for /status. Only allow-listed identities get an answer. */
typedef struct mgmt_client {
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_link *link;
  rnc_service *service;
  unsigned seed;
} mgmt_client;
static rnc_result mgmt_rng(void *context, uint8_t *out, size_t size) {
  unsigned *s = context;
  size_t i;
  for (i = 0; i < size; ++i) {
    *s = *s * 1664525u + 1013904223u;
    out[i] = (uint8_t)(*s >> 24);
  }
  return RNC_OK;
}
/* Returns 1 with the response copied out, 0 if the request timed out. */
static int mgmt_status(unsigned port, const uint8_t daemon_private[64],
                       uint8_t *response, size_t capacity, size_t *size) {
  mgmt_client c = {0};
  rnc_identity daemon_id;
  rnc_host_config tcp = {0};
  rnc_route route;
  rnc_service_event event;
  uint8_t destination[16], link_address[16], request_id[16], name_hash[10];
  const uint8_t include_link_count[2] = {0x91, 0xc3}; /* [true] */
  uint64_t now = 1000, deadline;
  int done = 0, result = 0, path_requested = 0, request_sent = 0;
  c.seed = 42;
  CHECK(rnc_identity_generate(&c.id, mgmt_rng, &c.seed) == RNC_OK);
  CHECK(rnc_identity_from_private(&daemon_id, daemon_private) == RNC_OK);
  CHECK(rnc_destination_hash("rnstransport.remote.management", &daemon_id,
                             name_hash, destination) == RNC_OK);
  c.node = rnc_node_new(&c.id, 0, mgmt_rng, &c.seed);
  c.host = c.node ? rnc_host_new(c.node) : NULL;
  CHECK(c.host);
  tcp.kind = RNC_HOST_TCP_CONNECT;
  tcp.address = "127.0.0.1";
  tcp.port = (uint16_t)port;
  CHECK(rnc_host_add(c.host, 1, &tcp) == RNC_OK);
  deadline = now + 8000;
  while (!done && now < deadline) {
    rnc_host_event he;
    rnc_link_event le;
    now += 10;
    CHECK(rnc_host_step(c.host, 5, (uint64_t)time(NULL), now) == RNC_OK);
    if (!c.link && (!path_requested || now % 500 == 0)) {
      (void)rnc_node_request_path(c.node, destination, now);
      path_requested = 1;
    }
    if (!c.link && rnc_node_lookup(c.node, destination, now, &route) == RNC_OK) {
      c.link = rnc_link_new(mgmt_rng, &c.seed);
      CHECK(c.link && rnc_link_open(c.link, &route.announce, now) == RNC_OK);
      CHECK(rnc_link_address(c.link, link_address) == RNC_OK);
      CHECK(rnc_node_bind_link_on(c.node, link_address, route.interface_id) ==
            RNC_OK);
      c.service = rnc_service_new(c.link, 65536, mgmt_rng, &c.seed);
      CHECK(c.service);
    }
    while (rnc_host_poll(c.host, &he) == RNC_OK)
      if (he.type == RNC_HOST_NODE && he.node.type == RNC_NODE_LOCAL && c.link)
        CHECK(rnc_link_input(c.link, &he.node.packet, now) == RNC_OK);
    if (!c.link)
      continue;
    CHECK(rnc_link_tick(c.link, now) == RNC_OK);
    while (rnc_link_poll(c.link, &le) == RNC_OK) {
      if (le.type == RNC_LINK_SEND)
        CHECK(rnc_node_send(c.node, &le.packet, (uint64_t)time(NULL), now) ==
              RNC_OK);
      else if (le.type == RNC_LINK_PACKET ||
               le.type == RNC_LINK_RESOURCE_PACKET ||
               le.type == RNC_LINK_CLOSED)
        (void)rnc_service_input(c.service, &le, now);
    }
    if (rnc_link_is_active(c.link) && !request_sent) {
      CHECK(rnc_link_identify(c.link, &c.id, now) == RNC_OK);
      CHECK(rnc_service_request(c.service, "/status", include_link_count, 2,
                                (double)time(NULL), now, 3000,
                                request_id) == RNC_OK);
      request_sent = 1;
    }
    (void)rnc_service_pump(c.service, now);
    (void)rnc_service_tick(c.service, now);
    for (;;) {
      size_t got = 0;
      if (rnc_service_poll(c.service, &event, response, capacity, &got) !=
          RNC_OK)
        break;
      if (event.type == RNC_SERVICE_RESPONSE) {
        *size = got;
        result = 1;
        done = 1;
      } else if (event.type == RNC_SERVICE_TIMEOUT)
        done = 1;
    }
  }
  if (c.service)
    rnc_service_free(c.service);
  if (c.link)
    rnc_link_free(c.link);
  rnc_host_free(c.host);
  rnc_node_free(c.node);
  return result;
}
static void management(const char *exe) {
  char dir[] = "/tmp/rnc-node-mgmt-XXXXXX", cfg[256], key[256], admin[256],
       text[1024], id[33];
  unsigned port = unused_port(), seed = 42;
  rnc_identity client;
  uint8_t private_key[64], response[65536];
  char allowed[33];
  size_t size, k, i;
  int fd, keyfd;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  /* the client the test will use is the first identity from seed 42 */
  CHECK(rnc_identity_generate(&client, mgmt_rng, &seed) == RNC_OK);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(allowed + 2 * k, 3, "%02x", client.hash[k]) == 2);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "enable_remote_management = Yes\n"
                 "remote_management_allowed = %s\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 allowed, port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  keyfd = open(key, O_RDONLY);
  CHECK(keyfd >= 0 && read(keyfd, private_key, 64) == 64);
  close(keyfd);
  CHECK(mgmt_status(port, private_key, response, sizeof(response), &size));
  /* [ {interfaces: [...], ...}, link_count ] */
  CHECK(size > 20 && response[0] == 0x92 &&
        (response[1] == 0xde || (response[1] & 0xf0) == 0x80));
  {
    int found = 0;
    for (i = 0; i + 10 <= size; ++i)
      if (!memcmp(response + i, "interfaces", 10))
        found = 1;
    CHECK(found);
  }
  stop(p, fd);
  /* a client that is not on the list gets nothing */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "enable_remote_management = Yes\n"
                 "remote_management_allowed = 00000000000000000000000000000001\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  CHECK(!mgmt_status(port, private_key, response, sizeof(response), &size));
  stop(p, fd);
  remove_tree(dir);
  puts("node remote management tests passed");
}
/* Blackhole sources: a daemon subscribed to another daemon's published list
 * picks up its entries, keeps them across a restart, and never lets a source
 * override what it listed itself. */
static void wait_for(const char *admin, const char *command, const char *needle,
                     unsigned seconds, char *reply, size_t size) {
  unsigned waited;
  for (waited = 0; waited < seconds * 10; ++waited) {
    struct timespec t = {0, 100000000};
    admin_command(admin, command, reply, size);
    if (strstr(reply, needle))
      return;
    nanosleep(&t, NULL);
  }
  fprintf(stderr, "never saw \"%s\"; last reply:\n%s\n", needle, reply);
  CHECK(0);
}
static void blackhole_sources(const char *exe) {
  char dir[] = "/tmp/rnc-node-src-XXXXXX", acfg[256], akey[256], aadmin[256],
       bcfg[256], bkey[256], badmin[256], bstate[256], text[1024], aid[33],
       bid[33], reply[2048], source_file[300];
  unsigned port = unused_port();
  int afd, bfd;
  pid_t a, b;
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0);
  CHECK(snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0);
  CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0);
  CHECK(snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
  CHECK(snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0);
  CHECK(snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
  CHECK(snprintf(bstate, sizeof(bstate), "%s/b.state", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "publish_blackhole = Yes\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = %u\n",
                 port) > 0);
  config_file(acfg, text);
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  admin_command(aadmin,
                "BLACKHOLE 55555555555555555555555555555555 0 from source",
                reply, sizeof(reply));
  CHECK(!strncmp(reply, "OK", 2));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "blackhole_sources = %s\nblackhole_initial_wait = 1\n"
                 "[interfaces]\n[[Upstream]]\ntype = TCPClientInterface\n"
                 "target_host = 127.0.0.1\ntarget_port = %u\n"
                 "reconnect_wait = 1\n",
                 aid, port) > 0);
  config_file(bcfg, text);
  b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
  ready_line(bfd, bid);
  /* B asks for a path to A's list, links, requests it and merges the result */
  admin_command(badmin,
                "BLACKHOLE 66666666666666666666666666666666 0 mine", reply,
                sizeof(reply));
  CHECK(!strncmp(reply, "OK", 2));
  wait_for(badmin, "BLACKHOLES", "55555555555555555555555555555555", 40, reply,
           sizeof(reply));
  CHECK(strstr(reply, "reason=from source"));
  {
    char expected[64];
    CHECK(snprintf(expected, sizeof(expected), "source=%s", aid) > 0);
    CHECK(strstr(reply, expected)); /* attributed to the subscribed source */
  }
  CHECK(snprintf(source_file, sizeof(source_file), "%s.blackhole.%s", bstate,
                 aid) > 0);
  CHECK(!stat(source_file, &st) && (st.st_mode & 0777) == 0600);
  stop(b, bfd);
  stop(a, afd);
  /* with the source gone, a restart still has its entries */
  b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
  ready_line(bfd, bid);
  admin_command(badmin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(strstr(reply, "55555555555555555555555555555555") &&
        strstr(reply, "66666666666666666666666666666666"));
  stop(b, bfd);
  remove_tree(dir);
  puts("node blackhole source tests passed");
}
/* Probe responder: a C client sends a DATA packet to rnstransport.probe and
 * must get a valid delivery proof back. */
static int probe_delivered(unsigned port, const uint8_t daemon_private[64]) {
  mgmt_client c = {0};
  rnc_identity daemon_id;
  rnc_host_config tcp = {0};
  rnc_route route;
  uint8_t destination[16], name_hash[10], hash[32];
  uint64_t now = 1000, deadline = 9000;
  int sent = 0, result = 0, done = 0;
  c.seed = 7;
  CHECK(rnc_identity_generate(&c.id, mgmt_rng, &c.seed) == RNC_OK);
  CHECK(rnc_identity_from_private(&daemon_id, daemon_private) == RNC_OK);
  CHECK(rnc_destination_hash("rnstransport.probe", &daemon_id, name_hash,
                             destination) == RNC_OK);
  c.node = rnc_node_new(&c.id, 0, mgmt_rng, &c.seed);
  c.host = c.node ? rnc_host_new(c.node) : NULL;
  CHECK(c.host);
  tcp.kind = RNC_HOST_TCP_CONNECT;
  tcp.address = "127.0.0.1";
  tcp.port = (uint16_t)port;
  CHECK(rnc_host_add(c.host, 1, &tcp) == RNC_OK);
  while (!done && now < deadline) {
    rnc_host_event he;
    now += 10;
    CHECK(rnc_host_step(c.host, 5, (uint64_t)time(NULL), now) == RNC_OK);
    if (!sent && now % 500 == 0)
      (void)rnc_node_request_path(c.node, destination, now);
    if (!sent && rnc_node_lookup(c.node, destination, now, &route) == RNC_OK) {
      rnc_packet probe = {0};
      probe.flags = 0; /* SINGLE DATA, header 1 */
      memcpy(probe.destination, destination, 16);
      probe.data_size = 16;
      memset(probe.data, 0x5a, 16);
      /* the payload is encrypted to the destination in real probes; the
       * responder proves any delivered packet, so a raw body suffices here */
      CHECK(rnc_node_send_tracked(c.node, &probe, 5000,
                                  (uint64_t)time(NULL), now, hash) == RNC_OK);
      sent = 1;
    }
    while (rnc_host_poll(c.host, &he) == RNC_OK)
      if (he.type == RNC_HOST_NODE && he.node.type == RNC_NODE_RECEIPT) {
        result = he.node.receipt_status == RNC_RECEIPT_DELIVERED &&
                 !memcmp(he.node.receipt_hash, hash, 32);
        done = 1;
      }
  }
  rnc_host_free(c.host);
  rnc_node_free(c.node);
  return result;
}
static void probe(const char *exe) {
  char dir[] = "/tmp/rnc-node-probe-XXXXXX", cfg[256], key[256], admin[256],
       text[1024], id[33];
  unsigned port = unused_port();
  uint8_t private_key[64];
  int fd, keyfd;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "respond_to_probes = Yes\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  keyfd = open(key, O_RDONLY);
  CHECK(keyfd >= 0 && read(keyfd, private_key, 64) == 64);
  close(keyfd);
  CHECK(probe_delivered(port, private_key));
  stop(p, fd);
  /* disabled by default: no destination, so no proof */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  CHECK(!probe_delivered(port, private_key));
  stop(p, fd);
  remove_tree(dir);
  puts("node probe responder tests passed");
}
/* Network identity: loaded from (or created at) the configured path in the
 * reference's 64-byte file format, reported over the admin socket. */
static void network_identity(const char *exe) {
  char dir[] = "/tmp/rnc-node-netid-XXXXXX", cfg[256], key[256], admin[256],
       path[256], text[1024], id[33], reply[256], first[64];
  int fd;
  pid_t p;
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(path, sizeof(path), "%s/network", dir) > 0);
  /* not configured: nothing to report */
  config_file(cfg, valid);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  admin_command(admin, "NETWORK", reply, sizeof(reply));
  CHECK(!strncmp(reply, "NONE", 4));
  stop(p, fd);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "network_identity = %s\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = 0\n",
                 path) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  CHECK(!stat(path, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0600);
  admin_command(admin, "NETWORK", reply, sizeof(reply));
  CHECK(!strncmp(reply, "network identity=", 17) && strlen(reply) >= 49);
  memcpy(first, reply, 49);
  first[49] = 0;
  /* the network identity is distinct from the transport identity */
  CHECK(!strstr(reply, id));
  stop(p, fd);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  admin_command(admin, "NETWORK", reply, sizeof(reply));
  CHECK(!strncmp(reply, first, 49)); /* stable across restarts */
  stop(p, fd);
  remove_tree(dir);
  puts("node network identity tests passed");
}
/* Interface discovery announces: a daemon with a discoverable interface
 * announces rnstransport.discovery.interface; a C client over TCP receives and
 * validates it. */
static int collect_announce(unsigned port, const uint8_t destination[16],
                            rnc_announce *out, unsigned seconds) {
  mgmt_client c = {0};
  rnc_host_config tcp = {0};
  uint64_t now = 1000, deadline;
  int found = 0;
  c.seed = 11;
  CHECK(rnc_identity_generate(&c.id, mgmt_rng, &c.seed) == RNC_OK);
  c.node = rnc_node_new(&c.id, 0, mgmt_rng, &c.seed);
  c.host = c.node ? rnc_host_new(c.node) : NULL;
  CHECK(c.host);
  tcp.kind = RNC_HOST_TCP_CONNECT;
  tcp.address = "127.0.0.1";
  tcp.port = (uint16_t)port;
  CHECK(rnc_host_add(c.host, 1, &tcp) == RNC_OK);
  deadline = now + seconds * 1000u;
  while (!found && now < deadline) {
    rnc_host_event he;
    now += 10;
    CHECK(rnc_host_step(c.host, 5, (uint64_t)time(NULL), now) == RNC_OK);
    while (rnc_host_poll(c.host, &he) == RNC_OK)
      if (he.type == RNC_HOST_NODE && he.node.type == RNC_NODE_ANNOUNCE &&
          !memcmp(he.node.route.destination, destination, 16)) {
        *out = he.node.route.announce;
        found = 1;
      }
  }
  rnc_host_free(c.host);
  rnc_node_free(c.node);
  return found;
}
static void discovery_announce(const char *exe) {
  char dir[] = "/tmp/rnc-node-disc-XXXXXX", cfg[256], key[256], admin[256],
       netid[256], text[2048], id[33];
  unsigned port = unused_port();
  uint8_t private_key[64], network_key[64], destination[16], name_hash[10],
      stamp[32];
  rnc_identity daemon = {0}, network = {0};
  rnc_announce announce;
  rnc_discovery_info info;
  unsigned value;
  size_t k;
  int fd, keyfd;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(netid, sizeof(netid), "%s/network", dir) > 0);
  /* plain announce on the transport identity */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "discovery_job_interval = 1\n[interfaces]\n[[Public]]\n"
                 "type = BackboneInterface\nlisten_ip = 127.0.0.1\n"
                 "port = %u\ndiscoverable = yes\ndiscovery_name = "
                 "Test  Node  (EU)\ndiscovery_stamp_value = 8\nreachable_on = "
                 "127.0.0.1\nannounce_interval_seconds = 3600\nlatitude = "
                 "48.8584\nlongitude = 2.2945\nheight = 35\n",
                 port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  keyfd = open(key, O_RDONLY);
  CHECK(keyfd >= 0 && read(keyfd, private_key, 64) == 64);
  close(keyfd);
  CHECK(rnc_identity_from_private(&daemon, private_key) == RNC_OK);
  CHECK(rnc_destination_hash("rnstransport.discovery.interface", &daemon,
                             name_hash, destination) == RNC_OK);
  CHECK(collect_announce(port, destination, &announce, 20));
  CHECK(!memcmp(announce.identity.hash, daemon.hash, 16));
  CHECK(rnc_discovery_parse(announce.app_data, announce.app_size, 8, NULL,
                            &info, stamp, &value) == RNC_OK);
  CHECK(!strcmp(info.type, "BackboneInterface") && info.transport &&
        !memcmp(info.transport_id, daemon.hash, 16) &&
        !strcmp(info.name, "Test Node (EU)") &&
        !strcmp(info.reachable_on, "127.0.0.1") && info.has_port &&
        info.port == port && info.has_latitude && info.latitude == 48.8584 &&
        info.longitude == 2.2945 && info.height == 35.0 && value >= 8);
  stop(p, fd);
  /* encrypted to a network identity, which also owns the destination */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "network_identity = %s\ndiscovery_job_interval = 1\n"
                 "[interfaces]\n[[Public]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\ndiscoverable = "
                 "yes\ndiscovery_name = Secret Node\ndiscovery_stamp_value = "
                 "8\ndiscovery_encrypt = yes\nreachable_on = example.org\n",
                 netid, port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  keyfd = open(netid, O_RDONLY);
  CHECK(keyfd >= 0 && read(keyfd, network_key, 64) == 64);
  close(keyfd);
  CHECK(rnc_identity_from_private(&network, network_key) == RNC_OK);
  CHECK(rnc_destination_hash("rnstransport.discovery.interface", &network,
                             name_hash, destination) == RNC_OK);
  CHECK(collect_announce(port, destination, &announce, 20));
  CHECK(!memcmp(announce.identity.hash, network.hash, 16));
  CHECK(announce.app_data[0] == RNC_DISCOVERY_FLAG_ENCRYPTED);
  CHECK(rnc_discovery_parse(announce.app_data, announce.app_size, 8, NULL,
                            &info, stamp, &value) == RNC_STATE);
  CHECK(rnc_discovery_parse(announce.app_data, announce.app_size, 8, &network,
                            &info, stamp, &value) == RNC_OK);
  CHECK(!strcmp(info.type, "TCPServerInterface") && info.port == port &&
        !strcmp(info.reachable_on, "example.org") && !info.transport);
  for (k = 0; k < 1; ++k)
    CHECK(info.name[0]);
  stop(p, fd);
  remove_tree(dir);
  puts("node discovery announce tests passed");
}
/* Discovery listening: B hears A's announce, stores it, and applies source,
 * stamp and encryption rules. */
static void write_config(const char *path, const char *fmt, ...) {
  char text[2048];
  va_list args;
  va_start(args, fmt);
  CHECK(vsnprintf(text, sizeof(text), fmt, args) < (int)sizeof(text));
  va_end(args);
  config_file(path, text);
}
static int listed_within(const char *admin, const char *needle, unsigned seconds) {
  unsigned waited;
  char reply[4096];
  for (waited = 0; waited < seconds * 10; ++waited) {
    struct timespec t = {0, 100000000};
    admin_command(admin, "DISCOVERED", reply, sizeof(reply));
    if (strstr(reply, needle))
      return 1;
    nanosleep(&t, NULL);
  }
  return 0;
}
/* whether any record in a discovery store contains the text */
static int store_holds(const char *store, const char *text) {
  DIR *d = opendir(store);
  struct dirent *e;
  const size_t want = strlen(text);
  int found = 0;
  CHECK(d);
  while (!found && (e = readdir(d)) != NULL) {
    char path[600], data[8192];
    size_t n, k;
    FILE *f;
    if (e->d_name[0] == '.' || snprintf(path, sizeof(path), "%s/%s", store, e->d_name) >= (int)sizeof(path))
      continue;
    f = fopen(path, "rb");
    if (!f)
      continue;
    n = fread(data, 1, sizeof(data), f);
    fclose(f);
    for (k = 0; !found && k + want <= n; ++k)
      found = !memcmp(data + k, text, want);
  }
  closedir(d);
  return found;
}
static void discovery_listen(const char *exe) {
  char dir[] = "/tmp/rnc-node-dl-XXXXXX", acfg[256], akey[256], aadmin[256],
       bcfg[256], bkey[256], badmin[256], bstate[256], netid[256], netcopy[256],
       aid[33], bid[33], reply[4096], store[300];
  unsigned port = unused_port();
  int afd, bfd, k;
  pid_t a, b;
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0);
  CHECK(snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0);
  CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0);
  CHECK(snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
  CHECK(snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0);
  CHECK(snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
  CHECK(snprintf(bstate, sizeof(bstate), "%s/b.state", dir) > 0);
  CHECK(snprintf(netid, sizeof(netid), "%s/network", dir) > 0);
  CHECK(snprintf(netcopy, sizeof(netcopy), "%s/network-copy", dir) > 0);
  CHECK(snprintf(store, sizeof(store), "%s.discovery", bstate) > 0);
  write_config(acfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
               "discovery_job_interval = 1\nnetwork_identity = %s\n"
               "[interfaces]\n[[Public]]\ntype = BackboneInterface\n"
               "listen_ip = 127.0.0.1\nport = %u\ndiscoverable = yes\n"
               "discovery_name = Alpha Relay\ndiscovery_stamp_value = 8\n"
               "reachable_on = 198.51.100.4\nannounce_interval_seconds = "
               "2\nlatitude = 10.5\nlongitude = 20.25\nheight = 3\n",
               netid, port);
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  /* give B the same network identity, so only B-with-key could decrypt */
  {
    uint8_t material[64];
    int in = open(netid, O_RDONLY), out;
    CHECK(in >= 0 && read(in, material, 64) == 64);
    close(in);
    out = open(netcopy, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(out >= 0 && write(out, material, 64) == 64);
    close(out);
  }
  /* 1. defaults: heard, stored, attributed to the announcing identity */
  write_config(bcfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\n"
               "discover_interfaces = yes\nrequired_discovery_value = 8\n"
               "network_identity = %s\n[interfaces]\n[[Up]]\n"
               "type = TCPClientInterface\ntarget_host = 127.0.0.1\n"
               "target_port = %u\nreconnect_wait = 1\n",
               netcopy, port);
  b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
  ready_line(bfd, bid);
  CHECK(listed_within(badmin, "Alpha Relay", 30));
  admin_command(badmin, "DISCOVERED", reply, sizeof(reply));
  CHECK(strstr(reply, "type=BackboneInterface") &&
        strstr(reply, "reachable_on=198.51.100.4") && strstr(reply, "status=available") &&
        strstr(reply, "transport_id=") && strstr(reply, aid));
  CHECK(!stat(store, &st) && S_ISDIR(st.st_mode));
  CHECK(store_holds(store, RNC_VERSION_STRING)); /* the announce carries this release's version */
  stop(b, bfd);
  /* a restart still knows it (A need not be running) */
  stop(a, afd);
  b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
  ready_line(bfd, bid);
  admin_command(badmin, "DISCOVERED", reply, sizeof(reply));
  CHECK(strstr(reply, "Alpha Relay"));
  stop(b, bfd);
  /* 2. rules that must keep it out, each on a fresh store */
  for (k = 0; k < 4; ++k) {
    char rm[400];
    CHECK(snprintf(rm, sizeof(rm), "rm -rf '%s'", store) > 0);
    CHECK(system(rm) == 0);
    if (k >= 2) /* A now encrypts its announces to the network identity */
      write_config(acfg,
                   "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                   "discovery_job_interval = 1\nnetwork_identity = %s\n"
                   "[interfaces]\n[[Public]]\ntype = BackboneInterface\n"
                   "listen_ip = 127.0.0.1\nport = %u\ndiscoverable = yes\n"
                   "discovery_name = Alpha Relay\ndiscovery_stamp_value = 8\n"
                   "discovery_encrypt = yes\nreachable_on = 198.51.100.4\n"
                   "announce_interval_seconds = 2\n",
                   netid, port);
    a = start(exe, acfg, akey, aadmin, &afd);
    ready_line(afd, aid);
    if (k != 2)
      write_config(bcfg,
                   "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                   "discover_interfaces = yes\nrequired_discovery_value = %u\n"
                   "%snetwork_identity = %s\n[interfaces]\n[[Up]]\ntype = "
                   "TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port "
                   "= %u\nreconnect_wait = 1\n",
                   k == 0 ? 30u : 8u,
                   k == 1 ? "interface_discovery_sources = "
                            "00000000000000000000000000000001\n"
                          : "",
                   netcopy, port);
    else
      write_config(bcfg,
                   "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                   "discover_interfaces = yes\nrequired_discovery_value = 8\n"
                   "[interfaces]\n[[Up]]\ntype = TCPClientInterface\n"
                   "target_host = 127.0.0.1\ntarget_port = %u\nreconnect_wait "
                   "= 1\n",
                   port);
    b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
    ready_line(bfd, bid);
    if (k == 3) /* with the key it decrypts and is listed */
      CHECK(listed_within(badmin, "Alpha Relay", 30));
    else
      CHECK(!listed_within(badmin, "Alpha Relay", 8));
    stop(b, bfd);
    stop(a, afd);
  }
  remove_tree(dir);
  puts("node discovery listening tests passed");
}
static void hex_of(const uint8_t *data, size_t n, char *out);
static void file_bytes(const char *path, const char *data, size_t n);
/* puts a record into a daemon's discovery store, as if it had been heard `age` seconds ago */
static unsigned store_port = 4242; /* of the records stored next */
static void store_record(const char *store, unsigned serial, const char *name, const char *address, double age,
                         uint32_t heard) {
  rnc_discovery_record r;
  uint8_t data[RNC_DISCOVERY_RECORD_MAX], hash[32];
  char hex[65], path[500];
  size_t n;
  memset(&r, 0, sizeof(r));
  strcpy(r.info.type, "BackboneInterface");
  r.info.transport = 1;
  r.info.transport_id[0] = r.network_id[0] = (uint8_t)serial;
  r.info.transport_id[1] = r.network_id[1] = (uint8_t)(serial >> 8);
  r.info.transport_id[2] = r.network_id[2] = 9;
  strcpy(r.info.impl_name, "RNS");
  strcpy(r.info.version, "1.6.2");
  CHECK(snprintf(r.info.name, sizeof(r.info.name), "%s", name) > 0);
  CHECK(snprintf(r.info.reachable_on, sizeof(r.info.reachable_on), "%s", address) > 0);
  r.info.has_port = 1;
  r.info.port = store_port;
  r.value = 8;
  r.hops = 1;
  r.received = r.discovered = r.last_heard = (double)time(NULL) - age;
  r.heard_count = heard;
  CHECK(rnc_discovery_config_entry(&r.info, 1, r.config_entry, sizeof(r.config_entry)) == RNC_OK);
  CHECK(rnc_discovery_record_pack(&r, data, sizeof(data), &n) == RNC_OK && rnc_discovery_hash(&r.info, hash) == RNC_OK);
  hex_of(hash, 32, hex);
  CHECK(snprintf(path, sizeof(path), "%s/%s", store, hex) > 0);
  file_bytes(path, (const char *)data, n);
}
/* A store full of interfaces heard of once does not keep a new one out, and one heard of again and again stays. */
static void discovery_full(const char *exe) {
  unsigned round;
  for (round = 0; round < 2; ++round) { /* recent records, then ones past their time that nobody has listed since */
    char dir[] = "/tmp/rnc-node-df-XXXXXX", acfg[256], akey[256], aadmin[256], bcfg[256], bkey[256], badmin[256],
         bstate[256], store[300], name[64], aid[33], bid[33];
    unsigned port = unused_port(), i, files = 0;
    int afd, bfd, found = 0;
    pid_t a, b;
    DIR *d;
    struct dirent *e;
    CHECK(mkdtemp(dir));
    CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0 && snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0);
    CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0 && snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
    CHECK(snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0 && snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
    CHECK(snprintf(bstate, sizeof(bstate), "%s/b.state", dir) > 0 && snprintf(store, sizeof(store), "%s.discovery", bstate) > 0);
    CHECK(!mkdir(store, 0700));
    for (i = 0; i < 255; ++i) {
      CHECK(snprintf(name, sizeof(name), "Filler %u", i) > 0);
      store_record(store, i + 1, name, "198.51.100.9", round ? 8 * 86400.0 : 60.0 + i, 0);
    }
    store_record(store, 300, "Regular Relay", "198.51.100.10", 3000, 40);
    write_config(acfg,
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\ndiscovery_job_interval = 1\n[interfaces]\n"
                 "[[Public]]\ntype = BackboneInterface\nlisten_ip = 127.0.0.1\nport = %u\ndiscoverable = yes\n"
                 "discovery_name = Alpha Relay\ndiscovery_stamp_value = 8\nreachable_on = 198.51.100.4\n"
                 "announce_interval_seconds = 2\n", port);
    write_config(bcfg,
                 "[reticulum]\nenable_transport = No\nshare_instance = No\ndiscover_interfaces = yes\n"
                 "required_discovery_value = 8\n[interfaces]\n[[Up]]\ntype = TCPClientInterface\n"
                 "target_host = 127.0.0.1\ntarget_port = %u\nreconnect_wait = 1\n", port);
    a = start(exe, acfg, akey, aadmin, &afd);
    ready_line(afd, aid);
    b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
    ready_line(bfd, bid);
    for (i = 0; i < 150 && !found; ++i) { /* the store is read, not the daemon asked: listing makes room */
      struct timespec t = {0, 100000000};
      nanosleep(&t, NULL);
      found = store_holds(store, "Alpha Relay");
    }
    CHECK(found);
    CHECK(store_holds(store, "Regular Relay"));
    d = opendir(store);
    CHECK(d);
    while ((e = readdir(d)) != NULL)
      files += e->d_name[0] != '.';
    closedir(d);
    CHECK(files == (round ? 2u : 256u)); /* what went is gone from the store too */
    stop(b, bfd);
    stop(a, afd);
    remove_tree(dir);
  }
  puts("node full discovery table tests passed");
}
static unsigned status_count(const char *admin, const char *needle);
/* An announce cannot make the daemon connect to a service of its own machine, however the address is written. */
static void discovery_local(const char *exe) {
  static const char *const local[] = {"127.0.0.1", "127.0.0.2", "0.0.0.0", "0.1.2.3", "::1", "::", "::ffff:127.0.0.1",
                                      "localhost", "LocalHost.", "db.localhost", "0x7f.1", "::ffff:0.0.0.0"};
  char dir[] = "/tmp/rnc-node-lo-XXXXXX", cfg[256], key[256], admin[256], state[256], store[300], id[33], name[32];
  size_t i;
  int fd;
  pid_t p;
  struct timespec t = {1, 0};
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(state, sizeof(state), "%s/state", dir) > 0);
  CHECK(snprintf(store, sizeof(store), "%s.discovery", state) > 0 && !mkdir(store, 0700));
  for (i = 0; i < sizeof(local) / sizeof(*local); ++i) {
    CHECK(snprintf(name, sizeof(name), "Local %u", (unsigned)i) > 0);
    store_record(store, (unsigned)i + 1, name, local[i], 60, 0);
  }
  store_record(store, 50, "Elsewhere", "198.51.100.7", 60, 0);
  write_config(cfg, "[reticulum]\nenable_transport = No\nshare_instance = No\ndiscover_interfaces = yes\n"
                    "autoconnect_discovered_interfaces = 16\n[interfaces]\n[[Server]]\n"
                    "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", unused_port());
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  nanosleep(&t, NULL);
  CHECK(status_count(admin, "id=21472870") == 1); /* only the one elsewhere: ids from AUTOCONNECT_ID_BASE up */
  stop(p, fd);
  remove_tree(dir);
  puts("node discovery local address tests passed");
}
/* A name that only the resolver knows to be this machine: nothing connects to the service that listens here, and
 * something does when the operator allows it. Needs such a name ("ip6-localhost" in /etc/hosts on Debian). */
static void discovery_local_name(const char *exe) {
  static const char host[] = "ip6-localhost";
  char dir[] = "/tmp/rnc-node-ln-XXXXXX", cfg[256], key[256], admin[256], state[256], store[300], id[33];
  struct addrinfo hints = {0}, *found = NULL;
  struct sockaddr_in6 a = {0};
  socklen_t size = sizeof(a);
  int allowed, listener, fd, loopback = 0;
  pid_t p;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  if (!getaddrinfo(host, NULL, &hints, &found) && found)
    loopback = found->ai_family == AF_INET6 &&
               IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)(const void *)found->ai_addr)->sin6_addr);
  if (found)
    freeaddrinfo(found);
  listener = socket(AF_INET6, SOCK_STREAM, 0);
  a.sin6_family = AF_INET6;
  a.sin6_addr = in6addr_loopback;
  if (!loopback || listener < 0 || bind(listener, (struct sockaddr *)&a, sizeof(a))) {
    puts("skipped: ip6-localhost is not ::1 here");
    exit(77);
  }
  CHECK(!listen(listener, 4) && !getsockname(listener, (struct sockaddr *)&a, &size));
  store_port = ntohs(a.sin6_port);
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(state, sizeof(state), "%s/state", dir) > 0);
  CHECK(snprintf(store, sizeof(store), "%s.discovery", state) > 0 && !mkdir(store, 0700));
  store_record(store, 1, "By name", host, 60, 0);
  for (allowed = 0; allowed < 2; ++allowed) {
    struct pollfd wait = {listener, POLLIN, 0};
    char text[500];
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = No\nshare_instance = No\ndiscover_interfaces = yes\n"
                   "autoconnect_discovered_interfaces = 4\nautoconnect_allow_local = %s\n[interfaces]\n[[Server]]\n"
                   "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %%u\n", allowed ? "yes" : "no") > 0);
    write_config(cfg, text, unused_port());
    p = start_with_state(exe, cfg, key, admin, state, &fd);
    ready_line(fd, id);
    CHECK(poll(&wait, 1, allowed ? 10000 : 3000) == allowed);
    stop(p, fd);
  }
  close(listener);
  remove_tree(dir);
  puts("node discovery local name tests passed");
}
/* After a reload the daemon still knows its configured connections: with remote management on, it held on to the
 * settings of the reload itself, which are gone by then. */
static void discovery_reload(const char *exe) {
  char dir[] = "/tmp/rnc-node-rl-XXXXXX", acfg[256], akey[256], aadmin[256], bcfg[256], bkey[256], badmin[256], aid[33],
       bid[33];
  unsigned port = unused_port();
  int afd, bfd;
  pid_t a, b;
  struct timespec t = {2, 0};
  CHECK(mkdtemp(dir));
  CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0 && snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0);
  CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0 && snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
  CHECK(snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0 && snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
  write_config(acfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\ndiscovery_job_interval = 1\n[interfaces]\n"
               "[[Public]]\ntype = BackboneInterface\nlisten_ip = 127.0.0.1\nport = %u\ndiscoverable = yes\n"
               "discovery_name = Alpha Relay\ndiscovery_stamp_value = 8\nreachable_on = 127.0.0.1\n"
               "announce_interval_seconds = 2\n", port);
  write_config(bcfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\ndiscover_interfaces = yes\n"
               "required_discovery_value = 8\nautoconnect_discovered_interfaces = 2\n"
               "autoconnect_unverified_implementations = yes\nautoconnect_allow_local = yes\n"
               "enable_remote_management = yes\nremote_management_allowed = 00112233445566778899aabbccddeeff\n"
               "[interfaces]\n[[Up]]\ntype = TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port = %u\n"
               "reconnect_wait = 1\n", port);
  b = start(exe, bcfg, bkey, badmin, &bfd);
  ready_line(bfd, bid);
  CHECK(!kill(b, SIGHUP));
  nanosleep(&t, NULL);
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  CHECK(listed_within(badmin, "Alpha Relay", 30));
  nanosleep(&t, NULL);
  CHECK(status_count(badmin, "id=21472870") == 0); /* it is connected to it already */
  stop(b, bfd);
  stop(a, afd);
  remove_tree(dir);
  puts("node discovery reload tests passed");
}
/* Auto-connect: a bootstrap link brings the announce of a Backbone interface;
 * the daemon connects to it, drops the bootstrap link once enough auto-connected
 * interfaces are up, and falls back to bootstrap when they all go away. */
static unsigned status_count(const char *admin, const char *needle) {
  char reply[8192];
  const char *at;
  unsigned n = 0;
  admin_command(admin, "STATUS", reply, sizeof(reply));
  for (at = reply; (at = strstr(at, needle)) != NULL; at += strlen(needle))
    n++;
  return n;
}
/* Interfaces listed with an id below `limit`: the configured ones, as opposed
 * to those auto-connected (ids at and above AUTOCONNECT_ID_BASE) or accepted. */
static unsigned status_ids_below(const char *admin, unsigned long limit) {
  char reply[8192];
  const char *at;
  unsigned n = 0;
  admin_command(admin, "STATUS", reply, sizeof(reply));
  for (at = reply; (at = strstr(at, "interface id=")) != NULL; at += 13) {
    unsigned long id = strtoul(at + 13, NULL, 10);
    if (id < limit)
      n++;
  }
  return n;
}
static int configured_wait(const char *admin, unsigned long limit, unsigned want,
                           unsigned seconds) {
  unsigned waited;
  for (waited = 0; waited < seconds * 10; ++waited) {
    struct timespec t = {0, 100000000};
    if (status_ids_below(admin, limit) == want)
      return 1;
    nanosleep(&t, NULL);
  }
  return 0;
}
static int status_wait(const char *admin, const char *needle, unsigned want,
                       unsigned seconds) {
  unsigned waited;
  for (waited = 0; waited < seconds * 10; ++waited) {
    struct timespec t = {0, 100000000};
    if (status_count(admin, needle) == want)
      return 1;
    nanosleep(&t, NULL);
  }
  return 0;
}
static void discovery_autoconnect(const char *exe) {
  char dir[] = "/tmp/rnc-node-ac-XXXXXX", acfg[256], akey[256], aadmin[256],
       bcfg[256], bkey[256], badmin[256], aid[33], bid[33];
  unsigned bootstrap_port = unused_port(), public_port = unused_port();
  int afd, bfd;
  pid_t a, b;
  CHECK(bootstrap_port != public_port && mkdtemp(dir));
  CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0);
  CHECK(snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0);
  CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0);
  CHECK(snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
  CHECK(snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0);
  CHECK(snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
  write_config(bcfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\n"
               "discover_interfaces = yes\nrequired_discovery_value = 8\n"
               "autoconnect_discovered_interfaces = 1\n"
               "autoconnect_unverified_implementations = yes\n"
               "autoconnect_allow_local = yes\n"
               "autoconnect_monitor_seconds = 1\nautoconnect_detach_seconds = "
               "2\n[interfaces]\n[[Bootstrap]]\ntype = TCPClientInterface\n"
               "target_host = 127.0.0.1\ntarget_port = %u\nbootstrap_only = "
               "yes\nreconnect_wait = 1\n",
               bootstrap_port);
  /* as the reference: a node that is not a transport node is listed but never connected to, whatever else is allowed */
  write_config(acfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\n"
               "discovery_job_interval = 1\n[interfaces]\n[[Plain]]\ntype = "
               "TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
               "[[Public]]\ntype = BackboneInterface\nlisten_ip = 127.0.0.1\n"
               "port = %u\ndiscoverable = yes\ndiscovery_name = Gamma "
               "Backbone\ndiscovery_stamp_value = 8\nreachable_on = "
               "127.0.0.1\nannounce_interval_seconds = 2\n",
               bootstrap_port, public_port);
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  b = start(exe, bcfg, bkey, badmin, &bfd);
  ready_line(bfd, bid);
  CHECK(listed_within(badmin, "Gamma Backbone", 40));
  CHECK(!status_wait(badmin, "id=2147287040", 1, 6));
  CHECK(status_ids_below(badmin, 2147287040ul) == 1); /* and the bootstrap link stays */
  stop(b, bfd);
  stop(a, afd);
  write_config(acfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
               "discovery_job_interval = 1\n[interfaces]\n[[Plain]]\ntype = "
               "TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
               "[[Public]]\ntype = BackboneInterface\nlisten_ip = 127.0.0.1\n"
               "port = %u\ndiscoverable = yes\ndiscovery_name = Beta "
               "Backbone\ndiscovery_stamp_value = 8\nreachable_on = "
               "127.0.0.1\nannounce_interval_seconds = 2\n",
               bootstrap_port, public_port);
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  b = start(exe, bcfg, bkey, badmin, &bfd);
  ready_line(bfd, bid);
  /* auto-connected interface appears, bootstrap link goes: one TCP client */
  CHECK(status_wait(badmin, "id=2147287040 parent=0 kind=2 online=1", 1, 40));
  CHECK(configured_wait(badmin, 2147287040ul, 0, 10)); /* bootstrap link gone */
  /* the source disappears: the interface is detached, bootstrap returns */
  stop(a, afd);
  CHECK(status_wait(badmin, "id=2147287040", 0, 30));
  CHECK(configured_wait(badmin, 2147287040ul, 1, 30));
  stop(b, bfd);
  remove_tree(dir);
  puts("node discovery auto-connect tests passed");
}
/* The daemon's [logging] section sets the level and destination. */
static int file_contains(const char *path, const char *needle) {
  char buf[65536];
  FILE *f = fopen(path, "r");
  size_t n;
  if (!f)
    return 0;
  n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = 0;
  return strstr(buf, needle) != NULL;
}
static void logging_config(const char *exe) {
  char dir[] = "/tmp/rnc-node-log-XXXXXX", cfg[256], key[256], admin[256],
       logfile[256], id[33];
  unsigned port = unused_port(), pass, waited;
  int fd;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(logfile, sizeof(logfile), "%s/daemon.log", dir) > 0);
  for (pass = 0; pass < 2; ++pass) {
    int peer;
    (void)unlink(logfile);
    write_config(cfg,
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "instance_name = logtest\n[logging]\nloglevel = %u\n"
                 "logdestination = file\nlogfile = %s\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = %u\n",
                 pass ? 3u : 4u, logfile, port);
    p = start(exe, cfg, key, admin, &fd);
    ready_line(fd, id);
    peer = tcp_connect(port); /* an accepted connection is a new interface */
    for (waited = 0; waited < 30; ++waited) {
      struct timespec t = {0, 100000000};
      if (file_contains(logfile, "is up"))
        break;
      nanosleep(&t, NULL);
    }
    close(peer);
    {
      struct timespec t = {0, 300000000};
      nanosleep(&t, NULL);
    }
    stop(p, fd);
    if (pass == 0) {
      /* level 4 (info): the connection is logged, with the RNS-style prefix */
      CHECK(file_contains(logfile, "[Info]"));
      CHECK(file_contains(logfile, "is up"));
    } else
      /* level 3 (notice): info messages are not */
      CHECK(!file_contains(logfile, "is up"));
  }
  /* rnsd's -v and -q move the configured level; -s logs to the file beside the configuration and leaves the level */
  {
    static const struct {
      const char *option;
      unsigned level;
      int logs_info;
      int to_service_file;
    } cases[] = {{"-v", 3, 1, 0}, {"-q", 4, 0, 0}, {"-vv", 2, 1, 0}, {"-q", 5, 1, 0}, {"-s", 4, 1, 1}, {"-sv", 3, 0, 1}};
    size_t k;
    char service_log[300];
    CHECK(snprintf(service_log, sizeof(service_log), "%s/logfile", dir) > 0);
    for (k = 0; k < sizeof(cases) / sizeof(*cases); ++k) {
      int peer, out[2];
      pid_t child;
      const char *where = cases[k].to_service_file ? service_log : logfile;
      (void)unlink(logfile);
      (void)unlink(service_log);
      write_config(cfg,
                   "[reticulum]\nenable_transport = No\nshare_instance = No\ninstance_name = logtest\n"
                   "[logging]\nloglevel = %u\n%s%s%s[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                   "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                   cases[k].level, cases[k].to_service_file ? "" : "logdestination = file\nlogfile = ",
                   cases[k].to_service_file ? "" : logfile, cases[k].to_service_file ? "" : "\n", port);
      CHECK(!pipe(out));
      child = fork();
      CHECK(child >= 0);
      if (!child) {
        close(out[0]);
        CHECK(dup2(out[1], STDOUT_FILENO) >= 0);
        close(out[1]);
        execl(exe, exe, "--config", cfg, "--identity", key, "--admin", admin, cases[k].option, (char *)NULL);
        _exit(127);
      }
      close(out[1]);
      ready_line(out[0], id);
      peer = tcp_connect(port);
      for (waited = 0; waited < 30; ++waited) {
        struct timespec t = {0, 100000000};
        if (file_contains(where, "is up") || (!cases[k].logs_info && waited > 10))
          break;
        nanosleep(&t, NULL);
      }
      close(peer);
      {
        struct timespec t = {0, 300000000};
        nanosleep(&t, NULL);
      }
      stop(child, out[0]);
      CHECK(file_contains(where, "is up") == cases[k].logs_info);
      if (cases[k].to_service_file)
        CHECK(file_contains(service_log, "daemon: starting")); /* it did log there */
    }
  }
  /* an invalid level is a configuration error */
  write_config(cfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\n"
               "[logging]\nloglevel = 12\n[interfaces]\n[[TCP]]\ntype = "
               "TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = 0\n");
  CHECK(run_check(exe, cfg) != 0);
  remove_tree(dir);
  puts("node logging config tests passed");
}
static void shared(const char *exe, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-node-shared-XXXXXX", cfg[256], keypath[256],
       admin[256], storage[256], text[2048], identity[33];
  unsigned port = unused_port(), control = unused_port(), world;
  pid_t process;
  int fd, keyfd;
  uint8_t private_key[64], key[32];
  rnc_identity id;
  CHECK(port != control && mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(storage, sizeof(storage), "%s/storage", dir) > 0);
  CHECK(!mkdir(storage, 0700));
  CHECK(snprintf(keypath, sizeof(keypath), "%s/transport_identity", storage) >
        0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = "
                 "Yes\nshared_instance_type = tcp\nshared_instance_port = "
                 "%u\ninstance_control_port = %u\n[interfaces]\n[[External "
                 "TCP]]\ntype = TCPServerInterface\nlisten_ip = "
                 "127.0.0.1\nlisten_port = 0\n",
                 port, control) > 0);
  config_file(cfg, text);
  process = start(exe, cfg, keypath, admin, &fd);
  ready_line(fd, identity);
  world = admin_status(admin);
  CHECK(world);
  keyfd = open(keypath, O_RDONLY);
  CHECK(keyfd >= 0 && read(keyfd, private_key, 64) == 64);
  close(keyfd);
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK &&
        rnc_rpc_key(&id, key) == RNC_OK);
  rpc_client_test(control, key, 1);
  key[0] ^= 1;
  rpc_client_test(control, key, 0);
  shared_data_test(port, world);
  if (reference) {
    rns_status(python, reference, dir);
    rns_blackhole(python, reference, dir, admin);
  }
  stop(process, fd);
  remove_tree(dir);
  puts(reference ? "unmodified RNS shared-instance test passed"
                 : "native shared-instance tests passed");
}

/* ---- Live differential: the same scenario against the unmodified reference as a transport node and against
 * this daemon, with unmodified reference peers around it. Each node under test is a TCP server on a fixed port;
 * peers are reference processes (stdin commands, stdout lines). What the peers observe must agree. ---- */
static const char *live_peer =
    "import RNS, sys, time\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=0)\n"
    "t0 = time.time()\n"
    "ms = lambda: int((time.time() - t0) * 1000)\n"
    "d = RNS.Destination(RNS.Identity(), RNS.Destination.IN, RNS.Destination.SINGLE, 'reticulum_c', 'live')\n"
    "print('HASH', d.hexhash, flush=True)\n"
    "class H:\n"
    "    aspect_filter = None\n"
    "    def received_announce(self, destination_hash, announced_identity, app_data):\n"
    "        print('ANN', destination_hash.hex(), RNS.Transport.hops_to(destination_hash), ms(), flush=True)\n"
    "RNS.Transport.register_announce_handler(H())\n"
    "for line in sys.stdin:\n"
    "    p = line.split()\n"
    "    if p[0] == 'announce':\n"
    "        w = time.time()\n"
    "        while not all(i.online for i in RNS.Transport.interfaces) and time.time() - w < 10: time.sleep(0.05)\n"
    "        d.announce()\n"
    "        print('SENT', all(i.online for i in RNS.Transport.interfaces), flush=True)\n"
    "    elif p[0] == 'request':\n"
    "        h = bytes.fromhex(p[1]); s = time.time(); RNS.Transport.request_path(h)\n"
    "        while not RNS.Transport.has_path(h) and time.time() - s < 6: time.sleep(0.005)\n"
    "        print('PATH', p[1], RNS.Transport.hops_to(h) if RNS.Transport.has_path(h) else -1,\n"
    "              int((time.time() - s) * 1000), flush=True)\n"
    "    elif p[0] == 'quit':\n"
    "        break\n";
static const char *live_transport =
    "import RNS, sys\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=0)\n"
    "print('READY', flush=True)\n"
    "for line in sys.stdin:\n"
    "    if line.split()[0] == 'dump':\n"
    "        for h, e in list(RNS.Transport.path_table.items()):\n"
    "            print('TPATH', h.hex(), e[2], e[5].name, flush=True)\n"
    "        print('END', flush=True)\n"
    "    elif line.split()[0] == 'quit':\n"
    "        break\n";
typedef struct live_proc {
  pid_t pid;
  int in, out;
  char buf[16384];
  size_t used;
} live_proc;
static int ctl_run(const char *ctl, char *out, size_t size, ...);
static void live_spawn_argv(live_proc *p, const char *pythonpath, char *const argv[]) {
  int to[2], from[2];
  CHECK(!pipe(to) && !pipe(from));
  p->pid = fork();
  CHECK(p->pid >= 0);
  if (!p->pid) {
    CHECK(dup2(to[0], STDIN_FILENO) >= 0 && dup2(from[1], STDOUT_FILENO) >= 0 && dup2(from[1], STDERR_FILENO) >= 0);
    close(to[0]); close(to[1]); close(from[0]); close(from[1]);
    CHECK(!set_given_path(pythonpath));
    execv(argv[0], argv);
    _exit(127);
  }
  close(to[0]);
  close(from[1]);
  p->in = to[1];
  p->out = from[0];
  p->used = 0;
  p->buf[0] = 0;
}
static void live_spawn(live_proc *p, const char *python, const char *reference, const char *script, const char *dir) {
  char *argv[] = {(char *)python, "-c", (char *)script, (char *)dir, NULL};
  live_spawn_argv(p, reference, argv);
}
static void live_send(live_proc *p, const char *line) {
  signal(SIGPIPE, SIG_IGN);
  CHECK(write(p->in, line, strlen(line)) == (ssize_t)strlen(line));
}
/* the first buffered line that starts with `prefix` (consumed into `line`), waiting up to `ms` for it */
static int live_expect(live_proc *p, const char *prefix, unsigned ms, char *line, size_t size) {
  uint64_t end = now_ms() + ms;
  for (;;) {
    char *at = p->buf, *nl;
    while ((nl = strchr(at, '\n'))) {
      *nl = 0;
      if (!strncmp(at, prefix, strlen(prefix))) {
        CHECK(snprintf(line, size, "%s", at) < (int)size);
        memmove(p->buf, nl + 1, strlen(nl + 1) + 1);
        p->used = strlen(p->buf);
        return 1;
      }
      *nl = '\n';
      at = nl + 1;
    }
    {
      uint64_t now = now_ms();
      struct pollfd pf = {p->out, POLLIN, 0};
      if (now >= end)
        return 0;
      CHECK(poll(&pf, 1, (int)(end - now)) >= 0);
      if (pf.revents & POLLIN) {
        ssize_t n = read(p->out, p->buf + p->used, sizeof(p->buf) - 1 - p->used);
        if (n <= 0)
          return 0;
        p->used += (size_t)n;
        p->buf[p->used] = 0;
        CHECK(p->used < sizeof(p->buf) - 1);
      }
    }
  }
}
static void live_end(live_proc *p) {
  int status;
  (void)!write(p->in, "quit\n", 5);
  close(p->in);
  (void)kill(p->pid, SIGTERM);
  CHECK(reap(p->pid, &status) == p->pid);
  close(p->out);
}
static void live_sleep(unsigned ms) {
  struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&t, NULL);
}
/* a reference peer's configuration directory: transport off, no shared instance, one client to the node */
static void live_peer_config(char *dir, size_t size, const char *base, const char *name, unsigned port) {
  char path[600], text[600];
  CHECK(snprintf(dir, size, "%s/%s", base, name) < (int)size);
  CHECK(!mkdir(dir, 0700));
  CHECK(snprintf(path, sizeof(path), "%s/config", dir) < (int)sizeof(path));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n[[T]]\n"
                 "type = TCPClientInterface\nenabled = Yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n"
                 /* RNS 1.6 stamps every announce and path request it emits; at the default value the search
                  * takes seconds, longer than these scenarios wait, so the reference peers stamp cheaply */
                 "[stamps]\ndestination_value = 8\npr_value = 8\n", port) > 0);
  config_file(path, text);
}
typedef struct live_node {
  int reference;
  pid_t pid;
  int fd;
  live_proc ref;
  char admin[300];
} live_node;
/* the node under test: the reference as a transport node, or this daemon, listening on `port`; `extra` is added
 * to the TCPServerInterface section */
static void live_node_start(live_node *n, int reference, const char *exe, const char *python, const char *ref_dir,
                            const char *base, unsigned port, const char *extra) {
  char dir[400], cfg[500], key[500], text[1024], identity[33];
  memset(n, 0, sizeof(*n));
  n->reference = reference;
  CHECK(snprintf(dir, sizeof(dir), "%s/%s-%u", base, reference ? "ref-node" : "c-node", port) < (int)sizeof(dir));
  CHECK(!mkdir(dir, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) < (int)sizeof(cfg));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[Peers]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n%s", port,
                 extra ? extra : "") > 0);
  config_file(cfg, text);
  if (reference) {
    char line[256];
    live_spawn(&n->ref, python, ref_dir, live_transport, dir);
    CHECK(live_expect(&n->ref, "READY", 20000, line, sizeof(line)));
    return;
  }
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) < (int)sizeof(key));
  CHECK(snprintf(n->admin, sizeof(n->admin), "%s/admin", dir) < (int)sizeof(n->admin));
  n->pid = start(exe, cfg, key, n->admin, &n->fd);
  ready_line(n->fd, identity);
}
static void live_node_stop(live_node *n) {
  if (n->reference)
    live_end(&n->ref);
  else
    stop(n->pid, n->fd);
}
/* Scenario A: a path response from a known path. A peer announces; a second peer joins afterwards and asks for
 * the path; the node answers after PATH_REQUEST_GRACE. Returns the milliseconds the asker waited and its hops. */
static void live_path_response(int reference, const char *exe, const char *python, const char *ref_dir,
                               const char *base, long *wait_ms, long *hops) {
  unsigned port = unused_port();
  live_node node;
  live_proc announcer, asker;
  char dir[500], line[512], hash[40];
  live_node_start(&node, reference, exe, python, ref_dir, base, port, NULL);
  live_peer_config(dir, sizeof(dir), base, reference ? "a1" : "c1", port);
  live_spawn(&announcer, python, ref_dir, live_peer, dir);
  CHECK(live_expect(&announcer, "HASH", 20000, line, sizeof(line)));
  CHECK(snprintf(hash, sizeof(hash), "%s", line + 5) < (int)sizeof(hash));
  live_sleep(1500); /* connected */
  live_send(&announcer, "announce\n");
  live_sleep(2500); /* the node has learned the path and finished its own rebroadcasts */
  live_peer_config(dir, sizeof(dir), base, reference ? "a2" : "c2", port);
  live_spawn(&asker, python, ref_dir, live_peer, dir);
  CHECK(live_expect(&asker, "HASH", 20000, line, sizeof(line)));
  live_sleep(1500);
  CHECK(snprintf(line, sizeof(line), "request %s\n", hash) < (int)sizeof(line));
  live_send(&asker, line);
  CHECK(live_expect(&asker, "PATH", 10000, line, sizeof(line)));
  {
    char h[40];
    long w, hp;
    CHECK(sscanf(line, "PATH %39s %ld %ld", h, &hp, &w) == 3);
    *wait_ms = w;
    *hops = hp;
  }
  live_end(&asker);
  live_end(&announcer);
  live_node_stop(&node);
}
static void hex_of(const uint8_t *data, size_t size, char *out);
/* Scenario B: the hop limit. Announces are injected raw at a given hop count; a reference peer on the node says
 * which of them arrive and with how many hops. results[i] is -1 when announce i never arrived. */
#define LIVE_HOPS 9
static const unsigned live_hop_values[LIVE_HOPS] = {0, 100, 110, 120, 124, 125, 126, 127, 128};
static void live_hop_limit(int reference, const char *exe, const char *python, const char *ref_dir, const char *base,
                           long results[LIVE_HOPS], long learned[LIVE_HOPS]) {
  unsigned port = unused_port();
  live_node node;
  live_proc listener;
  char dir[500], line[512], hashes[LIVE_HOPS][33];
  int raw;
  size_t i;
  live_node_start(&node, reference, exe, python, ref_dir, base, port, NULL);
  live_peer_config(dir, sizeof(dir), base, reference ? "h1" : "h2", port);
  live_spawn(&listener, python, ref_dir, live_peer, dir);
  CHECK(live_expect(&listener, "HASH", 20000, line, sizeof(line)));
  live_sleep(2000);
  raw = tcp_connect(port);
  for (i = 0; i < LIVE_HOPS; ++i) {
    uint8_t key[64] = {0}, wire[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
    unsigned random = 100u + (unsigned)i;
    rnc_identity id;
    rnc_packet packet;
    size_t n, m;
    key[10] = (uint8_t)(1 + i); /* X25519 clamping would erase differences in the low bits of key[0] */
    key[40] = (uint8_t)(1 + i);
    CHECK(rnc_identity_from_private(&id, key) == RNC_OK &&
          rnc_announce_create(&id, "reticulum_c.live.hops", NULL, 0, (uint64_t)time(NULL), rng, &random, &packet) ==
              RNC_OK);
    packet.hops = 0; /* the encoder refuses 128 and over, so the wire byte is set below */
    hex_of(packet.destination, 16, hashes[i]);
    CHECK(rnc_packet_encode(&packet, wire, sizeof(wire), &n) == RNC_OK);
    wire[1] = (uint8_t)live_hop_values[i];
    CHECK(rnc_host_frame_encode(RNC_HOST_HDLC, 0, wire, n, framed, sizeof(framed), &m) == RNC_OK);
    CHECK(write(raw, framed, m) == (ssize_t)m);
    live_sleep(900); /* slower than a new interface's ingress-control burst frequency */
    results[i] = -1;
  }
  /* collect what arrived, over the rebroadcast window */
  {
    uint64_t end = now_ms() + 6000;
    while (now_ms() < end) {
      char got[40];
      long hp, at;
      if (!live_expect(&listener, "ANN", 300, line, sizeof(line)))
        continue;
      CHECK(sscanf(line, "ANN %39s %ld %ld", got, &hp, &at) == 3);
      if (getenv("LIVE_DEBUG")) fprintf(stderr, "  %s\n", line);
      for (i = 0; i < LIVE_HOPS; ++i)
        if (!strcmp(got, hashes[i]))
          results[i] = hp;
    }
  }
  /* the node's own path table: which announces it learned a path for, and at how many hops */
  for (i = 0; i < LIVE_HOPS; ++i)
    learned[i] = -1;
  if (reference) {
    live_send(&node.ref, "dump\n");
    for (;;) {
      char got[40], iface[64];
      long hp;
      if (!live_expect(&node.ref, "", 3000, line, sizeof(line)) || !strncmp(line, "END", 3))
        break;
      if (strncmp(line, "TPATH ", 6))
        continue;
      CHECK(sscanf(line, "TPATH %39s %ld %63s", got, &hp, iface) >= 2);
      for (i = 0; i < LIVE_HOPS; ++i)
        if (!strcmp(got, hashes[i]))
          learned[i] = hp;
    }
  } else {
    char reply[8192];
    admin_command(node.admin, "ROUTES", reply, sizeof(reply));
    for (i = 0; i < LIVE_HOPS; ++i) {
      char needle[64], *at;
      CHECK(snprintf(needle, sizeof(needle), "destination=%s ", hashes[i]) > 0);
      at = strstr(reply, needle);
      if (at && (at = strstr(at, "hops=")))
        learned[i] = strtol(at + 5, NULL, 10);
    }
  }
  close(raw);
  live_end(&listener);
  live_node_stop(&node);
}
/* Scenario C: announce propagation between interface modes. The node has one interface per entry of `modes`
 * (each with a reference peer on it); every peer announces once; heard[i][j] says whether peer j heard peer i's
 * announce. `extras[i]` adds config lines to interface i. */
#define LIVE_IF_MAX 8
static void live_mode_matrix(int reference, const char *exe, const char *python, const char *ref_dir, const char *base,
                             size_t n, const char *const *modes, const char *const *extras,
                             int heard[LIVE_IF_MAX][LIVE_IF_MAX]) {
  unsigned ports[LIVE_IF_MAX];
  live_node node;
  live_proc peers[LIVE_IF_MAX];
  char hashes[LIVE_IF_MAX][40], extra[4096], dir[500], line[512], name[16];
  size_t i, j, used = 0;
  static unsigned serial;
  CHECK(n <= LIVE_IF_MAX);
  for (i = 0; i < n; ++i)
    ports[i] = unused_port();
  /* interface 0 is the node's first section; the rest follow in `extra` */
  extra[0] = 0;
  used += (size_t)snprintf(extra + used, sizeof(extra) - used, "mode = %s\n%s", modes[0], extras[0] ? extras[0] : "");
  for (i = 1; i < n; ++i) {
    int w = snprintf(extra + used, sizeof(extra) - used,
                     "[[If%zu]]\ntype = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
                     "mode = %s\n%s",
                     i, ports[i], modes[i], extras[i] ? extras[i] : "");
    CHECK(w > 0 && (size_t)w < sizeof(extra) - used);
    used += (size_t)w;
  }
  if (!reference && getenv("LIVE_LOG")) /* the node's own log, for finding out why a cell differs */
    used += (size_t)snprintf(extra + used, sizeof(extra) - used, "[logging]\nloglevel = %s\n", getenv("LIVE_LOG"));
  live_node_start(&node, reference, exe, python, ref_dir, base, ports[0], extra);
  ++serial;
  for (i = 0; i < n; ++i) {
    CHECK(snprintf(name, sizeof(name), "m%u-%zu", serial, i) > 0);
    live_peer_config(dir, sizeof(dir), base, name, ports[i]);
    live_spawn(&peers[i], python, ref_dir, live_peer, dir);
    CHECK(live_expect(&peers[i], "HASH", 20000, line, sizeof(line)));
    CHECK(snprintf(hashes[i], sizeof(hashes[i]), "%s", line + 5) < (int)sizeof(hashes[i]));
  }
  live_sleep(3000);
  for (i = 0; i < n; ++i) {
    live_send(&peers[i], "announce\n");
    live_sleep(2500); /* far enough apart that no peer's ingress control sees a burst */
  }
  for (i = 0; i < n; ++i)
    for (j = 0; j < n; ++j)
      heard[i][j] = 0;
  live_sleep(4000);
  for (j = 0; j < n; ++j)
    while (live_expect(&peers[j], "ANN", 50, line, sizeof(line))) {
      char got[40];
      long hp, at;
      CHECK(sscanf(line, "ANN %39s %ld %ld", got, &hp, &at) == 3);
      for (i = 0; i < n; ++i)
        if (!strcmp(got, hashes[i]) && i != j)
          heard[i][j] = (int)(at > 0 ? at : 1);
    }
  for (i = 0; i < n; ++i)
    live_end(&peers[i]);
  live_node_stop(&node);
}
static void live_modes(const char *exe, const char *reference, const char *python, const char *base, const char *title,
                       size_t n, const char *const *modes, const char *const *extras) {
  int ref[LIVE_IF_MAX][LIVE_IF_MAX], here[LIVE_IF_MAX][LIVE_IF_MAX];
  size_t i, j;
  live_mode_matrix(1, exe, python, reference, base, n, modes, extras, ref);
  live_mode_matrix(0, exe, python, reference, base, n, modes, extras, here);
  if (getenv("LIVE_REPEAT")) { /* run both again and show them, to see which cells depend on timing */
    int ref2[LIVE_IF_MAX][LIVE_IF_MAX], here2[LIVE_IF_MAX][LIVE_IF_MAX];
    live_mode_matrix(1, exe, python, reference, base, n, modes, extras, ref2);
    live_mode_matrix(0, exe, python, reference, base, n, modes, extras, here2);
    for (i = 0; i < n; ++i) {
      fprintf(stderr, "  %-12s", modes[i]);
      for (j = 0; j < n; ++j)
        fprintf(stderr, " %c%c", i == j ? '.' : ref[i][j] ? 'Y' : 'n', i == j ? ' ' : ref2[i][j] ? 'Y' : 'n');
      fprintf(stderr, "  |");
      for (j = 0; j < n; ++j)
        fprintf(stderr, " %c%c", i == j ? '.' : here[i][j] ? 'Y' : 'n', i == j ? ' ' : here2[i][j] ? 'Y' : 'n');
      fprintf(stderr, "\n");
    }
  }
  fprintf(stderr, "%s: rows announce, columns hear (reference | here)\n", title);
  for (i = 0; i < n; ++i) {
    fprintf(stderr, "  %-10s", modes[i]);
    for (j = 0; j < n; ++j) {
      if (getenv("LIVE_TIMES"))
        fprintf(stderr, " %5d", ref[i][j]);
      else
        fprintf(stderr, " %c", i == j ? '.' : ref[i][j] ? 'Y' : 'n');
    }
    fprintf(stderr, "  |");
    for (j = 0; j < n; ++j) {
      if (getenv("LIVE_TIMES"))
        fprintf(stderr, " %5d", here[i][j]);
      else
        fprintf(stderr, " %c", i == j ? '.' : here[i][j] ? 'Y' : 'n');
    }
    fprintf(stderr, "\n");
  }
  for (i = 0; i < n; ++i)
    for (j = 0; j < n; ++j)
      CHECK(!ref[i][j] == !here[i][j]);
}
/* Scenario D: gravity. Two interfaces, X at gravity 0 and Y at gravity 5. The same announce arrives on both, once
 * X first and once Y first; the path must end up on Y either way (the later copy on a higher gravity takes the
 * path over; a later copy on a lower one does not). learned[k] is 'X', 'Y' or '?' for case k. */
static void live_gravity(int reference, const char *exe, const char *python, const char *ref_dir, const char *base,
                         char learned[2]) {
  unsigned px = unused_port(), py = unused_port();
  live_node node;
  char extra[1024], line[512], hashes[2][33];
  int rx, ry, order, k;
  CHECK(snprintf(extra, sizeof(extra),
                 "gravity = 0\n[[Y]]\ntype = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\n"
                 "listen_port = %u\ngravity = 5\n", py) > 0);
  live_node_start(&node, reference, exe, python, ref_dir, base, px, extra);
  live_sleep(1500);
  rx = tcp_connect(px);
  ry = tcp_connect(py);
  live_sleep(500);
  for (k = 0; k < 2; ++k) {
    uint8_t key[64] = {0}, wire[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
    unsigned random = 200u + (unsigned)k;
    rnc_identity id;
    rnc_packet packet;
    size_t n, m;
    int first = k ? ry : rx, second = k ? rx : ry;
    key[10] = (uint8_t)(0x21 + k);
    key[40] = (uint8_t)(0x21 + k);
    CHECK(rnc_identity_from_private(&id, key) == RNC_OK &&
          rnc_announce_create(&id, "reticulum_c.live.gravity", NULL, 0, (uint64_t)time(NULL), rng, &random,
                              &packet) == RNC_OK);
    hex_of(packet.destination, 16, hashes[k]);
    CHECK(rnc_packet_encode(&packet, wire, sizeof(wire), &n) == RNC_OK &&
          rnc_host_frame_encode(RNC_HOST_HDLC, 0, wire, n, framed, sizeof(framed), &m) == RNC_OK);
    CHECK(write(first, framed, m) == (ssize_t)m);
    live_sleep(1500);
    CHECK(write(second, framed, m) == (ssize_t)m); /* the very same announce, heard again on the other interface */
    live_sleep(1500);
  }
  (void)order;
  learned[0] = learned[1] = '?';
  if (reference) {
    live_send(&node.ref, "dump\n");
    for (;;) {
      char got[40], iface[128];
      long hp;
      if (!live_expect(&node.ref, "", 3000, line, sizeof(line)) || !strncmp(line, "END", 3))
        break;
      if (strncmp(line, "TPATH ", 6))
        continue;
      CHECK(sscanf(line, "TPATH %39s %ld %127[^\n]", got, &hp, iface) == 3);
      for (k = 0; k < 2; ++k)
        if (!strcmp(got, hashes[k]))
          learned[k] = strstr(iface, "Client on Y") ? 'Y' : strstr(iface, "Client on Peers") ? 'X' : '?';
    }
  } else {
    char reply[8192];
    admin_command(node.admin, "ROUTES", reply, sizeof(reply));
    for (k = 0; k < 2; ++k) {
      char needle[64], *at;
      CHECK(snprintf(needle, sizeof(needle), "destination=%s interface=", hashes[k]) > 0);
      at = strstr(reply, needle);
      if (at) /* children are numbered in accept order: X was connected first */
        learned[k] = strtoul(at + strlen(needle), NULL, 10) == 0x80000000u ? 'X' : 'Y';
    }
  }
  close(rx);
  close(ry);
  live_node_stop(&node);
}
static void live_reference(const char *exe, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-live-XXXXXX";
  long ref_wait, ref_hops, c_wait, c_hops, ref_hop[LIVE_HOPS], c_hop[LIVE_HOPS], ref_path[LIVE_HOPS], c_path[LIVE_HOPS];
  size_t i;
  CHECK(mkdtemp(base));
  live_path_response(1, exe, python, reference, base, &ref_wait, &ref_hops);
  live_path_response(0, exe, python, reference, base, &c_wait, &c_hops);
  fprintf(stderr, "path response: reference %ld ms %ld hops, this daemon %ld ms %ld hops\n", ref_wait, ref_hops,
          c_wait, c_hops);
  CHECK(ref_hops == c_hops && ref_hops > 0);
  /* PATH_REQUEST_GRACE is 0.4 s; both must sit in the same window, and well clear of an immediate answer */
  /* The reference only sweeps its announce table once a second, so its answer comes between 0.4 s and about
   * 1.3 s after the request; this daemon answers at the grace itself. */
  CHECK(ref_wait >= 350 && ref_wait <= 1500);
  CHECK(c_wait >= 350 && c_wait <= 800);
  live_hop_limit(1, exe, python, reference, base, ref_hop, ref_path);
  live_hop_limit(0, exe, python, reference, base, c_hop, c_path);
  for (i = 0; i < LIVE_HOPS; ++i) {
    fprintf(stderr,
            "announce injected at %u hops: forwarded as %ld (reference) / %ld (here); path learned at %ld / %ld\n",
            live_hop_values[i], ref_hop[i], c_hop[i], ref_path[i], c_path[i]);
    CHECK(ref_hop[i] == c_hop[i] && ref_path[i] == c_path[i]);
  }
  {
    const char *plain[] = {"full", "access_point", "roaming", "boundary", "internal", "gateway"};
    const char *none[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    const char *flags[] = {"announces_from_internal = No\n", NULL, NULL, "announces_to_internal = Yes\n", NULL, NULL};
    const char *mixed[] = {"internal", "full", "boundary", "internal", "roaming", "gateway"};
    live_modes(exe, reference, python, base, "interface modes", 6, plain, none);
    live_modes(exe, reference, python, base, "internal-mode flags", 6, mixed, flags);
  }
  {
    char ref_g[2], here_g[2];
    live_gravity(1, exe, python, reference, base, ref_g);
    live_gravity(0, exe, python, reference, base, here_g);
    fprintf(stderr, "gravity, announce first on X then Y / first on Y then X: reference path on %c %c, here %c %c\n",
            ref_g[0], ref_g[1], here_g[0], here_g[1]);
    CHECK(ref_g[0] == here_g[0] && ref_g[1] == here_g[1] && ref_g[0] != '?' && ref_g[1] != '?');
  }
  remove_tree(base);
  puts("live reference-node comparison passed");
}
/* ---- rnstatus -d / -D: records in the reference's discovery store, listed by ctl and by the reference ---- */
typedef struct disc_spec {
  const char *name, *type, *transport_id, *network_id, *config_entry, *reachable_on, *impl_name, *version, *lxmf,
      *modulation;
  int transport, hops, value, has_location, has_height, port, sf, cr;
  double latitude, longitude, height;
  long long frequency, bandwidth;
  double heard_ago, found_ago;
  const char *netkey;
} disc_spec;
static void disc_write(const char *store, const disc_spec *d, unsigned serial) {
  uint8_t buf[4096];
  rnc_rpc_writer w;
  size_t size, entries;
  char path[600], hash[65];
  double now = (double)time(NULL);
  FILE *f;
  rnc_rpc_writer_init(&w, buf, sizeof(buf));
  entries = 13 + (d->impl_name ? 2 : 0) + (d->reachable_on ? 1 : 0) + (d->port ? 1 : 0) + (d->lxmf ? 1 : 0) +
            (d->frequency ? 2 : 0) + (d->sf ? 2 : 0) + (d->modulation ? 1 : 0) + (d->netkey ? 1 : 0);
  CHECK(rnc_rpc_write_map(&w, entries) == RNC_OK);
#define K(name) CHECK(rnc_rpc_write_string(&w, name) == RNC_OK)
#define STR(name, v) do { K(name); CHECK(rnc_rpc_write_string(&w, v) == RNC_OK); } while (0)
#define UINT(name, v) do { K(name); CHECK(rnc_rpc_write_uint(&w, (uint64_t)(v)) == RNC_OK); } while (0)
  STR("name", d->name);
  STR("type", d->type);
  K("transport"); CHECK(rnc_rpc_write_bool(&w, d->transport) == RNC_OK);
  UINT("hops", d->hops);
  UINT("value", d->value);
  STR("transport_id", d->transport_id);
  STR("network_id", d->network_id);
  K("discovered"); CHECK(rnc_rpc_write_real(&w, now - d->found_ago) == RNC_OK);
  K("last_heard"); CHECK(rnc_rpc_write_real(&w, now - d->heard_ago) == RNC_OK);
  K("latitude"); CHECK((d->has_location ? rnc_rpc_write_real(&w, d->latitude) : rnc_rpc_write_nil(&w)) == RNC_OK);
  K("longitude"); CHECK((d->has_location ? rnc_rpc_write_real(&w, d->longitude) : rnc_rpc_write_nil(&w)) == RNC_OK);
  K("height"); CHECK((d->has_height ? rnc_rpc_write_real(&w, d->height) : rnc_rpc_write_nil(&w)) == RNC_OK);
  STR("config_entry", d->config_entry ? d->config_entry : "");
  if (d->impl_name) {
    STR("impl_name", d->impl_name);
    STR("version", d->version);
  }
  if (d->reachable_on) STR("reachable_on", d->reachable_on);
  if (d->port) UINT("port", d->port);
  if (d->lxmf) STR("operator_lxmf_address", d->lxmf);
  if (d->frequency) {
    UINT("frequency", d->frequency);
    UINT("bandwidth", d->bandwidth);
  }
  if (d->sf) {
    UINT("sf", d->sf);
    UINT("cr", d->cr);
  }
  if (d->modulation) STR("modulation", d->modulation);
  if (d->netkey) STR("ifac_netkey", d->netkey);
#undef UINT
#undef STR
#undef K
  CHECK(rnc_rpc_writer_finish(&w, &size) == RNC_OK);
  CHECK(snprintf(hash, sizeof(hash), "%02x%062u", (unsigned)(serial & 0xff), serial) > 0);
  CHECK(snprintf(path, sizeof(path), "%s/%s", store, hash) < (int)sizeof(path));
  f = fopen(path, "wb");
  CHECK(f && fwrite(buf, 1, size, f) == size && !fclose(f));
}
/* five records: a backbone with every field, an RNode of unknown stack, a stale one, an I2P one, and one of a type
 * that is not discoverable (never listed) */
/* ages are chosen so that RNS.prettytime's two-unit form never shows seconds, and the reference, which runs a second
 * or two after ctl, prints the same text */
static void disc_fill(const char *store) {
  static const char tid1[] = "11111111111111111111111111111111", nid1[] = "22222222222222222222222222222222",
                    tid2[] = "33333333333333333333333333333333";
  disc_spec recs[5];
  size_t i;
  memset(recs, 0, sizeof(recs));
  recs[0] = (disc_spec){"Backbone  Alpha  ", "BackboneInterface", tid1, nid1,
                        "[[Backbone Alpha]]\n  type = BackboneInterface\n  enabled = yes\n  remote = host.example\n"
                        "  target_port = 4242",
                        "host.example", "Reticulum", "1.5.5", "aabbccddeeff00112233445566778899", NULL,
                        1, 2, 16, 1, 1, 4242, 0, 0, 59.3293, 18.0686, 12.5, 0, 0, 8130, 444030};
  recs[1] = (disc_spec){"LoRa Hill North", "RNodeInterface", tid2, tid2, "[[LoRa Hill North]]\n  type = RNodeInterface",
                        NULL, NULL, NULL, NULL, NULL, 0, 1, 20, 0, 0, 0, 8, 5, 0, 0, 0, 868000000, 125000, 100000, 174630};
  recs[2] = (disc_spec){"Old Server", "TCPServerInterface", tid1, nid1, "[[Old Server]]\n  type = TCPServerInterface",
                        "192.0.2.7", "Reticulum", "1.4.0", NULL, NULL, 1, 3, 12, 1, 1, 4965, 0, 0, -33.8688, 151.2093, 0,
                        0, 0, 347430, 520230};
  recs[3] = (disc_spec){"An Extremely Long Interface Name That Goes On", "I2PInterface", tid2, nid1,
                        "[[Long]]\n  type = I2PInterface", "abcdefghijklmnop.b32.i2p", "SomeStackWithALongName", "0.9.12", NULL, NULL,
                        0, 4, 24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5430, 12630};
  recs[4] = (disc_spec){"Not Discoverable", "FooInterface", tid1, nid1, "x", NULL, "Reticulum", "1.5.5", NULL, NULL, 1, 1,
                        10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 60, 60};
  for (i = 0; i < 5; ++i)
    disc_write(store, &recs[i], (unsigned)i + 1u);
}
/* run argv with PYTHONPATH set when given, capturing its standard output */
static void capture_run(char *const argv[], const char *pythonpath, char *out, size_t cap) {
  int pipefd[2], status;
  pid_t child;
  size_t got = 0;
  ssize_t n;
  CHECK(!pipe(pipefd));
  child = fork();
  CHECK(child >= 0);
  if (!child) {
    int null = open("/dev/null", O_WRONLY);
    close(pipefd[0]);
    CHECK(null >= 0 && dup2(pipefd[1], STDOUT_FILENO) >= 0 && dup2(null, STDERR_FILENO) >= 0);
    close(pipefd[1]);
    if (pythonpath)
      CHECK(!set_given_path(pythonpath));
    execv(argv[0], argv);
    _exit(127);
  }
  close(pipefd[1]);
  while ((n = read(pipefd[0], out + got, cap - 1 - got)) > 0)
    got += (size_t)n;
  out[got] = 0;
  close(pipefd[0]);
  CHECK(reap(child, &status) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}
static void status_discovered(const char *ctl, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-disc-XXXXXX", store[400], cfg[400], mine[16384], theirs[16384];
  static const char *const variants[][5] = {{"-d", NULL},
                                            {"-D", NULL},
                                            {"-d", "--show-unknown", NULL},
                                            {"-D", "--show-stale", "--show-unknown", NULL},
                                            {"-d", "lora", "--show-unknown", NULL},
                                            {"-d", "--show-stale", "--show-unknown", NULL}};
  size_t v, q;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  config_file(cfg, "[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n");
  CHECK(snprintf(store, sizeof(store), "%s/storage", dir) > 0);
  CHECK(!mkdir(store, 0700));
  CHECK(snprintf(store, sizeof(store), "%s/storage/discovery", dir) > 0);
  CHECK(!mkdir(store, 0700));
  CHECK(snprintf(store, sizeof(store), "%s/storage/discovery/interfaces", dir) > 0);
  CHECK(!mkdir(store, 0700));
  disc_fill(store);
  for (v = 0; v < sizeof(variants) / sizeof(*variants); ++v) {
    char *argv[16];
    size_t n = 0;
    argv[n++] = (char *)ctl;
    argv[n++] = "status";
    for (q = 0; variants[v][q]; ++q)
      argv[n++] = (char *)variants[v][q];
    argv[n++] = "--config";
    argv[n++] = dir;
    argv[n] = NULL;
    capture_run(argv, NULL, mine, sizeof(mine));
    if (!v) { /* the default table: the available backbone and I2P entries, not the unknown RNode or the stale one */
      CHECK(strstr(mine, "Name") && strstr(mine, "Backbone Alpha") && strstr(mine, "Reticulum 1.5.5") &&
            strstr(mine, "59.3293, 18.0686") && !strstr(mine, "LoRa Hill") && !strstr(mine, "Old Server") &&
            !strstr(mine, "Not Discoverable"));
    }
    if (v == 1) { /* details of the same entries */
      CHECK(strstr(mine, "Network   ID : 22222222222222222222222222222222") &&
            strstr(mine, "Transport ID : 11111111111111111111111111111111") &&
            strstr(mine, "LXMF address : aabbccddeeff00112233445566778899") && strstr(mine, "Distance     : 2 hops") &&
            strstr(mine, "Port         : 4242") && strstr(mine, "Configuration Entry:\n  [[Backbone Alpha]]"));
    }
    if (reference) {
      char *rv[16];
      n = 0;
      rv[n++] = (char *)python;
      rv[n++] = "-m";
      rv[n++] = "RNS.Utilities.rnstatus";
      rv[n++] = "--config";
      rv[n++] = dir;
      for (q = 0; variants[v][q]; ++q)
        rv[n++] = (char *)variants[v][q];
      rv[n] = NULL;
      capture_run(rv, reference, theirs, sizeof(theirs));
      if (strcmp(mine, theirs)) {
        fprintf(stderr, "variant %zu differs\n--- ctl\n%s\n--- reference\n%s\n", v, mine, theirs);
        CHECK(0);
      }
    }
  }
  if (!reference) {
    /* records another program stored, of an announce that adds its own interface to the entry to paste, and of one
     * with escape sequences; the entry of a record with neither is shown next to them */
    static const char id1[] = "44444444444444444444444444444444", id2[] = "55555555555555555555555555555555";
    disc_spec evil = {"Nice Node", "BackboneInterface", id1, id1,
                      "[[Nice Node]]\n  type = BackboneInterface\n  enabled = yes\n  passphrase = x\n[[P]]\n"
                      "  type = PipeInterface\n  command = touch /tmp/owned",
                      "host.example", "Reticulum", "1.5.5", NULL, NULL, 1, 2, 16, 0, 0, 4242, 0, 0, 0, 0, 0, 0, 0, 60, 60,
                      "x\n[[P]]\n  type = PipeInterface\n  command = touch /tmp/owned"};
    disc_spec noisy = {"Loud\x1b[2J Node", "KISSInterface", id2, id2, "[[Loud]]\n  # Modulation: \x1b]0;t\x07",
                       "loud.example", "Ret\x1b[1m", "1.5.5", NULL, "AFSK\x1b[2J", 1, 2, 16, 0, 0, 4242, 0, 0, 0, 0, 0, 0,
                       0, 60, 60, NULL};
    char *list_args[] = {(char *)ctl, "status", "-d", "--config", dir, NULL};
    char *detail_args[] = {(char *)ctl, "status", "-D", "--config", dir, NULL};
    disc_write(store, &evil, 20);
    disc_write(store, &noisy, 21);
    capture_run(list_args, NULL, mine, sizeof(mine));
    CHECK(strstr(mine, "Nice Node") && strstr(mine, "Loud") && !strchr(mine, 0x1b));
    capture_run(detail_args, NULL, mine, sizeof(mine));
    CHECK(strstr(mine, "Nice Node") && strstr(mine, "AFSK") && !strchr(mine, 0x1b) && !strchr(mine, 0x07));
    CHECK(!strstr(mine, "PipeInterface") && !strstr(mine, "touch"));
    CHECK(strstr(mine, "Configuration Entry:\n  [[Backbone Alpha]]\n  ") && strstr(mine, "not shown"));
  }
  remove_tree(dir);
  puts(reference ? "rnstatus -d / -D match the reference" : "rnstatus -d / -D tests passed");
}
/* Echo: this example client against the reference's Echo.py server, and the reference's Echo.py client against
 * this example server, over a daemon that joins them. */
static pid_t spawn_cp(const char *cp, int *out, char *const *args);
static void read_until(int fd, const char *needle, char *buf, size_t size, unsigned seconds);
static int run_cp(const char *cp, char *out, size_t size, char *const *args);
static void stop_cp(pid_t pid, int fd);
static int live_find(live_proc *p, const char *needle, unsigned ms, char *line, size_t size) {
  uint64_t end = now_ms() + ms;
  while (now_ms() < end) {
    if (live_expect(p, "", 200, line, size) && strstr(line, needle))
      return 1;
  }
  return 0;
}
static void echo_reference(const char *exe, const char *echo, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-echo-XXXXXX", cfg[400], key[400], admin[400], text[1024], identity[33], id_file[400],
       id_file2[400], connect[64], dir[500], line[2048], script[500], out[8192], hash[40];
  unsigned port = unused_port();
  pid_t daemon;
  int dfd;
  live_proc ref;
  const char *at;
  char announcer[4096];
  CHECK(mkdtemp(base));
  { /* the reference peers announce: with cheap stamps, as set_announcer_path gives them */
    const char *old = getenv("PYTHONPATH");
    CHECK(snprintf(announcer, sizeof(announcer), "%s%s%s", reference, old && *old ? ":" : "", old ? old : "") <
          (int)sizeof(announcer));
  }
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", base) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", base) > 0);
  CHECK(snprintf(id_file, sizeof(id_file), "%s/echo_id", base) > 0);
  CHECK(snprintf(id_file2, sizeof(id_file2), "%s/echo_id2", base) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(script, sizeof(script), "%s/Examples/Echo.py", reference) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  /* this client, the reference server */
  {
    char *argv[] = {(char *)python, script, "-s", "--config", dir, NULL};
    char *client[] = {(char *)echo, "--connect", connect, "--identity", id_file, "--count", "3", "client", hash, NULL};
    live_peer_config(dir, sizeof(dir), base, "refserver", port);
    live_spawn_argv(&ref, announcer, argv);
    CHECK(live_find(&ref, "Echo server <", 30000, line, sizeof(line)));
    at = strstr(line, "Echo server <");
    CHECK(sscanf(at, "Echo server <%32[0-9a-f]>", hash) == 1);
    live_send(&ref, "\n"); /* the reference server announces on Enter */
    live_sleep(2000);
    memset(out, 0, sizeof(out));
    CHECK(run_cp(echo, out, sizeof(out), client) == 0);
    CHECK(strstr(out, "Valid reply received from") && strstr(out, hash) && strstr(out, "round-trip time is"));
    live_end(&ref);
  }
  /* the reference client, this server */
  {
    int sfd;
    pid_t server;
    char *serve[] = {(char *)echo, "--connect", connect, "--identity", id_file2, "server", NULL};
    server = spawn_cp(echo, &sfd, serve);
    memset(line, 0, sizeof(line));
    read_until(sfd, "Echo server <", line, sizeof(line), 10);
    read_until(sfd, ">", line, sizeof(line), 10);
    at = strstr(line, "Echo server <");
    CHECK(at && sscanf(at, "Echo server <%32[0-9a-f]>", hash) == 1);
    {
      char *argv[] = {(char *)python, script, "--config", dir, "-t", "10", hash, NULL};
      uint64_t end = now_ms() + 40000;
      int replied = 0;
      live_peer_config(dir, sizeof(dir), base, "refclient", port);
      live_spawn_argv(&ref, announcer, argv);
      live_sleep(4000);
      while (now_ms() < end && !replied) {
        live_send(&ref, "\n"); /* Enter: request the path, then send once it is known */
        replied = live_find(&ref, "Valid reply received from", 3000, line, sizeof(line));
      }
      CHECK(replied);
      live_end(&ref);
    }
    memset(line, 0, sizeof(line));
    read_until(sfd, "proof sent", line, sizeof(line), 10);
    CHECK(strstr(line, "Received packet from echo client, proof sent"));
    stop_cp(server, sfd);
  }
  stop(daemon, dfd);
  remove_tree(base);
  puts("echo example matches the reference");
}
/* rnid -a: a reference peer on the instance's other interface hears the announce, with the destination rnid printed. */
static int ctl_run(const char *ctl, char *out, size_t size, ...);
static void rnid_announce_reference(const char *exe, const char *ctl, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-rnida-XXXXXX", cfg[400], key[400], admin[400], text[1024], identity[33], idfile[400],
       dir[500], line[1024], out[4096], dest[40], data_arg[16];
  unsigned data = unused_port(), control = unused_port(), world = unused_port();
  pid_t daemon;
  int dfd;
  live_proc peer;
  char *at;
  CHECK(mkdtemp(base));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", base) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", base) > 0);
  CHECK(snprintf(idfile, sizeof(idfile), "%s/announcer.id", base) > 0);
  CHECK(snprintf(data_arg, sizeof(data_arg), "%u", data) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\n[interfaces]\n[[World]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                 data, control, world) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  live_peer_config(dir, sizeof(dir), base, "listener", world);
  live_spawn(&peer, python, reference, live_peer, dir);
  CHECK(live_expect(&peer, "HASH", 20000, line, sizeof(line)));
  live_sleep(2500);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", idfile, NULL) == 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-a", "example.rnid.interop", "--data-port", data_arg, NULL) == 0);
  at = strstr(out, "destination <");
  CHECK(at && sscanf(at, "destination <%32[0-9a-f]>", dest) == 1);
  {
    uint64_t end = now_ms() + 15000;
    int heard = 0;
    while (now_ms() < end && !heard)
      heard = live_expect(&peer, "ANN", 300, line, sizeof(line)) && strstr(line, dest);
    CHECK(heard);
  }
  live_end(&peer);
  stop(daemon, dfd);
  remove_tree(base);
  puts("rnid announce is heard by the reference");
}
/* The shared instance as the reference does it on Linux: no shared_instance_type, so abstract Unix sockets named
 * by instance_name, for both the data port and the RPC port. Clients find it by name (ctl through --config, the
 * unmodified reference through its own config), and a second daemon cannot take the name. */
static int ctl_run(const char *ctl, char *out, size_t size, ...);
/* The reference's directory layout: a daemon started with only the directory (or with HOME and nothing else)
 * keeps its identity in <dir>/storage/transport_identity, the tools find it there, and --config can name the
 * directory for both. */
static void layout_test(const char *exe, const char *ctl, const char *reference, const char *python) {
  char home[] = "/tmp/rnc-home-XXXXXX", dir[256], cfg[256], storage[256], keypath[256], text[1024], out[16384],
       line[512];
  pid_t child;
  int fds[2], status;
  size_t used = 0;
  unsigned tries;
  struct stat sb;
  CHECK(mkdtemp(home));
  CHECK(snprintf(dir, sizeof(dir), "%s/.reticulum", home) > 0);
  CHECK(!mkdir(dir, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(storage, sizeof(storage), "%s/storage", dir) > 0);
  CHECK(snprintf(keypath, sizeof(keypath), "%s/storage/transport_identity", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\ninstance_name = rnc-layout-%d\n"
                 "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = 0\n",
                 (int)getpid()) > 0);
  config_file(cfg, text);
  out[0] = 0;
  CHECK(!pipe(fds));
  child = fork();
  CHECK(child >= 0);
  if (!child) { /* no --config, no --identity: the search finds $HOME/.reticulum */
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    CHECK(!setenv("HOME", home, 1));
    execl(exe, exe, (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  for (tries = 0; tries < 100 && !strstr(out, "Ready"); ++tries) {
    struct pollfd p = {fds[0], POLLIN, 0};
    CHECK(poll(&p, 1, 100) >= 0);
    if (p.revents & POLLIN) {
      ssize_t n = read(fds[0], out + used, sizeof(out) - 1 - used);
      CHECK(n > 0);
      used += (size_t)n;
      out[used] = 0;
    }
  }
  CHECK(tries < 100 && strstr(out, "Ready"));
  CHECK(!stat(storage, &sb) && S_ISDIR(sb.st_mode) && (sb.st_mode & 077) == 0);
  CHECK(!stat(keypath, &sb) && S_ISREG(sb.st_mode) && sb.st_size == 64);
  /* the tool finds the instance by the same search, and by the directory */
  {
    int pipefd[2];
    pid_t tool;
    ssize_t n;
    size_t got = 0;
    CHECK(!pipe(pipefd));
    tool = fork();
    CHECK(tool >= 0);
    if (!tool) {
      close(pipefd[0]);
      CHECK(dup2(pipefd[1], STDOUT_FILENO) >= 0);
      close(pipefd[1]);
      CHECK(!setenv("HOME", home, 1));
      execl(ctl, ctl, "status", (char *)NULL);
      _exit(127);
    }
    close(pipefd[1]);
    while ((n = read(pipefd[0], line + got, sizeof(line) - 1 - got)) > 0)
      got += (size_t)n;
    close(pipefd[0]);
    line[got] = 0;
    CHECK(reap(tool, &status) == tool && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(strstr(line, "Shared Instance"));
  }
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--config", dir, NULL) == 0 && strstr(out, "Shared Instance"));
  if (reference)
    rns_status(python, reference, dir);
  CHECK(kill(child, SIGTERM) == 0 && reap(child, &status) == child);
  close(fds[0]);
  remove_tree(home);
}
static void shared_unix(const char *exe, const char *ctl, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-node-unix-XXXXXX", cfg[256], keypath[256], admin[256], other[256], text[2048],
       identity[33], out[16384], name[64], wrong[256];
  unsigned world;
  pid_t process;
  int fd;
  {
    struct sockaddr_storage probe;
    if (!rnc_host_abstract_address("x", "", &probe, sizeof(probe))) { /* abstract sockets are a Linux feature */
      puts("Unix-socket shared-instance test skipped (not Linux)");
      return;
    }
  }
  CHECK(mkdtemp(dir));
  CHECK(snprintf(name, sizeof(name), "rnc-unix-%d", (int)getpid()) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(other, sizeof(other), "%s/other", dir) > 0);
  CHECK(snprintf(wrong, sizeof(wrong), "%s/wrong", dir) > 0);
  CHECK(snprintf(keypath, sizeof(keypath), "%s/storage", dir) > 0);
  CHECK(!mkdir(keypath, 0700)); /* the reference reads the RPC key from <config>/storage/transport_identity */
  CHECK(snprintf(keypath, sizeof(keypath), "%s/storage/transport_identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\ninstance_name = %s\n"
                 "[interfaces]\n[[External TCP]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = 0\nmode = gateway\n", name) > 0);
  config_file(cfg, text);
  process = start(exe, cfg, keypath, admin, &fd);
  ready_line(fd, identity);
  world = admin_status(admin);
  CHECK(world);
  /* the data port: a local client announces, the world side hears it */
  shared_data_fds(unix_connect(name), tcp_connect(world));
  /* the RPC port, found through the config's instance_name */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--config", cfg, "--identity", keypath, NULL) == 0 &&
        strstr(out, "Shared Instance") && strstr(out, "External"));
  /* another instance name is another (absent) instance */
  CHECK(snprintf(text, sizeof(text), "[reticulum]\ninstance_name = %s-absent\n", name) > 0);
  config_file(wrong, text);
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--config", wrong, "--identity", keypath, NULL) != 0);
  /* the name is taken: a second daemon on it does not start */
  {
    char second[256], second_key[256], second_admin[256];
    int status;
    pid_t child;
    CHECK(snprintf(second, sizeof(second), "%s/second", dir) > 0);
    CHECK(snprintf(second_key, sizeof(second_key), "%s/second_identity", dir) > 0);
    CHECK(snprintf(second_admin, sizeof(second_admin), "%s/second_admin", dir) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = No\nshare_instance = Yes\ninstance_name = %s\n"
                   "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = 0\n",
                   name) > 0);
    config_file(second, text);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
      CHECK(freopen("/dev/null", "w", stdout) && freopen("/dev/null", "w", stderr));
      execl(exe, exe, "--config", second, "--identity", second_key, "--admin", second_admin, (char *)NULL);
      _exit(127);
    }
    CHECK(reap(child, &status) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0 && WEXITSTATUS(status) != 127);
  }
  if (reference)
    rns_status(python, reference, dir);
  stop(process, fd);
  remove_tree(dir);
  (void)other;
  layout_test(exe, ctl, reference, python);
  puts(reference ? "unmodified RNS Unix-socket shared-instance test passed"
                 : "native Unix-socket shared-instance test passed");
}
/* The reference peer: starts RNS from a generated config, prints the hash of a
 * destination it announces once a second, and exits after `seconds`. */
static const char *reference_peer =
    "import RNS, sys, time\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=1)\n"
    "i = RNS.Identity()\n"
    "d = RNS.Destination(i, RNS.Destination.IN, RNS.Destination.SINGLE,\n"
    "                    'reticulum_c', 'backbone')\n"
    "print(d.hexhash, flush=True)\n"
    "end = time.time() + float(sys.argv[2])\n"
    "while time.time() < end:\n"
    "    d.announce()\n"
    "    time.sleep(1)\n";
static pid_t start_reference(const char *python, const char *reference,
                             const char *dir, unsigned seconds, int *out,
                             char hash[33]) {
  int fds[2];
  pid_t p;
  char limit[16];
  size_t n = 0;
  unsigned tries;
  CHECK(!pipe(fds));
  CHECK(snprintf(limit, sizeof(limit), "%u", seconds) > 0);
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    CHECK(!set_announcer_path(reference));
    execl(python, python, "-c", reference_peer, dir, limit, (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  /* the hash line follows RNS start-up output; read until 32 hex digits end a
   * line */
  for (tries = 0; tries < 200; ++tries) {
    struct pollfd pf = {fds[0], POLLIN, 0};
    char buf[4096];
    char *line;
    CHECK(poll(&pf, 1, 100) >= 0);
    if (pf.revents & POLLIN) {
      ssize_t got = read(fds[0], buf + n, sizeof(buf) - 1 - n);
      CHECK(got >= 0);
      n += (size_t)got;
      buf[n] = 0;
      for (line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        size_t k;
        if (strlen(line) != 32)
          continue;
        for (k = 0; k < 32 && strchr("0123456789abcdef", line[k]); ++k) {
        }
        if (k == 32) {
          memcpy(hash, line, 32);
          hash[32] = 0;
          *out = fds[0];
          return p;
        }
      }
      CHECK(n < sizeof(buf) - 1);
    }
  }
  fprintf(stderr, "reference peer never printed its destination\n");
  CHECK(0);
  return p;
}
static int admin_has_path(const char *path, const char *hash) {
  struct sockaddr_un addr;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0), found;
  char request[64], buf[512];
  ssize_t n;
  CHECK(fd >= 0);
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, path);
  CHECK(!connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
  CHECK(snprintf(request, sizeof(request), "PATH %s\n", hash) > 0);
  CHECK(write(fd, request, strlen(request)) == (ssize_t)strlen(request));
  n = read(fd, buf, sizeof(buf) - 1);
  CHECK(n > 0);
  buf[n] = 0;
  found = !strncmp(buf, "path destination=", 17);
  close(fd);
  return found;
}
static void stop_reference(pid_t p, int fd) {
  int status;
  (void)kill(p, SIGKILL);
  CHECK(reap(p, &status) == p);
  close(fd);
}
/* One direction of the Backbone check: the reference announces over its
 * Backbone interface and our daemon, running the matching Backbone type,
 * must learn the destination. */
static void backbone_direction(const char *exe, const char *reference,
                               const char *python, int reference_listens) {
  char dir[] = "/tmp/rnc-backbone-XXXXXX", rcfg[256], rdir[256], cfg[256],
       key[256], admin[256], text[1024], identity[33], hash[33];
  unsigned port = unused_port(), tries;
  int rfd, dfd, found = 0;
  pid_t peer, daemon;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  /* reference side */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = "
                 "No\n[interfaces]\n[[Backbone]]\ntype = %s\nenabled = yes\n"
                 "%s = 127.0.0.1\n%s = %u\n",
                 reference_listens ? "BackboneInterface"
                                   : "BackboneClientInterface",
                 reference_listens ? "listen_ip" : "target_host",
                 reference_listens ? "listen_port" : "target_port", port) > 0);
  config_file(rcfg, text);
  /* daemon side: the opposite end */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = "
                 "No\n[interfaces]\n[[Backbone]]\ntype = %s\nenabled = "
                 "Yes\n%s = 127.0.0.1\n%s = %u\n%s",
                 reference_listens ? "BackboneClientInterface"
                                   : "BackboneInterface",
                 reference_listens ? "target_host" : "listen_ip",
                 reference_listens ? "target_port" : "port", port,
                 reference_listens ? "reconnect_wait = 1\n" : "") > 0);
  config_file(cfg, text);
  if (reference_listens) {
    peer = start_reference(python, reference, rdir, 40, &rfd, hash);
    daemon = start(exe, cfg, key, admin, &dfd);
  } else {
    daemon = start(exe, cfg, key, admin, &dfd);
    ready_line(dfd, identity);
    peer = start_reference(python, reference, rdir, 40, &rfd, hash);
  }
  if (reference_listens)
    ready_line(dfd, identity);
  for (tries = 0; tries < 300 && !found; ++tries) {
    struct timespec t = {0, 100000000};
    found = admin_has_path(admin, hash);
    if (!found)
      nanosleep(&t, NULL);
  }
  stop_reference(peer, rfd);
  stop(daemon, dfd);
  if (!found)
    fprintf(stderr, "daemon never learned the reference destination (%s)\n",
            reference_listens ? "reference listens" : "daemon listens");
  CHECK(found);
  remove_tree(dir);
}
static void backbone(const char *exe, const char *reference,
                     const char *python) {
  backbone_direction(exe, reference, python, 0);
  backbone_direction(exe, reference, python, 1);
  puts("unmodified RNS Backbone interop passed in both directions");
}
/* The reference's rnstatus and rnpath manage a remote transport instance over
 * rnstransport.remote.management; the daemon must serve them, to the
 * allow-listed identity only. */
/* A TCP relay that holds every byte for RELAY_DELAY_MS each way, as a network would. On one machine this node
 * answers within a millisecond, which the reference's tools are not ready for: rnstatus and rnpath register the
 * "link established" callback after sending the link request (and then wait for ever), and Link.request() records
 * that it is waiting only after sending the request (and drops a reply that came first). */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define RELAY_DELAY_MS 100u
#define RELAY_PAIRS 8
#define RELAY_CHUNKS 64
typedef struct relay_way {
  struct {
    uint64_t due;
    size_t size, sent;
    uint8_t data[2048];
  } chunk[RELAY_CHUNKS];
  unsigned head, count;
  int closed; /* the source has ended: close once all is passed on */
} relay_way;
static void relay_run(int listener, unsigned target) {
  static relay_way ways[RELAY_PAIRS][2];
  int fd[RELAY_PAIRS][2];
  const pid_t parent = getppid();
  unsigned i, d;
  for (i = 0; i < RELAY_PAIRS; ++i)
    fd[i][0] = fd[i][1] = -1;
  while (getppid() == parent) {
    struct pollfd p[1 + 2 * RELAY_PAIRS];
    uint64_t now = now_ms();
    p[0].fd = listener;
    p[0].events = POLLIN;
    for (i = 0; i < RELAY_PAIRS; ++i)
      for (d = 0; d < 2; ++d) {
        p[1 + 2 * i + d].fd = fd[i][d] >= 0 && !ways[i][d].closed && ways[i][d].count < RELAY_CHUNKS ? fd[i][d] : -1;
        p[1 + 2 * i + d].events = POLLIN;
        p[1 + 2 * i + d].revents = 0;
      }
    if (poll(p, 1 + 2 * RELAY_PAIRS, 5) < 0)
      continue;
    if (p[0].revents & POLLIN) {
      int in = accept(listener, NULL, NULL);
      for (i = 0; i < RELAY_PAIRS && fd[i][0] >= 0; ++i)
        ;
      if (in >= 0 && i < RELAY_PAIRS) {
        memset(ways[i], 0, sizeof(ways[i]));
        fd[i][0] = in;
        fd[i][1] = tcp_connect(target);
      } else if (in >= 0)
        close(in);
      continue;
    }
    now = now_ms();
    for (i = 0; i < RELAY_PAIRS; ++i) {
      if (fd[i][0] < 0)
        continue;
      for (d = 0; d < 2; ++d) { /* read from fd[i][d], later write to the other */
        relay_way *w = &ways[i][d];
        if (p[1 + 2 * i + d].revents & (POLLIN | POLLHUP | POLLERR)) {
          unsigned at = (w->head + w->count) % RELAY_CHUNKS;
          ssize_t n = read(fd[i][d], w->chunk[at].data, sizeof(w->chunk[at].data));
          if (n > 0) {
            w->chunk[at].size = (size_t)n;
            w->chunk[at].sent = 0;
            w->chunk[at].due = now + RELAY_DELAY_MS;
            ++w->count;
          } else
            w->closed = 1;
        }
        while (w->count && w->chunk[w->head].due <= now) {
          ssize_t n = send(fd[i][!d], w->chunk[w->head].data + w->chunk[w->head].sent,
                           w->chunk[w->head].size - w->chunk[w->head].sent, MSG_NOSIGNAL);
          if (n < 0) {
            w->count = 0;
            w->closed = 1;
            break;
          }
          w->chunk[w->head].sent += (size_t)n;
          if (w->chunk[w->head].sent == w->chunk[w->head].size) {
            w->head = (w->head + 1) % RELAY_CHUNKS;
            --w->count;
          }
        }
      }
      if ((ways[i][0].closed && !ways[i][0].count) || (ways[i][1].closed && !ways[i][1].count)) {
        close(fd[i][0]);
        close(fd[i][1]);
        fd[i][0] = fd[i][1] = -1;
      }
    }
  }
  _exit(0);
}
static pid_t start_relay(unsigned port, unsigned target) {
  struct sockaddr_in addr;
  int listener = socket(AF_INET, SOCK_STREAM, 0), on = 1;
  pid_t child;
  CHECK(listener >= 0 && !setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)));
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((uint16_t)port);
  CHECK(!bind(listener, (struct sockaddr *)&addr, sizeof(addr)) && !listen(listener, RELAY_PAIRS));
  child = fork();
  CHECK(child >= 0);
  if (!child)
    relay_run(listener, target);
  close(listener);
  return child;
}
static void remote_management_reference(const char *exe, const char *reference,
                                        const char *python) {
  char dir[] = "/tmp/rnc-mgmt-ref-XXXXXX", rdir[256], rcfg[256], rid[256],
       cfg[256], key[256], admin[256], text[1024], out[16384], daemon[33],
       hash[33], port_text[16];
  unsigned port = unused_port(), relay_port = unused_port();
  pid_t relay;
  int fd;
  char *c;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(rid, sizeof(rid), "%s/identity", dir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/node-identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(port_text, sizeof(port_text), "%u", port) > 0);
  {
    char *generate[] = {"-g", rid, NULL};
    reference_tool(python, reference, "RNS.Utilities.rnid", generate, out,
                   sizeof(out));
    c = strchr(out, '<');
    CHECK(c && strlen(c) > 33 && c[33] == '>');
    memcpy(hash, c + 1, 32);
    hash[32] = 0;
  }
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = "
                 "No\n[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
                 "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 relay_port) > 0);
  config_file(rcfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "enable_remote_management = Yes\npublish_blackhole = Yes\n"
                 "remote_management_allowed = %s\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 hash, port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, daemon);
  relay = start_relay(relay_port, port); /* the reference's tools reach the node over a link with latency */
  {
    char *status[] = {"--config", rdir, "-R", daemon, "-i", rid,
                      "-w",       "20", NULL};
    char *table[] = {"--config", rdir, "-R", daemon, "-i", rid,
                     "-W",       "20", "-t", NULL};
    int status_ok, table_ok, list_ok;
    char *list[] = {"--config", rdir, "-p", daemon, "-w", "20", NULL};
    char reply[256];
    /* the reference treats an empty table as a failed request, so give the
     * daemon one path: a locally built announce sent over its TCP interface */
    uint8_t seed_key[64] = {9}, raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
    unsigned entropy = 5, waited;
    rnc_identity announcer;
    rnc_packet announce;
    size_t raw_size, framed_size, k;
    char announced[33];
    int feed;
    CHECK(rnc_identity_from_private(&announcer, seed_key) == RNC_OK &&
          rnc_announce_create(&announcer, "reticulum_c.mgmt.table", NULL, 0,
                              (uint64_t)time(NULL), rng, &entropy,
                              &announce) == RNC_OK);
    CHECK(rnc_packet_encode(&announce, raw, sizeof(raw), &raw_size) == RNC_OK &&
          rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, raw_size, framed,
                                sizeof(framed), &framed_size) == RNC_OK);
    for (k = 0; k < 16; ++k)
      CHECK(snprintf(announced + 2 * k, 3, "%02x", announce.destination[k]) ==
            2);
    feed = tcp_connect(port);
    CHECK(write(feed, framed, framed_size) == (ssize_t)framed_size);
    for (waited = 0; waited < 100 && !admin_has_path(admin, announced); ++waited) {
      struct timespec t = {0, 50000000};
      nanosleep(&t, NULL);
    }
    CHECK(waited < 100);
    reference_tool(python, reference, "RNS.Utilities.rnstatus", status, out,
                   sizeof(out));
    status_ok = strstr(out, "Status    : Up") && strstr(out, " TCP");
    if (!status_ok)
      fprintf(stderr, "rnstatus -R output:\n%s\n", out);
    reference_tool(python, reference, "RNS.Utilities.rnpath", table, out,
                   sizeof(out));
    table_ok = strstr(out, announced) != NULL;
    if (!table_ok)
      fprintf(stderr, "rnpath -R -t output:\n%s\n", out);
    /* the published blackhole list is open to anyone, no identity needed */
    admin_command(admin,
                  "BLACKHOLE 33333333333333333333333333333333 0 published spam",
                  reply, sizeof(reply));
    CHECK(!strncmp(reply, "OK", 2));
    reference_tool(python, reference, "RNS.Utilities.rnpath", list, out,
                   sizeof(out));
    list_ok = strstr(out, "33333333333333333333333333333333") &&
              strstr(out, "blackholed indefinitely") &&
              strstr(out, "published spam");
    if (!list_ok)
      fprintf(stderr, "rnpath -p output:\n%s\n", out);
    close(feed);
    (void)kill(relay, SIGKILL);
    (void)reap(relay, NULL);
    stop(p, fd); /* never leave the daemon holding the test's pipes */
    CHECK(status_ok && table_ok && list_ok);
  }
  remove_tree(dir);
  puts("unmodified RNS rnstatus/rnpath remote management passed");
}
/* The reference as the publishing end: it blackholes an identity and serves its
 * list; the daemon, subscribed to the reference's transport identity, must pick
 * it up. */
static const char *reference_publisher =
    "import RNS, sys, time\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=1)\n"
    "RNS.Transport.blackhole_identity(bytes.fromhex(sys.argv[3]),\n"
    "                                 reason='reference list')\n"
    "print('IDENTITY ' + RNS.Transport.identity.hexhash, flush=True)\n"
    "time.sleep(float(sys.argv[2]))\n";
static void blackhole_source_reference(const char *exe, const char *reference,
                                       const char *python) {
  char dir[] = "/tmp/rnc-bh-ref-XXXXXX", rdir[256], rcfg[256], cfg[256],
       key[256], admin[256], text[1024], daemon[33], publisher_id[33],
       out[4096], reply[2048], limit[16], hash[] =
           "77777777777777777777777777777777";
  unsigned port = unused_port(), tries;
  int pfd, dfd, found = 0;
  size_t used = 0;
  pid_t publisher, d;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(limit, sizeof(limit), "60") > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = "
                 "No\npublish_blackhole = Yes\n[interfaces]\n[[Server]]\n"
                 "type = TCPServerInterface\nenabled = yes\nlisten_ip = "
                 "127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(rcfg, text);
  {
    int fds[2];
    CHECK(!pipe(fds));
    publisher = fork();
    CHECK(publisher >= 0);
    if (!publisher) {
      close(fds[0]);
      CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 &&
            dup2(fds[1], STDERR_FILENO) >= 0);
      close(fds[1]);
      CHECK(!set_announcer_path(reference));
      execl(python, python, "-c", reference_publisher, rdir, limit, hash,
            (char *)NULL);
      _exit(127);
    }
    close(fds[1]);
    pfd = fds[0];
  }
  out[0] = 0;
  for (tries = 0; tries < 300 && !strstr(out, "IDENTITY "); ++tries) {
    struct pollfd pf = {pfd, POLLIN, 0};
    CHECK(poll(&pf, 1, 100) >= 0);
    if (pf.revents & POLLIN) {
      ssize_t n = read(pfd, out + used, sizeof(out) - 1 - used);
      CHECK(n >= 0);
      used += (size_t)n;
    }
    out[used] = 0;
  }
  if (!strstr(out, "IDENTITY ")) {
    fprintf(stderr, "reference publisher output:\n%s\n", out);
    (void)kill(publisher, SIGKILL);
    CHECK(0);
  }
  memcpy(publisher_id, strstr(out, "IDENTITY ") + 9, 32);
  publisher_id[32] = 0;
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "blackhole_sources = %s\nblackhole_initial_wait = 1\n"
                 "[interfaces]\n[[Upstream]]\ntype = TCPClientInterface\n"
                 "target_host = 127.0.0.1\ntarget_port = %u\n"
                 "reconnect_wait = 1\n",
                 publisher_id, port) > 0);
  config_file(cfg, text);
  d = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, daemon);
  for (tries = 0; tries < 400 && !found; ++tries) {
    struct timespec t = {0, 100000000};
    admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
    found = strstr(reply, hash) && strstr(reply, "reason=reference list");
    if (!found)
      nanosleep(&t, NULL);
  }
  if (!found)
    fprintf(stderr, "daemon never merged the reference's list:\n%s\n", reply);
  (void)kill(publisher, SIGKILL);
  CHECK(reap(publisher, NULL) == publisher);
  close(pfd);
  stop(d, dfd);
  CHECK(found);
  remove_tree(dir);
  puts("unmodified RNS published blackhole list subscribed by the daemon "
       "passed");
}
/* The reference's rnprobe against the daemon's probe responder. */
static void probe_reference(const char *exe, const char *reference,
                            const char *python) {
  char dir[] = "/tmp/rnc-probe-ref-XXXXXX", rdir[256], rcfg[256], cfg[256],
       key[256], admin[256], text[1024], daemon[33], out[8192], hex[33];
  unsigned port = unused_port();
  uint8_t destination[16], name_hash[10];
  rnc_identity identity = {0};
  size_t k;
  int fd, ok;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = "
                 "No\n[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
                 "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 port) > 0);
  config_file(rcfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "respond_to_probes = Yes\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, daemon);
  for (k = 0; k < 16; ++k) {
    unsigned v;
    CHECK(sscanf(daemon + 2 * k, "%2x", &v) == 1);
    identity.hash[k] = (uint8_t)v;
  }
  CHECK(rnc_destination_hash("rnstransport.probe", &identity, name_hash,
                             destination) == RNC_OK);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(hex + 2 * k, 3, "%02x", destination[k]) == 2);
  {
    char *args[] = {"--config", rdir, "-t", "20", "-n", "2", "-w", "1",
                    "rnstransport.probe", hex, NULL};
    reference_tool(python, reference, "RNS.Utilities.rnprobe", args, out,
                   sizeof(out));
  }
  ok = strstr(out, "Valid reply from") != NULL && !strstr(out, "timed out");
  if (!ok)
    fprintf(stderr, "rnprobe output:\n%s\n", out);
  stop(p, fd);
  CHECK(ok);
  remove_tree(dir);
  puts("unmodified RNS rnprobe against the probe responder passed");
}
/* Identity files are interchangeable with the reference in both directions. */
static void network_identity_reference(const char *exe, const char *reference,
                                       const char *python) {
  char dir[] = "/tmp/rnc-netid-ref-XXXXXX", cfg[256], key[256], admin[256],
       theirs[256], ours[256], text[1024], id[33], reply[256], out[4096],
       hash[33];
  char *generate[3], *print[4];
  int fd;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(theirs, sizeof(theirs), "%s/reference-identity", dir) > 0);
  CHECK(snprintf(ours, sizeof(ours), "%s/daemon-identity", dir) > 0);
  generate[0] = "-g";
  generate[1] = theirs;
  generate[2] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", generate, out,
                 sizeof(out));
  CHECK(strchr(out, '<') && strlen(strchr(out, '<')) > 33);
  memcpy(hash, strchr(out, '<') + 1, 32);
  hash[32] = 0;
  /* the daemon loads the reference's identity; like its own key file it must
   * not be readable by group or others, which the reference does not ensure */
  CHECK(!chmod(theirs, 0600));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "network_identity = %s\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = 0\n",
                 theirs) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  admin_command(admin, "NETWORK", reply, sizeof(reply));
  stop(p, fd);
  CHECK(!strncmp(reply, "network identity=", 17) && !strncmp(reply + 17, hash, 32));
  /* the reference loads the identity the daemon created */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "network_identity = %s\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = 0\n",
                 ours) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  admin_command(admin, "NETWORK", reply, sizeof(reply));
  stop(p, fd);
  print[0] = "-i";
  print[1] = ours;
  print[2] = "-p";
  print[3] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", print, out,
                 sizeof(out));
  {
    char want[40];
    CHECK(snprintf(want, sizeof(want), "<%.32s>", reply + 17) > 0);
    CHECK(strstr(out, want));
  }
  remove_tree(dir);
  puts("network identity files interchange with the reference");
}
/* A reference instance with discover_interfaces receives and stores this
 * daemon's discovery announce; its own rnstatus lists it. */
static pid_t start_rnsd(const char *python, const char *reference,
                        const char *config_dir) {
  pid_t p = fork();
  CHECK(p >= 0);
  if (!p) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      (void)dup2(devnull, STDOUT_FILENO);
      (void)dup2(devnull, STDERR_FILENO);
    }
    CHECK(!set_given_path(reference));
    execl(python, python, "-m", "RNS.Utilities.rnsd", "--config", config_dir,
          (char *)NULL);
    _exit(127);
  }
  return p;
}
static void discovery_announce_reference(const char *exe, const char *reference,
                                         const char *python) {
  char dir[] = "/tmp/rnc-disc-ref-XXXXXX", rdir[256], rcfg[256], store[300],
       cfg[256], key[256], admin[256], text[1536], id[33], out[16384];
  unsigned port = unused_port(), waited;
  int fd, found = 0;
  pid_t daemon, rnsd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(store, sizeof(store), "%s/storage/discovery/interfaces", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "discover_interfaces = yes\nrequired_discovery_value = 8\n"
                 "[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
                 "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 port) > 0);
  config_file(rcfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "discovery_job_interval = 1\n[interfaces]\n[[Public]]\n"
                 "type = BackboneInterface\nlisten_ip = 127.0.0.1\n"
                 "port = %u\ndiscoverable = yes\ndiscovery_name = Oracle "
                 "Listener\ndiscovery_stamp_value = 8\nreachable_on = "
                 "192.0.2.7\nannounce_interval_seconds = 2\nlatitude = "
                 "51.5\nlongitude = -0.12\nheight = 11\n",
                 port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  rnsd = start_rnsd(python, reference, rdir);
  for (waited = 0; waited < 300 && !found; ++waited) {
    DIR *d = opendir(store);
    struct dirent *e;
    struct timespec t = {0, 100000000};
    while (d && (e = readdir(d)))
      found |= e->d_name[0] != '.';
    if (d)
      closedir(d);
    if (!found)
      nanosleep(&t, NULL);
  }
  (void)kill(rnsd, SIGTERM);
  CHECK(reap(rnsd, NULL) == rnsd);
  stop(daemon, fd);
  CHECK(found);
  {
    char *list[] = {"--config", rdir, "-d", "-D", NULL};
    int ok;
    reference_tool(python, reference, "RNS.Utilities.rnstatus", list, out,
                   sizeof(out));
    ok = strstr(out, "Oracle Listener") && strstr(out, "BackboneInterface") &&
         strstr(out, "192.0.2.7") && strstr(out, "reticulum-c " RNC_VERSION_STRING) &&
         strstr(out, "Enabled");
    if (!ok)
      fprintf(stderr, "rnstatus -d -D output:\n%s\n", out);
    CHECK(ok);
  }
  remove_tree(dir);
  puts("unmodified RNS discovered and listed this daemon's interface");
}
/* The reference as the announcing end: its discoverable interface is heard,
 * validated and listed by this daemon. The reference sends its first discovery
 * announce one job interval (60 s) after start. */
static void discovery_listen_reference(const char *exe, const char *reference,
                                       const char *python) {
  char dir[] = "/tmp/rnc-disc-rl-XXXXXX", rdir[256], rcfg[256], cfg[256],
       key[256], admin[256], text[1536], id[33], reply[4096];
  unsigned port = unused_port();
  int fd, found;
  pid_t daemon, rnsd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[Public]]\ntype = BackboneInterface\n"
                 "enabled = yes\nlisten_ip = 127.0.0.1\nport = %u\n"
                 "discoverable = yes\ndiscovery_name = Reference Relay\n"
                 "discovery_stamp_value = 8\nreachable_on = 192.0.2.9\n"
                 "latitude = 52.5\nlongitude = 13.4\nheight = 34\n",
                 port) > 0);
  config_file(rcfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "discover_interfaces = yes\nrequired_discovery_value = 8\n"
                 "[stamps]\ndestination_cost = 8\n" /* what the reference instance below stamps with */
                 "[interfaces]\n[[Up]]\ntype = TCPClientInterface\n"
                 "target_host = 127.0.0.1\ntarget_port = %u\nreconnect_wait = "
                 "1\n",
                 port) > 0);
  config_file(cfg, text);
  { /* the announce comes a job interval (60 s) after start; searching a full cost network stamp for it on a small
     * runner can then outlast the wait, so this reference instance stamps cheaply (see set_announcer_path). The
     * daemon must then require no more than that, or it leaves the stamp in the app data, as the reference does,
     * and the discovery stamp before it is not found. */
    const char *old = getenv("PYTHONPATH");
    char path[4096];
    CHECK(snprintf(path, sizeof(path), "%s%s%s", reference, old && *old ? ":" : "", old ? old : "") < (int)sizeof(path));
    rnsd = start_rnsd(python, path, rdir);
  }
  daemon = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  found = listed_within(admin, "Reference Relay", 110);
  admin_command(admin, "DISCOVERED", reply, sizeof(reply));
  (void)kill(rnsd, SIGTERM);
  CHECK(reap(rnsd, NULL) == rnsd);
  stop(daemon, fd);
  if (!found)
    fprintf(stderr, "daemon never listed the reference's interface:\n%s\n", reply);
  CHECK(found);
  CHECK(strstr(reply, "type=BackboneInterface") &&
        strstr(reply, "reachable_on=192.0.2.9") && strstr(reply, "value="));
  remove_tree(dir);
  puts("this daemon discovered an unmodified RNS interface announce");
}


/* Runs the CLI tool with NULL-terminated arguments; returns its exit status
 * and captures stdout and stderr together. */
static int ctl_run(const char *ctl, char *out, size_t size, ...) {
  const char *argv[32];
  int fds[2], status, argc = 1;
  size_t n = 0;
  pid_t p;
  va_list args;
  const char *a;
  argv[0] = ctl;
  va_start(args, size);
  while ((a = va_arg(args, const char *)) != NULL && argc < 31)
    argv[argc++] = a;
  va_end(args);
  argv[argc] = NULL;
  CHECK(!pipe(fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    execv(ctl, (char *const *)argv);
    _exit(127);
  }
  close(fds[1]);
  for (;;) {
    ssize_t got = read(fds[0], out + n, size - 1 - n);
    if (got <= 0)
      break;
    n += (size_t)got;
    if (n >= size - 1)
      break;
  }
  out[n] = 0;
  close(fds[0]);
  CHECK(reap(p, &status) == p && WIFEXITED(status));
  return WEXITSTATUS(status);
}
static void hex_of(const uint8_t *data, size_t size, char *out) {
  size_t i;
  for (i = 0; i < size; ++i)
    sprintf(out + 2 * i, "%02x", data[i]);
}
static void file_bytes(const char *path, const char *data, size_t size) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  CHECK(fd >= 0 && write(fd, data, size) == (ssize_t)size);
  close(fd);
}
static size_t file_read(const char *path, char *out, size_t size) {
  int fd = open(path, O_RDONLY);
  ssize_t n;
  CHECK(fd >= 0);
  n = read(fd, out, size);
  CHECK(n >= 0);
  close(fd);
  return (size_t)n;
}
/* ---- rnid identity requests (-R, -t, -N): identities fetched from the network through the shared instance ------- */
/* A node on the daemon's TCP interface that announces a destination of the identity filled from `fill`; the
 * connection stays open so the daemon keeps the path. */
static void request_identity_of(uint8_t fill, const char *aspects, rnc_identity *id, char dest_hex[33]) {
  uint8_t key[64], name_hash[10], dest[16];
  size_t i;
  for (i = 0; i < 64; ++i)
    key[i] = (uint8_t)(fill + i * 3u);
  CHECK(rnc_identity_from_private(id, key) == RNC_OK);
  CHECK(rnc_destination_hash(aspects, id, name_hash, dest) == RNC_OK);
  hex_of(dest, 16, dest_hex);
}
static int request_announcer(unsigned world, uint8_t fill, const char *aspects, rnc_identity *id, char dest_hex[33]) {
  uint8_t raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  size_t n, m;
  unsigned random = fill;
  rnc_packet packet;
  int fd = tcp_connect(world);
  request_identity_of(fill, aspects, id, dest_hex);
  CHECK(rnc_announce_create(id, aspects, NULL, 0, (uint64_t)time(NULL), rng, &random, &packet) == RNC_OK);
  CHECK(rnc_packet_encode(&packet, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
  CHECK(write(fd, framed, m) == (ssize_t)m);
  return fd;
}
static const char *test_rpc_key = "8f3c2a1d9e4b7c60a5d1f2837b6e49c0d4a8b1e2f3c5d7a9012b3c4d5e6f7081";
static void rnid_request(const char *exe, const char *ctl) {
  char base[] = "/tmp/rnc-rnidr-XXXXXX", cfg[400], key[400], admin[400], text[1024], identity[33], out[8192],
       data_arg[16], none_arg[16], dest_a[33], dest_b[33], hash_a[33], hash_b[33], pub_a[129], want[512],
       a_file[400], b_file[400], blind[400], plain[400], sealed[400], opened[400], sig[420], msg[400], rsm[420], unknown[33];
  unsigned data = unused_port(), control = unused_port(), world = unused_port();
  rnc_identity a, b;
  uint64_t began;
  pid_t daemon;
  int dfd, fa, fb;
  CHECK(mkdtemp(base));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", base) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", base) > 0);
  CHECK(snprintf(a_file, sizeof(a_file), "%s/a.id", base) > 0);
  CHECK(snprintf(b_file, sizeof(b_file), "%s/b.id", base) > 0);
  CHECK(snprintf(plain, sizeof(plain), "%s/plain", base) > 0);
  CHECK(snprintf(blind, sizeof(blind), "%s/blind", base) > 0);
  CHECK(snprintf(sealed, sizeof(sealed), "%s/sealed.rfe", base) > 0);
  CHECK(snprintf(opened, sizeof(opened), "%s/opened", base) > 0);
  CHECK(snprintf(sig, sizeof(sig), "%s.rsg", plain) > 0);
  CHECK(snprintf(msg, sizeof(msg), "%s/note", base) > 0);
  CHECK(snprintf(rsm, sizeof(rsm), "%s.rsm", msg) > 0);
  CHECK(snprintf(data_arg, sizeof(data_arg), "%u", data) > 0);
  CHECK(snprintf(none_arg, sizeof(none_arg), "%u", unused_port()) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[World]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
                 "ingress_control = No\n",
                 data, control, test_rpc_key, world) > 0);
  config_file(cfg, text);
  /* the same instance for a tool that has no RPC key, so it cannot recall and must ask the network */
  CHECK(snprintf(text, sizeof(text), "[reticulum]\nshared_instance_type = tcp\nshared_instance_port = %u\n", data) > 0);
  config_file(blind, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  /* a announces some destination (found by destination hash), b its rnid.id one (found by identity hash too) */
  fa = request_announcer(world, 11, "example.request.a", &a, dest_a);
  fb = request_announcer(world, 77, "rnid.id", &b, dest_b);
  live_sleep(500);
  hex_of(a.hash, 16, hash_a);
  hex_of(b.hash, 16, hash_b);
  hex_of(a.public_key, 64, pub_a);
  file_bytes(a_file, (const char *)a.private_key, 64);
  file_bytes(b_file, (const char *)b.private_key, 64);

  /* without -R a hash is not looked up */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-p", "--config", blind, NULL) == 2);
  CHECK(snprintf(want, sizeof(want), "Could not recall Identity for <%s>.", dest_a) > 0 && strstr(out, want));
  CHECK(strstr(out, "You can query the network for unknown Identities with the -R option."));
  /* by destination hash */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-R", "-p", "--config", blind, NULL) == 0);
  CHECK(snprintf(want, sizeof(want), "Received Identity <%s> for destination <%s> from the network", hash_a, dest_a) > 0);
  CHECK(strstr(out, want) && strstr(out, pub_a) && strstr(out, "Not available"));
  /* by identity hash, which finds the identity's rnid.id destination */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_b, "--request", "-x", "--config", blind, NULL) == 0);
  CHECK(snprintf(want, sizeof(want), "Received Identity <%s> for destination <%s> from the network", hash_b, hash_b) > 0);
  CHECK(strstr(out, want) && strstr(out, "Public identity : "));
  /* nobody answers */
  CHECK(snprintf(unknown, sizeof(unknown), "%s", "00112233445566778899aabbccddeeff") > 0);
  began = now_ms();
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", unknown, "-R", "-t", "1.5", "-p", "--config", blind, NULL) == 2);
  CHECK(strstr(out, "Identity request timed out") && now_ms() - began >= 1400 && now_ms() - began < 10000);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", unknown, "-R", "-t", "0", "-p", "--config", blind, NULL) == 250);
  /* -N uses nothing from the network */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-N", "-R", "-p", "--config", blind, NULL) == 2);
  CHECK(strstr(out, "Could not resolve identity") && !strstr(out, "Received Identity"));
  /* no instance to ask */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-R", "-p", "--config", blind, "--data-port", none_arg, NULL) == 254);
  CHECK(strstr(out, "could not reach the shared instance"));
  /* encrypt to a fetched identity; only its owner can open it */
  file_bytes(plain, "for a only\n", 11);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-R", "-e", plain, "-w", sealed, "--config", blind,
                NULL) == 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", a_file, "-d", sealed, "-w", opened, NULL) == 0);
  CHECK(file_contains(opened, "for a only"));
  /* a fetched identity cannot sign */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-R", "-s", plain, "--config", blind, NULL) == 4);
  CHECK(access(sig, F_OK));
  /* checking a signature against a hash needs no request */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", a_file, "-s", plain, NULL) == 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_a, "-V", sig, NULL) == 0);
  CHECK(snprintf(want, sizeof(want), "was signed by <%s>", hash_a) > 0 && strstr(out, want));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_b, "-V", sig, NULL) == 10);
  CHECK(snprintf(want, sizeof(want), "This file was NOT signed by <%s>", hash_b) > 0 && strstr(out, want));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", a_file, "-S", "hello", "-w", msg, NULL) == 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_a, "-V", rsm, NULL) == 0 && strstr(out, "hello"));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_b, "-V", rsm, NULL) == 10);
  CHECK(snprintf(want, sizeof(want), "The message was NOT signed by <%s>", hash_b) > 0 && strstr(out, want));
  /* a destination hash for an identity hash needs none either */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_b, "-H", "rnid.id", NULL) == 0);
  CHECK(strstr(out, dest_b));
  /* and an identity file still loads as before */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", a_file, "-p", NULL) == 0 && strstr(out, "Loaded Identity"));
  /* with the instance's RPC key a heard identity is recalled, with or without -R */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-p", "--config", cfg, NULL) == 0);
  CHECK(snprintf(want, sizeof(want), "Recalled Identity <%s> for destination <%s>", hash_a, dest_a) > 0);
  CHECK(strstr(out, want) && strstr(out, pub_a));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-R", "-p", "--config", cfg, NULL) == 0);
  CHECK(strstr(out, want) && !strstr(out, "Requesting"));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", hash_b, "-x", "--config", cfg, NULL) == 0);
  CHECK(snprintf(want, sizeof(want), "Recalled Identity <%s>\n", hash_b) > 0 && strstr(out, want));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", unknown, "-p", "--config", cfg, NULL) == 2);
  CHECK(strstr(out, "Could not recall Identity"));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-N", "-p", "--config", cfg, NULL) == 2);
  CHECK(strstr(out, "Could not resolve identity"));
  /* a configuration directory that only has the key in its config file */
  {
    char only[400], file[500];
    CHECK(snprintf(only, sizeof(only), "%s/keyonly", base) > 0 && !mkdir(only, 0700));
    CHECK(snprintf(file, sizeof(file), "%s/config", only) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nshared_instance_type = tcp\nshared_instance_port = %u\ninstance_control_port = %u\n"
                   "rpc_key = %s\n", data, control, test_rpc_key) > 0);
    config_file(file, text);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-p", "--config", only, NULL) == 0);
    CHECK(strstr(out, "Recalled Identity"));
    /* a wrong key is said to have failed rather than passing for an unknown identity */
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", dest_a, "-p", "--config", only, "--rpc-key", "00ff", NULL) == 2);
    CHECK(strstr(out, "Could not read the identities known to the instance") && strstr(out, "Could not recall"));
  }
  /* many identities with long application data: the reply must still fit one RPC message */
  {
    char first[33], last[33];
    uint8_t app[300];
    unsigned i, random = 5;
    memset(app, 'x', sizeof(app));
    for (i = 0; i < 220; ++i) {
      uint8_t seed[64], name_hash[10], dest[16], raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
      rnc_identity id;
      rnc_packet packet;
      size_t k, n, m;
      for (k = 0; k < 64; ++k)
        seed[k] = (uint8_t)(i * 7u + k * 5u + (k == 3 ? i >> 3 : 1));
      CHECK(rnc_identity_from_private(&id, seed) == RNC_OK);
      CHECK(rnc_destination_hash("example.request.many", &id, name_hash, dest) == RNC_OK);
      CHECK(rnc_announce_create(&id, "example.request.many", app, sizeof(app), (uint64_t)time(NULL), rng, &random,
                                &packet) == RNC_OK);
      CHECK(rnc_packet_encode(&packet, raw, sizeof(raw), &n) == RNC_OK &&
            rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
      CHECK(write(fa, framed, m) == (ssize_t)m);
      if (!i)
        hex_of(dest, 16, first);
      if (i == 219)
        hex_of(dest, 16, last);
      live_sleep(5);
    }
    live_sleep(1000);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", first, "-p", "--config", cfg, NULL) == 0);
    CHECK(strstr(out, "Recalled Identity"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", last, "-p", "--config", cfg, NULL) == 0);
    CHECK(strstr(out, "Recalled Identity"));
  }
  close(fa);
  close(fb);
  stop(daemon, dfd);
  remove_tree(base);
  puts("rnid identity requests work");
}
/* rnid -R against a reference rnsd as the shared instance: the reference's rnid and this tool ask it the same
 * questions and report the same identities with the same lines. */
static int ctl_run(const char *ctl, char *out, size_t size, ...);
static void rnid_request_reference(const char *exe, const char *ctl, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-rnidq-XXXXXX", rdir[400], cdir[400], rcfg[500], ccfg[500], text[1024], ours[8192],
       data_arg[16], dest_a[33], dest_b[33], dest_c[33], hash_a[33], hash_b[33], hash_c[33], pub_a[129], pub_b[129],
       want[512], line[2048], theirs[8192], key[400], admin[400], identity[33];
  unsigned data = unused_port(), control = unused_port(), world = unused_port(), which;
  const char *rpc_key = test_rpc_key;
  rnc_identity a, b, c;
  live_proc rnsd;
  int fa, fb, fc;
  signal(SIGPIPE, SIG_IGN); /* live_end writes to tools that have already exited */
  CHECK(mkdtemp(base));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/rnsd", base) > 0 && !mkdir(rdir, 0700));
  CHECK(snprintf(cdir, sizeof(cdir), "%s/client", base) > 0 && !mkdir(cdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(ccfg, sizeof(ccfg), "%s/config", cdir) > 0);
  CHECK(snprintf(data_arg, sizeof(data_arg), "%u", data) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[World]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
                 "[stamps]\ndestination_value = 8\npr_value = 8\n",
                 data, control, rpc_key, world) > 0);
  config_file(rcfg, text);
  /* the client has its own storage, so it knows no identity it has not been told over the network */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n"
                 "[stamps]\ndestination_value = 8\npr_value = 8\n",
                 data, control, rpc_key) > 0);
  config_file(ccfg, text);
  live_spawn(&rnsd, python, reference, live_transport, rdir);
  CHECK(live_expect(&rnsd, "READY", 20000, line, sizeof(line)));
  fa = request_announcer(world, 11, "example.request.a", &a, dest_a);
  fb = request_announcer(world, 77, "rnid.id", &b, dest_b);
  live_sleep(1500);
  hex_of(a.hash, 16, hash_a);
  hex_of(b.hash, 16, hash_b);
  hex_of(a.public_key, 64, pub_a);
  hex_of(b.public_key, 64, pub_b);
  request_identity_of(143, "example.request.c", &c, dest_c);
  /* Identities nobody has announced yet: both tools ask, then the announce arrives. (A reference client of an
   * instance that already heard one recalls it from the instance without asking, so it must be new to rnsd.) */
  {
    char *argv[] = {(char *)python, "-m", "RNS.Utilities.rnid", "--config", cdir, "-i", dest_c, "-R", "-p", NULL};
    char *mine[] = {(char *)ctl, "id", "-i", dest_c, "-R", "-p", "--config", ccfg, NULL};
    live_proc ref_ask, our_ask;
    live_spawn_argv(&ref_ask, reference, argv);
    live_spawn_argv(&our_ask, reference, mine);
    live_sleep(4000);
    fc = request_announcer(world, 143, "example.request.c", &c, dest_c);
    hex_of(c.hash, 16, hash_c);
    CHECK(snprintf(want, sizeof(want), "Received Identity <%s> for destination <%s> from the network", hash_c, dest_c) >
          0);
    CHECK(live_find(&our_ask, want, 20000, line, sizeof(line)));
    CHECK(live_find(&ref_ask, want, 20000, line, sizeof(line)));
    live_end(&our_ask);
    live_end(&ref_ask);
  }
  /* ones rnsd already knows: both tools recall them from the instance, without asking the network */
  for (which = 0; which < 2; ++which) { /* a by destination hash, then b by identity hash */
    char *asked = which ? hash_b : dest_a;
    char *args[] = {"--config", cdir, "-i", asked, "-p", NULL};
    if (which)
      CHECK(snprintf(want, sizeof(want), "Recalled Identity <%s>\n", hash_b) > 0);
    else
      CHECK(snprintf(want, sizeof(want), "Recalled Identity <%s> for destination <%s>\n", hash_a, dest_a) > 0);
    CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", asked, "-p", "--config", ccfg, NULL) == 0);
    CHECK(strstr(ours, want) && strstr(ours, which ? pub_b : pub_a));
    reference_tool(python, reference, "RNS.Utilities.rnid", args, theirs, sizeof(theirs));
    CHECK(strstr(theirs, want) && strstr(theirs, which ? pub_b : pub_a));
  }
  close(fb);
  close(fc);
  live_end(&rnsd);
  /* this daemon as the shared instance: the reference's rnid recalls from it */
  {
    pid_t daemon;
    int dfd;
    char *args[] = {"--config", cdir, "-i", dest_a, "-p", NULL};
    CHECK(snprintf(key, sizeof(key), "%s/daemon_id", base) > 0);
    CHECK(snprintf(admin, sizeof(admin), "%s/admin", base) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = Yes\nshare_instance = Yes\nshared_instance_type = tcp\n"
                   "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[World]]\n"
                   "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                   data, control, rpc_key, world) > 0);
    config_file(rcfg, text);
    daemon = start(exe, rcfg, key, admin, &dfd);
    ready_line(dfd, identity);
    close(fa);
    fa = request_announcer(world, 11, "example.request.a", &a, dest_a);
    live_sleep(500);
    CHECK(snprintf(want, sizeof(want), "Recalled Identity <%s> for destination <%s>\n", hash_a, dest_a) > 0);
    reference_tool(python, reference, "RNS.Utilities.rnid", args, theirs, sizeof(theirs));
    if (!strstr(theirs, want) || !strstr(theirs, pub_a))
      fprintf(stderr, "THEIRS:\n%s\n", theirs);
    CHECK(strstr(theirs, want) && strstr(theirs, pub_a));
    CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", dest_a, "-p", "--config", ccfg, NULL) == 0);
    CHECK(strstr(ours, want) && strstr(ours, pub_a));
    close(fa);
    stop(daemon, dfd);
  }
  remove_tree(base);
  puts("rnid identity requests agree with the reference");
}
/* reticulum-c-ctl against a reference rnsd as the shared instance: path lookups without -m (rnsd requires the
 * max_hops key even when it is empty), and announces from `id -a`, which rnsd drops if the tool has gone by the
 * time it passes them on. */
static int ctl_run(const char *ctl, char *out, size_t size, ...);
static void ctl_rnsd(const char *ctl, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-ctlr-XXXXXX", rdir[400], rcfg[500], text[1024], out[8192], dest_a[33], id_file[400],
       line[256];
  unsigned data = unused_port(), control = unused_port(), world = unused_port(), i, heard = 0;
  rnc_identity a;
  live_proc rnsd;
  int fa, listener;
  CHECK(mkdtemp(base));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/rnsd", base) > 0 && !mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(id_file, sizeof(id_file), "%s/a.id", base) > 0);
  /* transport off: then rnsd only passes on what a local client hands it */
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[World]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
                 "[stamps]\ndestination_value = 8\npr_value = 8\n",
                 data, control, test_rpc_key, world) > 0);
  config_file(rcfg, text);
  live_spawn(&rnsd, python, reference, live_transport, rdir);
  CHECK(live_expect(&rnsd, "READY", 20000, line, sizeof(line)));
  fa = request_announcer(world, 11, "example.request.a", &a, dest_a);
  live_sleep(1500);
  /* the path table and a single lookup, neither with -m */
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-t", "--config", rcfg, NULL) == 0);
  CHECK(strstr(out, dest_a));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", dest_a, "--config", rcfg, NULL) == 0);
  CHECK(strstr(out, "Path found, destination ") && strstr(out, dest_a));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-t", "-m", "4", "--config", rcfg, NULL) == 0 && strstr(out, dest_a));
  /* every announce from `id -a` reaches a peer of rnsd */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", id_file, NULL) == 0);
  listener = tcp_connect(world);
  live_sleep(500);
  for (i = 0; i < 10; ++i) {
    char aspects[64], want[33], *at;
    uint8_t wanted[16], in[1024], frame[RNC_MAX_FRAME + 1u], command;
    rnc_host_framer framer = {0};
    uint64_t end;
    int got = 0;
    size_t k, n;
    CHECK(snprintf(aspects, sizeof(aspects), "rnc.ctl.rnsd%u", i) > 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", id_file, "-a", aspects, "--config", rcfg, NULL) == 0);
    at = strstr(out, "destination <");
    CHECK(at && sscanf(at, "destination <%32[0-9a-f]>", want) == 1);
    for (k = 0; k < 16; ++k) {
      unsigned byte;
      CHECK(sscanf(want + 2 * k, "%2x", &byte) == 1);
      wanted[k] = (uint8_t)byte;
    }
    end = now_ms() + 6000;
    while (!got && now_ms() < end) {
      struct pollfd p = {listener, POLLIN, 0};
      ssize_t r;
      if (poll(&p, 1, 100) <= 0)
        continue;
      r = read(listener, in, sizeof(in));
      CHECK(r > 0);
      for (k = 0; k < (size_t)r; ++k) {
        rnc_packet packet;
        if (rnc_host_frame_feed(&framer, RNC_HOST_HDLC, in[k], &command, frame, sizeof(frame), &n) == RNC_OK &&
            rnc_packet_decode(frame, n, &packet) == RNC_OK && (packet.flags & 3u) == RNC_ANNOUNCE &&
            !memcmp(packet.destination, wanted, 16))
          got = 1;
      }
    }
    heard += (unsigned)got;
  }
  if (heard != 10)
    fprintf(stderr, "rnsd passed on %u of 10 announces\n", heard);
  CHECK(heard == 10);
  close(listener);
  close(fa);
  live_end(&rnsd);
  remove_tree(base);
  puts("ctl works with a reference rnsd");
}
/* What an RNode reports about itself reaches rnstatus: a pretend radio on a pseudo terminal, this port's status
 * tool and, when given, the reference's rnstatus against the same daemon. */
static void radio_say(int master, uint8_t command, const uint8_t *data, size_t size) {
  uint8_t wire[64];
  size_t m;
  CHECK(rnc_host_frame_encode(RNC_HOST_KISS_FRAMING, command, data, size, wire, sizeof(wire), &m) == RNC_OK);
  CHECK(write(master, wire, m) == (ssize_t)m);
}
/* answers detection and configuration as the stock firmware does, then reports statistics until it is stopped */
static void radio_run(int master) {
  rnc_host_framer framer = {0};
  int on = 0;
  uint64_t next = 0;
  for (;;) {
    struct pollfd p = {master, POLLIN, 0};
    uint8_t in[256], frame[RNC_MAX_FRAME + 1u], command;
    ssize_t got = 0, i;
    size_t n;
    if (poll(&p, 1, 50) > 0)
      got = read(master, in, sizeof(in));
    for (i = 0; i < got; ++i) {
      if (rnc_host_frame_feed(&framer, RNC_HOST_KISS_FRAMING, in[i], &command, frame, sizeof(frame), &n) != RNC_OK)
        continue;
      if (command == 0x08) {
        const uint8_t yes = 0x46;
        radio_say(master, 0x08, &yes, 1);
      } else if (command == 0x50) {
        const uint8_t version[2] = {1, 74};
        radio_say(master, 0x50, version, 2);
      } else if (command == 0x48 || command == 0x49) {
        const uint8_t kind = command == 0x48 ? 0x80 : 0x81;
        radio_say(master, command, &kind, 1);
      } else if (command >= 1 && command <= 6) {
        radio_say(master, command, frame, n);
        if (command == 6)
          on = 1;
      }
    }
    if (on && now_ms() >= next) {
      /* airtime 1.92 % and 0.45 %, channel load 50 % and 2.5 %, noise floor -97 dBm, no interference */
      const uint8_t chtm[11] = {0x00, 0xc0, 0x00, 45, 0x13, 0x88, 0x00, 250, 100, 60, 0xff};
      const uint8_t battery[2] = {1, 87}, temperature = 161;
      radio_say(master, 0x25, chtm, sizeof(chtm));
      radio_say(master, 0x27, battery, sizeof(battery));
      radio_say(master, 0x29, &temperature, 1);
      next = now_ms() + 300;
    }
  }
}
static void radio_status(const char *exe, const char *ctl, const char *reference, const char *python) {
  static const char *const lines[] = {"    Noise Fl. : -97 dBm, no interference", "    CPU temp  : 41",
                                      "    Battery   : 87% (discharging)", "    Airtime   : 1.92% (15s), 0.45% (1h)",
                                      "    Ch. Load  : 50.0% (15s), 2.5% (1h)"};
  char base[] = "/tmp/rnc-radio-XXXXXX", cfg[400], key[400], admin[400], text[1200], identity[33], out[8192],
       theirs[8192], rdir[400], rcfg[500];
  unsigned data = unused_port(), control = unused_port(), i, tries;
  int master = posix_openpt(O_RDWR | O_NOCTTY), dfd, shown = 0;
  pid_t radio, daemon;
  CHECK(mkdtemp(base) && master >= 0 && !grantpt(master) && !unlockpt(master));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", base) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", base) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nshare_instance = Yes\nshared_instance_type = tcp\nshared_instance_port = %u\n"
                 "instance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[Radio]]\ntype = RNodeInterface\n"
                 "port = %s\nfrequency = 915000000\nbandwidth = 125000\ntxpower = 2\nspreadingfactor = 8\n"
                 "codingrate = 5\n",
                 data, control, test_rpc_key, ptsname(master)) > 0);
  config_file(cfg, text);
  radio = fork();
  CHECK(radio >= 0);
  if (!radio) {
    radio_run(master);
    _exit(0);
  }
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  for (tries = 0; tries < 100 && !shown; ++tries) {
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "--config", cfg, NULL) == 0);
    shown = strstr(out, "Battery") != NULL;
    if (!shown)
      live_sleep(100);
  }
  for (i = 0; i < sizeof(lines) / sizeof(*lines); ++i)
    if (!strstr(out, lines[i])) {
      fprintf(stderr, "missing \"%s\" in:\n%s\n", lines[i], out);
      CHECK(0);
    }
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--config", cfg, NULL) == 0);
  { /* the radio's settings as it reports them, under the reference's names */
    static const char *const settings[] = {"\"frequency\": 915000000", "\"bandwidth\": 125000", "\"txpower\": 2",
                                           "\"sf\": 8", "\"cr\": 5"};
    for (i = 0; i < sizeof(settings) / sizeof(*settings); ++i)
      if (!strstr(out, settings[i])) {
        fprintf(stderr, "missing %s in:\n%s\n", settings[i], out);
        CHECK(0);
      }
  }
  CHECK(strstr(out, "\"airtime_short\"") && strstr(out, "\"channel_load_long\"") && strstr(out, "\"noise_floor\"") &&
        strstr(out, "\"interference\"") && strstr(out, "\"cpu_temp\"") && strstr(out, "\"battery_percent\"") &&
        strstr(out, "\"signal_quality\""));
  if (reference) {
    char *args[] = {"--config", rdir, NULL};
    CHECK(snprintf(rdir, sizeof(rdir), "%s/client", base) > 0 && !mkdir(rdir, 0700));
    CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nshare_instance = Yes\nshared_instance_type = tcp\nshared_instance_port = %u\n"
                   "instance_control_port = %u\nrpc_key = %s\n[interfaces]\n",
                   data, control, test_rpc_key) > 0);
    config_file(rcfg, text);
    reference_tool(python, reference, "RNS.Utilities.rnstatus", args, theirs, sizeof(theirs));
    for (i = 0; i < sizeof(lines) / sizeof(*lines); ++i)
      if (!strstr(theirs, lines[i])) {
        fprintf(stderr, "the reference lacks \"%s\" in:\n%s\n", lines[i], theirs);
        CHECK(0);
      }
  }
  stop(daemon, dfd);
  (void)kill(radio, SIGKILL);
  CHECK(waitpid(radio, NULL, 0) == radio);
  close(master);
  remove_tree(base);
  puts("radio statistics are shown");
}
static void write_identity(const char *path, uint8_t fill, char hash[33]);
/* Metadata for signed messages, with a spec: nested sections, quoting, comments, lists, a trailing comma, an empty
 * value, defaults (including None and a list), and a section only the spec has. */
static const char meta_fixture[] =
    "# release notes\n"
    "title = Release notes\n"
    "count = 42\n"
    "ratio = 1.5\n"
    "tags = alpha, beta, \"gamma, delta\"\n"
    "flag = yes\n"
    "quoted = \"it's quoted\"   # trailing comment\n"
    "empty =\n"
    "single_list = one,\n"
    "\n"
    "[author]\n"
    "  name = Test User\n"
    "  email = 'test@example.com'\n"
    "  [[address]]\n"
    "    city = Paris\n"
    "[build]\n"
    "number = 7\n";
static const char meta_spec_fixture[] =
    "title = string(max=40)\n"
    "count = \"integer(0, 100)\"\n"
    "ratio = \"float(min=0, max=10)\"\n"
    "tags = \"string_list(min=1, max=5)\"\n"
    "flag = boolean\n"
    "quoted = string\n"
    "empty = string(default=\"x\")\n"
    "single_list = list\n"
    "missing_with_default = integer(default=5)\n"
    "none_default = string(default=None)\n"
    "list_default = \"int_list(default=list(1, 2, 3))\"\n"
    "mode = 'option(\"fast\", \"slow\", default=\"fast\")'\n"
    "[author]\n"
    "name = string\n"
    "email = string\n"
    "[[address]]\n"
    "city = string\n"
    "[build]\n"
    "number = integer\n"
    "[extra]\n"
    "note = string(default=\"n/a\")\n";
/* Awkward values: signs, a long integer, floats Python formats with an exponent, boolean and empty lists, a quoted
 * key and section name, UTF-8, and a value longer than the 64 character display rows. */
static const char meta_edge_fixture[] =
    "long_text = 0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789\n"
    "\"quoted key\" = value\n"
    "neg = -17\n"
    "big = 123456789012\n"
    "small = 1e-5\n"
    "huge = 1e16\n"
    "third = 0.1\n"
    "mid = 12345.678\n"
    "unicode = caf\xc3\xa9 \xe2\x98\x95\n"
    "bools = on, no, 1\n"
    "empty_list = ,\n"
    "[ \"section one\" ]\n"
    "x = 1\n";
static const char meta_edge_spec_fixture[] =
    "neg = integer\n"
    "big = integer\n"
    "small = float\n"
    "huge = float\n"
    "third = float\n"
    "mid = float\n"
    "bools = bool_list\n"
    "empty_list = list\n"
    "[ \"section one\" ]\n"
    "x = integer\n";
static void cli_tools_id(const char *ctl, const char *dir) {
  char out[4096], idfile[300], data[300], sig[320], enc[320], dec[320],
      buf[256], hex[40];
  const char *text = "reticulum-c identity tool test payload";
  rnc_identity id;
  uint8_t private_key[64];
  CHECK(snprintf(idfile, sizeof(idfile), "%s/tool.id", dir) > 0);
  CHECK(snprintf(data, sizeof(data), "%s/payload", dir) > 0);
  CHECK(snprintf(sig, sizeof(sig), "%s.rsg", data) > 0);
  CHECK(snprintf(enc, sizeof(enc), "%s.rfe", data) > 0);
  CHECK(snprintf(dec, sizeof(dec), "%s/decrypted", dir) > 0);
  file_bytes(data, text, strlen(text));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", idfile, NULL) == 0);
  CHECK(file_read(idfile, buf, sizeof(buf)) == 64);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", idfile, NULL) != 0);
  memcpy(private_key, buf, 64);
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK);
  hex_of(id.hash, 16, hex);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-p", NULL) == 0 &&
        strstr(out, hex) && strstr(out, "Private Key   : Hidden"));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-p", "-P", NULL) ==
            0 &&
        !strstr(out, "Hidden"));
  {
    uint8_t name_hash[10], dest[16];
    char want[40];
    CHECK(rnc_destination_hash("example.aspect", &id, name_hash, dest) ==
          RNC_OK);
    hex_of(dest, 16, want);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-H",
                  "example.aspect", NULL) == 0 &&
          strstr(out, want));
  }
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-s", data, "--raw",
                NULL) == 0);
  CHECK(file_read(sig, buf, sizeof(buf)) == 64 &&
        rnc_identity_verify(&id, text, strlen(text), (uint8_t *)buf) == RNC_OK);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-V", sig, "-r",
                data, "--raw", NULL) == 0);
  file_bytes(data, "tampered", 8);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-V", sig, "-r",
                data, "--raw", NULL) == 10);
  file_bytes(data, text, strlen(text));
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-e", data, NULL) ==
        0);
  CHECK(file_read(enc, buf, sizeof(buf)) > strlen(text) + 80);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-d", enc, "-w",
                dec, NULL) == 0);
  CHECK(file_read(dec, buf, sizeof(buf)) == strlen(text) &&
        !memcmp(buf, text, strlen(text)));
  /* flipping a ciphertext byte must fail with the decrypt error code */
  {
    char raw[512];
    size_t n = file_read(enc, raw, sizeof(raw));
    raw[n - 1] ^= 1;
    file_bytes(enc, raw, n);
  }
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-d", enc, "-w",
                dec, "-f", NULL) == 12);
  /* signature envelopes: the default (no --raw) form carries the signer, so it validates without -i;
   * -i then names who must have signed it */
  {
    char other[300], other_hash[33];
    char sigbuf[512];
    CHECK(snprintf(other, sizeof(other), "%s/other.id", dir) > 0);
    write_identity(other, 140, other_hash);
    file_bytes(data, text, strlen(text));
    CHECK(!unlink(sig));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-s", data, NULL) == 0 && strstr(out, "Signed file") &&
          strstr(out, hex));
    CHECK(file_read(sig, sigbuf, sizeof(sigbuf)) > 64 + 60);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", sig, NULL) == 0 && strstr(out, "Signature is valid") &&
          strstr(out, hex));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-V", sig, NULL) == 0 && strstr(out, "Signature is valid"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", other, "-V", sig, NULL) == 10 && strstr(out, "NOT signed by") &&
          strstr(out, other_hash));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-s", data, NULL) == 11); /* not overwritten */
    file_bytes(data, "changed after signing", 21);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", sig, NULL) == 10 && strstr(out, "Invalid signature"));
    file_bytes(data, text, strlen(text));
    {
      size_t sig_size = file_read(sig, sigbuf, sizeof(sigbuf));
      sigbuf[10] ^= 1; /* a flipped signature byte */
      file_bytes(sig, sigbuf, sig_size);
    }
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", sig, NULL) == 10);
    /* a bare (legacy) signature needs the identity */
    CHECK(!unlink(sig));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-s", data, "--raw", NULL) == 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", sig, NULL) == 2);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-V", sig, "--raw", NULL) == 0);
    CHECK(!unlink(sig));
  }
  /* signed messages (rnid -S): the text travels inside the .rsm, which validates without the original */
  {
    char base[300], rsm[320], msgfile[300], other[300], other_hash[33], bytes[1024];
    size_t size;
    CHECK(snprintf(base, sizeof(base), "%s/note", dir) > 0 && snprintf(rsm, sizeof(rsm), "%s.rsm", base) > 0);
    CHECK(snprintf(msgfile, sizeof(msgfile), "%s/note.txt", dir) > 0 && snprintf(other, sizeof(other), "%s/other2.id", dir) > 0);
    write_identity(other, 141, other_hash);
    (void)unlink(rsm);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "meet at noon, bring maps", "-w", base, NULL) == 0 &&
          strstr(out, "Message signed with") && strstr(out, hex) && strstr(out, "note.rsm"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", rsm, NULL) == 0 &&
          strstr(out, "Signature is valid, the following message was signed by") && strstr(out, hex) &&
          strstr(out, "meet at noon, bring maps"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-V", rsm, NULL) == 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", other, "-V", rsm, NULL) == 10 && strstr(out, "NOT signed by") &&
          !strstr(out, "meet at noon"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "again", "-w", base, NULL) == 11); /* not overwritten */
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "again", "-w", base, "-f", NULL) == 0);
    /* a flipped byte in the stored text no longer matches the signed hash */
    size = file_read(rsm, bytes, sizeof(bytes));
    CHECK(size > 64 + 100);
    bytes[size - 1] ^= 1;
    file_bytes(rsm, bytes, size);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", rsm, NULL) == 10 && strstr(out, "Invalid signature"));
    /* the message from a file; text and file together, or no write path, are refused */
    file_bytes(msgfile, "from a file\nsecond line", 23);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "-r", msgfile, "-w", base, "-f", NULL) == 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", rsm, NULL) == 0 && strstr(out, "from a file\nsecond line"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "x", "-r", msgfile, "-w", base, "-f", NULL) == 250);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "no destination", NULL) == 250);
    CHECK(!unlink(rsm)); /* the text forms print and write nothing, even given a write path */
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "x", "-w", base, "-f", "-b", NULL) == 0 &&
          strstr(out, "#### Start of rsg data ####") && strstr(out, " End of rsg data ####") &&
          strstr(out, "Message signed with <") && access(rsm, F_OK) != 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "x", "-U", NULL) == 0 &&
          strstr(out, "Start of rsg data") && strstr(out, "Message signed with"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "x", "-b", "-U", NULL) != 0 &&
          strstr(out, "mutually exclusive"));
    CHECK(!unlink(msgfile));
  }
  /* metadata (rnid -E, --meta-spec, --meta): without a spec every value is text, with one the values are typed
   * and the defaults fill in; --meta lists them, signer and key first, plain values before subsections */
  {
    char base[300], rsm[320], meta[320], spec[330], bad[320];
    CHECK(snprintf(base, sizeof(base), "%s/withmeta", dir) > 0 && snprintf(rsm, sizeof(rsm), "%s.rsm", base) > 0);
    CHECK(snprintf(meta, sizeof(meta), "%s/note.meta", dir) > 0 && snprintf(spec, sizeof(spec), "%s.spec", meta) > 0);
    CHECK(snprintf(bad, sizeof(bad), "%s/bad.meta", dir) > 0);
    file_bytes(meta, meta_fixture, strlen(meta_fixture));
    /* no spec file: strings all the way */
    (void)unlink(spec);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", meta, "-w", base, "-f", NULL) == 0 &&
          strstr(out, "Embedding metadata from") && !strstr(out, "using spec"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", rsm, "--meta", NULL) == 0);
    CHECK(strstr(out, "RSM Metadata\n============\n\nb  signer=") && strstr(out, "\nb  pubkey=") &&
          strstr(out, "\ns  title=Release notes\n") && strstr(out, "\ns  count=42\n") &&
          strstr(out, "\ns  tags=alpha, beta, \"gamma, delta\"") == NULL);
    CHECK(strstr(out, "\nl  tags=['alpha', 'beta', 'gamma, delta']\n") && strstr(out, "\ns  quoted=it's quoted\n") &&
          strstr(out, "\ns  empty=\n") && strstr(out, "\nl  single_list=['one']\n"));
    CHECK(strstr(out, "\nd  author:\ns    name=Test User\ns    email=test@example.com\nd    address:\ns      city=Paris\n") &&
          strstr(out, "\nd  build:\ns    number=7\n"));
    CHECK(strstr(out, "\nValidation\n==========\n\nSignature is valid, the message was signed by <") &&
          strstr(out, ">\n\nMessage\n=======\n\nhello\n"));
    /* with the spec beside it: typed values, defaults, and a section only the spec has */
    file_bytes(spec, meta_spec_fixture, strlen(meta_spec_fixture));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", meta, "-w", base, "-f", NULL) == 0 &&
          strstr(out, "using spec from"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", rsm, "--meta", NULL) == 0);
    CHECK(strstr(out, "\ni  count=42\n") && strstr(out, "\nf  ratio=1.5\n") && strstr(out, "\nu  flag=True\n") &&
          strstr(out, "\ni  missing_with_default=5\n") && strstr(out, "\nN  none_default=None\n") &&
          strstr(out, "\nl  list_default=[1, 2, 3]\n") && strstr(out, "\ns  mode=fast\n") &&
          strstr(out, "\nd  extra:\ns    note=n/a\n"));
    CHECK(strstr(out, "mode=fast\nd  author:") != NULL); /* defaults follow the file's values, then the sections */
    /* a value the spec rejects, and metadata that does not parse, stop the signing */
    /* an unquoted comma in a check: the reference fails on it, so does this */
    file_bytes(bad, "count = integer(0, 100)\n", 24);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", meta, "--meta-spec", bad, "-w", base, "-f",
                  NULL) == 254);
    file_bytes(bad, "count = 500\n", 12);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", bad, "--meta-spec", spec, "-w", base, "-f",
                  NULL) == 254);
    file_bytes(bad, "key = \"unterminated\n", 20);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", bad, "-w", base, "-f", NULL) == 254);
    file_bytes(bad, "a = 1\na = 2\n", 12);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", bad, "-w", base, "-f", NULL) == 254);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", "/nonexistent/x.meta", "-w", base, "-f",
                  NULL) == 6);
    {
      /* syntax the parser refuses (each would be an error in ConfigObj too), and spec checks that fail */
      static const char *broken[] = {"[[orphan]]\nkey = 1\n",        /* a subsection with no parent */
                                     "[a]\nx = 1\n[a]\ny = 2\n",     /* the same section twice */
                                     "[a]]\nx = 1\n",               /* mismatched brackets */
                                     "just some words\n",           /* neither a section nor key = value */
                                     "k = a,, b\n",                 /* an empty list item */
                                     "k = '''triple'''\n"};         /* unsupported here */
      static const char *spec_cases[][2] = {
          {"mode = slow\n", "mode = 'option(\"fast\", \"on\")'\n"},    /* not one of the options */
          {"x = 1\n", "y = integer\n"},                             /* required, missing, no default */
          {"x = abc\n", "x = integer\n"},                           /* not an integer */
          {"x = 1.5\n", "x = integer\n"},                           /* a float is not an integer */
          {"x = maybe\n", "x = boolean\n"},                         /* not a boolean */
          {"x = single\n", "x = list\n"},                           /* one value is not a list */
          {"x = a, b, c\n", "x = 'list(max=2)'\n"},                 /* too many items */
          {"x = toolong\n", "x = 'string(max=3)'\n"},               /* too long */
          {"[x]\ny = 1\n", "x = integer\n"},                        /* a section where a value belongs */
          {"x = 1\n", "[x]\ny = integer\n"},                        /* a value where a section belongs */
          {"x = 1\n", "x = ip_addr\n"},                             /* a check this port does not cover */
      };
      size_t k;
      for (k = 0; k < sizeof(broken) / sizeof(*broken); ++k) {
        file_bytes(bad, broken[k], strlen(broken[k]));
        CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", bad, "-w", base, "-f", NULL) == 254);
      }
      for (k = 0; k < sizeof(spec_cases) / sizeof(*spec_cases); ++k) {
        file_bytes(bad, spec_cases[k][0], strlen(spec_cases[k][0]));
        file_bytes(spec, spec_cases[k][1], strlen(spec_cases[k][1]));
        CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", bad, "--meta-spec", spec, "-w", base,
                      "-f", NULL) == 254);
      }
      /* and the cases that look odd but are fine: an unknown key passes through, bounds are inclusive */
      file_bytes(bad, "x = 100\nextra = whatever\n", 24);
      file_bytes(spec, "x = \"integer(0, 100)\"\n", 21);
      CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-S", "hello", "-E", bad, "--meta-spec", spec, "-w", base,
                    "-f", NULL) == 0);
      CHECK(ctl_run(ctl, out, sizeof(out), "id", "-V", rsm, "--meta", NULL) == 0 && strstr(out, "\ni  x=100\n") &&
            strstr(out, "\ns  extra=whatever\n"));
    }
    { /* a file anyone may have made, its metadata far longer than what is shown and with an escape sequence in it */
      static uint8_t packed[16384];
      static char shown[65536], filler[9001];
      rnc_identity signer;
      rnc_rpc_writer w;
      uint8_t digest[32], private_key[64] = {0};
      size_t size, k;
      private_key[3] = private_key[40] = 77;
      memset(filler, 'A', sizeof(filler) - 1);
      CHECK(rnc_identity_from_private(&signer, private_key) == RNC_OK && rnc_hash("hello", 5, digest) == RNC_OK);
      rnc_rpc_writer_init(&w, packed + 64, sizeof(packed) - 64);
#define S(text) CHECK(rnc_rpc_write_string(&w, text) == RNC_OK)
      CHECK(rnc_rpc_write_map(&w, 4) == RNC_OK);
      S("hashtype"); S("sha256"); S("hash");
      CHECK(rnc_rpc_write_bin(&w, digest, 32) == RNC_OK);
      S("meta");
      CHECK(rnc_rpc_write_map(&w, 5) == RNC_OK);
      S("signer");
      CHECK(rnc_rpc_write_bin(&w, signer.hash, 16) == RNC_OK);
      S("pubkey");
      CHECK(rnc_rpc_write_bin(&w, signer.public_key, 64) == RNC_OK);
      S("x");
      CHECK(rnc_rpc_write_array(&w, 41) == RNC_OK);
      S(filler);
      for (k = 0; k < 40; ++k)
        CHECK(rnc_rpc_write_uint(&w, UINT64_MAX) == RNC_OK);
      S("red\x1b[31m"); S("text\x1b[2J\xc2\x9b" "2Jend");
      S("last"); S("fine");
      S("message");
      CHECK(rnc_rpc_write_bin(&w, "hello", 5) == RNC_OK);
#undef S
      CHECK(rnc_rpc_writer_finish(&w, &size) == RNC_OK && rnc_identity_sign(&signer, packed + 64, size, packed) == RNC_OK);
      file_bytes(rsm, (const char *)packed, size + 64);
      CHECK(ctl_run(ctl, shown, sizeof(shown), "id", "-V", rsm, "--meta", NULL) == 0);
      CHECK(strstr(shown, "s  last=fine") && strstr(shown, "text") && !strchr(shown, 0x1b) && !strstr(shown, "\xc2\x9b"));
      rnc_identity_clear(&signer);
    }
    CHECK(!unlink(rsm) && !unlink(meta) && !unlink(spec) && !unlink(bad));
  }
  { /* a new key over an old file is as private as one in a new file, and a link to a file of ours is followed */
    char path[300], link_path[300];
    struct stat st;
    CHECK(snprintf(path, sizeof(path), "%s/old.key", dir) > 0 && snprintf(link_path, sizeof(link_path), "%s/link.key", dir) > 0);
    file_bytes(path, "something longer than the sixty-four bytes a key takes up, so that none of it stays", 83);
    CHECK(!chmod(path, 0644) && !symlink(path, link_path));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", path, NULL) == 11);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", path, "-f", NULL) == 0);
    CHECK(!stat(path, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0600);
    CHECK(!chmod(path, 0644) && ctl_run(ctl, out, sizeof(out), "id", "-g", link_path, "-f", NULL) == 0);
    CHECK(!stat(path, &st) && st.st_size == 64 && (st.st_mode & 0777) == 0600);
    CHECK(!lstat(link_path, &st) && S_ISLNK(st.st_mode));
    CHECK(!unlink(path) && !unlink(link_path));
  }
  /* base32 and base64 output and import (rnid -B, -b, -m, -M); the private key is the bytes 0..63 so the
   * expected text is fixed */
  {
    static const char *b32 = "AAAQEAYEAUDAOCAJBIFQYDIOB4IBCEQTCQKRMFYYDENBWHA5DYPSAIJCEMSCKJRHFAUSUKZMFUXC6MBRGIZTINJWG44DSOR3HQ6T4PY=";
    static const char *b64 = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8gISIjJCUmJygpKissLS4vMDEyMzQ1Njc4OTo7PD0-Pw==";
    char fixed[300], imported[300], pub_hex[140], cmp[4096];
    unsigned char key[64];
    unsigned k;
    rnc_identity fixed_id;
    for (k = 0; k < 64; ++k)
      key[k] = (unsigned char)k;
    CHECK(snprintf(fixed, sizeof(fixed), "%s/fixed.id", dir) > 0 && snprintf(imported, sizeof(imported), "%s/imported.id", dir) > 0);
    file_bytes(fixed, (const char *)key, 64);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", fixed, "-X", "-B", NULL) == 0 && strstr(out, b32));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", fixed, "-X", "-b", NULL) == 0 && strstr(out, b64));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", fixed, "-p", "-P", "-b", NULL) == 0 && strstr(out, b64));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", fixed, "-X", "-B", "-b", NULL) != 0); /* one format only */
    /* importing the private key in each format gives the same identity */
    CHECK(rnc_identity_from_private(&fixed_id, key) == RNC_OK);
    hex_of(fixed_id.public_key, 64, pub_hex);
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-M", b32, "-x", NULL) == 0 && strstr(cmp, pub_hex) && strstr(cmp, "base32"));
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-M", b64, "-x", NULL) == 0 && strstr(cmp, pub_hex) && strstr(cmp, "base64"));
    {
      char hexkey[140];
      hex_of(key, 64, hexkey);
      CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-M", hexkey, "-x", NULL) == 0 && strstr(cmp, pub_hex) && strstr(cmp, "hex"));
    }
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-M", fixed, "-x", NULL) == 0 && strstr(cmp, pub_hex));
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-M", "not-an-identity", "-x", NULL) == 8);
    /* a public identity imports and exports, and cannot sign */
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-m", pub_hex, "-x", NULL) == 0 && strstr(cmp, pub_hex));
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-m", pub_hex, "-p", NULL) == 0 && strstr(cmp, "Not available"));
    CHECK(ctl_run(ctl, cmp, sizeof(cmp), "id", "-m", pub_hex, "-s", data, "--raw", NULL) != 0);
    (void)imported;
    rnc_identity_clear(&fixed_id);
  }
  rnc_identity_clear(&id);
}
/* The operator tools talk to a running daemon over its authenticated RPC port
 * and manage identities offline. */
static void cli_tools(const char *exe, const char *ctl) {
  char dir[] = "/tmp/rnc-node-ctl-XXXXXX", cfg[256], keypath[256], admin[256],
       text[2048], identity[33], out[16384], reply[4096], hash[33], port_arg[16],
       control_arg[16], data_arg[16];
  unsigned port = unused_port(), control = unused_port();
  pid_t process;
  int fd, local;
  uint8_t private_key[64] = {9}, raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX],
          zero_key[65];
  size_t n, m;
  unsigned random = 41;
  rnc_identity id;
  rnc_packet packet;
  CHECK(port != control && mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(keypath, sizeof(keypath), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = "
                 "Yes\nshared_instance_type = tcp\nshared_instance_port = "
                 "%u\ninstance_control_port = %u\n[interfaces]\n[[External "
                 "TCP]]\ntype = TCPServerInterface\nlisten_ip = "
                 "127.0.0.1\nlisten_port = 0\nmode = gateway\n",
                 port, control) > 0);
  config_file(cfg, text);
  CHECK(snprintf(port_arg, sizeof(port_arg), "%u", control) > 0);
  CHECK(snprintf(data_arg, sizeof(data_arg), "%u", port) > 0);
  process = start(exe, cfg, keypath, admin, &fd);
  ready_line(fd, identity);

  /* status: text, JSON, and authentication failure */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--port", port_arg,
                "--identity", keypath, NULL) == 0);
  CHECK(strstr(out, "Shared Instance") && strstr(out, "Up") &&
        strstr(out, "Traffic") && strstr(out, "Mode      : Gateway") &&
        strstr(out, "Mode      : Internal"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--port", port_arg,
                "--identity", keypath, NULL) == 0);
  CHECK(out[0] == '{' && strstr(out, "\"interfaces\"") && strstr(out, "\"rxb\"") &&
        strstr(out, "\"hash\": \""));
  /* a name filter, sorting and reversing */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "External", "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        strstr(out, "External") && !strstr(out, "Shared Instance"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "no-such-interface", "--port", port_arg,
                "--identity", keypath, NULL) == 0 && !strstr(out, "Status"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-s", "traffic", "--port", port_arg,
                "--identity", keypath, NULL) == 0 && strstr(out, "Shared Instance"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-s", "rate", "-r", "--port", port_arg,
                "--identity", keypath, NULL) == 0 && strstr(out, "External"));
  {
    char first[8192];
    char *a, *b;
    CHECK(ctl_run(ctl, first, sizeof(first), "status", "-s", "rate", "--port", port_arg,
                  "--identity", keypath, NULL) == 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-s", "rate", "-r", "--port", port_arg,
                  "--identity", keypath, NULL) == 0);
    /* the two interfaces have different rates, so -r puts them the other way round */
    a = strstr(first, "Shared Instance");
    b = strstr(first, "External");
    CHECK(a && b);
    CHECK((a < b) != (strstr(out, "Shared Instance") < strstr(out, "External")));
  }
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-s", "bogus", "--port", port_arg,
                "--identity", keypath, NULL) != 0);
  memset(zero_key, '0', 64);
  zero_key[64] = 0;
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--port", port_arg,
                "--rpc-key", (char *)zero_key, NULL) != 0);
  (void)control_arg;

  /* path: feed one announce through the shared instance */
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-t", "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        !strstr(out, "hop"));
  local = tcp_connect(port);
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK &&
        rnc_announce_create(&id, "reticulum_c.ctl.test", NULL, 0,
                            (uint64_t)time(NULL), rng, &random,
                            &packet) == RNC_OK);
  hex_of(packet.destination, 16, hash);
  CHECK(rnc_packet_encode(&packet, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed),
                              &m) == RNC_OK);
  CHECK(write(local, framed, m) == (ssize_t)m);
  wait_for(admin, "ROUTES", hash, 5, reply, sizeof(reply));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-t", "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        strstr(out, hash) && strstr(out, "hop"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", hash, "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        strstr(out, hash) && strstr(out, "hop"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-j", "-t", "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        out[0] == '[' && strstr(out, "\"hops\""));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-t", "-m", "5", "--port",
                port_arg, "--identity", keypath, NULL) == 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "path",
                "00000000000000000000000000000000", "-w", "1", "--port", port_arg, "--data-port", data_arg,
                "--identity", keypath, NULL) == 1 &&
        strstr(out, "requested") && strstr(out, "Path not found"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "nothex", "--port", port_arg,
                "--identity", keypath, NULL) != 0);

  /* rate table, then drop a path, drop everything via a next hop, drop the announce queues */
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-r", "--port", port_arg,
                "--identity", keypath, NULL) == 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-d", hash, "--port", port_arg,
                "--identity", keypath, NULL) == 0 && strstr(out, "Dropped path"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", hash, "-w", "1", "--port", port_arg, "--data-port", data_arg,
                "--identity", keypath, NULL) == 1 && strstr(out, "Path not found"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-d", hash, "--port", port_arg,
                "--identity", keypath, NULL) == 1 && strstr(out, "No path"));
  CHECK(rnc_announce_create(&id, "reticulum_c.ctl.test", NULL, 0,
                            (uint64_t)time(NULL) + 1, rng, &random,
                            &packet) == RNC_OK);
  CHECK(rnc_packet_encode(&packet, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed),
                              &m) == RNC_OK);
  CHECK(write(local, framed, m) == (ssize_t)m);
  wait_for(admin, "ROUTES", hash, 5, reply, sizeof(reply));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-x", hash, "--port", port_arg,
                "--identity", keypath, NULL) == 0 && strstr(out, "Dropped 1 path"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", hash, "-w", "1", "--port", port_arg, "--data-port", data_arg,
                "--identity", keypath, NULL) == 1);
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-D", "--port", port_arg,
                "--identity", keypath, NULL) == 0 && strstr(out, "announce"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-d", "--port", port_arg,
                "--identity", keypath, NULL) != 0); /* -d needs a destination */

  /* a path request: ctl asks the instance as a local client would, the instance asks its other interfaces, and a
   * peer on one of them answers with the announce */
  {
    int world_fd = tcp_connect(admin_status(admin)), pipefd[2], status, got_request = 0, tries;
    uint8_t other_key[64] = {0}, req_raw[RNC_MAX_MTU], req_framed[RNC_HOST_FRAME_MAX], req_decoded[RNC_MAX_FRAME];
    unsigned other_random = 77;
    rnc_identity other;
    rnc_packet other_packet, request;
    rnc_host_framer framer = {0};
    char other_hash[33], text_out[4096];
    size_t used = 0, cnt, fm;
    pid_t tool;
    other_key[10] = 0x5a;
    other_key[40] = 0x5a;
    CHECK(rnc_identity_from_private(&other, other_key) == RNC_OK &&
          rnc_announce_create(&other, "reticulum_c.ctl.requested", NULL, 0, (uint64_t)time(NULL), rng, &other_random,
                              &other_packet) == RNC_OK);
    hex_of(other_packet.destination, 16, other_hash);
    CHECK(!pipe(pipefd));
    tool = fork();
    CHECK(tool >= 0);
    if (!tool) {
      close(pipefd[0]);
      CHECK(dup2(pipefd[1], STDOUT_FILENO) >= 0);
      close(pipefd[1]);
      execl(ctl, ctl, "path", other_hash, "-w", "8", "--port", port_arg, "--data-port", data_arg, "--identity", keypath,
            (char *)NULL);
      _exit(127);
    }
    close(pipefd[1]);
    for (tries = 0; tries < 80 && !got_request; ++tries) {
      struct pollfd pf = {world_fd, POLLIN, 0};
      CHECK(poll(&pf, 1, 100) >= 0);
      if (pf.revents & POLLIN) {
        ssize_t sz = read(world_fd, req_framed, sizeof(req_framed));
        size_t q;
        uint8_t command;
        CHECK(sz > 0);
        for (q = 0; q < (size_t)sz; ++q)
          if (rnc_host_frame_feed(&framer, RNC_HOST_HDLC, req_framed[q], &command, req_decoded, sizeof(req_decoded),
                                  &cnt) == RNC_OK &&
              rnc_packet_decode(req_decoded, cnt, &request) == RNC_OK && (request.flags & 3u) == RNC_DATA &&
              request.data_size >= 16 && !memcmp(request.data, other_packet.destination, 16))
            got_request = 1;
      }
    }
    CHECK(got_request); /* the instance passed the request on to its other interface */
    CHECK(rnc_packet_encode(&other_packet, req_raw, sizeof(req_raw), &cnt) == RNC_OK &&
          rnc_host_frame_encode(RNC_HOST_HDLC, 0, req_raw, cnt, req_framed, sizeof(req_framed), &fm) == RNC_OK);
    CHECK(write(world_fd, req_framed, fm) == (ssize_t)fm);
    for (;;) {
      ssize_t sz = read(pipefd[0], text_out + used, sizeof(text_out) - 1 - used);
      if (sz <= 0)
        break;
      used += (size_t)sz;
    }
    text_out[used] = 0;
    close(pipefd[0]);
    CHECK(reap(tool, &status) == tool && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(strstr(text_out, "requested") && strstr(text_out, "Path found, destination") && strstr(text_out, other_hash) &&
          strstr(text_out, "is 1 hop away via"));
    /* the instance counted the request it sent to the world interface */
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--port", port_arg, "--identity", keypath, NULL) == 0);
    {
      const char *at;
      int sent_requests = 0;
      for (at = out; (at = strstr(at, "\"ptxc\": ")); at += 8)
        if (at[8] >= '1' && at[8] <= '9')
          sent_requests = 1;
      CHECK(sent_requests);
    }
    close(world_fd);
  }

  /* every sort key of the reference is accepted, and the rates the daemon samples on its own are in the statistics */
  {
    static const char *keys[] = {"rate", "traffic", "rx", "tx", "rxs", "txs", "anns", "arx", "atx", "arxc", "atxc",
                                 "held", "prx", "ptx", "prxc", "ptxc", "pvs", "ivs", "flt", "gravity", "g",
                                 "txdrp", "txdrb", "txbuf", "ANNOUNCES"};
    size_t k;
    for (k = 0; k < sizeof(keys) / sizeof(*keys); ++k)
      CHECK(ctl_run(ctl, out, sizeof(out), "status", "-s", keys[k], "--port", port_arg, "--identity", keypath,
                    NULL) == 0 && strstr(out, "Shared Instance"));
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--port", port_arg, "--identity", keypath, NULL) == 0);
    CHECK(strstr(out, "\"incoming_pr_frequency\"") && strstr(out, "\"rxs\""));
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-s", "bogus", "--port", port_arg, "--identity", keypath, NULL) != 0);
  }

  /* rnid -a: the announce of an identity's destination goes out of the instance's other interfaces */
  {
    char idfile[300], dest_text[40], *at;
    int world_fd = tcp_connect(admin_status(admin)), seen = 0, tries;
    uint8_t raw_in[RNC_MAX_MTU * 2], decoded[RNC_MAX_FRAME];
    rnc_host_framer framer = {0};
    CHECK(snprintf(idfile, sizeof(idfile), "%s/announcer.id", dir) > 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-g", idfile, NULL) == 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-a", "example.rnid.test", "--data-port", data_arg, NULL) == 0);
    at = strstr(out, "Announcing example.rnid.test destination <");
    CHECK(at && sscanf(at, "Announcing example.rnid.test destination <%32[0-9a-f]>", dest_text) == 1);
    for (tries = 0; tries < 60 && !seen; ++tries) {
      struct pollfd pf = {world_fd, POLLIN, 0};
      CHECK(poll(&pf, 1, 100) >= 0);
      if (pf.revents & POLLIN) {
        ssize_t sz = read(world_fd, raw_in, sizeof(raw_in));
        size_t q, cnt;
        uint8_t command;
        CHECK(sz > 0);
        for (q = 0; q < (size_t)sz; ++q)
          if (rnc_host_frame_feed(&framer, RNC_HOST_HDLC, raw_in[q], &command, decoded, sizeof(decoded), &cnt) == RNC_OK) {
            rnc_packet got;
            rnc_announce verified;
            char got_hex[33];
            if (rnc_packet_decode(decoded, cnt, &got) == RNC_OK && (got.flags & 3u) == RNC_ANNOUNCE &&
                rnc_announce_verify(&got, &verified) == RNC_OK) {
              hex_of(got.destination, 16, got_hex);
              if (!strcmp(got_hex, dest_text))
                seen = 1;
            }
          }
      }
    }
    CHECK(seen);
    /* refusals: no dot in the aspects, no private key, no instance there */
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-a", "nodot", "--data-port", data_arg, NULL) == 9 &&
          strstr(out, "Invalid destination aspects"));
    CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-a", "example.x", "--data-port", "1", NULL) == 254 &&
          strstr(out, "An error ocurred while attempting to send the announce"));
    close(world_fd);
    CHECK(!unlink(idfile));
  }

  /* -l: the link table footer */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-l", "--port", port_arg, "--identity", keypath, NULL) == 0 &&
        strstr(out, "in link table"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--port", port_arg, "--identity", keypath, NULL) == 0 &&
        !strstr(out, "in link table"));

  /* -m: monitor mode redraws until it is stopped */
  {
    int pipefd[2], status;
    pid_t tool;
    char text_out[16384];
    size_t used = 0, redraws = 0;
    const char *at;
    uint64_t end;
    CHECK(!pipe(pipefd));
    tool = fork();
    CHECK(tool >= 0);
    if (!tool) {
      close(pipefd[0]);
      CHECK(dup2(pipefd[1], STDOUT_FILENO) >= 0);
      close(pipefd[1]);
      execl(ctl, ctl, "status", "-m", "-I", "0.3", "--port", port_arg, "--identity", keypath, (char *)NULL);
      _exit(127);
    }
    close(pipefd[1]);
    end = now_ms() + 8000;
    while (now_ms() < end && redraws < 3) {
      struct pollfd pf = {pipefd[0], POLLIN, 0};
      CHECK(poll(&pf, 1, 200) >= 0);
      if (pf.revents & POLLIN) {
        ssize_t sz = read(pipefd[0], text_out + used, sizeof(text_out) - 1 - used);
        CHECK(sz > 0);
        used += (size_t)sz;
        text_out[used] = 0;
        redraws = 0;
        for (at = text_out; (at = strstr(at, "\033[H\033[J")); at += 6)
          ++redraws;
      }
    }
    CHECK(kill(tool, SIGTERM) == 0 && reap(tool, &status) == tool);
    close(pipefd[0]);
    CHECK(redraws >= 3 && strstr(text_out, "Shared Instance"));
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-I", "0", "--port", port_arg, "--identity", keypath, NULL) != 0);
  }

  /* blackhole list/add/remove through the RPC */
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-b", "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        !strstr(out, "22222222"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-B",
                "22222222222222222222222222222222", "--reason", "ctl test",
                "--port", port_arg, "--identity", keypath, NULL) == 0);
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(strstr(reply, "22222222222222222222222222222222") &&
        strstr(reply, "reason=ctl test"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-b", "--port", port_arg,
                "--identity", keypath, NULL) == 0 &&
        strstr(out, "22222222222222222222222222222222") &&
        strstr(out, "ctl test"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-U",
                "22222222222222222222222222222222", "--port", port_arg,
                "--identity", keypath, NULL) == 0);
  admin_command(admin, "BLACKHOLES", reply, sizeof(reply));
  CHECK(!strncmp(reply, "EMPTY", 5));

  /* usage errors */
  CHECK(ctl_run(ctl, out, sizeof(out), NULL) != 0);
  CHECK(ctl_run(ctl, out, sizeof(out), "frobnicate", NULL) != 0);
  close(local);
  stop(process, fd);
  cli_tools_id(ctl, dir);
  rnc_identity_clear(&id);
  remove_tree(dir);
  puts("cli tool tests passed");
}

/* The identity commands interoperate with the reference rnid: same hashes,
 * our raw signature validates there, and encrypted files cross both ways. */
static void cli_id_reference(const char *ctl, const char *reference,
                             const char *python) {
  char dir[] = "/tmp/rnc-ctl-ref-XXXXXX", cfgdir[300], cfgfile[320], idfile[300],
       data[300], sig[320], enc[320], dec[320], out[8192], ours[8192], buf[256],
       hex[40];
  const char *text = "cross-implementation payload";
  rnc_identity id;
  uint8_t private_key[64];
  char *ref_args[16];
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfgdir, sizeof(cfgdir), "%s/cfg", dir) > 0 && !mkdir(cfgdir, 0700));
  CHECK(snprintf(cfgfile, sizeof(cfgfile), "%s/config", cfgdir) > 0);
  config_file(cfgfile, "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                       "[interfaces]\n");
  CHECK(snprintf(idfile, sizeof(idfile), "%s/tool.id", dir) > 0);
  CHECK(snprintf(data, sizeof(data), "%s/payload", dir) > 0);
  CHECK(snprintf(sig, sizeof(sig), "%s.rsg", data) > 0);
  CHECK(snprintf(enc, sizeof(enc), "%s.rfe", data) > 0);
  CHECK(snprintf(dec, sizeof(dec), "%s/decrypted", dir) > 0);
  file_bytes(data, text, strlen(text));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-g", idfile, NULL) == 0);
  CHECK(file_read(idfile, buf, sizeof(buf)) == 64);
  memcpy(private_key, buf, 64);
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK);
  hex_of(id.hash, 16, hex);
  /* reference reads our identity file and agrees on the hash and aspect hash */
  ref_args[0] = "--config"; ref_args[1] = cfgdir; ref_args[2] = "-i";
  ref_args[3] = idfile; ref_args[4] = "-p"; ref_args[5] = "-H";
  ref_args[6] = "example.aspect"; ref_args[7] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out,
                 sizeof(out));
  CHECK(strstr(out, hex));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-H",
                "example.aspect", NULL) == 0);
  {
    uint8_t name_hash[10], dest[16];
    char want[40];
    CHECK(rnc_destination_hash("example.aspect", &id, name_hash, dest) == RNC_OK);
    hex_of(dest, 16, want);
    CHECK(strstr(out, want) && strstr(ours, want));
  }
  /* reference validates our raw signature */
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-s", data, "--raw",
                NULL) == 0);
  ref_args[4] = "-V"; ref_args[5] = sig; ref_args[6] = "-r"; ref_args[7] = data;
  ref_args[8] = "--raw"; ref_args[9] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out,
                 sizeof(out));
  CHECK(strstr(out, "Signature is valid"));
  /* reference signs, ours validates */
  CHECK(!unlink(sig));
  ref_args[4] = "-s"; ref_args[5] = data; ref_args[6] = "--raw"; ref_args[7] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out,
                 sizeof(out));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-V", sig, "-r",
                data, "--raw", NULL) == 0 &&
        strstr(ours, "is valid"));
  /* envelopes: the reference validates ours, and ours validates the reference's */
  CHECK(!unlink(sig));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-s", data, NULL) == 0);
  ref_args[4] = "-V"; ref_args[5] = sig; ref_args[6] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
  CHECK(strstr(out, "Signature is valid") && strstr(out, hex));
  CHECK(!unlink(sig));
  ref_args[4] = "-i"; ref_args[5] = idfile; ref_args[6] = "-s"; ref_args[7] = data; ref_args[8] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-V", sig, NULL) == 0 && strstr(ours, "Signature is valid") && strstr(ours, hex));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-V", sig, NULL) == 0);
  CHECK(!unlink(sig));
  ref_args[4] = "-p"; ref_args[5] = "-H"; ref_args[6] = "example.aspect"; ref_args[7] = NULL;
  ref_args[2] = "-i"; ref_args[3] = idfile;
  /* metadata: the same file (with and without its spec) signed by ours and by the reference gives the same
   * bytes, signature included, and --meta prints the same text */
  {
    char meta[320], spec[330], ours_rsm[340], ref_rsm[340], ours_base[330], ref_base[330], a[4096], b[4096];
    size_t pass;
    CHECK(snprintf(meta, sizeof(meta), "%s/diff.meta", dir) > 0 && snprintf(spec, sizeof(spec), "%s.spec", meta) > 0);
    CHECK(snprintf(ours_base, sizeof(ours_base), "%s/diff_ours", dir) > 0 &&
          snprintf(ref_base, sizeof(ref_base), "%s/diff_ref", dir) > 0);
    CHECK(snprintf(ours_rsm, sizeof(ours_rsm), "%s.rsm", ours_base) > 0 && snprintf(ref_rsm, sizeof(ref_rsm), "%s.rsm", ref_base) > 0);
    /* passes: the first fixture without and with its spec, then the awkward one without and with its spec */
    for (pass = 0; pass < 4; ++pass) {
      char ours_bytes[4096], ref_bytes[4096];
      size_t n_ours, n_ref;
      const char *from_ours, *from_ref;
      if (pass == 0 || pass == 2) {
        const char *text = pass == 0 ? meta_fixture : meta_edge_fixture;
        file_bytes(meta, text, strlen(text));
        (void)unlink(spec);
      } else {
        const char *text = pass == 1 ? meta_spec_fixture : meta_edge_spec_fixture;
        file_bytes(spec, text, strlen(text));
      }
      (void)unlink(ours_rsm);
      (void)unlink(ref_rsm);
      CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-S", "hello", "-E", meta, "-w", ours_base, NULL) == 0);
      ref_args[4] = "-S"; ref_args[5] = "hello"; ref_args[6] = "-E"; ref_args[7] = meta;
      ref_args[8] = "-w"; ref_args[9] = ref_base; ref_args[10] = NULL;
      reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
      n_ours = file_read(ours_rsm, ours_bytes, sizeof(ours_bytes));
      n_ref = file_read(ref_rsm, ref_bytes, sizeof(ref_bytes));
      if (n_ours != n_ref || memcmp(ours_bytes, ref_bytes, n_ours))
        fprintf(stderr, "metadata pass %zu: ours %zu bytes, reference %zu bytes, differ\n", pass, n_ours, n_ref);
      CHECK(n_ours > 100 && n_ours == n_ref && !memcmp(ours_bytes, ref_bytes, n_ours));
      /* the display: ours reads the reference's file and the reference reads ours; same text from "RSM Metadata" */
      CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-V", ref_rsm, "--meta", NULL) == 0);
      ref_args[4] = "-V"; ref_args[5] = ours_rsm; ref_args[6] = "--meta"; ref_args[7] = NULL;
      reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
      from_ours = strstr(ours, "RSM Metadata");
      from_ref = strstr(out, "RSM Metadata");
      CHECK(from_ours && from_ref);
      snprintf(a, sizeof(a), "%s", from_ours);
      snprintf(b, sizeof(b), "%s", from_ref);
      if (strcmp(a, b))
        fprintf(stderr, "--meta text differs (pass %zu):\n--- ours\n%s--- reference\n%s\n", pass, a, b);
      CHECK(!strcmp(a, b));
    }
    CHECK(!unlink(meta) && !unlink(spec) && !unlink(ours_rsm) && !unlink(ref_rsm));
  }
  /* the text form of a signature, for each encoding, for a file and for a message: the same bytes as the reference's */
  {
    static const char *const flags[] = {"-F", "-B", "-b", "-U"};
    size_t f;
    char a[8192], b[8192];
    for (f = 0; f < sizeof(flags) / sizeof(*flags); ++f) {
      ref_args[4] = "-s"; ref_args[5] = data; ref_args[6] = (char *)flags[f]; ref_args[7] = NULL;
      CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-s", data, flags[f], NULL) == 0);
      reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
      snprintf(a, sizeof(a), "%s", ours);
      snprintf(b, sizeof(b), "%s", out);
      if (strcmp(a, b))
        fprintf(stderr, "signature text %s differs\n--- ours\n%s--- reference\n%s\n", flags[f], a, b);
      CHECK(!strcmp(a, b) && strstr(a, "#### Start of rsg data ") && strstr(a, " End of rsg data ####"));
      CHECK(access(sig, F_OK) != 0); /* nothing was written */
      ref_args[4] = "-S"; ref_args[5] = "a message to sign, long enough to need more than one row of text output";
      ref_args[6] = (char *)flags[f]; ref_args[7] = NULL;
      CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-S",
                    "a message to sign, long enough to need more than one row of text output", flags[f], NULL) == 0);
      reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
      snprintf(a, sizeof(a), "%s", ours);
      snprintf(b, sizeof(b), "%s", out);
      if (strcmp(a, b))
        fprintf(stderr, "message text %s differs\n--- ours\n%s--- reference\n%s\n", flags[f], a, b);
      CHECK(!strcmp(a, b));
    }
    ref_args[4] = "-p"; ref_args[5] = "-H"; ref_args[6] = "example.aspect"; ref_args[7] = NULL;
  }
  /* signed messages: the reference validates ours, and ours validates the reference's */
  {
    char base[320], rsm[340];
    CHECK(snprintf(base, sizeof(base), "%s/refnote", dir) > 0 && snprintf(rsm, sizeof(rsm), "%s.rsm", base) > 0);
    CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-S", "hello from ours", "-w", base, NULL) == 0);
    ref_args[4] = "-V"; ref_args[5] = rsm; ref_args[6] = NULL;
    reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
    CHECK(strstr(out, "Signature is valid") && strstr(out, hex) && strstr(out, "hello from ours"));
    CHECK(!unlink(rsm));
    ref_args[4] = "-S"; ref_args[5] = "hello from the reference"; ref_args[6] = "-w"; ref_args[7] = base;
    ref_args[8] = NULL;
    reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out, sizeof(out));
    CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-V", rsm, NULL) == 0 && strstr(ours, "hello from the reference") &&
          strstr(ours, hex));
    CHECK(!unlink(rsm));
  }
  /* ours encrypts, reference decrypts */
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-e", data, NULL) == 0);
  ref_args[4] = "-d"; ref_args[5] = enc; ref_args[6] = "-w"; ref_args[7] = dec;
  ref_args[8] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out,
                 sizeof(out));
  CHECK(file_read(dec, buf, sizeof(buf)) == strlen(text) &&
        !memcmp(buf, text, strlen(text)));
  /* reference encrypts, ours decrypts */
  CHECK(!unlink(enc) && !unlink(dec));
  ref_args[4] = "-e"; ref_args[5] = data; ref_args[6] = NULL;
  reference_tool(python, reference, "RNS.Utilities.rnid", ref_args, out,
                 sizeof(out));
  CHECK(ctl_run(ctl, ours, sizeof(ours), "id", "-i", idfile, "-d", enc, "-w",
                dec, NULL) == 0);
  CHECK(file_read(dec, buf, sizeof(buf)) == strlen(text) &&
        !memcmp(buf, text, strlen(text)));
  rnc_identity_clear(&id);
  remove_tree(dir);
  puts("cli id reference tests passed");
}

/* The reference's TCP client names a tunnel when it connects. After it leaves
 * and comes back (same identity, same interface) this daemon restores the path
 * it had learned, without a new announce. */
static int path_within(const char *admin, const char *hash, unsigned seconds) {
  unsigned w;
  for (w = 0; w < seconds * 10; ++w) {
    struct timespec t = {0, 100000000};
    if (admin_has_path(admin, hash))
      return 1;
    nanosleep(&t, NULL);
  }
  return 0;
}
static const char *reference_tunnel_peer =
    "import RNS, sys, time\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=1)\n"
    "if sys.argv[2] == 'announce':\n"
    "    i = RNS.Identity()\n"
    "    d = RNS.Destination(i, RNS.Destination.IN, RNS.Destination.SINGLE,\n"
    "                        'reticulum_c', 'tunnel')\n"
    "    print(d.hexhash, flush=True)\n"
    "    end = time.time() + float(sys.argv[3])\n"
    "    while time.time() < end:\n"
    "        d.announce()\n"
    "        time.sleep(1)\n"
    "else:\n"
    "    print('idle', flush=True)\n"
    "    time.sleep(float(sys.argv[3]))\n";
static void tunnel_reference(const char *exe, const char *reference,
                             const char *python) {
  char dir[] = "/tmp/rnc-tunnel-ref-XXXXXX", rdir[256], rcfg[256], cfg[256],
       key[256], admin[256], text[1024], id[33], hash[33], reply[4096];
  unsigned port = unused_port(), waited;
  int fd, pfd;
  pid_t daemon, peer;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  /* a stable transport identity is what makes the tunnel the same one again;
   * the reference only keeps it across runs when transport is enabled */
  write_config(rcfg,
               "[reticulum]\nenable_transport = True\nshare_instance = No\n"
               "[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
               "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
               port);
  write_config(cfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
               "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\nlisten_ip = "
               "127.0.0.1\nlisten_port = %u\n",
               port);
  daemon = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  /* first visit: announce a destination */
  {
    int fds[2];
    size_t n = 0;
    char out[2048];
    CHECK(!pipe(fds));
    peer = fork();
    CHECK(peer >= 0);
    if (!peer) {
      close(fds[0]);
      CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
      close(fds[1]);
      CHECK(!set_announcer_path(reference));
      execl(python, python, "-c", reference_tunnel_peer, rdir, "announce", "40",
            (char *)NULL);
      _exit(127);
    }
    close(fds[1]);
    pfd = fds[0];
    out[0] = 0;
    hash[0] = 0;
    for (waited = 0; waited < 300 && !hash[0]; ++waited) {
      struct pollfd pf = {pfd, POLLIN, 0};
      size_t at;
      CHECK(poll(&pf, 1, 100) >= 0);
      if (pf.revents & POLLIN) {
        ssize_t got = read(pfd, out + n, sizeof(out) - 1 - n);
        CHECK(got >= 0);
        n += (size_t)got;
        out[n] = 0;
      }
      /* a line made of exactly 32 hex digits is the destination hash */
      for (at = 0; at + 32 <= n && !hash[0]; ++at) {
        size_t k;
        if (at && out[at - 1] != '\n')
          continue;
        for (k = 0; k < 32 && strchr("0123456789abcdef", out[at + k]); ++k) {
        }
        if (k == 32 && (at + 32 == n || out[at + 32] == '\n')) {
          memcpy(hash, out + at, 32);
          hash[32] = 0;
        }
      }
    }
    CHECK(hash[0]);
  }
  CHECK(path_within(admin, hash, 20));
  admin_command(admin, "TUNNELS", reply, sizeof(reply));
  CHECK(strstr(reply, "tunnel id=") && strstr(reply, "paths=1"));
  /* the peer leaves: the path through its connection goes, the tunnel keeps it */
  (void)kill(peer, SIGKILL);
  CHECK(reap(peer, NULL) == peer);
  close(pfd);
  for (waited = 0; waited < 200 && admin_has_path(admin, hash); ++waited) {
    struct timespec t = {0, 100000000};
    nanosleep(&t, NULL);
  }
  CHECK(!admin_has_path(admin, hash));
  admin_command(admin, "TUNNELS", reply, sizeof(reply));
  CHECK(strstr(reply, "interface=0 paths=1"));
  /* second visit, same identity and interface, no announce this time */
  {
    int devnull;
    peer = fork();
    CHECK(peer >= 0);
    if (!peer) {
      devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        (void)dup2(devnull, STDOUT_FILENO);
        (void)dup2(devnull, STDERR_FILENO);
      }
      CHECK(!set_announcer_path(reference));
      execl(python, python, "-c", reference_tunnel_peer, rdir, "idle", "40",
            (char *)NULL);
      _exit(127);
    }
  }
  for (waited = 0; waited < 300 && !admin_has_path(admin, hash); ++waited) {
    struct timespec t = {0, 100000000};
    nanosleep(&t, NULL);
  }
  CHECK(admin_has_path(admin, hash));
  admin_command(admin, "TUNNELS", reply, sizeof(reply));
  CHECK(!strstr(reply, "interface=0 "));
  (void)kill(peer, SIGKILL);
  CHECK(reap(peer, NULL) == peer);
  stop(daemon, fd);
  remove_tree(dir);
  puts("unmodified RNS tunnel restored its path in this daemon");
}
/* The tunnel table is saved with the state and brings a returning peer's path
 * back after a restart of the receiving daemon. */
static void tunnel_persistence(const char *exe) {
  char dir[] = "/tmp/rnc-node-tun-XXXXXX", acfg[256], akey[256], aadmin[256],
       bcfg[256], bkey[256], badmin[256], bstate[256], aid[33], bid[33],
       dest_hex[33], reply[2048], tunnels_file[300];
  unsigned port = unused_port(), k;
  int afd, bfd, keyfd;
  pid_t a, b;
  uint8_t private_key[64], name_hash[10], destination[16];
  rnc_identity a_identity = {0};
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0);
  CHECK(snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0);
  CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0);
  CHECK(snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
  CHECK(snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0);
  CHECK(snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
  CHECK(snprintf(bstate, sizeof(bstate), "%s/b.state", dir) > 0);
  CHECK(snprintf(tunnels_file, sizeof(tunnels_file), "%s.tunnels", bstate) > 0);
  write_config(bcfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
               "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\nlisten_ip = "
               "127.0.0.1\nlisten_port = %u\n",
               port);
  /* A connects as a client (so it names a tunnel) and announces on a
   * discoverable interface; its discovery destination is the path we follow */
  write_config(acfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
               "discovery_job_interval = 1\n[interfaces]\n[[Up]]\ntype = "
               "TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port = %u\n"
               "reconnect_wait = 1\n[[Public]]\ntype = BackboneInterface\n"
               "listen_ip = 127.0.0.1\nport = 0\ndiscoverable = yes\n"
               "discovery_name = Tunnel Source\ndiscovery_stamp_value = 8\n"
               "reachable_on = 127.0.0.1\nannounce_interval_seconds = 2\n",
               port);
  b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
  ready_line(bfd, bid);
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  keyfd = open(akey, O_RDONLY);
  CHECK(keyfd >= 0 && read(keyfd, private_key, 64) == 64);
  close(keyfd);
  CHECK(rnc_identity_from_private(&a_identity, private_key) == RNC_OK);
  CHECK(rnc_destination_hash("rnstransport.discovery.interface", &a_identity,
                             name_hash, destination) == RNC_OK);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(dest_hex + 2 * k, 3, "%02x", destination[k]) == 2);
  CHECK(path_within(badmin, dest_hex, 30));
  admin_command(badmin, "TUNNELS", reply, sizeof(reply));
  CHECK(strstr(reply, "tunnel id=") && strstr(reply, "paths=1"));
  admin_command(badmin, "SAVE", reply, sizeof(reply));
  CHECK(!strncmp(reply, "OK", 2));
  CHECK(!stat(tunnels_file, &st) && (st.st_mode & 0777) == 0600);
  /* B restarts while A is away: the table is back, with no interface */
  stop(a, afd);
  stop(b, bfd);
  b = start_with_state(exe, bcfg, bkey, badmin, bstate, &bfd);
  ready_line(bfd, bid);
  admin_command(badmin, "TUNNELS", reply, sizeof(reply));
  CHECK(strstr(reply, "interface=0 paths=1"));
  CHECK(!admin_has_path(badmin, dest_hex));
  /* A returns (same identity and interface): its path is back before its next
   * announce could have arrived */
  a = start(exe, acfg, akey, aadmin, &afd);
  ready_line(afd, aid);
  CHECK(path_within(badmin, dest_hex, 30));
  stop(a, afd);
  stop(b, bfd);
  remove_tree(dir);
  puts("node tunnel persistence tests passed");
}
/* ---- destination stamps in the node daemon (RNS 1.6) ---------------------------------------------------- */
/* Asks the daemon over TCP for a path to `dest` and returns the announce it answers with; *ext says whether it
 * carries a stamp extension (and fills it). 0 when no answer arrives in `seconds`. */
static int ask_path(unsigned port, const uint8_t dest[16], unsigned seconds, rnc_announce *answer, rnc_netstamp_ext *ext,
                    int *stamped) {
  rnc_packet request;
  uint8_t tag[16], raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX], in[512], decoded[RNC_MAX_FRAME + 1u], command;
  size_t n, m, k, got, written;
  rnc_host_framer framer = {0};
  unsigned tries;
  int fd = tcp_connect(port), found = 0;
  *stamped = 0;
  CHECK(fd >= 0);
  for (k = 0; k < sizeof(tag); ++k)
    tag[k] = (uint8_t)(rand() >> 8);
  CHECK(rnc_path_request_create(dest, NULL, tag, sizeof(tag), &request) == RNC_OK);
  CHECK(rnc_packet_encode(&request, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
  CHECK(write(fd, framed, m) == (ssize_t)m);
  for (tries = 0; tries < seconds * 20 && !found; ++tries) {
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 50) >= 0);
    if (!(p.revents & POLLIN))
      continue;
    {
      ssize_t r = read(fd, in, sizeof(in));
      if (r <= 0)
        break;
      for (got = 0; got < (size_t)r && !found; ++got)
        if (rnc_host_frame_feed(&framer, RNC_HOST_HDLC, in[got], &command, decoded, sizeof(decoded), &written) == RNC_OK) {
          rnc_packet p2;
          if (rnc_packet_decode(decoded, written, &p2) == RNC_OK && (p2.flags & 3u) == RNC_ANNOUNCE &&
              !memcmp(p2.destination, dest, 16) && rnc_announce_verify(&p2, answer) == RNC_OK) {
            *stamped = rnc_netstamp_ext_parse(answer->app_data, answer->app_size, ext);
            found = 1;
          }
        }
    }
  }
  close(fd);
  return found;
}
static void stamper_config(const char *cfg, unsigned port, unsigned value) {
  write_config(cfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\nrespond_to_probes = Yes\n"
               "[stamps]\ndestination_value = %u\nmax_workers = 2\n"
               "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
               value, port);
}
static void load_probe_destination(const char *keyfile, uint8_t dest[16], uint8_t public_key[64], uint8_t name_hash[10]) {
  uint8_t private_key[64];
  rnc_identity id;
  int fd = open(keyfile, O_RDONLY);
  CHECK(fd >= 0 && read(fd, private_key, 64) == 64);
  close(fd);
  CHECK(rnc_identity_from_private(&id, private_key) == RNC_OK);
  CHECK(rnc_destination_hash("rnstransport.probe", &id, name_hash, dest) == RNC_OK);
  memcpy(public_key, id.public_key, 64);
}
static void stamper(const char *exe) {
  char dir[] = "/tmp/rnc-node-stp-XXXXXX", cfg[256], key[256], admin[256], state[256], id[33];
  unsigned port = unused_port(), tries;
  int fd, stamped = 0;
  pid_t p;
  uint8_t dest[16], pub[64], name_hash[10], material[90], first[14];
  rnc_announce answer;
  rnc_netstamp_ext ext;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(state, sizeof(state), "%s/state", dir) > 0);
  stamper_config(cfg, port, 10);
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  load_probe_destination(key, dest, pub, name_hash);
  rnc_netstamp_announce_material(dest, pub, name_hash, material);
  /* The search runs in the background, at a lowered priority and for a random time; the path response carries
   * the stamp once it is found. An unstamped answer comes back at once, so the wait is a time, not a count. */
  for (tries = 0; tries < 300 && !stamped; ++tries) {
    (void)ask_path(port, dest, 1, &answer, &ext, &stamped);
    if (!stamped)
      CHECK(poll(NULL, 0, 100) == 0);
  }
  CHECK(stamped && ext.link_cost == 12.5);
  CHECK(rnc_netstamp_valid(material, sizeof(material), ext.stamp, sizeof(ext.stamp), 10.0));
  memcpy(first, ext.stamp, sizeof(first));
  /* restarted, the same stamp is there at once: it was persisted, nothing is searched again */
  stop(p, fd);
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  CHECK(ask_path(port, dest, 5, &answer, &ext, &stamped) && stamped && !memcmp(ext.stamp, first, sizeof(first)));
  stop(p, fd);
  remove_tree(dir);
  puts("node stamper tests passed");
}
/* A search that cannot finish (cost 40) must not hold up shutdown. */
static void stamper_shutdown(const char *exe) {
  char dir[] = "/tmp/rnc-node-stps-XXXXXX", cfg[256], key[256], admin[256], id[33];
  unsigned port = unused_port();
  int fd, status;
  pid_t p;
  struct timespec t0, t1;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  stamper_config(cfg, port, 40);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  { struct timespec w = {1, 0}; nanosleep(&w, NULL); }
  clock_gettime(CLOCK_MONOTONIC, &t0);
  CHECK(!kill(p, SIGTERM));
  CHECK(reap(p, &status) == p && WIFEXITED(status) && !WEXITSTATUS(status));
  clock_gettime(CLOCK_MONOTONIC, &t1);
  CHECK(t1.tv_sec - t0.tv_sec < 3);
  close(fd);
  remove_tree(dir);
  puts("node stamper shutdown test passed");
}

/* The path requests the daemon sends are stamped at pr_value (here for a blackhole source it wants a path to). */
static void stamper_requests(const char *exe) {
  char dir[] = "/tmp/rnc-node-stpr-XXXXXX", cfg[256], key[256], admin[256], id[33];
  unsigned port = unused_port(), tries;
  int fd, peer, seen = 0;
  pid_t p;
  rnc_host_framer framer = {0};
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  write_config(cfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\n"
               "blackhole_sources = 33333333333333333333333333333333\nblackhole_initial_wait = 1\n"
               "[stamps]\npr_value = 8\n"
               "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
               port);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  peer = tcp_connect(port);
  CHECK(peer >= 0);
  for (tries = 0; tries < 200 && !seen; ++tries) {
    struct pollfd pf = {peer, POLLIN, 0};
    uint8_t in[512], decoded[RNC_MAX_FRAME + 1u], command;
    CHECK(poll(&pf, 1, 100) >= 0);
    if (pf.revents & POLLIN) {
      ssize_t r = read(peer, in, sizeof(in)), k;
      CHECK(r > 0);
      for (k = 0; k < r && !seen; ++k) {
        size_t written;
        if (rnc_host_frame_feed(&framer, RNC_HOST_HDLC, in[k], &command, decoded, sizeof(decoded), &written) == RNC_OK) {
          rnc_packet pkt;
          rnc_path_request q;
          uint8_t material[32];
          if (rnc_packet_decode(decoded, written, &pkt) == RNC_OK && rnc_path_request_decode(&pkt, &q) == RNC_OK &&
              pkt.data_size == 64) {
            memcpy(material, q.destination, 16);
            memcpy(material + 16, q.tag, 16);
            CHECK(q.has_stamp && q.has_transport && rnc_netstamp_valid(material, 32, q.stamp, 14, 8.0));
            seen = 1;
          }
        }
      }
    }
  }
  CHECK(seen);
  close(peer);
  stop(p, fd);
  remove_tree(dir);
  puts("node stamped path request tests passed");
}

/* ---- stamps on an enforcing network (RNS 1.6.1 as the oracle) ------------------------------------------- */
static void stamps_peer_config(char *dir, size_t size, const char *base, const char *name, unsigned port, unsigned value) {
  char path[600], text[700];
  CHECK(snprintf(dir, size, "%s/%s", base, name) < (int)size);
  CHECK(!mkdir(dir, 0700));
  CHECK(snprintf(path, sizeof(path), "%s/config", dir) < (int)sizeof(path));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n[[T]]\n"
                 "type = TCPClientInterface\nenabled = Yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n"
                 "[stamps]\ndestination_value = %u\npr_value = 8\n", port, value) > 0);
  config_file(path, text);
}
/* One of our daemons answers path requests for its probe destination on an enforcing reference transport node
 * (enforce_stamps, destination_cost 12): `stamping` says whether the daemon stamps. A reference peer behind the
 * node asks for the path; it gets one only if the daemon's answer carried a sufficient stamp. */
static int enforcing_reference_path(const char *exe, const char *python, const char *ref_dir, const char *base,
                                    const char *tag, int stamping) {
  unsigned port = unused_port(), tries;
  char dir[500], cfg[700], key[600], admin[600], line[512], id[33], text[1024];
  uint8_t dest[16], pub[64], name_hash[10];
  char hex[33];
  live_proc node, peer;
  pid_t daemon;
  int fd, got = 0;
  size_t k;
  CHECK(snprintf(dir, sizeof(dir), "%s/%s-r", base, tag) < (int)sizeof(dir) && !mkdir(dir, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) < (int)sizeof(cfg));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\n"
                 "destination_cost = 12\npr_cost = 8\n[interfaces]\n[[Server]]\ntype = TCPServerInterface\nenabled = Yes\n"
                 "mode = gateway\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  live_spawn(&node, python, ref_dir, live_transport, dir);
  CHECK(live_expect(&node, "READY", 20000, line, sizeof(line)));
  CHECK(snprintf(dir, sizeof(dir), "%s/%s-d", base, tag) < (int)sizeof(dir) && !mkdir(dir, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) < (int)sizeof(cfg));
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) < (int)sizeof(key));
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) < (int)sizeof(admin));
  write_config(cfg,
               "[reticulum]\nenable_transport = No\nshare_instance = No\nrespond_to_probes = Yes\n"
               "[stamps]\nstamp_destinations = %s\ndestination_value = 14\n"
               "[interfaces]\n[[Up]]\ntype = TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
               stamping ? "Yes" : "No", port);
  daemon = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  load_probe_destination(key, dest, pub, name_hash);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(hex + 2 * k, 3, "%02x", dest[k]) == 2);
  { char pd[500]; stamps_peer_config(pd, sizeof(pd), base, tag, port, 8);
    live_spawn(&peer, python, ref_dir, live_peer, pd); }
  CHECK(live_expect(&peer, "HASH", 20000, line, sizeof(line)));
  live_sleep(3000); /* connected, and the daemon's stamp (value 14) is found */
  for (tries = 0; tries < 3 && !got; ++tries) {
    char req[64];
    long hops = -1, w;
    char h[40];
    CHECK(snprintf(req, sizeof(req), "request %s\n", hex) > 0);
    live_send(&peer, req);
    CHECK(live_expect(&peer, "PATH", 12000, line, sizeof(line)));
    CHECK(sscanf(line, "PATH %39s %ld %ld", h, &hops, &w) == 3);
    got = hops > 0;
  }
  live_end(&peer);
  stop(daemon, fd);
  live_end(&node);
  return got;
}
/* A link to a destination of an enforcing reference: opened when the initiator's key is a stamp of the cost the
 * destination announced, refused when it is not. */
static int cheap_request_stamp(void *context, const uint8_t material[32], uint8_t stamp[14]) {
  return rnc_netstamp_find(material, 32, 8.0, mgmt_rng, context, 0, stamp, NULL) == RNC_OK;
}
static int link_opens(unsigned port, const uint8_t destination[16], int stamped, int known, unsigned seconds) {
  mgmt_client c = {0};
  rnc_host_config tcp = {0};
  rnc_stamp_policy policy;
  rnc_route route;
  uint8_t address[16];
  uint64_t now = 1000, opened = 0;
  int active = 0;
  c.seed = 77;
  CHECK(rnc_identity_generate(&c.id, mgmt_rng, &c.seed) == RNC_OK);
  c.node = rnc_node_new(&c.id, 0, mgmt_rng, &c.seed);
  c.host = c.node ? rnc_host_new(c.node) : NULL;
  CHECK(c.host && rnc_node_stamp_policy(c.node, &policy) == RNC_OK);
  policy.destination_cost = known ? 8.0 : 23.5; /* the announce is stamped at 8: is its link cost recorded? */
  CHECK(rnc_node_set_stamp_policy(c.node, &policy) == RNC_OK);
  CHECK(rnc_node_set_stamp_provider(c.node, cheap_request_stamp, &c.seed) == RNC_OK);
  tcp.kind = RNC_HOST_TCP_CONNECT;
  tcp.address = "127.0.0.1";
  tcp.port = (uint16_t)port;
  CHECK(rnc_host_add(c.host, 1, &tcp) == RNC_OK);
  while (!active && now < (opened ? opened + seconds * 1000u : 31000u)) {
    rnc_host_event he;
    rnc_link_event le;
    now += 10;
    CHECK(rnc_host_step(c.host, 10, (uint64_t)time(NULL), now) == RNC_OK);
    if (!c.link && now % 500 == 0)
      (void)rnc_node_request_path(c.node, destination, now);
    if (!c.link && rnc_node_lookup(c.node, destination, now, &route) == RNC_OK) {
      double cost = 0;
      if (known)
        CHECK(rnc_node_recall_link_cost(c.node, destination, &cost) == RNC_OK && cost == 12.5);
      else
        CHECK(rnc_node_recall_link_cost(c.node, destination, &cost) == RNC_STATE);
      c.link = rnc_link_new(mgmt_rng, &c.seed);
      CHECK(c.link && (!stamped || rnc_node_stamp_link(c.node, c.link, destination) == RNC_OK));
      CHECK(rnc_link_open(c.link, &route.announce, now) == RNC_OK);
      CHECK(rnc_link_address(c.link, address) == RNC_OK);
      CHECK(rnc_node_bind_link_on(c.node, address, route.interface_id) == RNC_OK);
      opened = now;
    }
    while (rnc_host_poll(c.host, &he) == RNC_OK)
      if (he.type == RNC_HOST_NODE && he.node.type == RNC_NODE_LOCAL && c.link)
        CHECK(rnc_link_input(c.link, &he.node.packet, now) == RNC_OK);
    if (!c.link)
      continue;
    CHECK(rnc_link_tick(c.link, now) == RNC_OK);
    while (rnc_link_poll(c.link, &le) == RNC_OK)
      if (le.type == RNC_LINK_SEND)
        CHECK(rnc_node_send(c.node, &le.packet, (uint64_t)time(NULL), now) == RNC_OK);
    active = rnc_link_is_active(c.link);
  }
  CHECK(opened); /* a path was found either way: only the link is in question */
  rnc_link_free(c.link);
  rnc_host_free(c.host);
  rnc_node_free(c.node);
  return active;
}
static void links_enforcing_reference(const char *reference, const char *python) {
  static const char *owner =
      "import RNS, sys\n"
      "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=0)\n"
      "d = RNS.Destination(RNS.Identity(), RNS.Destination.IN, RNS.Destination.SINGLE, 'links', 'enforced')\n"
      "d.announce()\n"
      "print('HASH', d.hash.hex(), flush=True)\n"
      "sys.stdin.read()\n";
  char dir[] = "/tmp/rnc-links-enf-XXXXXX", cfg[256], text[1024], line[512];
  uint8_t destination[16];
  unsigned port = unused_port(), byte;
  size_t k;
  live_proc peer;
  CHECK(mkdtemp(dir) && snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\n"
                 "destination_value = 8\npr_cost = 8\n[interfaces]\n[[Server]]\ntype = TCPServerInterface\n"
                 "enabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  live_spawn(&peer, python, reference, owner, dir);
  CHECK(live_expect(&peer, "HASH ", 20000, line, sizeof(line)));
  for (k = 0; k < 16; ++k) {
    CHECK(sscanf(line + 5 + 2 * k, "%2x", &byte) == 1);
    destination[k] = (uint8_t)byte;
  }
  CHECK(link_opens(port, destination, 1, 1, 15));
  CHECK(link_opens(port, destination, 1, 0, 15)); /* the host's default stamps without knowing a cost */
  CHECK(!link_opens(port, destination, 0, 1, 5));
  kill(peer.pid, SIGKILL);
  CHECK(reap(peer.pid, NULL) == peer.pid);
  close(peer.in);
  close(peer.out);
  remove_tree(dir);
  puts("links to an enforcing reference destination passed");
}
/* Nobody has a word about stamps in the configuration: our daemon, a reference transport node and a reference peer.
 * The daemon's destination is stamped at its own 25.0, passes the node, and the peer opens a link to it. The other
 * way round is left out: a search for 25.0 takes the reference minutes. */
static void defaults_reference(const char *exe, const char *reference, const char *python) {
  static const char *peer_script =
      "import RNS, sys, time\n"
      "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=0)\n"
      "T = RNS.Transport\n"
      "print('ENFORCING', int(T.STAMPS_ENFORCED), int(T.LR_STAMPS_ENFORCED), flush=True)\n"
      "h = bytes.fromhex(sys.argv[2])\n"
      "end = time.time() + 200\n"
      "while not T.has_path(h) and time.time() < end:\n"
      "    T.request_path(h)\n"
      "    w = time.time()\n"
      "    while not T.has_path(h) and time.time() - w < 10: time.sleep(0.1)\n"
      "print('PATH', T.hops_to(h), flush=True)\n"
      "d = RNS.Destination(RNS.Identity.recall(h), RNS.Destination.OUT, RNS.Destination.SINGLE,\n"
      "                    'rnstransport', 'remote', 'management')\n"
      "l = RNS.Link(d)\n"
      "end = time.time() + 40\n"
      "while l.status != RNS.Link.ACTIVE and time.time() < end: time.sleep(0.1)\n"
      "print('LINK', int(l.status == RNS.Link.ACTIVE), flush=True)\n"
      "sys.stdin.read()\n";
  char dir[] = "/tmp/rnc-defaults-XXXXXX", cfg[300], key[300], admin[300], rdir[300], pdir[300], path[320], text[1024],
       id[33], hex[33], line[512];
  uint8_t private_key[64], destination[16], name_hash[10];
  rnc_identity me;
  const unsigned port = unused_port();
  unsigned k;
  int fd;
  pid_t daemon;
  live_proc node, peer;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(rdir, sizeof(rdir), "%s/node", dir) > 0 && !mkdir(rdir, 0700));
  CHECK(snprintf(pdir, sizeof(pdir), "%s/peer", dir) > 0 && !mkdir(pdir, 0700));
  given_stamps = "default";
  CHECK(snprintf(path, sizeof(path), "%s/config", rdir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[Server]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nmode = gateway\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  plain_config_file(path, text);
  live_spawn(&node, python, reference, live_transport, rdir);
  CHECK(live_expect(&node, "READY", 20000, line, sizeof(line)));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\nenable_remote_management = Yes\n"
                 "[interfaces]\n[[Up]]\ntype = TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 port) > 0);
  plain_config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  {
    FILE *f = fopen(key, "rb");
    CHECK(f && fread(private_key, 1, sizeof(private_key), f) == sizeof(private_key) && !fclose(f));
  }
  CHECK(rnc_identity_from_private(&me, private_key) == RNC_OK &&
        rnc_destination_hash("rnstransport.remote.management", &me, name_hash, destination) == RNC_OK);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(hex + 2 * k, 3, "%02x", destination[k]) == 2);
  CHECK(snprintf(path, sizeof(path), "%s/config", pdir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n[[Up]]\n"
                 "type = TCPClientInterface\nenabled = Yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n", port) > 0);
  plain_config_file(path, text);
  {
    char *argv[] = {(char *)python, "-c", (char *)peer_script, pdir, hex, NULL};
    live_spawn_argv(&peer, reference, argv);
  }
  CHECK(live_expect(&peer, "ENFORCING 1 1", 20000, line, sizeof(line)));
  CHECK(live_expect(&peer, "PATH 2", 220000, line, sizeof(line)));
  CHECK(live_expect(&peer, "LINK 1", 60000, line, sizeof(line)));
  kill(peer.pid, SIGKILL);
  CHECK(reap(peer.pid, NULL) == peer.pid);
  close(peer.in);
  close(peer.out);
  live_end(&node);
  stop(daemon, fd);
  given_stamps = NULL;
  remove_tree(dir);
  puts("default stamp settings on both sides passed");
}
static void stamps_reference(const char *exe, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-stamps-XXXXXX";
  CHECK(mkdtemp(base));
  /* a stamped answer is accepted by an enforcing node, an unstamped one is dropped */
  CHECK(enforcing_reference_path(exe, python, reference, base, "on", 1));
  CHECK(!enforcing_reference_path(exe, python, reference, base, "off", 0));
  puts("node stamps against an enforcing reference passed");
}
/* The other direction: our daemon enforces; a reference peer whose announce is stamped enough is learned, one
 * stamped at value 0 is not. */
static void stamps_enforcing_daemon(const char *exe, const char *reference, const char *python) {
  char base[] = "/tmp/rnc-stamps-XXXXXX", dir[500], cfg[700], key[600], admin[600], line[512], id[33], hash[40], pd[500];
  unsigned port = unused_port();
  live_proc good, weak;
  pid_t daemon;
  int fd;
  CHECK(mkdtemp(base));
  CHECK(snprintf(dir, sizeof(dir), "%s/d", base) < (int)sizeof(dir) && !mkdir(dir, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) < (int)sizeof(cfg));
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) < (int)sizeof(key));
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) < (int)sizeof(admin));
  write_config(cfg,
               "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\n"
               "destination_cost = 12\n[interfaces]\n[[Server]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
               "listen_port = %u\n", port);
  daemon = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  stamps_peer_config(pd, sizeof(pd), base, "good", port, 14);
  live_spawn(&good, python, reference, live_peer, pd);
  CHECK(live_expect(&good, "HASH", 20000, line, sizeof(line)));
  CHECK(snprintf(hash, sizeof(hash), "%s", line + 5) < (int)sizeof(hash));
  live_sleep(1500);
  live_send(&good, "announce\n");
  CHECK(path_within(admin, hash, 40)); /* stamped at 14, required 12 */
  stamps_peer_config(pd, sizeof(pd), base, "weak", port, 0);
  live_spawn(&weak, python, reference, live_peer, pd);
  CHECK(live_expect(&weak, "HASH", 20000, line, sizeof(line)));
  CHECK(snprintf(hash, sizeof(hash), "%s", line + 5) < (int)sizeof(hash));
  live_sleep(1500);
  live_send(&weak, "announce\n");
  CHECK(!path_within(admin, hash, 8)); /* stamped at 0: filtered */
  live_end(&weak);
  live_end(&good);
  stop(daemon, fd);
  puts("node enforcing stamps against reference peers passed");
}

/* ---- what a tunnel tells each side about the other (RNS 1.6) ------------------------------------------- */
static int ctl_run(const char *ctl, char *out, size_t size, ...);
/* `status -T` of a daemon, repeated until it shows every wanted text. */
static void status_shows(const char *ctl, const char *control, const char *key, const char *const *wanted) {
  char out[8192];
  unsigned tries, k;
  for (tries = 0; tries < 100; ++tries) {
    int all = ctl_run(ctl, out, sizeof(out), "status", "-T", "--port", control, "--identity", key, NULL) == 0;
    for (k = 0; all && wanted[k]; ++k)
      all = strstr(out, wanted[k]) != NULL;
    if (all)
      return;
    usleep(100000);
  }
  fprintf(stderr, "status never showed \"%s\" and the rest:\n%s\n", wanted[0], out);
  CHECK(0);
}
/* A reference instance that prints, once, what it knows about the other end of an interface. */
static const char *reference_tunnel_stats =
    "import RNS, sys, time\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=1)\n"
    "print('READY', flush=True)\n"
    "end = time.time() + 30\n"
    "while time.time() < end:\n"
    "    for i in r.get_interface_stats()['interfaces']:\n"
    "        if i.get('rem_impl'):\n"
    "            print('REM', i['rem_impl'], '.'.join(map(str, i['rem_vers'])), i['rem_is_tn'],\n"
    "                  '%.3f' % i['rem_dst_cost'], '%.3f' % i['rem_pr_cost'], flush=True)\n"
    "            time.sleep(30)\n"
    "    time.sleep(0.1)\n";
typedef struct tunnel_daemon {
  char cfg[300], key[300], admin[300], control[16], id[33];
  pid_t pid;
  int fd;
} tunnel_daemon;
/* A daemon with one TCP interface, `server` or client to `port`, and an authenticated status port. */
static void tunnel_node(tunnel_daemon *d, const char *exe, const char *dir, const char *name, int server,
                        unsigned port, const char *extra) {
  char text[1024];
  unsigned data = unused_port(), control = unused_port();
  CHECK(snprintf(d->cfg, sizeof(d->cfg), "%s/%s", dir, name) > 0);
  CHECK(snprintf(d->key, sizeof(d->key), "%s/%s_id", dir, name) > 0);
  CHECK(snprintf(d->admin, sizeof(d->admin), "%s/%s_admin", dir, name) > 0);
  CHECK(snprintf(d->control, sizeof(d->control), "%u", control) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = %s\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\n[interfaces]\n[[Link]]\ntype = %s\n"
                 "%s = 127.0.0.1\n%s = %u\n%s",
                 server ? "Yes" : "No", data, control, server ? "TCPServerInterface" : "TCPClientInterface",
                 server ? "listen_ip" : "target_host", server ? "listen_port" : "target_port", port, extra) > 0);
  config_file(d->cfg, text);
  d->pid = start(exe, d->cfg, d->key, d->admin, &d->fd);
  ready_line(d->fd, d->id);
}
static void tunnel_peers(const char *exe, const char *ctl, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-tunnel-peer-XXXXXX", rem_server[80], rem_client[80], mine[64], line[512], rdir[300],
       rcfg[320], text[1024];
  tunnel_daemon s, c;
  unsigned port = unused_port();
  CHECK(mkdtemp(dir));
  CHECK(snprintf(mine, sizeof(mine), "Rem.Vers. : reticulum-c %s", RNC_VERSION_STRING) > 0);
  { /* two of our daemons: the client names the tunnel, the server answers */
    tunnel_node(&s, exe, dir, "s", 1, port, "destination_cost = 14\n");
    tunnel_node(&c, exe, dir, "c", 0, port, "");
    CHECK(snprintf(rem_server, sizeof(rem_server), "Rem.Tr.ID : <%s>", s.id) > 0);
    CHECK(snprintf(rem_client, sizeof(rem_client), "Rem.Tr.ID : <%s>", c.id) > 0);
    {
      const char *of_server[] = {rem_client, mine, "no transport", "Rem.Csts. : Dst 23.500, PR 15.801", NULL};
      const char *of_client[] = {rem_server, mine, "transport enabled", "Rem.Csts. : Dst 14.000, PR 15.801", NULL};
      status_shows(ctl, s.control, s.key, of_server);
      status_shows(ctl, c.control, c.key, of_client);
    }
    stop(c.pid, c.fd);
    stop(s.pid, s.fd);
  }
  { /* tunnel_extension = No: the old form; the server learns who it is and nothing more, and is not asked to answer */
    char out[8192];
    port = unused_port();
    tunnel_node(&s, exe, dir, "s2", 1, port, "");
    tunnel_node(&c, exe, dir, "c2", 0, port, "tunnel_extension = No\n");
    CHECK(snprintf(rem_client, sizeof(rem_client), "Rem.Tr.ID : <%s>", c.id) > 0);
    {
      const char *of_server[] = {rem_client, "Unknown implementation", NULL};
      status_shows(ctl, s.control, s.key, of_server);
    }
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-T", "--port", c.control, "--identity", c.key, NULL) == 0);
    CHECK(strstr(out, "Tunnel ID : ") && strstr(out, "Rem.Tr.ID : Unknown"));
    stop(c.pid, c.fd);
    stop(s.pid, s.fd);
  }
  if (reference) {
    live_proc peer;
    /* our client, reference server */
    port = unused_port();
    CHECK(snprintf(rdir, sizeof(rdir), "%s/refs", dir) > 0 && !mkdir(rdir, 0700));
    CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[Server]]\n"
                   "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
    config_file(rcfg, text);
    live_spawn(&peer, python, reference, reference_tunnel_stats, rdir);
    CHECK(live_expect(&peer, "READY", 20000, line, sizeof(line)));
    tunnel_node(&c, exe, dir, "c3", 0, port, "destination_cost = 14\n");
    CHECK(live_expect(&peer, "REM", 15000, line, sizeof(line)));
    { char want[160];
      CHECK(snprintf(want, sizeof(want), "REM reticulum-c %s False 14.000 15.801", RNC_VERSION_STRING) > 0);
      if (strcmp(line, want))
        fprintf(stderr, "reference saw: %s\n", line);
      CHECK(!strcmp(line, want)); }
    {
      const char *of_client[] = {"Rem.Tr.ID : <", "Rem.Vers. : RNS 1.6", "transport enabled",
                                 "Rem.Csts. : Dst 23.500, PR 15.801", NULL};
      status_shows(ctl, c.control, c.key, of_client);
    }
    stop(c.pid, c.fd);
    live_end(&peer);
    /* reference client, our server: it gets our reverse synthesis */
    port = unused_port();
    tunnel_node(&s, exe, dir, "s4", 1, port, "destination_cost = 14\n");
    CHECK(snprintf(rdir, sizeof(rdir), "%s/refc", dir) > 0 && !mkdir(rdir, 0700));
    CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n[[Client]]\n"
                   "type = TCPClientInterface\nenabled = Yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n", port) > 0);
    config_file(rcfg, text);
    live_spawn(&peer, python, reference, reference_tunnel_stats, rdir);
    CHECK(live_expect(&peer, "REM", 20000, line, sizeof(line)));
    { char want[160];
      CHECK(snprintf(want, sizeof(want), "REM reticulum-c %s True 14.000 15.801", RNC_VERSION_STRING) > 0);
      if (strcmp(line, want))
        fprintf(stderr, "reference saw: %s\n", line);
      CHECK(!strcmp(line, want)); }
    {
      const char *of_server[] = {"Rem.Tr.ID : <", "Rem.Vers. : RNS 1.6", "no transport", NULL};
      status_shows(ctl, s.control, s.key, of_server);
    }
    live_end(&peer);
    stop(s.pid, s.fd);
  }
  remove_tree(dir);
  puts("tunnel peer tests passed");
}

/* ---- reticulum-c-cp (rncp compatible file transfer) --------------------- */
/* Starts one of the tools. A listener of this project's that is not given a stamp value is started with none: by default
 * it first computes an announce stamp, which takes a random time, seconds on a slow machine with sanitizers and longer
 * than a sender waits. Stamping itself is tested by tool_stamps, which names its values. */
static pid_t spawn_cp(const char *cp, int *out, char *const *args) {
  int fds[2];
  pid_t p;
  char *unstamped[64];
  size_t i, n = 0;
  int listens = 0, valued = 0;
  for (i = 0; args[i] && strcmp(args[i], "--"); ++i) {
    listens |= !strcmp(args[i], "-l");
    valued |= !strcmp(args[i], "--stamp-value");
  }
  if (listens && !valued && strstr(cp, "reticulum-c-")) {
    unstamped[n++] = args[0];
    unstamped[n++] = "--stamp-value";
    unstamped[n++] = "0";
    for (i = 1; args[i]; ++i) {
      CHECK(n + 1 < sizeof(unstamped) / sizeof(*unstamped));
      unstamped[n++] = args[i];
    }
    unstamped[n] = NULL;
    args = unstamped;
  }
  CHECK(!pipe(fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    execv(cp, args);
    _exit(127);
  }
  close(fds[1]);
  *out = fds[0];
  return p;
}
/* Reads from fd until needle shows up in what has accumulated. */
static void read_until(int fd, const char *needle, char *buf, size_t size,
                       unsigned seconds) {
  size_t n = strlen(buf);
  unsigned tries;
  for (tries = 0; tries < seconds * 10; ++tries) {
    struct pollfd p = {fd, POLLIN, 0};
    if (strstr(buf, needle))
      return;
    CHECK(poll(&p, 1, 100) >= 0);
    if (p.revents & POLLIN) {
      ssize_t got = read(fd, buf + n, size - 1 - n);
      CHECK(got > 0);
      n += (size_t)got;
      buf[n] = 0;
    }
  }
  fprintf(stderr, "never saw \"%s\"; output:\n%s\n", needle, buf);
  CHECK(0);
}
/* Runs a short-lived cp command to completion; returns its exit status. */
static int run_cp(const char *cp, char *out, size_t size, char *const *args) {
  int fd, status;
  size_t n = 0;
  pid_t p = spawn_cp(cp, &fd, args);
  unsigned tries;
  for (tries = 0; tries < 900; ++tries) {
    struct pollfd pf = {fd, POLLIN, 0};
    int r = poll(&pf, 1, 100);
    CHECK(r >= 0);
    if (r > 0) {
      ssize_t got = read(fd, out + n, size - 1 - n);
      if (got <= 0)
        break;
      n += (size_t)got;
    }
  }
  CHECK(tries < 900);
  out[n] = 0;
  close(fd);
  CHECK(reap(p, &status) == p && WIFEXITED(status));
  return WEXITSTATUS(status);
}
static void stop_cp(pid_t pid, int fd) {
  int status;
  CHECK(!kill(pid, SIGTERM));
  CHECK(reap(pid, &status) == pid && WIFEXITED(status));
  close(fd);
}
static void parse_listening(const char *text, char hash[33]) {
  const char *at = strstr(text, "rncp listening on <");
  CHECK(at);
  memcpy(hash, at + 19, 32);
  hash[32] = 0;
}
static void write_identity(const char *path, uint8_t fill, char hash[33]) {
  uint8_t key[64];
  rnc_identity id;
  size_t i;
  for (i = 0; i < 64; ++i)
    key[i] = (uint8_t)(fill + i * 3u);
  file_bytes(path, (const char *)key, 64);
  CHECK(rnc_identity_from_private(&id, key) == RNC_OK);
  hex_of(id.hash, 16, hash);
  rnc_identity_clear(&id);
}
/* ---- rncp with files far larger than the old 16 MiB memory limit, and a check that they are not held in memory ---- */
static uint8_t big_byte(uint64_t at) {
  uint64_t x = (at + 7) * 0x9e3779b97f4a7c15ull;
  x ^= x >> 29;
  return (uint8_t)(x * 0xbf58476d1ce4e5b9ull >> 56);
}
static void big_file_write(const char *path, uint64_t size) {
  uint8_t chunk[65536];
  uint64_t at = 0;
  FILE *f = fopen(path, "wb");
  CHECK(f);
  while (at < size) {
    size_t n = size - at < sizeof(chunk) ? (size_t)(size - at) : sizeof(chunk), i;
    for (i = 0; i < n; ++i)
      chunk[i] = big_byte(at + i);
    CHECK(fwrite(chunk, 1, n, f) == n);
    at += n;
  }
  CHECK(!fclose(f));
}
/* the file holds the pattern, byte for byte, and is exactly `size` long */
static void big_file_check(const char *path, uint64_t size) {
  uint8_t chunk[65536];
  uint64_t at = 0;
  FILE *f = fopen(path, "rb");
  CHECK(f);
  for (;;) {
    size_t n = fread(chunk, 1, sizeof(chunk), f), i;
    if (!n)
      break;
    for (i = 0; i < n; ++i)
      if (chunk[i] != big_byte(at + i)) {
        fprintf(stderr, "%s differs at byte %llu\n", path, (unsigned long long)(at + i));
        CHECK(0);
      }
    at += n;
  }
  CHECK(!fclose(f) && at == size);
}
/* runs a cp command to completion within `seconds`; returns its exit status, with its peak memory in KiB */
static int run_cp_measured(const char *cp, char *out, size_t size, char *const *args, unsigned seconds, long *maxrss) {
  int fd, status;
  size_t n = 0;
  struct rusage usage;
  pid_t p = spawn_cp(cp, &fd, args);
  uint64_t end = now_ms() + (uint64_t)seconds * 1000u;
  out[0] = 0;
  while (now_ms() < end) {
    struct pollfd pf = {fd, POLLIN, 0};
    int r = poll(&pf, 1, 200);
    CHECK(r >= 0);
    if (r > 0) {
      char sink[4096];
      /* keep what fits, and read on past it: a program writing progress to a pipe nobody reads would stop */
      ssize_t got = n < size - 1 ? read(fd, out + n, size - 1 - n) : read(fd, sink, sizeof(sink));
      if (got <= 0)
        break;
      if (n < size - 1) {
        n += (size_t)got;
        out[n] = 0;
      }
    }
  }
  CHECK(now_ms() < end); /* finished in time */
  close(fd);
  CHECK(wait4(p, &status, 0, &usage) == p && WIFEXITED(status));
  *maxrss = usage.ru_maxrss;
#ifdef __APPLE__
  *maxrss /= 1024; /* macOS counts bytes, Linux KiB */
#endif
  return WEXITSTATUS(status);
}
static void cp_big(const char *exe, const char *cp) {
  char dir[] = "/tmp/rnc-node-cpbig-XXXXXX", cfg[256], key[256], admin[256], recv[300], fetched[300], idb[300],
       listener_id[300], connect[64], hash_b[33], dest[33], out[8192], listen_out[8192], big[300], path[400], text[1024],
       identity[33];
  const uint64_t size = (uint64_t)20 * 1024 * 1024 + 12345; /* over the old 16 MiB limit */
  long baseline_client = 0, baseline_listener = 0;
  unsigned port = unused_port();
  int dfd, lfd, status;
  pid_t daemon, listener;
  long client_rss, listener_rss;
  struct rusage usage;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(recv, sizeof(recv), "%s/recv", dir) > 0 && !mkdir(recv, 0700));
  CHECK(snprintf(fetched, sizeof(fetched), "%s/fetched", dir) > 0 && !mkdir(fetched, 0700));
  CHECK(snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(listener_id, sizeof(listener_id), "%s/id_l", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(big, sizeof(big), "%s/big.bin", dir) > 0);
  write_identity(idb, 11, hash_b);
  big_file_write(big, size);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  /* push: 40 MiB to a listener, and the listener's file is byte for byte the original */
  {
    char *listen_args[] = {(char *)cp, "--connect", connect, "--identity", listener_id, "-l", "-n", "-F", "-s", recv,
                           "-b", "0", NULL};
    char *send_args[] = {(char *)cp, "--connect", connect, "--identity", idb, "-S", big, dest, NULL};
    listener = spawn_cp(cp, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rncp listening on <", listen_out, sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_listening(listen_out, dest);
    /* what these programs need for a small file, to compare the big one with */
    {
      char small[300];
      char *small_args[] = {(char *)cp, "--connect", connect, "--identity", idb, "-S", small, dest, NULL};
      CHECK(snprintf(small, sizeof(small), "%s/small.bin", dir) > 0);
      big_file_write(small, 65536);
      CHECK(run_cp_measured(cp, out, sizeof(out), small_args, 60, &baseline_client) == 0);
      read_until(lfd, "Saved received file to", listen_out, sizeof(listen_out), 20);
      CHECK(!unlink(small));
    }
    fprintf(stderr, "pushing %llu bytes\n", (unsigned long long)size);
    CHECK(run_cp_measured(cp, out, sizeof(out), send_args, 240, &client_rss) == 0);
    CHECK(strstr(out, "Transfer complete"));
    read_until(lfd, "Saved received file to", listen_out, sizeof(listen_out), 20);
    CHECK(snprintf(path, sizeof(path), "%s/big.bin", recv) > 0);
    big_file_check(path, size);
    fprintf(stderr, "push of %llu bytes: sender peak %ld KiB\n", (unsigned long long)size, client_rss);
    /* no temporary file is left behind */
    {
      DIR *d = opendir(recv);
      struct dirent *entry;
      unsigned leftovers = 0, files = 0;
      CHECK(d);
      while ((entry = readdir(d))) {
        if (!strncmp(entry->d_name, ".rncp-", 6))
          ++leftovers;
        else if (entry->d_name[0] != '.')
          ++files;
      }
      closedir(d);
      CHECK(!leftovers && files == 2); /* the small file and the big one */
    }
    /* fetch: the same listener serves the file from disk */
    {
      char *fetch_args[] = {(char *)cp, "--connect", connect, "--identity", idb, "-S", "-f", big, "-s", fetched, dest, NULL};
      fprintf(stderr, "fetching it back\n");
      CHECK(run_cp_measured(cp, out, sizeof(out), fetch_args, 240, &client_rss) == 0);
      CHECK(strstr(out, "Saved fetched file to"));
      CHECK(snprintf(path, sizeof(path), "%s/big.bin", fetched) > 0);
      big_file_check(path, size);
      fprintf(stderr, "fetch of %llu bytes: fetcher peak %ld KiB\n", (unsigned long long)size, client_rss);
    }
    CHECK(!kill(listener, SIGTERM));
    CHECK(wait4(listener, &status, 0, &usage) == listener && WIFEXITED(status));
    listener_rss = usage.ru_maxrss;
#ifdef __APPLE__
    listener_rss /= 1024;
#endif
    close(lfd);
    fprintf(stderr, "listener peak %ld KiB, a small file needs %ld KiB\n", listener_rss, baseline_client);
    /* neither side held the file: against a 64 KiB file the peak grows by a few segments, not by the 20 MiB.
     * (The listener's baseline is taken as the sender's, the programs being alike.) */
    baseline_listener = baseline_client;
    CHECK(listener_rss < baseline_listener + (long)(size / 1024 / 2));
    CHECK(client_rss < baseline_client + (long)(size / 1024 / 2));
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("rncp big file tests passed");
}
/* Files over the old 16 MiB limit against the unmodified reference rncp, in all four directions */
static void cp_big_reference(const char *exe, const char *cp, const char *python) {
  char dir[] = "/tmp/rnc-cpbigref-XXXXXX", cfg[256], key[256], admin[256], refcfg[300], refconf[320], jail[300], r1[300],
       r2[300], fetched[300], idl[300], ref_l[300], ref_c[300], connect[64], dest[33], out[8192], listen_out[8192],
       big[300], path[400], text[2048], identity[33];
  const uint64_t size = (uint64_t)17 * 1024 * 1024 + 321;
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  long rss;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(refcfg, sizeof(refcfg), "%s/refcfg", dir) > 0 && !mkdir(refcfg, 0700));
  CHECK(snprintf(refconf, sizeof(refconf), "%s/config", refcfg) > 0);
  CHECK(snprintf(jail, sizeof(jail), "%s/jail", dir) > 0 && !mkdir(jail, 0700));
  CHECK(snprintf(r1, sizeof(r1), "%s/r1", dir) > 0 && !mkdir(r1, 0700));
  CHECK(snprintf(r2, sizeof(r2), "%s/r2", dir) > 0 && !mkdir(r2, 0700));
  CHECK(snprintf(fetched, sizeof(fetched), "%s/fetched", dir) > 0 && !mkdir(fetched, 0700));
  CHECK(snprintf(idl, sizeof(idl), "%s/id_ours", dir) > 0);
  CHECK(snprintf(ref_l, sizeof(ref_l), "%s/id_ref_l", dir) > 0);
  CHECK(snprintf(ref_c, sizeof(ref_c), "%s/id_ref_c", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(big, sizeof(big), "%s/big.bin", jail) > 0);
  big_file_write(big, size);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = No\n[interfaces]\n[[Daemon]]\n"
                 "type = TCPClientInterface\nenabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n", port) > 0);
  config_file(refconf, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  /* the reference listens and serves the file; ours pushes the big file to it and fetches it back */
  {
    char *ref_listen[] = {(char *)python, "-u", "-m", "RNS.Utilities.rncp", "--config", refcfg, "-l", "-n", "-F", "-j",
                          jail, "-s", r1, "-b", "0", "-i", ref_l, "-v", NULL};
    char *push[] = {(char *)cp, "--connect", connect, "--identity", idl, "-S", big, dest, "-w", "30", NULL};
    char *pull[] = {(char *)cp, "--connect", connect, "--identity", idl, "-S", "-f", "big.bin", dest, "-s", fetched, "-w",
                    "30", NULL};
    listener = spawn_cp(python, &lfd, ref_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rncp listening on <", listen_out, sizeof(listen_out), 60);
    read_until(lfd, ">", listen_out, sizeof(listen_out), 5);
    parse_listening(listen_out, dest);
    CHECK(run_cp_measured(cp, out, sizeof(out), push, 400, &rss) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/big.bin", r1) > 0);
    big_file_check(path, size);
    CHECK(run_cp_measured(cp, out, sizeof(out), pull, 400, &rss) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/big.bin", fetched) > 0);
    big_file_check(path, size);
    CHECK(!unlink(path));
    stop_cp(listener, lfd);
  }
  /* ours listens and serves; the reference pushes the big file and fetches it */
  {
    char *our_listen[] = {(char *)cp, "--connect", connect, "--identity", idl, "-l", "-n", "-F", "-j", jail, "-s", r2,
                          "-b", "0", NULL};
    char *ref_push[] = {(char *)python, "-u", "-m", "RNS.Utilities.rncp", "--config", refcfg, "-i", ref_c, "-w", "30",
                        big, dest, NULL};
    char *ref_pull[] = {(char *)python, "-u", "-m", "RNS.Utilities.rncp", "--config", refcfg, "-i", ref_c, "-w", "30",
                        "-f", "big.bin", dest, "-s", fetched, "-O", NULL};
    listener = spawn_cp(cp, &lfd, our_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_listening(listen_out, dest);
    {
      int rc = run_cp_measured(python, out, sizeof(out), ref_push, 400, &rss);
      if (rc)
        fprintf(stderr, "reference rncp push exited %d:\n%s\n", rc, out);
      CHECK(rc == 0);
    }
    CHECK(snprintf(path, sizeof(path), "%s/big.bin", r2) > 0);
    big_file_check(path, size);
    CHECK(run_cp_measured(python, out, sizeof(out), ref_pull, 400, &rss) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/big.bin", fetched) > 0);
    big_file_check(path, size);
    stop_cp(listener, lfd);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("cp big files match the reference");
}
static void cp_tools(const char *exe, const char *cp) {
  char dir[] = "/tmp/rnc-node-cp-XXXXXX", cfg[256], key[256], admin[256],
       recv[300], jail[300], fetched[300], idb[300], idc[300], listener_id[300],
       connect[64], hash_b[33], hash_c[33], dest[33], out[4096], listen_out[4096],
       payload[300], path[400], jailed[400], outside[300], text[2048],
       identity[33];
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  uint8_t bytes[3000];
  char buf[3000];
  size_t i;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(recv, sizeof(recv), "%s/recv", dir) > 0 && !mkdir(recv, 0700));
  CHECK(snprintf(jail, sizeof(jail), "%s/jail", dir) > 0 && !mkdir(jail, 0700));
  CHECK(snprintf(fetched, sizeof(fetched), "%s/fetched", dir) > 0 &&
        !mkdir(fetched, 0700));
  CHECK(snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(idc, sizeof(idc), "%s/id_c", dir) > 0);
  CHECK(snprintf(listener_id, sizeof(listener_id), "%s/id_l", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(payload, sizeof(payload), "%s/payload.bin", dir) > 0);
  CHECK(snprintf(jailed, sizeof(jailed), "%s/hello.txt", jail) > 0);
  CHECK(snprintf(outside, sizeof(outside), "%s/outside.txt", dir) > 0);
  write_identity(idb, 11, hash_b);
  write_identity(idc, 99, hash_c);
  for (i = 0; i < sizeof(bytes); ++i)
    bytes[i] = (uint8_t)(i * 13u + 5u);
  file_bytes(payload, (const char *)bytes, sizeof(bytes));
  file_bytes(jailed, "inside the jail", 15);
  file_bytes(outside, "secret", 6);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);

  /* anyone may push: a file arrives, a second copy gets a numeric suffix */
  {
    char *listen_args[] = {(char *)cp, "--connect", connect, "--identity",
                           listener_id, "-l", "-n", "-s", recv, "-b", "0", NULL};
    char *send_args[] = {(char *)cp, "--connect", connect, "--identity", idb,
                         payload, dest, NULL};
    listener = spawn_cp(cp, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rncp listening on <", listen_out, sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_listening(listen_out, dest);
    CHECK(run_cp(cp, out, sizeof(out), send_args) == 0);
    CHECK(strstr(out, "Transfer complete") && !strstr(out, "physical layer"));
    {
      /* -P adds the rate the interface carried bytes at, next to the data rate */
      char *send_p[] = {(char *)cp, "--connect", connect, "--identity", idb, "-P", payload, dest, NULL};
      CHECK(run_cp(cp, out, sizeof(out), send_p) == 0);
      CHECK(strstr(out, "Transfer complete") && strstr(out, "at physical layer") && strstr(out, "bps"));
    }
    { /* a name that would write to the terminal of whoever watches the listener, or add a line to its log */
      char odd[400], saved[400], *send_odd[] = {(char *)cp, "--connect", connect, "--identity", idb, odd, dest, NULL};
      CHECK(snprintf(odd, sizeof(odd), "%s/a\x1b[2J\nSaved received file to b", dir) > 0);
      CHECK(snprintf(saved, sizeof(saved), "%s/a\x1b[2J\nSaved received file to b", recv) > 0);
      file_bytes(odd, "odd", 3);
      CHECK(run_cp(cp, out, sizeof(out), send_odd) == 0);
      memset(listen_out, 0, sizeof(listen_out));
      read_until(lfd, "file to b\n", listen_out, sizeof(listen_out), 10);
      CHECK(!strchr(listen_out, 0x1b) && !strstr(listen_out, "\nSaved received file to b"));
      CHECK(file_read(saved, buf, sizeof(buf)) == 3 && !unlink(saved)); /* the file itself keeps its name */
    }
    CHECK(snprintf(path, sizeof(path), "%s/payload.bin", recv) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == sizeof(bytes) &&
          !memcmp(buf, bytes, sizeof(bytes)));
    {
      unsigned k;
      for (k = 0; k < 6; ++k) /* the listener has 4 link slots */
        CHECK(run_cp(cp, out, sizeof(out), send_args) == 0);
    }
    CHECK(snprintf(path, sizeof(path), "%s/payload.bin.1", recv) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == sizeof(bytes));
    read_until(lfd, "Saved received file to", listen_out, sizeof(listen_out), 5);
    stop_cp(listener, lfd);
  }

  /* allow list: B may push, C is turned away and nothing is saved */
  {
    char *listen_args[] = {(char *)cp, "--connect", connect, "--identity",
                           listener_id, "-l", "-a", hash_b, "-s", jail, "-b",
                           "0", NULL};
    char *send_b[] = {(char *)cp, "--connect", connect, "--identity", idb,
                      outside, dest, NULL};
    char *send_c[] = {(char *)cp, "--connect", connect, "--identity", idc,
                      payload, dest, NULL};
    listener = spawn_cp(cp, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    CHECK(run_cp(cp, out, sizeof(out), send_c) != 0);
    CHECK(snprintf(path, sizeof(path), "%s/payload.bin", jail) > 0);
    CHECK(access(path, F_OK) != 0);
    CHECK(run_cp(cp, out, sizeof(out), send_b) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/outside.txt", jail) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == 6 && !memcmp(buf, "secret", 6));
    stop_cp(listener, lfd);
    CHECK(!unlink(path));
  }

  /* -p prints the identity and where it listens, without connecting; the allow list may be a file in
   * ~/.rncp/allowed_identities (entries of 32 characters; others are ignored) */
  {
    char home[400], rncp_dir[420], allowed[460], want[64], *saved_home = getenv("HOME");
    char *print_args[] = {(char *)cp, "--identity", idb, "-p", NULL};
    char *listen_args[] = {(char *)cp, "--connect", connect, "--identity", listener_id, "-l", "-s", jail, "-b",
                           "0", NULL};
    char *send_b[] = {(char *)cp, "--connect", connect, "--identity", idb, outside, dest, NULL};
    char *send_c[] = {(char *)cp, "--connect", connect, "--identity", idc, payload, dest, "-S", "-C", NULL};
    uint8_t key_b[64], name_hash[10], dest_b[16];
    char listing[200];
    rnc_identity id_b;
    CHECK(file_read(idb, (char *)key_b, 64) == 64 && rnc_identity_from_private(&id_b, key_b) == RNC_OK);
    CHECK(rnc_destination_hash("rncp.receive", &id_b, name_hash, dest_b) == RNC_OK);
    CHECK(run_cp(cp, out, sizeof(out), print_args) == 0);
    hex_of(dest_b, 16, want);
    CHECK(strstr(out, "Identity     : <") && strstr(out, hash_b) && strstr(out, "Listening on : <") && strstr(out, want));
    rnc_identity_clear(&id_b);
    CHECK(snprintf(home, sizeof(home), "%s/home", dir) > 0 && !mkdir(home, 0700));
    CHECK(snprintf(rncp_dir, sizeof(rncp_dir), "%s/.rncp", home) > 0 && !mkdir(rncp_dir, 0700));
    CHECK(snprintf(allowed, sizeof(allowed), "%s/allowed_identities", rncp_dir) > 0);
    CHECK(snprintf(listing, sizeof(listing), "not a hash\r\n%s\r\n\r\n%s0\r\n", hash_c, hash_b) > 0);
    file_bytes(allowed, listing, strlen(listing));
    CHECK(setenv("HOME", home, 1) == 0);
    listener = spawn_cp(cp, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    CHECK(setenv("HOME", saved_home ? saved_home : "/", 1) == 0);
    CHECK(run_cp(cp, out, sizeof(out), send_b) != 0); /* its 33 character line does not count */
    CHECK(run_cp(cp, out, sizeof(out), send_c) == 0 && strstr(out, "Transfer complete") && !strstr(out, "Progress"));
    CHECK(snprintf(path, sizeof(path), "%s/payload.bin", jail) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == sizeof(bytes));
    stop_cp(listener, lfd);
    CHECK(!unlink(path));
  }

  /* fetch from a jail: a file inside comes back, escapes and misses do not */
  {
    char *listen_args[] = {(char *)cp, "--connect", connect, "--identity",
                           listener_id, "-l", "-n", "-F", "-j", jail, "-s",
                           recv, "-b", "0", NULL};
    char *fetch_in[] = {(char *)cp, "--connect", connect, "--identity", idb,
                        "-f", "hello.txt", dest, "-s", fetched, NULL};
    char *fetch_up[] = {(char *)cp, "--connect", connect, "--identity", idb,
                        "-f", "../outside.txt", dest, "-s", fetched, NULL};
    char *fetch_none[] = {(char *)cp, "--connect", connect, "--identity", idb,
                          "-f", "nothing.txt", dest, "-s", fetched, NULL};
    listener = spawn_cp(cp, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    CHECK(run_cp(cp, out, sizeof(out), fetch_in) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/hello.txt", fetched) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == 15 &&
          !memcmp(buf, "inside the jail", 15));
    CHECK(run_cp(cp, out, sizeof(out), fetch_up) != 0 &&
          strstr(out, "not allowed"));
    CHECK(run_cp(cp, out, sizeof(out), fetch_none) != 0 &&
          strstr(out, "does not have"));
    CHECK(snprintf(path, sizeof(path), "%s/outside.txt", fetched) > 0);
    CHECK(access(path, F_OK) != 0);
    stop_cp(listener, lfd);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("cp tool tests passed");
}
/* Both directions of push and fetch against the unmodified reference rncp. */
static void cp_reference(const char *exe, const char *cp, const char *python) {
  char dir[] = "/tmp/rnc-cp-ref-XXXXXX", cfg[256], key[256], admin[256],
       refcfg[300], refconf[320], jail[300], r1[300], r2[300], fetched[300],
       idl[300], ref_l[300], ref_c[300], connect[64], dest[33], out[8192],
       listen_out[8192], payload[300], jailed[300], outside[300], path[400],
       text[2048], identity[33], buf[3000];
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  uint8_t bytes[3000];
  size_t i;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(refcfg, sizeof(refcfg), "%s/refcfg", dir) > 0 &&
        !mkdir(refcfg, 0700));
  CHECK(snprintf(refconf, sizeof(refconf), "%s/config", refcfg) > 0);
  CHECK(snprintf(jail, sizeof(jail), "%s/jail", dir) > 0 && !mkdir(jail, 0700));
  CHECK(snprintf(r1, sizeof(r1), "%s/r1", dir) > 0 && !mkdir(r1, 0700));
  CHECK(snprintf(r2, sizeof(r2), "%s/r2", dir) > 0 && !mkdir(r2, 0700));
  CHECK(snprintf(fetched, sizeof(fetched), "%s/fetched", dir) > 0 &&
        !mkdir(fetched, 0700));
  CHECK(snprintf(idl, sizeof(idl), "%s/id_ours", dir) > 0);
  CHECK(snprintf(ref_l, sizeof(ref_l), "%s/id_ref_l", dir) > 0);
  CHECK(snprintf(ref_c, sizeof(ref_c), "%s/id_ref_c", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(payload, sizeof(payload), "%s/payload.bin", dir) > 0);
  CHECK(snprintf(jailed, sizeof(jailed), "%s/hello.txt", jail) > 0);
  CHECK(snprintf(outside, sizeof(outside), "%s/outside.txt", dir) > 0);
  for (i = 0; i < sizeof(bytes); ++i)
    bytes[i] = (uint8_t)(i * 17u + 3u);
  file_bytes(payload, (const char *)bytes, sizeof(bytes));
  file_bytes(jailed, "inside the jail", 15);
  file_bytes(outside, "secret", 6);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = No\n"
                 "[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
                 "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 port) > 0);
  config_file(refconf, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);

  /* reference listens and fetches are served; ours pushes and pulls */
  {
    char *ref_listen[] = {(char *)python, "-u", "-m", "RNS.Utilities.rncp",
                          "--config", refcfg, "-l", "-n", "-F", "-j", jail,
                          "-s", r1, "-b", "0", "-i", ref_l, "-v", NULL};
    char *push[] = {(char *)cp, "--connect", connect, "--identity", idl, payload,
                    dest, "-w", "30", NULL};
    char *pull[] = {(char *)cp, "--connect", connect, "--identity", idl, "-f",
                    "hello.txt", dest, "-s", fetched, "-w", "30", NULL};
    char *pull_up[] = {(char *)cp, "--connect", connect, "--identity", idl, "-f",
                       "../outside.txt", dest, "-s", fetched, "-w", "30", NULL};
    listener = spawn_cp(python, &lfd, ref_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rncp listening on <", listen_out, sizeof(listen_out), 60);
    read_until(lfd, ">", listen_out, sizeof(listen_out), 5);
    parse_listening(listen_out, dest);
    CHECK(run_cp(cp, out, sizeof(out), push) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/payload.bin", r1) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == sizeof(bytes) &&
          !memcmp(buf, bytes, sizeof(bytes)));
    CHECK(run_cp(cp, out, sizeof(out), pull) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/hello.txt", fetched) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == 15 &&
          !memcmp(buf, "inside the jail", 15));
    CHECK(run_cp(cp, out, sizeof(out), pull_up) != 0);
    stop_cp(listener, lfd);
  }

  /* ours listens and serves; the reference pushes and pulls */
  {
    char *our_listen[] = {(char *)cp, "--connect", connect, "--identity", idl,
                          "-l", "-n", "-F", "-j", jail, "-s", r2, "-b", "0",
                          NULL};
    char *ref_push[] = {(char *)python, "-u", "-m", "RNS.Utilities.rncp",
                        "--config", refcfg, "-i", ref_c, "-w", "30", payload,
                        dest, NULL};
    char *ref_pull[] = {(char *)python, "-u", "-m", "RNS.Utilities.rncp",
                        "--config", refcfg, "-i", ref_c, "-w", "30", "-f",
                        "hello.txt", dest, "-s", fetched, "-O", NULL};
    listener = spawn_cp(cp, &lfd, our_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_listening(listen_out, dest);
    CHECK(unlink(path) == 0);
    CHECK(run_cp(python, out, sizeof(out), ref_push) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/payload.bin", r2) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == sizeof(bytes) &&
          !memcmp(buf, bytes, sizeof(bytes)));
    CHECK(run_cp(python, out, sizeof(out), ref_pull) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/hello.txt", fetched) > 0);
    CHECK(file_read(path, buf, sizeof(buf)) == 15 &&
          !memcmp(buf, "inside the jail", 15));
    stop_cp(listener, lfd);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("cp reference tests passed");
}

static int ctl_run(const char *ctl, char *out, size_t size, ...);
/* ---- the tools stamp what they send, against a daemon that enforces stamps ------------------------------- */
/* Starts a listener and returns its destination; `announced` waits until it has found its announce stamp. */
static pid_t stamp_listener(const char *tool, char *const *args, int *fd, char dest[33], char *out, size_t size,
                            int stamping) {
  pid_t p = spawn_cp(tool, fd, args);
  memset(out, 0, size);
  read_until(*fd, "listening", out, size, 15);
  read_until(*fd, ">\n", out, size, 15);
  { /* "rncp listening on <", "rnx listening for commands on <" and so on */
    const char *at = strstr(strstr(out, "listening"), " on <");
    CHECK(at);
    memcpy(dest, at + 5, 32);
    dest[32] = 0;
  }
  if (stamping)
    read_until(*fd, "Announce stamp ready", out, size, 60);
  return p;
}
static void tool_stamps(const char *exe, const char *cp, const char *x, const char *sh, const char *ctl,
                        const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-tool-stamps-XXXXXX", cfg[256], key[256], admin[256], recv[300], idc[300], idl[300],
       idw[300], connect[64], hash[33], dest[33], out[4096], lout[4096], payload[300], cache[320], text[1024],
       identity[33];
  unsigned port = unused_port();
  int dfd = -1, lfd;
  pid_t daemon = 0, listener;
  live_proc node;
  struct stat st;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(recv, sizeof(recv), "%s/recv", dir) > 0 && !mkdir(recv, 0700));
  CHECK(snprintf(idc, sizeof(idc), "%s/id_client", dir) > 0);
  CHECK(snprintf(idl, sizeof(idl), "%s/id_listener", dir) > 0);
  CHECK(snprintf(idw, sizeof(idw), "%s/id_unstamped", dir) > 0);
  CHECK(snprintf(cache, sizeof(cache), "%s.stamps", idl) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(payload, sizeof(payload), "%s/payload.bin", dir) > 0);
  file_bytes(payload, "stamped", 7);
  write_identity(idc, 11, hash);
  if (reference) { /* an unmodified 1.6.1 transport node that enforces */
    char rdir[300], rcfg[320], line[512];
    CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0 && !mkdir(rdir, 0700));
    CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\n"
                   "destination_cost = 8\npr_cost = 8\n[interfaces]\n[[Server]]\ntype = TCPServerInterface\n"
                   "enabled = Yes\nmode = gateway\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
    config_file(rcfg, text);
    live_spawn(&node, python, reference, live_transport, rdir);
    CHECK(live_expect(&node, "READY", 20000, line, sizeof(line)));
  } else {
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                   "[stamps]\nenforce_stamps = Yes\ndestination_cost = 8\npr_cost = 8\n"
                   "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                   port) > 0);
    config_file(cfg, text);
    daemon = start(exe, cfg, key, admin, &dfd);
    ready_line(dfd, identity);
  }

  { /* cp: a stamping listener is learned and takes a file from a stamping sender */
    char *la[] = {(char *)cp, "--connect", connect, "--identity", idl, "--stamp-value", "10", "-l", "-n", "-s", recv,
                  "-b", "2", NULL};
    char *send[] = {(char *)cp, "--connect", connect, "--identity", idc, "-w", "10", payload, dest, NULL};
    char *unstamped[] = {(char *)cp, "--connect", connect, "--identity", idc, "--stamp-value", "0", "-w", "4",
                         payload, dest, NULL};
    listener = stamp_listener(cp, la, &lfd, dest, lout, sizeof(lout), 1);
    CHECK(run_cp(cp, out, sizeof(out), send) == 0 && strstr(out, "Transfer complete"));
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
    CHECK(!stat(cache, &st) && (st.st_mode & 077) == 0);
    /* the saved stamp is used by the next run */
    la[12] = "0"; /* -b 0: announce once, so a later sender has to ask for the path */
    listener = stamp_listener(cp, la, &lfd, dest, lout, sizeof(lout), 1);
    CHECK(!strstr(lout, "Generating announce stamp"));
    /* The node repeats the announce some seconds after hearing it (about 6 s after the listener starts), and whoever
     * is connected then learns the path without asking. An unstamped sender must start after that. */
    usleep(8000000);
    /* a sender's path request is filtered when it does not stamp; a stamped one is answered */
    CHECK(run_cp(cp, out, sizeof(out), unstamped) != 0 && !strstr(out, "Transfer complete"));
    CHECK(run_cp(cp, out, sizeof(out), send) == 0 && strstr(out, "Transfer complete"));
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
  }
  { /* a listener that does not stamp is filtered: nobody finds a path to it */
    char *la[] = {(char *)cp, "--connect", connect, "--identity", idw, "--stamp-value", "0", "-l", "-n", "-s", recv,
                  "-b", "2", NULL};
    char *send[] = {(char *)cp, "--connect", connect, "--identity", idc, "-w", "5", payload, dest, NULL};
    listener = stamp_listener(cp, la, &lfd, dest, lout, sizeof(lout), 0);
    CHECK(run_cp(cp, out, sizeof(out), send) != 0 && !strstr(out, "Transfer complete"));
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
  }
  { /* x */
    char *la[] = {(char *)x, "--connect", connect, "--identity", idl, "--stamp-value", "10", "-l", "-a", hash, NULL};
    char *run[] = {(char *)x, "--connect", connect, "--identity", idc, "-w", "10", dest, "echo stamped-x", NULL};
    listener = stamp_listener(x, la, &lfd, dest, lout, sizeof(lout), 1);
    CHECK(run_cp(x, out, sizeof(out), run) == 0 && strstr(out, "stamped-x"));
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
  }
  { /* sh */
    char *la[] = {(char *)sh, "--connect", connect, "--identity", idl, "--stamp-value", "10", "-l", "-a", hash,
                  "-b", "2", NULL};
    char *run[] = {(char *)sh, "--connect", connect, "--identity", idc, "-w", "10", dest, "--", "echo", "stamped-sh",
                   NULL};
    listener = stamp_listener(sh, la, &lfd, dest, lout, sizeof(lout), 1);
    CHECK(run_cp(sh, out, sizeof(out), run) == 0 && strstr(out, "stamped-sh"));
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
  }
  { /* x and sh used the same identity file since: cp's saved stamp is still there */
    char *la[] = {(char *)cp, "--connect", connect, "--identity", idl, "--stamp-value", "10", "-l", "-n", "-s", recv,
                  NULL};
    listener = stamp_listener(cp, la, &lfd, dest, lout, sizeof(lout), 1);
    CHECK(!strstr(lout, "Generating announce stamp"));
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
  }
  { /* ctl path: its request, sent into a shared instance, goes on to the enforcing node with its stamp */
    char fcfg[300], fkey[300], fadmin[300], port_arg[16], data_arg[16];
    unsigned data = unused_port(), control = unused_port();
    char *la[] = {(char *)cp, "--connect", connect, "--identity", idl, "--stamp-value", "10", "-l", "-n", "-s", recv,
                  "-b", "0", NULL};
    pid_t front;
    int ffd;
    CHECK(snprintf(fcfg, sizeof(fcfg), "%s/front", dir) > 0);
    CHECK(snprintf(fkey, sizeof(fkey), "%s/front_id", dir) > 0);
    CHECK(snprintf(fadmin, sizeof(fadmin), "%s/front_admin", dir) > 0);
    CHECK(snprintf(port_arg, sizeof(port_arg), "%u", control) > 0);
    CHECK(snprintf(data_arg, sizeof(data_arg), "%u", data) > 0);
    listener = stamp_listener(cp, la, &lfd, dest, lout, sizeof(lout), 1);
    sleep(9); /* announced once, and the node's retransmission of it is over, before the front daemon exists */
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = No\nshare_instance = Yes\nshared_instance_type = tcp\n"
                   "shared_instance_port = %u\ninstance_control_port = %u\n[interfaces]\n[[Up]]\n"
                   "type = TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                   data, control, port) > 0);
    config_file(fcfg, text);
    front = start(exe, fcfg, fkey, fadmin, &ffd);
    ready_line(ffd, identity);
    usleep(8000000); /* past the repeat of the announce, as above */
    CHECK(ctl_run(ctl, out, sizeof(out), "path", dest, "--port", port_arg, "--data-port", data_arg, "--identity",
                  fkey, "-w", "4", "--stamp-value", "0", NULL) != 0);
    CHECK(ctl_run(ctl, out, sizeof(out), "path", dest, "--port", port_arg, "--data-port", data_arg, "--identity",
                  fkey, "-w", "10", NULL) == 0);
    stop(front, ffd);
    kill(listener, SIGKILL);
    CHECK(reap(listener, NULL) == listener);
    close(lfd);
  }
  if (reference)
    live_end(&node);
  else
    stop(daemon, dfd);
  puts("tool stamp tests passed");
}

/* ---- reticulum-c-x (rnx compatible remote execution) -------------------- */
static void parse_after(const char *text, const char *needle, char hash[33]) {
  const char *at = strstr(text, needle);
  CHECK(at);
  memcpy(hash, at + strlen(needle), 32);
  hash[32] = 0;
}
static void transport_config(const char *cfg, unsigned port);
static int x_run(const char *x, const char *connect, char *out, size_t size,
                 const char *identity, ...) {
  char *args[32];
  size_t n = 0;
  va_list ap;
  const char *a;
  args[n++] = (char *)x;
  args[n++] = "--connect";
  args[n++] = (char *)connect;
  args[n++] = "--identity";
  args[n++] = (char *)identity;
  va_start(ap, identity);
  while ((a = va_arg(ap, const char *)) != NULL && n < 31)
    args[n++] = (char *)a;
  va_end(ap);
  args[n] = NULL;
  return run_cp(x, out, size, args);
}
static void x_tools(const char *exe, const char *x) {
  char dir[] = "/tmp/rnc-node-x-XXXXXX", cfg[256], key[256], admin[256],
       idb[300], idc[300], idl[300], connect[64], hash_b[33], hash_c[33],
       dest[33], out[8192], listen_out[8192], marker[300], touch[400],
       text[2048], identity[33], cmd[400];
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  time_t started;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(idc, sizeof(idc), "%s/id_c", dir) > 0);
  CHECK(snprintf(idl, sizeof(idl), "%s/id_l", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(marker, sizeof(marker), "%s/marker", dir) > 0);
  write_identity(idb, 21, hash_b);
  write_identity(idc, 77, hash_c);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  {
    char *listen_args[] = {(char *)x, "--connect", connect, "--identity", idl,
                           "-l", "-a", hash_b, NULL};
    listener = spawn_cp(x, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rnx listening for commands on <", listen_out,
               sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "rnx listening for commands on <", dest);
  }
  /* output comes back; the exit code is only mirrored with -m */
  /* every run closes its link, so far more runs than link slots work */
  {
    unsigned k;
    for (k = 0; k < 12; ++k)
      CHECK(x_run(x, connect, out, sizeof(out), idb, dest, "echo again", NULL) == 0);
  }
  CHECK(x_run(x, connect, out, sizeof(out), idb, dest, "echo hello world", NULL) == 0 && strstr(out, "hello world"));
  CHECK(x_run(x, connect, out, sizeof(out), idb, "-m", dest, "sh -c 'exit 3'", NULL) == 3);
  CHECK(x_run(x, connect, out, sizeof(out), idb, dest, "sh -c 'exit 3'", NULL) == 0);
  CHECK(x_run(x, connect, out, sizeof(out), idb, "--stdin", "abc", dest, "cat", NULL) == 0 && strstr(out, "abc"));
  CHECK(x_run(x, connect, out, sizeof(out), idb, "--stdout", "3", dest, "echo abcdefgh", NULL) == 0 &&
        strstr(out, "abc") && !strstr(out, "abcd") &&
        strstr(out, "stdout truncated to 3 bytes"));
  CHECK(x_run(x, connect, out, sizeof(out), idb, dest, "sh -c 'echo oops 1>&2'", NULL) == 0 && strstr(out, "oops"));
  CHECK(x_run(x, connect, out, sizeof(out), idb, dest, "/no/such/binary", NULL) == 248 &&
        strstr(out, "Remote could not execute command"));
  /* a command that outlives its timeout is stopped */
  started = time(NULL);
  CHECK(x_run(x, connect, out, sizeof(out), idb, "-w", "2", dest, "sleep 30", NULL) == 0);
  CHECK(time(NULL) - started < 15);
  /* an identity that is not allowed cannot run anything */
  CHECK(snprintf(touch, sizeof(touch), "touch %s", marker) > 0);
  CHECK(x_run(x, connect, out, sizeof(out), idc, "-w", "5", dest, touch, NULL) != 0);
  CHECK(access(marker, F_OK) != 0);
  {
    int rc_ = x_run(x, connect, out, sizeof(out), idb, dest, touch, NULL);
    if (rc_)
      fprintf(stderr, "touch as B failed (%d):\n%s\n", rc_, out);
    CHECK(rc_ == 0);
  }
  CHECK(access(marker, F_OK) == 0);
  /* -x: a prompt, one command per line over the same listener, the last exit code shown in the prompt,
   * ending on exit, quit or end of input */
  {
    char script[1024];
    char *args[] = {"/bin/sh", "-c", script, NULL};
    CHECK(snprintf(script, sizeof(script),
                   "printf 'echo first\\nsh -c \"exit 3\"\\necho third\\nclear\\nexit\\necho never\\n' | %s --connect %s "
                   "--identity %s -x %s",
                   x, connect, idb, dest) > 0);
    CHECK(run_cp("/bin/sh", out, sizeof(out), args) == 0);
    CHECK(strstr(out, "first"));
    CHECK(strstr(out, "3> ") && strstr(out, "third") && !strstr(out, "never"));
    CHECK(snprintf(script, sizeof(script), "printf 'echo only\\n' | %s --connect %s --identity %s -x %s", x, connect,
                   idb, dest) > 0);
    CHECK(run_cp("/bin/sh", out, sizeof(out), args) == 0 && strstr(out, "only")); /* end of input ends it too */
    CHECK(x_run(x, connect, out, sizeof(out), idb, "-x", dest, "echo extra", NULL) != 0); /* no command with -x */
  }
  /* -W caps how long the result may take: the command outlasts it and the run ends at once */
  started = time(NULL);
  CHECK(x_run(x, connect, out, sizeof(out), idb, "-w", "30", "-W", "2", dest, "sleep 6", NULL) == 244);
  CHECK(time(NULL) - started < 5);
  /* -p prints the identity and where it listens without connecting; the allow list may be a file in
   * ~/.rnx/allowed_identities (entries of 32 characters, others ignored) */
  {
    char home[400], rnx_dir[420], allowed[460], want[64], listing[200], idl2[300], dest2[33];
    char *saved_home = getenv("HOME");
    char *print_args[] = {(char *)x, "--identity", idb, "-p", NULL};
    char *listen2[] = {(char *)x, "--connect", connect, "--identity", idl2, "-l", NULL};
    uint8_t key_b[64], name_hash[10], dest_b[16];
    rnc_identity id_b;
    pid_t second;
    int sfd;
    CHECK(file_read(idb, (char *)key_b, 64) == 64 && rnc_identity_from_private(&id_b, key_b) == RNC_OK);
    CHECK(rnc_destination_hash("rnx.execute", &id_b, name_hash, dest_b) == RNC_OK);
    CHECK(run_cp(x, out, sizeof(out), print_args) == 0);
    hex_of(dest_b, 16, want);
    CHECK(strstr(out, "Identity     : <") && strstr(out, hash_b) && strstr(out, "Listening on : <") && strstr(out, want));
    rnc_identity_clear(&id_b);
    CHECK(snprintf(idl2, sizeof(idl2), "%s/id_l2", dir) > 0);
    CHECK(snprintf(home, sizeof(home), "%s/home", dir) > 0 && !mkdir(home, 0700));
    CHECK(snprintf(rnx_dir, sizeof(rnx_dir), "%s/.rnx", home) > 0 && !mkdir(rnx_dir, 0700));
    CHECK(snprintf(allowed, sizeof(allowed), "%s/allowed_identities", rnx_dir) > 0);
    CHECK(snprintf(listing, sizeof(listing), "junk\r\n%s\r\n", hash_c) > 0);
    file_bytes(allowed, listing, strlen(listing));
    CHECK(setenv("HOME", home, 1) == 0);
    second = spawn_cp(x, &sfd, listen2);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(sfd, "rnx listening for commands on <", listen_out, sizeof(listen_out), 10);
    read_until(sfd, ">\n", listen_out, sizeof(listen_out), 10);
    CHECK(setenv("HOME", saved_home ? saved_home : "/", 1) == 0);
    parse_after(listen_out, "rnx listening for commands on <", dest2);
    CHECK(x_run(x, connect, out, sizeof(out), idc, dest2, "echo from-file", NULL) == 0 && strstr(out, "from-file"));
    CHECK(x_run(x, connect, out, sizeof(out), idb, "-w", "5", dest2, "echo denied", NULL) != 0);
    stop_cp(second, sfd);
  }
  (void)cmd;
  stop_cp(listener, lfd);
  stop(daemon, dfd);
  remove_tree(dir);
  puts("x tool tests passed");
}
/* rnstatus -R and rnpath -R equivalents: reticulum-c-ctl asks another instance's management destination. */
static void ctl_remote_test(const char *exe, const char *ctl) {
  char dir[] = "/tmp/rnc-node-rem-XXXXXX", cfg[256], key[256], admin[256], idb[300], idc[300], attach[64],
       hash_b[33], hash_c[33], daemon[33], out[16384], text[1024], announced[33];
  unsigned port = unused_port(), entropy = 5, waited;
  uint8_t seed_key[64] = {9}, raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  rnc_identity announcer;
  rnc_packet announce;
  size_t raw_size, framed_size, k;
  int fd, feed;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/node-identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(idc, sizeof(idc), "%s/id_c", dir) > 0);
  CHECK(snprintf(attach, sizeof(attach), "127.0.0.1:%u", port) > 0);
  write_identity(idb, 31, hash_b);
  write_identity(idc, 71, hash_c);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\nenable_remote_management = Yes\n"
                 "remote_management_allowed = %s\n[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 hash_b, port) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, daemon);
  /* give the daemon one path to report */
  CHECK(rnc_identity_from_private(&announcer, seed_key) == RNC_OK &&
        rnc_announce_create(&announcer, "reticulum_c.ctl.remote", NULL, 0, (uint64_t)time(NULL), rng, &entropy,
                            &announce) == RNC_OK);
  CHECK(rnc_packet_encode(&announce, raw, sizeof(raw), &raw_size) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, raw_size, framed, sizeof(framed), &framed_size) == RNC_OK);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(announced + 2 * k, 3, "%02x", announce.destination[k]) == 2);
  feed = tcp_connect(port);
  CHECK(write(feed, framed, framed_size) == (ssize_t)framed_size);
  for (waited = 0; waited < 100 && !admin_has_path(admin, announced); ++waited) {
    struct timespec ts = {0, 50000000};
    nanosleep(&ts, NULL);
  }
  CHECK(waited < 100);
  /* the allowed identity gets statistics and the path table; the filter and the hop limit still work */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-R", daemon, "--attach", attach, "--mgmt-identity", idb, "-w", "20",
                NULL) == 0 &&
        strstr(out, "Status") && strstr(out, "Transport Instance <"));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-t", "-R", daemon, "--attach", attach, "--mgmt-identity", idb, "-w", "20",
                NULL) == 0 &&
        strstr(out, announced));
  CHECK(ctl_run(ctl, out, sizeof(out), "path", "-r", "-R", daemon, "--attach", attach, "--mgmt-identity", idb, "-w", "20",
                NULL) == 0);
  /* an identity that is not on the allow list is refused */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-R", daemon, "--attach", attach, "--mgmt-identity", idc, "-w", "8",
                NULL) != 0);
  /* a remote query needs somewhere to attach and an identity */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-R", daemon, NULL) != 0);
  close(feed);
  stop(p, fd);
  remove_tree(dir);
  puts("ctl remote tests passed");
}
/* The stand-alone examples (examples/example_announce.c, example_request.c) against the daemon. */
static void examples_test(const char *exe, const char *announce, const char *request, const char *echo) {
  char dir[] = "/tmp/rnc-node-ex-XXXXXX", cfg[256], key[256], admin[256], id_a[300], id_b[300], id_s[300],
       connect[64], dest[33], out[4096], listen_out[4096], text[1024], identity[33], hash[33];
  unsigned port = unused_port();
  int dfd, afd, bfd, sfd;
  pid_t daemon, a, b, server;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(id_a, sizeof(id_a), "%s/id_a", dir) > 0);
  CHECK(snprintf(id_b, sizeof(id_b), "%s/id_b", dir) > 0);
  CHECK(snprintf(id_s, sizeof(id_s), "%s/id_s", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  write_identity(id_a, 5, hash);
  write_identity(id_b, 50, hash);
  write_identity(id_s, 95, hash);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\ndestination_cost = 8\npr_cost = 8\n"
                 "[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  /* A listens for one announce; B announces; A prints B's destination and text */
  {
    char *listen_args[] = {(char *)announce, "--connect", connect, "--identity", id_a, "--app-data", "first",
                           "--count", "1", NULL};
    char *other_args[] = {(char *)announce, "--connect", connect, "--identity", id_b, "--app-data",
                          "second one", NULL};
    int status;
    a = spawn_cp(announce, &afd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(afd, "announcing <", listen_out, sizeof(listen_out), 10);
    read_until(afd, ">\n", listen_out, sizeof(listen_out), 10);
    b = spawn_cp(announce, &bfd, other_args);
    memset(out, 0, sizeof(out));
    read_until(bfd, ">\n", out, sizeof(out), 10);
    read_until(afd, "second one", listen_out, sizeof(listen_out), 20);
    CHECK(strstr(listen_out, "heard <") && strstr(listen_out, " hop"));
    CHECK(reap(a, &status) == a && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(afd);
    stop_cp(b, bfd);
  }
  /* a request service: the answer is the text reversed */
  {
    char *serve_args[] = {(char *)request, "--connect", connect, "--identity", id_s, "server", NULL};
    char *call_args[] = {(char *)request, "--connect", connect, "--identity", id_a, "client", dest, "hello world", NULL};
    server = spawn_cp(request, &sfd, serve_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(sfd, "serving /reverse on <", listen_out, sizeof(listen_out), 10);
    read_until(sfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "serving /reverse on <", dest);
    CHECK(run_cp(request, out, sizeof(out), call_args) == 0);
    CHECK(strstr(out, "dlrow olleh"));
    stop_cp(server, sfd);
    CHECK(run_cp(request, out, sizeof(out), (char *[]){(char *)request, "--connect", connect, "--identity", id_a, "client", "00000000000000000000000000000000", "x", NULL}) != 0);
  }
  /* echo: the server proves, the client reports the round trip */
  {
    char id_e[300], echo_dest[33];
    char *serve_args[] = {(char *)echo, "--connect", connect, "--identity", id_s, "server", NULL};
    char *ping_args[] = {(char *)echo, "--connect", connect, "--identity", id_a, "--count", "2", "client", echo_dest, NULL};
    (void)id_e;
    server = spawn_cp(echo, &sfd, serve_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(sfd, "Echo server <", listen_out, sizeof(listen_out), 10);
    read_until(sfd, ">", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "Echo server <", echo_dest);
    CHECK(run_cp(echo, out, sizeof(out), ping_args) == 0);
    CHECK(strstr(out, "Sent echo request to <") && strstr(out, "Valid reply received from <") &&
          strstr(out, "round-trip time is"));
    memset(listen_out, 0, sizeof(listen_out));
    read_until(sfd, "proof sent", listen_out, sizeof(listen_out), 10);
    CHECK(strstr(listen_out, "Received packet from echo client, proof sent"));
    stop_cp(server, sfd);
    /* nobody there: the client reports it and fails */
    CHECK(run_cp(echo, out, sizeof(out), (char *[]){(char *)echo, "--connect", connect, "--identity", id_a, "client",
                                                    "00000000000000000000000000000000", NULL}) != 0);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("example tests passed");
}
/* The reference rnx against ours, both directions. */
/* Runs `reticulum-c-x ... DESTINATION COMMAND | tail`, so large output is not captured in this process. */
static void x_pipe(const char *x, const char *connect, const char *identity, const char *dest, const char *command,
                   const char *then, char *out, size_t size) {
  char script[1200];
  char *args[] = {"/bin/sh", "-c", script, NULL};
  CHECK(snprintf(script, sizeof(script), "%s --connect %s --identity %s -w 60 %s \"%s\" 2>/dev/null | %s", x, connect, identity, dest,
                 command, then) < (int)sizeof(script));
  memset(out, 0, size);
  CHECK(run_cp("/bin/sh", out, size, args) == 0);
}
/* rnx without the old limits: commands run for as long as the client allows and beside each other, and output of
 * several MiB comes back whole. */
static void x_limits(const char *exe, const char *x) {
  char dir[] = "/tmp/rnc-x-lim-XXXXXX", cfg[300], key[300], admin[300], idb[300], idl[300], idc[300], connect[40],
       hash_b[33], hash_c[33], dest[33], out[8192], listen_out[4096], node_id[33];
  unsigned port = unused_port();
  pid_t daemon, listener, slow;
  int dfd, lfd, sfd, status;
  time_t started;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0 &&
        snprintf(idc, sizeof(idc), "%s/id_c", dir) > 0 && snprintf(idl, sizeof(idl), "%s/id_l", dir) > 0 &&
        snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  write_identity(idb, 21, hash_b);
  write_identity(idc, 77, hash_c);
  /* spawn_cp starts listeners without stamps, so not transport_config */
  write_config(cfg, "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[TCP]]\n"
               "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, node_id);
  {
    char *listen_args[] = {(char *)x, "--connect", connect, "--identity", idl, "-l", "-a", hash_b, "-a", hash_c, NULL};
    listener = spawn_cp(x, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rnx listening for commands on <", listen_out, sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "rnx listening for commands on <", dest);
  }
  { /* a command longer than 25 seconds, and another one answered while it runs */
    char *slow_args[] = {(char *)x, "--connect", connect, "--identity", idb, "-w", "45", dest,
                         "sh -c 'sleep 28; echo slept-it-out'", NULL};
    char slow_out[4096] = "";
    started = time(NULL);
    slow = spawn_cp(x, &sfd, slow_args);
    CHECK(poll(NULL, 0, 3000) == 0);
    {
      time_t quick = time(NULL);
      CHECK(x_run(x, connect, out, sizeof(out), idc, dest, "echo meanwhile", NULL) == 0 && strstr(out, "meanwhile"));
      CHECK(time(NULL) - quick < 10);
    }
    read_until(sfd, "slept-it-out", slow_out, sizeof(slow_out), 45);
    CHECK(reap(slow, &status) == slow && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(time(NULL) - started >= 27);
    close(sfd);
  }
  /* 5 MiB of output arrives whole */
  x_pipe(x, connect, idb, dest, "sh -c 'head -c 5242880 /dev/zero | tr \\\\\\\\0 a'", "wc -c", out, sizeof(out));
  CHECK(strtoul(out, NULL, 10) == 5242880ul);
  /* both streams large at once share the room */
  x_pipe(x, connect, idb, dest, "sh -c 'head -c 3000000 /dev/zero; head -c 3000000 /dev/zero 1>&2'", "wc -c", out,
         sizeof(out));
  CHECK(strtoul(out, NULL, 10) == 3000000ul);
  /* more than the request service carries is cut, and said to be */
  x_pipe(x, connect, idb, dest, "head -c 20000000 /dev/zero", "tail -c 200", out, sizeof(out));
  {
    char text[8192];
    size_t i, n = 0;
    for (i = 0; i < sizeof(out); ++i)
      if (out[i])
        text[n++] = out[i];
    text[n] = 0;
    CHECK(strstr(text, "Output truncated before being returned:") && strstr(text, "stdout truncated to 16"));
  }
  stop_cp(listener, lfd);
  stop(daemon, dfd);
  remove_tree(dir);
  puts("x limit tests passed");
}
static void x_reference(const char *exe, const char *x, const char *python) {
  char dir[] = "/tmp/rnc-x-ref-XXXXXX", cfg[256], key[256], admin[256],
       refcfg[300], refconf[320], idl[300], ref_l[300], ref_c[300], connect[64],
       hash_ref[33], dest[33], out[8192], listen_out[8192], text[2048],
       identity[33];
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(refcfg, sizeof(refcfg), "%s/refcfg", dir) > 0 &&
        !mkdir(refcfg, 0700));
  CHECK(snprintf(refconf, sizeof(refconf), "%s/config", refcfg) > 0);
  CHECK(snprintf(idl, sizeof(idl), "%s/id_ours", dir) > 0);
  CHECK(snprintf(ref_l, sizeof(ref_l), "%s/id_ref_l", dir) > 0);
  CHECK(snprintf(ref_c, sizeof(ref_c), "%s/id_ref_c", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  write_identity(ref_c, 33, hash_ref);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = No\n"
                 "[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
                 "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 port) > 0);
  config_file(refconf, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);

  /* ours executes for the reference */
  {
    char *our_listen[] = {(char *)x, "--connect", connect, "--identity", idl,
                          "-l", "-a", hash_ref, NULL};
    char *ref_run[] = {(char *)python, "-u", "-m", "RNS.Utilities.rnx",
                       "--config", refcfg, "-i", ref_c, "-w", "30", "-m", dest,
                       "sh -c 'echo from-ours; exit 4'", NULL};
    listener = spawn_cp(x, &lfd, our_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "rnx listening for commands on <", dest);
    CHECK(run_cp(python, out, sizeof(out), ref_run) == 4 &&
          strstr(out, "from-ours"));
    { /* 3 MiB to the reference */
      char script[1500];
      char *big[] = {"/bin/sh", "-c", script, NULL};
      CHECK(snprintf(script, sizeof(script),
                     "%s -u -m RNS.Utilities.rnx --config %s -i %s -w 90 %s "
                     "\"sh -c 'head -c 3145728 /dev/zero | tr \\\\\\\\0 c'\" | tr -cd c | wc -c",
                     python, refcfg, ref_c, dest) < (int)sizeof(script));
      memset(out, 0, sizeof(out));
      CHECK(run_cp("/bin/sh", out, sizeof(out), big) == 0);
      CHECK(strtoul(out, NULL, 10) >= 3145728ul); /* the reference's progress text may add a few */
    }
    stop_cp(listener, lfd);
  }
  /* the reference executes for ours */
  {
    char *ref_listen[] = {(char *)python, "-u", "-m", "RNS.Utilities.rnx",
                          "--config", refcfg, "-l", "-n", "-i", ref_l, "-v",
                          NULL};
    char *run[] = {(char *)x, "--connect", connect, "--identity", idl, "-m",
                   "-w", "30", dest, "sh -c 'echo from-ref; exit 5'", NULL};
    listener = spawn_cp(python, &lfd, ref_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rnx listening for commands on <", listen_out,
               sizeof(listen_out), 60);
    read_until(lfd, ">", listen_out, sizeof(listen_out), 5);
    parse_after(listen_out, "rnx listening for commands on <", dest);
    CHECK(run_cp(x, out, sizeof(out), run) == 5 && strstr(out, "from-ref"));
    /* 3 MiB from the reference */
    x_pipe(x, connect, idl, dest, "sh -c 'head -c 3145728 /dev/zero | tr \\\\0 b'", "wc -c", out, sizeof(out));
    CHECK(strtoul(out, NULL, 10) == 3145728ul);
    stop_cp(listener, lfd);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("x reference tests passed");
}

/* ---- reticulum-c-sh (rnsh compatible remote shell) ----------------------- */
/* Like run_cp, but feeds `input` to the command's standard input. */
static int run_cp_input(const char *cp, char *out, size_t size, char *const *args,
                        const char *input) {
  int out_fds[2], in_fds[2], status;
  size_t n = 0;
  pid_t p;
  unsigned tries;
  CHECK(!pipe(out_fds) && !pipe(in_fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(out_fds[0]);
    close(in_fds[1]);
    CHECK(dup2(out_fds[1], STDOUT_FILENO) >= 0 &&
          dup2(out_fds[1], STDERR_FILENO) >= 0 && dup2(in_fds[0], STDIN_FILENO) >= 0);
    close(out_fds[1]);
    close(in_fds[0]);
    execv(cp, args);
    _exit(127);
  }
  close(out_fds[1]);
  close(in_fds[0]);
  if (input && *input) { /* a program may be done before it has read all of it */
    void (*before)(int) = signal(SIGPIPE, SIG_IGN);
    const ssize_t put = write(in_fds[1], input, strlen(input));
    CHECK(put == (ssize_t)strlen(input) || (put < 0 ? errno == EPIPE : put > 65536));
    (void)signal(SIGPIPE, before);
  }
  close(in_fds[1]);
  for (tries = 0; tries < 900; ++tries) {
    struct pollfd pf = {out_fds[0], POLLIN, 0};
    int r = poll(&pf, 1, 100);
    CHECK(r >= 0);
    if (r > 0) {
      ssize_t got = read(out_fds[0], out + n, size - 1 - n);
      if (got <= 0)
        break;
      n += (size_t)got;
      CHECK(n < size - 1);
    }
  }
  CHECK(tries < 900);
  out[n] = 0;
  close(out_fds[0]);
  CHECK(reap(p, &status) == p && WIFEXITED(status));
  return WEXITSTATUS(status);
}
/* Waits until the program has put its terminal into raw mode. Typed before that, Enter arrives as a newline instead
 * of a carriage return (and "~" escapes are not recognised); how long the program takes depends on the machine.
 * The settings are read from the program's end of the terminal: macOS does not give them at the controlling end. */
static void type_when_raw(int master) {
  uint64_t deadline = now_ms() + 60000u;
  for (;;) {
    struct timespec nap = {0, 20000000};
    struct termios t;
    const char *name = ptsname(master);
    int slave = name ? open(name, O_RDWR | O_NOCTTY) : -1, known, raw;
    CHECK(slave >= 0);
    known = !tcgetattr(slave, &t);
    raw = known && !(t.c_lflag & ICANON);
    close(slave);
    CHECK(known);
    if (raw || now_ms() >= deadline)
      return;
    nanosleep(&nap, NULL);
  }
}
/* Runs a command with a real terminal on stdin, stdout and stderr and returns
 * what it wrote to the terminal. */
static int run_in_pty(const char *cp, char *out, size_t size, char *const *args,
                      const char *typed) {
  int master = posix_openpt(O_RDWR | O_NOCTTY), status = 0;
  size_t n = 0;
  pid_t p;
  uint64_t deadline;
  int reaped = 0;
  CHECK(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    int slave = open(ptsname(master), O_RDWR);
    CHECK(slave >= 0);
    CHECK(setsid() >= 0);
    CHECK(ioctl(slave, TIOCSCTTY, 0) == 0);
    CHECK(dup2(slave, 0) >= 0 && dup2(slave, 1) >= 0 && dup2(slave, 2) >= 0);
    close(slave);
    close(master);
    execv(cp, args);
    _exit(127);
  }
  if (typed && *typed) {
    type_when_raw(master);
    CHECK(write(master, typed, strlen(typed)) == (ssize_t)strlen(typed));
  }
  /* by the clock: once the program has closed the terminal every poll returns at once, so counting polls would
   * give up in a moment on a program that is still exiting */
  deadline = now_ms() + 90000u;
  while (!reaped && now_ms() < deadline) {
    struct pollfd pf = {master, POLLIN, 0};
    int r = poll(&pf, 1, 100);
    ssize_t got = 0;
    CHECK(r >= 0);
    if (r > 0) {
      got = read(master, out + n, size - 1 - n);
      if (got > 0)
        n += (size_t)got;
    }
    if (waitpid(p, &status, WNOHANG) == p)
      reaped = 1;
    else if (r > 0 && got <= 0) { /* the terminal is closed: wait for the exit without spinning */
      struct timespec nap = {0, 10000000};
      nanosleep(&nap, NULL);
    }
  }
  CHECK(reaped);
  /* anything the client wrote just before exiting */
  {
    struct pollfd pf = {master, POLLIN, 0};
    while (poll(&pf, 1, 100) > 0) {
      ssize_t got = read(master, out + n, size - 1 - n);
      if (got <= 0)
        break;
      n += (size_t)got;
    }
  }
  out[n] = 0;
  close(master);
  return WIFEXITED(status) ? WEXITSTATUS(status) : 255;
}
static int sh_run(const char *sh, const char *connect, char *out, size_t size,
                  const char *input, const char *identity, ...) {
  char *args[40];
  size_t n = 0;
  va_list ap;
  const char *a;
  args[n++] = (char *)sh;
  args[n++] = "--connect";
  args[n++] = (char *)connect;
  args[n++] = "--identity";
  args[n++] = (char *)identity;
  va_start(ap, identity);
  while ((a = va_arg(ap, const char *)) != NULL && n < 39)
    args[n++] = (char *)a;
  va_end(ap);
  args[n] = NULL;
  return run_cp_input(sh, out, size, args, input);
}
/* A command on a terminal that the test types into step by step. */
typedef struct typist {
  int master;
  pid_t pid;
  size_t used;
  char seen[16384];
} typist;
static void typist_start(typist *t, const char *program, char *const *args) {
  memset(t, 0, sizeof(*t));
  t->master = posix_openpt(O_RDWR | O_NOCTTY);
  CHECK(t->master >= 0 && grantpt(t->master) == 0 && unlockpt(t->master) == 0);
  t->pid = fork();
  CHECK(t->pid >= 0);
  if (!t->pid) {
    int slave = open(ptsname(t->master), O_RDWR);
    CHECK(slave >= 0 && setsid() >= 0 && ioctl(slave, TIOCSCTTY, 0) == 0);
    CHECK(dup2(slave, 0) >= 0 && dup2(slave, 1) >= 0 && dup2(slave, 2) >= 0);
    close(slave);
    close(t->master);
    execv(program, args);
    _exit(127);
  }
}
/* reads the terminal for up to `ms`, or until `needle` (which may be NULL) has appeared */
static int typist_watch(typist *t, const char *needle, unsigned ms) {
  uint64_t end = now_ms() + ms;
  for (;;) {
    struct pollfd p = {t->master, POLLIN, 0};
    if (needle && strstr(t->seen, needle))
      return 1;
    if (now_ms() >= end)
      return 0;
    if (poll(&p, 1, 50) > 0) {
      ssize_t got = read(t->master, t->seen + t->used, sizeof(t->seen) - 1 - t->used);
      if (got <= 0)
        return needle && strstr(t->seen, needle) != NULL;
      t->used += (size_t)got;
      t->seen[t->used] = 0;
    }
  }
}
static void typist_type(typist *t, const char *keys) {
  CHECK(write(t->master, keys, strlen(keys)) == (ssize_t)strlen(keys));
  (void)typist_watch(t, NULL, 700); /* time to cross the link, and for what comes back */
}
static int received_is(const char *path, const char *want) {
  char got[256];
  size_t n = file_read(path, got, sizeof(got) - 1);
  got[n] = 0;
  if (strcmp(got, want))
    fprintf(stderr, "remote received \"%s\", expected \"%s\"\n", got, want);
  return !strcmp(got, want);
}
/* "~L": keys are shown here and held until Enter. The remote program stores exactly what reaches it. */
static void line_mode_session(const char *sh, const char *connect, const char *idb, const char *dest, const char *dir) {
  char file[300], script[600];
  char *args[] = {(char *)sh, "--connect", (char *)connect, "--identity", (char *)idb, (char *)dest,
                  "--", "sh", "-c", script, NULL};
  typist t;
  int status;
  CHECK(snprintf(file, sizeof(file), "%s/received", dir) > 0);
  CHECK(snprintf(script, sizeof(script), "stty raw -echo; echo READY; exec cat > %s", file) > 0);
  typist_start(&t, sh, args);
  CHECK(typist_watch(&t, "READY", 20000));
  typist_type(&t, "\r~?");
  CHECK(strstr(t.seen, "Supported rnsh escape sequences:") && strstr(t.seen, "~L"));
  typist_type(&t, "\r~L");
  CHECK(strstr(t.seen, "Line-interactive mode enabled"));
  CHECK(received_is(file, "\r\r"));
  typist_type(&t, "hello");
  CHECK(strstr(t.seen, "hello") && received_is(file, "\r\r")); /* shown here, not sent */
  typist_type(&t, "\x7f\x7f");
  typist_type(&t, "p\r");
  CHECK(received_is(file, "\r\rhelp\r"));
  typist_type(&t, "ab\t"); /* completion keys send what there is */
  CHECK(received_is(file, "\r\rhelp\rab\t"));
  typist_type(&t, "\r~L");
  CHECK(strstr(t.seen, "Line-interactive mode disabled"));
  typist_type(&t, "z");
  CHECK(received_is(file, "\r\rhelp\rab\t\rz")); /* sent at once again */
  typist_type(&t, "\r~.");
  CHECK(reap(t.pid, &status) == t.pid && WIFEXITED(status) && !WEXITSTATUS(status));
  close(t.master);
}
/* Opens `count` links to a destination reached through a local port and goes away without a word, as a peer whose
 * radio dropped out does, or one that means to take up every place. */
static void silent_links(unsigned port, const char *hex, unsigned count) {
  rnc_identity id;
  rnc_node *node;
  rnc_host *host;
  rnc_host_config tcp = {0};
  rnc_route route;
  rnc_link *link[16] = {0};
  uint8_t destination[16], address[16][16];
  uint64_t now = 1000;
  static unsigned seed = 99; /* goes on from call to call: the same requests again would be dropped as duplicates */
  unsigned k, active = 0, byte;
  for (k = 0; k < 16; ++k) {
    CHECK(sscanf(hex + 2 * k, "%2x", &byte) == 1);
    destination[k] = (uint8_t)byte;
  }
  CHECK(count <= 16 && rnc_identity_generate(&id, mgmt_rng, &seed) == RNC_OK);
  node = rnc_node_new(&id, 0, mgmt_rng, &seed);
  host = node ? rnc_host_new(node) : NULL;
  tcp.kind = RNC_HOST_TCP_CONNECT;
  tcp.address = "127.0.0.1";
  tcp.port = (uint16_t)port;
  CHECK(host && rnc_host_add(host, 1, &tcp) == RNC_OK);
  while (active < count && now < 31000u) {
    rnc_host_event he;
    rnc_link_event le;
    now += 10;
    CHECK(rnc_host_step(host, 10, (uint64_t)time(NULL), now) == RNC_OK);
    if (!link[0] && now % 500 == 0)
      (void)rnc_node_request_path(node, destination, now);
    if (!link[0] && rnc_node_lookup(node, destination, now, &route) == RNC_OK)
      for (k = 0; k < count; ++k) {
        link[k] = rnc_link_new(mgmt_rng, &seed);
        CHECK(link[k] && rnc_link_open(link[k], &route.announce, now) == RNC_OK &&
              rnc_link_address(link[k], address[k]) == RNC_OK &&
              rnc_node_bind_link_on(node, address[k], route.interface_id) == RNC_OK);
      }
    while (rnc_host_poll(host, &he) == RNC_OK)
      for (k = 0; k < count && link[0]; ++k)
        if (he.type == RNC_HOST_NODE && he.node.type == RNC_NODE_LOCAL &&
            !memcmp(he.node.packet.destination, address[k], 16))
          (void)rnc_link_input(link[k], &he.node.packet, now);
    for (active = k = 0; k < count && link[0]; ++k) {
      (void)rnc_link_tick(link[k], now);
      while (rnc_link_poll(link[k], &le) == RNC_OK)
        if (le.type == RNC_LINK_SEND)
          CHECK(rnc_node_send(node, &le.packet, (uint64_t)time(NULL), now) == RNC_OK);
      active += rnc_link_is_active(link[k]) != 0;
    }
  }
  CHECK(active == count);
  for (k = 0; k < 10; ++k) /* what is still on its way goes out */
    CHECK(rnc_host_step(host, 10, (uint64_t)time(NULL), now += 10) == RNC_OK);
  for (k = 0; k < count; ++k)
    rnc_link_free(link[k]);
  rnc_host_free(host);
  rnc_node_free(node);
}
/* More input than the listener keeps for a command. One that reads gets all of it; for one that does not, the session
 * ends with an error, rather than the command going on with a part missing; one that closed its input is not
 * disturbed. */
static void sh_input(const char *exe, const char *sh, const char *which) {
  char dir[] = "/tmp/rnc-node-si-XXXXXX", cfg[256], key[256], admin[256], idb[300], idl[300], connect[64], hash_b[33],
       dest[33], out[16384], listen_out[8192], identity[33];
  const size_t big = 5u * 1024u * 1024u;
  char *input = malloc(big + 1);
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  CHECK(input && !setenv("RNC_STAMP_VALUE", "0", 1) && mkdtemp(dir));
  memset(input, 'i', big);
  input[big] = 0;
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(idl, sizeof(idl), "%s/id_l", dir) > 0 && snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  write_identity(idb, 41, hash_b);
  write_config(cfg, "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[TCP]]\n"
                    "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  {
    char *listen_args[] = {(char *)sh, "--connect", connect, "--identity", idl, "-l", "-a", hash_b, "-b", "0", NULL};
    listener = spawn_cp(sh, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rnsh listening for commands on <", listen_out, sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "rnsh listening for commands on <", dest);
  }
  if (!strcmp(which, "read"))
    CHECK(sh_run(sh, connect, out, sizeof(out), input, idb, "-m", dest, "--", "wc", "-c", NULL) == 0 && strstr(out, "5242880"));
  else if (!strcmp(which, "stuck"))
    CHECK(sh_run(sh, connect, out, sizeof(out), input, idb, "-m", dest, "--", "sleep", "100", NULL) != 0 &&
          strstr(out, "does not read its input"));
  else
    CHECK(sh_run(sh, connect, out, sizeof(out), input, idb, "-m", dest, "--", "sh", "-c", "exec <&-; sleep 60; echo over; exit 3",
                 NULL) == 3 && strstr(out, "over"));
  stop_cp(listener, lfd);
  stop(daemon, dfd);
  free(input);
  remove_tree(dir);
  puts("remote shell input tests passed");
}
static void sh_tools(const char *exe, const char *sh) {
  char dir[] = "/tmp/rnc-node-sh-XXXXXX", cfg[256], key[256], admin[256],
       idb[300], idc[300], idl[300], connect[64], hash_b[33], hash_c[33],
       dest[33], out[262144], listen_out[8192], text[2048], identity[33];
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  /* no announce stamps here (tool_stamps tests them): searching for one can take longer, on a loaded machine,
   * than an initiator waits for the listener to be heard */
  CHECK(!setenv("RNC_STAMP_VALUE", "0", 1));
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(idc, sizeof(idc), "%s/id_c", dir) > 0);
  CHECK(snprintf(idl, sizeof(idl), "%s/id_l", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  write_identity(idb, 41, hash_b);
  write_identity(idc, 88, hash_c);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  {
    char *listen_args[] = {(char *)sh, "--connect", connect, "--identity", idl,
                           "-l", "-a", hash_b, "-b", "0", NULL};
    listener = spawn_cp(sh, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rnsh listening for commands on <", listen_out,
               sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "rnsh listening for commands on <", dest);
  }
  /* pipes: a command, its exit code, stdin and stderr */
  CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "echo",
               "hello", "shell", NULL) == 0 && strstr(out, "hello shell"));
  CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, "-m", dest, "--", "sh",
               "-c", "exit 5", NULL) == 5);
  CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "sh", "-c",
               "exit 5", NULL) == 0);
  CHECK(sh_run(sh, connect, out, sizeof(out), "piped input\n", idb, dest, "--",
               "cat", NULL) == 0 && strstr(out, "piped input"));
  CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "sh", "-c",
               "echo to-stderr 1>&2", NULL) == 0 && strstr(out, "to-stderr"));
  /* the default program takes commands from stdin; the remote identity is set */
  CHECK(sh_run(sh, connect, out, sizeof(out), "echo id=$RNS_REMOTE_IDENTITY\n",
               idb, dest, NULL) == 0 && strstr(out, hash_b));
  /* a lot of output goes through the channel flow control intact */
  CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "seq", "1",
               "30000", NULL) == 0 && strstr(out, "\n30000\n") &&
        strstr(out, "\n15000\n"));
  /* a terminal on the initiator gives the command a terminal too */
  {
    char *args[] = {(char *)sh, "--connect", connect, "--identity", idb, dest,
                    "--", "sh", "-c", "tty; echo cols=$(stty size)", NULL};
    CHECK(run_in_pty(sh, out, sizeof(out), args, NULL) == 0);
    CHECK(strstr(out, "/dev/") && strstr(out, "cols="));
  }
  /* typing into the default shell, then leaving with exit */
  {
    char *args[] = {(char *)sh, "--connect", connect, "--identity", idb, "-m",
                    dest, NULL};
    CHECK(run_in_pty(sh, out, sizeof(out), args,
                     "echo typed-$((6*7))\rexit 4\r") == 4);
    CHECK(strstr(out, "typed-42"));
  }
  /* "~." after a newline ends the session even though the command runs on */
  {
    char *args[] = {(char *)sh, "--connect", connect, "--identity", idb, dest,
                    "--", "sleep", "60", NULL};
    time_t t0 = time(NULL);
    CHECK(run_in_pty(sh, out, sizeof(out), args, "\r~.") == 0);
    CHECK(time(NULL) - t0 < 20);
  }
  line_mode_session(sh, connect, idb, dest, dir);
  /* a command that ignores HUP and TERM is still stopped when the session ends */
  {
    char pidfile[300], script[600], pidtext[32];
    char *args[] = {(char *)sh, "--connect", connect, "--identity", idb, dest,
                    "--", "sh", "-c", script, NULL};
    pid_t victim;
    CHECK(snprintf(pidfile, sizeof(pidfile), "%s/victim.pid", dir) > 0);
    CHECK(snprintf(script, sizeof(script),
                   "echo $$ > %s; trap '' HUP TERM; echo STARTED; while :; do sleep 1; done",
                   pidfile) > 0);
    { /* leave only once the command is running */
      typist t;
      int status;
      typist_start(&t, sh, args);
      CHECK(typist_watch(&t, "STARTED", 60000));
      type_when_raw(t.master);
      typist_type(&t, "\r~.");
      CHECK(reap(t.pid, &status) == t.pid && WIFEXITED(status) && !WEXITSTATUS(status));
      close(t.master);
    }
    CHECK(file_read(pidfile, pidtext, sizeof(pidtext) - 1) > 0);
    victim = (pid_t)atoi(pidtext);
    CHECK(victim > 1);
    {
      unsigned w;
      int gone = 0;
      for (w = 0; w < 50 && !gone; ++w) {
        struct timespec t = {0, 100000000};
        gone = kill(victim, 0) != 0;
        if (!gone)
          nanosleep(&t, NULL);
      }
      CHECK(gone);
    }
    /* and the listener is still serving */
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "echo",
                 "still-up", NULL) == 0 && strstr(out, "still-up"));
  }
  /* links that never identify themselves take up every session, and one that is running keeps its own */
  {
    typist t;
    int status;
    char *args[] = {(char *)sh, "--connect", connect, "--identity", idb, "-m", dest, "--", "sh", "-c",
                    "echo BEGUN; read x; echo got-$x; exit 7", NULL};
    typist_start(&t, sh, args);
    CHECK(typist_watch(&t, "BEGUN", 60000));
    silent_links(port, dest, 3);
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, "-w", "5", dest, "--", "echo", "let-in", NULL) == 0 &&
          strstr(out, "let-in"));
    silent_links(port, dest, 3); /* two of the first are still there */
    type_when_raw(t.master);
    typist_type(&t, "on\r");
    CHECK(typist_watch(&t, "got-on", 20000));
    CHECK(reap(t.pid, &status) == t.pid && WIFEXITED(status) && WEXITSTATUS(status) == 7);
    close(t.master);
  }
  /* an unlisted identity is turned away and runs nothing */
  CHECK(sh_run(sh, connect, out, sizeof(out), "", idc, dest, "--", "echo",
               "intruder", NULL) != 0 && !strstr(out, "intruder") &&
        strstr(out, "Identity not allowed"));
  (void)hash_c;
  /* a listener may refuse remote command lines */
  stop_cp(listener, lfd);
  {
    char *listen_args[] = {(char *)sh, "--connect", connect, "--identity", idl,
                           "-l", "-a", hash_b, "-b", "0", "-C", "--", "echo",
                           "fixed program", NULL};
    listener = spawn_cp(sh, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, NULL) == 0 &&
          strstr(out, "fixed program"));
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "echo",
                 "custom", NULL) != 0 &&
          strstr(out, "not allowed by listener"));
    stop_cp(listener, lfd);
  }
  /* -p prints the identity (and with -l where it listens) without connecting; the allowed identities may come
   * from ~/.config/rnsh/allowed_identities or ~/.rnsh/allowed_identities (lines of 32 characters); -T forces
   * pipe mode on the initiator */
  {
    char home[400], rnsh_dir[420], allowed[460], want[64], listing[200];
    char *saved_home = getenv("HOME");
    char *print_id[] = {(char *)sh, "--identity", idb, "-p", NULL};
    char *print_listen[] = {(char *)sh, "--identity", idb, "-l", "-p", NULL};
    char *listen_args[] = {(char *)sh, "--connect", connect, "--identity", idl, "-l", "-b", "0", NULL};
    uint8_t key_b[64], name_hash[10], dest_b[16];
    rnc_identity id_b;
    CHECK(file_read(idb, (char *)key_b, 64) == 64 && rnc_identity_from_private(&id_b, key_b) == RNC_OK);
    CHECK(rnc_destination_hash("rnsh", &id_b, name_hash, dest_b) == RNC_OK);
    hex_of(dest_b, 16, want);
    CHECK(run_cp(sh, out, sizeof(out), print_id) == 0 && strstr(out, "Identity     : <") && strstr(out, hash_b) &&
          !strstr(out, "Listening on"));
    CHECK(run_cp(sh, out, sizeof(out), print_listen) == 0 && strstr(out, "Listening on : <") && strstr(out, want));
    rnc_identity_clear(&id_b);
    CHECK(snprintf(home, sizeof(home), "%s/home", dir) > 0 && !mkdir(home, 0700));
    CHECK(snprintf(rnsh_dir, sizeof(rnsh_dir), "%s/.rnsh", home) > 0 && !mkdir(rnsh_dir, 0700));
    CHECK(snprintf(allowed, sizeof(allowed), "%s/allowed_identities", rnsh_dir) > 0);
    CHECK(snprintf(listing, sizeof(listing), "short\r\n%s\r\n%s0\r\n", hash_c, hash_b) > 0);
    file_bytes(allowed, listing, strlen(listing));
    CHECK(setenv("HOME", home, 1) == 0);
    listener = spawn_cp(sh, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    CHECK(setenv("HOME", saved_home ? saved_home : "/", 1) == 0);
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idc, "-T", dest, "--", "echo", "from file", NULL) == 0 &&
          strstr(out, "from file"));
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "echo", "denied", NULL) != 0 &&
          !strstr(out, "denied\n"));
    /* the file is read again for every connection: B is added and C taken out without a restart */
    CHECK(snprintf(listing, sizeof(listing), "%s\n", hash_b) > 0);
    file_bytes(allowed, listing, strlen(listing));
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, "-T", dest, "--", "echo", "now in", NULL) == 0 &&
          strstr(out, "now in"));
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idc, dest, "--", "echo", "now out", NULL) != 0 &&
          strstr(out, "Identity not allowed"));
    /* and a deleted file allows nobody */
    CHECK(!unlink(allowed));
    CHECK(sh_run(sh, connect, out, sizeof(out), "", idb, dest, "--", "echo", "gone", NULL) != 0 &&
          strstr(out, "Identity not allowed"));
    stop_cp(listener, lfd);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("sh tool tests passed");
}
/* The reference rnsh against ours, both directions. */
static void sh_reference(const char *exe, const char *sh, const char *python) {
  char dir[] = "/tmp/rnc-sh-ref-XXXXXX", cfg[256], key[256], admin[256],
       refcfg[300], refconf[320], shcfg[300], idl[300], ref_l[300], ref_c[300],
       connect[64], hash_ours[33], hash_ref[33], dest[33], out[16384],
       listen_out[16384], text[2048], identity[33];
  unsigned port = unused_port();
  int dfd, lfd;
  pid_t daemon, listener;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(refcfg, sizeof(refcfg), "%s/refcfg", dir) > 0 &&
        !mkdir(refcfg, 0700));
  CHECK(snprintf(refconf, sizeof(refconf), "%s/config", refcfg) > 0);
  CHECK(snprintf(shcfg, sizeof(shcfg), "%s/shcfg", dir) > 0 &&
        !mkdir(shcfg, 0700));
  CHECK(snprintf(idl, sizeof(idl), "%s/id_ours", dir) > 0);
  CHECK(snprintf(ref_l, sizeof(ref_l), "%s/id_ref_l", dir) > 0);
  CHECK(snprintf(ref_c, sizeof(ref_c), "%s/id_ref_c", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  write_identity(idl, 55, hash_ours);
  write_identity(ref_c, 66, hash_ref);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[TCP]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n",
                 port) > 0);
  config_file(cfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = False\nshare_instance = No\n"
                 "[interfaces]\n[[Daemon]]\ntype = TCPClientInterface\n"
                 "enabled = yes\ntarget_host = 127.0.0.1\ntarget_port = %u\n",
                 port) > 0);
  config_file(refconf, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);

  /* ours connects to the reference listener */
  {
    char *ref_listen[] = {(char *)python, "-u", "-m", "RNS.Utilities.rnsh.rnsh",
                          "--config", shcfg, "--rnsconfig", refcfg, "-l", "-a",
                          hash_ours, "-b", "0", "-i", ref_l, "-v", NULL};
    listener = spawn_cp(python, &lfd, ref_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rnsh listening for commands on <", listen_out,
               sizeof(listen_out), 60);
    read_until(lfd, ">", listen_out, sizeof(listen_out), 5);
    parse_after(listen_out, "rnsh listening for commands on <", dest);
    /* the reference listener's pipe mode fails in this setup, so the client
     * runs on a terminal and the command gets a pty on both sides */
    {
      char *args[] = {(char *)sh, "--connect", connect, "--identity", idl, "-w",
                      "30", dest, "--", "echo", "hi-from-ref-listener", NULL};
      CHECK(run_in_pty(sh, out, sizeof(out), args, NULL) == 0 &&
            strstr(out, "hi-from-ref-listener"));
    }
    /* line-interactive mode is the initiator's own: the reference listener sees whole lines */
    line_mode_session(sh, connect, idl, dest, dir);
    stop_cp(listener, lfd);
  }
  /* the reference initiator, on a terminal, connects to ours */
  {
    char *our_listen[] = {(char *)sh, "--connect", connect, "--identity", idl,
                          "-l", "-a", hash_ref, "-b", "0", NULL};
    char *ref_run[] = {(char *)python, "-m", "RNS.Utilities.rnsh.rnsh",
                       "--config", shcfg, "--rnsconfig", refcfg, "-i", ref_c,
                       "-w", "30", "-m", dest, "--", "sh", "-c",
                       "echo from-ours; exit 6", NULL};
    listener = spawn_cp(sh, &lfd, our_listen);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_after(listen_out, "rnsh listening for commands on <", dest);
    CHECK(run_in_pty(python, out, sizeof(out), ref_run, NULL) == 6);
    CHECK(strstr(out, "from-ours"));
    stop_cp(listener, lfd);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("sh reference tests passed");
}

/* BackboneInterface `device`: the listener takes the device's address, which wins over listen_ip, IPv6 with
 * prefer_ipv6, as the reference's get_address_for_if; a device that is not there is refused. */
static int loopback_connects(int family, unsigned port) {
  struct sockaddr_storage address;
  socklen_t size;
  int fd = socket(family, SOCK_STREAM, 0), ok;
  CHECK(fd >= 0);
  memset(&address, 0, sizeof(address));
  if (family == AF_INET) {
    struct sockaddr_in *a = (struct sockaddr_in *)&address;
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a->sin_port = htons((uint16_t)port);
    size = sizeof(*a);
  } else {
    struct sockaddr_in6 *a = (struct sockaddr_in6 *)&address;
    a->sin6_family = AF_INET6;
    a->sin6_addr = in6addr_loopback;
    a->sin6_port = htons((uint16_t)port);
    size = sizeof(*a);
  }
  ok = !connect(fd, (struct sockaddr *)&address, size);
  close(fd);
  return ok;
}
static void backbone_device(const char *exe) {
  char dir[] = "/tmp/rnc-bbdev-XXXXXX", cfg[256], key[256], admin[256], text[1024], identity[33];
#ifdef __APPLE__
  const char *loopback = "lo0";
#else
  const char *loopback = "lo";
#endif
  unsigned four = unused_port(), six = unused_port(), absent = unused_port();
  pid_t daemon;
  int dfd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nshare_instance = No\n[interfaces]\n"
                 "[[Four]]\ntype = BackboneInterface\ndevice = %s\nlisten_ip = 192.0.2.1\nport = %u\n"
                 "[[Six]]\ntype = BackboneInterface\ndevice = %s\nprefer_ipv6 = Yes\nport = %u\n"
                 "[[Absent]]\ntype = BackboneInterface\ndevice = nosuchdev0\nport = %u\n",
                 loopback, four, loopback, six, absent) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  CHECK(loopback_connects(AF_INET, four)); /* not the unusable listen_ip */
  CHECK(loopback_connects(AF_INET6, six) && !loopback_connects(AF_INET, six));
  CHECK(!loopback_connects(AF_INET, absent) && !loopback_connects(AF_INET6, absent));
  stop(daemon, dfd);
  remove_tree(dir);
  puts("backbone device binding works");
}
/* An interface that cannot be opened is skipped (the reference's default) and
 * the rest keep working; panic_on_interface_error makes it fatal. */
static void panic_on_interface(const char *exe) {
  char dir[] = "/tmp/rnc-node-panic-XXXXXX", cfg[256], key[256], admin[256],
       text[2048], identity[33], reply[4096];
  struct sockaddr_in addr;
  socklen_t size = sizeof(addr);
  int hold = socket(AF_INET, SOCK_STREAM, 0), fd, status = 0;
  unsigned busy, tries;
  pid_t p;
  CHECK(hold >= 0 && mkdtemp(dir));
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(!bind(hold, (struct sockaddr *)&addr, sizeof(addr)) &&
        !listen(hold, 4) && !getsockname(hold, (struct sockaddr *)&addr, &size));
  busy = ntohs(addr.sin_port);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[Busy]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = %u\n[[Fine]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = 0\n",
                 busy) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, identity);
  admin_command(admin, "STATUS", reply, sizeof(reply));
  CHECK(strstr(reply, "interface id="));
  stop(p, fd);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "panic_on_interface_error = Yes\n[interfaces]\n[[Busy]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = %u\n",
                 busy) > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  for (tries = 0; tries < 100; ++tries) {
    struct timespec t = {0, 100000000};
    if (waitpid(p, &status, WNOHANG) == p)
      break;
    nanosleep(&t, NULL);
  }
  CHECK(tries < 100 && WIFEXITED(status) && WEXITSTATUS(status) != 0);
  close(fd);
  close(hold);
  remove_tree(dir);
  puts("node panic tests passed");
}
/* TCP interfaces take 4096 byte packets unless configured otherwise (the
 * reference sizes them from their bitrate, far above 500), so links across
 * them can use large packets; other kinds keep 500. */
static void interface_mtu(const char *exe) {
  char dir[] = "/tmp/rnc-node-mtu-XXXXXX", cfg[256], key[256], admin[256],
       text[2048], identity[33], reply[4096];
  int fd;
  pid_t p;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[Default]]\ntype = TCPServerInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = 0\n[[Small]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\n"
                 "listen_port = 0\nmtu = 1196\n[[Datagram]]\ntype = UDPInterface\n"
                 "listen_ip = 127.0.0.1\nlisten_port = 0\nforward_ip = "
                 "127.0.0.1\nforward_port = 9\n") > 0);
  config_file(cfg, text);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, identity);
  admin_command(admin, "STATUS", reply, sizeof(reply));
  CHECK(strstr(reply, "mtu=4096"));
  CHECK(strstr(reply, "mtu=1196"));
  CHECK(strstr(reply, "mtu=500"));
  stop(p, fd);
  remove_tree(dir);
  puts("node interface MTU tests passed");
}
/* The I2PInterface section against a fake SAM router: the key file is named
 * as the reference names it (the old name wins when such a file exists), the
 * address comes up in STATUS, and each peer gets a dialler. */
/* This test twice timed out at 60 s on CI (sanitizer job only, never reproduced locally in 200 runs, where it takes
 * 0.4 s) without printing anything. The watchdog turns the next occurrence into a message: after 45 s it says
 * which step it was in, kills the two processes the test started, and fails. */
static volatile const char *i2p_stage = "starting";
static volatile pid_t i2p_router_pid, i2p_daemon_pid;
/* a CHECK that fails leaves through exit(): take the router and the daemon with us, or whoever reads our output
 * (ctest) waits for them until its own timeout */
static void i2p_cleanup(void) {
  if (i2p_daemon_pid > 0)
    kill(i2p_daemon_pid, SIGKILL);
  if (i2p_router_pid > 0)
    kill(i2p_router_pid, SIGKILL);
}
static void i2p_stuck(int sig) {
  static const char head[] = "node I2P test stuck at: ";
  const char *stage = (const char *)i2p_stage;
  size_t n = 0;
  (void)sig;
  while (stage[n])
    ++n;
  (void)!write(2, head, sizeof(head) - 1);
  (void)!write(2, stage, n);
  (void)!write(2, "\n", 1);
  if (i2p_daemon_pid > 0)
    kill(i2p_daemon_pid, SIGKILL);
  if (i2p_router_pid > 0)
    kill(i2p_router_pid, SIGKILL);
  _exit(2);
}
static pid_t start_fake_sam(const char *fake, const char *log, unsigned *port) {
  int fds[2];
  pid_t p;
  char text[16];
  ssize_t got;
  CHECK(!pipe(fds));
  p = fork();
  CHECK(p >= 0);
  if (!p) {
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0);
    close(fds[1]);
    execl(fake, fake, log, (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  i2p_router_pid = p; /* known to the watchdog before the blocking read below */
  got = read(fds[0], text, sizeof(text) - 1);
  CHECK(got > 0);
  text[got] = 0;
  *port = (unsigned)atoi(text);
  close(fds[0]);
  return p;
}
static unsigned count_of(const char *haystack, const char *needle) {
  unsigned n = 0;
  const char *p = haystack;
  while ((p = strstr(p, needle)) != NULL) {
    ++n;
    p += strlen(needle);
  }
  return n;
}
static void i2p_daemon(const char *exe, const char *fake) {
  char dir[] = "/tmp/rnc-node-i2p-XXXXXX", cfg[256], key[256], admin[256],
       state[256], keydir[300], text[2048], identity[33], reply[4096],
       log[300], path[400], hex[65];
  uint8_t name_hash[32], once[32], tail[32], both[64], digest[32],
      id_bytes[16];
  unsigned port, tries, i;
  struct stat sb;
  FILE *f;
  int fd;
  pid_t p, router;
  signal(SIGALRM, i2p_stuck);
  atexit(i2p_cleanup);
  alarm(45);
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(state, sizeof(state), "%s/state", dir) > 0);
  CHECK(snprintf(keydir, sizeof(keydir), "%s.i2p", state) > 0);
  CHECK(snprintf(log, sizeof(log), "%s/sam.log", dir) > 0);
  i2p_stage = "starting the fake SAM router (waiting for its port)";
  router = start_fake_sam(fake, log, &port);
  /* the old-format name, SHA256(SHA256(name)), already holds a key */
  SHA256((const unsigned char *)"I2P", 3, name_hash);
  SHA256(name_hash, 32, once);
  hex_of(once, 32, hex);
  CHECK(mkdir(keydir, 0700) == 0);
  CHECK(snprintf(path, sizeof(path), "%s/%s.i2p", keydir, hex) > 0);
  f = fopen(path, "w");
  CHECK(f && fputs(V0_PRIV, f) >= 0 && !fclose(f));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n"
                 "[interfaces]\n[[I2P]]\ntype = I2PInterface\n"
                 "target_host = 127.0.0.1\ntarget_port = %u\n"
                 "connectable = yes\npeers = %.52s.b32.i2p, %.52s.b32.i2p\n",
                 port,
                 "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                 "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb") > 0);
  config_file(cfg, text);
  i2p_stage = "starting the daemon (waiting for its Ready line)";
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  i2p_daemon_pid = p;
  ready_line(fd, identity);
  i2p_stage = "waiting for the I2P address in STATUS";
  for (tries = 0; tries < 100; ++tries) {
    struct timespec t = {0, 100000000};
    admin_command(admin, "STATUS", reply, sizeof(reply));
    /* the controller and one dialler per peer arrive one after the other; the idle acceptor is not a peer */
    if (strstr(reply, "i2p=" V0_B32) && count_of(reply, "interface id=") == 3)
      break;
    nanosleep(&t, NULL);
  }
  if (tries == 100)
    fprintf(stderr, "node I2P test: the status never showed the address with three interfaces:\n%s\n", reply);
  CHECK(tries < 100);
  /* the stored key was used, and no key of the new name appeared */
  CHECK(count_of(reply, "online=1") >= 1);
  for (i = 0; i < 16; ++i) {
    unsigned v;
    CHECK(sscanf(identity + 2 * i, "%2x", &v) == 1);
    id_bytes[i] = (uint8_t)v;
  }
  SHA256(id_bytes, 16, tail);
  memcpy(both, name_hash, 32);
  memcpy(both + 32, tail, 32);
  SHA256(both, 64, digest);
  hex_of(digest, 32, hex);
  CHECK(snprintf(path, sizeof(path), "%s/%s.i2p", keydir, hex) > 0);
  CHECK(stat(path, &sb) != 0);
  i2p_stage = "stopping the first daemon";
  stop(p, fd);
  i2p_daemon_pid = 0;
  /* with no stored key, one is generated under the new name */
  {
    DIR *d;
    struct dirent *e;
    d = opendir(keydir);
    CHECK(d);
    while ((e = readdir(d)) != NULL) {
      if (e->d_name[0] != '.') {
        char victim[400];
        CHECK(snprintf(victim, sizeof(victim), "%s/%s", keydir, e->d_name) > 0);
        CHECK(unlink(victim) == 0);
      }
    }
    closedir(d);
  }
  i2p_stage = "restarting the daemon (waiting for its Ready line)";
  p = start_with_state(exe, cfg, key, admin, state, &fd);
  i2p_daemon_pid = p;
  ready_line(fd, identity);
  i2p_stage = "waiting for the new key file";
  hex_of(digest, 32, hex);
  CHECK(snprintf(path, sizeof(path), "%s/%s.i2p", keydir, hex) > 0);
  for (tries = 0; tries < 100 && stat(path, &sb) != 0; ++tries) {
    struct timespec t = {0, 100000000};
    nanosleep(&t, NULL);
  }
  CHECK(tries < 100 && (sb.st_mode & 077) == 0);
  i2p_stage = "stopping the second daemon";
  stop(p, fd);
  i2p_daemon_pid = 0;
  alarm(0);
  kill(router, SIGKILL);
  reap(router, NULL);
  remove_tree(dir);
  puts("node I2P interface tests passed");
}

static void expect_text(const char *text, const char *want, const char *who) {
  if (!strstr(text, want)) {
    fprintf(stderr, "%s lacks \"%s\":\n%s\n", who, want, text);
    CHECK(0);
  }
}
/* What an I2P interface reports: a connectable node (A, router given in the config) and one that dials it (B,
 * router given by I2P_SAM_ADDRESS), both through the fake SAM router. */
static void i2p_status(const char *exe, const char *fake, const char *ctl, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-i2p-status-XXXXXX", acfg[300], bcfg[300], akey[300], bkey[300], aadmin[300], badmin[300],
       astate[300], keydir[320], path[600], hex[65], text[1500], id[33], log[300], value[64], out[8192], bout[8192],
       want[200], rdir[300], rcfg[320];
  uint8_t name_hash[32], once[32];
  unsigned port, adata = unused_port(), acontrol = unused_port(), bdata = unused_port(), bcontrol = unused_port(), tries;
  int afd, bfd;
  pid_t router, a, b;
  FILE *f;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(acfg, sizeof(acfg), "%s/a.config", dir) > 0 && snprintf(bcfg, sizeof(bcfg), "%s/b.config", dir) > 0);
  CHECK(snprintf(akey, sizeof(akey), "%s/a.identity", dir) > 0 && snprintf(bkey, sizeof(bkey), "%s/b.identity", dir) > 0);
  CHECK(snprintf(aadmin, sizeof(aadmin), "%s/a.admin", dir) > 0 && snprintf(badmin, sizeof(badmin), "%s/b.admin", dir) > 0);
  CHECK(snprintf(astate, sizeof(astate), "%s/a.state", dir) > 0);
  CHECK(snprintf(keydir, sizeof(keydir), "%s.i2p", astate) > 0 && snprintf(log, sizeof(log), "%s/sam.log", dir) > 0);
  router = start_fake_sam(fake, log, &port);
  SHA256((const unsigned char *)"I2P", 3, name_hash);
  SHA256(name_hash, 32, once);
  hex_of(once, 32, hex);
  CHECK(mkdir(keydir, 0700) == 0 && snprintf(path, sizeof(path), "%s/%s.i2p", keydir, hex) > 0);
  f = fopen(path, "w");
  CHECK(f && fputs(V0_PRIV, f) >= 0 && !fclose(f));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[I2P]]\n"
                 "type = I2PInterface\ntarget_host = 127.0.0.1\ntarget_port = %u\nconnectable = yes\n",
                 adata, acontrol, test_rpc_key, port) > 0);
  config_file(acfg, text);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\nrpc_key = %s\n[interfaces]\n[[I2P]]\n"
                 "type = I2PInterface\npeers = %s.b32.i2p\n",
                 bdata, bcontrol, test_rpc_key, V0_B32) > 0);
  config_file(bcfg, text);
  a = start_with_state(exe, acfg, akey, aadmin, astate, &afd);
  ready_line(afd, id);
  CHECK(snprintf(value, sizeof(value), "127.0.0.1:%u", port) > 0 && !setenv("I2P_SAM_ADDRESS", value, 1));
  b = start(exe, bcfg, bkey, badmin, &bfd);
  ready_line(bfd, id);
  CHECK(!unsetenv("I2P_SAM_ADDRESS"));
  for (tries = 0; tries < 200; ++tries) {
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "--config", acfg, NULL) == 0);
    CHECK(ctl_run(ctl, bout, sizeof(bout), "status", "--config", bcfg, NULL) == 0);
    if (strstr(out, "Tunnel Active") && strstr(bout, "Tunnel Active"))
      break;
    live_sleep(100);
  }
  CHECK(snprintf(want, sizeof(want), "    I2P B32   : %s.b32.i2p", V0_B32) > 0);
  expect_text(out, want, "the connectable node");
  expect_text(out, "    Peers     : 1 connected I2P endpoint\n", "the connectable node");
  expect_text(out, "    I2P       : Tunnel Active", "the connectable node");
  expect_text(bout, "    I2P       : Tunnel Active", "the dialling node");
  CHECK(!strstr(bout, "I2P B32") && !strstr(bout, "connected I2P"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--config", acfg, NULL) == 0);
  expect_text(out, "\"i2p_connectable\": true", "the connectable node's JSON");
  CHECK(strstr(out, "\"i2p_b32\"") && strstr(out, "\"tunnelstate\""));
  if (reference) {
    char *args[] = {"--config", rdir, "-a", NULL};
    CHECK(snprintf(rdir, sizeof(rdir), "%s/client", dir) > 0 && !mkdir(rdir, 0700));
    CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nshare_instance = Yes\nshared_instance_type = tcp\nshared_instance_port = %u\n"
                   "instance_control_port = %u\nrpc_key = %s\n[interfaces]\n",
                   adata, acontrol, test_rpc_key) > 0);
    config_file(rcfg, text);
    reference_tool(python, reference, "RNS.Utilities.rnstatus", args, out, sizeof(out));
    CHECK(snprintf(want, sizeof(want), "    I2P B32   : %s.b32.i2p", V0_B32) > 0);
    expect_text(out, want, "the reference");
    expect_text(out, "    I2P       : Tunnel Active", "the reference");
  }
  stop(b, bfd);
  stop(a, afd);
  kill(router, SIGKILL);
  reap(router, NULL);
  remove_tree(dir);
  puts("node I2P status tests passed");
}

/* A TCP connection to the daemon from a given loopback address (Linux has all of 127/8). */
static int connect_from(const char *source, unsigned port) {
  struct sockaddr_in a;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  CHECK(inet_pton(AF_INET, source, &a.sin_addr) == 1 && !bind(fd, (struct sockaddr *)&a, sizeof(a)));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((uint16_t)port);
  CHECK(!connect(fd, (struct sockaddr *)&a, sizeof(a)));
  return fd;
}
/* 1 while the daemon keeps the connection, 0 once it has closed it */
static int kept(int fd) {
  struct pollfd p = {fd, POLLIN, 0};
  uint8_t byte;
  if (poll(&p, 1, 300) <= 0)
    return 1;
  return recv(fd, &byte, 1, MSG_PEEK) > 0;
}
/* Sends an announce of destination type `name` with `hops` on it; its address in hex. */
static void feed_announce(int fd, const char *name, uint8_t hops, uint8_t seed, char hex[33]) {
  uint8_t key[64] = {0}, raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  unsigned entropy = seed, k;
  rnc_identity who;
  rnc_packet a;
  size_t raw_size, framed_size;
  key[40] = seed; /* in the signing key, where no bit is clamped away: each seed another sender */
  CHECK(rnc_identity_from_private(&who, key) == RNC_OK &&
        rnc_announce_create(&who, name, NULL, 0, (uint64_t)time(NULL), rng, &entropy, &a) == RNC_OK);
  a.hops = hops;
  CHECK(rnc_packet_encode(&a, raw, sizeof(raw), &raw_size) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, raw_size, framed, sizeof(framed), &framed_size) == RNC_OK);
  CHECK(write(fd, framed, framed_size) == (ssize_t)framed_size);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(hex + 2 * k, 3, "%02x", a.destination[k]) == 2);
}
static int path_appears(const char *admin, const char *hex) {
  unsigned i;
  for (i = 0; i < 20; ++i) {
    if (admin_has_path(admin, hex))
      return 1;
    live_sleep(50);
  }
  return 0;
}
static unsigned count_in(const char *text, const char *needle) {
  unsigned n = 0;
  while ((text = strstr(text, needle)) != NULL) {
    ++n;
    text += strlen(needle);
  }
  return n;
}
static void read_text(const char *path, char *text, size_t size) {
  FILE *f = fopen(path, "r");
  size_t n = f ? fread(text, 1, size - 1, f) : 0;
  text[n] = 0;
  if (f)
    fclose(f);
}
/* An announce whose stamp has a value of 24.0, which takes millions of tries to find: a fixed identity's, and the
 * stamp covers neither time nor random part, so it stays good. */
static void feed_stamped_announce(int fd, char hex[33]) {
  static const uint8_t found[RNC_NETSTAMP_SIZE] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 0x40, 0xfd, 0x56};
  uint8_t key[64], ext[RNC_NETSTAMP_EXT_SIZE], raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  unsigned entropy = 9, k;
  rnc_identity who;
  rnc_packet a;
  size_t raw_size, framed_size;
  memset(key, 0x42, sizeof(key));
  CHECK(rnc_netstamp_ext_build(found, 12.5, ext) == RNC_OK && rnc_identity_from_private(&who, key) == RNC_OK);
  CHECK(rnc_announce_create(&who, "enforce.stamped", ext, sizeof(ext), (uint64_t)time(NULL), rng, &entropy, &a) ==
        RNC_OK);
  CHECK(rnc_packet_encode(&a, raw, sizeof(raw), &raw_size) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, raw_size, framed, sizeof(framed), &framed_size) == RNC_OK);
  CHECK(write(fd, framed, framed_size) == (ssize_t)framed_size);
  for (k = 0; k < 16; ++k)
    CHECK(snprintf(hex + 2 * k, 3, "%02x", a.destination[k]) == 2);
}
/* Two requests for a path, without stamps, as RNS before 1.6 sends them. */
static void feed_path_request(int fd) {
  uint8_t dest[16] = {7}, tag[16], raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  size_t raw_size, framed_size;
  rnc_packet p;
  unsigned k;
  for (k = 0; k < 2; ++k) {
    memset(tag, (int)k + 1, sizeof(tag));
    CHECK(rnc_path_request_create(dest, NULL, tag, sizeof(tag), &p) == RNC_OK);
    CHECK(rnc_packet_encode(&p, raw, sizeof(raw), &raw_size) == RNC_OK &&
          rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, raw_size, framed, sizeof(framed), &framed_size) == RNC_OK);
    CHECK(write(fd, framed, framed_size) == (ssize_t)framed_size);
  }
}
/* Without a [stamps] section the daemon takes only stamped announces, and says once per interface what it drops and
 * which option changes that; enforce_stamps = No takes all. */
static void enforce_default(const char *exe) {
  char dir[] = "/tmp/rnc-enforce-XXXXXX", cfg[300], key[300], admin[300], logfile[300], text[1600], log[16384], id[33],
       hex[33];
  int off;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(logfile, sizeof(logfile), "%s/log", dir) > 0);
  for (off = 0; off < 2; ++off) {
    const unsigned port = unused_port();
    int fd, a;
    pid_t p;
    (void)unlink(logfile);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = No\nshare_instance = No\n%s"
                   "[logging]\nlogdestination = file\nlogfile = %s\n"
                   "[interfaces]\n[[T]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                   off ? "[stamps]\nenforce_stamps = No\n" : "", logfile, port) > 0);
    plain_config_file(cfg, text);
    p = start(exe, cfg, key, admin, &fd);
    ready_line(fd, id);
    a = connect_from("127.0.0.1", port);
    live_sleep(200);
    feed_announce(a, "enforce.plain", 0, 41, hex);
    CHECK(path_appears(admin, hex) == off);
    feed_announce(a, "enforce.plain", 0, 42, hex);
    CHECK(path_appears(admin, hex) == off);
    if (!off) { /* a third accepted announce at once would meet the burst limit of a new interface */
      feed_stamped_announce(a, hex);
      CHECK(path_appears(admin, hex));
    }
    feed_path_request(a);
    live_sleep(300);
    read_text(logfile, log, sizeof(log));
    CHECK(count_in(log, "dropped the announce of") == (off ? 0u : 1u));
    CHECK(count_in(log, "dropped a path request for") == (off ? 0u : 1u));
    CHECK(count_in(log, "enforce_stamps") == (off ? 0u : 2u));
    close(a);
    stop(p, fd);
  }
  remove_tree(dir);
  puts("node default enforcement tests passed");
}
static void hash_after(const char *line, const char *prefix, char hash[33]);
/* `ctl id --announce` against a daemon that enforces by default: stamped, and with the saved stamp the next time. */
static void enforce_announce_tool(const char *exe, const char *ctl) {
  char dir[] = "/tmp/rnc-enforce-id-XXXXXX", cfg[300], key[300], admin[300], text[1024], id[33], idfile[300],
       saved[320], out[4096], port_arg[16], hex[33], unstamped[33], heard[4096];
  const unsigned data = unused_port(), control = unused_port();
  struct stat st;
  pid_t p;
  int fd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(idfile, sizeof(idfile), "%s/id", dir) > 0);
  CHECK(snprintf(saved, sizeof(saved), "%s.stamps", idfile) > 0 && snprintf(port_arg, sizeof(port_arg), "%u", data) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\n[stamps]\ndestination_cost = 8\n",
                 data, control) > 0);
  plain_config_file(cfg, text);
  write_identity(idfile, 61, hex);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-a", "enforce.none", "--stamp-value", "0", "--data-port",
                port_arg, NULL) == 0);
  hash_after(out, "destination <", unstamped);
  CHECK(stat(saved, &st)); /* nothing was searched */
  CHECK(ctl_run(ctl, out, sizeof(out), "id", "-i", idfile, "-a", "enforce.tool", "--stamp-value", "10", "--data-port",
                port_arg, NULL) == 0);
  hash_after(out, "destination <", hex);
  CHECK(!stat(saved, &st) && (st.st_mode & 077) == 0);
  /* the paths went with the tool's connection, but the daemon names each announce that it takes */
  memset(heard, 0, sizeof(heard));
  read_until(fd, hex, heard, sizeof(heard), 5);
  CHECK(!strstr(heard, unstamped));
  stop(p, fd);
  remove_tree(dir);
  puts("stamped identity announce tests passed");
}
/* [filter], per interface hop_limiter, BackboneInterface's client_limit and the blocked_ips file. */
static void filters(const char *exe) {
  char dir[] = "/tmp/rnc-filters-XXXXXX", cfg[300], key[300], admin[300], blocked[300], text[1600], id[33], hex[33];
  const unsigned open_port = unused_port(), limited = unused_port(), narrow = unused_port();
  int fd, a, b, c, d;
  pid_t p;
  FILE *f;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(blocked, sizeof(blocked), "%s/blocked_ips", dir) > 0);
  /* what cannot be understood is refused */
  config_file(cfg, "[reticulum]\nshare_instance = No\n[filter]\nhop_limiter = many\n");
  CHECK(run_check(exe, cfg) == 2);
  config_file(cfg, "[reticulum]\nshare_instance = No\n[filter]\nignored_types = <1234>\n");
  CHECK(run_check(exe, cfg) == 2);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "[filter]\nhop_limiter = 5\nignored_types = filter.spam, filter.noise\n"
                 "[interfaces]\n"
                 "[[Open]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
                 "[[Limited]]\ntype = BackboneInterface\nlisten_ip = 127.0.0.1\nport = %u\nclient_limit = 2\n"
                 "[[Narrow]]\ntype = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\nhop_limiter = 2\n",
                 open_port, limited, narrow) > 0);
  config_file(cfg, text);
  f = fopen(blocked, "w");
  CHECK(f && fputs("# not these\n127.0.0.9\nnot an address\n", f) >= 0 && !fclose(f));
  CHECK(run_check(exe, cfg) == 0);
  p = start(exe, cfg, key, admin, &fd);
  ready_line(fd, id);
  /* announces: ignored types and too many hops are not learned */
  a = connect_from("127.0.0.1", open_port);
  b = connect_from("127.0.0.1", narrow);
  live_sleep(200);
  feed_announce(a, "filter.good", 4, 21, hex);
  CHECK(path_appears(admin, hex));
  feed_announce(a, "filter.good", 5, 22, hex);
  CHECK(!path_appears(admin, hex));
  feed_announce(a, "filter.spam", 0, 23, hex);
  CHECK(!path_appears(admin, hex));
  feed_announce(a, "filter.noise", 0, 24, hex);
  CHECK(!path_appears(admin, hex));
  feed_announce(b, "filter.good", 1, 25, hex);
  CHECK(path_appears(admin, hex));
  feed_announce(b, "filter.good", 2, 26, hex);
  CHECK(!path_appears(admin, hex));
  close(a);
  close(b);
  /* the backbone listener: two clients at a time, and never a blocked address; the others take it */
  a = connect_from("127.0.0.2", limited);
  CHECK(kept(a));
  b = connect_from("127.0.0.3", limited);
  CHECK(kept(b));
  c = connect_from("127.0.0.4", limited);
  CHECK(!kept(c));
  close(a);
  live_sleep(300);
  d = connect_from("127.0.0.9", limited);
  CHECK(!kept(d));
  close(d);
  d = connect_from("127.0.0.9", open_port);
  CHECK(kept(d));
  close(d);
  d = connect_from("127.0.0.4", limited);
  CHECK(kept(d));
  close(b);
  close(c);
  close(d);
  stop(p, fd);
  remove_tree(dir);
  puts("node filter and limit tests passed");
}

static void make_dirs(const char *path) {
  char part[400];
  size_t i;
  CHECK(strlen(path) < sizeof(part));
  for (i = 1; path[i]; ++i)
    if (path[i] == '/') {
      memcpy(part, path, i);
      part[i] = 0;
      (void)mkdir(part, 0700);
    }
  (void)mkdir(path, 0700);
}
/* One direction of I2P interop with the unmodified reference, both ends
 * talking through the fake SAM router: the reference announces a destination
 * and our daemon must learn the path across the I2P stream. */
static void i2p_reference_run(const char *exe, const char *fake,
                              const char *reference, const char *python,
                              int reference_dials) {
  char dir[] = "/tmp/rnc-i2p-ref-XXXXXX", rdir[256], rcfg[256], cfg[256],
       key[256], admin[256], state[256], keydir[300], text[2048], id[33],
       hash[33], log[300], path[500], hex[65], out[256], addr[64];
  uint8_t name_hash[32], once[32];
  unsigned port, waited;
  int fd, pfd, fds[2];
  pid_t daemon, router, peer;
  size_t n = 0;
  FILE *f;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/ref", dir) > 0);
  CHECK(!mkdir(rdir, 0700));
  CHECK(snprintf(rcfg, sizeof(rcfg), "%s/config", rdir) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/identity", dir) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(state, sizeof(state), "%s/state", dir) > 0);
  CHECK(snprintf(keydir, sizeof(keydir), "%s.i2p", state) > 0);
  CHECK(snprintf(log, sizeof(log), "%s/sam.log", dir) > 0);
  router = start_fake_sam(fake, log, &port);
  SHA256((const unsigned char *)"I2P", 3, name_hash);
  SHA256(name_hash, 32, once);
  hex_of(once, 32, hex);
  CHECK(mkdir(keydir, 0700) == 0);
  if (reference_dials) {
    /* our node is connectable under a key whose address is known */
    CHECK(snprintf(path, sizeof(path), "%s/%s.i2p", keydir, hex) > 0);
    f = fopen(path, "w");
    CHECK(f && fputs(V0_PRIV, f) >= 0 && !fclose(f));
    snprintf(addr, sizeof(addr), "%s", V0_B32);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = Yes\nshare_instance = "
                   "No\n[interfaces]\n[[I2P]]\ntype = I2PInterface\n"
                   "target_host = 127.0.0.1\ntarget_port = %u\n"
                   "connectable = yes\n",
                   port) > 0);
    config_file(cfg, text);
    write_config(rcfg,
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "[interfaces]\n[[I2P]]\ntype = I2PInterface\nenabled = yes\n"
                 "peers = %s.b32.i2p\n",
                 addr);
  } else {
    char rstore[400];
    CHECK(snprintf(rstore, sizeof(rstore), "%s/storage/i2p", rdir) > 0);
    make_dirs(rstore);
    CHECK(snprintf(path, sizeof(path), "%s/%s.i2p", rstore, hex) > 0);
    f = fopen(path, "w");
    CHECK(f && fputs(V1_PRIV, f) >= 0 && !fclose(f));
    snprintf(addr, sizeof(addr), "%s", V1_B32);
    CHECK(snprintf(text, sizeof(text),
                   "[reticulum]\nenable_transport = Yes\nshare_instance = "
                   "No\n[interfaces]\n[[I2P]]\ntype = I2PInterface\n"
                   "target_host = 127.0.0.1\ntarget_port = %u\n"
                   "peers = %s.b32.i2p\n",
                   port, addr) > 0);
    config_file(cfg, text);
    write_config(rcfg,
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n"
                 "[interfaces]\n[[I2P]]\ntype = I2PInterface\nenabled = yes\n"
                 "connectable = yes\n");
  }
  daemon = start_with_state(exe, cfg, key, admin, state, &fd);
  ready_line(fd, id);
  CHECK(!pipe(fds));
  peer = fork();
  CHECK(peer >= 0);
  if (!peer) {
    char sam[32];
    close(fds[0]);
    CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    CHECK(snprintf(sam, sizeof(sam), "127.0.0.1:%u", port) > 0);
    CHECK(!set_oracle_path(reference, "full"));
    CHECK(!setenv("I2P_SAM_ADDRESS", sam, 1));
    execl(python, python, "-c", reference_tunnel_peer, rdir, "announce", "150",
          (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  pfd = fds[0];
  hash[0] = out[0] = 0;
  for (waited = 0; waited < 900 && !hash[0]; ++waited) {
    struct pollfd pf = {pfd, POLLIN, 0};
    size_t at;
    CHECK(poll(&pf, 1, 100) >= 0);
    if (pf.revents & POLLIN) {
      ssize_t got = read(pfd, out + n, sizeof(out) - 1 - n);
      if (got <= 0)
        break;
      n += (size_t)got;
      out[n] = 0;
    }
    for (at = 0; at + 32 <= n && !hash[0]; ++at) {
      size_t k;
      if (at && out[at - 1] != '\n')
        continue;
      for (k = 0; k < 32 && strchr("0123456789abcdef", out[at + k]); ++k) {
      }
      if (k == 32 && (at + 32 == n || out[at + 32] == '\n')) {
        memcpy(hash, out + at, 32);
        hash[32] = 0;
      }
    }
    if (n > sizeof(out) - 64)
      n = 0;
  }
  CHECK(hash[0]);
  if (!path_within(admin, hash, 120)) {
    char reply[4096];
    admin_command(admin, "STATUS", reply, sizeof(reply));
    fprintf(stderr, "no path; status:\n%s\n", reply);
    CHECK(0);
  }
  (void)kill(peer, SIGKILL);
  CHECK(reap(peer, NULL) == peer);
  close(pfd);
  stop(daemon, fd);
  kill(router, SIGKILL);
  reap(router, NULL);
  remove_tree(dir);
}
static void i2p_reference(const char *exe, const char *fake,
                          const char *reference, const char *python) {
  i2p_reference_run(exe, fake, reference, python, 1);
  i2p_reference_run(exe, fake, reference, python, 0);
  puts("node I2P interface reference tests passed");
}

/* ---- filtered and link traffic (rnstatus -F -l -t) ------------------------------------------------------ */
/* Runs a status program until its output holds every wanted text. */
static void stats_show(const char *ctl, const char *control, const char *key, const char *option,
                       const char *const *wanted, char *out, size_t size) {
  unsigned tries, k;
  for (tries = 0; tries < 100; ++tries) {
    int all = ctl_run(ctl, out, size, "status", option, "--port", control, "--identity", key, NULL) == 0;
    for (k = 0; all && wanted[k]; ++k)
      all = strstr(out, wanted[k]) != NULL;
    if (all)
      return;
    usleep(100000);
  }
  fprintf(stderr, "status %s never showed \"%s\" and the rest:\n%s\n", option, wanted[0], out);
  CHECK(0);
}
static unsigned long long json_number(const char *json, const char *key) {
  char needle[40];
  const char *at;
  CHECK(snprintf(needle, sizeof(needle), "\"%s\":", key) > 0);
  at = strstr(json, needle);
  CHECK(at);
  return strtoull(at + strlen(needle), NULL, 10);
}
static void traffic_stats(const char *exe, const char *ctl, const char *cp, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-traffic-XXXXXX", rdir[300], storage[300], cfg[320], key[340], admin[300], text[1024],
       control_arg[16], connect[40], id[33], recv[300], file[300], idl[300], idb[300], hash_b[33], dest[33],
       listen_out[2048], out[16384];
  unsigned port = unused_port(), data = unused_port(), control = unused_port();
  const char *footer;
  pid_t daemon, listener;
  int dfd, lfd, raw_fd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/rns", dir) > 0 && !mkdir(rdir, 0700));
  CHECK(snprintf(storage, sizeof(storage), "%s/storage", rdir) > 0 && !mkdir(storage, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", rdir) > 0);
  CHECK(snprintf(key, sizeof(key), "%s/transport_identity", storage) > 0);
  CHECK(snprintf(admin, sizeof(admin), "%s/admin", dir) > 0);
  CHECK(snprintf(recv, sizeof(recv), "%s/recv", dir) > 0 && !mkdir(recv, 0700));
  CHECK(snprintf(file, sizeof(file), "%s/file.bin", dir) > 0);
  CHECK(snprintf(idl, sizeof(idl), "%s/id_l", dir) > 0);
  CHECK(snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(control_arg, sizeof(control_arg), "%u", control) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\n[interfaces]\n[[Link]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                 data, control, port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, id);
  /* a packet in transport for some other instance: discarded, counted as filtered and not as received */
  {
    rnc_packet p;
    uint8_t raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
    size_t n, m;
    const char *shown[] = {"Filtered  : 0 B sent, 135 B received", NULL};
    memset(&p, 0, sizeof(p));
    p.flags = 0x50;
    memset(p.transport_id, 0x5a, 16);
    memset(p.destination, 0x6b, 16);
    p.data_size = 100;
    CHECK(rnc_packet_encode(&p, raw, sizeof(raw), &n) == RNC_OK && n == 135);
    CHECK(rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
    raw_fd = tcp_connect(port);
    CHECK(raw_fd >= 0 && write(raw_fd, framed, m) == (ssize_t)m);
    stats_show(ctl, control_arg, key, "-F", shown, out, sizeof(out));
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "--port", control_arg, "--identity", key, NULL) == 0);
    CHECK(!strstr(out, "Filtered") && !strstr(out, "Totals"));
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--port", control_arg, "--identity", key, NULL) == 0);
    CHECK(strstr(out, "\"frxb\": 135") && strstr(out, "\"rxb\": 0"));
    close(raw_fd); /* the totals keep what a closed peer sent */
  }
  /* a file through the node: link traffic, received from one side and forwarded to the other */
  {
    char *listen_args[] = {(char *)cp, "--connect", connect, "--identity", idl, "-l", "-n", "-s", recv, "-b", "0", NULL};
    char *send_args[] = {(char *)cp, "--connect", connect, "--identity", idb, "-S", file, dest, NULL};
    const char *totals[] = {"Totals", "Filtered", "Links", "of data flow", NULL};
    write_identity(idb, 11, hash_b);
    big_file_write(file, 20000);
    listener = spawn_cp(cp, &lfd, listen_args);
    memset(listen_out, 0, sizeof(listen_out));
    read_until(lfd, "rncp listening on <", listen_out, sizeof(listen_out), 10);
    read_until(lfd, ">\n", listen_out, sizeof(listen_out), 10);
    parse_listening(listen_out, dest);
    CHECK(run_cp(cp, out, sizeof(out), send_args) == 0 && strstr(out, "Transfer complete"));
    read_until(lfd, "Saved received file to", listen_out, sizeof(listen_out), 20);
    stop_cp(listener, lfd);
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-t", "-F", "-l", "--port", control_arg, "--identity", key, NULL) == 0);
    {
      unsigned k;
      for (k = 0; totals[k]; ++k)
        if (!strstr(out, totals[k])) {
          fprintf(stderr, "status -t -F -l:\n%s\n", out);
          CHECK(0);
        }
    }
    CHECK(ctl_run(ctl, out, sizeof(out), "status", "-j", "--port", control_arg, "--identity", key, NULL) == 0);
    footer = strstr(out, "\"lrxb\""); /* only the totals have link counters */
    CHECK(footer);
    CHECK(json_number(footer, "lrxb") >= 20000 && json_number(footer, "ltxb") >= 20000);
    footer = strrchr(out, ']');
    CHECK(footer && json_number(footer, "frxb") >= 135 && json_number(footer, "rxb") >= 20000);
  }
  if (reference) { /* the reference's rnstatus reads the same figures */
    int fds[2], status;
    pid_t child;
    size_t used = 0;
    CHECK(!pipe(fds));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
      close(fds[0]);
      CHECK(dup2(fds[1], STDOUT_FILENO) >= 0 && dup2(fds[1], STDERR_FILENO) >= 0);
      close(fds[1]);
      CHECK(!set_oracle_path(reference, "full"));
      execl(python, python, "-m", "RNS.Utilities.rnstatus", "--config", rdir, "-F", "-l", "-t", (char *)NULL);
      _exit(127);
    }
    close(fds[1]);
    for (;;) {
      ssize_t n = read(fds[0], out + used, sizeof(out) - 1 - used);
      CHECK(n >= 0);
      if (!n)
        break;
      used += (size_t)n;
      CHECK(used < sizeof(out) - 1);
    }
    out[used] = 0;
    close(fds[0]);
    CHECK(reap(child, &status) == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) || !strstr(out, "Filtered     :") || !strstr(out, "135 B") ||
        !strstr(out, "Links        :") || !strstr(out, "of data flow") || !strstr(out, "Totals       :")) {
      fprintf(stderr, "RNS rnstatus -F -l -t:\n%s\n", out);
      CHECK(0);
    }
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts(reference ? "unmodified RNS rnstatus shows the traffic statistics" : "node traffic statistics passed");
}

/* ---- the broadcast, group and ratchet examples ---------------------------------------------------------- */
/* Both sides of a chat example have printed their ready line; a line typed on one appears on the other. */
static void chat_says(live_proc *from, live_proc *to, const char *text) {
  char line[2048], typed[256], wanted[256];
  CHECK(snprintf(typed, sizeof(typed), "%s\n", text) > 0 && snprintf(wanted, sizeof(wanted), "Received data: %s", text) > 0);
  live_send(from, typed);
  CHECK(live_find(to, wanted, 10000, line, sizeof(line)));
}
static void chat_start(live_proc *p, const char *pythonpath, char *const argv[], const char *ready) {
  char line[2048];
  live_spawn_argv(p, pythonpath, argv);
  CHECK(live_find(p, ready, 20000, line, sizeof(line)));
}
static void ratchet_ping(const char *ratchets, const char *connect, const char *identity, const char *hash) {
  char out[8192];
  char *client[] = {(char *)ratchets, "--connect", (char *)connect, "--identity", (char *)identity, "--count", "2",
                    "client", (char *)hash, NULL};
  const char *at;
  memset(out, 0, sizeof(out));
  CHECK(run_cp(ratchets, out, sizeof(out), client) == 0);
  at = strstr(out, "Valid reply received from");
  CHECK(at && strstr(at + 1, "Valid reply received from"));
}
static void chat_examples(const char *exe, const char *broadcast, const char *group, const char *ratchets) {
  char dir[] = "/tmp/rnc-ex-XXXXXX", cfg[300], key[300], admin[300], text[1024], ida[300], idb[300], keyfile[300],
       other[300], listen[40], connect[40], identity[33], line[2048], out[4096], hash[40], store[300];
  unsigned direct = unused_port(), port = unused_port();
  live_proc a, b;
  struct stat st;
  pid_t daemon;
  int dfd;
  const char *at;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(ida, sizeof(ida), "%s/id_a", dir) > 0 && snprintf(idb, sizeof(idb), "%s/id_b", dir) > 0);
  CHECK(snprintf(keyfile, sizeof(keyfile), "%s/group.key", dir) > 0 && snprintf(other, sizeof(other), "%s/other.key", dir) > 0);
  CHECK(snprintf(listen, sizeof(listen), "127.0.0.1:%u", direct) > 0);
  { /* broadcast: PLAIN, between two directly connected peers */
    char *one[] = {(char *)broadcast, "--listen", listen, "--identity", ida, NULL};
    char *two[] = {(char *)broadcast, "--connect", listen, "--identity", idb, NULL};
    chat_start(&a, "", one, "Broadcast example <");
    chat_start(&b, "", two, "Broadcast example <");
    chat_says(&b, &a, "hello from b");
    chat_says(&a, &b, "and from a");
    live_end(&b);
    live_end(&a);
  }
  { /* group: the same with a shared key; another key hears nothing */
    char *make[] = {(char *)group, "keygen", keyfile, NULL};
    char *make_other[] = {(char *)group, "keygen", other, NULL};
    char *one[] = {(char *)group, "--listen", listen, "--identity", ida, "--key", keyfile, NULL};
    char *two[] = {(char *)group, "--connect", listen, "--identity", idb, "--key", keyfile, NULL};
    char *wrong[] = {(char *)group, "--connect", listen, "--identity", idb, "--key", other, NULL};
    CHECK(run_cp(group, out, sizeof(out), make) == 0 && run_cp(group, out, sizeof(out), make_other) == 0);
    CHECK(!stat(keyfile, &st) && st.st_size == 128 && (st.st_mode & 0777) == 0600);
    CHECK(run_cp(group, out, sizeof(out), make) != 0); /* an existing key is not overwritten */
    chat_start(&a, "", one, "Group example <");
    chat_start(&b, "", two, "Group example <");
    chat_says(&b, &a, "for the group");
    chat_says(&a, &b, "and back");
    live_end(&b);
    chat_start(&b, "", wrong, "Group example <");
    live_send(&b, "from another group\n");
    CHECK(!live_find(&a, "Received data: from another group", 1500, line, sizeof(line)));
    live_end(&b);
    live_end(&a);
  }
  /* ratchets: through a transport node, with the ratchet file kept across a restart */
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(store, sizeof(store), "%s/ratchets", dir) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\ndestination_cost = 8\npr_cost = 8\n"
                 "[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  {
    char *serve[] = {(char *)ratchets, "--connect", connect, "--identity", ida, "--ratchets", store, "server", NULL};
    unsigned round;
    for (round = 0; round < 2; ++round) {
      chat_start(&a, "", serve, "Ratcheted echo server <");
      CHECK(live_find(&a, "Sent announce from <", 10000, line, sizeof(line)));
      at = strstr(line, "Sent announce from <");
      CHECK(at && sscanf(at, "Sent announce from <%32[0-9a-f]>", hash) == 1);
      CHECK(!stat(store, &st) && st.st_size > 64 && (st.st_mode & 0777) == 0600);
      ratchet_ping(ratchets, connect, idb, hash);
      CHECK(live_find(&a, "Received packet from echo client, proof sent", 10000, line, sizeof(line)));
      live_end(&a);
    }
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("broadcast, group and ratchet examples passed");
}
/* The same examples against the unmodified reference: Broadcast.py, Ratchets.py, and for GROUP, which has no
 * reference example, the reference's own Destination calls. */
static const char *reference_group =
    "import RNS, sys, time\n"
    "r = RNS.Reticulum(configdir=sys.argv[1], loglevel=1)\n"
    "key = open(sys.argv[2], 'rb').read()\n"
    "identity = RNS.Identity(create_keys=False)\n"
    "identity.load_public_key(key[:64])\n"
    "inbound = RNS.Destination(identity, RNS.Destination.IN, RNS.Destination.GROUP, 'reticulum_c', 'example', 'group')\n"
    "inbound.load_private_key(key[64:])\n"
    "def received(data, packet):\n"
    "    print('Received data: ' + data.decode('utf-8'), flush=True)\n"
    "    out = RNS.Destination(identity, RNS.Destination.OUT, RNS.Destination.GROUP, 'reticulum_c', 'example', 'group')\n"
    "    out.load_private_key(key[64:])\n"
    "    RNS.Packet(out, b'reference heard ' + data).send()\n"
    "inbound.set_packet_callback(received)\n"
    "print('READY', flush=True)\n"
    "time.sleep(60)\n";
static void chat_reference_config(char *dir, size_t size, const char *base, const char *name, unsigned port) {
  char path[600], text[600];
  CHECK(snprintf(dir, size, "%s/%s", base, name) < (int)size && !mkdir(dir, 0700));
  CHECK(snprintf(path, sizeof(path), "%s/config", dir) < (int)sizeof(path));
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n[[S]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(path, text);
}
static void chat_examples_reference(const char *exe, const char *broadcast, const char *group, const char *ratchets,
                                    const char *reference, const char *python) {
  char base[] = "/tmp/rnc-exref-XXXXXX", dir[500], script[500], ida[300], idb[300], keyfile[300], connect[40],
       line[2048], out[4096], cfg[400], key[400], admin[400], text[1024], identity[33], hash[40], store[300], saved[100];
  unsigned direct = unused_port(), port = unused_port();
  live_proc ref, mine;
  pid_t daemon;
  int dfd, tries;
  const char *at;
  CHECK(mkdtemp(base));
  CHECK(snprintf(ida, sizeof(ida), "%s/id_a", base) > 0 && snprintf(idb, sizeof(idb), "%s/id_b", base) > 0);
  CHECK(snprintf(keyfile, sizeof(keyfile), "%s/group.key", base) > 0);
  { /* Broadcast.py */
    char *theirs[] = {(char *)python, script, "--config", dir, NULL};
    char *ours[] = {(char *)broadcast, "--connect", connect, "--identity", ida, NULL};
    CHECK(snprintf(script, sizeof(script), "%s/Examples/Broadcast.py", reference) > 0);
    chat_reference_config(dir, sizeof(dir), base, "broadcast", direct);
    CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", direct) > 0);
    chat_start(&ref, reference, theirs, "Broadcast example ");
    chat_start(&mine, "", ours, "Broadcast example <");
    live_sleep(500);
    chat_says(&mine, &ref, "from c");
    chat_says(&ref, &mine, "from the reference");
    live_end(&mine);
    live_end(&ref);
  }
  { /* GROUP */
    char *make[] = {(char *)group, "keygen", keyfile, NULL};
    char *theirs[] = {(char *)python, "-u", "-c", (char *)reference_group, dir, keyfile, NULL};
    char *ours[] = {(char *)group, "--connect", connect, "--identity", ida, "--key", keyfile, NULL};
    direct = unused_port();
    CHECK(run_cp(group, out, sizeof(out), make) == 0);
    chat_reference_config(dir, sizeof(dir), base, "group", direct);
    CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", direct) > 0);
    chat_start(&ref, reference, theirs, "READY");
    chat_start(&mine, "", ours, "Group example <");
    live_sleep(500);
    chat_says(&mine, &ref, "group from c");
    CHECK(live_find(&mine, "Received data: reference heard group from c", 10000, line, sizeof(line)));
    live_end(&mine);
    live_end(&ref);
  }
  /* Ratchets.py, both ways through a transport node */
  CHECK(snprintf(script, sizeof(script), "%s/Examples/Ratchets.py", reference) > 0);
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", base) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", base) > 0 && snprintf(store, sizeof(store), "%s/ratchets", base) > 0);
  CHECK(snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, identity);
  { /* our client, reference server */
    char *theirs[] = {(char *)python, script, "-s", "--config", dir, NULL};
    live_peer_config(dir, sizeof(dir), base, "ratchetserver", port);
    live_spawn_argv(&ref, reference, theirs);
    CHECK(live_find(&ref, "Ratcheted echo server <", 30000, line, sizeof(line)));
    at = strstr(line, "Ratcheted echo server <");
    CHECK(sscanf(at, "Ratcheted echo server <%32[0-9a-f]>", hash) == 1);
    live_send(&ref, "\n"); /* the reference server announces on Enter */
    live_sleep(2000);
    ratchet_ping(ratchets, connect, ida, hash);
    live_end(&ref);
    CHECK(snprintf(saved, sizeof(saved), "/tmp/%s.ratchets", hash) > 0); /* where Ratchets.py keeps them */
    (void)unlink(saved);
  }
  { /* reference client, our server */
    char *serve[] = {(char *)ratchets, "--connect", connect, "--identity", idb, "--ratchets", store, "server", NULL};
    char *theirs[] = {(char *)python, script, "--config", dir, "-t", "10", hash, NULL};
    int replied = 0;
    chat_start(&mine, "", serve, "Ratcheted echo server <");
    CHECK(live_find(&mine, "Sent announce from <", 10000, line, sizeof(line)));
    at = strstr(line, "Sent announce from <");
    CHECK(at && sscanf(at, "Sent announce from <%32[0-9a-f]>", hash) == 1);
    live_peer_config(dir, sizeof(dir), base, "ratchetclient", port);
    live_spawn_argv(&ref, reference, theirs);
    live_sleep(4000);
    for (tries = 0; tries < 12 && !replied; ++tries) {
      live_send(&ref, "\n"); /* Enter: request the path, then send once it is known */
      replied = live_find(&ref, "Valid reply received from", 3000, line, sizeof(line));
    }
    CHECK(replied);
    CHECK(live_find(&mine, "Received packet from echo client, proof sent", 10000, line, sizeof(line)));
    live_end(&ref);
    live_end(&mine);
  }
  stop(daemon, dfd);
  remove_tree(base);
  puts("broadcast, group and ratchet examples match the reference");
}

/* ---- the link and identify examples --------------------------------------------------------------------- */
static void hash_after(const char *line, const char *prefix, char hash[33]) {
  const char *at = strstr(line, prefix);
  CHECK(at && sscanf(at + strlen(prefix), "%32[0-9a-f]", hash) == 1 && strlen(hash) == 32);
}
static void example_says(live_proc *p, const char *text) {
  char line[2048];
  if (!live_find(p, text, 15000, line, sizeof(line))) {
    fprintf(stderr, "never saw \"%s\"; unread output:\n%s\n", text, p->buf);
    CHECK(0);
  }
}
/* A transport node that requires stamps, cheap ones: the examples stamp what they send. */
static void transport_config(const char *cfg, unsigned port) {
  char text[512];
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = No\n[stamps]\nenforce_stamps = Yes\ndestination_cost = 8\npr_cost = 8\n"
               "[interfaces]\n[[TCP]]\n"
                 "type = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n", port) > 0);
  config_file(cfg, text);
}
static void link_examples(const char *exe, const char *linkex, const char *identify) {
  char dir[] = "/tmp/rnc-exl-XXXXXX", cfg[300], key[300], admin[300], ids[300], idc[300], connect[40], node_id[33],
       line[2048], hash[33], mine[33], other[33] = "000102030405060708090a0b0c0d0e0f", wanted[256];
  unsigned port = unused_port();
  live_proc server, client;
  pid_t daemon;
  int dfd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(ids, sizeof(ids), "%s/id_server", dir) > 0 &&
        snprintf(idc, sizeof(idc), "%s/id_client", dir) > 0 && snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  transport_config(cfg, port);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, node_id);
  { /* a link: lines both ways, then the client quits; then a server that goes away */
    char *serve[] = {(char *)linkex, "--connect", connect, "--identity", ids, "server", NULL};
    char *use[] = {(char *)linkex, "--connect", connect, "--identity", idc, "client", hash, NULL};
    chat_start(&server, "", serve, "Link example <");
    CHECK(live_find(&server, "Sent announce from <", 10000, line, sizeof(line)));
    hash_after(line, "Sent announce from <", hash);
    chat_start(&client, "", use, "Link established with server");
    example_says(&server, "Client connected");
    live_send(&client, "first line\nsecond line\n");
    example_says(&server, "Received data on the link: first line");
    example_says(&client, "Received data on the link: I received \"first line\" over the link");
    example_says(&client, "Received data on the link: I received \"second line\" over the link");
    live_send(&client, "quit\n");
    example_says(&server, "Client disconnected");
    live_end(&client);
    chat_start(&client, "", use, "Link established with server");
    example_says(&server, "Client connected");
    live_end(&server);
    example_says(&client, "The link was closed by the server, exiting now");
    live_end(&client);
  }
  { /* identification, with and without an allow list */
    char *serve[] = {(char *)identify, "--connect", connect, "--identity", ids, "server", NULL};
    char *only_other[] = {(char *)identify, "--connect", connect, "--identity", ids, "--allow", other, "server", NULL};
    char *only_mine[] = {(char *)identify, "--connect", connect, "--identity", ids, "--allow", other, "--allow", mine,
                         "server", NULL};
    char *use[] = {(char *)identify, "--connect", connect, "--identity", idc, "client", hash, NULL};
    chat_start(&server, "", serve, "Link identification example <");
    CHECK(live_find(&server, "Sent announce from <", 10000, line, sizeof(line)));
    hash_after(line, "Sent announce from <", hash);
    live_spawn_argv(&client, "", use);
    CHECK(live_find(&client, "Client identity <", 10000, line, sizeof(line)));
    hash_after(line, "Client identity <", mine);
    example_says(&client, "identifying to remote peer");
    CHECK(snprintf(wanted, sizeof(wanted), "Remote identified as: <%s>", mine) > 0);
    example_says(&server, wanted);
    live_send(&client, "who am I\n");
    CHECK(snprintf(wanted, sizeof(wanted), "Received data from <%s>: who am I", mine) > 0);
    example_says(&server, wanted);
    CHECK(snprintf(wanted, sizeof(wanted), "I received \"who am I\" over the link from <%s>", mine) > 0);
    example_says(&client, wanted);
    live_end(&client);
    live_end(&server);
    chat_start(&server, "", only_other, "Link identification example <");
    example_says(&server, "Sent announce from <");
    chat_start(&client, "", use, "Client identity <");
    example_says(&server, "Identity not allowed, closing the link");
    example_says(&client, "The link was closed by the server, exiting now");
    live_end(&client);
    live_end(&server);
    chat_start(&server, "", only_mine, "Link identification example <");
    example_says(&server, "Sent announce from <");
    chat_start(&client, "", use, "identifying to remote peer");
    live_send(&client, "allowed in\n");
    example_says(&client, "I received \"allowed in\" over the link from <");
    live_end(&client);
    live_end(&server);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("link and identify examples passed");
}
/* The same against the unmodified Link.py and Identify.py, each in both roles. */
static void link_examples_reference(const char *exe, const char *linkex, const char *identify, const char *reference,
                                    const char *python) {
  static const char *scripts[] = {"Link.py", "Identify.py"};
  static const char *titles[] = {"Link example", "Link identification example"};
  static const char *established[] = {"Link established with server", "identifying to remote peer"};
  char base[] = "/tmp/rnc-exlref-XXXXXX", cfg[300], key[300], admin[300], ids[300], idc[300], connect[40],
       node_id[33], line[2048], hash[33], mine[33], script[500], dir[500], title[80], wanted[300];
  unsigned port = unused_port(), which;
  live_proc ref, ours;
  pid_t daemon;
  int dfd;
  CHECK(mkdtemp(base));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", base) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", base) > 0 && snprintf(ids, sizeof(ids), "%s/id_server", base) > 0 &&
        snprintf(idc, sizeof(idc), "%s/id_client", base) > 0 && snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  transport_config(cfg, port);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, node_id);
  for (which = 0; which < 2; ++which) {
    const char *program = which ? identify : linkex;
    CHECK(snprintf(script, sizeof(script), "%s/Examples/%s", reference, scripts[which]) > 0);
    CHECK(snprintf(title, sizeof(title), "%s <", titles[which]) > 0);
    { /* our client, reference server */
      char name[32];
      char *theirs[] = {(char *)python, "-u", script, "-s", "--config", dir, NULL}; /* -u: callbacks print while input() waits */
      char *use[] = {(char *)program, "--connect", connect, "--identity", idc, "client", hash, NULL};
      CHECK(snprintf(name, sizeof(name), "server%u", which) > 0);
      live_peer_config(dir, sizeof(dir), base, name, port);
      live_spawn_argv(&ref, reference, theirs);
      CHECK(live_find(&ref, title, 30000, line, sizeof(line)));
      hash_after(line, title, hash);
      live_send(&ref, "\n"); /* the reference server announces on Enter */
      live_sleep(2000);
      live_spawn_argv(&ours, "", use);
      if (which) {
        CHECK(live_find(&ours, "Client identity <", 10000, line, sizeof(line)));
        hash_after(line, "Client identity <", mine);
      }
      example_says(&ours, established[which]);
      live_sleep(1000);
      if (which) {
        CHECK(snprintf(wanted, sizeof(wanted), "Remote identified as: <%s>", mine) > 0);
        example_says(&ref, wanted);
      }
      live_send(&ours, "from c\n");
      example_says(&ref, which ? "Received data from <" : "Received data on the link: from c");
      example_says(&ours, "Received data on the link: I received \"from c\" over the link");
      live_send(&ours, "quit\n");
      example_says(&ref, "Client disconnected");
      live_end(&ours);
      live_end(&ref);
    }
    { /* reference client, our server */
      char name[32];
      char *serve[] = {(char *)program, "--connect", connect, "--identity", ids, "server", NULL};
      char *theirs[] = {(char *)python, "-u", script, "--config", dir, hash, NULL};
      chat_start(&ours, "", serve, title);
      CHECK(live_find(&ours, "Sent announce from <", 10000, line, sizeof(line)));
      hash_after(line, "Sent announce from <", hash);
      CHECK(snprintf(name, sizeof(name), "client%u", which) > 0);
      live_peer_config(dir, sizeof(dir), base, name, port);
      live_spawn_argv(&ref, reference, theirs);
      if (which) {
        CHECK(live_find(&ref, "Client created new identity <", 30000, line, sizeof(line)));
        hash_after(line, "Client created new identity <", mine);
        CHECK(snprintf(wanted, sizeof(wanted), "Remote identified as: <%s>", mine) > 0);
        example_says(&ours, wanted);
      } else
        example_says(&ours, "Client connected");
      live_sleep(1500);
      live_send(&ref, "from the reference\n");
      example_says(&ours, which ? "Received data from <" : "Received data on the link: from the reference");
      example_says(&ref, "Received data on the link: I received \"from the reference\" over the link");
      live_send(&ref, "quit\n");
      example_says(&ours, "Client disconnected");
      live_end(&ref);
      live_end(&ours);
    }
  }
  stop(daemon, dfd);
  remove_tree(base);
  puts("link and identify examples match the reference");
}

/* ---- the channel and buffer examples -------------------------------------------------------------------- */
/* What each of the two programs prints, as server and as client, and how the answer names the way it came. */
typedef struct stream_example {
  const char *script, *title, *server_got, *client_got, *over;
} stream_example;
static const stream_example stream_examples_list[2] = {
    {"Channel.py", "Channel example <", "Received data on the link: ", "Received data on the link: ", "link"},
    {"Buffer.py", "Link buffer example <", "Received data over the buffer: ", "Received data over the link buffer: ", "buffer"}};
/* `lines` lines typed at once on the client arrive in order and are each answered. */
static void stream_lines(live_proc *client, live_proc *server, const stream_example *x, const char *tag, unsigned lines) {
  char wanted[300], typed[2000];
  size_t used = 0;
  unsigned i;
  for (i = 0; i < lines; ++i)
    used += (size_t)snprintf(typed + used, sizeof(typed) - used, "%s %u\n", tag, i);
  CHECK(used < sizeof(typed));
  live_send(client, typed);
  /* a stream may join lines, so the answers are only asked for one by one when each is its own message */
  for (i = 0; i < lines; ++i) {
    CHECK(snprintf(wanted, sizeof(wanted), "%s%s %u", x->server_got, tag, i) > 0);
    example_says(server, wanted);
    CHECK(snprintf(wanted, sizeof(wanted), "%sI received \"%s %u\" over the %s", x->client_got, tag, i, x->over) > 0);
    example_says(client, wanted);
  }
}
static void stream_examples(const char *exe, const char *channel, const char *buffer) {
  char dir[] = "/tmp/rnc-exs-XXXXXX", cfg[300], key[300], admin[300], ids[300], idc[300], connect[40], node_id[33],
       line[2048], hash[33], longline[700], out[8192];
  unsigned port = unused_port(), which;
  live_proc server, client;
  pid_t daemon;
  int dfd;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", dir) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", dir) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(ids, sizeof(ids), "%s/id_server", dir) > 0 &&
        snprintf(idc, sizeof(idc), "%s/id_client", dir) > 0 && snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  transport_config(cfg, port);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, node_id);
  for (which = 0; which < 2; ++which) {
    const stream_example *x = &stream_examples_list[which];
    const char *program = which ? buffer : channel;
    char *serve[] = {(char *)program, "--connect", connect, "--identity", ids, "server", NULL};
    char *use[] = {(char *)program, "--connect", connect, "--identity", idc, "client", hash, NULL};
    chat_start(&server, "", serve, x->title);
    CHECK(live_find(&server, "Sent announce from <", 10000, line, sizeof(line)));
    hash_after(line, "Sent announce from <", hash);
    chat_start(&client, "", use, "Link established with server");
    example_says(&server, "Client connected");
    stream_lines(&client, &server, x, "first", 1);
    if (!which) { /* both ends see the time the other put in the message */
      live_send(&client, "dated\n");
      example_says(&server, "Received data on the link: dated (message created at 20");
      example_says(&client, "I received \"dated\" over the link (message created at 20");
    }
    if (which) { /* a line longer than one message arrives whole, in pieces */
      memset(longline, 'z', sizeof(longline));
      memcpy(longline + sizeof(longline) - 6, "TAIL\n", 6);
      live_send(&client, longline);
      example_says(&server, "TAIL");
      example_says(&client, "TAIL\" over the buffer");
    } else {
      stream_lines(&client, &server, x, "burst", 8); /* more than the send window: they wait their turn */
    }
    live_send(&client, "quit\n");
    example_says(&server, "Client disconnected");
    live_end(&client);
    live_end(&server);
  }
  { /* piped input: everything is delivered before the client leaves */
    char *serve[] = {(char *)channel, "--connect", connect, "--identity", ids, "server", NULL};
    char pipeline[900];
    char *use[] = {"/bin/sh", "-c", pipeline, NULL};
    chat_start(&server, "", serve, "Channel example <");
    CHECK(live_find(&server, "Sent announce from <", 10000, line, sizeof(line)));
    hash_after(line, "Sent announce from <", hash);
    CHECK(snprintf(pipeline, sizeof(pipeline), "printf 'a\\nb\\nc\\nd\\ne\\n' | %s --connect %s --identity %s client %s",
                   channel, connect, idc, hash) < (int)sizeof(pipeline));
    memset(out, 0, sizeof(out));
    CHECK(run_cp("/bin/sh", out, sizeof(out), use) == 0);
    example_says(&server, "Received data on the link: e (message created at ");
    live_end(&server);
  }
  stop(daemon, dfd);
  remove_tree(dir);
  puts("channel and buffer examples passed");
}
static void stream_examples_reference(const char *exe, const char *channel, const char *buffer, const char *reference,
                                      const char *python) {
  char base[] = "/tmp/rnc-exsref-XXXXXX", cfg[300], key[300], admin[300], ids[300], idc[300], connect[40],
       node_id[33], line[2048], hash[33], script[500], dir[500], wanted[300];
  unsigned port = unused_port(), which;
  live_proc ref, ours;
  pid_t daemon;
  int dfd;
  CHECK(mkdtemp(base));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", base) > 0 && snprintf(key, sizeof(key), "%s/daemon_id", base) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", base) > 0 && snprintf(ids, sizeof(ids), "%s/id_server", base) > 0 &&
        snprintf(idc, sizeof(idc), "%s/id_client", base) > 0 && snprintf(connect, sizeof(connect), "127.0.0.1:%u", port) > 0);
  transport_config(cfg, port);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, node_id);
  for (which = 0; which < 2; ++which) {
    const stream_example *x = &stream_examples_list[which];
    const char *program = which ? buffer : channel;
    char name[32];
    CHECK(snprintf(script, sizeof(script), "%s/Examples/%s", reference, x->script) > 0);
    { /* our client, reference server */
      char *theirs[] = {(char *)python, "-u", script, "-s", "--config", dir, NULL};
      char *use[] = {(char *)program, "--connect", connect, "--identity", idc, "client", hash, NULL};
      char title[80];
      CHECK(snprintf(name, sizeof(name), "server%u", which) > 0);
      live_peer_config(dir, sizeof(dir), base, name, port);
      live_spawn_argv(&ref, reference, theirs);
      CHECK(snprintf(title, sizeof(title), "%s", x->title) > 0);
      CHECK(live_find(&ref, title, 30000, line, sizeof(line)));
      hash_after(line, title, hash);
      live_send(&ref, "\n");
      live_sleep(2000);
      chat_start(&ours, "", use, "Link established with server");
      live_sleep(1000);
      stream_lines(&ours, &ref, x, "from c", 1);
      if (!which)
        stream_lines(&ours, &ref, x, "more", 2);
      live_send(&ours, "quit\n");
      example_says(&ref, "Client disconnected");
      live_end(&ours);
      live_end(&ref);
    }
    { /* reference client, our server */
      char *serve[] = {(char *)program, "--connect", connect, "--identity", ids, "server", NULL};
      char *theirs[] = {(char *)python, "-u", script, "--config", dir, hash, NULL};
      chat_start(&ours, "", serve, x->title);
      CHECK(live_find(&ours, "Sent announce from <", 10000, line, sizeof(line)));
      hash_after(line, "Sent announce from <", hash);
      CHECK(snprintf(name, sizeof(name), "client%u", which) > 0);
      live_peer_config(dir, sizeof(dir), base, name, port);
      live_spawn_argv(&ref, reference, theirs);
      example_says(&ours, "Client connected");
      live_sleep(1500);
      live_send(&ref, "from the reference\n");
      CHECK(snprintf(wanted, sizeof(wanted), "%sfrom the reference", x->server_got) > 0);
      example_says(&ours, wanted);
      CHECK(snprintf(wanted, sizeof(wanted), "I received \"from the reference\" over the %s", x->over) > 0);
      example_says(&ref, wanted);
      live_send(&ref, "quit\n");
      example_says(&ours, "Client disconnected");
      live_end(&ref);
      live_end(&ours);
    }
  }
  stop(daemon, dfd);
  remove_tree(base);
  puts("channel and buffer examples match the reference");
}

/* ---- rnstatus -A, -P, -B, -b, -p ------------------------------------------------------------------------ */
static void frame_write(int fd, const rnc_packet *p) {
  uint8_t raw[RNC_MAX_MTU], framed[RNC_HOST_FRAME_MAX];
  size_t n, m;
  CHECK(rnc_packet_encode(p, raw, sizeof(raw), &n) == RNC_OK &&
        rnc_host_frame_encode(RNC_HOST_HDLC, 0, raw, n, framed, sizeof(framed), &m) == RNC_OK);
  CHECK(write(fd, framed, m) == (ssize_t)m);
}
static rnc_result flood_random(void *context, uint8_t *out, size_t size) {
  static FILE *f;
  (void)context;
  if (!f)
    f = fopen("/dev/urandom", "rb");
  return f && fread(out, 1, size, f) == size ? RNC_OK : RNC_CRYPTO;
}
/* new announces from many identities, then many path requests: both exceed the young interface limits */
static void flood(int fd, unsigned count) {
  unsigned i;
  for (i = 0; i < count; ++i) {
    rnc_identity id;
    rnc_packet a, request;
    uint8_t wanted[16], tag[16];
    CHECK(rnc_identity_generate(&id, flood_random, NULL) == RNC_OK);
    CHECK(rnc_announce_create(&id, "flood.test", NULL, 0, (uint64_t)time(NULL), flood_random, NULL, &a) == RNC_OK);
    frame_write(fd, &a);
    CHECK(flood_random(NULL, wanted, 16) == RNC_OK && flood_random(NULL, tag, 16) == RNC_OK);
    CHECK(rnc_path_request_create(wanted, NULL, tag, 16, &request) == RNC_OK);
    frame_write(fd, &request);
    CHECK(poll(NULL, 0, 5) == 0);
  }
}
static void run_status(const char *ctl, const char *control, const char *key, char *out, size_t size, const char *a,
                       const char *b, const char *c) {
  int rc = ctl_run(ctl, out, size, "status", a, "--port", control, "--identity", key, b, c, NULL);
  if (rc)
    fprintf(stderr, "status %s exited %d: %s\n", a, rc, out);
  CHECK(rc == 0);
}
static void status_options(const char *exe, const char *ctl, const char *reference, const char *python) {
  char dir[] = "/tmp/rnc-opts-XXXXXX", rdir[300], storage[300], cfg[320], key[340], admin[300], text[1024],
       control_arg[16], id[33], out[32768];
  unsigned port = unused_port(), quiet = unused_port(), data = unused_port(), control = unused_port(), i;
  pid_t daemon;
  int dfd, flooder;
  CHECK(mkdtemp(dir));
  CHECK(snprintf(rdir, sizeof(rdir), "%s/rns", dir) > 0 && !mkdir(rdir, 0700));
  CHECK(snprintf(storage, sizeof(storage), "%s/storage", rdir) > 0 && !mkdir(storage, 0700));
  CHECK(snprintf(cfg, sizeof(cfg), "%s/config", rdir) > 0 && snprintf(key, sizeof(key), "%s/transport_identity", storage) > 0 &&
        snprintf(admin, sizeof(admin), "%s/admin", dir) > 0 && snprintf(control_arg, sizeof(control_arg), "%u", control) > 0);
  CHECK(snprintf(text, sizeof(text),
                 "[reticulum]\nenable_transport = Yes\nshare_instance = Yes\nshared_instance_type = tcp\n"
                 "shared_instance_port = %u\ninstance_control_port = %u\n[interfaces]\n"
                 "[[Busy]]\ntype = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n"
                 "announce_rate_target = 3600\nannounce_rate_grace = 2\nannounce_rate_penalty = 60\n"
                 "block_fast_flapping = Yes\nfast_flapping_grace = 2\nfast_flapping_threshold = 60\n"
                 "[[Quiet]]\ntype = TCPServerInterface\nenabled = Yes\nlisten_ip = 127.0.0.1\nlisten_port = %u\n",
                 data, control, port, quiet) > 0);
  config_file(cfg, text);
  daemon = start(exe, cfg, key, admin, &dfd);
  ready_line(dfd, id);
  flooder = tcp_connect(port);
  CHECK(flooder >= 0);
  flood(flooder, 40);
  CHECK(poll(NULL, 0, 300) == 0);
  /* -A: held announces, the rate limit, the burst; nothing of it without the option */
  run_status(ctl, control_arg, key, out, sizeof(out), "-A", NULL, NULL);
  if (!strstr(out, "Held      : ") || !strstr(out, "Ann. limit: ") || !strstr(out, "Ann. rate : ") || !strstr(out, "burst for ")) {
    fprintf(stderr, "status -A:\n%s\n", out);
    CHECK(0);
  }
  run_status(ctl, control_arg, key, out, sizeof(out), "-j", NULL, NULL);
  CHECK(strstr(out, "\"burst_active\": true") && strstr(out, "\"pr_burst_active\": true") &&
        strstr(out, "\"announce_rate_target\": 3600"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "--port", control_arg, "--identity", key, NULL) == 0);
  CHECK(!strstr(out, "Held      : ") && !strstr(out, "Ann. rate : ") && !strstr(out, "PR rate   : ") &&
        !strstr(out, "burst for "));
  /* -P */
  run_status(ctl, control_arg, key, out, sizeof(out), "-P", NULL, NULL);
  CHECK(strstr(out, "Path Rqs. : ") && strstr(out, "PR rate   : ") && strstr(out, "burst for "));
  /* -B: only the interfaces in a burst */
  run_status(ctl, control_arg, key, out, sizeof(out), "-B", NULL, NULL);
  CHECK(strstr(out, "Client on Busy") && !strstr(out, " Quiet\n"));
  /* totals: -A and -P add their lines, -p the packet rates */
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-t", "-A", "-P", "-p", "--port", control_arg, "--identity", key, NULL) == 0);
  CHECK(strstr(out, "\n Announces : ") && strstr(out, "\n Path Rqs. : ") && strstr(out, "pps"));
  CHECK(ctl_run(ctl, out, sizeof(out), "status", "-t", "--port", control_arg, "--identity", key, NULL) == 0);
  CHECK(!strstr(out, "\n Announces : ") && !strstr(out, "\n Path Rqs. : ") && !strstr(out, "pps"));
  /* connections that come and go get the address blocked; -b names it */
  for (i = 0; i < 6; ++i) {
    int fd = tcp_connect(port);
    CHECK(fd >= 0 && poll(NULL, 0, 100) == 0);
    close(fd);
    CHECK(poll(NULL, 0, 100) == 0);
  }
  run_status(ctl, control_arg, key, out, sizeof(out), "-a", NULL, NULL);
  CHECK(strstr(out, "Blocked   : 1 IP") && !strstr(out, "              127.0.0.1"));
  run_status(ctl, control_arg, key, out, sizeof(out), "-b", NULL, NULL);
  CHECK(strstr(out, "Blocked   : 1 IP") && strstr(out, "              127.0.0.1\n"));
  /* what this daemon has no counterpart for is said, not shown as zeros */
  run_status(ctl, control_arg, key, out, sizeof(out), "-q", NULL, NULL);
  CHECK(strstr(out, "Queue pressure is not available"));
  run_status(ctl, control_arg, key, out, sizeof(out), "-z", NULL, NULL);
  CHECK(strstr(out, "Profiling is not available"));
  if (reference) {
    char *args[] = {(char *)python, "-m", "RNS.Utilities.rnstatus", "--config", rdir, "-a", "-A", "-P", "-b", "-t", "-p", NULL};
    live_proc ref;
    char line[2048], all[32768] = "";
    flood(flooder, 10);
    live_spawn_argv(&ref, reference, args);
    while (live_expect(&ref, "", 15000, line, sizeof(line)) && strlen(all) + strlen(line) + 2 < sizeof(all)) {
      strcat(all, line);
      strcat(all, "\n");
    }
    signal(SIGPIPE, SIG_IGN); /* rnstatus has already exited when the helper writes its "quit" */
    live_end(&ref);
    if (!strstr(all, "Held      : ") || !strstr(all, "burst") || !strstr(all, "127.0.0.1") || !strstr(all, "pps") ||
        !strstr(all, "Announces    :") || !strstr(all, "Path Rqs.    :")) {
      fprintf(stderr, "RNS rnstatus -a -A -P -b -t -p:\n%s\n", all);
      CHECK(0);
    }
  }
  close(flooder);
  stop(daemon, dfd);
  remove_tree(dir);
  puts(reference ? "unmodified RNS rnstatus shows the daemon's ingress state" : "status options passed");
}

/* A failed check leaves by exit(). Whatever the test started must go with it: a daemon left behind holds the
 * output pipe open, and ctest then reports a timeout instead of the check that failed. */
static pid_t test_process;
static void stop_everything_started(void) {
  if (getpid() != test_process) /* a child of the test that left by exit() */
    return;
  (void)signal(SIGTERM, SIG_IGN);
  (void)kill(0, SIGTERM); /* the process group this test made for itself */
}
int main(int argc, char **argv) {
  test_process = getpid();
  if (!setpgid(0, 0) || getpgrp() == test_process)
    CHECK(!atexit(stop_everything_started));
  CHECK(argc >= 3 && argc <= 9);
  if (!strcmp(argv[2], "i2p") && argc == 4)
    i2p_daemon(argv[1], argv[3]);
  else if (!strcmp(argv[2], "i2p_ref") && argc == 6)
    i2p_reference(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "cli"))
    cli(argv[1]);
  else if (!strcmp(argv[2], "network"))
    network(argv[1]);

  else if (!strcmp(argv[2], "sh_ref") && argc == 6)
    sh_reference(argv[1], argv[3], argv[5]);
  else if (!strcmp(argv[2], "x_ref") && argc == 6)
    x_reference(argv[1], argv[3], argv[5]);
  else if (!strcmp(argv[2], "mtu") && argc == 3)
    interface_mtu(argv[1]);
  else if (!strcmp(argv[2], "panic") && argc == 3)
    panic_on_interface(argv[1]);
  else if (!strcmp(argv[2], "sh_tools") && argc == 4)
    sh_tools(argv[1], argv[3]);
  else if (!strcmp(argv[2], "ctl_remote") && argc == 4)
    ctl_remote_test(argv[1], argv[3]);
  else if (!strcmp(argv[2], "examples") && argc == 6)
    examples_test(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "x_limits") && argc == 4)
    x_limits(argv[1], argv[3]);
  else if (!strcmp(argv[2], "x_tools") && argc == 4)
    x_tools(argv[1], argv[3]);
  else if (!strcmp(argv[2], "cp_ref") && argc == 6)
    cp_reference(argv[1], argv[3], argv[5]);
  else if (!strcmp(argv[2], "cp_tools") && argc == 4)
    cp_tools(argv[1], argv[3]);
  else if (!strcmp(argv[2], "traffic_stats") && argc == 5)
    traffic_stats(argv[1], argv[3], argv[4], NULL, NULL);
  else if (!strcmp(argv[2], "traffic_stats_ref") && argc == 7)
    traffic_stats(argv[1], argv[3], argv[4], argv[5], argv[6]);
  else if (!strcmp(argv[2], "chat_examples") && argc == 6)
    chat_examples(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "chat_examples_ref") && argc == 8)
    chat_examples_reference(argv[1], argv[3], argv[4], argv[5], argv[6], argv[7]);
  else if (!strcmp(argv[2], "link_examples") && argc == 5)
    link_examples(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "link_examples_ref") && argc == 7)
    link_examples_reference(argv[1], argv[3], argv[4], argv[5], argv[6]);
  else if (!strcmp(argv[2], "stream_examples") && argc == 5)
    stream_examples(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "stream_examples_ref") && argc == 7)
    stream_examples_reference(argv[1], argv[3], argv[4], argv[5], argv[6]);
  else if (!strcmp(argv[2], "status_options") && argc == 4)
    status_options(argv[1], argv[3], NULL, NULL);
  else if (!strcmp(argv[2], "status_options_ref") && argc == 6)
    status_options(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "tunnel_peers") && argc == 4)
    tunnel_peers(argv[1], argv[3], NULL, NULL);
  else if (!strcmp(argv[2], "tunnel_peers_ref") && argc == 6)
    tunnel_peers(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "tool_stamps") && argc == 7)
    tool_stamps(argv[1], argv[3], argv[4], argv[5], argv[6], NULL, NULL);
  else if (!strcmp(argv[2], "tool_stamps_ref") && argc == 9)
    tool_stamps(argv[1], argv[3], argv[4], argv[5], argv[6], argv[7], argv[8]);
  else if (!strcmp(argv[2], "cli_id_ref") && argc == 5)
    cli_id_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "sh_input") && argc == 5)
    sh_input(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "cli_tools") && argc == 4)
    cli_tools(argv[1], argv[3]);
  else if (!strcmp(argv[2], "ctl_rnsd_ref") && argc == 6)
    ctl_rnsd(argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "backbone_device") && argc == 3)
    backbone_device(argv[1]);
  else if (!strcmp(argv[2], "enforce_announce_tool") && argc == 4)
    enforce_announce_tool(argv[1], argv[3]);
  else if (!strcmp(argv[2], "enforce_default"))
    enforce_default(argv[1]);
  else if (!strcmp(argv[2], "filters"))
    filters(argv[1]);
  else if (!strcmp(argv[2], "i2p_status") && argc == 5)
    i2p_status(argv[1], argv[3], argv[4], NULL, NULL);
  else if (!strcmp(argv[2], "i2p_status_ref") && argc == 7)
    i2p_status(argv[1], argv[3], argv[4], argv[5], argv[6]);
  else if (!strcmp(argv[2], "radio_status") && argc == 4)
    radio_status(argv[1], argv[3], NULL, NULL);
  else if (!strcmp(argv[2], "radio_status_ref") && argc == 6)
    radio_status(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "rnid_request") && argc == 4)
    rnid_request(argv[1], argv[3]);
  else if (!strcmp(argv[2], "rnid_request_ref") && argc == 6)
    rnid_request_reference(argv[1], argv[3], argv[4], argv[5]);

  else if (!strcmp(argv[2], "tunnel_persist") && argc == 3)
    tunnel_persistence(argv[1]);
  else if (!strcmp(argv[2], "stamper") && argc == 3)
    stamper(argv[1]);
  else if (!strcmp(argv[2], "stamper_requests") && argc == 3)
    stamper_requests(argv[1]);
  else if (!strcmp(argv[2], "stamper_shutdown") && argc == 3)
    stamper_shutdown(argv[1]);

  else if (!strcmp(argv[2], "logging") && argc == 3)
    logging_config(argv[1]);
  else if (!strcmp(argv[2], "disc_autoconnect") && argc == 3)
    discovery_autoconnect(argv[1]);
  else if (!strcmp(argv[2], "disc_full") && argc == 3)
    discovery_full(argv[1]);
  else if (!strcmp(argv[2], "disc_local") && argc == 3)
    discovery_local(argv[1]);
  else if (!strcmp(argv[2], "disc_local_name") && argc == 3)
    discovery_local_name(argv[1]);
  else if (!strcmp(argv[2], "disc_reload") && argc == 3)
    discovery_reload(argv[1]);
  else if (!strcmp(argv[2], "disc_listen") && argc == 3)
    discovery_listen(argv[1]);
  else if (!strcmp(argv[2], "disc_announce") && argc == 3)
    discovery_announce(argv[1]);
  else if (!strcmp(argv[2], "netid") && argc == 3)
    network_identity(argv[1]);
  else if (!strcmp(argv[2], "probe") && argc == 3)
    probe(argv[1]);
  else if (!strcmp(argv[2], "sources") && argc == 3)
    blackhole_sources(argv[1]);
  else if (!strcmp(argv[2], "management") && argc == 3)
    management(argv[1]);
  else if (!strcmp(argv[2], "blackhole") && argc == 3)
    blackhole(argv[1]);
  else if (!strcmp(argv[2], "shared"))
    shared(argv[1], NULL, NULL);
  else if (!strcmp(argv[2], "defaults_ref") && argc == 5)
    defaults_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "links_enforcing_ref") && argc == 5)
    links_enforcing_reference(argv[3], argv[4]);
  else if (!strcmp(argv[2], "stamps_ref") && argc == 5)
    stamps_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "stamps_enforcing_ref") && argc == 5)
    stamps_enforcing_daemon(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "live_ref") && argc == 5)
    live_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "disc_list") && argc == 4)
    status_discovered(argv[3], NULL, NULL);
  else if (!strcmp(argv[2], "disc_list_ref") && argc == 6)
    status_discovered(argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "echo_ref") && argc == 6)
    echo_reference(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "rnid_announce_ref") && argc == 6)
    rnid_announce_reference(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "cp_big_ref") && argc == 6)
    cp_big_reference(argv[1], argv[3], argv[5]);
  else if (!strcmp(argv[2], "cp_big") && argc == 4)
    cp_big(argv[1], argv[3]);
  else if (!strcmp(argv[2], "shared_unix") && argc == 4)
    shared_unix(argv[1], argv[3], NULL, NULL);
  else if (!strcmp(argv[2], "shared_unix_ref") && argc == 6)
    shared_unix(argv[1], argv[3], argv[4], argv[5]);
  else if (!strcmp(argv[2], "netid_ref") && argc == 5)
    network_identity_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "tunnel_ref") && argc == 5)
    tunnel_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "disc_listen_ref") && argc == 5)
    discovery_listen_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "disc_ref") && argc == 5)
    discovery_announce_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "probe_ref") && argc == 5)
    probe_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "source_ref") && argc == 5)
    blackhole_source_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "remote") && argc == 5)
    remote_management_reference(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "backbone") && argc == 5)
    backbone(argv[1], argv[3], argv[4]);
  else if (!strcmp(argv[2], "rns") && argc == 5)
    shared(argv[1], argv[3], argv[4]);
  else
    CHECK(0);
  return 0;
}

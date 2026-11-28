/* See ble_bluez.h. BlueZ's D-Bus API: org.bluez.Device1.Connect, then AcquireWrite and AcquireNotify on the UART
 * characteristics, which give a socket for each direction, one ATT payload per datagram. */
#include "ble_bluez.h"

#include <dbus/dbus.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define NUS_SERVICE "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_RX "6e400002-b5a3-f393-e0a9-e50e24dcca9e" /* we write here */
#define NUS_TX "6e400003-b5a3-f393-e0a9-e50e24dcca9e" /* the radio notifies here */
#define CALL_TIMEOUT_MS 5000
#define CONNECT_TIMEOUT_MS 20000
#define RESOLVE_TIMEOUT_MS 10000
#define PATH_MAX_LEN 128

struct rnc_ble_link {
  pthread_mutex_t lock;
  char target[96], why[200];
  int state; /* 0 connecting, 1 up, -1 failed */
  int host_fd, thread_fd;
  int released, thread_done;
};

static void link_free(rnc_ble_link *l) {
  if (l->host_fd >= 0)
    close(l->host_fd);
  (void)pthread_mutex_destroy(&l->lock);
  free(l);
}

static int abandoned(rnc_ble_link *l) {
  int released;
  (void)pthread_mutex_lock(&l->lock);
  released = l->released && l->state == 0;
  (void)pthread_mutex_unlock(&l->lock);
  return released;
}

static void pause_ms(unsigned ms) {
  struct timespec t = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
  (void)nanosleep(&t, NULL);
}

static void explain(char *why, size_t size, const char *what, const DBusError *error) {
  if (error && dbus_error_is_set(error))
    (void)snprintf(why, size, "%s: %s", what, error->message);
  else
    (void)snprintf(why, size, "%s", what);
}

/* A call to BlueZ; NULL with the reason in `why`. */
static DBusMessage *call(DBusConnection *bus, DBusMessage *message, int timeout, const char *what, char *why,
                         size_t why_size) {
  DBusError error;
  DBusMessage *reply;
  dbus_error_init(&error);
  if (!message) {
    explain(why, why_size, "out of memory", NULL);
    return NULL;
  }
  reply = dbus_connection_send_with_reply_and_block(bus, message, timeout, &error);
  dbus_message_unref(message);
  if (!reply)
    explain(why, why_size, what, &error);
  dbus_error_free(&error);
  return reply;
}

typedef struct found {
  char device[PATH_MAX_LEN], rx[PATH_MAX_LEN], tx[PATH_MAX_LEN];
} found;

typedef struct object_properties {
  const char *address, *name, *uuid;
  int paired, nus;
} object_properties;

/* The properties of one interface of one object, those this module looks at. */
static void read_properties(DBusMessageIter *array, object_properties *out) {
  memset(out, 0, sizeof(*out));
  for (; dbus_message_iter_get_arg_type(array) == DBUS_TYPE_DICT_ENTRY; (void)dbus_message_iter_next(array)) {
    DBusMessageIter entry, value;
    const char *key = NULL;
    dbus_message_iter_recurse(array, &entry);
    dbus_message_iter_get_basic(&entry, &key);
    if (!dbus_message_iter_next(&entry) || dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT)
      continue;
    dbus_message_iter_recurse(&entry, &value);
    if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
      const char **at = !strcmp(key, "Address") ? &out->address
                        : !strcmp(key, "Name")  ? &out->name
                        : !strcmp(key, "UUID")  ? &out->uuid
                                                : NULL;
      if (at)
        dbus_message_iter_get_basic(&value, at);
    } else if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN && !strcmp(key, "Paired")) {
      dbus_bool_t b = 0;
      dbus_message_iter_get_basic(&value, &b);
      out->paired = b != 0;
    } else if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_ARRAY && !strcmp(key, "UUIDs")) {
      DBusMessageIter list;
      dbus_message_iter_recurse(&value, &list);
      for (; dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_STRING; (void)dbus_message_iter_next(&list)) {
        const char *uuid = NULL;
        dbus_message_iter_get_basic(&list, &uuid);
        if (!strcasecmp(uuid, NUS_SERVICE))
          out->nus = 1;
      }
    }
  }
}

static int wanted(const char *target, const object_properties *p) {
  if (!*target) /* as the reference: any paired device with the service that calls itself an RNode */
    return p->nus && p->name && !strncmp(p->name, "RNode ", 6);
  if (strlen(target) == 17 && target[2] == ':' && target[5] == ':' && target[14] == ':')
    return p->address && !strcasecmp(p->address, target);
  return p->name && !strcmp(p->name, target);
}

/* Walks BlueZ's objects. With `device` empty, finds the device; otherwise its two characteristics. */
static int look(DBusConnection *bus, const char *target, found *f, char *why, size_t why_size) {
  DBusMessage *reply = call(bus,
                            dbus_message_new_method_call("org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
                                                         "GetManagedObjects"),
                            CALL_TIMEOUT_MS, "BlueZ is not answering", why, why_size);
  DBusMessageIter top, objects;
  int unpaired = 0;
  if (!reply)
    return -1;
  if (!dbus_message_iter_init(reply, &top) || dbus_message_iter_get_arg_type(&top) != DBUS_TYPE_ARRAY) {
    dbus_message_unref(reply);
    explain(why, why_size, "BlueZ gave an unexpected answer", NULL);
    return -1;
  }
  for (dbus_message_iter_recurse(&top, &objects);
       dbus_message_iter_get_arg_type(&objects) == DBUS_TYPE_DICT_ENTRY; (void)dbus_message_iter_next(&objects)) {
    DBusMessageIter object, interfaces;
    const char *path = NULL;
    dbus_message_iter_recurse(&objects, &object);
    dbus_message_iter_get_basic(&object, &path);
    if (!dbus_message_iter_next(&object))
      continue;
    for (dbus_message_iter_recurse(&object, &interfaces);
         dbus_message_iter_get_arg_type(&interfaces) == DBUS_TYPE_DICT_ENTRY;
         (void)dbus_message_iter_next(&interfaces)) {
      DBusMessageIter interface, properties;
      const char *name = NULL;
      object_properties p;
      dbus_message_iter_recurse(&interfaces, &interface);
      dbus_message_iter_get_basic(&interface, &name);
      if (!dbus_message_iter_next(&interface))
        continue;
      dbus_message_iter_recurse(&interface, &properties);
      read_properties(&properties, &p);
      if (!f->device[0] && !strcmp(name, "org.bluez.Device1") && wanted(target, &p)) {
        if (p.paired)
          (void)snprintf(f->device, sizeof(f->device), "%s", path);
        else
          unpaired = 1;
      } else if (f->device[0] && !strcmp(name, "org.bluez.GattCharacteristic1") && p.uuid &&
                 !strncmp(path, f->device, strlen(f->device)) && path[strlen(f->device)] == '/') {
        if (!strcasecmp(p.uuid, NUS_RX))
          (void)snprintf(f->rx, sizeof(f->rx), "%s", path);
        else if (!strcasecmp(p.uuid, NUS_TX))
          (void)snprintf(f->tx, sizeof(f->tx), "%s", path);
      }
    }
  }
  dbus_message_unref(reply);
  if (!f->device[0]) {
    explain(why, why_size,
            unpaired ? "the device is not paired: pair it with bluetoothctl first"
                     : "no paired RNode matches; pair it with bluetoothctl first",
            NULL);
    return -1;
  }
  return 0;
}

static int resolved(DBusConnection *bus, const char *device, char *why, size_t why_size) {
  DBusMessage *m = dbus_message_new_method_call("org.bluez", device, "org.freedesktop.DBus.Properties", "Get"), *reply;
  const char *interface = "org.bluez.Device1", *property = "ServicesResolved";
  DBusMessageIter top, value;
  dbus_bool_t yes = 0;
  if (m)
    (void)dbus_message_append_args(m, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID);
  reply = call(bus, m, CALL_TIMEOUT_MS, "cannot read the device's state", why, why_size);
  if (!reply)
    return -1;
  if (dbus_message_iter_init(reply, &top) && dbus_message_iter_get_arg_type(&top) == DBUS_TYPE_VARIANT) {
    dbus_message_iter_recurse(&top, &value);
    if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN)
      dbus_message_iter_get_basic(&value, &yes);
  }
  dbus_message_unref(reply);
  return yes != 0;
}

/* AcquireWrite or AcquireNotify: a socket for that characteristic and the link's MTU. */
static int acquire(DBusConnection *bus, const char *path, const char *method, uint16_t *mtu, char *why,
                   size_t why_size) {
  DBusMessage *m = dbus_message_new_method_call("org.bluez", path, "org.bluez.GattCharacteristic1", method), *reply;
  DBusMessageIter args, options;
  DBusError error;
  int fd = -1;
  if (m) {
    dbus_message_iter_init_append(m, &args);
    if (dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &options))
      (void)dbus_message_iter_close_container(&args, &options);
  }
  reply = call(bus, m, CALL_TIMEOUT_MS, method, why, why_size);
  if (!reply)
    return -1;
  dbus_error_init(&error);
  if (!dbus_message_get_args(reply, &error, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_UINT16, mtu, DBUS_TYPE_INVALID)) {
    explain(why, why_size, method, &error);
    fd = -1;
  }
  dbus_error_free(&error);
  dbus_message_unref(reply);
  return fd;
}

static void tell_device(DBusConnection *bus, const char *device, const char *method) {
  char why[8];
  DBusMessage *reply = call(bus, dbus_message_new_method_call("org.bluez", device, "org.bluez.Device1", method),
                            CALL_TIMEOUT_MS, method, why, sizeof(why));
  if (reply)
    dbus_message_unref(reply);
}

/* Moves bytes until either side ends: from the host in writes of at most `chunk`, from the radio as they come. */
static void pump(int host, int to_radio, int from_radio, size_t chunk) {
  uint8_t out[4096], in[600];
  size_t pending = 0, sent = 0;
  for (;;) {
    struct pollfd p[3] = {{host, (short)(pending ? 0 : POLLIN), 0},
                          {to_radio, (short)(pending ? POLLOUT : 0), 0},
                          {from_radio, POLLIN, 0}};
    if (poll(p, 3, 1000) < 0) {
      if (errno == EINTR)
        continue;
      return;
    }
    if (p[1].revents & (POLLERR | POLLHUP | POLLNVAL))
      return;
    if (!pending && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
      const ssize_t n = recv(host, out, sizeof(out), 0);
      if (n <= 0)
        return; /* the host has closed the interface */
      pending = (size_t)n;
      sent = 0;
    } else if (pending && (p[1].revents & POLLOUT)) {
      const size_t piece = pending - sent < chunk ? pending - sent : chunk;
      const ssize_t n = send(to_radio, out + sent, piece, MSG_NOSIGNAL);
      if (n < 0 && errno != EAGAIN && errno != EINTR)
        return;
      if (n > 0)
        sent += (size_t)n;
      if (sent == pending)
        pending = 0;
    }
    if (p[2].revents & (POLLIN | POLLHUP | POLLERR)) {
      const ssize_t n = recv(from_radio, in, sizeof(in), 0);
      if (n <= 0)
        return; /* the link is lost */
      if (send(host, in, (size_t)n, MSG_NOSIGNAL) < 0)
        return;
    }
  }
}

static void *run(void *argument) {
  rnc_ble_link *l = argument;
  DBusConnection *bus = NULL;
  DBusError error;
  found f;
  char why[200] = "";
  int to_radio = -1, from_radio = -1, connected = 0, up = 0, i, free_it;
  uint16_t write_mtu = 23, notify_mtu = 23;
  const int host = l->thread_fd;
  memset(&f, 0, sizeof(f));
  dbus_error_init(&error);
  bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, &error);
  if (!bus) {
    explain(why, sizeof(why), "no D-Bus system bus", &error);
    goto done;
  }
  dbus_connection_set_exit_on_disconnect(bus, FALSE);
  if (look(bus, l->target, &f, why, sizeof(why)) || abandoned(l))
    goto done;
  {
    DBusMessage *reply =
        call(bus, dbus_message_new_method_call("org.bluez", f.device, "org.bluez.Device1", "Connect"),
             CONNECT_TIMEOUT_MS, "cannot connect", why, sizeof(why));
    if (!reply)
      goto done;
    dbus_message_unref(reply);
    connected = 1;
  }
  for (i = 0; i < RESOLVE_TIMEOUT_MS / 100 && !abandoned(l); ++i) {
    const int state = resolved(bus, f.device, why, sizeof(why));
    if (state < 0)
      goto done;
    if (state)
      break;
    pause_ms(100);
  }
  if (look(bus, l->target, &f, why, sizeof(why)) || abandoned(l))
    goto done;
  if (!f.rx[0] || !f.tx[0]) {
    explain(why, sizeof(why), "the device does not offer the UART service (is it paired and in RNode mode?)", NULL);
    goto done;
  }
  from_radio = acquire(bus, f.tx, "AcquireNotify", &notify_mtu, why, sizeof(why));
  if (from_radio < 0)
    goto done;
  to_radio = acquire(bus, f.rx, "AcquireWrite", &write_mtu, why, sizeof(why));
  if (to_radio < 0)
    goto done;
  (void)fcntl(to_radio, F_SETFL, O_NONBLOCK);
  (void)pthread_mutex_lock(&l->lock);
  up = !l->released;
  if (up)
    l->state = 1;
  (void)pthread_mutex_unlock(&l->lock);
  if (up) /* a write carries the MTU less the three bytes of its header */
    pump(host, to_radio, from_radio, write_mtu > 23 ? (size_t)write_mtu - 3u : 20u);
done:
  if (to_radio >= 0)
    close(to_radio);
  if (from_radio >= 0)
    close(from_radio);
  if (connected)
    tell_device(bus, f.device, "Disconnect");
  if (bus) {
    dbus_connection_close(bus);
    dbus_connection_unref(bus);
  }
  dbus_error_free(&error);
  close(host);
  (void)pthread_mutex_lock(&l->lock);
  if (!l->state) {
    l->state = -1;
    (void)snprintf(l->why, sizeof(l->why), "%s", why);
  }
  l->thread_done = 1;
  free_it = l->released;
  (void)pthread_mutex_unlock(&l->lock);
  if (free_it)
    link_free(l);
  return NULL;
}

rnc_ble_link *rnc_ble_open(const char *target) {
  rnc_ble_link *l;
  pthread_attr_t attributes;
  pthread_t thread;
  sigset_t all, before;
  int pair[2], started = 0;
  if (!target || strlen(target) >= sizeof(l->target) || !dbus_threads_init_default())
    return NULL;
  l = calloc(1, sizeof(*l));
  if (!l)
    return NULL;
  if (pthread_mutex_init(&l->lock, NULL)) {
    free(l);
    return NULL;
  }
  (void)strcpy(l->target, target);
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
    l->host_fd = -1;
    link_free(l);
    return NULL;
  }
  l->host_fd = pair[0];
  l->thread_fd = pair[1];
  (void)fcntl(l->host_fd, F_SETFD, FD_CLOEXEC);
  (void)fcntl(l->thread_fd, F_SETFD, FD_CLOEXEC);
  (void)fcntl(l->host_fd, F_SETFL, O_NONBLOCK);
  if (!pthread_attr_init(&attributes)) {
    /* signals stay with the thread that runs the node */
    (void)sigfillset(&all);
    (void)pthread_sigmask(SIG_SETMASK, &all, &before);
    started = !pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) &&
              !pthread_create(&thread, &attributes, run, l);
    (void)pthread_sigmask(SIG_SETMASK, &before, NULL);
    (void)pthread_attr_destroy(&attributes);
  }
  if (!started) {
    close(l->thread_fd);
    link_free(l);
    return NULL;
  }
  return l;
}

int rnc_ble_poll(rnc_ble_link *l, int *fd, char *why, unsigned why_size) {
  int state;
  (void)pthread_mutex_lock(&l->lock);
  state = l->state;
  if (state == 1) {
    *fd = l->host_fd;
    l->host_fd = -1;
  } else if (state < 0 && why && why_size)
    (void)snprintf(why, why_size, "%s", l->why);
  (void)pthread_mutex_unlock(&l->lock);
  return state;
}

void rnc_ble_release(rnc_ble_link *l) {
  int free_it;
  if (!l)
    return;
  (void)pthread_mutex_lock(&l->lock);
  l->released = 1;
  free_it = l->thread_done;
  (void)pthread_mutex_unlock(&l->lock);
  if (free_it)
    link_free(l);
}

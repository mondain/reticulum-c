#ifndef RNC_NODE_RPC_H
#define RNC_NODE_RPC_H
/* Host-only shared-instance RPC adapter; included after the daemon helpers. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <reticulum_c/rnc_ipc.h>
typedef struct rpc_client {
  int fd, replied, closing;
  rnc_rpc *engine;
  uint8_t input[4096], output[RNC_RPC_MESSAGE_MAX + 12u];
  size_t input_size, input_offset, output_size, output_offset;
} rpc_client;
typedef struct rpc_server {
  int fd;
  uint8_t key[RNC_RPC_KEY_MAX];
  size_t key_size;
  uint64_t started;
  rpc_client clients[4];
} rpc_server;
/* the management module (node_mgmt.h) owns the probe destination */
static const uint8_t *probe_responder_hash(void);
static void rpc_close_client(rpc_client *c) {
  if (c->fd >= 0)
    close(c->fd);
  rnc_rpc_free(c->engine);
  OPENSSL_cleanse(c, sizeof(*c));
  c->fd = -1;
}
static void rpc_stop(rpc_server *s) {
  size_t i;
  if (s->fd >= 0)
    close(s->fd);
  for (i = 0; i < 4; ++i)
    rpc_close_client(&s->clients[i]);
  OPENSSL_cleanse(s, sizeof(*s));
  s->fd = -1;
  for (i = 0; i < 4; ++i)
    s->clients[i].fd = -1;
}
static int rpc_open(rpc_server *s, const config *c, const rnc_identity *id) {
  struct sockaddr_in addr;
  size_t i;
  int one = 1;
  memset(s, 0, sizeof(*s));
  s->fd = -1;
  for (i = 0; i < 4; ++i)
    s->clients[i].fd = -1;
  if (!c->share)
    return 1;
  if (c->rpc_key_size) {
    memcpy(s->key, c->rpc_key, c->rpc_key_size);
    s->key_size = c->rpc_key_size;
  } else {
    if (rnc_rpc_key(id, s->key) != RNC_OK)
      return 0;
    s->key_size = 32;
  }
  if (c->use_unix) {
    struct sockaddr_storage un;
    size_t len = rnc_host_abstract_address(c->instance_name, "/rpc", &un, sizeof(un));
    s->fd = len ? socket(AF_UNIX, SOCK_STREAM, 0) : -1;
    if (s->fd < 0)
      return 0;
    if (fcntl(s->fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(s->fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(s->fd, (struct sockaddr *)&un, (socklen_t)len) < 0 || listen(s->fd, 4) < 0) {
      rpc_stop(s);
      return 0;
    }
    s->started = monotonic_ms();
    return 1;
  }
  s->fd = socket(AF_INET, SOCK_STREAM, 0);
  if (s->fd < 0)
    return 0;
  (void)setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(c->control_port);
  if (fcntl(s->fd, F_SETFD, FD_CLOEXEC) < 0 ||
      fcntl(s->fd, F_SETFL, O_NONBLOCK) < 0 ||
      bind(s->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(s->fd, 4) < 0) {
    rpc_stop(s);
    return 0;
  }
  s->started = monotonic_ms();
  return 1;
}
static void key_uint(rnc_rpc_writer *w, const char *key, uint64_t value) {
  (void)rnc_rpc_write_string(w, key);
  (void)rnc_rpc_write_uint(w, value);
}
static void key_bool(rnc_rpc_writer *w, const char *key, int value) {
  (void)rnc_rpc_write_string(w, key);
  (void)rnc_rpc_write_bool(w, value);
}
static void key_int(rnc_rpc_writer *w, const char *key, int64_t value) {
  (void)rnc_rpc_write_string(w, key);
  (void)rnc_rpc_write_int(w, value);
}
static void key_real(rnc_rpc_writer *w, const char *key, double value) {
  (void)rnc_rpc_write_string(w, key);
  (void)rnc_rpc_write_real(w, value);
}
static void key_string(rnc_rpc_writer *w, const char *key, const char *value) {
  (void)rnc_rpc_write_string(w, key);
  (void)rnc_rpc_write_string(w, value);
}
static void key_nil(rnc_rpc_writer *w, const char *key) {
  (void)rnc_rpc_write_string(w, key);
  (void)rnc_rpc_write_nil(w);
}
static const char *kind_name(const rnc_host_status *s) {
  if (s->local)
    return s->parent_id ? "LocalClientInterface" : "LocalServerInterface";
  switch (s->kind) {
  case RNC_HOST_TCP_LISTEN:
    return "TCPServerInterface";
  case RNC_HOST_TCP_CONNECT:
    return "TCPClientInterface";
  case RNC_HOST_UDP:
    return "UDPInterface";
  case RNC_HOST_AUTO:
    return s->parent_id ? "AutoInterfacePeer" : "AutoInterface";
  case RNC_HOST_SERIAL:
    return "SerialInterface";
  case RNC_HOST_KISS:
    return "KISSInterface";
  case RNC_HOST_RNODE:
    return "RNodeInterface";
  case RNC_HOST_PIPE:
    return "PipeInterface";
  case RNC_HOST_AX25:
    return "AX25KISSInterface";
  default:
    return "Interface";
  }
}
static size_t peer_count(rnc_host *h, uint32_t parent) {
  size_t i, count = 0;
  rnc_host_status s;
  for (i = 0; i < RNC_HOST_SLOTS; ++i)
    if (rnc_host_status_at(h, i, &s) == RNC_OK && s.parent_id == parent)
      ++count;
  return count;
}
/* Interface mode as the reference numbers it: FULL=1, ACCESS_POINT=3,
 * ROAMING=4, BOUNDARY=5, GATEWAY=6, and 7 for the internal shared-instance
 * interface. */
static unsigned mode_number(const rnc_host_status *s) {
  if (s->local)
    return 7u;
  switch (s->mode) {
  case RNC_MODE_ACCESS_POINT:
    return 3u;
  case RNC_MODE_ROAMING:
    return 4u;
  case RNC_MODE_BOUNDARY:
    return 5u;
  case RNC_MODE_GATEWAY:
    return 6u;
  case RNC_MODE_INTERNAL:
    return 7u;
  default:
    return 1u;
  }
}
/* Rates are taken between two statistics requests at least a second apart (the reference refreshes its own once a
 * second), per interface, in a small table; a request in between repeats the figures of the last sample. */
typedef struct rate_sample {
  uint32_t id;
  uint64_t at, rxb, txb, arxb, atxb, prxb, ptxb, arxc, atxc, prxc, ptxc, frxb;
  double rxs, txs, arxs, atxs, prxs, ptxs, arxf, atxf, prxf, ptxf, frxs;
} rate_sample;
static rate_sample rate_samples[256];
static const rate_sample *rate_update(const rnc_host_status *s) {
  size_t i, free_slot = sizeof(rate_samples) / sizeof(*rate_samples);
  uint64_t now = monotonic_ms();
  rate_sample *r = NULL;
  for (i = 0; i < sizeof(rate_samples) / sizeof(*rate_samples); ++i) {
    if (rate_samples[i].id == s->interface_id) {
      r = &rate_samples[i];
      break;
    }
    if (!rate_samples[i].id && free_slot == sizeof(rate_samples) / sizeof(*rate_samples))
      free_slot = i;
  }
  if (!r) {
    if (free_slot == sizeof(rate_samples) / sizeof(*rate_samples))
      free_slot = (size_t)(s->interface_id % (sizeof(rate_samples) / sizeof(*rate_samples))); /* full: reuse a slot */
    r = &rate_samples[free_slot];
    memset(r, 0, sizeof(*r));
    r->id = s->interface_id;
    r->at = now;
  } else if (now > r->at && now - r->at >= 1000u) {
    double dt = (double)(now - r->at) / 1000.0;
    r->rxs = (double)(s->rx_bytes - r->rxb) * 8.0 / dt;
    r->frxs = (double)(s->filtered_bytes - r->frxb) * 8.0 / dt;
    r->frxb = s->filtered_bytes;
    r->txs = (double)(s->tx_bytes - r->txb) * 8.0 / dt;
    r->arxs = (double)(s->rx_announce_bytes - r->arxb) * 8.0 / dt;
    r->atxs = (double)(s->tx_announce_bytes - r->atxb) * 8.0 / dt;
    r->prxs = (double)(s->rx_path_request_bytes - r->prxb) * 8.0 / dt;
    r->ptxs = (double)(s->tx_path_request_bytes - r->ptxb) * 8.0 / dt;
    r->arxf = (double)(s->rx_announces - r->arxc) / dt;
    r->atxf = (double)(s->tx_announces - r->atxc) / dt;
    r->prxf = (double)(s->rx_path_requests - r->prxc) / dt;
    r->ptxf = (double)(s->tx_path_requests - r->ptxc) / dt;
    r->at = now;
    r->rxb = s->rx_bytes;
    r->txb = s->tx_bytes;
    r->arxb = s->rx_announce_bytes;
    r->atxb = s->tx_announce_bytes;
    r->prxb = s->rx_path_request_bytes;
    r->ptxb = s->tx_path_request_bytes;
    r->arxc = s->rx_announces;
    r->atxc = s->tx_announces;
    r->prxc = s->rx_path_requests;
    r->ptxc = s->tx_path_requests;
    return r;
  }
  if (r->at == now && !r->rxb && !r->txb) { /* first sight: the baseline */
    r->frxb = s->filtered_bytes;
    r->rxb = s->rx_bytes;
    r->txb = s->tx_bytes;
    r->arxb = s->rx_announce_bytes;
    r->atxb = s->tx_announce_bytes;
    r->prxb = s->rx_path_request_bytes;
    r->ptxb = s->tx_path_request_bytes;
    r->arxc = s->rx_announces;
    r->atxc = s->tx_announces;
    r->prxc = s->rx_path_requests;
    r->ptxc = s->tx_path_requests;
  }
  return r;
}
/* What an RNode says about itself, under the reference's names and as Reticulum.get_interface_stats gives them:
 * always there for an RNode (None until reported), except the battery's state and the last interference. */
static size_t radio_pairs(const rnc_host_status *s) {
  if (s->kind != RNC_HOST_RNODE)
    return 0;
  return 9u + (s->battery_state ? 1u : 0u) + (s->has_last_interference ? 2u : 0u);
}
static void write_radio(rnc_rpc_writer *w, const rnc_host_status *s) {
  static const char *states[] = {"unknown", "discharging", "charging", "charged"};
  if (s->kind != RNC_HOST_RNODE)
    return;
  if (s->has_signal)
    key_real(w, "signal_quality", (double)s->quality);
  else
    key_nil(w, "signal_quality");
  key_real(w, "airtime_short", s->airtime_short);
  key_real(w, "airtime_long", s->airtime_long);
  key_real(w, "channel_load_short", s->channel_load_short);
  key_real(w, "channel_load_long", s->channel_load_long);
  if (s->has_noise_floor)
    key_int(w, "noise_floor", s->noise_floor);
  else
    key_nil(w, "noise_floor");
  if (s->has_interference)
    key_int(w, "interference", s->interference);
  else
    key_nil(w, "interference");
  if (s->has_last_interference) {
    key_real(w, "interference_last_ts", (double)s->last_interference_time);
    key_int(w, "interference_last_dbm", s->last_interference);
  }
  if (s->has_temperature)
    key_int(w, "cpu_temp", s->temperature);
  else
    key_nil(w, "cpu_temp");
  if (s->battery_state)
    key_string(w, "battery_state", states[s->battery_state & 3u]);
  key_uint(w, "battery_percent", s->battery_percent);
}
/* The reference's I2P keys: the interface says whether it can be reached and where, each stream its tunnel state. */
static size_t i2p_pairs(const rnc_host_status *s) {
  return (s->kind == RNC_HOST_I2P ? 2u : 0u) + (s->i2p_tunnel_state ? 1u : 0u);
}
static void write_i2p(rnc_rpc_writer *w, const rnc_host_status *s) {
  static const char *states[] = {"Creating Tunnel", "Tunnel Active", "Tunnel Unresponsive"};
  if (s->kind == RNC_HOST_I2P) {
    char name[sizeof(s->i2p_b32) + 8];
    key_bool(w, "i2p_connectable", s->i2p_connectable);
    if (s->i2p_connectable && s->i2p_b32[0]) {
      (void)snprintf(name, sizeof(name), "%s.b32.i2p", s->i2p_b32);
      key_string(w, "i2p_b32", name);
    } else
      key_nil(w, "i2p_b32");
  }
  if (s->i2p_tunnel_state)
    key_string(w, "tunnelstate", states[(s->i2p_tunnel_state - 1u) % 3u]);
}
/* Streams from outside that are up: the reference's client count of an I2P interface. */
static size_t i2p_endpoints(rnc_host *h, uint32_t parent) {
  size_t i, count = 0;
  rnc_host_status s;
  for (i = 0; i < RNC_HOST_SLOTS; ++i)
    if (rnc_host_status_at(h, i, &s) == RNC_OK && s.parent_id == parent && s.i2p_accepted && s.online)
      ++count;
  return count;
}
/* The reference's keys for a radio's settings as it reports them (nil until it has). */
static size_t setting_pairs(const rnc_host_status *s) { return s->kind == RNC_HOST_RNODE ? 5u : 0u; }
static void write_settings(rnc_rpc_writer *w, const rnc_host_status *s) {
  static const char *keys[] = {"frequency", "bandwidth", "txpower", "sf", "cr"};
  const int64_t values[] = {(int64_t)s->reported_frequency, (int64_t)s->reported_bandwidth, s->reported_tx_power,
                            (int64_t)s->reported_spreading_factor, (int64_t)s->reported_coding_rate};
  size_t i;
  if (s->kind != RNC_HOST_RNODE)
    return;
  for (i = 0; i < 5; ++i)
    if (s->reported_settings & (1u << i))
      key_int(w, keys[i], values[i]);
    else
      key_nil(w, keys[i]);
}
/* A Weave switch's keys, and its endpoints'. Ids are written as the reference writes them, "aa:bb:cc:dd". */
static size_t weave_pairs(const rnc_host_status *s) {
  return s->kind != RNC_HOST_WEAVE ? 0u : s->parent_id ? 1u : 4u;
}
static void key_hex_colons(rnc_rpc_writer *w, const char *key, const uint8_t *data, size_t size, int has) {
  char text[3 * 8];
  size_t i;
  if (!has) {
    key_nil(w, key);
    return;
  }
  for (i = 0; i < size && i < 8; ++i)
    (void)snprintf(text + 3 * i, sizeof(text) - 3 * i, "%02x%s", data[i], i + 1 < size ? ":" : "");
  key_string(w, key, text);
}
static void write_weave(rnc_rpc_writer *w, const rnc_host_status *s) {
  if (s->kind != RNC_HOST_WEAVE)
    return;
  if (s->parent_id) {
    key_hex_colons(w, "via_switch_id", s->weave_via, 4, s->has_weave_via);
    return;
  }
  key_uint(w, "cpu_load", s->weave_cpu_load);
  key_real(w, "mem_load", s->weave_memory_load);
  key_hex_colons(w, "switch_id", s->weave_switch_id, 4, s->has_weave_switch_id);
  key_hex_colons(w, "endpoint_id", s->weave_endpoint_id, 8, s->has_weave_endpoint_id);
}
static void interface_stats(rnc_rpc_writer *w, rnc_host *h, const rnc_node *node,
                            const rnc_host_status *s) {
  uint64_t filtered = 0;
  const rate_sample *rate = rate_update(s);
  static const char *zeros[] = {"txdrb", "packet_filter_hits"};
  static const char *nils[] = {"burst_count", "pr_burst_count"}; /* the reference reports none either */
  size_t i;
  rnc_tunnel_peer peer;
  rnc_node_ingress_state ingress;
  uint64_t now = monotonic_ms();
  int listener = s->kind == RNC_HOST_TCP_LISTEN;
  if (rnc_node_interface_ingress(node, s->interface_id, &ingress) != RNC_OK)
    memset(&ingress, 0, sizeof(ingress));
  (void)rnc_node_interface_filtered(node, s->interface_id, &filtered);
  if (rnc_node_interface_tunnel_peer(node, s->interface_id, &peer) != RNC_OK)
    memset(&peer, 0, sizeof(peer));
  (void)rnc_rpc_write_map(w, 25u + 14u + sizeof(zeros) / sizeof(*zeros) +
                                 sizeof(nils) / sizeof(*nils) + 4u + 3u + 2u + 1u + 7u + 4u + 5u + 1u + (listener ? 2u : 0u) +
                                 radio_pairs(s) + i2p_pairs(s) + setting_pairs(s) + weave_pairs(s));
  key_string(w, "name", s->name);
  key_string(w, "short_name", s->name);
  key_string(w, "type", kind_name(s));
  (void)rnc_rpc_write_string(w, "hash");
  (void)rnc_rpc_write_bin(w, s->hash, 32);
  key_bool(w, "status",
           s->online && (s->kind != RNC_HOST_RNODE || s->radio_ready));
  key_uint(w, "mode", mode_number(s));
  key_uint(w, "bitrate", s->bitrate);
  key_uint(w, "mtu", s->mtu);
  if (s->kind == RNC_HOST_TCP_LISTEN)
    key_uint(w, "clients", peer_count(h, s->interface_id));
  else if (s->kind == RNC_HOST_I2P && s->i2p_connectable)
    key_uint(w, "clients", i2p_endpoints(h, s->interface_id));
  else
    key_nil(w, "clients");
  if (s->kind == RNC_HOST_AUTO && !s->parent_id)
    key_uint(w, "peers", peer_count(h, s->interface_id));
  else
    key_nil(w, "peers");
  key_uint(w, "rxb", s->rx_bytes);
  key_uint(w, "txb", s->tx_bytes);
  key_uint(w, "arxb", s->rx_announce_bytes);
  key_uint(w, "atxb", s->tx_announce_bytes);
  key_uint(w, "arxc", s->rx_announces);
  key_uint(w, "atxc", s->tx_announces);
  key_uint(w, "txdrp", s->dropped_packets);
  key_uint(w, "txbuffered", s->queued_frames);
  key_uint(w, "held_announces", ingress.held_announces);
  key_uint(w, "announce_queue", s->queued_announces);
  if (listener) {
    char ip[64];
    size_t count = 0, k;
    while (count < s->blocked_ips && rnc_host_blocked_ip(h, s->interface_id, count, ip, sizeof(ip)) == RNC_OK)
      ++count;
    key_uint(w, "blocked_ips", count);
    (void)rnc_rpc_write_string(w, "blocked_ip_list");
    (void)rnc_rpc_write_array(w, count);
    for (k = 0; k < count; ++k)
      (void)rnc_rpc_write_string(w, rnc_host_blocked_ip(h, s->interface_id, k, ip, sizeof(ip)) == RNC_OK ? ip : "");
  }
  if (s->announce_rate_target) {
    key_uint(w, "announce_rate_target", s->announce_rate_target);
    key_uint(w, "announce_rate_grace", s->announce_rate_grace);
    key_uint(w, "announce_rate_penalty", s->announce_rate_penalty);
  } else {
    key_nil(w, "announce_rate_target");
    key_nil(w, "announce_rate_grace");
    key_nil(w, "announce_rate_penalty");
  }
  if (ingress.burst_active)
    key_real(w, "burst_activated", (double)time(NULL) - (double)(now - ingress.burst_since_ms) / 1000.0);
  else
    key_nil(w, "burst_activated");
  if (ingress.pr_burst_active)
    key_real(w, "pr_burst_activated", (double)time(NULL) - (double)(now - ingress.pr_burst_since_ms) / 1000.0);
  else
    key_nil(w, "pr_burst_activated");
  key_uint(w, "afrxc", filtered); /* announces discarded */
  key_uint(w, "frxb", s->filtered_bytes);
  key_uint(w, "ftxb", 0); /* nothing is filtered on the way out */
  key_real(w, "frxs", rate->frxs);
  key_real(w, "ftxs", 0);
  key_uint(w, "protocol_violations", s->protocol_violations);
  key_uint(w, "ifac_violations", s->ifac_violations);
  (void)rnc_rpc_write_string(w, "ifac_signature");
  if (s->ifac_size)
    (void)rnc_rpc_write_bin(w, s->ifac_signature, 64);
  else
    (void)rnc_rpc_write_nil(w);
  if (s->ifac_size)
    key_uint(w, "ifac_size", s->ifac_size);
  else
    key_nil(w, "ifac_size");
  key_nil(w, "ifac_netname");
  key_real(w, "rxs", rate->rxs);
  key_real(w, "txs", rate->txs);
  key_real(w, "arxs", rate->arxs);
  key_real(w, "atxs", rate->atxs);
  key_real(w, "prxs", rate->prxs);
  key_real(w, "ptxs", rate->ptxs);
  key_real(w, "incoming_announce_frequency", rate->arxf);
  key_real(w, "outgoing_announce_frequency", rate->atxf);
  key_real(w, "incoming_pr_frequency", rate->prxf);
  key_real(w, "outgoing_pr_frequency", rate->ptxf);
  key_uint(w, "prxc", s->rx_path_requests);
  key_uint(w, "ptxc", s->tx_path_requests);
  key_uint(w, "prxb", s->rx_path_request_bytes);
  key_uint(w, "ptxb", s->tx_path_request_bytes);
  for (i = 0; i < sizeof(zeros) / sizeof(*zeros); ++i)
    key_uint(w, zeros[i], 0);
  for (i = 0; i < sizeof(nils) / sizeof(*nils); ++i)
    key_nil(w, nils[i]);
  /* RNode signal figures of the last frame, nil on other interfaces */
  if (s->has_signal) {
    key_int(w, "rssi", s->rssi);
    key_real(w, "snr", (double)s->snr);
    key_real(w, "q", (double)s->quality);
  } else {
    key_nil(w, "rssi");
    key_nil(w, "snr");
    key_nil(w, "q");
  }
  write_radio(w, s);
  write_i2p(w, s);
  write_settings(w, s);
  write_weave(w, s);
  key_bool(w, "txstalled", s->tx_stalled);
  /* this daemon's own: reading from the peer held back by ingress control, and how often that has happened */
  key_bool(w, "ingress_gated", s->ingress_gated);
  key_uint(w, "ingress_throttles", s->ingress_throttles);
  key_bool(w, "burst_active", ingress.burst_active);
  key_bool(w, "pr_burst_active", ingress.pr_burst_active);
  key_int(w, "gravity", s->gravity);
  key_bool(w, "announces_to_internal", s->announces_to_internal);
  /* what tunnel synthesis said about the other end, under the reference's names */
  (void)rnc_rpc_write_string(w, "tunnel_id");
  if (peer.has_tunnel)
    (void)rnc_rpc_write_bin(w, peer.tunnel_id, 32);
  else
    (void)rnc_rpc_write_nil(w);
  (void)rnc_rpc_write_string(w, "remote_transport_id");
  if (peer.has_identity)
    (void)rnc_rpc_write_bin(w, peer.identity_hash, 16);
  else
    (void)rnc_rpc_write_nil(w);
  if (peer.has_info) {
    unsigned parts[8], count = 0, k;
    const char *v = peer.version;
    while (count < 8 && *v >= '0' && *v <= '9') { /* the reference's version_tuple */
      char *end;
      parts[count++] = (unsigned)strtoul(v, &end, 10);
      v = strchr(end, '.');
      if (!v)
        break;
      ++v;
    }
    key_string(w, "rem_impl", peer.implementation);
    (void)rnc_rpc_write_string(w, "rem_vers");
    (void)rnc_rpc_write_array(w, count);
    for (k = 0; k < count; ++k)
      (void)rnc_rpc_write_uint(w, parts[k]);
    key_bool(w, "rem_is_tn", peer.transport);
    key_real(w, "rem_dst_cost", peer.destination_cost);
    key_real(w, "rem_pr_cost", peer.pr_cost);
  } else {
    key_nil(w, "rem_impl");
    key_nil(w, "rem_vers");
    key_nil(w, "rem_is_tn");
    key_nil(w, "rem_dst_cost");
    key_nil(w, "rem_pr_cost");
  }
}
/* The rates of the running totals, over at least the last second. */
typedef struct total_rates {
  uint64_t at;
  rnc_host_totals last;
  double rxs, txs, frxs, lrxs, ltxs, rxpps, txpps;
} total_rates;
static const total_rates *total_rate_update(const rnc_host_totals *t) {
  static total_rates r;
  uint64_t now = monotonic_ms();
  if (r.at && now - r.at < 1000u)
    return &r;
  if (r.at) {
    double dt = (double)(now - r.at) / 1000.0;
    r.rxs = (double)(t->rx_bytes - r.last.rx_bytes) * 8.0 / dt;
    r.txs = (double)(t->tx_bytes - r.last.tx_bytes) * 8.0 / dt;
    r.frxs = (double)(t->filtered_bytes - r.last.filtered_bytes) * 8.0 / dt;
    r.lrxs = (double)(t->link_rx_bytes - r.last.link_rx_bytes) * 8.0 / dt;
    r.ltxs = (double)(t->link_tx_bytes - r.last.link_tx_bytes) * 8.0 / dt;
    r.rxpps = (double)(t->rx_packets - r.last.rx_packets) / dt;
    r.txpps = (double)(t->tx_packets - r.last.tx_packets) / dt;
  }
  r.at = now;
  r.last = *t;
  return &r;
}
static void all_stats(rnc_rpc_writer *w, rnc_host *h, const rnc_node *node, const config *c,
                      const rnc_identity *id, uint64_t uptime) {
  static const char *zeros[] = {
      "rxqt",
      "rxqd",       "rxqa",       "rxqp",       "rxqil",      "rxqtd",
      "rxqdd",      "rxqad",      "rxqpd",      "rxqild",     "tqpressure",
      "dqpressure", "aqpressure", "pqpressure", "ilqpressure"};
  size_t i, count = 0;
  uint64_t arxb = 0, atxb = 0, prxb = 0, ptxb = 0;
  double arxs = 0, atxs = 0, prxs = 0, ptxs = 0, arxf = 0, atxf = 0, prxf = 0, ptxf = 0;
  rnc_host_status s;
  rnc_host_totals totals = {0};
  const total_rates *rates;
  for (i = 0; i < RNC_HOST_SLOTS; ++i)
    if (rnc_host_status_at(h, i, &s) == RNC_OK) {
      ++count;
      arxb += s.rx_announce_bytes;
      atxb += s.tx_announce_bytes;
      prxb += s.rx_path_request_bytes;
      ptxb += s.tx_path_request_bytes;
    }
  (void)rnc_host_get_totals(h, &totals);
  rates = total_rate_update(&totals);
  (void)rnc_rpc_write_map(w, 7u + 22u + sizeof(zeros) / sizeof(*zeros) +
                                 (c->transport ? 4u : 0u));
  (void)rnc_rpc_write_string(w, "interfaces");
  (void)rnc_rpc_write_array(w, count);
  for (i = 0; i < RNC_HOST_SLOTS; ++i)
    if (rnc_host_status_at(h, i, &s) == RNC_OK) {
      const rate_sample *r;
      interface_stats(w, h, node, &s);
      r = rate_update(&s);
      arxs += r->arxs;
      atxs += r->atxs;
      prxs += r->prxs;
      ptxs += r->ptxs;
      if (!s.local) {
        arxf += r->arxf;
        atxf += r->atxf;
        prxf += r->prxf;
        ptxf += r->ptxf;
      }
    }
  key_uint(w, "rxb", totals.rx_bytes);
  key_uint(w, "txb", totals.tx_bytes);
  key_real(w, "rxs", rates->rxs);
  key_real(w, "txs", rates->txs);
  key_uint(w, "frxb", totals.filtered_bytes);
  key_uint(w, "ftxb", 0);
  key_real(w, "frxs", rates->frxs);
  key_real(w, "ftxs", 0);
  key_uint(w, "lrxb", totals.link_rx_bytes);
  key_uint(w, "ltxb", totals.link_tx_bytes);
  key_real(w, "lrxs", rates->lrxs);
  key_real(w, "ltxs", rates->ltxs);
  key_uint(w, "prxb", prxb);
  key_uint(w, "ptxb", ptxb);
  key_real(w, "arxs", arxs);
  key_real(w, "atxs", atxs);
  key_real(w, "prxs", prxs);
  key_real(w, "ptxs", ptxs);
  key_real(w, "arxf", arxf);
  key_real(w, "atxf", atxf);
  key_real(w, "prxf", prxf);
  key_real(w, "ptxf", ptxf);
  key_uint(w, "rxpps", (uint64_t)(rates->rxpps + 0.5));
  key_uint(w, "txpps", (uint64_t)(rates->txpps + 0.5));
  key_uint(w, "arxb", arxb);
  key_uint(w, "atxb", atxb);
  key_nil(w, "rss");
  key_nil(w, "txq");
  for (i = 0; i < sizeof(zeros) / sizeof(*zeros); ++i)
    key_uint(w, zeros[i], 0);
  if (c->transport) {
    (void)rnc_rpc_write_string(w, "transport_id");
    (void)rnc_rpc_write_bin(w, id->hash, 16);
    if (network_identity_hash()) {
      (void)rnc_rpc_write_string(w, "network_id");
      (void)rnc_rpc_write_bin(w, network_identity_hash(), 16);
    } else
      key_nil(w, "network_id");
    key_real(w, "transport_uptime", (double)uptime / 1000.0);
    if (probe_responder_hash()) {
      (void)rnc_rpc_write_string(w, "probe_responder");
      (void)rnc_rpc_write_bin(w, probe_responder_hash(), 16);
    } else
      key_nil(w, "probe_responder");
  }
}
static uint32_t lowest_bitrate(rnc_host *h) {
  size_t i;
  uint32_t lowest = 0;
  rnc_host_status s;
  for (i = 0; i < RNC_HOST_SLOTS; ++i)
    if (rnc_host_status_at(h, i, &s) == RNC_OK && s.online && !s.local &&
        s.bitrate && (!lowest || s.bitrate < lowest))
      lowest = s.bitrate;
  return lowest;
}
/* Path table as the reference reports it: a list of dicts, optionally limited
 * by hop count and destination. */
static void write_path_table(rnc_rpc_writer *w, rnc_host *h, rnc_node *node,
                             int has_max_hops, uint32_t max_hops,
                             const uint8_t *only, uint64_t now) {
  rnc_route route;
  rnc_host_status s;
  size_t i, count = 0;
  for (i = 0; rnc_node_route_at(node, i, now, &route) == RNC_OK; ++i)
    if ((!has_max_hops || route.hops <= max_hops) &&
        (!only || !memcmp(only, route.destination, 16)))
      ++count;
  (void)rnc_rpc_write_array(w, count);
  for (i = 0; rnc_node_route_at(node, i, now, &route) == RNC_OK; ++i)
    if ((!has_max_hops || route.hops <= max_hops) &&
        (!only || !memcmp(only, route.destination, 16))) {
      /* RNS 1.6 adds the path state, the last use, the announced destination value and link request
       * cost to every entry (Reticulum.get_path_table); rnpath reads them. */
      (void)rnc_rpc_write_map(w, 10);
      (void)rnc_rpc_write_string(w, "hash");
      (void)rnc_rpc_write_bin(w, route.destination, 16);
      key_real(w, "timestamp", (double)route.announced_at);
      (void)rnc_rpc_write_string(w, "via");
      (void)rnc_rpc_write_bin(w, route.next_hop, 16);
      key_uint(w, "hops", route.hops);
      key_real(w, "expires",
               (double)time(NULL) + (double)(route.expires_ms - now) / 1000.0);
      if (rnc_host_get_status(h, route.interface_id, &s) == RNC_OK)
        key_string(w, "interface", s.name);
      else
        key_string(w, "interface", "unknown");
      key_uint(w, "state", 0); /* Transport.STATE_UNKNOWN: no responsiveness tracking */
      key_real(w, "used", 0.0);
      key_nil(w, "value");
      key_nil(w, "lr_cost");
    }
}
/* Announce rate table as Reticulum.get_rate_table reports it: a list of dicts with the
 * destination hash, the time of the last counted announce, the violation count, the end of
 * any block and the recent announce times. The node keeps monotonic milliseconds; these are
 * shown as wall time. A block that never happened is 0, as in the reference. */
static void write_rate_table(rnc_rpc_writer *w, rnc_node *node, uint64_t now, const uint8_t *only) {
  rnc_rate_entry e;
  size_t i, k, count = 0, entries = 0;
  double unix_now = (double)time(NULL);
  /* `only` (a destination hash, or NULL for all) keeps one destination's entry */
  while (rnc_node_rate_at(node, entries, &e) == RNC_OK) {
    ++entries;
    count += !only || !memcmp(e.destination, only, 16);
  }
  (void)rnc_rpc_write_array(w, count);
  for (i = 0; i < entries && rnc_node_rate_at(node, i, &e) == RNC_OK; ++i) {
    if (only && memcmp(e.destination, only, 16))
      continue;
    (void)rnc_rpc_write_map(w, 5);
    (void)rnc_rpc_write_string(w, "hash");
    (void)rnc_rpc_write_bin(w, e.destination, 16);
    key_real(w, "last", unix_now + ((double)e.last_ms - (double)now) / 1000.0);
    key_uint(w, "rate_violations", e.violations);
    if (e.blocked_until_ms)
      key_real(w, "blocked_until", unix_now + ((double)e.blocked_until_ms - (double)now) / 1000.0);
    else
      key_uint(w, "blocked_until", 0);
    (void)rnc_rpc_write_string(w, "timestamps");
    (void)rnc_rpc_write_array(w, e.timestamp_count);
    for (k = 0; k < e.timestamp_count; ++k)
      (void)rnc_rpc_write_real(w, unix_now + ((double)e.timestamps_ms[k] - (double)now) / 1000.0);
  }
}
/* destination hash -> the reference's known destination entry [heard, packet hash, public key, app data, last used,
 * stamp, stamp value, link request cost], as Reticulum.get_known_destinations. Packet hashes and stamps are not
 * kept here and are None. The reply has to fit one RPC message, so application data is left out of entries once it
 * would crowd out later ones. */
#define KNOWN_ENTRY_MAX 112u /* an entry without application data */
static void write_known(rnc_rpc_writer *w, rnc_node *node, uint64_t now, size_t capacity) {
  rnc_announce a;
  uint64_t heard;
  double cost, unix_now = (double)time(NULL);
  size_t i, count = 0, used = 8;
  while (count < (capacity - 8) / KNOWN_ENTRY_MAX && rnc_node_known_at(node, count, &a, &heard, &cost) == RNC_OK)
    ++count;
  (void)rnc_rpc_write_map(w, count);
  for (i = 0; i < count && rnc_node_known_at(node, i, &a, &heard, &cost) == RNC_OK; ++i) {
    const int app = a.app_size && used + (count - i) * KNOWN_ENTRY_MAX + a.app_size + 3 <= capacity;
    used += KNOWN_ENTRY_MAX + (app ? a.app_size + 3 : 0);
    (void)rnc_rpc_write_bin(w, a.destination, 16);
    (void)rnc_rpc_write_array(w, 8);
    (void)rnc_rpc_write_real(w, unix_now + ((double)heard - (double)now) / 1000.0);
    (void)rnc_rpc_write_nil(w);
    (void)rnc_rpc_write_bin(w, a.identity.public_key, 64);
    if (app)
      (void)rnc_rpc_write_bin(w, a.app_data, a.app_size);
    else
      (void)rnc_rpc_write_nil(w);
    (void)rnc_rpc_write_uint(w, 0);
    (void)rnc_rpc_write_nil(w);
    (void)rnc_rpc_write_uint(w, 0);
    if (cost >= 0)
      (void)rnc_rpc_write_uint(w, (uint64_t)cost);
    else
      (void)rnc_rpc_write_nil(w);
  }
}
/* identity hash -> {source, until, reason}, as Transport.blackholed_identities */
static void write_blackhole_list(rnc_rpc_writer *w, rnc_node *node) {
  rnc_blackhole_entry e;
  size_t i;
  uint64_t unix_now = (uint64_t)time(NULL);
  for (i = 0; rnc_node_blackhole_at(node, i, unix_now, &e) == RNC_OK; ++i) {
  }
  (void)rnc_rpc_write_map(w, i);
  for (i = 0; rnc_node_blackhole_at(node, i, unix_now, &e) == RNC_OK; ++i) {
    (void)rnc_rpc_write_bin(w, e.identity, 16);
    (void)rnc_rpc_write_map(w, 3);
    (void)rnc_rpc_write_string(w, "source");
    (void)rnc_rpc_write_bin(w, e.source, 16);
    (void)rnc_rpc_write_string(w, "until");
    if (e.until)
      (void)rnc_rpc_write_uint(w, e.until);
    else
      (void)rnc_rpc_write_nil(w);
    (void)rnc_rpc_write_string(w, "reason");
    if (e.reason[0])
      (void)rnc_rpc_write_string(w, e.reason);
    else
      (void)rnc_rpc_write_nil(w);
  }
}
static int rpc_response(uint8_t *out, size_t capacity, size_t *written,
                        const uint8_t *query, size_t query_size, rnc_host *h,
                        rnc_node *node, const config *c, const rnc_identity *id,
                        uint64_t uptime, uint64_t now) {
  rnc_rpc_query q;
  rnc_rpc_writer w;
  rnc_route route;
  rnc_host_status s;
  uint32_t bitrate = 0;
  rnc_rpc_writer_init(&w, out, capacity);
  {
    /* blackhole_identity / unblackhole_identity return True, None (no change)
     * or False, like Transport does */
    rnc_rpc_command command;
    if (rnc_rpc_decode_command(query, query_size, &command) == RNC_OK) {
      rnc_result r;
      /* drop_path answers True or False, drop_all_via the count, drop_announce_queues None */
      if (command.type == RNC_RPC_DROP_PATH)
        (void)rnc_rpc_write_bool(&w, rnc_node_drop_path(node, command.identity) == RNC_OK);
      else if (command.type == RNC_RPC_DROP_ALL_VIA)
        (void)rnc_rpc_write_uint(&w, rnc_node_drop_via(node, command.identity));
      else if (command.type == RNC_RPC_DROP_ANNOUNCE_QUEUES) {
        (void)rnc_node_drop_announce_queues(node);
        (void)rnc_rpc_write_nil(&w);
      }
      if (command.type >= RNC_RPC_DROP_PATH)
        return rnc_rpc_writer_finish(&w, written) == RNC_OK;
      r =
          command.type == RNC_RPC_BLACKHOLE_IDENTITY
              ? rnc_node_blackhole(node, command.identity, command.until,
                                   command.reason, (uint64_t)time(NULL))
              : rnc_node_unblackhole(node, command.identity);
      if (r == RNC_OK) {
        (void)blackhole_save(node);
        (void)rnc_rpc_write_bool(&w, 1);
      } else if (r == RNC_STATE)
        (void)rnc_rpc_write_nil(&w);
      else
        (void)rnc_rpc_write_bool(&w, 0);
      return rnc_rpc_writer_finish(&w, written) == RNC_OK;
    }
  }
  if (rnc_rpc_decode_query(query, query_size, &q) != RNC_OK) {
    (void)rnc_rpc_write_nil(&w);
    return rnc_rpc_writer_finish(&w, written) == RNC_OK;
  }
  switch (q.type) {
  case RNC_RPC_INTERFACE_STATS:
    all_stats(&w, h, node, c, id, uptime);
    break;
  case RNC_RPC_PATH_TABLE:
    write_path_table(&w, h, node, q.has_max_hops, q.max_hops, NULL, now);
    break;
  case RNC_RPC_LINK_COUNT:
    (void)rnc_rpc_write_uint(&w, rnc_node_link_count(node, 0));
    break;
  case RNC_RPC_ACTIVE_LINK_COUNT:
    (void)rnc_rpc_write_uint(&w, rnc_node_link_count(node, 1));
    break;
  case RNC_RPC_NEXT_HOP:
    if (rnc_node_lookup(node, q.destination_hash, now, &route) == RNC_OK)
      (void)rnc_rpc_write_bin(&w, route.next_hop, 16);
    else
      (void)rnc_rpc_write_nil(&w);
    break;
  case RNC_RPC_NEXT_HOP_IF_NAME:
    if (rnc_node_lookup(node, q.destination_hash, now, &route) == RNC_OK &&
        rnc_host_get_status(h, route.interface_id, &s) == RNC_OK)
      (void)rnc_rpc_write_string(&w, s.name);
    else
      (void)rnc_rpc_write_nil(&w);
    break;
  case RNC_RPC_FIRST_HOP_TIMEOUT:
    if (rnc_node_lookup(node, q.destination_hash, now, &route) == RNC_OK &&
        rnc_host_get_status(h, route.interface_id, &s) == RNC_OK)
      bitrate = s.bitrate;
    (void)rnc_rpc_write_real(&w, 6.0 + (bitrate ? 4000.0 / bitrate : 0));
    break;
  case RNC_RPC_LOWEST_INTERFACE_BITRATE:
    (void)rnc_rpc_write_uint(&w, lowest_bitrate(h));
    break;
  case RNC_RPC_MEDIUM_PATH_TIMEOUT:
    bitrate = lowest_bitrate(h);
    (void)rnc_rpc_write_real(&w, bitrate ? 6.0 + 8000.0 / bitrate : 0);
    break;
  case RNC_RPC_RATE_TABLE:
    write_rate_table(&w, node, now, NULL);
    break;
  case RNC_RPC_KNOWN_DESTINATIONS:
    write_known(&w, node, now, capacity);
    break;
  case RNC_RPC_BLACKHOLED_IDENTITIES:
    write_blackhole_list(&w, node);
    break;
  case RNC_RPC_IS_BLACKHOLED:
    (void)rnc_rpc_write_bool(
        &w, rnc_node_is_blackholed(node, q.identity_hash, (uint64_t)time(NULL)));
    break;
  default:
    (void)rnc_rpc_write_nil(&w);
    break;
  }
  return rnc_rpc_writer_finish(&w, written) == RNC_OK;
}
static void rpc_drain(rpc_server *s, rpc_client *c, rnc_host *h, rnc_node *node,
                      const config *cfg, const rnc_identity *id, uint64_t now) {
  rnc_rpc_event event;
  while (!c->output_size && rnc_rpc_poll(c->engine, &event) == RNC_OK) {
    if (event.type == RNC_RPC_SEND) {
      memcpy(c->output, event.data, event.size);
      c->output_size = event.size;
      c->output_offset = 0;
    } else if (event.type == RNC_RPC_CLOSED)
      c->closing = 1;
    else if (event.type == RNC_RPC_MESSAGE) {
      uint8_t response[RNC_RPC_MESSAGE_MAX];
      size_t n;
      if (c->replied ||
          !rpc_response(response, sizeof(response), &n, event.data, event.size,
                        h, node, cfg, id, now - s->started, now) ||
          rnc_rpc_send(c->engine, response, n, now) != RNC_OK)
        c->closing = 1;
      else
        c->replied = 1;
    }
  }
}
static void rpc_step(rpc_server *s, rnc_host *h, rnc_node *node,
                     const config *cfg, const rnc_identity *id, uint64_t now) {
  size_t i;
  if (s->fd < 0)
    return;
  {
    /* keep the rates current whether or not anyone asks: one sample a second for every interface */
    static uint64_t last_sample;
    if (now - last_sample >= 1000u || !last_sample) {
      rnc_host_status status;
      last_sample = now;
      for (i = 0; i < RNC_HOST_SLOTS; ++i)
        if (rnc_host_status_at(h, i, &status) == RNC_OK)
          (void)rate_update(&status);
    }
  }
  for (i = 0; i < 4; ++i)
    if (s->clients[i].fd < 0) {
      int fd = accept(s->fd, NULL, NULL);
      if (fd >= 0) {
        rpc_client *c = &s->clients[i];
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
          close(fd);
          break;
        }
        memset(c, 0, sizeof(*c));
        c->fd = fd;
        c->engine = rnc_rpc_new(s->key, s->key_size, 1, secure_random, NULL,
                                RNC_RPC_MESSAGE_MAX);
        if (!c->engine || rnc_rpc_start(c->engine, now) != RNC_OK)
          rpc_close_client(c);
      }
      break;
    }
  for (i = 0; i < 4; ++i) {
    rpc_client *c = &s->clients[i];
    rnc_result r;
    size_t consumed;
    if (c->fd < 0)
      continue;
    if (c->output_size) {
      ssize_t n = write(c->fd, c->output + c->output_offset,
                        c->output_size - c->output_offset);
      if (n > 0)
        c->output_offset += (size_t)n;
      else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
               errno != EINTR) {
        rpc_close_client(c);
        continue;
      }
      if (c->output_offset == c->output_size)
        c->output_size = c->output_offset = 0;
    }
    if (!c->closing && !c->replied) {
      if (c->input_offset == c->input_size) {
        ssize_t n = read(c->fd, c->input, sizeof(c->input));
        if (n > 0) {
          c->input_size = (size_t)n;
          c->input_offset = 0;
        } else if (n == 0 || (n < 0 && errno != EAGAIN &&
                              errno != EWOULDBLOCK && errno != EINTR)) {
          rpc_close_client(c);
          continue;
        }
      }
      while (c->input_offset < c->input_size) {
        r = rnc_rpc_input(c->engine, c->input + c->input_offset,
                          c->input_size - c->input_offset, &consumed, now);
        c->input_offset += consumed;
        if (r != RNC_OK && r != RNC_AGAIN)
          c->closing = 1;
        rpc_drain(s, c, h, node, cfg, id, now);
        if (r == RNC_AGAIN || !consumed || c->closing)
          break;
      }
    }
    (void)rnc_rpc_tick(c->engine, now);
    rpc_drain(s, c, h, node, cfg, id, now);
    if ((c->replied || c->closing) && !c->output_size)
      rpc_close_client(c);
  }
}
#endif

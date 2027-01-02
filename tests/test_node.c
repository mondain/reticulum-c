#include <reticulum_c/rnc_link.h>
#include <reticulum_c/rnc_node.h>
#include <reticulum_c/rnc_security.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                  \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static uint32_t seed = 7;
static rnc_result rng(void *ctx, uint8_t *p, size_t n) {
  size_t i;
  (void)ctx;
  for (i = 0; i < n; i++) {
    seed = seed * 1664525u + 1013904223u;
    p[i] = (uint8_t)(seed >> 24);
  }
  return RNC_OK;
}
static rnc_identity identity(void) {
  rnc_identity id;
  CHECK(rnc_identity_generate(&id, rng, NULL) == RNC_OK);
  return id;
}
static void discard(rnc_node *n) {
  rnc_node_event e;
  while (rnc_node_poll(n, &e) == RNC_OK) {
  }
}
static rnc_packet sent(rnc_node *n, uint32_t iface) {
  rnc_node_event e;
  while (rnc_node_poll(n, &e) == RNC_OK)
    if (e.type == RNC_NODE_SEND && e.interface_id == iface)
      return e.packet;
  CHECK(0);
  return e.packet;
}
static void paths(void) {
  rnc_packet p;
  rnc_path_request q;
  static const uint8_t expected[16] = {0x6b, 0x9f, 0x66, 0x01, 0x4d, 0x98,
                                       0x53, 0xfa, 0xab, 0x22, 0x0f, 0xba,
                                       0x47, 0xd0, 0x27, 0x61};
  uint8_t dest[16] = {1}, tag[16] = {2}, tid[16] = {3};
  CHECK(rnc_path_request_create(dest, NULL, tag, 16, &p) == RNC_OK);
  CHECK(!memcmp(p.destination, expected, 16));
  CHECK(p.flags == 8 && p.data_size == 32 && memcmp(p.data, dest, 16) == 0);
  CHECK(rnc_path_request_decode(&p, &q) == RNC_OK && !q.has_transport &&
        q.tag_size == 16);
  CHECK(memcmp(q.tag, tag, 16) == 0);
  CHECK(rnc_path_request_create(dest, tid, tag, 16, &p) == RNC_OK &&
        p.data_size == 48);
  CHECK(rnc_path_request_decode(&p, &q) == RNC_OK && q.has_transport &&
        !memcmp(q.transport_id, tid, 16));
  p.data_size = 16;
  CHECK(rnc_path_request_decode(&p, &q) == RNC_PROTOCOL);
  CHECK(rnc_path_request_create(dest, NULL, tag, 0, &p) == RNC_INVALID);
}
static void routing(void) {
  rnc_identity ids[4];
  rnc_node *n[4];
  rnc_packet announce, p, q;
  rnc_route route;
  uint8_t name[10], dest[16], cipher[383];
  size_t size;
  unsigned i;
  for (i = 0; i < 4; i++) {
    ids[i] = identity();
    n[i] = rnc_node_new(&ids[i], i == 1 || i == 2, rng, NULL);
    CHECK(n[i]);
    CHECK(rnc_node_add_interface(n[i], 1, 1000000) == RNC_OK);
    if (i == 1 || i == 2)
      CHECK(rnc_node_add_interface(n[i], 2, 1000000) == RNC_OK);
  }
  CHECK(rnc_announce_create(&ids[3], "node.test", NULL, 0, 1000, rng, NULL,
                            &announce) == RNC_OK);
  CHECK(rnc_node_input(n[2], 2, &announce, 1000, 0) == RNC_OK);
  CHECK(rnc_node_lookup(n[2], announce.destination, 0, &route) == RNC_OK &&
        route.hops == 1 && route.interface_id == 2);
  CHECK(rnc_node_tick(n[2], 1000, 500) == RNC_OK);
  p = sent(n[2], 1);
  CHECK((p.flags & 0x50) == 0x50 && p.hops == 1 &&
        !memcmp(p.transport_id, ids[2].hash, 16));
  CHECK(rnc_node_input(n[1], 2, &p, 1000, 500) == RNC_OK);
  CHECK(rnc_node_tick(n[1], 1001, 1000) == RNC_OK);
  q = sent(n[1], 1);
  CHECK(rnc_node_input(n[0], 1, &q, 1001, 1000) == RNC_OK);
  CHECK(rnc_node_lookup(n[0], announce.destination, 1000, &route) == RNC_OK &&
        route.hops == 3 && !memcmp(route.next_hop, ids[1].hash, 16));
  for (i = 0; i < 4; i++)
    discard(n[i]);
  CHECK(rnc_destination_hash("node.test", &ids[3], name, dest) == RNC_OK);
  CHECK(rnc_identity_encrypt(&ids[3], "routed", 6, rng, NULL, cipher,
                             sizeof(cipher), &size) == RNC_OK);
  memset(&p, 0, sizeof(p));
  memcpy(p.destination, dest, 16);
  memcpy(p.data, cipher, size);
  p.data_size = size;
  CHECK(rnc_node_send(n[0], &p, 1001, 1100) == RNC_OK);
  p = sent(n[0], 1);
  CHECK(p.hops == 0 && !memcmp(p.transport_id, ids[1].hash, 16));
  CHECK(rnc_node_input(n[1], 1, &p, 1001, 1101) == RNC_OK);
  q = sent(n[1], 2);
  CHECK(q.hops == 1 && !memcmp(q.transport_id, ids[2].hash, 16));
  CHECK(rnc_node_input(n[2], 1, &q, 1001, 1102) == RNC_OK);
  p = sent(n[2], 2);
  CHECK(p.hops == 2 && !(p.flags & 0x50));
  /* A transport header addressed to a different router must never be forwarded.
   */
  q.transport_id[0] ^= 1;
  CHECK(rnc_node_input(n[2], 1, &q, 1001, 1103) == RNC_OK);
  discard(n[2]);
  /* Signature tampering must not replace the established path. */
  announce.data[84] ^= 1;
  CHECK(rnc_node_input(n[2], 2, &announce, 1002, 1200) == RNC_AUTH);
  CHECK(rnc_node_lookup(n[2], dest, 1200, &route) == RNC_OK && route.hops == 1);
  CHECK(rnc_node_remove_interface(n[2], 2) == RNC_OK);
  CHECK(rnc_node_lookup(n[2], dest, 1200, &route) == RNC_AGAIN);
  for (i = 0; i < 4; i++) {
    rnc_node_free(n[i]);
    rnc_identity_clear(&ids[i]);
  }
}
/* Which input is discarded traffic (rnstatus -F) and which is link traffic (rnstatus -l). */
static void input_class(void) {
  rnc_identity src = identity(), bad = identity(), self = identity();
  rnc_node *n = rnc_node_new(&self, 0, rng, NULL), *router = rnc_node_new(&self, 1, rng, NULL);
  rnc_packet first, older, newer, response, blocked, request, data;
  uint8_t tag[16] = {9};
  uint64_t discarded = 0;
  CHECK(n && router);
  CHECK(rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(rnc_announce_create(&src, "class.test", NULL, 0, 900, rng, NULL, &older) == RNC_OK);
  CHECK(rnc_announce_create(&src, "class.test", NULL, 0, 1000, rng, NULL, &first) == RNC_OK);
  CHECK(rnc_announce_create(&src, "class.test", NULL, 0, 1001, rng, NULL, &newer) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &first, 1002, 10) == RNC_OK && rnc_node_input_class(n) == 0);
  /* the same announce over another interface, or an older one, brings nothing new */
  CHECK(rnc_node_input(n, 2, &first, 1002, 20) == RNC_OK);
  CHECK(rnc_node_input_class(n) == (RNC_INPUT_FILTERED | RNC_INPUT_HEARD));
  CHECK(rnc_node_input(n, 2, &older, 1002, 30) == RNC_OK);
  CHECK(rnc_node_input_class(n) == (RNC_INPUT_FILTERED | RNC_INPUT_HEARD));
  CHECK(rnc_node_interface_filtered(n, 2, &discarded) == RNC_OK && discarded == 2);
  /* a path response is never judged stale */
  response = first;
  response.context = 11;
  CHECK(rnc_node_input(n, 2, &response, 1002, 40) == RNC_OK && rnc_node_input_class(n) == 0);
  CHECK(rnc_node_input(n, 1, &newer, 1002, 50) == RNC_OK && rnc_node_input_class(n) == 0);
  CHECK(rnc_announce_create(&bad, "class.bad", NULL, 0, 1000, rng, NULL, &blocked) == RNC_OK);
  CHECK(rnc_node_blackhole(n, bad.hash, 0, "test", 1002) == RNC_OK);
  CHECK(rnc_node_input(n, 2, &blocked, 1002, 60) == RNC_OK && rnc_node_input_class(n) == RNC_INPUT_FILTERED);
  CHECK(rnc_node_interface_filtered(n, 2, &discarded) == RNC_OK && discarded == 3);
  /* a transport node: forwarded data, then the same packet again */
  CHECK(rnc_node_add_interface(router, 1, 1000000) == RNC_OK && rnc_node_add_interface(router, 2, 1000000) == RNC_OK);
  CHECK(rnc_node_input(router, 1, &first, 1002, 10) == RNC_OK);
  discard(router);
  memset(&data, 0, sizeof(data));
  data.flags = 0x50; /* header type 2, in transport */
  memcpy(data.transport_id, self.hash, 16);
  memcpy(data.destination, first.destination, 16);
  data.data_size = 40;
  CHECK(rnc_node_input(router, 2, &data, 1002, 20) == RNC_OK && rnc_node_input_class(router) == 0);
  CHECK(rnc_node_input(router, 2, &data, 1002, 30) == RNC_OK && rnc_node_input_class(router) == RNC_INPUT_FILTERED);
  /* in transport for another instance */
  data.transport_id[0] ^= 1;
  CHECK(rnc_node_input(router, 2, &data, 1002, 40) == RNC_OK && rnc_node_input_class(router) == RNC_INPUT_FILTERED);
  /* a repeated path request */
  CHECK(rnc_path_request_create(first.destination, NULL, tag, 16, &request) == RNC_OK);
  CHECK(rnc_node_input(router, 2, &request, 1002, 50) == RNC_OK && rnc_node_input_class(router) == 0);
  CHECK(rnc_node_input(router, 2, &request, 1002, 60) == RNC_OK && rnc_node_input_class(router) == RNC_INPUT_FILTERED);
  rnc_node_free(n);
  rnc_node_free(router);
}
/* Which interface's packet made the node send something: what a host shares a full queue by. */
static uint32_t source_of(rnc_node *n, uint32_t iface, rnc_packet *out) {
  rnc_node_event e;
  while (rnc_node_poll(n, &e) == RNC_OK)
    if (e.type == RNC_NODE_SEND && e.interface_id == iface) {
      uint32_t source = rnc_node_event_source(n);
      if (out)
        *out = e.packet;
      discard(n);
      return source;
    }
  CHECK(0);
  return 0;
}
static void event_source(void) {
  rnc_identity src = identity(), self = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  rnc_packet a, data = {0}, plain = {0}, request;
  uint8_t own[16], unknown[16] = {5}, tag[16] = {9};
  uint64_t now;
  unsigned i, released = 0;
  CHECK(n && rnc_node_event_source(NULL) == 0 && rnc_node_event_source(n) == 0);
  for (i = 1; i <= 3; i++)
    CHECK(rnc_node_add_interface(n, i, 1000000) == RNC_OK);
  CHECK(rnc_announce_create(&src, "source.test", NULL, 0, 1000, rng, NULL, &a) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &a, 1002, 10) == RNC_OK);
  discard(n);
  /* the announce is passed on by the node's schedule */
  for (now = 20; now < 40000 && !released; now += 50) {
    rnc_node_event e;
    CHECK(rnc_node_tick(n, 1002, now) == RNC_OK);
    while (rnc_node_poll(n, &e) == RNC_OK)
      if (e.type == RNC_NODE_SEND && (e.packet.flags & 3u) == RNC_ANNOUNCE) {
        CHECK(rnc_node_event_source(n) == RNC_NODE_SOURCE_SCHEDULE);
        released = 1;
      }
  }
  CHECK(released);
  /* right after that, without a packet in between */
  {
    rnc_packet b;
    rnc_identity late = identity();
    CHECK(rnc_announce_create(&late, "source.late", NULL, 0, 1000, rng, NULL, &b) == RNC_OK);
    CHECK(rnc_node_input(n, 1, &b, 1002, now) == RNC_OK);
    discard(n);
    for (released = 0; !released;) {
      rnc_node_event e;
      CHECK(rnc_node_tick(n, 1002, now += 50) == RNC_OK);
      while (rnc_node_poll(n, &e) == RNC_OK)
        released |= e.type == RNC_NODE_SEND;
    }
    CHECK(rnc_node_request_path(n, unknown, now) == RNC_OK && source_of(n, 2, NULL) == 0);
    rnc_identity_clear(&late);
  }
  /* data, and a path request, that came in on 2 and 3 */
  data.flags = 0x50;
  memcpy(data.transport_id, self.hash, 16);
  memcpy(data.destination, a.destination, 16);
  data.data_size = 40;
  CHECK(rnc_node_input(n, 2, &data, 1002, now) == RNC_OK && source_of(n, 1, NULL) == 2);
  data.data[0] = 1;
  CHECK(rnc_node_input(n, 3, &data, 1002, now) == RNC_OK);
  /* what the node sends after that is its own */
  plain.flags = 8;
  plain.data_size = 1;
  CHECK(rnc_node_send(n, &plain, 1002, now) == RNC_OK);
  {
    rnc_node_event e;
    unsigned relayed = 0, mine = 0;
    while (rnc_node_poll(n, &e) == RNC_OK) {
      if (e.type != RNC_NODE_SEND)
        continue;
      if (e.packet.data_size == 40) {
        CHECK(e.interface_id == 1 && rnc_node_event_source(n) == 3);
        relayed++;
      } else {
        CHECK(rnc_node_event_source(n) == 0);
        mine++;
      }
    }
    CHECK(relayed == 1 && mine == 3);
  }
  CHECK(rnc_node_request_path(n, unknown, now) == RNC_OK && source_of(n, 1, NULL) == 0);
  /* a packet for the node itself: the proof goes back on account of the one who sent it */
  CHECK(rnc_node_add_destination(n, &self, "source.own", NULL, 0, own) == RNC_OK);
  {
    rnc_node_event e;
    unsigned local = 0;
    memset(&data, 0, sizeof(data));
    memcpy(data.destination, own, 16);
    data.data_size = 1;
    CHECK(rnc_node_input(n, 3, &data, 1002, now) == RNC_OK);
    while (rnc_node_poll(n, &e) == RNC_OK) {
      CHECK(rnc_node_event_source(n) == 3);
      local += e.type == RNC_NODE_LOCAL;
    }
    CHECK(local == 1);
  }
  /* an answer that several requests wait for, whoever brings it */
  CHECK(rnc_path_request_create(own, NULL, tag, 16, &request) == RNC_OK);
  CHECK(rnc_node_input(n, 2, &request, 1002, now) == RNC_OK);
  CHECK(rnc_node_tick(n, 1002, now += 5000) == RNC_OK && source_of(n, 2, NULL) == RNC_NODE_SOURCE_SCHEDULE);
  /* a refused packet leaves nothing behind */
  data.hops = 127;
  CHECK(rnc_node_input(n, 3, &data, 1002, now) == RNC_PROTOCOL);
  CHECK(rnc_node_request_path(n, unknown, now) == RNC_OK && source_of(n, 2, NULL) == 0);
  rnc_node_free(n);
  rnc_identity_clear(&src);
  rnc_identity_clear(&self);
}
/* A flood of new announces and of path requests is seen as a burst, and the announces as held. */
static void ingress_state(void) {
  rnc_identity self = identity();
  rnc_node *n = rnc_node_new(&self, 0, rng, NULL);
  rnc_node_ingress_state state;
  unsigned i;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_interface_ingress(n, 1, &state) == RNC_OK);
  CHECK(!state.held_announces && !state.burst_active && !state.pr_burst_active && !state.burst_since_ms);
  for (i = 0; i < 20; i++) {
    rnc_identity src = identity();
    rnc_packet a;
    CHECK(rnc_announce_create(&src, "flood.test", NULL, 0, 1000, rng, NULL, &a) == RNC_OK);
    CHECK(rnc_node_input(n, 1, &a, 1000, 1000 + i * 10u) == RNC_OK);
    discard(n);
  }
  CHECK(rnc_node_interface_ingress(n, 1, &state) == RNC_OK);
  CHECK(state.burst_active && state.held_announces > 0 && state.burst_since_ms >= 1000 && state.burst_since_ms < 1200);
  CHECK(!state.pr_burst_active);
  for (i = 0; i < 20; i++) {
    uint8_t wanted[16], tag[16] = {0};
    rnc_packet request;
    CHECK(rng(NULL, wanted, 16) == RNC_OK);
    tag[0] = (uint8_t)i;
    CHECK(rnc_path_request_create(wanted, NULL, tag, 16, &request) == RNC_OK);
    CHECK(rnc_node_input(n, 1, &request, 1000, 2000 + i * 10u) == RNC_OK);
    discard(n);
  }
  CHECK(rnc_node_interface_ingress(n, 1, &state) == RNC_OK);
  CHECK(state.pr_burst_active && state.pr_burst_since_ms >= 2000);
  CHECK(rnc_node_interface_ingress(n, 9, &state) == RNC_STATE);
  CHECK(rnc_node_interface_ingress(n, 1, NULL) == RNC_INVALID);
  rnc_node_free(n);
}
static void mesh(void) {
  rnc_identity ids[4];
  rnc_node *nodes[4];
  rnc_link *links[2];
  rnc_announce peer;
  rnc_packet a, p;
  rnc_node_event e;
  rnc_link_event le;
  rnc_route route;
  uint8_t dest[16], address[16];
  unsigned i, step, delivered = 0, round = 0;
  uint64_t now = 2000;
  int accepted = 0, sent_text = 0, got_text = 0;
  unsigned classes[4] = {0};
  for (i = 0; i < 4; i++) {
    ids[i] = identity();
    nodes[i] = rnc_node_new(&ids[i], i == 1 || i == 2, rng, NULL);
    CHECK(nodes[i]);
    CHECK(rnc_node_add_interface(nodes[i], 1, 1000000) == RNC_OK);
    if (i == 1 || i == 2)
      CHECK(rnc_node_add_interface(nodes[i], 2, 1000000) == RNC_OK);
  }
  CHECK(rnc_node_add_destination(nodes[3], &ids[3], "node.mesh", NULL, 0,
                                 dest) == RNC_OK);
  CHECK(rnc_announce_create(&ids[3], "node.mesh", NULL, 0, 1000, rng, NULL,
                            &a) == RNC_OK);
  CHECK(rnc_node_input(nodes[2], 2, &a, 1000, 0) == RNC_OK);
  CHECK(rnc_node_tick(nodes[2], 1000, 500) == RNC_OK);
  p = sent(nodes[2], 1);
  CHECK(rnc_node_input(nodes[1], 2, &p, 1000, 500) == RNC_OK);
  CHECK(rnc_node_tick(nodes[1], 1001, 1000) == RNC_OK);
  p = sent(nodes[1], 1);
  CHECK(rnc_node_input(nodes[0], 1, &p, 1001, 1000) == RNC_OK);
  CHECK(rnc_node_lookup(nodes[0], dest, 1000, &route) == RNC_OK);
  peer = route.announce;
  for (i = 0; i < 4; i++)
    discard(nodes[i]);
  links[0] = rnc_link_new(rng, NULL);
  links[1] = rnc_link_new(rng, NULL);
  CHECK(links[0] && links[1]);
  CHECK(rnc_link_open(links[0], &peer, now) == RNC_OK);
  CHECK(rnc_link_address(links[0], address) == RNC_OK);
  CHECK(rnc_node_bind_link_on(nodes[0], address, 1) == RNC_OK);
  for (step = 0; step < 1000; step++) {
    now++;
    for (i = 0; i < 4; i++)
      CHECK(rnc_node_tick(nodes[i], 1001, now) == RNC_OK);
    for (i = 0; i < 2; i++) {
      unsigned node = i ? 3 : 0;
      while (rnc_link_poll(links[i], &le) == RNC_OK) {
        if (le.type == RNC_LINK_SEND)
          CHECK(rnc_node_send(nodes[node], &le.packet, 1001, now) == RNC_OK);
        if (le.type == RNC_LINK_MESSAGE) {
          CHECK(i == 1 && le.size == 10 && !memcmp(le.data, "mesh hello", 10));
          got_text++;
        }
        if (le.type == RNC_LINK_DELIVERED)
          delivered++;
      }
    }
    for (i = 0; i < 4; i++)
      while (rnc_node_poll(nodes[i], &e) == RNC_OK) {
        if (e.type == RNC_NODE_SEND) {
          unsigned target;
          uint32_t iface;
          if (i == 0) {
            target = 1;
            iface = 1;
          } else if (i == 3) {
            target = 2;
            iface = 2;
          } else if (i == 1 && e.interface_id == 1) {
            target = 0;
            iface = 1;
          } else if (i == 1) {
            target = 2;
            iface = 1;
          } else if (e.interface_id == 1) {
            target = 1;
            iface = 2;
          } else {
            target = 3;
            iface = 1;
          }
          CHECK(rnc_node_input(nodes[target], iface, &e.packet, 1001, now) ==
                RNC_OK);
          classes[target] |= rnc_node_input_class(nodes[target]) & (RNC_INPUT_LINK_RX | RNC_INPUT_LINK_TX);
        } else if (e.type == RNC_NODE_LOCAL) {
          CHECK(i == 0 || i == 3);
          if (i == 3 && (e.packet.flags & 3u) == RNC_LINKREQUEST) {
            CHECK(!accepted);
            CHECK(rnc_link_accept(links[1], &ids[3], dest, &e.packet, now) ==
                  RNC_OK);
            CHECK(rnc_link_address(links[1], address) == RNC_OK);
            CHECK(rnc_node_bind_link_on(nodes[3], address, 1) == RNC_OK);
            accepted = 1;
          } else
            CHECK(rnc_link_input(links[i == 3], &e.packet, now) == RNC_OK);
        }
      }
    if (!sent_text && rnc_link_is_active(links[0]) &&
        rnc_link_is_active(links[1])) {
      CHECK(rnc_link_send(links[0], 123, "mesh hello", 10, now) == RNC_OK);
      sent_text = 1;
    }
    if (delivered) {
      CHECK(got_text == 1);
      if (round == 2)
        break;
      round++;
      now += 170000;
      sent_text = 0;
      got_text = 0;
      delivered = 0;
    }
  }
  CHECK(sent_text && got_text == 1 && delivered == 1);
  CHECK(round == 2);
  /* the ends receive link traffic, the two routers between them receive and forward it */
  CHECK(classes[0] == RNC_INPUT_LINK_RX && classes[3] == RNC_INPUT_LINK_RX);
  CHECK(classes[1] == (RNC_INPUT_LINK_RX | RNC_INPUT_LINK_TX) && classes[2] == (RNC_INPUT_LINK_RX | RNC_INPUT_LINK_TX));
  rnc_link_free(links[0]);
  rnc_link_free(links[1]);
  for (i = 0; i < 4; i++) {
    rnc_node_free(nodes[i]);
    rnc_identity_clear(&ids[i]);
  }
}
static void discovery(void) {
  rnc_identity ids[3];
  rnc_node *a, *router, *b;
  rnc_packet p, reply;
  rnc_route route;
  uint8_t destination[16];
  unsigned i;
  for (i = 0; i < 3; i++)
    ids[i] = identity();
  a = rnc_node_new(&ids[0], 0, rng, NULL);
  router = rnc_node_new(&ids[1], 1, rng, NULL);
  b = rnc_node_new(&ids[2], 0, rng, NULL);
  CHECK(a && router && b);
  CHECK(rnc_node_add_interface(a, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_add_interface(router, 1, 1000000) == RNC_OK);
  {
    /* Only gateway-style client interfaces search on their clients' behalf. */
    rnc_interface_policy gateway = {0};
    gateway.mode = RNC_MODE_GATEWAY;
    CHECK(rnc_node_interface_policy(router, 1, &gateway) == RNC_OK);
  }
  CHECK(rnc_node_add_interface(router, 2, 1000000) == RNC_OK);
  CHECK(rnc_node_add_interface(b, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_add_destination(b, &ids[2], "node.discover", NULL, 0,
                                 destination) == RNC_OK);
  CHECK(rnc_node_request_path(a, destination, 0) == RNC_OK);
  p = sent(a, 1);
  CHECK(rnc_node_input(router, 1, &p, 1000, 1) == RNC_OK);
  p = sent(router, 2);
  CHECK(rnc_node_input(b, 1, &p, 1000, 2) == RNC_OK);
  CHECK(rnc_node_tick(b, 1000, 2) == RNC_OK);
  reply = sent(b, 1);
  CHECK(reply.context == 11);
  CHECK(rnc_node_input(router, 2, &reply, 1000, 3) == RNC_OK);
  CHECK(rnc_node_tick(router, 1000, 3) == RNC_OK);
  reply = sent(router, 1);
  CHECK(rnc_node_input(a, 1, &reply, 1000, 4) == RNC_OK);
  CHECK(rnc_node_lookup(a, destination, 4, &route) == RNC_OK &&
        route.hops == 2);
  CHECK(rnc_node_lookup(a, destination, 3, &route) == RNC_INVALID);
  CHECK(rnc_node_tick(a, 1000, 604800005) == RNC_OK);
  CHECK(rnc_node_lookup(a, destination, 604800005, &route) == RNC_AGAIN);
  rnc_node_free(a);
  rnc_node_free(router);
  rnc_node_free(b);
  for (i = 0; i < 3; i++)
    rnc_identity_clear(&ids[i]);
}
static void local_binding(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  rnc_packet p = {0};
  rnc_node_event e;
  uint8_t link_id[16] = {7};
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(rnc_node_bind_link_on(n, link_id, 1) == RNC_OK);
  p.flags = 12;
  p.data_size = 1;
  p.data[0] = 42;
  memcpy(p.destination, link_id, 16);
  CHECK(rnc_node_input(n, 2, &p, 1000, 1) == RNC_PROTOCOL);
  CHECK(rnc_node_poll(n, &e) == RNC_AGAIN);
  CHECK(rnc_node_send(n, &p, 1000, 2) == RNC_OK);
  CHECK(rnc_node_poll(n, &e) == RNC_OK && e.type == RNC_NODE_SEND &&
        e.interface_id == 1);
  CHECK(rnc_node_poll(n, &e) == RNC_AGAIN);
  rnc_node_free(n);
  rnc_identity_clear(&id);
}
static void request_replay(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 1, rng, NULL);
  rnc_packet p;
  rnc_node_event e;
  uint8_t destination[16], tag[16] = {1};
  unsigned responses = 0;
  CHECK(n && rnc_node_add_interface(n, 1, 1000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "node.replay", NULL, 0, destination) ==
        RNC_OK);
  CHECK(rnc_path_request_create(destination, NULL, tag, 16, &p) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &p, 1000, 1) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &p, 1000, 2) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, 3) == RNC_OK);
  while (rnc_node_poll(n, &e) == RNC_OK)
    if (e.type == RNC_NODE_SEND)
      responses++;
  CHECK(responses == 1);
  CHECK(rnc_node_tick(n, 1010, 10003) == RNC_OK);
  CHECK(rnc_node_poll(n, &e) == RNC_AGAIN);
  rnc_node_free(n);
  rnc_identity_clear(&id);
}
static void guards(void) {
  rnc_identity local = identity(), peer = identity();
  rnc_node *n = rnc_node_new(&local, 1, rng, NULL);
  rnc_packet a, p;
  rnc_node_event e;
  uint8_t destination[16];
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK);
  CHECK(rnc_announce_create(&peer, "node.shared", NULL, 0, 1000, rng, NULL,
                            &a) == RNC_OK);
  a.flags |= 0x50;
  a.hops = 1;
  memset(a.transport_id, 3, 16);
  CHECK(rnc_node_input(n, 1, &a, 1000, 0) == RNC_OK);
  discard(n);
  memset(&p, 0, sizeof(p));
  p.flags = 0x50;
  p.data[0] = 1;
  p.data_size = 1;
  memcpy(p.destination, a.destination, 16);
  memcpy(p.transport_id, local.hash, 16);
  CHECK(rnc_node_input(n, 1, &p, 1000, 1) == RNC_OK);
  p = sent(n, 1);
  CHECK(!memcmp(p.transport_id, a.transport_id, 16));
  p.flags = 0;
  p.hops = 0;
  p.data_size = RNC_MTU - 19u;
  memset(p.data, 1, sizeof(p.data));
  CHECK(rnc_node_send(n, &p, 1000, 1) == RNC_NO_SPACE);

  CHECK(rnc_node_add_destination(n, &local, "node.local", NULL, 0,
                                 destination) == RNC_OK);
  memset(&p, 0, sizeof(p));
  memcpy(p.destination, destination, 16);
  p.data[0] = 1;
  p.data_size = 1;
  CHECK(rnc_node_input(n, 1, &p, 1000, 2) == RNC_OK);
  CHECK(rnc_node_remove_interface(n, 1) == RNC_OK);
  CHECK(rnc_node_poll(n, &e) == RNC_AGAIN);
  rnc_node_free(n);
  local_binding();
  request_replay();
  rnc_identity_clear(&local);
  rnc_identity_clear(&peer);
}
static void state_test(void) {
  rnc_identity id = identity(), remote = identity();
  rnc_node *a = rnc_node_new(&id, 1, rng, NULL),
           *b = rnc_node_new(&id, 1, rng, NULL),
           *c = rnc_node_new(&id, 1, rng, NULL);
  rnc_packet p;
  rnc_route route;
  uint8_t state[2048];
  size_t written;
  CHECK(a && b && c && rnc_node_add_interface(a, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(b, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(c, 1, 1000000) == RNC_OK);
  CHECK(rnc_announce_create(&remote, "node.state", NULL, 0, 1000, rng, NULL,
                            &p) == RNC_OK);
  CHECK(rnc_node_input(a, 1, &p, 1000, 10) == RNC_OK);
  discard(a);
  CHECK(rnc_node_state_export(a, &id, 1000, 10, state, sizeof(state),
                              &written) == RNC_OK &&
        written > 64);
  CHECK(rnc_node_state_import(b, &id, 1010, 20, state, written) == RNC_OK);
  CHECK(rnc_node_lookup(b, p.destination, 20, &route) == RNC_OK &&
        route.hops == 1 && route.interface_id == 1);
  CHECK(rnc_node_route_at(b, 0, 20, &route) == RNC_OK &&
        rnc_node_route_at(b, 1, 20, &route) == RNC_AGAIN);
  state[written - 1] ^= 1;
  CHECK(rnc_node_state_import(c, &id, 1010, 20, state, written) == RNC_AUTH);
  CHECK(rnc_node_lookup(c, p.destination, 20, &route) == RNC_AGAIN);
  state[written - 1] ^= 1;
  CHECK(rnc_node_state_import(c, &id, 999, 20, state, written) == RNC_INVALID);
  CHECK(rnc_node_state_import(c, &id, 1000000, 20, state, written) == RNC_OK);
  CHECK(rnc_node_lookup(c, p.destination, 20, &route) == RNC_AGAIN);
  rnc_node_free(a);
  rnc_node_free(b);
  rnc_node_free(c);
  rnc_identity_clear(&id);
  rnc_identity_clear(&remote);
}
static rnc_packet away_announce(const rnc_identity *who, uint64_t at) {
  rnc_packet p;
  CHECK(rnc_announce_create(who, "node.away", NULL, 0, at, rng, NULL, &p) == RNC_OK);
  return p;
}
/* A radio that is away for a moment: its paths are not used meanwhile and are there again when it is back. */
static void interface_away(void) {
  rnc_identity self = identity(), src = identity();
  rnc_packet a = away_announce(&src, 1000), newer;
  rnc_route route;
  uint8_t state[2048];
  size_t written, i;
  int round;
  for (round = 0; round < 7; round++) {
    rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
    CHECK(n && rnc_node_add_interface(n, 1, 10000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
    CHECK(rnc_node_input(n, 1, &a, 1000, 10) == RNC_OK);
    discard(n);
    CHECK(rnc_node_interface_away(n, 1) == RNC_OK);
    CHECK(rnc_node_interface_away(n, 1) == RNC_STATE);
    CHECK(rnc_node_lookup(n, a.destination, 20, &route) == RNC_AGAIN);
    CHECK(rnc_node_route_at(n, 0, 20, &route) == RNC_AGAIN);
    switch (round) {
    case 1: /* the same announce comes back by another way: the path it had is the better one */
      newer = a;
      newer.hops = 3;
      CHECK(rnc_node_input(n, 2, &newer, 1000, 30) == RNC_OK);
      CHECK(rnc_node_lookup(n, a.destination, 30, &route) == RNC_OK && route.interface_id == 2);
      break;
    case 2: /* a later announce by another way: the destination has moved */
      newer = away_announce(&src, 1005);
      CHECK(rnc_node_input(n, 2, &newer, 1005, 30) == RNC_OK);
      break;
    case 3: /* taken out for good */
      CHECK(rnc_node_remove_interface(n, 1) == RNC_STATE);
      break;
    case 4: /* told to forget it */
      (void)rnc_node_drop_path(n, a.destination);
      break;
    case 5: /* blocked meanwhile */
      CHECK(rnc_node_blackhole(n, src.hash, 0, NULL, 0) == RNC_OK);
      break;
    case 6: /* saved meanwhile */
      CHECK(rnc_node_state_export(n, &self, 1000, 40, state, sizeof(state), &written) == RNC_OK);
      rnc_node_free(n);
      n = rnc_node_new(&self, 1, rng, NULL);
      CHECK(n && rnc_node_add_interface(n, 1, 10000) == RNC_OK);
      CHECK(rnc_node_state_import(n, &self, 1001, 50, state, written) == RNC_OK);
      break;
    default:
      break;
    }
    discard(n);
    if (round != 6)
      CHECK(rnc_node_add_interface(n, 1, 10000) == RNC_OK);
    if (round == 2)
      CHECK(rnc_node_lookup(n, a.destination, 60, &route) == RNC_OK && route.interface_id == 2);
    else if (round >= 3 && round <= 5)
      CHECK(rnc_node_lookup(n, a.destination, 60, &route) == RNC_AGAIN);
    else
      CHECK(rnc_node_lookup(n, a.destination, 60, &route) == RNC_OK && route.interface_id == 1 && route.hops == 1);
    CHECK(rnc_node_route_at(n, 1, 60, &route) == RNC_AGAIN); /* never twice */
    rnc_node_free(n);
  }
  for (round = 0; round < 2; round++) {
    /* a full table: the paths of a radio that is away stay, like those of one that is there, however many announces a
     * fast network brings meanwhile. The other way round they are the first to go. */
    const uint32_t gone = round ? 1000000 : 10000, there = round ? 10000 : 1000000;
    rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
    CHECK(n && rnc_node_add_interface(n, 1, gone) == RNC_OK && rnc_node_add_interface(n, 2, there) == RNC_OK);
    CHECK(rnc_node_input(n, 1, &a, 1000, 10) == RNC_OK);
    discard(n);
    CHECK(rnc_node_interface_away(n, 1) == RNC_OK);
    for (i = 0; i < RNC_NODE_ROUTES + 5u; i++) {
      rnc_identity other = identity();
      newer = away_announce(&other, 1000);
      CHECK(rnc_node_input(n, 2, &newer, 1000, 100000 + 20000 * i) == RNC_OK);
      discard(n);
      CHECK(rnc_node_lookup(n, newer.destination, 100000 + 20000 * i, &route) == RNC_OK);
    }
    CHECK(rnc_node_add_interface(n, 1, gone) == RNC_OK);
    CHECK(rnc_node_lookup(n, a.destination, 100000 + 20000 * i, &route) == (round ? RNC_AGAIN : RNC_OK));
    CHECK(rnc_node_route_at(n, RNC_NODE_ROUTES - 1, 100000 + 20000 * i, &route) == RNC_OK);
    rnc_node_free(n);
  }
}
static void local_clients(void) {
  rnc_identity own = identity(), remote = identity(), child = identity();
  rnc_node *n = rnc_node_new(&own, 0, rng, NULL);
  rnc_packet a, p;
  rnc_route route;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(rnc_node_local_interface(n, 2, 1) == RNC_OK);
  CHECK(rnc_announce_create(&remote, "node.remote", NULL, 0, 1000, rng, NULL,
                            &a) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &a, 1000, 0) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, 500) == RNC_OK);
  p = sent(n, 2);
  CHECK(p.hops == 1);
  CHECK(rnc_announce_create(&child, "node.child", NULL, 0, 1001, rng, NULL,
                            &a) == RNC_OK);
  CHECK(rnc_node_input(n, 2, &a, 1001, 1000) == RNC_OK);
  CHECK(rnc_node_lookup(n, a.destination, 1000, &route) == RNC_OK &&
        route.hops == 0);
  CHECK(rnc_node_tick(n, 1001, 1500) == RNC_OK);
  p = sent(n, 1);
  CHECK(p.hops == 0);
  discard(n);
  memset(&p, 0, sizeof(p));
  memcpy(p.destination, a.destination, 16);
  p.data[0] = 1;
  p.data_size = 1;
  CHECK(rnc_node_input(n, 1, &p, 1001, 1600) == RNC_OK);
  p = sent(n, 2);
  CHECK(p.hops == 1);
  rnc_node_free(n);
  rnc_identity_clear(&own);
  rnc_identity_clear(&remote);
  rnc_identity_clear(&child);
}
/* A local client's path request for an unknown destination is passed on to the other interfaces even by a node
 * that is not a transport instance, and without the transport id in it; a request from an ordinary interface is
 * not passed on by such a node. */
static void local_path_request(void) {
  rnc_identity own = identity();
  rnc_node *n = rnc_node_new(&own, 0, rng, NULL);
  rnc_packet request, out;
  rnc_path_request decoded;
  uint8_t destination[16] = {9}, tag[16] = {1, 2, 3};
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 3, 1000000) == RNC_OK);
  CHECK(rnc_node_local_interface(n, 2, 1) == RNC_OK);
  CHECK(rnc_path_request_create(destination, NULL, tag, sizeof(tag), &request) == RNC_OK);
  CHECK(rnc_node_input(n, 2, &request, 1000, 0) == RNC_OK);
  out = sent(n, 1);
  CHECK(rnc_path_request_decode(&out, &decoded) == RNC_OK && !decoded.has_transport &&
        !memcmp(decoded.destination, destination, 16));
  out = sent(n, 3);
  CHECK(!memcmp(out.destination, request.destination, 16));
  discard(n);
  tag[0] = 7;
  CHECK(rnc_path_request_create(destination, NULL, tag, sizeof(tag), &request) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &request, 1100, 10) == RNC_OK);
  {
    rnc_node_event e;
    CHECK(rnc_node_poll(n, &e) != RNC_OK || e.type != RNC_NODE_SEND); /* nothing is sent on */
  }
  rnc_node_free(n);
  rnc_identity_clear(&own);
}
static void destinations(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  uint8_t group[16], plain[16], single[16];
  rnc_packet p;
  rnc_node_event e;
  rnc_group_key key;
  rnc_ratchet_key ratchet;
  rnc_announce verified;
  uint8_t data[500];
  size_t size;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_add_destination_ex(n, &id, RNC_GROUP, "node.group", NULL, 0,
                                    group) == RNC_OK);
  CHECK(rnc_node_add_destination_ex(n, NULL, RNC_PLAIN, "node.plain", NULL, 0,
                                    plain) == RNC_OK);
  CHECK(rnc_group_generate(&key, rng, NULL) == RNC_OK);
  memset(&p, 0, sizeof(p));
  p.flags = 4;
  memcpy(p.destination, group, 16);
  CHECK(rnc_group_encrypt(&key, "group", 5, rng, NULL, p.data, sizeof(p.data),
                          &p.data_size) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &p, 1000, 1) == RNC_OK);
  CHECK(rnc_node_poll(n, &e) == RNC_OK && e.type == RNC_NODE_LOCAL);
  CHECK(rnc_group_decrypt(&key, e.packet.data, e.packet.data_size, data,
                          sizeof(data), &size) == RNC_OK &&
        size == 5 && !memcmp(data, "group", 5));
  CHECK(rnc_node_announce(n, group, 1000, 2) == RNC_STATE);
  CHECK(rnc_node_add_destination(n, &id, "node.ratchet", NULL, 0, single) ==
        RNC_OK);
  CHECK(rnc_ratchet_generate(&ratchet, 1000, rng, NULL) == RNC_OK);
  CHECK(rnc_node_set_ratchet(n, single, ratchet.public_key) == RNC_OK);
  CHECK(rnc_node_announce(n, single, 1000, 2) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, 2) == RNC_OK);
  p = sent(n, 1);
  CHECK(rnc_announce_verify(&p, &verified) == RNC_OK && verified.has_ratchet &&
        !memcmp(verified.ratchet, ratchet.public_key, 32));
  rnc_group_clear(&key);
  rnc_ratchet_clear(&ratchet);
  rnc_node_free(n);
  rnc_identity_clear(&id);
}
static void destination_data(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  uint8_t single[16], plain[16], big[317] = {0};
  rnc_packet p;
  rnc_announce a;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "node.data", "first", 5, single) ==
        RNC_OK);
  CHECK(rnc_node_set_destination_data(n, single, "second payload", 14) ==
        RNC_OK);
  CHECK(rnc_node_announce(n, single, 1000, 1) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, 1) == RNC_OK);
  p = sent(n, 1);
  CHECK(rnc_announce_verify(&p, &a) == RNC_OK && a.app_size == 14 &&
        !memcmp(a.app_data, "second payload", 14));
  /* clearing it (clear_default_app_data): the next announce carries none */
  CHECK(rnc_node_set_destination_data(n, single, NULL, 0) == RNC_OK);
  CHECK(rnc_node_announce(n, single, 1001, 100000) == RNC_OK);
  CHECK(rnc_node_tick(n, 1001, 100000) == RNC_OK);
  p = sent(n, 1);
  CHECK(rnc_announce_verify(&p, &a) == RNC_OK && a.app_size == 0);
  CHECK(rnc_node_set_destination_data(n, single, big, sizeof(big)) ==
        RNC_INVALID);
  CHECK(rnc_node_set_destination_data(n, single, NULL, 3) == RNC_INVALID);
  memset(plain, 7, 16);
  CHECK(rnc_node_set_destination_data(n, plain, "x", 1) == RNC_STATE);
  CHECK(rnc_node_set_destination_data(NULL, single, "x", 1) == RNC_INVALID);
  rnc_node_free(n);
  rnc_identity_clear(&id);
}
/* Transport.request_path options: one interface, a chosen tag, and the
 * recursive form that waits for announce bandwidth and queued announces. */
static void request_path_options(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  uint8_t dest[16] = {9}, tag[16] = {7, 7, 7}, announced[16];
  rnc_node_event e;
  rnc_path_request q;
  unsigned sends = 0;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  /* the default reaches every interface */
  CHECK(rnc_node_request_path(n, dest, 100) == RNC_OK);
  while (rnc_node_poll(n, &e) == RNC_OK)
    sends += e.type == RNC_NODE_SEND;
  CHECK(sends == 2);
  /* on_interface and a caller's tag */
  CHECK(rnc_node_request_path_ex(n, dest, 2, tag, 16, 0, 200) == RNC_OK);
  sends = 0;
  while (rnc_node_poll(n, &e) == RNC_OK) {
    CHECK(e.type == RNC_NODE_SEND && e.interface_id == 2);
    CHECK(rnc_path_request_decode(&e.packet, &q) == RNC_OK &&
          q.tag_size == 16 && !memcmp(q.tag, tag, 16));
    ++sends;
  }
  CHECK(sends == 1);
  CHECK(rnc_node_request_path_ex(n, dest, 9, NULL, 0, 0, 200) == RNC_STATE);
  CHECK(rnc_node_request_path_ex(n, dest, 0, tag, 17, 0, 200) == RNC_INVALID);
  CHECK(rnc_node_request_path_ex(n, dest, 1, NULL, 0, 0, 100) == RNC_INVALID); /* time went backwards */
  /* recursive: the second request waits for announce bandwidth (51 bytes at
   * 1 Mbit/s and 2 percent is 20.4 ms) */
  CHECK(rnc_node_request_path_ex(n, dest, 1, NULL, 0, 1, 300) == RNC_OK);
  discard(n);
  CHECK(rnc_node_request_path_ex(n, dest, 1, NULL, 0, 1, 310) == RNC_AGAIN);
  CHECK(rnc_node_request_path_ex(n, dest, 1, NULL, 0, 1, 321) == RNC_OK);
  /* a non-recursive request ignores the limit */
  CHECK(rnc_node_request_path_ex(n, dest, 1, NULL, 0, 0, 322) == RNC_OK);
  discard(n);
  /* queued announces on the interface block it too */
  CHECK(rnc_node_add_destination(n, &id, "queued.test", NULL, 0, announced) == RNC_OK);
  CHECK(rnc_node_announce(n, announced, 1000, 1000) == RNC_OK);
  CHECK(rnc_node_request_path_ex(n, dest, 1, NULL, 0, 1, 1001) == RNC_AGAIN);
  rnc_node_free(n);
}
/* Transport.hops_to: the hop count of a known path, 128 when there is none. */
static void hops_to(void) {
  rnc_identity a = identity(), b = identity();
  rnc_node *na = rnc_node_new(&a, 0, rng, NULL), *nb = rnc_node_new(&b, 0, rng, NULL);
  uint8_t dest[16];
  rnc_packet announce;
  CHECK(na && nb && rnc_node_add_interface(na, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(nb, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_add_destination(nb, &b, "hops.test", NULL, 0, dest) == RNC_OK);
  CHECK(rnc_node_hops_to(na, dest, 10) == RNC_PATHFINDER_MAX_HOPS);
  CHECK(rnc_node_announce(nb, dest, 1000, 0) == RNC_OK);
  CHECK(rnc_node_tick(nb, 1000, 5) == RNC_OK);
  announce = sent(nb, 1);
  CHECK(rnc_node_input(na, 1, &announce, 1000, 20) == RNC_OK);
  CHECK(rnc_node_hops_to(na, dest, 30) == 1);
  rnc_node_free(na);
  rnc_node_free(nb);
}
/* Transport hop limit (PATHFINDER_M 128): the reference counts a hop on arrival and accepts an
 * announce up to 128 hops, but its outbound path refuses a packet above 127, so a path at 128
 * hops is learned and never rebroadcast. */
static void announce_hop_limit(void) {
  rnc_identity src = identity(), self = identity();
  rnc_packet announce, relayed;
  rnc_node_event e;
  rnc_route route;
  unsigned hops, relayed_count;
  for (hops = 125; hops <= 128; hops++) {
    rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
    CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
          rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
    CHECK(rnc_announce_create(&src, "hop.limit", NULL, 0, 1000, rng, NULL, &announce) == RNC_OK);
    announce.hops = (uint8_t)hops;
    if (hops <= 127) {
      CHECK(rnc_node_input(n, 1, &announce, 1000, 0) == RNC_OK);
      CHECK(rnc_node_lookup(n, announce.destination, 0, &route) == RNC_OK && route.hops == hops + 1u);
    } else {
      CHECK(rnc_node_input(n, 1, &announce, 1000, 0) != RNC_OK); /* 129 hops: refused */
      CHECK(rnc_node_lookup(n, announce.destination, 0, &route) != RNC_OK);
    }
    discard(n);
    CHECK(rnc_node_tick(n, 1000, 2000) == RNC_OK);
    relayed_count = 0;
    while (rnc_node_poll(n, &e) == RNC_OK)
      if (e.type == RNC_NODE_SEND && e.interface_id == 2) {
        relayed = e.packet;
        relayed_count++;
      }
    (void)relayed;
    /* up to 127 hops after arrival the announce is passed on; at 128 it is only learned */
    CHECK(relayed_count == (hops + 1u <= 127u ? 1u : 0u));
    rnc_node_free(n);
  }
}
/* Interface gravity: the same announce heard later on an interface of higher gravity moves the path
 * there (Transport.inbound, RNS 1.5.5); equal or lower gravity, or more hops, keep the path. */
static void set_gravity(rnc_node *n, uint32_t id, int gravity) {
  rnc_interface_policy pol;
  memset(&pol, 0, sizeof(pol));
  pol.announce_cap_permille = 20;
  pol.gravity = gravity;
  CHECK(rnc_node_interface_policy(n, id, &pol) == RNC_OK);
}
static void gravity(void) {
  rnc_identity src = identity(), self = identity();
  rnc_packet announce, far;
  rnc_route route;
  rnc_node *n = rnc_node_new(&self, 0, rng, NULL);
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 2, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 3, 1000000) == RNC_OK);
  set_gravity(n, 1, 0);
  set_gravity(n, 2, 5);
  set_gravity(n, 3, 5);
  CHECK(rnc_announce_create(&src, "gravity.test", NULL, 0, 1000, rng, NULL, &announce) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &announce, 1000, 0) == RNC_OK);
  CHECK(rnc_node_lookup(n, announce.destination, 0, &route) == RNC_OK && route.interface_id == 1);
  /* the same announce on a higher-gravity interface takes the path over */
  CHECK(rnc_node_input(n, 2, &announce, 1000, 10) == RNC_OK);
  CHECK(rnc_node_lookup(n, announce.destination, 10, &route) == RNC_OK && route.interface_id == 2 &&
        route.hops == 1);
  /* equal gravity does not */
  CHECK(rnc_node_input(n, 3, &announce, 1000, 20) == RNC_OK);
  CHECK(rnc_node_lookup(n, announce.destination, 20, &route) == RNC_OK && route.interface_id == 2);
  /* lower gravity does not */
  CHECK(rnc_node_input(n, 1, &announce, 1000, 30) == RNC_OK);
  CHECK(rnc_node_lookup(n, announce.destination, 30, &route) == RNC_OK && route.interface_id == 2);
  rnc_node_free(n);
  /* a longer path on the higher-gravity interface does not replace a shorter one */
  n = rnc_node_new(&self, 0, rng, NULL);
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  set_gravity(n, 2, 5);
  far = announce;
  far.hops = 3;
  CHECK(rnc_node_input(n, 1, &announce, 1000, 0) == RNC_OK);
  CHECK(rnc_node_input(n, 2, &far, 1000, 10) == RNC_OK);
  CHECK(rnc_node_lookup(n, announce.destination, 10, &route) == RNC_OK && route.interface_id == 1 &&
        route.hops == 1);
  rnc_node_free(n);
}
/* drop_path, drop_all_via and drop_announce_queues, as the reference's RPC and rnpath use them. */
static void drops(void) {
  rnc_identity src = identity(), other = identity(), self = identity();
  rnc_packet a1, a2;
  rnc_route route;
  rnc_node_event e;
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  unsigned sent = 0;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(rnc_announce_create(&src, "drop.one", NULL, 0, 1000, rng, NULL, &a1) == RNC_OK);
  CHECK(rnc_announce_create(&other, "drop.two", NULL, 0, 1000, rng, NULL, &a2) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &a1, 1000, 0) == RNC_OK && rnc_node_input(n, 1, &a2, 1000, 0) == RNC_OK);
  CHECK(rnc_node_lookup(n, a1.destination, 0, &route) == RNC_OK);
  /* a path is dropped once; asking again, or for an unknown one, says there was none */
  CHECK(rnc_node_drop_path(n, a1.destination) == RNC_OK);
  CHECK(rnc_node_lookup(n, a1.destination, 0, &route) == RNC_AGAIN);
  CHECK(rnc_node_drop_path(n, a1.destination) == RNC_STATE);
  CHECK(rnc_node_lookup(n, a2.destination, 0, &route) == RNC_OK);
  /* everything learned through one next hop; a direct path's next hop is its own destination */
  CHECK(rnc_node_drop_via(n, a2.destination) == 1u);
  CHECK(rnc_node_lookup(n, a2.destination, 0, &route) == RNC_AGAIN);
  CHECK(rnc_node_drop_via(n, a2.destination) == 0u);
  /* announces waiting to be sent are discarded */
  CHECK(rnc_announce_create(&src, "drop.three", NULL, 0, 1000, rng, NULL, &a1) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &a1, 1000, 10) == RNC_OK);
  CHECK(rnc_node_drop_announce_queues(n) >= 1u);
  CHECK(rnc_node_tick(n, 1000, 5000) == RNC_OK);
  while (rnc_node_poll(n, &e) == RNC_OK)
    if (e.type == RNC_NODE_SEND && e.interface_id == 2)
      sent++;
  CHECK(sent == 0);
  CHECK(rnc_node_drop_announce_queues(n) == 0u);
  rnc_node_free(n);
}
/* 1 when node n learns a path from this announce (as heard on iface) with `wire` hops on it. */
static int learns(rnc_node *n, uint32_t iface, const char *name, uint8_t wire, rnc_packet *out) {
  rnc_identity src = identity();
  rnc_packet a;
  rnc_route route;
  static uint64_t now = 1000;
  CHECK(rnc_announce_create(&src, name, NULL, 0, 1000, rng, NULL, &a) == RNC_OK);
  a.hops = wire;
  CHECK(rnc_node_input(n, iface, &a, 1000, now += 10000) == RNC_OK);
  discard(n);
  if (out)
    *out = a;
  return rnc_node_lookup(n, a.destination, now, &route) == RNC_OK;
}
/* The reference's hop limiter: a packet that has made `limit` hops or more is dropped on arrival, per interface
 * (0: none) and for the whole node (0..128; 0 drops everything). */
static void hop_filter(void) {
  rnc_identity self = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  rnc_interface_policy policy = {0};
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(learns(n, 1, "hop.a", 100, NULL));
  policy.mode = RNC_MODE_FULL;
  policy.hop_limit = 4;
  CHECK(rnc_node_interface_policy(n, 1, &policy) == RNC_OK);
  CHECK(learns(n, 1, "hop.b", 3, NULL));
  CHECK(!learns(n, 1, "hop.c", 4, NULL));
  CHECK(learns(n, 2, "hop.d", 4, NULL)); /* the other interface has no limit */
  CHECK(rnc_node_hop_limit(n, 2) == RNC_OK);
  CHECK(learns(n, 2, "hop.e", 1, NULL));
  CHECK(!learns(n, 2, "hop.f", 2, NULL));
  CHECK(!learns(n, 1, "hop.g", 3, NULL)); /* the smaller of the two applies */
  CHECK(rnc_node_hop_limit(n, 0) == RNC_OK);
  CHECK(!learns(n, 2, "hop.h", 0, NULL));
  CHECK(rnc_node_hop_limit(n, 129) == RNC_INVALID);
  rnc_node_free(n);
}
static void name_of(const char *text, uint8_t out[10]) {
  uint8_t full[32];
  CHECK(rnc_hash(text, strlen(text), full) == RNC_OK);
  memcpy(out, full, 10);
}
/* [filter] ignored_types, allowed_types and required_only: announces are dropped by their destination's name. */
static void type_filter(void) {
  rnc_identity self = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  uint8_t spam[10], wanted[10];
  uint64_t filtered = 0;
  unsigned i;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK &&
        rnc_node_local_interface(n, 2, 1) == RNC_OK);
  name_of("filter.spam", spam);
  name_of("filter.wanted", wanted);
  CHECK(rnc_node_filter_type(n, spam, 0) == RNC_OK);
  CHECK(!learns(n, 1, "filter.spam", 0, NULL));
  CHECK(!learns(n, 2, "filter.spam", 0, NULL)); /* from a local program too, as the reference */
  CHECK(learns(n, 1, "filter.other", 0, NULL));
  CHECK(rnc_node_interface_filtered(n, 1, &filtered) == RNC_OK && filtered == 0); /* ignored, not counted */
  CHECK(rnc_node_filter_type(n, wanted, 1) == RNC_OK);
  CHECK(rnc_node_required_only(n, 1) == RNC_OK);
  CHECK(learns(n, 1, "filter.wanted", 0, NULL));
  CHECK(!learns(n, 1, "filter.other", 0, NULL));
  CHECK(rnc_node_interface_filtered(n, 1, &filtered) == RNC_OK && filtered == 1);
  CHECK(learns(n, 2, "filter.other", 0, NULL)); /* a local program's own announce is always taken */
  CHECK(!learns(n, 1, "filter.spam", 0, NULL));
  /* room for a fair number of types, then refused */
  for (i = 0; i < 1000; ++i) {
    uint8_t h[10] = {0};
    h[0] = 1;
    h[1] = (uint8_t)(i >> 8);
    h[2] = (uint8_t)i;
    if (rnc_node_filter_type(n, h, 0) != RNC_OK)
      break;
  }
  CHECK(i >= 8 && i < 1000);
  rnc_node_free(n);
}
/* Destination.accepts_links: link requests to a destination that does not
 * accept them are dropped before the application sees them. */
static void accepts_links(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  uint8_t dest[16], unknown[16] = {5};
  rnc_packet request = {0};
  rnc_node_event e;
  unsigned locals;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "links.test", NULL, 0, dest) == RNC_OK);
  CHECK(rnc_node_accepts_links(n, dest) == 1 && rnc_node_accepts_links(n, unknown) == 0);
  request.flags = 2; /* link request */
  memcpy(request.destination, dest, 16);
  request.data_size = 67;
  CHECK(rng(NULL, request.data, 67) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &request, 1000, 10) == RNC_OK);
  locals = 0;
  while (rnc_node_poll(n, &e) == RNC_OK)
    locals += e.type == RNC_NODE_LOCAL;
  CHECK(locals == 1);
  CHECK(rnc_node_set_accepts_links(n, dest, 0) == RNC_OK && rnc_node_accepts_links(n, dest) == 0);
  CHECK(rng(NULL, request.data, 67) == RNC_OK);
  (void)rnc_node_input(n, 1, &request, 1000, 20);
  locals = 0;
  while (rnc_node_poll(n, &e) == RNC_OK)
    locals += e.type == RNC_NODE_LOCAL;
  CHECK(locals == 0);
  CHECK(rnc_node_set_accepts_links(n, dest, 1) == RNC_OK);
  CHECK(rng(NULL, request.data, 67) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &request, 1000, 30) == RNC_OK);
  locals = 0;
  while (rnc_node_poll(n, &e) == RNC_OK)
    locals += e.type == RNC_NODE_LOCAL;
  CHECK(locals == 1);
  CHECK(rnc_node_set_accepts_links(n, unknown, 0) == RNC_STATE &&
        rnc_node_set_accepts_links(n, dest, 2) == RNC_INVALID);
  rnc_node_free(n);
}
/* What a tick sends of a destination's announces, over all interfaces; the time in the last one. */
static unsigned announces_out(rnc_node *n, const uint8_t destination[16], uint64_t unix_seconds, uint64_t now,
                              uint64_t *stamped_at) {
  rnc_node_event e;
  unsigned count = 0, i;
  CHECK(rnc_node_tick(n, unix_seconds, now) == RNC_OK);
  while (rnc_node_poll(n, &e) == RNC_OK)
    if (e.type == RNC_NODE_SEND && !memcmp(e.packet.destination, destination, 16)) {
      ++count;
      for (*stamped_at = 0, i = 79; i < 84; ++i) /* after the keys, the name hash and five random bytes */
        *stamped_at = *stamped_at << 8 | e.packet.data[i];
    }
  return count;
}
/* An announce from the future is refused by a node that knows the time. One that does not must take it, pass it on,
 * and still tell a newer announce from an older one. */
static void future_announce(void) {
  rnc_identity src = identity(), self = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  rnc_packet near_limit, far, older, newer;
  rnc_route route;
  uint64_t at;
  CHECK(rnc_node_set_clock_known(NULL, 1) == RNC_INVALID);
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(rnc_announce_create(&src, "future.test", NULL, 0, 1300, rng, NULL, &near_limit) == RNC_OK);
  CHECK(rnc_announce_create(&src, "future.test", NULL, 0, 800000, rng, NULL, &older) == RNC_OK);
  CHECK(rnc_announce_create(&src, "future.test", NULL, 0, 900000, rng, NULL, &far) == RNC_OK);
  CHECK(rnc_announce_create(&src, "future.test", NULL, 0, 900001, rng, NULL, &newer) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &far, 1000, 10) == RNC_PROTOCOL);
  CHECK(rnc_node_route_at(n, 0, 10, &route) != RNC_OK);
  CHECK(rnc_node_input(n, 1, &near_limit, 1000, 20) == RNC_OK);
  CHECK(rnc_node_route_at(n, 0, 20, &route) == RNC_OK && route.announced_at == 1300);
  CHECK(rnc_node_set_clock_known(n, 0) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &far, 1000, 30) == RNC_OK);
  CHECK(rnc_node_route_at(n, 0, 30, &route) == RNC_OK && route.announced_at == 900000);
  CHECK(announces_out(n, far.destination, 1000, 15000, &at) > 0);
  CHECK(rnc_node_input(n, 2, &older, 1000, 20000) == RNC_OK);
  CHECK(rnc_node_route_at(n, 0, 20000, &route) == RNC_OK && route.announced_at == 900000);
  CHECK(rnc_node_set_clock_known(n, 1) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &newer, 1000, 20010) == RNC_PROTOCOL);
  CHECK(rnc_node_route_at(n, 0, 20010, &route) == RNC_OK && route.announced_at == 900000);
  rnc_node_free(n);
}
/* An announce carries whole seconds, and receivers take a second one of the same second for a replay of the first. */
static void announce_same_second(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  uint8_t dest[16], other[16], tag[16] = {5};
  rnc_packet request;
  uint64_t at = 0;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "node.twice", "a", 1, dest) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "node.other", NULL, 0, other) == RNC_OK);
  CHECK(rnc_node_announce(n, dest, 1000, 1) == RNC_OK && announces_out(n, dest, 1000, 10, &at) == 1 && at == 1000);
  CHECK(rnc_node_announce(n, dest, 1000, 11) == RNC_OK && announces_out(n, dest, 1000, 20, &at) == 0); /* deferred */
  CHECK(rnc_node_announce(n, dest, 1000, 21) == RNC_OK && announces_out(n, dest, 1000, 30, &at) == 0); /* dropped */
  CHECK(rnc_node_announce(n, other, 1000, 31) == RNC_OK && announces_out(n, other, 1000, 40, &at) == 1); /* its own */
  CHECK(rnc_node_set_destination_data(n, dest, "new", 3) == RNC_OK); /* what counts is the data at sending */
  CHECK(announces_out(n, dest, 1002, 2510, &at) == 0);
  CHECK(announces_out(n, dest, 1002, 2511, &at) == 1 && at == 1002); /* once, with the time of sending */
  CHECK(announces_out(n, dest, 1010, 9000, &at) == 0);
  /* a clock that steps back does not hold an announce up */
  CHECK(rnc_node_announce(n, dest, 900, 9001) == RNC_OK && announces_out(n, dest, 900, 9010, &at) == 1 && at == 900);
  /* an announce in a later second makes the deferred one superfluous */
  CHECK(rnc_node_announce(n, dest, 900, 9011) == RNC_OK && announces_out(n, dest, 900, 9020, &at) == 0);
  CHECK(rnc_node_announce(n, dest, 901, 9900) == RNC_OK && announces_out(n, dest, 901, 9910, &at) == 1);
  CHECK(announces_out(n, dest, 904, 13000, &at) == 0);
  /* a path response goes out at once, and the next announce is compared with it */
  CHECK(rnc_path_request_create(dest, NULL, tag, sizeof(tag), &request) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &request, 905, 14000) == RNC_OK && announces_out(n, dest, 905, 15000, &at) == 1);
  CHECK(rnc_node_announce(n, dest, 905, 15001) == RNC_OK && announces_out(n, dest, 905, 15010, &at) == 0);
  CHECK(announces_out(n, dest, 908, 17501, &at) == 1);
  /* a node whose clock is not set yet has announced nothing at time 0 */
  rnc_node_free(n);
  n = rnc_node_new(&id, 0, rng, NULL);
  CHECK(n && rnc_node_add_interface(n, 1, 1000000000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "node.twice", NULL, 0, dest) == RNC_OK);
  CHECK(rnc_node_announce(n, dest, 0, 1) == RNC_OK && announces_out(n, dest, 0, 10, &at) == 1 && at == 0);
  rnc_node_free(n);
  rnc_identity_clear(&id);
}
/* A deferred announce that finds no room in the queue waits for it. */
static void announce_deferred_full(void) {
  rnc_identity id = identity();
  rnc_node *n = rnc_node_new(&id, 0, rng, NULL);
  uint8_t dest[16], other[16];
  uint64_t at = 0, now;
  unsigned k, out = 0;
  char name[32];
  rnc_result r = RNC_OK;
  for (k = 1; k <= 8; ++k) /* slow enough that one announce takes the interface more than a minute */
    CHECK(rnc_node_add_interface(n, k, 1000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &id, "node.twice", NULL, 0, dest) == RNC_OK);
  CHECK(rnc_node_announce(n, dest, 1000, 1) == RNC_OK && announces_out(n, dest, 1000, 1, &at) == 8);
  CHECK(rnc_node_announce(n, dest, 1000, 2) == RNC_OK);
  for (k = 0; k < 64 && r == RNC_OK; ++k) {
    CHECK(snprintf(name, sizeof(name), "node.fill%u", k) > 0);
    CHECK(rnc_node_add_destination(n, &id, name, NULL, 0, other) == RNC_OK);
    r = rnc_node_announce(n, other, 1000, 3);
  }
  CHECK(r == RNC_AGAIN);
  CHECK(announces_out(n, dest, 1003, 2502, &at) == 0);
  for (now = 100000; now < 3000000; now += 100000)
    out += announces_out(n, dest, 1000 + now / 1000, now, &at);
  CHECK(out == 8 && at >= 1100); /* once on each interface, made when there was room */
  rnc_node_free(n);
  rnc_identity_clear(&id);
}
/* A validly signed announce of `size` data bytes: a hostile peer is not bound by the size limit of
 * rnc_announce_create. */
static rnc_packet announce_of_size(size_t size) {
  rnc_identity id = identity();
  rnc_packet p;
  uint8_t signed_data[RNC_MTU];
  CHECK(size >= 148 && size <= RNC_MTU - 19);
  CHECK(rnc_announce_create(&id, "size.limit", NULL, 0, 1000, rng, NULL, &p) == RNC_OK);
  memset(p.data + 148, 0x41, size - 148);
  p.data_size = size;
  memcpy(signed_data, p.destination, 16);
  memcpy(signed_data + 16, p.data, 84);
  memcpy(signed_data + 100, p.data + 148, size - 148);
  CHECK(rnc_identity_sign(&id, signed_data, size - 48, p.data + 84) == RNC_OK);
  rnc_identity_clear(&id);
  return p;
}
static unsigned sends(rnc_node *n, uint32_t iface) {
  rnc_node_event e;
  unsigned count = 0;
  while (rnc_node_poll(n, &e) == RNC_OK)
    count += e.type == RNC_NODE_SEND && e.interface_id == iface;
  return count;
}
static rnc_node *transport_node(const rnc_identity *id) {
  rnc_node *n = rnc_node_new(id, 1, rng, NULL);
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK &&
        rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  return n;
}
static void ask_path(rnc_node *n, uint32_t iface, const uint8_t destination[16], uint64_t now) {
  uint8_t asker[16] = {9}, tag[16];
  rnc_packet request;
  CHECK(rng(NULL, tag, 16) == RNC_OK);
  CHECK(rnc_path_request_create(destination, asker, tag, 16, &request) == RNC_OK);
  CHECK(rnc_node_input(n, iface, &request, 1000, now) == RNC_OK);
}
/* The node goes on working: a new announce is still learned and passed on. */
static void still_relays(rnc_node *n, uint64_t now) {
  rnc_packet p = announce_of_size(148);
  discard(n);
  CHECK(rnc_node_input(n, 1, &p, 1000, now) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, now + 2000) == RNC_OK);
  CHECK(sends(n, 2) == 1);
}
/* Relaying adds a 16 byte transport id, so an announce with no room for it is refused on arrival
 * (Transport.inbound: "Excessive announce payload"). Queued, it could never be encoded and the
 * node's tick failed from then on. */
static void announce_oversize(void) {
  static const size_t sizes[] = {465, 466, 481};
  size_t i;
  unsigned response;
  for (i = 0; i < 3; i++)
    for (response = 0; response < 2; response++) {
      rnc_identity self = identity();
      rnc_node *n = transport_node(&self);
      rnc_packet p = announce_of_size(sizes[i]);
      rnc_route route;
      int fits = sizes[i] == 465;
      p.context = response ? 11 : 0;
      CHECK(rnc_node_input(n, 1, &p, 1000, 0) == (fits ? RNC_OK : RNC_PROTOCOL));
      CHECK((rnc_node_lookup(n, p.destination, 0, &route) == RNC_OK) == fits);
      discard(n);
      CHECK(rnc_node_tick(n, 1000, 2000) == RNC_OK);
      CHECK(sends(n, 2) == (fits && !response ? 1u : 0u));
      ask_path(n, 2, p.destination, 3000);
      CHECK(rnc_node_tick(n, 1000, 9000) == RNC_OK);
      still_relays(n, 20000);
      rnc_node_free(n);
      rnc_identity_clear(&self);
    }
}
/* A path at 128 hops is known but cannot be sent on, so a request for it gets no answer. */
static void path_request_hop_limit(void) {
  unsigned hops;
  for (hops = 126; hops <= 127; hops++) {
    rnc_identity self = identity();
    rnc_node *n = transport_node(&self);
    rnc_packet p = announce_of_size(148);
    p.hops = (uint8_t)hops;
    p.context = 11; /* learned without being passed on */
    CHECK(rnc_node_input(n, 1, &p, 1000, 0) == RNC_OK);
    discard(n);
    ask_path(n, 2, p.destination, 100);
    CHECK(rnc_node_tick(n, 1000, 9000) == RNC_OK);
    CHECK(sends(n, 2) == (hops == 126 ? 1u : 0u));
    still_relays(n, 20000);
    rnc_node_free(n);
    rnc_identity_clear(&self);
  }
}
/* A path at 128 hops has no wire form: the checkpoint leaves it out and keeps the others. */
static void state_hop_limit(void) {
  rnc_identity self = identity();
  rnc_node *a = transport_node(&self), *b = transport_node(&self);
  rnc_packet far = announce_of_size(148), near = announce_of_size(148);
  rnc_route route;
  uint8_t state[2048];
  size_t written;
  far.hops = 127;
  CHECK(rnc_node_input(a, 1, &far, 1000, 0) == RNC_OK);
  CHECK(rnc_node_input(a, 1, &near, 1000, 0) == RNC_OK);
  CHECK(rnc_node_state_export(a, &self, 1000, 10, state, sizeof(state), &written) == RNC_OK);
  CHECK(rnc_node_state_import(b, &self, 1000, 10, state, written) == RNC_OK);
  CHECK(rnc_node_lookup(b, near.destination, 10, &route) == RNC_OK);
  CHECK(rnc_node_lookup(b, far.destination, 10, &route) != RNC_OK);
  rnc_node_free(a);
  rnc_node_free(b);
  rnc_identity_clear(&self);
}
/* A checkpoint of 0.10.0 or before can hold an oversize announce: it loads, and a request for
 * that path does not stop the node. */
static void state_oversize(void) {
  rnc_identity self = identity();
  rnc_node *n = transport_node(&self);
  rnc_packet p = announce_of_size(481);
  uint8_t state[1024] = {'R', 'N', 'C', 'S', 1};
  size_t wire, at = 46;
  p.hops = 1;
  memcpy(state + 6, self.hash, 16);
  state[28] = 1000 >> 8; /* written at 1000 */
  state[29] = 1000 & 0xff;
  state[31] = 1; /* one path */
  state[35] = 1; /* on interface 1 */
  state[42] = 2000 >> 8; /* until 2000 */
  state[43] = 2000 & 0xff;
  CHECK(rnc_packet_encode(&p, state + at, sizeof(state) - at, &wire) == RNC_OK);
  state[44] = (uint8_t)(wire >> 8);
  state[45] = (uint8_t)wire;
  at += wire;
  CHECK(rnc_identity_sign(&self, state, at, state + at) == RNC_OK);
  CHECK(rnc_node_state_import(n, &self, 1000, 10, state, at + 64) == RNC_OK);
  ask_path(n, 2, p.destination, 100);
  CHECK(rnc_node_tick(n, 1000, 9000) == RNC_OK);
  CHECK(sends(n, 2) == 0);
  still_relays(n, 20000);
  rnc_node_free(n);
  rnc_identity_clear(&self);
}
/* ---- full tables. The reference's tables have no fixed size. Here a full one makes room or drops the
 * packet: an input that is refused is held by the host, which then stops reading that interface. ---- */
#define FLOOD 300u /* more than any of the node's tables holds */
/* Interface 2 leads to `far`, interfaces 1 and 3 are two neighbours that send to it. */
static rnc_node *relay_node(const rnc_identity *self, const rnc_identity *far, rnc_packet *announce) {
  rnc_node *n = transport_node(self);
  rnc_interface_policy open = {0};
  uint32_t i;
  CHECK(rnc_node_add_interface(n, 3, 1000000) == RNC_OK);
  open.mode = RNC_MODE_GATEWAY;
  open.ingress.disabled = 1;
  for (i = 1; i <= 3; i++)
    CHECK(rnc_node_interface_policy(n, i, &open) == RNC_OK);
  CHECK(rnc_announce_create(far, "full.table", NULL, 0, 1000, rng, NULL, announce) == RNC_OK);
  CHECK(rnc_node_input(n, 2, announce, 1000, 1) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, 2000) == RNC_OK);
  discard(n);
  return n;
}
/* a packet of random content that `self` is asked to pass on */
static rnc_packet to_relay(const rnc_identity *self, const rnc_packet *announce, unsigned type) {
  rnc_packet p = {0};
  p.flags = (uint8_t)(0x40u | type);
  memcpy(p.destination, announce->destination, 16);
  memcpy(p.transport_id, self->hash, 16);
  p.data_size = type == RNC_LINKREQUEST ? 64 : 32;
  CHECK(rng(NULL, p.data, p.data_size) == RNC_OK);
  return p;
}
static void relay_flood(rnc_node *n, const rnc_identity *self, const rnc_packet *announce, unsigned type,
                        uint64_t now) {
  unsigned i;
  for (i = 0; i < FLOOD; i++) {
    rnc_packet p = to_relay(self, announce, type);
    CHECK(rnc_node_input(n, 1, &p, 1000, now) == RNC_OK);
    CHECK(sends(n, 2) == 1);
  }
}
static rnc_packet delivery_proof(const rnc_identity *far, const rnc_packet *of) {
  rnc_packet proof = {0};
  uint8_t hash[32];
  CHECK(rnc_packet_hash(of, hash) == RNC_OK);
  proof.flags = RNC_PROOF;
  memcpy(proof.destination, hash, 16);
  CHECK(rnc_identity_sign(far, hash, 32, proof.data) == RNC_OK);
  proof.data_size = 64;
  return proof;
}
static void full_reverse(void) {
  rnc_identity self = identity(), far = identity();
  rnc_packet announce, first, proof, own = {0};
  rnc_node *n = relay_node(&self, &far, &announce);
  rnc_node_event e;
  uint8_t hash[32];
  unsigned delivered = 0;
  memcpy(own.destination, announce.destination, 16);
  own.data_size = 9;
  CHECK(rnc_node_send_tracked(n, &own, 60000, 1000, 2900, hash) == RNC_OK);
  first = to_relay(&self, &announce, RNC_DATA);
  CHECK(rnc_node_input(n, 3, &first, 1000, 3000) == RNC_OK);
  discard(n);
  relay_flood(n, &self, &announce, RNC_DATA, 3100);
  /* the proof for the other neighbour still finds its way back... */
  proof = delivery_proof(&far, &first);
  CHECK(rnc_node_input(n, 2, &proof, 1000, 3200) == RNC_OK);
  CHECK(sends(n, 3) == 1);
  /* ...so does the one for what the node sent itself... */
  proof = delivery_proof(&far, &own);
  CHECK(rnc_node_input(n, 2, &proof, 1000, 3300) == RNC_OK);
  while (rnc_node_poll(n, &e) == RNC_OK)
    delivered += e.type == RNC_NODE_RECEIPT && e.receipt_status == RNC_RECEIPT_DELIVERED;
  CHECK(delivered == 1);
  /* ...and one for the newest of the flood; and the node can still send */
  first = to_relay(&self, &announce, RNC_DATA);
  CHECK(rnc_node_input(n, 1, &first, 1000, 3400) == RNC_OK);
  own.data[0] = 1;
  CHECK(rnc_node_send(n, &own, 1000, 3400) == RNC_OK);
  own.data[0] = 2;
  CHECK(rnc_node_send(n, &own, 1000, 3400) == RNC_OK);
  discard(n);
  proof = delivery_proof(&far, &first);
  CHECK(rnc_node_input(n, 2, &proof, 1000, 3500) == RNC_OK);
  CHECK(sends(n, 1) == 1);
  rnc_node_free(n);
  rnc_identity_clear(&self);
  rnc_identity_clear(&far);
}
/* `far` accepts the link that `request` asked for */
static rnc_packet link_proof(const rnc_identity *far, const rnc_packet *request, uint8_t id[16]) {
  rnc_packet proof = {0};
  uint8_t hash[32], signed_data[80];
  CHECK(rnc_packet_hash(request, hash) == RNC_OK);
  memcpy(id, hash, 16);
  proof.flags = (uint8_t)(RNC_PROOF | (RNC_LINK << 2));
  proof.context = 255;
  memcpy(proof.destination, id, 16);
  memset(proof.data + 64, 7, 32);
  memcpy(signed_data, id, 16);
  memcpy(signed_data + 16, proof.data + 64, 32);
  memcpy(signed_data + 48, far->public_key + 32, 32);
  CHECK(rnc_identity_sign(far, signed_data, 80, proof.data) == RNC_OK);
  proof.data_size = 96;
  return proof;
}
/* ...and the node then carries its traffic */
static void link_accepted(rnc_node *n, const rnc_identity *far, const rnc_packet *request, uint32_t from,
                          uint64_t now, uint8_t id[16]) {
  rnc_packet proof = link_proof(far, request, id);
  CHECK(rnc_node_input(n, 2, &proof, 1000, now) == RNC_OK);
  CHECK(sends(n, from) == 1);
}
/* whether a packet of a link that came in on `from` is carried on to interface 2 */
static int link_carried(rnc_node *n, const uint8_t id[16], uint32_t from, uint64_t now) {
  rnc_packet p = {0};
  p.flags = RNC_LINK << 2;
  memcpy(p.destination, id, 16);
  p.data_size = 20;
  return rnc_node_input(n, from, &p, 1000, now) == RNC_OK && sends(n, 2) == 1;
}
static unsigned route_hops(rnc_node *n, const uint8_t destination[16], uint64_t now) {
  rnc_route route;
  size_t i;
  for (i = 0; rnc_node_route_at(n, i, now, &route) == RNC_OK; i++)
    if (!memcmp(route.destination, destination, 16))
      return route.hops;
  return 0;
}
/* whether what the far end sends on the link, `hops` on the wire, is carried back to interface 1 */
static int link_answered(rnc_node *n, const uint8_t id[16], uint8_t hops, uint64_t now) {
  rnc_packet p = {0};
  p.flags = RNC_LINK << 2;
  p.hops = hops;
  memcpy(p.destination, id, 16);
  p.data_size = 20;
  return rnc_node_input(n, 2, &p, 1000, now) == RNC_OK && sends(n, 1) == 1;
}
/* The path to a destination got longer or shorter since its announce. The proof of a link then comes back with
 * another hop count; when its signature is good, the link works and the path takes the count (Transport.inbound). */
static void link_hops(void) {
  rnc_identity self = identity(), near = identity(), far = identity(), stranger = identity();
  rnc_packet near_announce, announce, request, proof, forged;
  rnc_node *n = relay_node(&self, &near, &near_announce);
  uint8_t id[16];
  unsigned i;
  CHECK(rnc_announce_create(&far, "link.hops", NULL, 0, 1000, rng, NULL, &announce) == RNC_OK);
  announce.flags = (uint8_t)(announce.flags | 0x50u);
  memset(announce.transport_id, 9, 16);
  announce.hops = 2;
  CHECK(rnc_node_input(n, 2, &announce, 1000, 2100) == RNC_OK);
  CHECK(rnc_node_tick(n, 1000, 5000) == RNC_OK);
  discard(n);
  CHECK(route_hops(n, announce.destination, 5000) == 3);
  for (i = 0; i < 2; i++) { /* one hop more than announced, then two fewer */
    const uint8_t wire = i ? 1 : 3;
    const uint64_t now = 6000 + 1000 * i;
    request = to_relay(&self, &announce, RNC_LINKREQUEST);
    CHECK(rnc_node_input(n, 1, &request, 1000, now) == RNC_OK && sends(n, 2) == 1);
    forged = link_proof(&stranger, &request, id);
    forged.hops = wire;
    CHECK(rnc_node_input(n, 2, &forged, 1000, now) != RNC_OK && sends(n, 1) == 0);
    proof = link_proof(&far, &request, id);
    proof.hops = wire;
    CHECK(rnc_node_input(n, 3, &proof, 1000, now) != RNC_OK && sends(n, 1) == 0); /* not where the request went */
    CHECK(route_hops(n, announce.destination, now) == (i ? 4u : 3u));
    CHECK(rnc_node_input(n, 2, &proof, 1000, now) == RNC_OK && sends(n, 1) == 1);
    CHECK(route_hops(n, announce.destination, now) == wire + 1u);
    CHECK(link_carried(n, id, 1, now) && link_answered(n, id, wire, now));
    /* an open link keeps its count: the same proof by another way, as on a shared channel, changes nothing */
    proof.hops = 5;
    CHECK(rnc_node_input(n, 2, &proof, 1000, now) != RNC_OK && sends(n, 1) == 0);
    CHECK(route_hops(n, announce.destination, now) == wire + 1u);
    CHECK(link_answered(n, id, wire, now) && !link_answered(n, id, 5, now));
  }
  /* a neighbour that answers by a longer way: the link works, but its path names no relay and stays direct */
  request = to_relay(&self, &near_announce, RNC_LINKREQUEST);
  CHECK(rnc_node_input(n, 1, &request, 1000, 9000) == RNC_OK && sends(n, 2) == 1);
  proof = link_proof(&near, &request, id);
  proof.hops = 1;
  CHECK(rnc_node_input(n, 2, &proof, 1000, 9000) == RNC_OK && sends(n, 1) == 1);
  CHECK(link_answered(n, id, 1, 9000) && route_hops(n, near_announce.destination, 9000) == 1);
  rnc_node_free(n);
  rnc_identity_clear(&self);
  rnc_identity_clear(&near);
  rnc_identity_clear(&far);
  rnc_identity_clear(&stranger);
}
static void full_links(void) {
  rnc_identity self = identity(), far = identity();
  rnc_packet announce, p;
  rnc_node *n = relay_node(&self, &far, &announce);
  uint8_t other[16], id[16], oldest[16], newest[16], bound[16] = {1}, late[16] = {2};
  unsigned i;
  CHECK(rnc_node_bind_link(n, bound) == RNC_OK);
  p = to_relay(&self, &announce, RNC_LINKREQUEST);
  CHECK(rnc_node_input(n, 3, &p, 1000, 3000) == RNC_OK);
  discard(n);
  link_accepted(n, &far, &p, 3, 3000, other);
  /* requests that nobody accepts take no place from an open link */
  relay_flood(n, &self, &announce, RNC_LINKREQUEST, 3100);
  CHECK(link_carried(n, other, 3, 3200));
  /* a neighbour whose own open links fill the table gets no more of them, and loses none */
  for (i = 0; i < FLOOD; i++) {
    unsigned out;
    p = to_relay(&self, &announce, RNC_LINKREQUEST);
    CHECK(rnc_node_input(n, 1, &p, 1000, 3300 + i) == RNC_OK);
    out = sends(n, 2);
    if (!out)
      break;
    link_accepted(n, &far, &p, 1, 3300 + i, newest);
    if (!i)
      memcpy(oldest, newest, 16);
  }
  CHECK(i > 1 && i < FLOOD);
  CHECK(link_carried(n, newest, 1, 4000));
  /* the other neighbour still opens links, at the expense of the one that holds the most: its least used */
  p = to_relay(&self, &announce, RNC_LINKREQUEST);
  CHECK(rnc_node_input(n, 3, &p, 1000, 4100) == RNC_OK);
  CHECK(sends(n, 2) == 1);
  link_accepted(n, &far, &p, 3, 4100, id);
  CHECK(link_carried(n, id, 3, 4200) && link_carried(n, other, 3, 4200));
  CHECK(link_carried(n, newest, 1, 4200) && !link_carried(n, oldest, 1, 4200));
  /* the node's own links always get a place and keep it */
  CHECK(rnc_node_bind_link(n, late) == RNC_OK);
  relay_flood(n, &self, &announce, RNC_LINKREQUEST, 200000); /* the relayed links have timed out */
  CHECK(rnc_node_bind_link(n, bound) == RNC_STATE && rnc_node_bind_link(n, late) == RNC_STATE);
  rnc_node_free(n);
  rnc_identity_clear(&self);
  rnc_identity_clear(&far);
}
static unsigned answers(rnc_node *n, uint32_t iface) {
  rnc_node_event e;
  unsigned count = 0;
  while (rnc_node_poll(n, &e) == RNC_OK)
    count += e.type == RNC_NODE_SEND && e.interface_id == iface && (e.packet.flags & 3u) == RNC_ANNOUNCE &&
             e.packet.context == 11;
  return count;
}
static void full_requests(void) {
  rnc_identity self = identity(), far = identity();
  rnc_packet announce, wanted = announce_of_size(148), mine = announce_of_size(148), again;
  rnc_node *n = relay_node(&self, &far, &announce);
  uint8_t asker[16] = {9}, tag[16] = {1};
  unsigned i;
  ask_path(n, 3, wanted.destination, 3000); /* nobody has answered these two yet */
  discard(n);
  ask_path(n, 1, mine.destination, 3000);
  discard(n);
  CHECK(rnc_path_request_create(announce.destination, asker, tag, 16, &again) == RNC_OK);
  CHECK(rnc_node_input(n, 1, &again, 1000, 3000) == RNC_OK);
  discard(n);
  for (i = 0; i < 100; i++) {
    ask_path(n, 1, announce.destination, 3100);
    discard(n);
  }
  ask_path(n, 1, self.hash, 3200); /* a further open one takes the place of an answered one */
  CHECK(rnc_node_tick(n, 1000, 5000) == RNC_OK);
  CHECK(answers(n, 1) == 1);
  /* a request seen before is not taken for a new one, though its entry has made way */
  CHECK(rnc_node_input(n, 1, &again, 1000, 5100) == RNC_OK);
  CHECK(rnc_node_input_class(n) == RNC_INPUT_FILTERED);
  CHECK(rnc_node_tick(n, 1000, 7000) == RNC_OK);
  CHECK(answers(n, 1) == 0);
  /* another neighbour is answered */
  ask_path(n, 3, announce.destination, 7100);
  CHECK(rnc_node_tick(n, 1000, 9000) == RNC_OK);
  CHECK(answers(n, 3) == 1);
  /* the open requests of both are still known when the answers come */
  mine.context = 11;
  CHECK(rnc_node_input(n, 2, &mine, 1000, 9050) == RNC_OK);
  CHECK(answers(n, 1) == 1);
  wanted.context = 11;
  CHECK(rnc_node_input(n, 2, &wanted, 1000, 9100) == RNC_OK);
  CHECK(answers(n, 3) == 1);
  rnc_node_free(n);
  rnc_identity_clear(&self);
  rnc_identity_clear(&far);
}
/* How many of 100 open requests of interface 1 get their answer, when `known` further ones for a path the node
 * knows, which it answers itself, came after them. */
static unsigned open_answered(unsigned known) {
  rnc_identity self = identity(), far = identity();
  rnc_packet announce, wanted[100], other = announce_of_size(148), late = announce_of_size(148);
  rnc_node *n = relay_node(&self, &far, &announce);
  uint8_t asker[16] = {9}, tag[16] = {1};
  rnc_packet again;
  unsigned i, count = 0;
  ask_path(n, 3, other.destination, 3000);
  discard(n);
  for (i = 0; i < 100; i++) {
    wanted[i] = announce_of_size(148);
    wanted[i].context = 11;
    ask_path(n, 1, wanted[i].destination, 3000);
    discard(n);
  }
  ask_path(n, 3, late.destination, 3050);
  discard(n);
  CHECK(rnc_path_request_create(announce.destination, asker, tag, 16, &again) == RNC_OK);
  for (i = 0; i < known; i++) {
    CHECK(rnc_node_input(n, 1, &again, 1000, 3100) == RNC_OK);
    CHECK(rnc_node_input_class(n) == (i ? RNC_INPUT_FILTERED : 0u));
    discard(n);
  }
  for (i = 0; i < 100; i++) {
    CHECK(rnc_node_input(n, 2, &wanted[i], 1000, 3200) == RNC_OK);
    count += answers(n, 1);
  }
  /* the other neighbour's requests, before and after those, have their places */
  other.context = late.context = 11;
  CHECK(rnc_node_input(n, 2, &other, 1000, 3300) == RNC_OK);
  CHECK(answers(n, 3) == 1);
  CHECK(rnc_node_input(n, 2, &late, 1000, 3300) == RNC_OK);
  CHECK(answers(n, 3) == 1);
  rnc_node_free(n);
  rnc_identity_clear(&self);
  rnc_identity_clear(&far);
  return count;
}
/* a request that was answered at once takes no place from one that still waits, and is known when it comes again */
static void full_open_requests(void) {
  unsigned open = open_answered(0);
  CHECK(open > 0 && open < 100);
  CHECK(open_answered(2) == open);
}
/* The announce queue of a slow interface is full: path requests and the answers to them do not wait for it. */
static void full_queue(void) {
  rnc_identity self = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  rnc_interface_policy open = {0};
  rnc_packet p, wanted = announce_of_size(148);
  uint8_t own[16];
  unsigned i;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000) == RNC_OK);
  open.mode = RNC_MODE_GATEWAY;
  open.ingress.disabled = 1;
  CHECK(rnc_node_interface_policy(n, 1, &open) == RNC_OK && rnc_node_interface_policy(n, 2, &open) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &self, "full.queue", NULL, 0, own) == RNC_OK);
  ask_path(n, 2, wanted.destination, 10);
  discard(n);
  for (i = 0; i < 100; i++) {
    p = announce_of_size(148);
    CHECK(rnc_node_input(n, 1, &p, 1000, 20) == RNC_OK);
    discard(n);
  }
  /* the answer to an open request goes out at once */
  CHECK(rnc_node_input(n, 1, &wanted, 1000, 30) == RNC_OK);
  CHECK(answers(n, 2) == 1);
  /* no room to answer with a path as far away as those that wait: the request is dropped, not held */
  ask_path(n, 2, p.destination, 40);
  /* the node's own destination is closer than all that wait */
  ask_path(n, 2, own, 50);
  CHECK(rnc_node_tick(n, 1000, 3000) == RNC_OK);
  p = sent(n, 2);
  CHECK(p.context == 11 && !memcmp(p.destination, own, 16));
  rnc_node_free(n);
  rnc_identity_clear(&self);
}
/* A captured packet sent again is delivered and proved once, whatever else the node has relayed or how much time has
 * passed; link requests too. Packets for a group are not filtered, as in the reference. */
static void take(rnc_node *n, const rnc_packet *p, uint64_t now, unsigned *delivered, unsigned *proofs) {
  rnc_node_event e;
  *delivered = *proofs = 0;
  CHECK(rnc_node_input(n, 1, p, 1000, now) == RNC_OK);
  while (rnc_node_poll(n, &e) == RNC_OK) {
    *delivered += e.type == RNC_NODE_LOCAL;
    *proofs += e.type == RNC_NODE_SEND;
  }
}
static void replayed_data(void) {
  rnc_identity self = identity(), far = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  rnc_packet p = {0}, request = {0}, group = {0}, relayed = {0}, a;
  uint8_t address[16], group_address[16];
  unsigned i, delivered, proofs;
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  CHECK(rnc_node_add_destination(n, &self, "replay.test", NULL, 0, address) == RNC_OK);
  CHECK(rnc_node_set_proof_strategy(n, address, RNC_PROVE_ALL) == RNC_OK);
  memcpy(p.destination, address, 16);
  p.data_size = 4;
  take(n, &p, 1000, &delivered, &proofs);
  CHECK(delivered == 1 && proofs == 1);
  take(n, &p, 1001, &delivered, &proofs);
  CHECK(delivered == 0 && proofs == 0 && (rnc_node_input_class(n) & RNC_INPUT_FILTERED));
  p.hops = 3; /* the hop count is no part of what makes a packet the same */
  take(n, &p, 1002, &delivered, &proofs);
  CHECK(delivered == 0 && proofs == 0);
  p.data[0] = 1;
  take(n, &p, 1003, &delivered, &proofs);
  CHECK(delivered == 1 && proofs == 1);
  request.flags = RNC_LINKREQUEST;
  memcpy(request.destination, address, 16);
  request.data_size = 64;
  take(n, &request, 1004, &delivered, &proofs);
  CHECK(delivered == 1);
  take(n, &request, 1005, &delivered, &proofs);
  CHECK(delivered == 0);
  CHECK(rnc_node_add_destination_ex(n, &self, RNC_GROUP, "replay.group", NULL, 0, group_address) == RNC_OK);
  group.flags = RNC_GROUP << 2;
  memcpy(group.destination, group_address, 16);
  group.data_size = 4;
  for (i = 0; i < 2; i++) {
    take(n, &group, 1006 + i, &delivered, &proofs);
    CHECK(delivered == 1);
  }
  /* passing traffic does not make the node forget what it delivered, and neither does an hour */
  CHECK(rnc_announce_create(&far, "replay.far", NULL, 0, 1000, rng, NULL, &a) == RNC_OK);
  CHECK(rnc_node_input(n, 2, &a, 1000, 1010) == RNC_OK);
  discard(n);
  relayed.flags = 0x40;
  memcpy(relayed.destination, a.destination, 16);
  memcpy(relayed.transport_id, self.hash, 16);
  relayed.data_size = 4;
  for (i = 0; i < 1000; i++) {
    memcpy(relayed.data, &i, 4);
    take(n, &relayed, 1011 + i, &delivered, &proofs);
    CHECK(delivered == 0 && proofs == 1); /* passed on */
  }
  take(n, &p, 1011 + i, &delivered, &proofs);
  CHECK(delivered == 0 && proofs == 0);
  take(n, &p, 3600000, &delivered, &proofs);
  CHECK(delivered == 0 && proofs == 0);
  rnc_node_free(n);
}
/* The announces held for an interface go with it: interfaces that come and go do not use up the places. */
static void held_removed(void) {
  rnc_identity self = identity();
  rnc_node *n = rnc_node_new(&self, 0, rng, NULL);
  rnc_node_ingress_state state;
  size_t first = 0;
  unsigned round, i;
  CHECK(n);
  for (round = 0; round < 3; round++) {
    uint32_t id = round == 2 ? 100 : 100 + round; /* the last one has the number of the first */
    CHECK(rnc_node_add_interface(n, id, 1000000) == RNC_OK);
    CHECK(rnc_node_interface_ingress(n, id, &state) == RNC_OK && state.held_announces == 0);
    for (i = 0; i < 400; i++) {
      rnc_identity src = identity();
      rnc_packet a;
      CHECK(rnc_announce_create(&src, "held.test", NULL, 0, 1000, rng, NULL, &a) == RNC_OK);
      CHECK(rnc_node_input(n, id, &a, 1000, 1000 + round * 10000u + i) == RNC_OK);
      discard(n);
    }
    CHECK(rnc_node_interface_ingress(n, id, &state) == RNC_OK);
    if (!round)
      first = state.held_announces;
    CHECK(first > 0 && state.held_announces == first);
    CHECK(rnc_node_remove_interface(n, id) == RNC_OK);
  }
  rnc_node_free(n);
}
/* An INTERNAL interface sends all its due announces at once, but no more than there is room for: other events waiting
 * for the host are not overwritten, and the rest of the announces follow. 32 receipts and 32 announces are one event
 * too many, with the announce that the other interface sends. */
static void internal_full_events(void) {
  rnc_identity self = identity();
  rnc_node *n = rnc_node_new(&self, 1, rng, NULL);
  rnc_interface_policy policy = {0};
  rnc_node_event e;
  uint8_t destinations[32][16];
  unsigned i, receipts = 0, events = 0, round;
  unsigned char passed_on[32] = {0};
  CHECK(n && rnc_node_add_interface(n, 1, 1000000) == RNC_OK && rnc_node_add_interface(n, 2, 1000000) == RNC_OK);
  policy.ingress.disabled = 1;
  CHECK(rnc_node_interface_policy(n, 1, &policy) == RNC_OK);
  policy.mode = RNC_MODE_INTERNAL;
  CHECK(rnc_node_interface_policy(n, 2, &policy) == RNC_OK);
  for (i = 0; i < 32; i++) {
    rnc_identity src = identity();
    rnc_packet a, data = {0};
    uint8_t hash[32];
    CHECK(rnc_announce_create(&src, "internal.test", NULL, 0, 1000, rng, NULL, &a) == RNC_OK);
    memcpy(destinations[i], a.destination, 16);
    CHECK(rnc_node_input(n, 1, &a, 1000, 10 + i) == RNC_OK);
    discard(n);
    memcpy(data.destination, a.destination, 16);
    data.data_size = 4;
    CHECK(rnc_node_send_tracked(n, &data, 1000, 1000, 10 + i, hash) == RNC_OK);
    discard(n);
  }
  for (round = 0; round < 3; round++) {
    CHECK(rnc_node_tick(n, 1000, 100000 + round) == RNC_OK);
    for (events = 0; rnc_node_poll(n, &e) == RNC_OK; events++) {
      receipts += e.type == RNC_NODE_RECEIPT;
      for (i = 0; i < 32; i++)
        if (e.type == RNC_NODE_SEND && e.interface_id == 2 && !memcmp(e.packet.destination, destinations[i], 16))
          passed_on[i] = 1;
    }
    CHECK(events <= RNC_NODE_EVENTS);
  }
  CHECK(receipts == RNC_NODE_RECEIPTS);
  for (i = 0; i < 32; i++)
    CHECK(passed_on[i]);
  rnc_node_free(n);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  if (!strcmp(argv[1], "paths"))
    paths();
  else if (!strcmp(argv[1], "replayed_data"))
    replayed_data();
  else if (!strcmp(argv[1], "held_removed"))
    held_removed();
  else if (!strcmp(argv[1], "internal_full_events"))
    internal_full_events();
  else if (!strcmp(argv[1], "ingress_state"))
    ingress_state();
  else if (!strcmp(argv[1], "event_source"))
    event_source();
  else if (!strcmp(argv[1], "future_announce"))
    future_announce();
  else if (!strcmp(argv[1], "input_class"))
    input_class();
  else if (!strcmp(argv[1], "routing"))
    routing();
  else if (!strcmp(argv[1], "guards"))
    guards();
  else if (!strcmp(argv[1], "destinations"))
    destinations();
  else if (!strcmp(argv[1], "local"))
    local_clients();
  else if (!strcmp(argv[1], "local_pr"))
    local_path_request();
  else if (!strcmp(argv[1], "interface_away"))
    interface_away();
  else if (!strcmp(argv[1], "state"))
    state_test();
  else if (!strcmp(argv[1], "mesh"))
    mesh();
  else if (!strcmp(argv[1], "discovery"))
    discovery();
  else if (!strcmp(argv[1], "request_path_options"))
    request_path_options();
  else if (!strcmp(argv[1], "hops_to"))
    hops_to();
  else if (!strcmp(argv[1], "announce_hop_limit"))
    announce_hop_limit();
  else if (!strcmp(argv[1], "announce_oversize"))
    announce_oversize();
  else if (!strcmp(argv[1], "path_request_hop_limit"))
    path_request_hop_limit();
  else if (!strcmp(argv[1], "state_hop_limit"))
    state_hop_limit();
  else if (!strcmp(argv[1], "state_oversize"))
    state_oversize();
  else if (!strcmp(argv[1], "full_reverse"))
    full_reverse();
  else if (!strcmp(argv[1], "full_links"))
    full_links();
  else if (!strcmp(argv[1], "full_requests"))
    full_requests();
  else if (!strcmp(argv[1], "full_open_requests"))
    full_open_requests();
  else if (!strcmp(argv[1], "full_queue"))
    full_queue();
  else if (!strcmp(argv[1], "announce_same_second"))
    announce_same_second();
  else if (!strcmp(argv[1], "announce_deferred_full"))
    announce_deferred_full();
  else if (!strcmp(argv[1], "link_hops"))
    link_hops();
  else if (!strcmp(argv[1], "drops"))
    drops();
  else if (!strcmp(argv[1], "hop_filter"))
    hop_filter();
  else if (!strcmp(argv[1], "type_filter"))
    type_filter();
  else if (!strcmp(argv[1], "gravity"))
    gravity();
  else if (!strcmp(argv[1], "accepts_links"))
    accepts_links();
  else if (!strcmp(argv[1], "destination_data"))
    destination_data();
  else
    CHECK(0);
  return 0;
}

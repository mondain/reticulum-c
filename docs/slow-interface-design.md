# A slow interface must not hold up the node: design

Status: approved and built 2027-01-01 (all five rules), and run on a real radio the same day (the bench record in
`mcu/README.md`). What came out differently is under "As built". The numbers come from a measuring program and a trial copy of
`src/host_posix.c`, both thrown away.

## The problem

Each interface of the host has a queue of 32 packets. When the node hands out a packet for an interface
whose queue is full, the host keeps that one packet and takes nothing more from the node until there is
a place (`pump_node()` in `src/host_posix.c`). The node's own queue then fills, `rnc_node_input()`
answers "try again", and every interface stops being read. One slow interface stops them all.

For TCP connections and I2P streams this is already limited: the node waits for a full queue for a quarter
of a second, then for a tenth of the time, and after that drops what has no room. Every other kind (RNode,
KISS, AX.25, serial, pipe, Weave, UDP, AutoInterface) still holds up the node for as long as it takes.

Anyone whose packets are sent on over the radio can cause it, without meaning to: at LoRa speeds a full
packet takes seconds.

### Measured

One TCP connection that is sent 100 small packets a second, and one interface with a bit rate of 1200 bit/s
that is sent full packets (2.9 s each). Simulated time, real host code.

| Traffic to the slow interface | Effect on the TCP connection today |
| --- | --- |
| 1 packet a second | fine for 50 s, until the queue is full; then an average of 44 packets a second, with none at all in 39 of 70 seconds |
| 60 announces in 6 s, interface in internal mode | nothing from the 7th second on, except for a moment now and then, for 44 minutes |
| the same, `announce_cap` raised to 20 % | the same, from about the 4th minute on |

The announce cases have a cause of their own. The node already spaces announces by the configured share of
the bit rate (2 % by default, and not at all in internal mode). The host then spaces them again, always at
2 %. Where the two differ, announces pile up in the host's queue, and when it holds nothing else the
interface sends one announce a minute and the whole node waits for it.

### What the reference does

It never waits. `RNodeInterface.process_outgoing()` writes to the serial port at once; with flow control on it
appends to a list without a limit. There is no order of importance and no age limit. Our own firmware
does not wait either: it drops a packet when its radio queue is full, or after 60 seconds in it
(`RNC_LORA_TXQ_LIFE_MS`). The firmware needs no change.

## Goals

1. Traffic between other interfaces is not affected by a full queue.
2. One sender cannot take the whole of a slow interface from the others.
3. A radio does not spend air time on packets that nobody waits for any more.
4. No change on the wire, in the configuration file or to existing public functions and structs.

Not goals: an order of importance between kinds of packets, a longer queue, changes to the announce
rules in the node, and telling the sender that a packet was dropped (the protocol has no message for it).

## Design

**1. Wait only where waiting helps.** If a full packet takes longer than 50 ms at the interface's bit rate
(below 80 kbit/s: nearly every LoRa setting, KISS and AX.25), the host never waits for a place. For
all others the rule of the TCP connections applies: a quarter of a second, then a tenth of the time. It
is counted whenever the node waits for that interface, whatever the reason, so a device that stops
answering is covered too.

**2. Share a full queue by sender.** The sender is the interface a packet came in on. The node's
own packets are one sender, and announces released by the node's schedule are another. When the queue of
a slow interface is full, the sender with the most packets in it loses its newest one; if that is the sender
of the new packet, the new packet is dropped. The node's own packets do not make room for
others, as in the node's tables. Station identification, device commands and a packet already partly
written are never dropped.

**3. Send in turn.** A slow interface takes the next packet from the sender that was served longest ago. The
packets of one sender keep their order.

**4. Drop what is too old.** A packet that has waited 60 seconds, the firmware's value, is dropped instead
of sent. 32 full packets at 1200 bit/s are a wait of 90 seconds. A link request allows 6 seconds a hop, so
by then the sender has usually given up or sent again.

**5. Space announces once.** The host's own 2 % spacing goes; the node's remains.

### How it is built

- `src/node.c`: each queued event remembers the interface whose packet caused it, in an array beside the events.
  A new function, `rnc_node_event_source()`, gives it for the event polled last. Structs keep their layout,
  so the library's ABI number stays 4. The cost on a board is 4 bytes per event (8 events).
- `src/host_posix.c`: `host_frame` gets the sender and the time of queuing. `queue_packet()` applies
  rules 1 and 2, `flush_interface()` rules 3 to 5, and `egress_allowance()` covers all kinds.
- Dropped packets are counted in `dropped_packets`, as now. `tx_stalled` is set while an interface drops. One
  log line when dropping starts, not one per packet.

### Trial results

The same measurement with the rules in a trial copy. A quiet sender sends one small packet every 10 s
beside a flood, for 10 minutes. With each of the three sets of rules the TCP connection got all its traffic; today
it stops as described above.

| Flood to the slow interface | Today | Rules 1 and 5 only | Rules 1, 2, 4, 5 | All rules |
| --- | --- | --- | --- | --- |
| 1 packet a second | 28 of 60 arrive | 13 of 60 | 41 of 60 | 60 of 60 |
| 5 a second | 5 of 60 | 2 of 60 | 48 of 60 | 60 of 60 |
| 30 a second | 0 of 60 | 0 of 60 | 48 of 60 | 60 of 60 |

The column with rules 1, 2, 4 and 5 shows why sending in turn is needed: without it a quiet sender's packet waits behind the flood
until it is too old. The trial told senders apart by packet size and used a UDP interface with a low bit
rate. It did not cover a real radio, the part of rule 1 for fast interfaces, or transfers.

## Other ways considered

- **The TCP rule for every interface.** The smallest change, but a quarter of a second never frees a place on a
  radio, so the node would lose a tenth of its time for nothing. It does not share the queue.
- **Dropping the newest packet only** (rules 1 and 5). Keeps the node running, and lets any busy neighbour shut
  the others out of the radio.
- **A longer queue, or one without a limit as in the reference.** Moves the problem later and makes every packet
  wait longer: 32 packets are already 90 seconds.
- **Holding packets per interface.** The same as a longer queue.

## What changes for users

- A program that sends faster than the radio no longer has `rnc_node_send()` refused for that reason. Its packets
  are dropped and counted, and a receipt times out, as with the reference.
- Transfers over a slow interface rely on the receiver asking again. A transfer has at most 10 parts under
  way on a slow link, so one or two fit in the queue. Several at once will lose parts and repeat them.
- On interfaces in internal mode or with a raised `announce_cap`, announces go out as fast as configured. So
  far they were held to 2 %.

## Limits

- One connection that carries the traffic of many users counts as one sender.
- Someone with many connections to the node gets a share for each.
- Air time is still finite: a flood gets what the others leave. Only the other interfaces, and a share for each
  sender, are protected.

## As built

- **Rule 1, guessed bit rates.** KISS and AX.25 interfaces without a configured bit rate count as slow, and a serial
  line without one is judged by its baud rate. The host otherwise takes 10 Mbit/s for them.
- **Rule 1, what counts as waiting.** The host spaces packets by the bit rate. Below about 4 Mbit/s that counts against the
  quarter of a second. At the 10 Mbit/s guessed for TCP and UDP it does not: the next packet may go a millisecond
  later, so a busy connection loses nothing by it.
- **Rule 4, very slow radios.** The limit is 60 seconds or the time of four full packets, whichever is longer. It
  matters below 267 bit/s, where a transfer's smallest usual window would otherwise never fit.
- **Station identification.** The queue of a busy radio is full again before the call sign gets a place, so it was
  never sent for as long as the load lasted. It now takes the place of the busiest sender's newest packet, and goes
  out next.
- **Transfers.** 21 loads of three or four transfers at once at 1200 to 5469 bit/s, in simulated time: 67 of
  78 files complete with the old code and with the new one, in 6791 and 6556 seconds altogether. Single loads
  differ in both directions. One or two transfers at once take the same time as before, and so do three at
  250 kbit/s.

## Tests

Written first, and each seen to fail on today's code:

1. Slow interface full, TCP traffic complete; for RNode, KISS with flow control and a device that stops
   answering, and for a fast serial line that stops reading.
2. Announces with internal mode and with a raised cap do not stop the node, and go out at the configured share.
3. A quiet sender beside a flood: all its packets arrive, in order.
4. The node's own packets are not dropped for a neighbour's; commands, station identification and a partly
   written packet stay.
5. A packet older than 60 seconds is not sent.
6. Two transfers at once over a slow interface finish, and their time is compared with today's.
7. `rnc_node_event_source()` for each place where the node sends a packet.
8. The existing tests, the sanitizer and clang builds and the comparison with the reference.

Then, with separate approval for flashing, a run with two boards: a TCP peer floods the radio while another
exchanges messages over it.

## To decide

1. Rules 1 to 5 as a whole. Rules 1 and 5 alone would stop the node from hanging, but leave the radio open to
   being taken over by one neighbour. Recommended: all five, in one change.
2. The 60 second limit. Recommended, because the firmware already has it; the reference has none.
3. The node's own packets are never dropped for a neighbour's. Recommended, as in the node's tables. The
   price is that a large transfer by the node itself can fill the queue and leave no room for neighbours.

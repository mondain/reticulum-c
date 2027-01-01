# reticulum-c

**[Open the firmware installer](https://mondain.github.io/reticulum-c/)**

Flash supported ESP32 and nRF52840 boards over USB, download UF2 images, and
configure your node directly from your browser.

An independent, experimental C11 Reticulum SDK with packet/identity security,
authenticated links, Channels, Buffer streams, Resources, request/response
services and a bounded routing engine. The protocol core uses OpenSSL 3 and a
sans-I/O API. A separate optional POSIX host supplies interfaces and a node daemon.

Linux is the primary target, macOS second, Windows last. This project implements
a bounded subset. See [compatibility and current
evidence](COMPATIBILITY.md) before choosing a deployment.

## Build and test

Default host-build requirements: C11 compiler, CMake 3.16+, OpenSSL 3 development
files, and BZip2 development files for the compression-enabled build. With libdbus
development files and pkg-config (Linux), the host also reaches RNodes over Bluetooth LE
through BlueZ (`port = ble://`); without them, or with `-DRNC_BLE=OFF`, such a port is
refused. The static release builds do not include it. The portable
MCU core uses neither OpenSSL nor BZip2; select both `RNC_CRYPTO=portable` and
`RNC_PROFILE=mcu` as described below.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

The default library and tests have no Python/Rust/Go dependency. The optional
POSIX text peer has a process test using loopback TCP. Where sockets are
restricted, `ctest --test-dir build -LE network --output-on-failure` runs unit
and installed-consumer tests; that selection is not live network certification.

`-DRNC_SANITIZERS=ON` enables address/undefined sanitizers with GCC or Clang.
`-DBUILD_SHARED_LIBS=ON` selects a shared library. `-DBUILD_TESTING=OFF` disables
tests; `-DRNC_BUILD_EXAMPLES=OFF` disables the POSIX examples.
`-DRNC_BUILD_HOST=OFF` disables the POSIX host and daemon.
`-DRNC_COMPRESSION=OFF` removes BZip2 and rejects compressed transfers/streams.

`-DRNC_CRYPTO=portable` selects Monocypher and the built-in digest/AES backend
instead of OpenSSL for the core. POSIX host programs and OpenSSL-dependent tests
still require OpenSSL. `-DRNC_PROFILE=mcu` reduces capacities, defaults compression,
host programs and examples to off, and changes public structure sizes. Build the
library and all its consumers with the same profile; choosing the MCU profile
alone does not change the crypto backend.

Some tests drive real tools and need `bash` and `git`; they are skipped when
either is missing. The git tests use temporary directories under `$TMPDIR`
(`/tmp`) and loopback ports.

## Install and consume

```sh
cmake --install build --prefix "$PWD/out/sdk"
cmake -S tests/consumer -B out/consumer -DCMAKE_PREFIX_PATH="$PWD/out/sdk"
cmake --build out/consumer
ctest --test-dir out/consumer --output-on-failure
```

A consumer uses:

```cmake
find_package(reticulum_c 0.2 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE reticulum_c::reticulum_c)
```

Source integration also works with `add_subdirectory(PATH_TO_RETICULUM_C)` and
the same target. The install test moves the SDK before configuring a separate
consumer so source-tree paths cannot accidentally satisfy its dependencies.
OpenSSL Crypto and enabled BZip2 dependencies are resolved by the installed
package configuration. Link `reticulum_c::host` when using the POSIX host API.
Version 0.2 uses shared ABI 1: public packet/events grew for configurable MTUs.
Rebuild consumers; the installed package requires a matching minor version.

## POSIX node daemon

`reticulum-c-node` reads a Reticulum-style configuration. For a loopback TCP
router, create a configuration file containing:

```ini
[reticulum]
enable_transport = Yes
share_instance = No
[interfaces]
[[Local TCP]]
type = TCPServerInterface
enabled = Yes
listen_ip = 127.0.0.1
listen_port = 7778
```

```sh
./build/reticulum-c-node --config /path/to/config --check
./build/reticulum-c-node --config /path/to/config \
  --identity /path/to/private/identity --admin /path/to/private/admin.sock
```

The optional `--state FILE` selects the checkpoint path. The daemon provides
TCP/UDP/AutoInterface and serial/KISS/RNode adapters, signed route checkpoints
and authenticated shared-instance RPC. RNS 1.6 RPC uses MessagePack.
SIGHUP reloads configuration; SIGINT/SIGTERM
stop the daemon. Keep identity, checkpoint and admin paths in a private directory.
Actual radio and multicast deployment require separate hardware/network checks.

RNS 1.6 network stamps are on by default, as in the reference: the daemon
checks the stamps on announces, path requests and link requests, searches stamps for
its own destinations on background threads (saved beside the state file), and stamps
the path requests and link requests it sends; `--exampleconfig` lists every option.

**Since RNS 1.6.2 stamps are required by default, and the daemon follows.** It drops announces,
path requests and link requests that carry no stamp or one below its cost (23.5 for announces). These
stop getting through a daemon with default settings:

- RNS before 1.6 and reticulum-c before network stamps, which do not stamp;
- boards without a loaded stamp (`reticulum-c-flash --port DEVICE --stamp`, see [mcu/README.md](mcu/README.md));
- tools run with `--stamp-value 0` or a value below the required cost;
- your own programs made with the library, also those attached to the shared instance, unless they load a
  destination stamp and set a stamp provider for path requests (`examples/example_common.h` shows both).

The first announce and the first path request that a connection has dropped for this are logged as warnings, the
rest at debug level; `reticulum-c-ctl status -F` counts the announces while the connection lasts. To accept unstamped traffic, put this in the configuration:

```ini
[stamps]
enforce_stamps = No
```

The option works here. In the reference 1.6.2 it has no effect: a reference node of that version always
enforces. Programs made with the library (`rnc_node_new`) and the boards still accept unstamped traffic themselves.

The tools stamp, with the reference's values, so they work on a network that enforces:

- **Announces.** A listener (`reticulum-c-cp -l`, `-x -l`, `-sh -l`, `reticulum-c-git`) searches a stamp of
  value 25 on one thread per core and announces once it has it: seconds on a desktop, longer on a small
  board. It is saved in `<identity file>.stamps`, so later runs start at once. `reticulum-c-ctl id --announce`
  does the same before it announces.
- **Path requests.** `cp`, `x`, `sh`, the git tools and `ctl` stamp them at 15.8, which takes milliseconds.
- **Settings.** `--stamp-value N` (`cp`, `x`, `sh`, `git`, `ctl`) or the environment's `RNC_STAMP_VALUE`
  (also read by `git-remote` and `git-admin`) sets the announce value. 0 turns the tool's announce and path
  request stamping off. Link request stamps are separate and unaffected: every link request is stamped, at
  12.5 when the destination announced no cost of its own.

A stamped path request uses the 64 byte form of RNS 1.6; an RNS 1.5.5 transport node forwards it. A
stamped announce carries 18 more bytes of app data, which software older than 1.6 does not strip.

A TCP client names a tunnel when it connects, so the server can restore the paths it learned once the
client returns. As in RNS 1.6, that packet also says which implementation and version the node runs,
whether it transports and what stamps it requires; a server answers with its own, and
`reticulum-c-ctl status -T` shows what the other end said. A server running RNS 1.5 refuses the longer
packet, so tunnels to it are lost unless the client's interface says `tunnel_extension = No`.

`reticulum-c-ctl status -F` shows the traffic each interface discarded (duplicates, stale or rejected
announces, malformed packets), `-t` adds running totals, and with `-l` the totals say how much was link
traffic. As in RNS 1.6, discarded bytes are not counted as received.

## Examples

Small programs in `examples/example_*.c`, built as `reticulum-c-example-*`. Each file starts with its
usage. Where the table says "interoperates", the example has been run against that reference program.
They stamp what they announce and ask for, as the tools do: the first start of one that announces takes seconds.

| Example | Shows | Against the reference |
| --- | --- | --- |
| `announce` | Announcing, and listening for announces | own destination names, not run against it |
| `broadcast` | A PLAIN destination between directly connected peers | interoperates with Broadcast.py |
| `group` | A GROUP destination with a shared key file | interoperates with its `Destination` (it has no example) |
| `echo` | Encrypted packets with delivery proofs | interoperates with Echo.py |
| `ratchets` | The same with ratchets, for forward secrecy | interoperates with Ratchets.py |
| `link` | An encrypted link, lines both ways | interoperates with Link.py |
| `identify` | Identifying over a link, with an allow list | interoperates with Identify.py |
| `channel` | Typed, reliable messages over a link | interoperates with Channel.py |
| `buffer` | A byte stream over a link | interoperates with Buffer.py |
| `request` | A request/response service over a link | own destination names, not run against it |

## Tools

Built with the examples (`-DRNC_BUILD_EXAMPLES=ON`, the default). Each attaches
to a running node daemon over TCP (`--connect HOST:PORT`) and speaks the
reference's wire protocol; the reference tool they correspond to is in brackets.

| Tool | Reference | Purpose |
| --- | --- | --- |
| `reticulum-c-node` | rnsd | Node daemon: interfaces, transport, shared-instance RPC |
| `reticulum-c-ctl` | rnstatus, rnpath, rnid | Status, paths, blackholes, identities |
| `reticulum-c-cp` | rncp | File transfer |
| `reticulum-c-x` | rnx | Remote command execution |
| `reticulum-c-sh` | rnsh | Remote shell |
| `reticulum-c-rnodeconf` | rnodeconf | RNode information and configuration |
| `reticulum-c-git` | rngit node | Git repository node: serves repositories, forks, mirrors, releases, work documents, statistics and nomadnet pages |
| `reticulum-c-git-remote` | git-remote-rns | `git clone rns://DESTINATION/GROUP/REPO` (install under that name) |
| `reticulum-c-git-admin` | rngit create, fork, mirror, sync, perms, release, work | Management of repositories on a node |
| `reticulum-c-git-cs` | rngcs | Sign and verify git commits with a Reticulum identity |

Usage, options, differences and test evidence for each are in
[COMPATIBILITY.md](COMPATIBILITY.md); the source of each is one file in
`examples/`. A quick git example, with a node daemon listening on 7778:

```sh
reticulum-c-git --connect 127.0.0.1:7778 --config ~/.rngit     # prints the destination
export RNGIT_CONNECT=127.0.0.1:7778
git clone rns://DESTINATION/GROUP/REPO                          # needs git-remote-rns on PATH
reticulum-c-git-admin create rns://DESTINATION/GROUP/NEW
```

## Releases

Pushing a tag `vX.Y.Z` (it must match the project version in `CMakeLists.txt`;
`-rc1` style suffixes make a pre-release) runs the Release workflow, which
builds, tests and publishes self-contained Linux archives: musl, fully static,
with OpenSSL and bzip2 linked in, so nothing needs installing on the device.

| Archive | Runs on |
| --- | --- |
| `linux-x86_64-musl` | PCs, servers, virtual machines |
| `linux-aarch64-musl` | Raspberry Pi 3/4/5 and Zero 2 with a 64-bit OS, Jetson, Orange Pi and similar |
| `linux-armv7-musl` | Raspberry Pi 2/3/Zero 2 with a 32-bit OS and similar |
| `linux-armv6-musl` | Raspberry Pi Zero and 1 (also runs on the armv7 boards) |

Each holds `bin/` (the node daemon and the tools above), `include/` and `lib/`
(static libraries, OpenSSL and bzip2 for static linking, a CMake package),
`BUILDINFO` and the documentation; `SHA256SUMS` accompanies the release. To link
the SDK from CMake use `-DCMAKE_PREFIX_PATH=<unpacked directory>
-DOPENSSL_USE_STATIC_LIBS=ON`. The workflow can also be run by hand for a trial
build that only keeps the archives as workflow artifacts. Microcontroller boards
are covered by the firmware archives described below.

## Microcontroller boards (ESP32 and nRF52)

The `mcu/` directory builds the SDK core, with no OpenSSL, for microcontrollers:
a portable crypto backend (`-DRNC_CRYPTO=portable`, Monocypher plus our own
SHA-256, HMAC, HKDF and AES-256-CBC) and a small capacity profile
(`-DRNC_PROFILE=mcu`: MTU 500, small tables; about 87 KB of host-measured heap for
a node with two links and a responder; at least 12 KB of task stack, with 16 KB
allocated by the PlatformIO builds). A portable example application
(`mcu/app`) is a Reticulum node that speaks HDLC over a serial port, announces
itself and answers `/echo` and `/info`; it runs on the board and, unchanged, on
the host, where a test drives it through a real `reticulum-c-node`.

| Boards | Build | Release archive |
| --- | --- | --- |
| Heltec WiFi LoRa 32 V2, other ESP32 | ESP-IDF (`mcu/build-esp-idf.sh`) | `mcu-esp-idf-esp32` |
| Heltec WiFi LoRa 32 V3, other ESP32-S3 | ESP-IDF | `mcu-esp-idf-esp32s3` |
| Heltec V3/V2, T-Beam v1.0/v1.1, Supreme SX1262, LilyGo T3-S3 SX1262 | PlatformIO/Arduino (`mcu/build-platformio.sh`) | `mcu-<board>` |
| RAK4631, Heltec T114, LilyGo T-Echo (nRF52840) | PlatformIO/Arduino | `mcu-<board>` |

The table describes the current source and packaging targets; older release tags
can predate board support. Use the browser installer for the displayed, exact
source revision, or check a release's asset list before choosing its archive.

Each firmware archive holds the flashable files and flash instructions; the
ESP-IDF component and PlatformIO library are also released as source archives
for use in your own firmware. `mcu/README.md` and `mcu/platformio/README.md`
cover prerequisites, building, flashing and wiring a board to a node daemon.
Network and radio. ESP32 and ESP32-S3 firmware can join a network over Wi-Fi as
a TCP client of any node. A board can also carry a LoRa radio (SX1262/SX1268 or
SX1276 families) speaking the RNode air format, as a standalone leaf node
(`lora.mode leaf`) or as a gateway between its serial/Wi-Fi link and LoRa
(`lora.mode gateway`, the only mode with transport on). Wi-Fi credentials and
radio settings are provisioned at run time (serial console or
`mcu/tools/wifi-config.sh`); release images contain none. The radio is off until
mode, frequency, bandwidth, spreading factor, coding rate and power are all set:
there are no transmit defaults, the hourly airtime budget defaults to 1%, and the
operator is responsible for legal frequency, power and duty cycle. The ESP-IDF
release images are generic and select no radio board; the nine PlatformIO
archives include the board's pin table. Board pin tables are in
`mcu/radio/README.md`; the Supreme SX1262 has a dedicated PlatformIO target
with AXP2101 radio power control. T-Beam v1.2 and Supreme LR1121 are unsupported.

Hardware evidence: a LilyGo T-Echo leaf and T-Beam Supreme SX1262 gateway have
exchanged packets at 915 MHz, BW 125 kHz, SF8, CR 4/5 and 0 dBm. A host client
reached the T-Echo through USB, the Supreme and LoRa, verified a 10-byte `/echo`
reply and received `/info` (three hops). This is a bench check, with one request
retry; range, long-running load and stock RNode interoperability remain untested.
Since then the same boards and a XIAO nRF52840 with Wio-SX1262 have been run as RNodes, driven by this project's node
and the reference, including through a Raspberry Pi gateway reached over Wi-Fi HaLow; the dated results are in
[mcu/README.md](mcu/README.md), "Bench record". Other boards still have build/model coverage only. AES uses software tables,
the T-Deck has no PlatformIO target, and the nRF52 board definitions derive from
the Adafruit Feather nRF52840.

## Browser firmware installer

[Install and configure firmware](https://mondain.github.io/reticulum-c/) over USB.
Choose the exact board and radio variant. ESP32 boards use browser flashing with
SHA-256 download checks and MD5 flash readback. nRF52840 boards use acknowledged,
application-only serial DFU; UF2 downloads are also available. Keep-identity mode
is the default. ESP32 factory erase requires a separate confirmation.

The setup wizard uses the firmware's `rnc-config` console, not RNode EEPROM
provisioning. It reads saved settings before enabling edits and never enables
LoRa automatically. Frequency and power must be chosen explicitly. Wi-Fi
passwords are not stored by the page. Browser flashing requires HTTPS and a
browser with Web Serial support; downloads remain available without it.

The same page can give a board its RNS 1.6 destination stamp: "Stamp this board" reads
the board's stamp material, searches the proof of work in your browser (seconds to a
minute; the board never searches) and stores the result. `reticulum-c-flash --port
DEVICE --stamp` does the same from a terminal.

The PlatformIO firmware also has an `rnode` mode (`set mode rnode`, or "Run as: RNode modem" in the setup form): the board becomes a LoRa modem that Sideband, rnsd or another Reticulum host drives over USB, or over Bluetooth LE once a six digit PIN is set (`set ble.pin`), with the RNode protocol. On a LilyGo T-Echo it has been driven over USB by this project's host RNode adapter and, over Bluetooth LE, from a Linux PC (BlueZ). Sideband on one Android phone connected to it over Bluetooth LE in a single session, and the T-Echo then counted two packets received and two sent over the air with a T-Beam Supreme. A PIN pairs one device; a new PIN is needed for another one. To connect Sideband: set `ble.pin`, pair the phone with that PIN in Android's Bluetooth settings, turn on "Connect using Bluetooth" and "Device requires BLE" in Sideband and restart it (Sideband's plain "Bluetooth" option is classic Bluetooth and cannot see this board). Not yet verified: that Sideband displays the announces the board receives, reconnecting repeatedly, other phones, rnsd, the reference RNodeInterface in its own Bluetooth mode (over USB it configured a T-Echo and sent announces with its default timing; through a Bluetooth bridge only once its 0.25 second readback wait was lengthened; see `mcu/README.md`), range, and Sideband with the ESP32 Bluetooth transport (a T-Beam Supreme was paired and driven from a Linux PC). The board runs no Reticulum node of its own in this mode, so it announces nothing and its own packet counters stay at 0 until a host drives it; see `mcu/README.md`.

The Pages workflow builds all nine board variants from the displayed source
commit, validates flash layouts and checksums, and retains up to five versions.
Only a T-Echo, a T-Beam Supreme, a XIAO nRF52840 with Wio-SX1262 and a Heltec V3 have radio bench evidence. This does not
establish long-running, range, or stock RNode radio interoperability.

To preview locally, build firmware with `mcu/build-platformio.sh`, then:

```sh
npm --prefix web ci
npm --prefix web test
npm --prefix web run build
python3 .github/scripts/build-web-flasher.py \
  --firmware-root mcu/out/platformio --site-dir web/dist \
  --version local --commit "$(git rev-parse HEAD)" --allow-development --require-all
npm --prefix web run preview
```

Browser regressions run with `npm --prefix web run test:ui` after staging the
catalogue. Use `npx playwright install chromium` inside `web/` for the test browser.

## Generic C text example

This example is independent of any chat application protocol. It carries text
as Channel type `0x0101` in destination namespace `reticulum_c.text.v1`.

```sh
mkdir -p out/state
./build/reticulum-c-text listen 7778 out/state/alice.key
# In another terminal; append Alice's printed destination to pin her:
./build/reticulum-c-text connect 127.0.0.1 7778 out/state/bob.key ALICE_DEST_HEX
```

Wait for `Link active` and `Authenticated peer:` on both sides. Type a line and
observe received text and separate signed delivery confirmations. Both modes
accept an optional destination pin; without one the first valid announce
selects the peer. Signed discovery alone is not an external trust decision.
The initiator proves its identity, and the host binds it to the selected peer
announce before allowing application data.

The listener binds loopback; `listen 0 KEYFILE` reports an ephemeral port.
`/announce` reannounces. Lines are limited to 425 bytes; oversize lines are
rejected in full. A bounded 16-line outbox retains data while the two-message
Channel send window is busy. Queue exhaustion fails the connection. Stdin EOF
continues receiving; Ctrl+C/SIGTERM attempt a close with a 200 ms flush budget.
Pending application text is not guaranteed to drain during shutdown.

Keys are raw 64-byte private identities, created exclusively with mode 0600.
Existing files must be regular, owned by the effective user, exactly 64 bytes,
and inaccessible to group/others. Symlinks/FIFOs are rejected. Keep keys outside
source control. See [the API contract](API.md) for host integration and identity
versus application authorization.

## Independent interoperability oracles

Tests are authored in C. Optional oracles are unmodified external projects;
they are not dependencies of the library or installed SDK. Builds never download
an oracle automatically. Exact revisions and limitations are in
[PROVENANCE.md](PROVENANCE.md).

For upstream RNS 1.6.2, prepare its checkout and a Python environment containing
cryptography and pyserial 3.5, then:

```sh
cmake -S . -B build-rns -DRNC_INTEROP_TESTS=ON \
  -DRNC_REFERENCE_DIR=/absolute/path/to/Reticulum \
  -DPython3_EXECUTABLE=/absolute/path/to/oracle-venv/bin/python
cmake --build build-rns
ctest --test-dir build-rns -L reticulum_interop --output-on-failure
```

`RNC_INTEROP_PYTHONPATH` optionally adds dependency directories. The C harness
runs unmodified `Examples/Channel.py` as each protocol role, directly and through
two C routers. A large-MTU case exchanges a 1024-byte Channel message. A loss case drops
one data packet and one proof, requiring retransmission and single delivery.
The oracle uses type `0x0101` and a MessagePack payload; it is distinct from the
text peer's raw application payload despite using the same Channel type value.
Additional C/CPython fixtures compare Resource/service wire behavior and
security/RPC primitives. These differential fixtures are distinct from live
process interoperability; use the test labels and compatibility record.

For the pinned Leviculum oracle, build its external FFI library and generated
header for a glibc Linux target. Its shared-library SONAME must resolve in its
library directory. Configure `RNC_LEVICULUM_TESTS=ON`,
`RNC_LEVICULUM_REFERENCE_DIR` and `RNC_LEVICULUM_LIBRARY`. The optional C harness
uses its C API and raw-bytes Channel type 0. The CI workflow records the exact
build and runs both roles plus a loss case. Tests require loopback sockets.

## Scope

Implemented: X25519/Ed25519 identities, HKDF-SHA256/AES-256-CBC/HMAC-SHA256,
SINGLE encryption, destination hashes, HEADER_1/HEADER_2 packet codecs, HDLC,
ordinary announce creation and ordinary/ratcheted verification, authenticated
links with initiator identity proofs, keepalives/close/timeouts, typed reliable
Channels with bounded queues, ordering, duplicates and fresh-IV retries; IFAC,
ratchet lifecycle/encryption, GROUP/PLAIN primitives, path discovery/forwarding,
Buffer streams, segmented Resources, request/response services, configurable
MTUs up to 4096, optional POSIX interfaces and persistent node state;
request/response responders and requesters (including file responses with
metadata and deferred replies); interfaces for TCP, UDP, Auto, serial, KISS,
AX.25, Pipe, RNode (single, multi and WiFi), I2P (SAM) and Weave; the management
plane (blackholes, discovery, remote management); and the tools above, among
them a port of `rngit`. Interface and tool coverage and every known difference
are in [COMPATIBILITY.md](COMPATIBILITY.md) and
[docs/spec-gap-list.md](docs/spec-gap-list.md).

Defaults remain MTU 500 and a two-message initial Channel TX window. The
implementation does not claim complete RNS API/configuration compatibility.
Hardware evidence is limited to the short bench runs and flashing
checks described above. Other radio boards, Windows, codecs and media devices
have no execution evidence here.
Keepalives provide unauthenticated liveness, not identity.
SINGLE datagrams alone do not authenticate a sender or prevent replay.

MIT licensed; see [LICENSE](LICENSE) and [provenance](PROVENANCE.md).

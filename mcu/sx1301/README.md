# SX1301 concentrator as an RNode (Bobcat Miner 300)

`reticulum-c-rnode-sx1301` makes an SX1301/SX1257 concentrator act as an RNode on a pseudo terminal, as
`reticulum-c-rnode-sx1302` does for the newer chip (`mcu/sx1302`). Written for the N3204S card in the Bobcat
Miner 300, board G280, US915 version, running a mainline Linux. Any RNode host drives it: `reticulum-c-node`
with `type = RNodeInterface`, or the reference `rnsd`.

```text
reticulum-c-node / rnsd --RNode KISS--> pty --> rnc_rnode --> rnc_lora_if --> rnc_sx1301 --> libloragw --> SX1301
```

The program (`mcu/concentrator/rnode_concentrator.c`) is the SX1302's; `conc_sx1301.c` holds this card's options
and `rnc_sx1301.c` drives the chip. The two Semtech libraries share their symbol names, so each chip has its own
program.

## Tested on hardware

On 2027-01-01, on a Bobcat Miner 300 G280 (kernel 6.18, lora_gateway a955619) with a XIAO nRF52840 Wio-SX1262 in RNode
mode as the other end, same room, 915 MHz, 500 kHz, SF8, CR 4/5:

| Test | Result |
|---|---|
| 100 packets of 60 bytes each way, 0 dBm | 100 and 100 received; RSSI -53 dBm at the card, -44 dBm at the XIAO |
| 10 packets of 500 bytes each way | 10 and 10 received |
| Output at 0, 10 and 20 dBm, by the XIAO's RSSI | -44, -35 and -25 dBm |
| 16 KiB file each way through `reticulum-c-node` | Identical, 31 and 33 s |
| The card cut off from the SPI bus for 60 s | Running again 38 s after it was back |
| The program frozen (SIGSTOP), as a service with the settings below | Replaced by systemd after 31 s, radio on after 35 s |

Not tested: other bandwidths and spreading factors, powers above 20 dBm, range, long runs, and the reference `rnsd`.

CI builds none of this, as it needs the library: run `ctest -L sx1301` after a change here. Those tests use the
real library up to opening the SPI device, a stand-in for it in the driver tests, and a real `reticulum-c-node`
on the program's pty with a card that fails to start and one that stops answering.

## How the concentrator is used

As a single-channel radio, like an RNode: radio 0 sits 300 kHz below the frequency and only the "LoRa standard"
channel (IF 8) is on, at the exact bandwidth and spreading factor the host sets. Private sync word (0x12),
explicit header, CRC on, standard IQ.

Radio 1 supplies the chip's clock, so it is enabled as well, without transmit. With it off the card starts
without an error and receives nothing.

If the card does not start, stops answering or cannot end three transmissions in a row (checked every 10 s), the
program stays up and tells the host the radio is off. When the host next asks for the radio (`reticulum-c-node` asks
about once a second), it turns the card's power off and on and starts it again. After a failed start it waits at
least 5 s before the next, then 10, 20, 40 and 60 s. The pty is there before the card is first started, because
`reticulum-c-node` gives up for good on a port that is missing when it starts.

Limits, from the chip or the library:

- Bandwidths 125, 250 and 500 kHz and spreading factors 7 to 12 only.
- No carrier sense: the library does not show preamble detection, so before sending it waits a random time
  without listening. It cannot hear while it sends.
- Starting takes about three seconds and blocks. Changing the frequency, bandwidth, spreading factor or power
  restarts the card. Give the host's setting at launch (`--freq --bw --sf --txp`), so that the host is answered at once.
- Power: -6 to 26 dBm, from the card's factory gain table. A power between two entries uses the lower one, and the
  program says so. The output was not measured.

A setting the card cannot do is refused, and the log says which one and what the card takes.

## Build

The SPI device is fixed in Semtech's library. The card is on `/dev/spidev1.0`, so change that line first:

```sh
git clone https://github.com/Lora-net/lora_gateway ~/lora_gateway
git -C ~/lora_gateway checkout a955619      # 5.0.1
sed -i 's#"/dev/spidev0.0"#"/dev/spidev1.0"#' ~/lora_gateway/libloragw/src/loragw_spi.native.c
make -C ~/lora_gateway/libloragw libloragw.a
cmake -S . -B build -DRNC_SX1301_HAL=$HOME/lora_gateway
cmake --build build --target reticulum-c-rnode-sx1301
```

## Wiring

| Signal | Bobcat Miner 300 G280 | Option |
|---|---|---|
| SPI | `/dev/spidev1.0` | fixed in the library |
| Card power, high = on | `/dev/gpiochip3` line 7 | `--gpiochip`, `--power` |
| Reset, high = reset | `/dev/gpiochip3` line 8 | `--reset` |

The library prints a line for every packet sent on stdout; the program's own messages go to stderr. As a service,
set `StandardOutput=null`, `Restart=always`, `WatchdogSec=30` and `WatchdogSignal=SIGKILL`: the program reports to systemd
once a second (`WATCHDOG=1`), so that one that hangs is restarted too, not only one that ends.

The program drives both lines itself, and releases the reset line after the pulse as the factory software did.
`--no-reset` leaves them alone.

## Run

Attach the LoRa antenna before power is applied.

```sh
sudo build/reticulum-c-rnode-sx1301 --link /run/rnode-sx1301 \
     --freq 915000000 --bw 500000 --sf 8 --cr 5 --txp 20 -v
```

Then in the node's configuration, with the same radio settings:

```ini
  [[LoRa]]
    type = RNodeInterface
    enabled = yes
    port = /run/rnode-sx1301
    frequency = 915000000
    bandwidth = 500000
    txpower = 20
    spreadingfactor = 8
    codingrate = 5
```

Nothing is transmitted until the host has set every radio setting and turned the radio on. The airtime budget
defaults to 1 % per hour (`--airtime`). Frequency, power and duty cycle are the operator's responsibility; nothing
here checks them against a regional plan.

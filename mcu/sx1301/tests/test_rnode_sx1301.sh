#!/usr/bin/env bash
# The SX1301 RNode program with a stand-in card, driven by a real reticulum-c-node over its pty:
#   test_rnode_sx1301.sh PROGRAM NODE CTL
# A card that fails its first two starts still ends with the interface up; a node stopped in the
# middle of a transmission leaves the next one working; a card that stops answering is restarted;
# the service manager hears from the program while it works, and no longer once it hangs.
set -u
PROGRAM=$1 NODE=$2 CTL=$3
T=$(mktemp -d) || exit 1
program= node= manager=
cleanup() {
  [ -n "$node" ] && kill "$node" 2>/dev/null
  rm -f "$T/hang"
  [ -n "$program" ] && kill "$program" 2>/dev/null
  [ -n "$manager" ] && kill "$manager" 2>/dev/null
  wait 2>/dev/null
  rm -rf "$T"
}
trap cleanup EXIT
fail() {
  echo "FAIL: $*"
  echo "--- card"; cat "$T/log" 2>/dev/null
  echo "--- program"; tail -20 "$T/program.log"
  echo "--- node"; grep -v '^announce' "$T/node.log" | tail -20
  exit 1
}
count() { grep -c "$1" "$T/log" 2>/dev/null; }
# wait_for SECONDS WHAT COMMAND...
wait_for() {
  local end=$((SECONDS + $1)) what=$2
  shift 2
  until "$@"; do
    [ $SECONDS -lt $end ] || fail "no $what"
    sleep 0.2
  done
}
ctl() { "$CTL" "$1" --config "$T/config" --identity "$T/id" "${@:2}" 2>/dev/null; }
up() { ctl status | grep -A1 'LoRa test' | grep -q 'Status *: Up'; }
more() { [ "$(count "$1")" -gt "$2" ]; }
start_node() {
  "$NODE" --config "$T" --identity "$T/id" --state "$T/state" >> "$T/node.log" 2>&1 &
  node=$!
}
stop_node() {
  kill -INT "$node"
  wait "$node" 2>/dev/null
  node=
}

cat > "$T/config" <<CONFIG
[reticulum]
enable_transport = No
share_instance = Yes
instance_name = sx1301-test-$$

[interfaces]
  [[LoRa test]]
    type = RNodeInterface
    enabled = yes
    port = $T/radio
    frequency = 915000000
    bandwidth = 500000
    txpower = 20
    spreadingfactor = 8
    codingrate = 5
CONFIG

# stands in for systemd: one line in `alive` for every message
python3 -c '
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind(sys.argv[1] + "/notify")
while True:
    m = s.recv(256).decode()
    with open(sys.argv[1] + "/alive", "a") as f:
        f.write(m + "\n")
' "$T" &
manager=$!
wait_for 5 "socket of the stand-in service manager" test -S "$T/notify"
alive() { grep -c '^WATCHDOG=1$' "$T/alive" 2>/dev/null; }
heard() { [ "$(alive)" -gt "$1" ]; }

NOTIFY_SOCKET=$T/notify FAKE_LGW_DIR=$T FAKE_LGW_START_FAILS=2 FAKE_LGW_TX_POLLS=100 "$PROGRAM" --no-reset --link "$T/radio" \
  --freq 915000000 --bw 500000 --sf 8 --cr 5 --txp 20 --airtime 100 > "$T/program.log" 2>&1 &
program=$!
wait_for 5 "first start of the card" more '^start' 0
grep -q 'link=0' "$T/log" && fail "the card was started before the link existed"
kill -0 "$program" 2>/dev/null || fail "the program ended after a failed start"

# settings the card cannot do, as a host sends them: SF6, 27 dBm, 433 MHz, 62.5 kHz; then "host leaves"
refused() { grep -q "refused: $1" "$T/program.log"; }
for round in 1 2; do
  printf '\xC0\x04\x06\xC0\x03\x1B\xC0\x01\x19\xCF\x0E\x40\xC0\x02\x00\x00\xF4\x24\xC0\x0A\xFF\xC0' > "$T/radio"
  sleep 0.3
done
for reason in "spreading factor 6" "27 dBm" "433000000 Hz" "bandwidth 62500 Hz"; do
  wait_for 3 "reason in the log for $reason" refused "$reason"
done
[ "$(grep -c 'refused: ' "$T/program.log")" = 4 ] || fail "a refusal is logged more than once"
timeout 0.5 cat "$T/radio" > /dev/null # the replies
echo "ok: refused settings are logged"

start_node
wait_for 40 "interface after two failed starts" up
[ "$(count 'start fail')" = 2 ] && [ "$(count 'start good')" = 1 ] || fail "starts of the card"
echo "ok: up after two failed starts"

ctl path -w 1 00112233445566778899aabbccddeeff > /dev/null &
wait_for 10 "transmission" more '^send' 0
stop_node
sent=$(count '^send')
start_node
wait_for 15 "interface after a node restart" up
ctl path -w 1 ffeeddccbbaa99887766554433221100 > /dev/null &
wait_for 15 "transmission after a node restart" more '^send' "$sent"
[ "$(count '^start')" = 3 ] || fail "the node's restart restarted the card"
echo "ok: the node restarted during a transmission"

touch "$T/dead"
wait_for 15 "restart of a card that stopped answering" more '^start' 3
wait_for 60 "interface after the card's restart" up
sent=$(count '^send')
ctl path -w 1 0123456789abcdef0123456789abcdef > /dev/null &
wait_for 15 "transmission after the card's restart" more '^send' "$sent"
echo "ok: a card that stopped answering was restarted"

wait_for 5 "sign of life" heard 0
wait_for 5 "further sign of life" heard "$(alive)"
touch "$T/hang"
wait_for 20 "hanging program" test -e "$T/hanging"
sleep 1 # what was sent before is written down by now
silent=$(alive)
sleep 3
[ "$(alive)" = "$silent" ] || fail "signs of life from a program that hangs"
rm "$T/hang"
wait_for 5 "sign of life after the hang" heard "$silent"
echo "ok: signs of life stop when the program hangs"

kill "$program"
wait "$program" || fail "exit status of the program"
program=
[ -e "$T/radio" ] && fail "the link is still there"
echo "ok: clean end"

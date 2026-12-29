#!/usr/bin/env bash
# Packet-loss recovery check on one machine. Streams 300 test-pattern frames
# over loopback while the client drops LOSS% of datagrams at random, once with
# recovery (freeze + keyframe request) and once without, then checks a client
# that joins mid-stream gets a picture quickly.
# Usage: scripts/loss_test.sh [path/to/AetherClient]   (env: LOSS=2 PORT=5066)
set -euo pipefail
BIN="${1:-build/AetherClient}"
PORT="${PORT:-5066}"
LOSS="${LOSS:-2}"
LOG_DIR="$(mktemp -d)"
fail() { echo "FAIL: $*"; echo "logs in $LOG_DIR"; exit 1; }

stream() {  # $1 = name, rest = extra flags for both sides
  local name="$1"; shift
  "$BIN" --client --headless --port "$PORT" --idle-timeout 2 --loss "$LOSS" --loss-seed 7 "$@" \
    > "$LOG_DIR/$name-client.log" 2>&1 &
  local c=$!
  sleep 0.3
  "$BIN" --host 127.0.0.1 --port "$PORT" --frames 300 "$@" > "$LOG_DIR/$name-host.log" 2>&1
  wait "$c" || fail "$name client exited with an error"
  echo "== $name"
  grep -E "^(Client done|Simulated|Loss recovery)" "$LOG_DIR/$name-client.log"
  grep -E "^Host done" "$LOG_DIR/$name-host.log"
}

stream recovery
stream no-recovery --no-recovery

line=$(grep "^Loss recovery" "$LOG_DIR/recovery-client.log")
losses=$(sed -E 's/.*: ([0-9]+) losses.*/\1/' <<<"$line")
recovered=$(sed -E 's/.*losses, ([0-9]+) recovered.*/\1/' <<<"$line")
[ "$losses" -gt 0 ] || fail "no losses happened; raise LOSS"
# The last loss may still be unrecovered when the host stops.
[ $((losses - recovered)) -le 1 ] || fail "$recovered of $losses losses recovered"
median=$(sed -nE 's/.*clean picture median ([0-9.]+) ms.*/\1/p' <<<"$line")
awk -v m="$median" 'BEGIN { exit !(m < 250) }' || fail "median recovery $median ms (expected < 250)"
grep -q "keyframes forced" "$LOG_DIR/recovery-host.log" || fail "host summary missing"

# Late join: the host is already streaming when the client starts.
"$BIN" --host 127.0.0.1 --port "$PORT" --frames 150 > "$LOG_DIR/join-host.log" 2>&1 &
h=$!
sleep 0.45
"$BIN" --client --headless --port "$PORT" --idle-timeout 2 > "$LOG_DIR/join-client.log" 2>&1
wait "$h"
first=$(sed -nE 's/^Time to first picture: ([0-9.]+) ms.*/\1/p' "$LOG_DIR/join-client.log")
[ -n "$first" ] || fail "late-joining client never decoded a frame"
echo "== late join: first picture after $first ms"
awk -v m="$first" 'BEGIN { exit !(m < 300) }' || fail "late join took $first ms (expected < 300)"

echo "PASS: recovered $recovered of $losses losses at $LOSS% loss, median ${median} ms (logs in $LOG_DIR)"

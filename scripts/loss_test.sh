#!/usr/bin/env bash
# Packet-loss recovery check on one machine. Streams 300 test-pattern frames
# over loopback while the client drops LOSS% of datagrams at random (and, with
# RTT set, holds every datagram RTT ms to simulate a round trip), in four modes:
#   nack          resend missing chunks first, keyframe request as fallback (default)
#   keyframe-only client --no-nack: freeze + keyframe request on every loss
#   fallback      host --no-retransmit: NACKs go unanswered, so the keyframe path must take over
#   no-recovery   both sides --no-recovery: decode through loss (the original behaviour)
# then checks a client that joins mid-stream gets a picture quickly.
# Usage: scripts/loss_test.sh [path/to/AetherClient]   (env: LOSS=2 RTT=0 PORT=5066)
set -euo pipefail
BIN="${1:-build/AetherClient}"
PORT="${PORT:-5066}"
LOSS="${LOSS:-2}"
RTT="${RTT:-0}"
LOG_DIR="$(mktemp -d)"
fail() { echo "FAIL: $*"; echo "logs in $LOG_DIR"; exit 1; }

stream() {  # $1 = name, $2 = extra client flags, $3 = extra host flags
  local name="$1" cflags="$2" hflags="$3"
  # shellcheck disable=SC2086
  "$BIN" --client --headless --port "$PORT" --idle-timeout 2 --loss "$LOSS" --loss-seed 7 --rtt "$RTT" $cflags \
    > "$LOG_DIR/$name-client.log" 2>&1 &
  local c=$!
  sleep 0.3
  # shellcheck disable=SC2086
  "$BIN" --host 127.0.0.1 --port "$PORT" --frames 300 $hflags > "$LOG_DIR/$name-host.log" 2>&1
  wait "$c" || fail "$name client exited with an error"
  echo "== $name"
  grep -E "^(Client done|Simulated|Loss recovery|Retransmission|Capture-to-decode)" "$LOG_DIR/$name-client.log"
  grep -E "^Host done" "$LOG_DIR/$name-host.log"
}
field() { sed -nE "s/$2/\1/p" "$LOG_DIR/$1-client.log" | head -1; }
losses() { field "$1" '^Loss recovery.*: ([0-9]+) losses.*'; }
recovered() { field "$1" '^Loss recovery.*losses, ([0-9]+) recovered.*'; }

stream nack "" ""
stream keyframe-only "--no-nack" ""
stream fallback "" "--no-retransmit"
stream no-recovery "--no-recovery" "--no-recovery"

# Keyframe path (with and without NACKs in front of it): every loss recovers
# (the last one may still be open when the host stops), quickly.
for m in keyframe-only fallback; do
  l=$(losses $m); r=$(recovered $m)
  [ "$l" -gt 0 ] || fail "$m: no losses happened; raise LOSS"
  [ $((l - r)) -le 1 ] || fail "$m: $r of $l losses recovered"
done
kf_median=$(field keyframe-only '.*clean picture median ([0-9.]+) ms.*')
awk -v m="$kf_median" 'BEGIN { exit !(m < 250) }' || fail "keyframe-only median recovery $kf_median ms (expected < 250)"
grep -q "keyframes forced" "$LOG_DIR/keyframe-only-host.log" || fail "host summary missing"

# NACK: at most half as many freezes as keyframe-only, and it actually repaired frames.
nl=$(losses nack); kl=$(losses keyframe-only)
[ $((nl * 2)) -le "$kl" ] || fail "nack: $nl freezes vs $kl keyframe-only (expected at most half)"
repaired=$(field nack '^Retransmission.* ([0-9]+) late frames repaired.*')
[ "${repaired:-0}" -gt 0 ] || fail "nack: no frames repaired"
nack_decoded=$(field nack '^Client done: [0-9]+ frames reassembled, ([0-9]+) decoded.*')

# Late join: the host is already streaming when the client starts.
"$BIN" --host 127.0.0.1 --port "$PORT" --frames 150 > "$LOG_DIR/join-host.log" 2>&1 &
h=$!
sleep 0.45
"$BIN" --client --headless --port "$PORT" --idle-timeout 2 --rtt "$RTT" > "$LOG_DIR/join-client.log" 2>&1
wait "$h"
first=$(sed -nE 's/^Time to first picture: ([0-9.]+) ms.*/\1/p' "$LOG_DIR/join-client.log")
[ -n "$first" ] || fail "late-joining client never decoded a frame"
echo "== late join: first picture after $first ms"
awk -v m="$first" -v rtt="$RTT" 'BEGIN { exit !(m < 300 + 2 * rtt) }' || fail "late join took $first ms"

echo "PASS at $LOSS% loss, ${RTT} ms simulated RTT: nack $nl freezes ($repaired frames repaired, $nack_decoded/300 decoded)," \
     "keyframe-only $kl freezes (median ${kf_median} ms) (logs in $LOG_DIR)"

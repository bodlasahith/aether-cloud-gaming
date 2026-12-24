#!/usr/bin/env bash
# End to end on one machine: signaling server + aether_connect client + host,
# streaming 120 test-pattern frames with no IP typed anywhere.
# Usage: scripts/signaling_test.sh [path/to/AetherClient]   (needs: pip install -r requirements.txt)
set -euo pipefail
cd "$(dirname "$0")/.."
export AETHER_BIN="${1:-build/AetherClient}"
SIG_PORT="${SIG_PORT:-6790}"
UDP_PORT="${UDP_PORT:-5056}"
LOG_DIR="$(mktemp -d)"
SIGNAL="ws://127.0.0.1:$SIG_PORT"

python3 signaling_server.py --host 127.0.0.1 --port "$SIG_PORT" > "$LOG_DIR/server.log" 2>&1 &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null || true' EXIT
sleep 1

timeout 40 python3 scripts/aether_connect.py client --signal "$SIGNAL" --room e2e --udp-port "$UDP_PORT" \
  -- --headless --frames 90 > "$LOG_DIR/client.log" 2>&1 &
CLIENT_PID=$!
sleep 1
timeout 40 python3 scripts/aether_connect.py host --signal "$SIGNAL" --room e2e --wait 20 \
  -- --size 1280x720 --fps 30 --frames 120 > "$LOG_DIR/host.log" 2>&1

if wait "$CLIENT_PID"; then
  grep "client is" "$LOG_DIR/host.log" || true
  grep "Capture-to-decode" "$LOG_DIR/client.log" || true
  echo "PASS: paired through the signaling server, client decoded 90 frames (logs in $LOG_DIR)"
else
  echo "FAIL: client did not finish; see $LOG_DIR"
  exit 1
fi

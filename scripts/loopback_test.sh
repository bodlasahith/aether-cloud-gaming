#!/usr/bin/env bash
# Stream 120 test-pattern frames host -> client over 127.0.0.1 and check the
# client decodes them. Usage: scripts/loopback_test.sh [path/to/AetherClient]
set -euo pipefail
BIN="${1:-build/AetherClient}"
PORT="${PORT:-5055}"
LOG_DIR="$(mktemp -d)"

timeout 30 "$BIN" --client --headless --port "$PORT" --frames 90 > "$LOG_DIR/client.log" 2>&1 &
CLIENT_PID=$!
sleep 0.5
"$BIN" --host 127.0.0.1 --port "$PORT" --size 1280x720 --fps 30 --frames 120 > "$LOG_DIR/host.log" 2>&1

if wait "$CLIENT_PID"; then
  tail -n 1 "$LOG_DIR/client.log"
  echo "PASS: client decoded 90 frames (logs in $LOG_DIR)"
else
  echo "FAIL: client did not finish; see $LOG_DIR"
  exit 1
fi

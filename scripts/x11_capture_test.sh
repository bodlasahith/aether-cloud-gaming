#!/usr/bin/env bash
# Stream a real X11 screen host -> client over 127.0.0.1 and save the last
# frame the client decoded. Starts a virtual display (Xvfb) with a few X
# apps on it unless USE_DISPLAY is set (e.g. USE_DISPLAY=:0 to stream your
# own desktop).
# Usage: scripts/x11_capture_test.sh [path/to/AetherClient]
# Needs: Xvfb and x11-apps (xclock, xeyes, xlogo) for the virtual display.
set -euo pipefail
BIN="${1:-build/AetherClient}"
PORT="${PORT:-5056}"
LOG_DIR="$(mktemp -d)"
PIDS=()
cleanup() { for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done; }
trap cleanup EXIT

if [[ -n "${USE_DISPLAY:-}" ]]; then
  DISP="$USE_DISPLAY"
else
  DISP=":${XVFB_DISPLAY_NUM:-77}"
  Xvfb "$DISP" -screen 0 1920x1080x24 >/dev/null 2>&1 & PIDS+=($!)
  sleep 1
  DISPLAY="$DISP" xclock -geometry 400x400+100+100 -update 1 & PIDS+=($!)
  DISPLAY="$DISP" xeyes -geometry 300x200+700+300 & PIDS+=($!)
  DISPLAY="$DISP" xlogo -geometry 300x300+1200+500 & PIDS+=($!)
  sleep 1
fi

timeout 30 "$BIN" --client --headless --port "$PORT" --frames 150 \
  --snapshot "$LOG_DIR/last_frame.ppm" > "$LOG_DIR/client.log" 2>&1 &
CLIENT_PID=$!
PIDS+=("$CLIENT_PID")
sleep 0.5
"$BIN" --host 127.0.0.1 --port "$PORT" --capture x11 --display "$DISP" \
  --size 1280x720 --fps 30 --frames 180 > "$LOG_DIR/host.log" 2>&1 \
  || { grep -v "Resource Status" "$LOG_DIR/host.log"; echo "FAIL: host exited with an error"; exit 1; }

if wait "$CLIENT_PID"; then
  grep -E "^Capture:" "$LOG_DIR/host.log" || true
  tail -n 2 "$LOG_DIR/client.log"
  echo "PASS: client decoded 150 captured frames; last frame at $LOG_DIR/last_frame.ppm"
else
  echo "FAIL: client did not finish; see $LOG_DIR"
  exit 1
fi

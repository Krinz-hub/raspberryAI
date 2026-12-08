#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

if command -v uv >/dev/null 2>&1; then
  if [ ! -d ".venv" ]; then
    uv venv .venv
  fi
  uv pip install --python .venv/bin/python -r requirements.txt
else
  if [ ! -d ".venv" ]; then
    python3 -m venv .venv
  fi
  .venv/bin/pip install --upgrade pip
  .venv/bin/pip install -r requirements.txt
fi

PORT_DEV="${ESP32_SERIAL_PORT:-}"
if [ -z "$PORT_DEV" ]; then
  PORT_DEV="$(ls /dev/cu.usbmodem* /dev/ttyACM* /dev/ttyUSB* 2>/dev/null | head -n 1 || true)"
fi

HOST="${HOST:-0.0.0.0}"
PORT="${PORT:-8080}"

if [ -n "$PORT_DEV" ]; then
  echo "Starting Jelly Portal on http://$HOST:$PORT (serial: $PORT_DEV)"
  if command -v open >/dev/null 2>&1; then
    (sleep 2 && open "http://127.0.0.1:$PORT" >/dev/null 2>&1 || true) &
  fi
  exec .venv/bin/python webrtc_server.py --serial "$PORT_DEV" --host "$HOST" --port "$PORT"
elif [ -n "${ESP32_STREAM_URL:-}" ]; then
  echo "Starting Jelly Portal on http://$HOST:$PORT (url: $ESP32_STREAM_URL)"
  exec .venv/bin/python webrtc_server.py --url "$ESP32_STREAM_URL" --host "$HOST" --port "$PORT"
else
  echo "No USB serial device found; starting Jelly Portal in Tailscale Funnel WSS mode on http://$HOST:$PORT (/ws/esp)"
  exec .venv/bin/python webrtc_server.py --ws --host "$HOST" --port "$PORT"
fi

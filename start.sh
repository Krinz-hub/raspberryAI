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
  echo "Starting lightweight dashboard on http://$HOST:$PORT (serial: $PORT_DEV)"
  if command -v open >/dev/null 2>&1; then
    (sleep 2 && open "http://127.0.0.1:$PORT" >/dev/null 2>&1 || true) &
  fi
  exec .venv/bin/python webrtc_server.py --serial "$PORT_DEV" --host "$HOST" --port "$PORT"
else
  STREAM_URL="${ESP32_STREAM_URL:-http://10.42.0.74:81/stream}"
  echo "No USB serial device found; starting dashboard on http://$HOST:$PORT (url: $STREAM_URL)"
  if command -v open >/dev/null 2>&1; then
    (sleep 2 && open "http://127.0.0.1:$PORT" >/dev/null 2>&1 || true) &
  fi
  exec .venv/bin/python webrtc_server.py --url "$STREAM_URL" --host "$HOST" --port "$PORT"
fi

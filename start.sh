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
  PORT_DEV="$(ls /dev/cu.usbmodem* 2>/dev/null | head -n 1 || true)"
fi

if [ -n "$PORT_DEV" ]; then
  echo "Starting WebRTC bridge on USB serial: $PORT_DEV"
  (sleep 2 && open "http://127.0.0.1:8080" >/dev/null 2>&1 || true) &
  exec .venv/bin/python webrtc_server.py --serial "$PORT_DEV" --host 127.0.0.1 --port 8080
else
  STREAM_URL="${ESP32_STREAM_URL:-http://10.42.0.74:81/stream}"
  echo "No /dev/cu.usbmodem* found; starting WebRTC bridge with URL: $STREAM_URL"
  (sleep 2 && open "http://127.0.0.1:8080" >/dev/null 2>&1 || true) &
  exec .venv/bin/python webrtc_server.py --url "$STREAM_URL" --host 127.0.0.1 --port 8080
fi

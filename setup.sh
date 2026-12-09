#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
REPO_DIR="$(pwd)"
PORT="${PORT:-8080}"
HOST="${HOST:-0.0.0.0}"
ESP_WS_TOKEN="${ESP_WS_TOKEN:-jelly-lab-2026}"
WAKE_WORD="${WAKE_WORD:-1}"
OLLAMA_MODEL="${OLLAMA_MODEL:-qwen2.5:0.5b}"
OS_NAME="$(uname -s)"

echo "==> [1/4] Checking system dependencies ($OS_NAME)..."
if [ "$OS_NAME" = "Linux" ] && command -v apt-get >/dev/null 2>&1; then
  MISSING_PKGS=()
  for pkg in python3 python3-venv python3-pip curl ffmpeg espeak-ng pulseaudio-utils playerctl avahi-daemon; do
    if ! dpkg -s "$pkg" >/dev/null 2>&1; then
      MISSING_PKGS+=("$pkg")
    fi
  done
  if [ "${#MISSING_PKGS[@]}" -gt 0 ]; then
    echo "Installing missing apt packages: ${MISSING_PKGS[*]}"
    sudo apt-get update -qq
    sudo apt-get install -y "${MISSING_PKGS[@]}"
  fi
fi

echo "==> [2/4] Setting up Python .venv and requirements..."
if command -v uv >/dev/null 2>&1; then
  [ -d ".venv" ] || uv venv .venv
  uv pip install --python .venv/bin/python -r requirements.txt
else
  [ -d ".venv" ] || python3 -m venv .venv
  .venv/bin/pip install --upgrade pip -q
  .venv/bin/pip install -r requirements.txt -q
fi

echo "==> [3/4] Installing & configuring Tailscale + Tailscale Funnel (port $PORT)..."
if ! command -v tailscale >/dev/null 2>&1; then
  if [ "$OS_NAME" = "Linux" ]; then
    curl -fsSL https://tailscale.com/install.sh | sh
  else
    echo "Tailscale CLI not found. Install from https://tailscale.com/download"
  fi
fi

TS_DNS=""
if command -v tailscale >/dev/null 2>&1; then
  if [ "$OS_NAME" = "Linux" ] && command -v systemctl >/dev/null 2>&1; then
    sudo systemctl enable --now avahi-daemon 2>/dev/null || true
    sudo systemctl enable --now tailscaled || true
  fi

  if ! tailscale status >/dev/null 2>&1; then
    echo "Logging into Tailscale..."
    if [ -n "${TAILSCALE_AUTHKEY:-}" ]; then
      sudo tailscale up --authkey="$TAILSCALE_AUTHKEY"
    else
      sudo tailscale up
    fi
  fi

  if tailscale status >/dev/null 2>&1; then
    if [ "$OS_NAME" = "Linux" ]; then
      sudo tailscale funnel --bg "$PORT" || echo "Note: Enable Funnel in Tailscale Admin -> DNS / ACLs if prompted."
    else
      tailscale funnel --bg "$PORT" || true
    fi
    TS_DNS="$(.venv/bin/python -c 'import json,subprocess; d=json.loads(subprocess.check_output(["tailscale","status","--json"])); print(d.get("Self",{}).get("DNSName","").rstrip("."))' 2>/dev/null || true)"
  fi
fi

echo "==> [3.5/4] Installing & configuring Local LLM (Ollama: $OLLAMA_MODEL, 100% local)..."
if ! command -v ollama >/dev/null 2>&1 || ( [ "$OS_NAME" = "Linux" ] && [ ! -e /usr/local/lib/ollama/llama-server ] && [ ! -e /usr/lib/ollama/llama-server ] ); then
  if [ "$OS_NAME" = "Linux" ]; then
    curl -fsSL https://ollama.com/install.sh | sh || echo "Warning: Ollama install failed; continuing without local LLM."
  else
    echo "Ollama CLI not found. Install from https://ollama.com/download"
  fi
fi
if command -v ollama >/dev/null 2>&1; then
  if [ "$OS_NAME" = "Linux" ] && command -v systemctl >/dev/null 2>&1 && systemctl list-unit-files ollama.service 2>/dev/null | grep -q ollama.service; then
    sudo systemctl enable --now ollama 2>/dev/null || true
  fi
  if ! curl -fsS http://127.0.0.1:11434/api/tags >/dev/null 2>&1; then
    nohup ollama serve >/tmp/ollama.log 2>&1 &
    for _ in 1 2 3 4 5; do
      curl -fsS http://127.0.0.1:11434/api/tags >/dev/null 2>&1 && break
      sleep 1
    done
  fi
  if ! ollama list 2>/dev/null | grep -q "^${OLLAMA_MODEL}"; then
    echo "Pulling local model $OLLAMA_MODEL..."
    ollama pull "$OLLAMA_MODEL" || echo "Warning: could not pull $OLLAMA_MODEL right now."
  fi
fi

echo "==> [4/4] Configuring & starting Jelly AI Lab service..."
if [ "$OS_NAME" = "Linux" ] && command -v systemctl >/dev/null 2>&1 && [ "${NO_SERVICE:-0}" != "1" ]; then
  SERVICE_FILE="/etc/systemd/system/tara-ai-lab.service"
  USER_NAME="$(id -un)"
  USER_UID="$(id -u)"
  sudo tee "$SERVICE_FILE" >/dev/null <<EOF
[Unit]
Description=Jelly AI Lab (ESP32-S3 + WebRTC + Tailscale Funnel WSS)
After=network-online.target tailscaled.service
Wants=network-online.target

[Service]
Type=simple
User=$USER_NAME
WorkingDirectory=$REPO_DIR
Environment=XDG_RUNTIME_DIR=/run/user/$USER_UID
Environment=PULSE_SERVER=unix:/run/user/$USER_UID/pulse/native
Environment=DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$USER_UID/bus
Environment=HOST=$HOST
Environment=PORT=$PORT
Environment=ESP_WS_TOKEN=$ESP_WS_TOKEN
Environment=WAKE_WORD=$WAKE_WORD
Environment=USE_OLLAMA=1
Environment=SLM_MODEL=$OLLAMA_MODEL
Environment=AUDIO_OUT=esp
ExecStart=$REPO_DIR/start.sh
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
  sudo mkdir -p /etc/systemd/system/tara-ai-lab.service.d
  sudo tee /etc/systemd/system/tara-ai-lab.service.d/prio.conf >/dev/null <<EOF
[Service]
Nice=-5
CPUWeight=500
EOF
  if systemctl list-unit-files ollama.service 2>/dev/null | grep -q ollama.service; then
    sudo mkdir -p /etc/systemd/system/ollama.service.d
    sudo tee /etc/systemd/system/ollama.service.d/prio.conf >/dev/null <<EOF
[Service]
Nice=5
CPUQuota=250%
Environment=OLLAMA_NUM_PARALLEL=1
Environment=OLLAMA_MAX_LOADED_MODELS=1
EOF
  fi
  sudo systemctl daemon-reload
  sudo systemctl unmask tara-ai-lab.service 2>/dev/null || true
  if sudo systemctl enable tara-ai-lab.service 2>/dev/null && sudo systemctl restart tara-ai-lab.service; then
    echo "Service tara-ai-lab.service is running! Logs: journalctl -u tara-ai-lab -f"
  else
    echo "Warning: systemd enable/restart failed; starting in background with nohup..."
    pkill -f "webrtc_server.py" || true
    WAKE_WORD="$WAKE_WORD" USE_OLLAMA=1 SLM_MODEL="$OLLAMA_MODEL" PORT="$PORT" HOST="$HOST" ESP_WS_TOKEN="$ESP_WS_TOKEN" nohup "$REPO_DIR/start.sh" >/tmp/tara-ai-lab.log 2>&1 &
  fi
fi

echo ""
echo "==================== JELLY READY ===================="
if [ -n "$TS_DNS" ]; then
  echo "Dashboard (HTTPS): https://$TS_DNS"
  echo "ESP32 Funnel Host: $TS_DNS"
  echo "Set on ESP32 once: http://<esp-ip>/funnel?host=$TS_DNS"
else
  echo "Local Dashboard:   http://127.0.0.1:$PORT"
fi
echo "====================================================="

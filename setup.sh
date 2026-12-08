#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
REPO_DIR="$(pwd)"
PORT="${PORT:-8080}"
HOST="${HOST:-0.0.0.0}"
ESP_WS_TOKEN="${ESP_WS_TOKEN:-jelly-lab-2026}"
WAKE_WORD="${WAKE_WORD:-0}"
INSTALL_LLM="${INSTALL_LLM:-1}"
SLM_MODEL="${SLM_MODEL:-qwen2.5:1.5b}"
OS_NAME="$(uname -s)"

echo "==> [1/4] Checking system dependencies ($OS_NAME)..."
if [ "$OS_NAME" = "Linux" ] && command -v apt-get >/dev/null 2>&1; then
  MISSING_PKGS=()
  for pkg in python3 python3-venv python3-pip curl ffmpeg; do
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

echo "==> [3.5/4] Setting up local LLM (Ollama + $SLM_MODEL)..."
if [ "$INSTALL_LLM" = "1" ] && [ "$OS_NAME" = "Linux" ]; then
  if ! command -v ollama >/dev/null 2>&1; then
    curl -fsSL https://ollama.com/install.sh | sh || echo "Ollama install skipped/failed; you can still use LLM_API_KEY."
  fi
  if command -v ollama >/dev/null 2>&1; then
    sudo systemctl enable --now ollama || true
    ollama pull "$SLM_MODEL" || true
  fi
fi

echo "==> [4/4] Configuring & starting Jelly AI Lab service..."
if [ "$OS_NAME" = "Linux" ] && command -v systemctl >/dev/null 2>&1 && [ "${NO_SERVICE:-0}" != "1" ]; then
  SERVICE_FILE="/etc/systemd/system/tara-ai-lab.service"
  USER_NAME="$(id -un)"
  sudo tee "$SERVICE_FILE" >/dev/null <<EOF
[Unit]
Description=Jelly AI Lab (ESP32-S3 + WebRTC + Tailscale Funnel WSS)
After=network-online.target tailscaled.service
Wants=network-online.target

[Service]
Type=simple
User=$USER_NAME
WorkingDirectory=$REPO_DIR
Environment=HOST=$HOST
Environment=PORT=$PORT
Environment=ESP_WS_TOKEN=$ESP_WS_TOKEN
Environment=WAKE_WORD=$WAKE_WORD
Environment=USE_OLLAMA=1
Environment=SLM_MODEL=$SLM_MODEL
ExecStart=$REPO_DIR/start.sh
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
  sudo systemctl daemon-reload
  sudo systemctl enable tara-ai-lab.service
  sudo systemctl restart tara-ai-lab.service
  echo "Service tara-ai-lab.service is running! Logs: journalctl -u tara-ai-lab -f"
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

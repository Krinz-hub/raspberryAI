#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
REPO_DIR="$(pwd)"
PORT="${PORT:-8080}"
HOST="${HOST:-0.0.0.0}"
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

echo "==> [3/4] Setting up Tailscale & Tailscale Funnel (port $PORT)..."
if ! command -v tailscale >/dev/null 2>&1; then
  if [ "$OS_NAME" = "Linux" ]; then
    echo "Installing Tailscale..."
    curl -fsSL https://tailscale.com/install.sh | sh
  else
    echo "Tailscale CLI not found. Install Tailscale from https://tailscale.com/download"
  fi
fi

if command -v tailscale >/dev/null 2>&1; then
  if tailscale status >/dev/null 2>&1; then
    echo "Tailscale is connected. Enabling Funnel on port $PORT..."
    if [ "$OS_NAME" = "Linux" ]; then
      sudo tailscale funnel --bg "$PORT" || echo "Note: Enable Funnel in your Tailscale admin ACLs if prompted."
      sudo tailscale funnel status || true
    else
      tailscale funnel --bg "$PORT" || echo "Note: Enable Funnel in Tailscale if prompted."
    fi
  else
    echo "Tailscale is installed but not logged in yet. Run:"
    echo "  sudo tailscale up"
    echo "  sudo tailscale funnel --bg $PORT"
  fi
fi

echo "==> [4/4] Configuring & starting Tara AI Lab service..."
if [ "$OS_NAME" = "Linux" ] && command -v systemctl >/dev/null 2>&1 && [ "${NO_SERVICE:-0}" != "1" ]; then
  SERVICE_FILE="/etc/systemd/system/tara-ai-lab.service"
  USER_NAME="$(id -un)"
  sudo tee "$SERVICE_FILE" >/dev/null <<EOF
[Unit]
Description=Tara AI Lab (ESP32-S3 + WebRTC + SLM Agent)
After=network-online.target tailscaled.service
Wants=network-online.target

[Service]
Type=simple
User=$USER_NAME
WorkingDirectory=$REPO_DIR
Environment=HOST=$HOST
Environment=PORT=$PORT
ExecStart=$REPO_DIR/start.sh
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
  sudo systemctl daemon-reload
  sudo systemctl enable tara-ai-lab.service
  sudo systemctl restart tara-ai-lab.service
  echo "Service tara-ai-lab.service restarted! Check logs: journalctl -u tara-ai-lab -f"
else
  echo "Setup complete! Start anytime with: ./start.sh"
fi

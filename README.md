# resbarry-ai-lab

ESP32-S3-CAM (`OL-264-KIT` / OceanLabz v1.2 expansion board) live **WebRTC** camera streaming + **Tara** multi-model SLM/Vision agent + **I2S** mic/speaker + **1.8" ST7735** animated robot face.

## Raspberry Pi Setup & Update (Tailscale Funnel + Systemd)

```bash
git clone https://github.com/Krinz-hub/resbarry-ai-lab.git
cd resbarry-ai-lab
chmod +x setup.sh start.sh
./setup.sh
```

After any future update, just pull and re-run `setup.sh`:

```bash
git pull && ./setup.sh
```

`setup.sh` installs dependencies, sets up **Tailscale + Tailscale Funnel** (`https://<your-pi>.ts.net` -> port `8080`), and installs/restarts the `tara-ai-lab.service` systemd service.

## Local Quick Start (macOS / manual)

```bash
./start.sh
```

Then open http://127.0.0.1:8080 in your browser.

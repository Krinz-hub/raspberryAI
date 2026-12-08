# resbarry-ai-lab

ESP32-S3-CAM (`OL-264-KIT` / OceanLabz v1.2 expansion board) live **WebRTC** camera streaming + **I2S** microphone/speaker 3-second echo pipeline + optional **1.8" ST7735** TFT display support.

## Quick Start

```bash
chmod +x start.sh
./start.sh
```

Then open http://127.0.0.1:8080 in your browser.

## Files

- `esp32_cam_stream/esp32_cam_stream.ino` — ESP32-S3 Arduino firmware (OV2640/ESP32S3_EYE camera, Wi-Fi + USB Serial streaming, MAX98357A I2S speaker, INMP441 I2S mic 3s echo pipeline, optional ST7735 TFT).
- `webrtc_server.py` — Local `aiortc` + `aiohttp` WebRTC bridge (supports `--serial /dev/cu.usbmodem101` or `--url http://<ip>:81/stream`).
- `index.html` — Low-latency WebRTC browser viewer.
- `start.sh` — Installs Python dependencies into `.venv` and starts the WebRTC server.

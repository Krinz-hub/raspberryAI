# Jelly AI Lab — Project Audit, Hardware Spec & Architecture (`plans.md`)

---

## 1. Concept & Vision (What We Are Building)
**Jelly AI Lab** is an interactive, edge-AI desktop companion and robotics node built around an **ESP32-S3-CAM** expansion kit paired with a **Raspberry Pi** (or MacBook for local dev) and exposed anywhere via **Tailscale Funnel HTTPS/WSS**.

### Core Capabilities
1. **Expressive Robot Face (`1.8" ST7735 TFT`):** Animated `160x128` face with organic idle moods, task-scheduled expressions (`IDLE`, `LISTENING`, `THINKING`, `SCANNING`, `SPEAKING`, `HAPPY`, `BLUSH`, `ANGRY`, `BLINK`, `SLEEPY`, `SLEEPING`, `RANDOM`), and automatic audio-synced mouth animations.
2. **Retro Vinyl Music Companion (`FACE:MUSIC`):** Automatically detects playback from Spotify, Apple Music, or YouTube (`osascript` on macOS, `playerctl` on Raspberry Pi), switches the Web UI to a warm amber **Retro Vinyl / Cassette Deck** with Blue/Green VU meters, switches the TFT to **Design A** (spinning vinyl disc + tonearm, golden `NOW PLAYING`, scrolling song title + artist, Blue/Green 10-bar equalizer — no robot face), and streams system audio directly to the ESP32 speaker over LAN UDP.
3. **100% Local Voice & AI Agent:** Hands-free `"Jelly"` wake word + push-to-talk via the onboard **INMP441** mic → `faster-whisper` (`tiny.en`) STT → instant hardware/voice command router + local **Ollama (`qwen2.5:0.5b`)** LLM (no cloud required) → `espeak-ng` / `piper` / `say` TTS → playback on the onboard **MAX98357A** speaker.
4. **Live Camera & Capture Portal:** Dual-mode video (low-latency USB-Serial up to ~28 FPS or Tailscale Funnel WSS/MJPEG), direct low-latency `QQVGA` camera preview on the ESP32 TFT (`TFT_CAM`), on-demand high-res `SNAP` photo capture with Web Gallery/Lightbox download & delete, and hardware `CAM_OFF`/`CAM_ON` power saving.

---

## 2. Hardware Audit & Pinout

### 2.1 Compute & Carrier Hardware
- **MCU:** ESP32-S3-CAM (`QFN56 rev v0.2`, `16 MB Flash`, `8 MB OPI PSRAM`, Dual-Core 240 MHz, Wi-Fi + BLE 5.0).
  - *Note:* ESP32-S3 has **no Classic Bluetooth (BR/EDR A2DP)**, so wireless audio streaming uses Wi-Fi (`WSS` / `UDP 8888`).
- **Carrier Board:** OceanLabz `AI-ESP32-S3 EXPANSION BOARD (OL-264-KIT v1.2)`.
- **Host Brain:** Raspberry Pi (`raspberrypi-1.tailc8c1f6.ts.net`, 8 GB RAM) running `tara-ai-lab.service` + Ollama + Tailscale Funnel, or MacBook over wired USB-Serial.

### 2.2 Verified GPIO Pinout (`esp32_cam_stream.ino`)

| Subsystem | Component | GPIO Pins | Notes |
|---|---|---|---|
| **Camera** | OV2640 (`ESP32S3_EYE` pinout) | `XCLK=15`, `SIOD=4`, `SIOC=5`, `Y9=16`, `Y8=17`, `Y7=18`, `Y6=12`, `Y5=10`, `Y4=8`, `Y3=9`, `Y2=11`, `VSYNC=6`, `HREF=7`, `PCLK=13` | `VGA` for snapshots/Face mode, `QQVGA` (`160x120`) for 1:1 `TFT_CAM`, `QVGA` (`320x240`, q18/q22) for streaming. Can be fully deinit'd via `CAM_OFF`. |
| **Display** | 1.8" ST7735 `160x128` SPI TFT | `SCK=45`, `MOSI=21`, `CS=3`, `DC=47`, `RST=-1` | `HSPI` at 40 MHz. `RST` (`GPIO20`) & `BL` (`GPIO19`) share USB-JTAG pins, so `TFT_RST=-1` keeps USB-JTAG active. |
| **Speaker** | MAX98357A I2S Mono Amp | `BCLK=14`, `LRC=46`, `DOUT=41` | `16 kHz`, 16-bit stereo-duplicated output. Fed by `256 KB` PSRAM jitter ring buffer (`audioPlayTask`). |
| **Microphone** | INMP441 I2S MEMS Mic | `BCLK=2`, `WS=1`, `DIN=42` | `16 kHz` capture (`32-bit` shifted `>> 13` to `16-bit` with DC offset removal). |

### 2.3 Power & USB Port Audit
- **Two USB-C Ports on ESP32-S3-CAM:**
  1. **Native USB-Serial/JTAG (`/dev/cu.usbmodem101`):** Requires `USBMode=hwcdc,CDCOnBoot=cdc`. Supports full 12 Mbps USB speed (~28 FPS).
  2. **UART Bridge (`/dev/cu.usbmodem5D4D1033641`):** Requires `CDCOnBoot=default`. Supports up to `2000000` baud on macOS (`IOSSIOSPEED`).
- **DC Barrel Jack vs. 5V USB-C:** The barrel jack feeds an onboard step-down regulator (`47uF 35V` caps) requiring **7V–12V (≥2A)**. Supplying 5V to the barrel jack drops below ~4V, lighting LEDs/backlight but causing Wi-Fi brownout loops. For standalone wireless operation, power via **5V USB-C phone charger / power bank** or a **9V–12V barrel adapter**.

---

## 3. System Architecture

```mermaid
flowchart LR
    subgraph ESP["ESP32-S3-CAM (Edge Node)"]
        CAM["OV2640 Camera"]
        TFT["1.8in ST7735 TFT\n(Face / Cam / Vinyl Music)"]
        MIC["INMP441 I2S Mic"]
        SPK["MAX98357A Speaker\n(256KB PSRAM Ring)"]
    end

    subgraph HOST["Raspberry Pi / MacBook (webrtc_server.py + orchestrator.py)"]
        WS["WebSocketSource (/ws/esp)\nor SerialSource (USB)"]
        AI["Wake & Voice Router\n(Whisper STT + Ollama LLM + espeak-ng)"]
        MUS["Music Watcher\n(playerctl / Spotify / YouTube)"]
        UDP["LAN UDP Audio Streamer (:8888)"]
        WEB["aiohttp Web Server (:8080)\n+ WebRTC / MJPEG"]
    end

    UI["Web Portal (index.html)\nhttps://raspberrypi-1.tailc8c1f6.ts.net"]

    CAM -->|JPEG Frames / SNAP| WS
    MIC -->|16kHz PCM| WS
    WS -->|Text Commands & TRACK:| TFT
    WS -->|AUDIO_START..END PCM| SPK
    UDP -->|16kHz Live Music PCM| SPK
    MUS -->|Track Meta & Audio| UDP
    MUS -->|TRACK: & FACE:MUSIC| WS
    WS <--> AI
    WEB <-->|HTTPS / Tailscale Funnel| UI
```

### Key Files
- [esp32_cam_stream.ino](file:///Users/dev/Downloads/esp32%20arduino%20ide/esp32_cam_stream/esp32_cam_stream.ino): Arduino firmware (camera, ST7735 TFT animations + Design A Vinyl screen, I2S audio ring buffer, UDP `:8888` receiver, WSS client, USB-Serial protocol).
- [webrtc_server.py](file:///Users/dev/Downloads/esp32%20arduino%20ide/webrtc_server.py): `aiohttp` + `aiortc` bridge (`WebSocketSource`, `SerialSource`, `MJPEGSource`, `/api/cmd`, `/api/ask`, `/api/listen`, `/api/speak`, `/api/photo`, `/api/captures`, `/api/music`, `/api/stats`, `esp_wake_loop`, `music_watch_loop`).
- [orchestrator.py](file:///Users/dev/Downloads/esp32%20arduino%20ide/orchestrator.py): Local AI pipeline (English/Hinglish voice command router, Ollama `qwen2.5:0.5b` tool planner, `faster-whisper` STT, `espeak-ng`/`piper`/`say` TTS, OpenCV Haar-cascade vision fallback).
- [index.html](file:///Users/dev/Downloads/esp32%20arduino%20ide/index.html): Single-file dark HUD + Retro Vinyl Music Deck portal with WebRTC/MJPEG, face/TFT/audio/calibration controls, activity log, and photo gallery/lightbox.
- [setup.sh](file:///Users/dev/Downloads/esp32%20arduino%20ide/setup.sh) & [start.sh](file:///Users/dev/Downloads/esp32%20arduino%20ide/start.sh): Idempotent Raspberry Pi installer (`python`, `ffmpeg`, `espeak-ng`, `pulseaudio-utils`, `playerctl`, Tailscale Funnel, Ollama + `qwen2.5:0.5b`, `systemd` unit `tara-ai-lab.service`).

---

## 4. Audit Findings & Next-Phase Recommendations

### What Is Working Well
- **Resilient Dual Transport:** Works both wirelessly over Tailscale Funnel (`wss://raspberrypi-1.tailc8c1f6.ts.net/ws/esp`) and wired over USB-Serial (`CDC` or `2000000` baud UART).
- **Non-Blocking Audio & TFT:** `audioPlayTask` + `256 KB` PSRAM ring buffer decouples network jitter from I2S playback; `tftTask` runs independently on Core 0 with `xTaskNotifyGive` for low-latency `TFT_CAM`.
- **Whole-Sentence TTS & Task-Synced Faces:** `AUDIO_START`..`AUDIO_END` prevents mid-sentence breaks; `SPEAKING` → `HAPPY` → `IDLE` transitions match actual audio playback.

### Known Gaps & Next-Step Improvements
1. **LAN UDP Music Requires Same Subnet:** `UDP :8888` audio streaming works when the Raspberry Pi/Mac and ESP32 are on the same local Wi-Fi (`spark-5730`). If the Pi and ESP32 are on different networks, fallback to chunked WSS `0x55 0xAA` or a lightweight HTTP audio stream would be needed.
2. **USB Port Switching:** Flashing `CDCOnBoot=cdc` targets `/dev/cu.usbmodem101` (native USB), while `CDCOnBoot=default` targets `/dev/cu.usbmodem5D4D1033641` (UART). Standardizing on the native `USB` port (`CDCOnBoot=cdc`) avoids baud-rate bottlenecks.
3. **Vision Model (`moondream`):** OpenCV face detection works out of the box, but rich object recognition (`"what is in my hand"`) requires pulling a VLM in Ollama (`ollama pull moondream`) on the Raspberry Pi.
4. **Hardcoded Wi-Fi Credentials:** Wi-Fi SSID/password in `esp32_cam_stream.ino` should eventually move to `Preferences` / captive-portal provisioning for portability across networks.

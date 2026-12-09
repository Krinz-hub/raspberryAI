# Jelly AI Lab — Complete Project Audit, Evolution, Hardware & Architecture (`plans.md`)

---

## 1. Concept & Vision (What We Set Out to Build)
**Jelly AI Lab** (`resbarry-ai-lab`) is a self-hosted, 100% local AI desktop companion and wireless robotics platform built on an **ESP32-S3-CAM** expansion kit and a **Raspberry Pi** (with full wired MacBook dev support), accessible over **Tailscale Funnel HTTPS/WSS**.

### Core Pillars
1. **Expressive On-Device Personality (`1.8" ST7735 TFT`):** Animated `160x128` face with organic idle moods (`IDLE`, `HAPPY`, `BLUSH`, `ANGRY`, `BLINK`, `LISTENING`, `THINKING`, `SCANNING`, `SPEAKING`, `SLEEPY`, `SLEEPING`, `RANDOM`), task-scheduled reversions, and exact audio-synced mouth movement.
2. **Retro Vinyl Music Companion (`Design A` + `Style 2` Web UI):** Automatically detects music from **Spotify**, **Apple Music**, **YouTube / YouTube Music**, or **VLC** (`osascript` on macOS, `playerctl` on Raspberry Pi), transforms the Web Portal into a warm amber **Retro Vinyl / Cassette Deck**, switches the ESP32 TFT to **Design A** (spinning vinyl disc + tonearm, golden `NOW PLAYING`, scrolling song title + artist, Blue/Green 10-bar VU equalizer — no robot face), and streams system audio directly to the ESP32 speaker over LAN `UDP :8888`.
3. **100% Local Voice & AI Agent (Zero Cloud):** Hands-free `"Jelly"` wake word + push-to-talk via the **INMP441** mic → `faster-whisper` (`tiny.en`) STT → instant English/Hinglish hardware command router + local **Ollama (`qwen2.5:0.5b`)** LLM → `espeak-ng` / `piper` / `say` TTS → playback on the **MAX98357A** speaker.
4. **Dual-Mode Camera & Hardware Control Portal:** Wired USB-Serial (~28 FPS) or wireless Tailscale Funnel WSS, direct 1:1 `QQVGA` camera preview on the ESP32 TFT (`TFT_CAM`), on-demand high-res `SNAP` photo capture with gallery lightbox, sensor calibration (`RECAL`, `CAM_FLIP`, `CAM_MIRROR`), and full camera power-off (`CAM_OFF`) for pure audio/AI workloads.

---

## 2. Full Project Evolution (From Start to Current State)

| Phase | Key Milestones & Commits | What Was Built & Solved |
|---|---|---|
| **Phase 1: Core Vision, Audio & Wake Word** | `d4a4426`, `ae32d47`, `5770ee9` | Built ESP32-S3 camera + `1.8" ST7735` TFT + `INMP441` mic + `MAX98357A` speaker firmware, WebRTC/MJPEG bridge (`webrtc_server.py`), `faster-whisper` `"Jelly"` wake-word loop, direct manual command routing, and photo capture + downloadable gallery. |
| **Phase 2: Wireless Tailscale Funnel** | `83a7125`, `7e36f1a`, `90a6136` | Replaced laptop-tethered serial dependency with `WebSocketsClient::beginSSL` (`wss://raspberrypi-1.tailc8c1f6.ts.net/ws/esp`), automated Tailscale + Funnel + `tara-ai-lab.service` in `setup.sh`, and baked the Funnel host into ESP32 NVS/defaults. |
| **Phase 3: Robotics HUD & Telemetry** | `8b20834`, `47041dd`, `2bd75df` | Upgraded `index.html` with glassmorphic HUD, flip/fullscreen controls, visual gallery + lightbox (`DELETE /api/captures/{name}`), `/api/speak`, activity log; fixed WSS frame flooding latency; preserved direct `TFT_CAM` view during speech; added live `esp_status` JSON reporting back to Pi. |
| **Phase 4: 100% Local LLM & Voice System** | `e6b11ce`, `d4cf807`, `e246088`, `ba73c25`, `7b77c9a`, `0803eb4` | Enabled local **Ollama (`qwen2.5:0.5b`)** by default in `orchestrator.py` and `setup.sh` (with `llama-server` auto-repair and safe `systemd` fallbacks); enabled default `WAKE_WORD=1` + `/api/listen` push-to-talk; added `FACE:BLINK` and unified English/Hinglish voice command routing; removed 30s video clip recording (`e88dc53`). |
| **Phase 5: Latency, Audio & Task Sync** | `2b6ad02`, `4ff067b`, `e3d4f8e`, `cca9045`, `5ce1b72`, `676896d`, `864db80`, `9482f7c` | Slashed `TFT_CAM` latency via `QQVGA` (`160x120`) 1:1 decode, internal DRAM buffers, and `xTaskNotifyGive`; added `RECAL`/`CAM_FLIP`/`CAM_MIRROR`; added `espeak-ng` TTS + `60.0` RMS Whisper threshold; added `256 KB` PSRAM audio jitter ring buffer + `AUDIO_START`..`AUDIO_END` whole-sentence buffering; added `CAM_OFF`/`CAM_ON`; synced `SPEAKING` → `HAPPY` → `IDLE` & `SLEEPY`/`SLEEPING` timers on ESP32. |
| **Phase 6: Wired 28 FPS & Audio Routing** | `b89d6aa`, `0ae020e`, `f46e5b2`, `0a178e1`, `d469492` | Verified native USB (`CDCOnBoot=cdc`, `/dev/cu.usbmodem101`) vs UART (`CDCOnBoot=default`, `/dev/cu.usbmodem5D4D1033641`) and boosted UART0 to `2000000` baud (`IOSSIOSPEED`) + `QVGA q22` for **~25.5–28 FPS**; auto-started local WebRTC video on `127.0.0.1:8080`. |
| **Phase 7: Retro Vinyl Music Mode** | `61b2ce5`, `1c90c84`, `fe92a8e`, `f1ac4d9`, `06581a5`, `63ee818`, `7144598`, `277f118`, `abd8b85` | Built **Style 2** Retro Vinyl Web UI + **Design A** face-free TFT screen (spinning vinyl + tonearm, golden `NOW PLAYING`, scrolling title + artist, Blue/Green VU bars); added Spotify/Apple Music/Chrome & Safari YouTube/`playerctl` detection + `TRACK:` sync; added live `BlackHole 2ch` (Mac) and `parec @DEFAULT_MONITOR@` (Pi) → ESP32 `UDP :8888` speaker streaming. |

---

## 3. Hardware Audit & Pinout

### 3.1 Core Boards & Peripherals
- **MCU:** ESP32-S3-CAM (`QFN56 rev v0.2`, `16 MB Flash`, `8 MB OPI PSRAM`, Dual-Core 240 MHz, Wi-Fi + BLE 5.0).
  - *Hardware constraint:* ESP32-S3 supports **BLE 5.0 only** (no Classic Bluetooth A2DP sink), so wireless audio uses Wi-Fi (`UDP :8888` / `WSS`).
- **Carrier Board:** OceanLabz `AI-ESP32-S3 EXPANSION BOARD (OL-264-KIT v1.2)`.
- **Host Server:** Raspberry Pi (`raspberrypi-1.tailc8c1f6.ts.net`, 8 GB RAM) running `tara-ai-lab.service`, `ollama`, and Tailscale Funnel; or MacBook over USB-C.

### 3.2 Verified GPIO Map (`esp32_cam_stream.ino`)

| Subsystem | Module | GPIO Pins | Configuration |
|---|---|---|---|
| **Camera** | OV2640 (`ESP32S3_EYE`) | `XCLK=15`, `SIOD=4`, `SIOC=5`, `Y9=16`, `Y8=17`, `Y7=18`, `Y6=12`, `Y5=10`, `Y4=8`, `Y3=9`, `Y2=11`, `VSYNC=6`, `HREF=7`, `PCLK=13` | `VGA` (photos/face), `QQVGA` `160x120` (1:1 `TFT_CAM`), `QVGA` `320x240` (stream). Deinit'd on `CAM_OFF`. |
| **Display** | 1.8" ST7735 `160x128` TFT | `SCK=45`, `MOSI=21`, `CS=3`, `DC=47`, `RST=-1` | `HSPI` @ 40 MHz. `RST` (`GPIO20`) & `BL` (`GPIO19`) share USB-JTAG pins, so `TFT_RST=-1` preserves USB-JTAG. |
| **Speaker** | MAX98357A I2S Amp | `BCLK=14`, `LRC=46`, `DOUT=41` | `16 kHz` 16-bit mono→stereo, backed by `256 KB` PSRAM `audioRing` + `audioPlayTask`. |
| **Microphone** | INMP441 I2S MEMS | `BCLK=2`, `WS=1`, `DIN=42` | `16 kHz` capture (`32-bit >> 13` + DC offset removal). |

### 3.3 Power & USB Port Audit
- **Two USB-C Ports on ESP32-S3-CAM:**
  1. **Native USB (`/dev/cu.usbmodem101`):** Requires `USBMode=hwcdc,CDCOnBoot=cdc` (12 Mbps USB, ~28 FPS).
  2. **UART Bridge (`/dev/cu.usbmodem5D4D1033641`):** Requires `CDCOnBoot=default` (`2000000` baud via macOS `IOSSIOSPEED`, ~25.5–28 FPS at `QVGA q22`).
- **DC Barrel Jack vs. 5V USB-C:** Barrel jack feeds an onboard step-down regulator (`47uF 35V` caps) requiring **7V–12V (≥2A)**. Feeding 5V into the barrel jack drops below ~4V, lighting LEDs/backlight while brownout-looping Wi-Fi. Use a **5V USB-C phone charger/power bank** or a **9V–12V DC barrel adapter** for standalone wireless operation.

---

## 4. System Architecture & Interfaces

```mermaid
flowchart LR
    subgraph ESP["ESP32-S3-CAM (Edge Node)"]
        CAM["OV2640 Camera"]
        TFT["1.8in ST7735 TFT\n(Face / Cam / Design A Vinyl)"]
        MIC["INMP441 I2S Mic"]
        SPK["MAX98357A Speaker\n(256KB PSRAM Ring)"]
    end

    subgraph HOST["Raspberry Pi / MacBook (webrtc_server.py + orchestrator.py)"]
        WS["WebSocketSource (/ws/esp)\nor SerialSource (USB)"]
        AI["Local AI Agent\n(Whisper STT + Ollama qwen2.5:0.5b + espeak-ng)"]
        MUS["Music Watcher\n(playerctl / Spotify / YouTube)"]
        UDP["LAN UDP Audio Streamer (:8888)"]
        WEB["aiohttp Server (:8080)\n+ WebRTC / MJPEG"]
    end

    UI["Web Portal (index.html)\nhttps://raspberrypi-1.tailc8c1f6.ts.net"]

    CAM -->|JPEG Frames / SNAP| WS
    MIC -->|16kHz PCM| WS
    WS -->|Commands & TRACK:| TFT
    WS -->|AUDIO_START..END PCM| SPK
    UDP -->|16kHz Live Music PCM| SPK
    MUS -->|System Audio| UDP
    MUS -->|TRACK: & FACE:MUSIC| WS
    WS <--> AI
    WEB <-->|HTTPS / Tailscale Funnel| UI
```

### 4.1 Repository Files
- [esp32_cam_stream.ino](file:///Users/dev/Downloads/esp32%20arduino%20ide/esp32_cam_stream/esp32_cam_stream.ino): ESP32-S3 firmware (camera, ST7735 TFT + Design A Vinyl screen, I2S audio ring buffer, UDP `:8888`, WSS client, USB-Serial protocol).
- [webrtc_server.py](file:///Users/dev/Downloads/esp32%20arduino%20ide/webrtc_server.py): `aiohttp` + `aiortc` server (`WebSocketSource`, `SerialSource`, `MJPEGSource`, APIs, `esp_wake_loop`, `music_watch_loop`, `_music_udp_streamer`).
- [orchestrator.py](file:///Users/dev/Downloads/esp32%20arduino%20ide/orchestrator.py): Voice command router, local Ollama `qwen2.5:0.5b` planner, `faster-whisper` STT, `espeak-ng`/`piper`/`say` TTS, OpenCV vision fallback.
- [index.html](file:///Users/dev/Downloads/esp32%20arduino%20ide/index.html): Single-file HUD + Style 2 Retro Vinyl Deck portal with WebRTC/MJPEG, hardware controls, activity log, and photo gallery/lightbox.
- [setup.sh](file:///Users/dev/Downloads/esp32%20arduino%20ide/setup.sh) & [start.sh](file:///Users/dev/Downloads/esp32%20arduino%20ide/start.sh): Idempotent Raspberry Pi setup (`python`, `ffmpeg`, `espeak-ng`, `pulseaudio-utils`, `playerctl`, Tailscale Funnel, Ollama, `tara-ai-lab.service`).

### 4.2 HTTP & WebSocket Endpoints (`webrtc_server.py`)
- `GET /` — Serves `index.html` portal.
- `GET /health` — Stream URL, `has_frame`, `frame_seq`.
- `GET /ws/esp?token=jelly-lab-2026` — Authenticated WSS transport for ESP32 frames, mic PCM, `esp_status` JSON, commands, and TTS PCM.
- `GET /stream.mjpg` & `POST /offer` — Low-latency MJPEG & WebRTC video feeds.
- `POST /api/cmd` — Hardware commands (`TFT_FACE`, `TFT_CAM`, `TFT_OFF`, `FACE:*`, `CHIME`, `BEEP`, `SIREN`, `SCALE`, `ECHO_ON/OFF`, `RECAL`, `CAM_FLIP`, `CAM_MIRROR`, `CAM_ON/OFF`, `SNAP`, `WS_VID_ON/OFF`).
- `POST /api/ask`, `POST /api/listen`, `POST /api/speak`, `POST /api/wake` — AI text/voice query, 4s ESP32 mic push-to-talk, direct ESP32 TTS, and wake-word toggle.
- `POST /api/photo`, `GET /api/captures`, `DELETE /api/captures/{name}` — On-demand JPEG snapshot and media gallery management.
- `POST /api/music` & `GET /api/stats` — Music Mode control/transport (`playpause`, `next`, `prev`) and combined Pi + ESP32 + Music telemetry.

---

## 5. Audit Findings & Next-Phase Recommendations
1. **LAN UDP Music Requires Same Subnet:** `UDP :8888` streams system music when Pi/Mac and ESP32 share the same Wi-Fi (`spark-5730`). Cross-network music streaming would require a WSS audio stream fallback.
2. **USB Port Standardization:** Standardizing on the native `USB` port (`/dev/cu.usbmodem101` with `CDCOnBoot=cdc`) gives full 12 Mbps speed without UART baud limits.
3. **VLM Vision Upgrade:** Pulling `ollama pull moondream` on the Raspberry Pi enables full scene/object recognition beyond OpenCV face detection.
4. **Wi-Fi Provisioning:** Moving Wi-Fi credentials from compile-time constants in `esp32_cam_stream.ino` to `Preferences` / captive-portal setup will make the hardware portable across networks.

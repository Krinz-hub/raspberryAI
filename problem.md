# Jelly AI Lab — Current Problems & Technical Bottlenecks (`problem.md`)

A candid audit of the problems currently affecting the **ESP32-S3 + Raspberry Pi / MacBook** system, their root causes, and concrete fixes.

---

## 1. Power & Hardware Problems
1. **DC Barrel Jack Fails to Boot on 5V Adapters**
   - **Symptom:** Green/red LEDs and TFT backlight turn on, but ESP32-S3 never boots Wi-Fi or shows Jelly's face.
   - **Root Cause:** The OceanLabz `OL-264-KIT v1.2` barrel jack feeds an onboard step-down regulator (`47uF 35V` caps) designed for **7V–12V (≥2A)**. A 5V barrel supply drops to ~3.5V–3.8V after regulation, causing brownout resets as soon as Wi-Fi TX starts.
   - **Current Workaround:** Power via **5V USB-C** (phone charger / power bank) or a **9V–12V DC barrel adapter**.
2. **Dual USB-C Port & Build-Flag Mismatch**
   - **Symptom:** Commands and serial video fail silently (`frame_seq: 0`) when the cable is plugged into the wrong USB-C port.
   - **Root Cause:** Native USB (`/dev/cu.usbmodem101`) requires `USBMode=hwcdc,CDCOnBoot=cdc`, whereas the UART bridge (`/dev/cu.usbmodem5D4D1033641`) requires `CDCOnBoot=default`.
   - **Impact:** Switching ports requires reflashing with the matching `CDCOnBoot` flag.
3. **No Classic Bluetooth A2DP on ESP32-S3**
   - **Symptom:** ESP32-S3 cannot pair directly as a Bluetooth speaker to a phone, Mac, or Raspberry Pi.
   - **Root Cause:** ESP32-S3 silicon only includes **BLE 5.0** (no Classic Bluetooth BR/EDR A2DP). All wireless audio must go over Wi-Fi (`UDP :8888` or `WSS`).
4. **Hardcoded Wi-Fi Credentials**
   - **Symptom:** Moving the ESP32 to another Wi-Fi network requires editing `esp32_cam_stream.ino` and reflashing.
   - **Root Cause:** Wi-Fi SSID/password are compile-time constants instead of NVS (`Preferences`) / captive-portal provisioned.

---

## 2. Audio, Speaker & Voice Command Problems
1. **LAN UDP `:8888` Music Streaming Requires Same Subnet**
   - **Symptom:** Live music streamed from Raspberry Pi (`parec`) or Mac (`BlackHole 2ch`) to ESP32 UDP `:8888` will not reach the ESP32 if they are on different networks or behind NAT/Funnel.
   - **Root Cause:** Tailscale Funnel proxies HTTP/WSS (`443`), not raw LAN UDP (`8888`).
   - **Fix Needed:** Add a WSS/HTTP chunked audio fallback when `esp_ip` is not reachable on the local subnet.
2. **TTS Playback Quality & `espeak-ng` Robotic Voice**
   - **Symptom:** Local Pi TTS uses `espeak-ng` at `16 kHz` mono over a small speaker, which sounds robotic compared to neural voices.
   - **Root Cause:** `piper` + a `.onnx` voice model is not yet bundled/downloaded automatically in `setup.sh`.
3. **16 kHz Mono Downsampling for Music**
   - **Symptom:** Music played through the ESP32 MAX98357A speaker is `16 kHz` mono (`32 KB/s`), so high-frequency crispness is limited compared to `44.1 kHz` stereo.
   - **Root Cause:** `AUDIO_SAMPLE_RATE` is fixed at `16000` to match the INMP441 mic and Whisper STT pipeline without reconfiguring I2S clocks mid-session.
4. **Mic Sensitivity & Ambient Noise in `esp_wake_loop`**
   - **Symptom:** Wake word `"Jelly"` or `api_listen` can miss quiet speech from across a room or trigger slow 2s/4s polling cycles.
   - **Root Cause:** Continuous 2s blocking `MIC_SAMPLE` chunks (`64 KB` each) over WSS + `faster-whisper` (`tiny.en`) on Pi CPU introduce ~2–3s turn latency, and no hardware VAD/wake-word engine runs directly on the ESP32 yet.
5. **macOS Requires `BlackHole 2ch` + Sound Output Switch for Mac Music**
   - **Symptom:** Playing Spotify/YouTube on MacBook does not send audio to the ESP32 speaker unless `BlackHole 2ch` (or a Multi-Output Device) is selected as macOS Sound Output.
   - **Root Cause:** macOS CoreAudio has no built-in system loopback device.

---

## 3. Video & Latency Problems
1. **Tailscale Funnel Video Latency & Bandwidth Contention**
   - **Symptom:** Enabling continuous live video (`WS_VID_ON`) over Tailscale Funnel HTTPS/WSS causes 1–3s latency and can compete with mic/TTS traffic.
   - **Root Cause:** Frames travel `ESP32 -> Home Wi-Fi -> Tailscale Funnel Relay -> Pi -> Browser`. Continuous video is disabled by default (`wsVideoEnabled = false`) on Funnel to keep commands and audio snappy.
2. **UART0 Bandwidth Cap (`~25–28 FPS` only at `QVGA q22`)**
   - **Symptom:** Higher resolutions (`VGA` / `SVGA`) over `/dev/cu.usbmodem5D4D1033641` drop FPS sharply.
   - **Root Cause:** Even boosted to `2000000` baud (~200 KB/s max), UART0 cannot sustain high-quality `VGA` JPEGs at 30 FPS (only native USB `/dev/cu.usbmodem101` has 12 Mbps headroom).
3. **Dual `libavdevice` Warning on MacBook Python `.venv`**
   - **Symptom:** Startup prints `objc[...] Class AVFFrameReceiver is implemented in both av/.dylibs and cv2/.dylibs` on macOS.
   - **Root Cause:** Both `av` (PyAV) and `opencv-python` bundle their own `libavdevice` dylibs in `.venv`. (Non-fatal, but noisy.)

---

## 4. Music Mode & UI Problems
1. **Browser-Based Spotify Web Player Not Detected on macOS**
   - **Symptom:** Spotify Desktop app, Apple Music, and YouTube/YouTube Music tabs in Chrome/Safari are detected on macOS, but `open.spotify.com` in Chrome/Safari is not yet in the AppleScript URL filter.
   - **Root Cause:** AppleScript currently checks `youtube.com/watch` and `music.youtube.com/watch` for Chrome/Safari tabs.
2. **No Pause Detection for YouTube Browser Tabs on macOS**
   - **Symptom:** On macOS, if a YouTube tab is open and paused (not closed), `osascript` still sees the tab URL and keeps `music.playing = true` until the tab is closed or switched away.
   - **Root Cause:** Browser tab AppleScript cannot directly read HTML5 `<video>.paused` state without executing JS in the browser tab. (Linux `playerctl` handles play/pause accurately via MPRIS.)
3. **No Live Audio-Reactive FFT on `1.8" TFT` VU Bars**
   - **Symptom:** The Blue/Green 10-bar VU equalizer in Design A (`drawMusicScreen`) animates smoothly via `sinf(tick)` rather than real-time FFT amplitude of the playing song.
   - **Root Cause:** `audioPlayTask` does not yet compute RMS/band energy from `audioRing` to drive the TFT VU bar heights.

---

## 5. Raspberry Pi & Local AI Problems
1. **`ollama` `llama-server` Missing Binary on Fresh/Partial Pi Installs**
   - **Symptom:** `ollama run qwen2.5:0.5b` failed with `Error: 500 ... llama-server binary not found`.
   - **Root Cause:** Partial `/usr/local/bin/ollama` install without `/usr/local/lib/ollama/llama-server`. (`setup.sh` now checks for `llama-server` and re-runs the official installer, but existing Pis must re-run `./setup.sh`.)
2. **Object/Scene Vision Requires Manual `moondream` Pull**
   - **Symptom:** Asking `"what is in my hand?"` falls back to OpenCV Haar-cascade face detection (`"Pull moondream in Ollama for object recognition"`).
   - **Root Cause:** `setup.sh` pulls `qwen2.5:0.5b` (SLM) by default, not a multimodal VLM (`moondream`), to conserve Pi RAM/disk.
3. **No Automated Test Suite**
   - **Symptom:** Regressions in `SerialSource`, `WebSocketSource`, or `esp_cam_stream.ino` command parsing are only caught via live hardware/curl testing.
   - **Root Cause:** No unit/integration test suite exists yet for `orchestrator.py` and `webrtc_server.py`.

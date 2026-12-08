#include "esp_camera.h"
#include <WiFi.h>
#include <WebServer.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <TJpg_Decoder.h>
#include <ESP_I2S.h>
#include <math.h>
#include <strings.h>

#define ENABLE_TFT 0

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) MAX98357A I2S Amplifier
#define I2S_BCLK 14
#define I2S_LRC  46
#define I2S_DOUT 41
#define AUDIO_SAMPLE_RATE 16000

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) INMP441 I2S Microphone
#define MIC_BCLK 2
#define MIC_WS   1
#define MIC_DIN  42
#define ECHO_SECONDS 3
#define ECHO_SAMPLES (AUDIO_SAMPLE_RATE * ECHO_SECONDS)

static I2SClass i2s;
static I2SClass i2sMic;
static bool audioReady = false;
static bool micReady = false;
static volatile bool echoMode = true;
static int16_t* echoBuf = nullptr;

// Primary pinout: ESP32-S3-EYE / Freenove ESP32-S3 WROOM N16R8
struct CamPins {
  int pwdn, reset, xclk, siod, sioc;
  int y9, y8, y7, y6, y5, y4, y3, y2;
  int vsync, href, pclk;
  const char* name;
};

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) 1.8" ST7735 TFT pins
// Note: Board routes RST->GPIO20 and BL->GPIO19, which are shared with the
// native USB-JTAG/Serial port. Keep RST=-1 and don't drive BL while using
// the USB-JTAG port so USB Serial stays alive (or switch cable to COM/UART).
#define TFT_SCK  45
#define TFT_MOSI 21
#define TFT_CS   3
#define TFT_DC   47
#define TFT_RST  -1

static SPIClass tftSPI(HSPI);
static Adafruit_ST7735 tft(&tftSPI, TFT_CS, TFT_DC, TFT_RST);
static bool tftReady = false;
static volatile bool tftEnabled = false;
static uint8_t* tftJpgBuf = nullptr;
static uint16_t* tftRgbBuf = nullptr;
static size_t tftJpgLen = 0;
static SemaphoreHandle_t tftMutex = nullptr;
static volatile bool tftHasNewFrame = false;

#define TFT_IMG_W 160
#define TFT_IMG_H 120

bool tftOutput(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (!tftRgbBuf || x >= TFT_IMG_W || y >= TFT_IMG_H) return false;
  uint16_t copyW = (x + w > TFT_IMG_W) ? (TFT_IMG_W - x) : w;
  uint16_t copyH = (y + h > TFT_IMG_H) ? (TFT_IMG_H - y) : h;
  for (uint16_t row = 0; row < copyH; row++) {
    memcpy(&tftRgbBuf[(y + row) * TFT_IMG_W + x], &bitmap[row * w], copyW * sizeof(uint16_t));
  }
  return true;
}

void tftTask(void* param) {
  static uint8_t* localBuf = nullptr;
  for (;;) {
    if (tftReady && tftEnabled && tftHasNewFrame && xSemaphoreTake(tftMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
      size_t len = tftJpgLen;
      if (len > 0 && len <= 65536) {
        if (!localBuf) localBuf = (uint8_t*)ps_malloc(65536);
        if (localBuf) {
          memcpy(localBuf, tftJpgBuf, len);
          tftHasNewFrame = false;
          xSemaphoreGive(tftMutex);
          if (TJpgDec.drawJpg(0, 0, localBuf, len) == JDR_OK) {
            tft.startWrite();
            tft.setAddrWindow(0, 4, TFT_IMG_W, TFT_IMG_H);
            tft.writePixels(tftRgbBuf, TFT_IMG_W * TFT_IMG_H);
            tft.endWrite();
          }
          vTaskDelay(1);
          continue;
        }
      }
      xSemaphoreGive(tftMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static const CamPins PINS_S3_EYE = {
  -1, -1, 15, 4, 5,
  16, 17, 18, 12, 10, 8, 9, 11,
  6, 7, 13,
  "ESP32S3_EYE"
};

static const CamPins PINS_XIAO_S3 = {
  -1, -1, 10, 40, 39,
  48, 11, 12, 14, 16, 18, 17, 15,
  38, 47, 13,
  "XIAO_ESP32S3"
};

static WebServer server(80);
static WiFiServer streamServer(81);
static WiFiClient streamClient;
static bool serialStreamMode = false;
static uint8_t jpgScaleForTft = 4;

bool initCameraWithPins(const CamPins& p, framesize_t size, int fbCount, camera_fb_location_t loc) {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = p.y2;
  config.pin_d1 = p.y3;
  config.pin_d2 = p.y4;
  config.pin_d3 = p.y5;
  config.pin_d4 = p.y6;
  config.pin_d5 = p.y7;
  config.pin_d6 = p.y8;
  config.pin_d7 = p.y9;
  config.pin_xclk = p.xclk;
  config.pin_pclk = p.pclk;
  config.pin_vsync = p.vsync;
  config.pin_href = p.href;
  config.pin_sccb_sda = p.siod;
  config.pin_sccb_scl = p.sioc;
  config.pin_pwdn = p.pwdn;
  config.pin_reset = p.reset;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = (loc == CAMERA_FB_IN_PSRAM) ? FRAMESIZE_UXGA : size;
  config.jpeg_quality = 15;
  config.fb_count = fbCount;
  config.fb_location = loc;
  config.grab_mode = fbCount > 1 ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;
  config.jpeg_buffer_size = 0;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init (%s) failed: 0x%x\n", p.name, err);
    return false;
  }
  sensor_t* s = esp_camera_sensor_get();
  if (s) {
    s->set_framesize(s, size);
    s->set_vflip(s, 1);
  }
  jpgScaleForTft = (size == FRAMESIZE_VGA) ? 4 : 2;
  Serial.printf("Camera initialized (%s)\n", p.name);
  return true;
}

void playTone(float freqHz, int durationMs, int16_t amplitude = 14000) {
  if (!audioReady) return;
  const int totalSamples = (AUDIO_SAMPLE_RATE * durationMs) / 1000;
  const int fadeSamples = min(totalSamples / 6, (AUDIO_SAMPLE_RATE * 10) / 1000);
  int16_t buf[512]; // stereo L+R pairs (256 frames)
  int idx = 0;
  for (int i = 0; i < totalSamples; i++) {
    float env = 1.0f;
    if (fadeSamples > 0) {
      if (i < fadeSamples) env = (float)i / fadeSamples;
      else if (i > totalSamples - fadeSamples) env = (float)(totalSamples - i) / fadeSamples;
    }
    float s = (freqHz > 0.0f) ? sinf(2.0f * PI * freqHz * (float)i / AUDIO_SAMPLE_RATE) : 0.0f;
    int16_t sample = (int16_t)(s * amplitude * env);
    buf[idx++] = sample;
    buf[idx++] = sample;
    if (idx == 512) {
      i2s.write((const uint8_t*)buf, idx * sizeof(int16_t));
      idx = 0;
    }
  }
  if (idx > 0) {
    i2s.write((const uint8_t*)buf, idx * sizeof(int16_t));
  }
}

void playSoundPreset(const String& name) {
  if (!audioReady) return;
  if (name == "beep") {
    playTone(880.0f, 150);
  } else if (name == "siren") {
    for (int r = 0; r < 2; r++) {
      for (int f = 500; f <= 1100; f += 50) playTone((float)f, 25);
      for (int f = 1100; f >= 500; f -= 50) playTone((float)f, 25);
    }
  } else if (name == "scale") {
    const float notes[] = {261.63f, 293.66f, 329.63f, 349.23f, 392.00f, 440.00f, 493.88f, 523.25f};
    for (float f : notes) {
      playTone(f, 120);
      playTone(0.0f, 20);
    }
  } else {
    // Default startup chime: C5 - E5 - G5 - C6
    const float chime[] = {523.25f, 659.25f, 783.99f, 1046.50f};
    for (float f : chime) {
      playTone(f, 110);
      playTone(0.0f, 15);
    }
  }
}

void echoTask(void* param) {
  int32_t rxBuf[256]; // 128 stereo frames (L+R)
  int16_t txBuf[256]; // 128 stereo frames (L+R)
  for (;;) {
    if (!echoMode || !micReady || !audioReady || !echoBuf) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    // 1. Listen for 3 seconds
    Serial.println("[ECHO] Listening for 3s...");
    // Flush stale DMA samples briefly
    for (int f = 0; f < 4; f++) {
      i2sMic.readBytes((char*)rxBuf, sizeof(rxBuf));
    }

    size_t idx = 0;
    int64_t dcSum = 0;
    while (idx < ECHO_SAMPLES && echoMode) {
      size_t got = i2sMic.readBytes((char*)rxBuf, sizeof(rxBuf));
      int frames = got / (2 * sizeof(int32_t));
      for (int i = 0; i < frames && idx < ECHO_SAMPLES; i++) {
        // Combine L + R (INMP441 outputs 0 on the unselected channel)
        int32_t s32 = (rxBuf[i * 2] >> 13) + (rxBuf[i * 2 + 1] >> 13);
        if (s32 > 32767) s32 = 32767;
        else if (s32 < -32768) s32 = -32768;
        echoBuf[idx++] = (int16_t)s32;
        dcSum += s32;
      }
    }
    if (!echoMode) continue;

    // Remove DC offset and apply clean gain
    int32_t dc = (int32_t)(dcSum / (int64_t)ECHO_SAMPLES);
    for (size_t i = 0; i < ECHO_SAMPLES; i++) {
      int32_t v = ((int32_t)echoBuf[i] - dc) * 2;
      if (v > 32767) v = 32767;
      else if (v < -32768) v = -32768;
      echoBuf[i] = (int16_t)v;
    }

    // 2. Repeat from speaker
    Serial.println("[ECHO] Repeating 3s...");
    size_t pos = 0;
    while (pos < ECHO_SAMPLES && echoMode) {
      int n = min((size_t)128, ECHO_SAMPLES - pos);
      for (int i = 0; i < n; i++) {
        int16_t s = echoBuf[pos + i];
        txBuf[i * 2] = s;
        txBuf[i * 2 + 1] = s;
      }
      i2s.write((const uint8_t*)txBuf, n * 4);
      pos += n;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void initAudio() {
  i2s.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT);
  if (!i2s.begin(I2S_MODE_STD, AUDIO_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("I2S speaker init failed");
    return;
  }
  audioReady = true;
  Serial.printf("I2S speaker ready (BCLK=%d, LRC=%d, DOUT=%d)\n", I2S_BCLK, I2S_LRC, I2S_DOUT);
  playSoundPreset("chime");

  i2sMic.setPins(MIC_BCLK, MIC_WS, -1, MIC_DIN);
  if (!i2sMic.begin(I2S_MODE_STD, AUDIO_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("I2S mic init failed");
    return;
  }
  echoBuf = (int16_t*)ps_malloc(ECHO_SAMPLES * sizeof(int16_t));
  if (!echoBuf) {
    echoBuf = (int16_t*)malloc(ECHO_SAMPLES * sizeof(int16_t));
  }
  micReady = (echoBuf != nullptr);
  if (micReady) {
    Serial.printf("I2S mic ready (BCLK=%d, WS=%d, DIN=%d). 3s echo pipeline active.\n", MIC_BCLK, MIC_WS, MIC_DIN);
    xTaskCreatePinnedToCore(echoTask, "echoTask", 8192, nullptr, 1, nullptr, 0);
  }
}

void setTftEnabled(bool on) {
  if (!tftReady) return;
  tftEnabled = on;
  if (on) {
    tft.enableDisplay(true);
  } else {
    tft.fillScreen(ST77XX_BLACK);
    tft.enableDisplay(false);
  }
}

void initTFT() {
  tftSPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1); // 160x128 landscape
  tft.setSPISpeed(40000000);
  tft.fillScreen(ST77XX_BLACK);
  tftEnabled = false;
  tft.enableDisplay(false);

  TJpgDec.setJpgScale(jpgScaleForTft);
  TJpgDec.setSwapBytes(false);
  TJpgDec.setCallback(tftOutput);

  tftJpgBuf = (uint8_t*)ps_malloc(65536);
  tftRgbBuf = (uint16_t*)heap_caps_malloc(TFT_IMG_W * TFT_IMG_H * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!tftRgbBuf) {
    tftRgbBuf = (uint16_t*)ps_malloc(TFT_IMG_W * TFT_IMG_H * sizeof(uint16_t));
  }
  tftMutex = xSemaphoreCreateMutex();
  tftReady = (tftJpgBuf != nullptr && tftRgbBuf != nullptr && tftMutex != nullptr);
  if (tftReady) {
    xTaskCreatePinnedToCore(tftTask, "tftTask", 8192, nullptr, 1, nullptr, 0);
  }
  Serial.println("OceanLabz ST7735 128x160 TFT ready (initially OFF)");
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true);
  delay(200);

  Serial.println("Scanning WiFi networks...");
  int n = WiFi.scanNetworks();
  String targetSsid = "";

  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    int rssi = WiFi.RSSI(i);
    wifi_auth_mode_t auth = WiFi.encryptionType(i);
    Serial.printf("  [%d] %s (%d dBm) auth=%d\n", i, ssid.c_str(), rssi, (int)auth);

    if (ssid == "spark-5730" || ssid == "5730") {
      targetSsid = ssid;
    } else if (targetSsid.isEmpty() && auth == WIFI_AUTH_OPEN &&
               strcasestr(ssid.c_str(), "spark") != nullptr) {
      targetSsid = ssid;
    }
  }

  if (targetSsid.isEmpty()) {
    targetSsid = "spark-5730";
  }

  Serial.printf("Connecting to WiFi: %s\n", targetSsid.c_str());
  WiFi.begin(targetSsid.c_str());

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 12000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setSleep(false);
    Serial.print("WIFI_IP: ");
    Serial.println(WiFi.localIP());
    Serial.print("STREAM_URL: http://");
    Serial.print(WiFi.localIP());
    Serial.println(":81/stream");
  } else {
    Serial.println("STA WiFi failed; starting fallback AP ESP32-CAM-S3");
    WiFi.mode(WIFI_AP);
    WiFi.softAP("ESP32-CAM-S3", "12345678");
    Serial.print("AP_IP: ");
    Serial.println(WiFi.softAPIP());
  }
}

void setup() {
  Serial.setRxBufferSize(8192);
  Serial.begin(115200);
  Serial.setTimeout(50);
  delay(500);
  Serial.println("\nBooting ESP32-S3 Camera Streamer...");

  connectWiFi();

  Serial.printf("PSRAM found=%d size=%u\n", psramFound(), (unsigned)ESP.getPsramSize());
  bool camOk = false;
  if (psramFound()) {
    camOk = initCameraWithPins(PINS_S3_EYE, FRAMESIZE_VGA, 2, CAMERA_FB_IN_PSRAM);
  }
  if (!camOk) {
    esp_camera_deinit();
    delay(50);
    camOk = initCameraWithPins(PINS_S3_EYE, FRAMESIZE_QVGA, 1, CAMERA_FB_IN_DRAM);
  }
  if (!camOk) {
    esp_camera_deinit();
    delay(50);
    camOk = initCameraWithPins(PINS_XIAO_S3, FRAMESIZE_QVGA, 1, CAMERA_FB_IN_DRAM);
  }
  if (!camOk) {
    Serial.println("FATAL: Camera init failed on all pinouts");
  }

  initTFT();
  initAudio();

  server.on("/", []() {
    server.send(200, "text/html",
      "<html><body><h3>ESP32-S3 Camera</h3><img src='http://" +
      (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : WiFi.softAPIP().toString()) +
      ":81/stream' /></body></html>");
  });
  server.on("/capture", []() {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) {
      server.send(500, "text/plain", "Camera capture failed");
      return;
    }
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send_P(200, "image/jpeg", (const char*)fb->buf, fb->len);
    esp_camera_fb_return(fb);
  });
  server.on("/sound", []() {
    String type = server.hasArg("type") ? server.arg("type") : "chime";
    playSoundPreset(type);
    server.send(200, "text/plain", "Played: " + type);
  });
  server.on("/echo", []() {
    if (server.hasArg("on")) {
      echoMode = (server.arg("on") == "1" || server.arg("on") == "true");
    }
    server.send(200, "text/plain", echoMode ? "echo=ON" : "echo=OFF");
  });
  server.on("/tft", []() {
    if (server.hasArg("on")) {
      setTftEnabled(server.arg("on") == "1" || server.arg("on") == "true");
    }
    server.send(200, "text/plain", tftEnabled ? "tft=ON" : "tft=OFF");
  });
  server.begin();
  streamServer.begin();
  Serial.println("HTTP servers ready (port 80 and 81). Send STREAM over Serial for USB mode.");
}

void sendHttpFrame(WiFiClient& client, camera_fb_t* fb) {
  char hdr[96];
  int hlen = snprintf(
    hdr, sizeof(hdr),
    "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
    (unsigned)fb->len
  );
  client.write((const uint8_t*)hdr, hlen);
  client.write(fb->buf, fb->len);
  client.write((const uint8_t*)"\r\n", 2);
}

void sendSerialFrame(camera_fb_t* fb) {
  uint8_t header[8];
  header[0] = 0xAA;
  header[1] = 0x55;
  header[2] = 0xAA;
  header[3] = 0x55;
  uint32_t len = fb->len;
  header[4] = len & 0xFF;
  header[5] = (len >> 8) & 0xFF;
  header[6] = (len >> 16) & 0xFF;
  header[7] = (len >> 24) & 0xFF;
  Serial.write(header, 8);
  Serial.write(fb->buf, fb->len);
}

void loop() {
  server.handleClient();

  while (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "STREAM") {
      serialStreamMode = true;
    } else if (cmd == "STOP") {
      serialStreamMode = false;
    } else if (cmd == "CHIME") {
      playSoundPreset("chime");
    } else if (cmd == "BEEP") {
      playSoundPreset("beep");
    } else if (cmd == "SIREN") {
      playSoundPreset("siren");
    } else if (cmd == "SCALE") {
      playSoundPreset("scale");
    } else if (cmd == "ECHO_ON") {
      echoMode = true;
    } else if (cmd == "ECHO_OFF") {
      echoMode = false;
    } else if (cmd == "TFT_ON") {
      setTftEnabled(true);
    } else if (cmd == "TFT_OFF") {
      setTftEnabled(false);
    } else if (cmd == "AUDIO_RAW") {
      // Packetized 16kHz 16-bit mono PCM: [0x55, 0xAA, lenLo, lenHi, ...samples]
      unsigned long lastRx = millis();
      int16_t monoBuf[512];
      int16_t stereoBuf[1024];
      uint8_t state = 0;
      uint16_t pktBytes = 0;
      uint16_t gotBytes = 0;
      uint8_t* rawPtr = (uint8_t*)monoBuf;
      Serial.setTimeout(200);
      while (millis() - lastRx < 1500) {
        if (state == 0) {
          if (Serial.available()) {
            uint8_t b = Serial.read();
            lastRx = millis();
            if (b == 0x55) state = 1;
          } else {
            delay(1);
          }
        } else if (state == 1) {
          if (Serial.available()) {
            uint8_t b = Serial.read();
            lastRx = millis();
            state = (b == 0xAA) ? 2 : (b == 0x55 ? 1 : 0);
          } else {
            delay(1);
          }
        } else if (state == 2) {
          if (Serial.available() >= 2) {
            uint8_t lo = Serial.read();
            uint8_t hi = Serial.read();
            pktBytes = lo | ((uint16_t)hi << 8);
            gotBytes = 0;
            lastRx = millis();
            if (pktBytes == 0 || pktBytes > sizeof(monoBuf) || (pktBytes & 1)) {
              state = 0;
            } else {
              state = 3;
            }
          } else {
            delay(1);
          }
        } else if (state == 3) {
          int avail = Serial.available();
          if (avail > 0) {
            int want = min(avail, (int)(pktBytes - gotBytes));
            int n = Serial.readBytes((char*)(rawPtr + gotBytes), want);
            if (n > 0) {
              gotBytes += n;
              lastRx = millis();
            }
            if (gotBytes >= pktBytes) {
              int samples = pktBytes / 2;
              for (int i = 0; i < samples; i++) {
                int32_t v = ((int32_t)monoBuf[i] * 3) >> 1; // 1.5x gain
                if (v > 32767) v = 32767;
                else if (v < -32768) v = -32768;
                int16_t s = (int16_t)v;
                stereoBuf[i * 2] = s;
                stereoBuf[i * 2 + 1] = s;
              }
              i2s.write((const uint8_t*)stereoBuf, samples * 4);
              state = 0;
            }
          } else {
            delay(1);
          }
        }
      }
      Serial.setTimeout(50);
    }
  }

  if (!streamClient || !streamClient.connected()) {
    WiFiClient newClient = streamServer.available();
    if (newClient) {
      streamClient = newClient;
      streamClient.setNoDelay(true);
      unsigned long t = millis();
      while (streamClient.connected() && millis() - t < 500) {
        if (streamClient.available()) {
          String line = streamClient.readStringUntil('\n');
          if (line == "\r" || line.length() == 0) break;
        }
      }
      streamClient.print(
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Access-Control-Allow-Origin: *\r\n\r\n"
      );
    }
  }

  bool needHttp = streamClient && streamClient.connected();
  if (needHttp || serialStreamMode || (tftReady && tftEnabled)) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb) {
      if (needHttp) {
        sendHttpFrame(streamClient, fb);
      }
      if (serialStreamMode) {
        sendSerialFrame(fb);
      }
      if (tftReady && tftEnabled && !tftHasNewFrame && fb->len <= 65536) {
        if (xSemaphoreTake(tftMutex, 0) == pdTRUE) {
          memcpy(tftJpgBuf, fb->buf, fb->len);
          tftJpgLen = fb->len;
          tftHasNewFrame = true;
          xSemaphoreGive(tftMutex);
        }
      }
      esp_camera_fb_return(fb);
    }
    yield();
  } else {
    delay(5);
  }
}

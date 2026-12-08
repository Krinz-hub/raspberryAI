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

// Primary camera pinout: ESP32-S3-EYE / Freenove ESP32-S3 WROOM N16R8
struct CamPins {
  int pwdn, reset, xclk, siod, sioc;
  int y9, y8, y7, y6, y5, y4, y3, y2;
  int vsync, href, pclk;
  const char* name;
};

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
static volatile bool echoMode = false;
static int16_t* echoBuf = nullptr;
static SemaphoreHandle_t micMutex = nullptr;

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) 1.8" ST7735 TFT pins
// RST->GPIO20 and BL->GPIO19 share USB-JTAG pins, so RST=-1 keeps USB active.
#define TFT_SCK  45
#define TFT_MOSI 21
#define TFT_CS   3
#define TFT_DC   47
#define TFT_RST  -1

#define TFT_W 160
#define TFT_H 128
#define TFT_IMG_W 160
#define TFT_IMG_H 120

enum TftMode { TFT_OFF = 0, TFT_FACE = 1, TFT_CAM = 2 };
enum FaceState {
  FACE_IDLE = 0,
  FACE_LISTENING = 1,
  FACE_THINKING = 2,
  FACE_SCANNING = 3,
  FACE_SPEAKING = 4,
  FACE_HAPPY = 5,
  FACE_SLEEPY = 6,
  FACE_SLEEPING = 7,
  FACE_RECORDING = 8,
  FACE_BLUSH = 9,
  FACE_ANGRY = 10
};

static SPIClass tftSPI(HSPI);
static Adafruit_ST7735 tft(&tftSPI, TFT_CS, TFT_DC, TFT_RST);
static GFXcanvas16* faceCanvas = nullptr;
static bool tftReady = false;
static volatile TftMode tftMode = TFT_FACE;
static volatile FaceState faceState = FACE_IDLE;
static volatile unsigned long lastActivityMs = 0;
static uint8_t* tftJpgBuf = nullptr;
static uint16_t* tftRgbBuf = nullptr;
static size_t tftJpgLen = 0;
static SemaphoreHandle_t tftMutex = nullptr;
static volatile bool tftHasNewFrame = false;

bool tftOutput(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (!tftRgbBuf || x >= TFT_IMG_W || y >= TFT_IMG_H) return false;
  uint16_t copyW = (x + w > TFT_IMG_W) ? (TFT_IMG_W - x) : w;
  uint16_t copyH = (y + h > TFT_IMG_H) ? (TFT_IMG_H - y) : h;
  for (uint16_t row = 0; row < copyH; row++) {
    memcpy(&tftRgbBuf[(y + row) * TFT_IMG_W + x], &bitmap[row * w], copyW * sizeof(uint16_t));
  }
  return true;
}

void drawCuteFace(uint32_t tick) {
  if (!faceCanvas) return;
  GFXcanvas16& c = *faceCanvas;
  c.fillScreen(ST77XX_BLACK);

  FaceState st = faceState;
  unsigned long idleElapsed = millis() - lastActivityMs;
  bool idleRandomBlush = false;
  bool idleWink = false;
  if (st == FACE_IDLE) {
    if (idleElapsed >= 60000UL) st = FACE_SLEEPING;
    else if (idleElapsed >= 40000UL) st = FACE_SLEEPY;
    else {
      // Lively random idle mood every ~4.5s (100 ticks)
      uint32_t moodSlot = (tick / 100) % 5;
      if (moodSlot == 2 && (tick % 100) < 45) idleRandomBlush = true;
      else if (moodSlot == 4 && (tick % 100) < 25) idleWink = true;
    }
  }

  uint16_t eyeCol = ST77XX_CYAN;
  if (st == FACE_LISTENING) eyeCol = ST77XX_GREEN;
  else if (st == FACE_SCANNING) eyeCol = ST77XX_YELLOW;
  else if (st == FACE_THINKING) eyeCol = 0x7D7C;
  else if (st == FACE_HAPPY) eyeCol = ST77XX_MAGENTA;
  else if (st == FACE_BLUSH || idleRandomBlush) eyeCol = 0xF81F; // warm pink/magenta
  else if (st == FACE_ANGRY) eyeCol = ST77XX_RED;
  else if (st == FACE_SLEEPY || st == FACE_SLEEPING) eyeCol = 0x5AEB;
  else if (st == FACE_RECORDING) eyeCol = ST77XX_WHITE;

  int lx = 34, rx = 98, ey = 32, ew = 28, eh = 34;
  int lookX = 0, lookY = 0;
  if (st == FACE_THINKING) {
    lookX = (int)(sinf(tick * 0.25f) * 8.0f);
    lookY = -4;
  } else if (st == FACE_IDLE) {
    uint32_t phase = (tick / 35) % 6;
    if (phase == 1) { lookX = -6; lookY = -2; }
    else if (phase == 2) { lookX = 6; lookY = 1; }
    else if (phase == 4) { lookX = -4; lookY = 3; }
    else if (phase == 5) { lookX = 5; lookY = -3; }
  }

  bool blinking = (st == FACE_IDLE || st == FACE_SPEAKING || st == FACE_RECORDING || st == FACE_BLUSH) && ((tick % 65) > 61);

  if (st == FACE_SLEEPING) {
    c.fillRoundRect(lx, ey + 18, ew, 4, 2, eyeCol);
    c.fillRoundRect(rx, ey + 18, ew, 4, 2, eyeCol);
    int zOff = (tick / 3) % 18;
    c.setTextColor(eyeCol);
    c.setTextSize(1);
    c.setCursor(124, 26 - zOff);
    c.print("z");
    c.setCursor(134, 18 - ((zOff + 6) % 18));
    c.print("Z");
  } else if (st == FACE_HAPPY) {
    for (int t = 0; t < 4; t++) {
      c.drawLine(lx, ey + 18 + t, lx + ew / 2, ey + 4 + t, eyeCol);
      c.drawLine(lx + ew / 2, ey + 4 + t, lx + ew, ey + 18 + t, eyeCol);
      c.drawLine(rx, ey + 18 + t, rx + ew / 2, ey + 4 + t, eyeCol);
      c.drawLine(rx + ew / 2, ey + 4 + t, rx + ew, ey + 18 + t, eyeCol);
    }
  } else if (st == FACE_ANGRY) {
    // Fierce angled eyes + angry brows
    int shake = ((tick / 3) % 2 == 0) ? 1 : -1;
    c.fillRoundRect(lx + shake, ey + 8, ew, 22, 6, ST77XX_RED);
    c.fillRoundRect(rx + shake, ey + 8, ew, 22, 6, ST77XX_RED);
    // Slanted black mask across top of eyes for angry brow
    c.fillTriangle(lx - 2, ey, lx + ew + 4, ey, lx + ew + 4, ey + 16, ST77XX_BLACK);
    c.fillTriangle(rx - 4, ey, rx + ew + 2, ey, rx - 4, ey + 16, ST77XX_BLACK);
    for (int t = 0; t < 3; t++) {
      c.drawLine(lx - 2, ey + t, lx + ew + 2, ey + 13 + t, ST77XX_RED);
      c.drawLine(rx - 2, ey + 13 + t, rx + ew + 2, ey + t, ST77XX_RED);
    }
  } else if (blinking) {
    c.fillRoundRect(lx + lookX, ey + eh / 2 - 2, ew, 5, 2, eyeCol);
    c.fillRoundRect(rx + lookX, ey + eh / 2 - 2, ew, 5, 2, eyeCol);
  } else {
    int curH = eh;
    if (st == FACE_LISTENING) curH = 38;
    else if (st == FACE_SCANNING) curH = 24;
    else if (st == FACE_SLEEPY) curH = 14;
    int curY = ey + (eh - curH) / 2 + lookY;
    c.fillRoundRect(lx + lookX, curY, ew, curH, 8, eyeCol);
    if (idleWink) {
      c.fillRoundRect(rx + lookX, ey + eh / 2 - 2, ew, 5, 2, eyeCol);
    } else {
      c.fillRoundRect(rx + lookX, curY, ew, curH, 8, eyeCol);
    }
    if (curH >= 20) {
      c.fillCircle(lx + lookX + 8, curY + 8, 3, ST77XX_WHITE);
      if (!idleWink) c.fillCircle(rx + lookX + 8, curY + 8, 3, ST77XX_WHITE);
    }
  }

  // Cute rosy blush cheeks for FACE_BLUSH or random idle blush
  if (st == FACE_BLUSH || idleRandomBlush) {
    uint16_t cheekCol = 0xF98C; // soft rose pink
    int pulse = ((tick / 6) % 2);
    c.fillRoundRect(20, 70, 18, 9 + pulse, 4, cheekCol);
    c.fillRoundRect(122, 70, 18, 9 + pulse, 4, cheekCol);
  }

  // Recording indicator
  if (st == FACE_RECORDING) {
    if ((tick / 8) % 2 == 0) {
      c.fillCircle(14, 14, 5, ST77XX_RED);
    }
    c.setTextColor(ST77XX_RED);
    c.setTextSize(1);
    c.setCursor(24, 11);
    c.print("REC");
  }

  // Mouth / status indicator at bottom
  int mx = 80, my = 96;
  if (st == FACE_SPEAKING) {
    int openH = 6 + (int)(fabsf(sinf(tick * 0.6f)) * 16.0f);
    c.fillRoundRect(mx - 18, my - openH / 2, 36, openH, 6, eyeCol);
  } else if (st == FACE_LISTENING) {
    for (int b = -3; b <= 3; b++) {
      int bh = 6 + (int)(fabsf(sinf(tick * 0.45f + b * 0.8f)) * 16.0f);
      c.fillRoundRect(mx + b * 10 - 3, my - bh / 2, 6, bh, 2, eyeCol);
    }
  } else if (st == FACE_THINKING) {
    for (int d = -1; d <= 1; d++) {
      int dy = (int)(sinf(tick * 0.4f + d * 1.1f) * 5.0f);
      c.fillCircle(mx + d * 16, my + dy, 4, eyeCol);
    }
  } else if (st == FACE_SCANNING) {
    int scanY = 12 + ((tick * 6) % 100);
    c.drawFastHLine(16, scanY, 128, ST77XX_YELLOW);
    c.drawFastHLine(16, scanY + 1, 128, ST77XX_YELLOW);
    c.fillRoundRect(mx - 20, my, 40, 4, 2, eyeCol);
  } else if (st == FACE_ANGRY) {
    // Angry zig/frown mouth
    c.fillRoundRect(mx - 16, my, 32, 6, 3, ST77XX_RED);
    c.fillRect(mx - 16, my + 4, 32, 4, ST77XX_BLACK);
  } else if (st == FACE_BLUSH || idleRandomBlush) {
    // Cute 'w' cat-smile
    c.fillCircle(mx - 6, my, 5, eyeCol);
    c.fillCircle(mx + 6, my, 5, eyeCol);
    c.fillRect(mx - 12, my - 6, 24, 6, ST77XX_BLACK);
  } else if (st == FACE_SLEEPY) {
    int yawnR = 4 + (int)(fabsf(sinf(tick * 0.12f)) * 4.0f);
    c.fillCircle(mx, my, yawnR, eyeCol);
  } else if (st == FACE_SLEEPING) {
    c.fillRoundRect(mx - 8, my, 16, 3, 1, eyeCol);
  } else if (st == FACE_HAPPY) {
    c.fillRoundRect(mx - 18, my - 4, 36, 12, 6, eyeCol);
    c.fillRect(mx - 18, my - 6, 36, 7, ST77XX_BLACK);
  } else {
    c.fillRoundRect(mx - 14 + (lookX / 2), my, 28, 8, 4, eyeCol);
    c.fillRect(mx - 14 + (lookX / 2), my - 2, 28, 5, ST77XX_BLACK);
  }

  tft.startWrite();
  tft.setAddrWindow(0, 0, TFT_W, TFT_H);
  tft.writePixels(c.getBuffer(), TFT_W * TFT_H);
  tft.endWrite();
}

void tftTask(void* param) {
  static uint8_t* localBuf = nullptr;
  uint32_t tick = 0;
  for (;;) {
    if (!tftReady || tftMode == TFT_OFF) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    if (tftMode == TFT_FACE) {
      drawCuteFace(tick++);
      vTaskDelay(pdMS_TO_TICKS(45));
      continue;
    }
    if (tftMode == TFT_CAM && tftHasNewFrame && xSemaphoreTake(tftMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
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
            tftSPI.writeBytes((const uint8_t*)tftRgbBuf, TFT_IMG_W * TFT_IMG_H * 2);
            tft.endWrite();
          }
          vTaskDelay(1);
          continue;
        }
      }
      xSemaphoreGive(tftMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(10));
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
  config.jpeg_quality = 10;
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
  int16_t buf[512];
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
    const float chime[] = {523.25f, 659.25f, 783.99f, 1046.50f};
    for (float f : chime) {
      playTone(f, 110);
      playTone(0.0f, 15);
    }
  }
}

void playMonoPcm(const int16_t* mono, size_t sampleCount) {
  if (!audioReady || !mono || sampleCount == 0) return;
  int16_t stereoBuf[512]; // 256 stereo frames
  size_t pos = 0;
  while (pos < sampleCount) {
    size_t n = min((size_t)256, sampleCount - pos);
    for (size_t i = 0; i < n; i++) {
      int32_t v = ((int32_t)mono[pos + i] * 3) >> 1;
      if (v > 32767) v = 32767;
      else if (v < -32768) v = -32768;
      int16_t s = (int16_t)v;
      stereoBuf[i * 2] = s;
      stereoBuf[i * 2 + 1] = s;
    }
    i2s.write((const uint8_t*)stereoBuf, n * 4);
    pos += n;
  }
}

bool recordMicPcm(int16_t* outBuf, size_t sampleCount) {
  if (!micReady || !outBuf || !micMutex) return false;
  if (xSemaphoreTake(micMutex, pdMS_TO_TICKS(5000)) != pdTRUE) return false;

  int32_t rxBuf[256];
  for (int f = 0; f < 3; f++) {
    i2sMic.readBytes((char*)rxBuf, sizeof(rxBuf));
  }

  size_t idx = 0;
  int64_t dcSum = 0;
  while (idx < sampleCount) {
    size_t got = i2sMic.readBytes((char*)rxBuf, sizeof(rxBuf));
    int frames = got / (2 * sizeof(int32_t));
    for (int i = 0; i < frames && idx < sampleCount; i++) {
      int32_t s32 = (rxBuf[i * 2] >> 13) + (rxBuf[i * 2 + 1] >> 13);
      if (s32 > 32767) s32 = 32767;
      else if (s32 < -32768) s32 = -32768;
      outBuf[idx++] = (int16_t)s32;
      dcSum += s32;
    }
  }
  xSemaphoreGive(micMutex);

  int32_t dc = (int32_t)(dcSum / (int64_t)sampleCount);
  for (size_t i = 0; i < sampleCount; i++) {
    int32_t v = ((int32_t)outBuf[i] - dc) * 2;
    if (v > 32767) v = 32767;
    else if (v < -32768) v = -32768;
    outBuf[i] = (int16_t)v;
  }
  return true;
}

void echoTask(void* param) {
  for (;;) {
    if (!echoMode || !micReady || !audioReady || !echoBuf) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    if (recordMicPcm(echoBuf, ECHO_SAMPLES) && echoMode) {
      playMonoPcm(echoBuf, ECHO_SAMPLES);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void initAudio() {
  micMutex = xSemaphoreCreateMutex();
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
    Serial.printf("I2S mic ready (BCLK=%d, WS=%d, DIN=%d)\n", MIC_BCLK, MIC_WS, MIC_DIN);
    xTaskCreatePinnedToCore(echoTask, "echoTask", 8192, nullptr, 1, nullptr, 0);
  }
}

void setTftMode(TftMode mode) {
  if (!tftReady) return;
  tftMode = mode;
  sensor_t* s = esp_camera_sensor_get();
  if (mode == TFT_CAM) {
    if (s) s->set_framesize(s, FRAMESIZE_QVGA);
    jpgScaleForTft = 2;
    TJpgDec.setJpgScale(2);
    tft.fillScreen(ST77XX_BLACK);
    tft.enableDisplay(true);
  } else if (mode == TFT_OFF) {
    if (s) s->set_framesize(s, FRAMESIZE_VGA);
    jpgScaleForTft = 4;
    TJpgDec.setJpgScale(4);
    tft.fillScreen(ST77XX_BLACK);
    tft.enableDisplay(false);
  } else {
    if (s) s->set_framesize(s, FRAMESIZE_VGA);
    jpgScaleForTft = 4;
    TJpgDec.setJpgScale(4);
    tft.enableDisplay(true);
  }
}

void setFaceStateByName(const String& name) {
  lastActivityMs = millis();
  String s = name;
  s.toUpperCase();
  if (s == "LISTENING") faceState = FACE_LISTENING;
  else if (s == "THINKING") faceState = FACE_THINKING;
  else if (s == "SCANNING") faceState = FACE_SCANNING;
  else if (s == "SPEAKING") faceState = FACE_SPEAKING;
  else if (s == "HAPPY") faceState = FACE_HAPPY;
  else if (s == "SLEEPY") faceState = FACE_SLEEPY;
  else if (s == "SLEEPING") faceState = FACE_SLEEPING;
  else if (s == "RECORDING") faceState = FACE_RECORDING;
  else if (s == "BLUSH") faceState = FACE_BLUSH;
  else if (s == "ANGRY") faceState = FACE_ANGRY;
  else if (s == "RANDOM") {
    FaceState choices[] = {FACE_IDLE, FACE_HAPPY, FACE_BLUSH, FACE_ANGRY, FACE_THINKING};
    faceState = choices[esp_random() % 5];
  }
  else faceState = FACE_IDLE;
}

void initTFT() {
  tftSPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1); // 160x128 landscape
  tft.setSPISpeed(40000000);
  tft.fillScreen(ST77XX_BLACK);

  TJpgDec.setJpgScale(jpgScaleForTft);
  TJpgDec.setSwapBytes(true); // big-endian RGB565 for direct 40MHz SPI DMA writeBytes
  TJpgDec.setCallback(tftOutput);

  faceCanvas = new GFXcanvas16(TFT_W, TFT_H);
  tftJpgBuf = (uint8_t*)ps_malloc(65536);
  tftRgbBuf = (uint16_t*)heap_caps_malloc(TFT_IMG_W * TFT_IMG_H * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!tftRgbBuf) {
    tftRgbBuf = (uint16_t*)ps_malloc(TFT_IMG_W * TFT_IMG_H * sizeof(uint16_t));
  }
  tftMutex = xSemaphoreCreateMutex();
  tftReady = (faceCanvas != nullptr && tftJpgBuf != nullptr && tftRgbBuf != nullptr && tftMutex != nullptr);
  if (tftReady) {
    lastActivityMs = millis();
    tftMode = TFT_FACE;
    faceState = FACE_IDLE;
    tft.enableDisplay(true);
    xTaskCreatePinnedToCore(tftTask, "tftTask", 8192, nullptr, 1, nullptr, 0);
  }
  Serial.println("OceanLabz ST7735 128x160 TFT ready (FACE mode)");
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
  Serial.println("\nBooting ESP32-S3 AI Lab Node...");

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
      "<html><body><h3>ESP32-S3 AI Lab Node</h3><img src='http://" +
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
    if (server.hasArg("mode")) {
      String m = server.arg("mode");
      if (m == "face") setTftMode(TFT_FACE);
      else if (m == "cam") setTftMode(TFT_CAM);
      else setTftMode(TFT_OFF);
    } else if (server.hasArg("on")) {
      setTftMode((server.arg("on") == "1" || server.arg("on") == "true") ? TFT_FACE : TFT_OFF);
    }
    server.send(200, "text/plain", tftMode == TFT_FACE ? "tft=face" : (tftMode == TFT_CAM ? "tft=cam" : "tft=off"));
  });
  server.on("/face", []() {
    String st = server.hasArg("state") ? server.arg("state") : "idle";
    setFaceStateByName(st);
    setTftMode(TFT_FACE);
    server.send(200, "text/plain", "face=" + st);
  });
  server.on("/mic", []() {
    int sec = server.hasArg("sec") ? constrain(server.arg("sec").toInt(), 1, 5) : 3;
    size_t samples = (size_t)AUDIO_SAMPLE_RATE * (size_t)sec;
    size_t dataBytes = samples * sizeof(int16_t);
    uint8_t* wav = (uint8_t*)ps_malloc(44 + dataBytes);
    if (!wav || !recordMicPcm((int16_t*)(wav + 44), samples)) {
      if (wav) free(wav);
      server.send(500, "text/plain", "Mic capture failed");
      return;
    }
    // Write 44-byte RIFF/WAV header
    uint32_t fileSize = 36 + dataBytes;
    uint32_t sr = AUDIO_SAMPLE_RATE;
    uint32_t byteRate = sr * 2;
    memcpy(wav, "RIFF", 4);
    memcpy(wav + 4, &fileSize, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    uint32_t fmtLen = 16; uint16_t pcmFmt = 1, ch = 1, align = 2, bps = 16;
    memcpy(wav + 16, &fmtLen, 4);
    memcpy(wav + 20, &pcmFmt, 2);
    memcpy(wav + 22, &ch, 2);
    memcpy(wav + 24, &sr, 4);
    memcpy(wav + 28, &byteRate, 4);
    memcpy(wav + 32, &align, 2);
    memcpy(wav + 34, &bps, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &dataBytes, 4);
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send_P(200, "audio/wav", (const char*)wav, 44 + dataBytes);
    free(wav);
  });
  server.on("/play_pcm", HTTP_POST, []() {
    String body = server.arg("plain");
    if (body.length() >= 2) {
      playMonoPcm((const int16_t*)body.c_str(), body.length() / 2);
    }
    server.send(200, "text/plain", "ok");
  });
  server.begin();
  streamServer.begin();
  Serial.println("HTTP servers ready (port 80 and 81).");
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

void handleSerialCommand(const String& cmd) {
  if (cmd != "STREAM" && cmd != "STOP") {
    lastActivityMs = millis();
  }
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
  } else if (cmd == "TFT_ON" || cmd == "TFT_FACE") {
    setTftMode(TFT_FACE);
  } else if (cmd == "TFT_CAM") {
    setTftMode(TFT_CAM);
  } else if (cmd == "TFT_OFF") {
    setTftMode(TFT_OFF);
  } else if (cmd.startsWith("FACE:")) {
    setFaceStateByName(cmd.substring(5));
    setTftMode(TFT_FACE);
  } else if (cmd == "AUDIO_RAW") {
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
          state = (pktBytes == 0 || pktBytes > sizeof(monoBuf) || (pktBytes & 1)) ? 0 : 3;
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
              int32_t v = ((int32_t)monoBuf[i] * 3) >> 1;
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

void loop() {
  server.handleClient();

  while (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd.length() > 0) {
      handleSerialCommand(cmd);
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
  bool needTftCam = (tftReady && tftMode == TFT_CAM);
  if (needHttp || serialStreamMode || needTftCam) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb) {
      if (needHttp) {
        sendHttpFrame(streamClient, fb);
      }
      if (serialStreamMode) {
        sendSerialFrame(fb);
      }
      if (needTftCam && !tftHasNewFrame && fb->len <= 65536) {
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

#include "esp_camera.h"
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <ESP_I2S.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <SPI.h>
#include <TJpg_Decoder.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <WebSocketsClient.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <math.h>
#include <strings.h>

#ifndef WIFI_TX_POWER
#define WIFI_TX_POWER WIFI_POWER_15dBm
#endif
#define LAN_MDNS_HOST "raspberrypi-1"
#define LAN_MDNS_ALT  "raspberrypi"
#define LAN_WS_PORT   8080
#define FUNNEL_DEFAULT_HOST "raspberrypi-1.tailc8c1f6.ts.net"
#define FUNNEL_WS_PORT 443

#define WS_T_VIDEO  1
#define WS_T_MIC    2
#define WS_T_TTS    3
#define WS_T_STATUS 4
#define WS_T_CMD    5
#define WS_T_PING   6
#define WS_T_PONG   7
#define WS_T_FLUSH  8
#define WS_T_MUSIC  9

// Primary camera pinout: ESP32-S3-EYE / Freenove ESP32-S3 WROOM N16R8
struct CamPins {
  int pwdn, reset, xclk, siod, sioc;
  int y9, y8, y7, y6, y5, y4, y3, y2;
  int vsync, href, pclk;
  const char *name;
};

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) MAX98357A I2S Amplifier
#define I2S_BCLK 14
#define I2S_LRC 46
#define I2S_DOUT 41
#define AUDIO_SAMPLE_RATE 16000

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) INMP441 I2S Microphone
#define MIC_BCLK 2
#define MIC_WS 1
#define MIC_DIN 42
#define ECHO_SECONDS 3
#define ECHO_SAMPLES (AUDIO_SAMPLE_RATE * ECHO_SECONDS)

static I2SClass i2s;
static I2SClass i2sMic;
static bool audioReady = false;
static bool micReady = false;
static volatile bool echoMode = false;
static int16_t *echoBuf = nullptr;
static SemaphoreHandle_t micMutex = nullptr;
static SemaphoreHandle_t wsMutex = nullptr;
static volatile bool g_micEnabled = true;
static volatile bool g_micStream = false;

// OceanLabz ESP32-S3 Expansion Board (OL-264-KIT v1.2) 1.8" ST7735 TFT pins
// RST->GPIO20 and BL->GPIO19 share USB-JTAG pins, so RST=-1 keeps USB active.
#define TFT_SCK 45
#define TFT_MOSI 21
#define TFT_CS 3
#define TFT_DC 47
#define TFT_RST -1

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
  FACE_ANGRY = 10,
  FACE_BLINK = 11,
  FACE_MUSIC = 12
};

static SPIClass tftSPI(HSPI);
static Adafruit_ST7735 tft(&tftSPI, TFT_CS, TFT_DC, TFT_RST);
static GFXcanvas16 *faceCanvas = nullptr;
static bool tftReady = false;
static volatile TftMode tftMode = TFT_FACE;
static volatile FaceState faceState = FACE_IDLE;
static volatile unsigned long lastActivityMs = 0;
static volatile unsigned long faceRevertAtMs = 0;
static volatile FaceState faceRevertTarget = FACE_IDLE;
static uint8_t *tftJpgBuf = nullptr;
static uint16_t *tftRgbBuf = nullptr;
static size_t tftJpgLen = 0;
static SemaphoreHandle_t tftMutex = nullptr;
static TaskHandle_t tftTaskHandle = nullptr;
static volatile bool tftHasNewFrame = false;

bool tftOutput(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t *bitmap) {
  if (!tftRgbBuf || x >= TFT_IMG_W || y >= TFT_IMG_H)
    return false;
  uint16_t copyW = (x + w > TFT_IMG_W) ? (TFT_IMG_W - x) : w;
  uint16_t copyH = (y + h > TFT_IMG_H) ? (TFT_IMG_H - y) : h;
  for (uint16_t row = 0; row < copyH; row++) {
    memcpy(&tftRgbBuf[(y + row) * TFT_IMG_W + x], &bitmap[row * w],
           copyW * sizeof(uint16_t));
  }
  return true;
}

void drawThickLine(GFXcanvas16 &c, int x0, int y0, int x1, int y1, uint16_t col,
                   int thickness = 5) {
  int half = thickness / 2;
  for (int dy = -half; dy <= half; dy++) {
    c.drawLine(x0, y0 + dy, x1, y1 + dy, col);
  }
}

void drawThickW(GFXcanvas16 &c, int cx, int cy, uint16_t col) {
  // Bold 'W' cat-smile
  drawThickLine(c, cx - 18, cy - 3, cx - 9, cy + 7, col, 4);
  drawThickLine(c, cx - 9, cy + 7, cx, cy - 2, col, 4);
  drawThickLine(c, cx, cy - 2, cx + 9, cy + 7, col, 4);
  drawThickLine(c, cx + 9, cy + 7, cx + 18, cy - 3, col, 4);
}

void drawStarSparkle(GFXcanvas16 &c, int cx, int cy, int r, uint16_t col) {
  c.fillRect(cx - r, cy - 1, r * 2 + 1, 3, col);
  c.fillRect(cx - 1, cy - r, 3, r * 2 + 1, col);
  c.fillCircle(cx, cy, 2, ST77XX_WHITE);
}

static String musicTitle = "Retro Vinyl";
static String musicArtist = "Jelly DJ";

static volatile float g_vu[10] = {0};

void updateGoertzelVU(const int16_t *pcm, int n) {
  static const float freqs[10] = {80, 140, 240, 400, 680, 1100, 1800, 3000, 4800, 7200};
  static float coeffs[10];
  static bool init = false;
  if (!init) {
    for (int b = 0; b < 10; b++) coeffs[b] = 2.0f * cosf(2.0f * 3.14159265f * freqs[b] / 16000.0f);
    init = true;
  }
  for (int b = 0; b < 10; b++) {
    float c = coeffs[b], q0 = 0, q1 = 0, q2 = 0;
    for (int i = 0; i < n; i++) {
      q0 = c * q1 - q2 + (float)pcm[i];
      q2 = q1;
      q1 = q0;
    }
    float mag = sqrtf(fabsf(q1 * q1 + q2 * q2 - c * q1 * q2)) / (float)n;
    float lvl = min(30.0f, mag / 180.0f);
    float cur = g_vu[b] * 0.78f;
    g_vu[b] = (lvl > cur) ? lvl : cur;
  }
}

void drawMusicScreen(GFXcanvas16 &c, uint32_t tick) {
  // Design A: Classic Vinyl Turntable + Song Ticker + Blue/Green VU Equalizer (no face)
  int cx = 36, cy = 48, rOuter = 29;
  float ang = tick * 0.28f;
  c.fillCircle(cx, cy, rOuter, 0x18E3);      // dark vinyl body
  c.drawCircle(cx, cy, rOuter, 0xFD20);      // warm amber rim
  c.drawCircle(cx, cy, 22, 0x528A);          // groove 1
  c.drawCircle(cx, cy, 16, 0x528A);          // groove 2
  c.fillCircle(cx, cy, 10, 0xFD20);          // amber center label
  c.fillCircle(cx, cy, 3, ST77XX_BLACK);     // spindle hole
  int gx = cx + (int)(cosf(ang) * 19.0f);
  int gy = cy + (int)(sinf(ang) * 19.0f);
  c.fillCircle(gx, gy, 2, 0xFFE0);           // rotating highlight
  // Tonearm resting on disc
  drawThickLine(c, 62, 16, 52, 44, 0xC618, 2);
  c.fillCircle(62, 16, 4, 0xFD20);

  // Right side: NOW PLAYING (golden text, no box) + Song Name + Artist
  c.setTextColor(0xFFE0);
  c.setTextSize(1);
  c.setCursor(72, 15);
  c.print("NOW PLAYING");

  c.setTextWrap(false);
  String t = musicTitle.length() ? musicTitle : String("Retro Vinyl");
  String visTitle = t;
  if (t.length() > 13) {
    String pad = t + "   •   ";
    int off = (tick / 5) % pad.length();
    visTitle = (pad + pad).substring(off, off + 13);
  }
  c.setTextColor(ST77XX_WHITE);
  c.setTextSize(1);
  c.setCursor(72, 34);
  c.print(visTitle);

  String a = musicArtist.length() ? musicArtist : String("Jelly DJ");
  if (a.length() > 13) a = a.substring(0, 12) + ".";
  c.setTextColor(0xFD20);
  c.setCursor(72, 49);
  c.print(a);

  // Bottom: Blue & Green 10-bar audio-reactive Goertzel VU Equalizer
  for (int b = 0; b < 10; b++) {
    int bh = max(3, (int)g_vu[b]);
    int x = 10 + b * 14;
    for (int seg = 0; seg < bh; seg += 4) {
      uint16_t sCol = (seg >= 18) ? 0x07E0 : ((seg >= 10) ? 0x07FF : 0x041F);
      c.fillRect(x, TFT_H - 6 - seg, 10, 3, sCol);
    }
  }
}

void drawCuteFace(uint32_t tick) {
  if (!faceCanvas)
    return;
  GFXcanvas16 &c = *faceCanvas;
  c.fillScreen(ST77XX_BLACK);

  if (faceState == FACE_MUSIC) {
    drawMusicScreen(c, tick);
    tft.startWrite();
    tft.setAddrWindow(0, 0, TFT_W, TFT_H);
    tft.writePixels(c.getBuffer(), TFT_W * TFT_H);
    tft.endWrite();
    return;
  }

  static const uint16_t RAINBOW[] = {
      0x07FF, // Neon Cyan
      0xF81F, // Hot Magenta
      0xFFE0, // Sunny Gold
      0x07E0, // Electric Lime
      0xFD20, // Tangerine
      0xB39F  // Lavender
  };

  FaceState st = faceState;
  uint8_t idleMood = 0; // 0=curious, 1=blush+W, 2=starry, 3=wink+tongue,
                        // 4=crazy rainbow, 5=happy
  if (st == FACE_IDLE) {
    // Stay awake & cycle lively random moods every ~3.5s
    uint32_t slot = tick / 75;
    idleMood = (uint8_t)((slot * 5 + 1) % 6);
  }

  uint16_t eyeCol = 0x07FF;
  if (st == FACE_LISTENING)
    eyeCol = 0x07E0;
  else if (st == FACE_SCANNING)
    eyeCol = 0xFFE0;
  else if (st == FACE_THINKING)
    eyeCol = 0x7D7C;
  else if (st == FACE_HAPPY || idleMood == 5)
    eyeCol = 0xF81F;
  else if (st == FACE_BLUSH || idleMood == 1)
    eyeCol = 0xFA2D; // warm coral-pink
  else if (st == FACE_ANGRY)
    eyeCol = 0xF800;
  else if (st == FACE_MUSIC)
    eyeCol = 0xFD20; // warm amber/gold lo-fi
  else if (st == FACE_SLEEPY || st == FACE_SLEEPING)
    eyeCol = 0x5AEB;
  else if (st == FACE_RECORDING)
    eyeCol = 0xFFFF;
  else if (idleMood == 2)
    eyeCol = 0xFFE0; // starry gold
  else if (idleMood == 3)
    eyeCol = 0x07EC; // mint-lime
  else if (idleMood == 4)
    eyeCol = RAINBOW[(tick / 4) % 6]; // crazy rainbow!

  int lx = 30, rx = 98, ey = 26, ew = 32, eh = 38;
  int lookX = 0, lookY = 0;
  if (st == FACE_THINKING) {
    lookX = (int)(sinf(tick * 0.3f) * 9.0f);
    lookY = -5;
  } else if (st == FACE_IDLE) {
    if (idleMood == 4) {
      // Crazy fast orbit glance
      lookX = (int)(cosf(tick * 0.45f) * 8.0f);
      lookY = (int)(sinf(tick * 0.45f) * 6.0f);
    } else {
      uint32_t phase = (tick / 28) % 6;
      if (phase == 1) {
        lookX = -7;
        lookY = -3;
      } else if (phase == 2) {
        lookX = 7;
        lookY = 2;
      } else if (phase == 4) {
        lookX = -5;
        lookY = 4;
      } else if (phase == 5) {
        lookX = 6;
        lookY = -4;
      }
    }
  }

  bool blinking = (st == FACE_BLINK && ((tick % 12) < 6)) ||
                  ((st == FACE_IDLE || st == FACE_SPEAKING ||
                    st == FACE_RECORDING || st == FACE_BLUSH) &&
                   ((tick % 58) > 54));
  bool doWink = (st == FACE_IDLE && idleMood == 3 && (tick % 35) < 22);

  if (st == FACE_MUSIC) {
    // Style 2: Spinning pixel vinyl records as eyes + floating music notes
    int bob = (int)(sinf(tick * 0.35f) * 3.0f);
    int cxL = lx + ew / 2;
    int cxR = rx + ew / 2;
    int cy = ey + eh / 2 + bob;
    int rOuter = 20;
    float ang = tick * 0.32f;
    for (int side = 0; side < 2; side++) {
      int cx = (side == 0) ? cxL : cxR;
      c.fillCircle(cx, cy, rOuter, 0x2104); // dark vinyl disc
      c.drawCircle(cx, cy, rOuter, 0xFD20); // warm amber rim
      c.drawCircle(cx, cy, 14, 0x6B4D);     // vinyl groove
      c.fillCircle(cx, cy, 7, 0xFD20);      // amber label
      c.fillCircle(cx, cy, 2, ST77XX_BLACK);// spindle hole
      int gx = cx + (int)(cosf(ang + side * 1.5f) * 12.0f);
      int gy = cy + (int)(sinf(ang + side * 1.5f) * 12.0f);
      c.fillCircle(gx, gy, 2, 0xFFE0);      // spinning highlight
    }
    int nOff = (tick / 2) % 14;
    c.setTextColor(0xFFE0);
    c.setTextSize(1);
    c.setCursor(8, 18 - nOff);
    c.print("\x0E");
    c.setCursor(144, 22 - ((nOff + 7) % 14));
    c.print("\x0D");
  } else if (st == FACE_SLEEPING) {
    c.fillRoundRect(lx, ey + 20, ew, 6, 3, eyeCol);
    c.fillRoundRect(rx, ey + 20, ew, 6, 3, eyeCol);
    int zOff = (tick / 3) % 18;
    c.setTextColor(eyeCol);
    c.setTextSize(1);
    c.setCursor(124, 24 - zOff);
    c.print("z");
    c.setCursor(135, 16 - ((zOff + 6) % 18));
    c.print("Z");
  } else if (st == FACE_HAPPY || (st == FACE_IDLE && idleMood == 5)) {
    // Thick bold ^ ^ happy arches
    drawThickLine(c, lx, ey + 24, lx + ew / 2, ey + 5, eyeCol, 6);
    drawThickLine(c, lx + ew / 2, ey + 5, lx + ew, ey + 24, eyeCol, 6);
    drawThickLine(c, rx, ey + 24, rx + ew / 2, ey + 5, eyeCol, 6);
    drawThickLine(c, rx + ew / 2, ey + 5, rx + ew, ey + 24, eyeCol, 6);
  } else if (st == FACE_ANGRY) {
    int shake = ((tick / 2) % 2 == 0) ? 2 : -2;
    c.fillRoundRect(lx + shake, ey + 10, ew, 24, 7, 0xF800);
    c.fillRoundRect(rx + shake, ey + 10, ew, 24, 7, 0xF800);
    c.fillTriangle(lx - 3, ey, lx + ew + 5, ey, lx + ew + 5, ey + 18,
                   ST77XX_BLACK);
    c.fillTriangle(rx - 5, ey, rx + ew + 3, ey, rx - 5, ey + 18, ST77XX_BLACK);
    drawThickLine(c, lx - 2, ey + 2, lx + ew + 3, ey + 16, 0xFD20, 5);
    drawThickLine(c, rx - 3, ey + 16, rx + ew + 2, ey + 2, 0xFD20, 5);
  } else if (blinking) {
    c.fillRoundRect(lx + lookX, ey + eh / 2 - 3, ew, 6, 3, eyeCol);
    c.fillRoundRect(rx + lookX, ey + eh / 2 - 3, ew, 6, 3, eyeCol);
  } else {
    int curH = eh;
    if (st == FACE_LISTENING)
      curH = 42;
    else if (st == FACE_SCANNING)
      curH = 26;
    else if (st == FACE_SLEEPY)
      curH = 14;
    int curY = ey + (eh - curH) / 2 + lookY;

    c.fillRoundRect(lx + lookX, curY, ew, curH, 10, eyeCol);
    if (doWink) {
      // Thick happy wink >
      drawThickLine(c, rx, ey + 14, rx + ew, ey + 22, eyeCol, 5);
      drawThickLine(c, rx, ey + 30, rx + ew, ey + 22, eyeCol, 5);
    } else {
      c.fillRoundRect(rx + lookX, curY, ew, curH, 10, eyeCol);
    }

    if (curH >= 20) {
      if (st == FACE_IDLE && idleMood == 2) {
        drawStarSparkle(c, lx + lookX + ew / 2, curY + curH / 2, 7,
                        ST77XX_WHITE);
        drawStarSparkle(c, rx + lookX + ew / 2, curY + curH / 2, 7,
                        ST77XX_WHITE);
      } else {
        c.fillCircle(lx + lookX + 9, curY + 10, 4, ST77XX_WHITE);
        c.fillCircle(lx + lookX + 20, curY + 24, 2, ST77XX_WHITE);
        if (!doWink) {
          c.fillCircle(rx + lookX + 9, curY + 10, 4, ST77XX_WHITE);
          c.fillCircle(rx + lookX + 20, curY + 24, 2, ST77XX_WHITE);
        }
      }
    }
  }

  // Thick rosy blush cheeks for BLUSH, HAPPY, or random idle blush/wink
  if (st == FACE_BLUSH || st == FACE_HAPPY ||
      (st == FACE_IDLE && (idleMood == 1 || idleMood == 5))) {
    uint16_t cheekCol = 0xF98C;
    int pulse = ((tick / 5) % 2) * 2;
    c.fillRoundRect(12, 70, 22, 10 + pulse, 5, cheekCol);
    c.fillRoundRect(126, 70, 22, 10 + pulse, 5, cheekCol);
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

  // Thick, expressive mouth at bottom
  int mx = 80, my = 96;
  if (st == FACE_SPEAKING) {
    int openH = 8 + (int)(fabsf(sinf(tick * 0.6f)) * 18.0f);
    c.fillRoundRect(mx - 20, my - openH / 2, 40, openH, 8, eyeCol);
    c.fillRoundRect(mx - 10, my, 20, max(3, openH / 3), 3, 0xF98C);
  } else if (st == FACE_LISTENING) {
    for (int b = -3; b <= 3; b++) {
      int bh = 8 + (int)(fabsf(sinf(tick * 0.45f + b * 0.8f)) * 18.0f);
      c.fillRoundRect(mx + b * 11 - 3, my - bh / 2, 7, bh, 3,
                      RAINBOW[(b + 3) % 6]);
    }
  } else if (st == FACE_THINKING) {
    for (int d = -1; d <= 1; d++) {
      int dy = (int)(sinf(tick * 0.4f + d * 1.1f) * 6.0f);
      c.fillCircle(mx + d * 18, my + dy, 5, eyeCol);
    }
  } else if (st == FACE_SCANNING) {
    int scanY = 12 + ((tick * 6) % 100);
    c.fillRect(14, scanY, 132, 3, 0xFFE0);
    c.fillRoundRect(mx - 22, my, 44, 5, 2, eyeCol);
  } else if (st == FACE_ANGRY) {
    drawThickLine(c, mx - 18, my + 4, mx - 6, my - 4, 0xF800, 5);
    drawThickLine(c, mx - 6, my - 4, mx + 6, my + 4, 0xF800, 5);
    drawThickLine(c, mx + 6, my + 4, mx + 18, my - 4, 0xF800, 5);
  } else if (st == FACE_BLUSH || (st == FACE_IDLE && idleMood == 1)) {
    drawThickW(c, mx, my, eyeCol);
  } else if (st == FACE_IDLE && idleMood == 3) {
    // Playful smile + cute pink tongue
    c.fillRoundRect(mx - 18, my - 4, 36, 10, 5, eyeCol);
    c.fillRoundRect(mx + 2, my + 2, 12, 14, 6, 0xF98C);
  } else if (st == FACE_IDLE && idleMood == 4) {
    // Crazy wide 'O' / grin
    int r = 7 + (int)(fabsf(sinf(tick * 0.35f)) * 5.0f);
    c.fillCircle(mx, my, r, eyeCol);
    c.fillCircle(mx, my, max(2, r - 4), ST77XX_BLACK);
  } else if (st == FACE_SLEEPY) {
    int yawnR = 5 + (int)(fabsf(sinf(tick * 0.12f)) * 4.0f);
    c.fillCircle(mx, my, yawnR, eyeCol);
  } else if (st == FACE_SLEEPING) {
    c.fillRoundRect(mx - 10, my, 20, 4, 2, eyeCol);
  } else if (st == FACE_MUSIC) {
    // Happy vibing smile + warm amber VU meter bars along the bottom
    c.fillRoundRect(mx - 18, my - 6, 36, 12, 6, 0xFD20);
    c.fillRect(mx - 18, my - 9, 36, 6, ST77XX_BLACK);
    for (int b = 0; b < 10; b++) {
      int bh = 3 + (int)(fabsf(sinf(tick * 0.45f + b * 0.7f)) * 12.0f);
      uint16_t bCol = (bh > 11) ? 0xF800 : (bh > 7 ? 0xFFE0 : 0xFD20);
      c.fillRect(10 + b * 14, TFT_H - bh - 2, 10, bh, bCol);
    }
  } else if (st == FACE_HAPPY || (st == FACE_IDLE && idleMood == 5)) {
    c.fillRoundRect(mx - 22, my - 4, 44, 16, 8, eyeCol);
    c.fillRect(mx - 22, my - 7, 44, 8, ST77XX_BLACK);
  } else {
    drawThickW(c, mx + (lookX / 2), my, eyeCol);
  }

  tft.startWrite();
  tft.setAddrWindow(0, 0, TFT_W, TFT_H);
  tft.writePixels(c.getBuffer(), TFT_W * TFT_H);
  tft.endWrite();
}

void tftTask(void *param) {
  static uint8_t *localBuf = nullptr;
  uint32_t tick = 0;
  for (;;) {
    if (!tftReady || tftMode == TFT_OFF) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    if (tftMode == TFT_FACE) {
      unsigned long now = millis();
      if (faceRevertAtMs > 0 && now >= faceRevertAtMs) {
        faceRevertAtMs = 0;
        faceState = faceRevertTarget;
      } else if (faceState == FACE_IDLE && now - lastActivityMs > 45000) {
        faceState = FACE_SLEEPY;
      } else if (faceState == FACE_SLEEPY && now - lastActivityMs > 90000) {
        faceState = FACE_SLEEPING;
      }
      drawCuteFace(tick++);
      vTaskDelay(pdMS_TO_TICKS(45));
      continue;
    }
    if (tftMode == TFT_CAM) {
      if (tftHasNewFrame &&
          xSemaphoreTake(tftMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
        size_t len = tftJpgLen;
        if (len > 0 && len <= 65536) {
          if (!localBuf) {
            localBuf = (uint8_t *)heap_caps_malloc(
                65536, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (!localBuf)
              localBuf = (uint8_t *)ps_malloc(65536);
          }
          if (localBuf) {
            memcpy(localBuf, tftJpgBuf, len);
            tftHasNewFrame = false;
            xSemaphoreGive(tftMutex);
            if (TJpgDec.drawJpg(0, 0, localBuf, len) == JDR_OK) {
              tft.startWrite();
              tft.setAddrWindow(0, 4, TFT_IMG_W, TFT_IMG_H);
              tftSPI.writeBytes((const uint8_t *)tftRgbBuf,
                                TFT_IMG_W * TFT_IMG_H * 2);
              tft.endWrite();
            }
            continue;
          }
        }
        xSemaphoreGive(tftMutex);
      }
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15));
      continue;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

static const CamPins PINS_S3_EYE = {-1, -1, 15, 4,  5, 16, 17, 18,           12,
                                    10, 8,  9,  11, 6, 7,  13, "ESP32S3_EYE"};

static const CamPins PINS_XIAO_S3 = {-1,
                                     -1,
                                     10,
                                     40,
                                     39,
                                     48,
                                     11,
                                     12,
                                     14,
                                     16,
                                     18,
                                     17,
                                     15,
                                     38,
                                     47,
                                     13,
                                     "XIAO_ESP32S3"};

static WebServer server(80);
static DNSServer dnsServer;
static bool g_captivePortal = false;
static WiFiServer streamServer(81);
static WiFiClient streamClient;
static WiFiUDP audioUdp;
static WebSocketsClient webSocket;
static Preferences prefs;
static String funnelHost =
    ""; // Set via Serial "FUNNEL <host>" or /funnel?host=...
static String funnelToken = "jelly-lab-2026";
static bool wsConnected = false;
static bool wsVideoEnabled = false;
static bool cameraEnabled = true;
enum LinkMode { LINK_FUNNEL = 0, LINK_LAN = 1 };
static volatile LinkMode g_link = LINK_FUNNEL;
static bool wsNeedReselect = false;
static unsigned long wsLastSelectMs = 0;
static unsigned long lastWsFrameMs = 0;
static bool serialStreamMode = false;
static bool camVflip = true;
static bool camHmirror = false;
static QueueHandle_t camQ = nullptr;
volatile uint8_t g_jpegQuality = 22;
volatile uint8_t g_fpsCap = 20;
static volatile uint32_t g_wsSendMsMax = 0;

#define AUDIO_RING_SIZE (256 * 1024)
#define BYTES_PER_MS 32
#define PREBUFFER_BYTES (80 * BYTES_PER_MS)
#define HIGH_WATER_BYTES (400 * BYTES_PER_MS)

struct SpscRing {
  uint8_t *buf = nullptr;
  size_t cap = 0;
  volatile size_t head = 0, tail = 0;
  volatile bool flushReq = false;
  bool begin(size_t c) {
    cap = c;
    buf = (uint8_t *)heap_caps_malloc(c, MALLOC_CAP_SPIRAM);
    if (!buf) buf = (uint8_t *)malloc(c);
    return buf != nullptr;
  }
  size_t available() const { return (head + cap - tail) % cap; }
  size_t space() const { return cap - 1 - available(); }
  size_t write(const uint8_t *d, size_t n) {
    if (!buf || n == 0) return 0;
    n = min(n, space());
    size_t h = head, f = min(n, cap - h);
    memcpy(buf + h, d, f);
    memcpy(buf, d + f, n - f);
    __sync_synchronize();
    head = (h + n) % cap;
    return n;
  }
  size_t read(uint8_t *d, size_t n) {
    if (!buf || n == 0) return 0;
    n = min(n, available());
    size_t t = tail, f = min(n, cap - t);
    memcpy(d, buf + t, f);
    memcpy(d + f, buf, n - f);
    __sync_synchronize();
    tail = (t + n) % cap;
    return n;
  }
};

static SpscRing ring;
static portMUX_TYPE ringMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint16_t g_mouthLevel = 0;
static volatile uint32_t g_underruns = 0;
static volatile uint32_t g_drops = 0;
static volatile bool g_ttsActive = false;
static volatile unsigned long lastTtsRxMs = 0;
static uint16_t lastUdpSeq = 0;
static bool haveUdpSeq = false;
static volatile int32_t g_rttMs = -1;
static unsigned long lastPingMs = 0;
static uint16_t wsVideoSeq = 0;
static uint8_t *wsTxBuf = nullptr;

inline void wsWriteHdr(uint8_t *b, uint8_t type, uint16_t seq, uint8_t flags = 0) {
  uint32_t ts = (uint32_t)millis();
  b[0] = type;
  b[1] = flags;
  b[2] = seq & 0xFF;
  b[3] = (seq >> 8) & 0xFF;
  b[4] = ts & 0xFF;
  b[5] = (ts >> 8) & 0xFF;
  b[6] = (ts >> 16) & 0xFF;
  b[7] = (ts >> 24) & 0xFF;
}

void wsSendFrame(uint8_t type, const uint8_t *payload, size_t len, uint16_t seq = 0) {
  if (!wsConnected)
    return;
  if (wsMutex && xSemaphoreTake(wsMutex, pdMS_TO_TICKS(50)) != pdTRUE)
    return;
  if (len <= 512) {
    uint8_t smallBuf[8 + 512];
    wsWriteHdr(smallBuf, type, seq);
    if (len && payload)
      memcpy(smallBuf + 8, payload, len);
    webSocket.sendBIN(smallBuf, 8 + len);
    if (wsMutex) xSemaphoreGive(wsMutex);
    return;
  }
  if (wsTxBuf && len <= 65536) {
    wsWriteHdr(wsTxBuf, type, seq);
    memcpy(wsTxBuf + 8, payload, len);
    webSocket.sendBIN(wsTxBuf, 8 + len);
  }
  if (wsMutex) xSemaphoreGive(wsMutex);
}

size_t ringWriteSafe(const uint8_t *d, size_t n) {
  portENTER_CRITICAL(&ringMux);
  size_t w = ring.write(d, n);
  portEXIT_CRITICAL(&ringMux);
  return w;
}

void audioPlayTask(void *param) {
  static int16_t mono[320], st[640];
  bool playing = false;
  bool wasSpeaking = false;
  unsigned long lastVoiceMs = 0;
  FaceState preSpeakFace = FACE_IDLE;
  for (;;) {
    if (!audioReady || !ring.buf) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    if (ring.flushReq) {
      ring.tail = ring.head;
      ring.flushReq = false;
      playing = false;
      g_mouthLevel = 0;
      continue;
    }
    size_t av = ring.available();
    if (!playing && av >= PREBUFFER_BYTES) {
      playing = true;
    }
    if (playing && av < sizeof(mono)) {
      playing = false;
      g_underruns++;
    }
    if (!playing) {
      g_mouthLevel = 0;
      if (wasSpeaking && millis() - lastVoiceMs > 400) {
        wasSpeaking = false;
        if (faceState != FACE_MUSIC) {
          faceState = FACE_HAPPY;
          faceRevertTarget = preSpeakFace;
          faceRevertAtMs = millis() + 600;
        }
      }
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    ring.read((uint8_t *)mono, sizeof(mono));
    if (faceState == FACE_MUSIC) updateGoertzelVU(mono, 320);
    uint32_t acc = 0;
    for (int i = 0; i < 320; i++) {
      int32_t v = ((int32_t)mono[i] * 3) >> 1;
      if (v > 32767) v = 32767;
      else if (v < -32768) v = -32768;
      st[2 * i] = st[2 * i + 1] = (int16_t)v;
      acc += abs(mono[i]);
    }
    g_mouthLevel = (uint16_t)(acc / 320);
    if (g_mouthLevel > 140 && faceState != FACE_MUSIC) {
      if (!wasSpeaking) {
        preSpeakFace = (faceState == FACE_SPEAKING || faceState == FACE_THINKING ||
                        faceState == FACE_LISTENING || faceState == FACE_SCANNING)
                           ? FACE_IDLE
                           : faceState;
        wasSpeaking = true;
      }
      faceRevertAtMs = 0;
      faceState = FACE_SPEAKING;
      lastVoiceMs = millis();
      lastActivityMs = lastVoiceMs;
    }
    i2s.write((const uint8_t *)st, sizeof(st));
  }
}
static uint8_t jpgScaleForTft = 4;

bool initCameraWithPins(const CamPins &p, framesize_t size, int fbCount,
                        camera_fb_location_t loc) {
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
  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    s->set_framesize(s, size);
    s->set_vflip(s, 1);
  }
  jpgScaleForTft = (size == FRAMESIZE_VGA) ? 4 : 2;
  Serial.printf("Camera initialized (%s)\n", p.name);
  return true;
}

void playTone(float freqHz, int durationMs, int16_t amplitude = 14000) {
  if (!audioReady)
    return;
  const int totalSamples = (AUDIO_SAMPLE_RATE * durationMs) / 1000;
  const int fadeSamples =
      min(totalSamples / 6, (AUDIO_SAMPLE_RATE * 10) / 1000);
  int16_t buf[512];
  int idx = 0;
  for (int i = 0; i < totalSamples; i++) {
    float env = 1.0f;
    if (fadeSamples > 0) {
      if (i < fadeSamples)
        env = (float)i / fadeSamples;
      else if (i > totalSamples - fadeSamples)
        env = (float)(totalSamples - i) / fadeSamples;
    }
    float s = (freqHz > 0.0f)
                  ? sinf(2.0f * PI * freqHz * (float)i / AUDIO_SAMPLE_RATE)
                  : 0.0f;
    int16_t sample = (int16_t)(s * amplitude * env);
    buf[idx++] = sample;
    buf[idx++] = sample;
    if (idx == 512) {
      i2s.write((const uint8_t *)buf, idx * sizeof(int16_t));
      idx = 0;
    }
  }
  if (idx > 0) {
    i2s.write((const uint8_t *)buf, idx * sizeof(int16_t));
  }
}

void playSoundPreset(const String &name) {
  if (!audioReady)
    return;
  if (name == "beep") {
    playTone(880.0f, 150);
  } else if (name == "siren") {
    for (int r = 0; r < 2; r++) {
      for (int f = 500; f <= 1100; f += 50)
        playTone((float)f, 25);
      for (int f = 1100; f >= 500; f -= 50)
        playTone((float)f, 25);
    }
  } else if (name == "scale") {
    const float notes[] = {261.63f, 293.66f, 329.63f, 349.23f,
                           392.00f, 440.00f, 493.88f, 523.25f};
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

void playMonoPcm(const int16_t *mono, size_t sampleCount) {
  if (!audioReady || !mono || sampleCount == 0)
    return;
  int16_t stereoBuf[512]; // 256 stereo frames
  size_t pos = 0;
  while (pos < sampleCount) {
    size_t n = min((size_t)256, sampleCount - pos);
    for (size_t i = 0; i < n; i++) {
      int32_t v = ((int32_t)mono[pos + i] * 3) >> 1;
      if (v > 32767)
        v = 32767;
      else if (v < -32768)
        v = -32768;
      int16_t s = (int16_t)v;
      stereoBuf[i * 2] = s;
      stereoBuf[i * 2 + 1] = s;
    }
    i2s.write((const uint8_t *)stereoBuf, n * 4);
    pos += n;
  }
}

bool recordMicPcm(int16_t *outBuf, size_t sampleCount) {
  if (!micReady || !outBuf || !micMutex)
    return false;
  if (xSemaphoreTake(micMutex, pdMS_TO_TICKS(5000)) != pdTRUE)
    return false;

  int32_t rxBuf[256];
  for (int f = 0; f < 3; f++) {
    i2sMic.readBytes((char *)rxBuf, sizeof(rxBuf));
  }

  size_t idx = 0;
  int64_t dcSum = 0;
  while (idx < sampleCount) {
    size_t got = i2sMic.readBytes((char *)rxBuf, sizeof(rxBuf));
    int frames = got / (2 * sizeof(int32_t));
    for (int i = 0; i < frames && idx < sampleCount; i++) {
      int32_t s32 = (rxBuf[i * 2] >> 13) + (rxBuf[i * 2 + 1] >> 13);
      if (s32 > 32767)
        s32 = 32767;
      else if (s32 < -32768)
        s32 = -32768;
      outBuf[idx++] = (int16_t)s32;
      dcSum += s32;
    }
    if (wsConnected)
      webSocket.loop();
  }
  xSemaphoreGive(micMutex);

  int32_t dc = (int32_t)(dcSum / (int64_t)sampleCount);
  for (size_t i = 0; i < sampleCount; i++) {
    int32_t v = ((int32_t)outBuf[i] - dc) * 2;
    if (v > 32767)
      v = 32767;
    else if (v < -32768)
      v = -32768;
    outBuf[i] = (int16_t)v;
  }
  return true;
}

void echoTask(void *param) {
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

void micStreamTask(void *param) {
  int32_t rxBuf[128];
  uint8_t pkt[8 + 640];
  int16_t *pcm = (int16_t *)(pkt + 8);
  int32_t dc = 0;
  for (;;) {
    if (!g_micEnabled || !g_micStream || !wsConnected || !micReady || echoMode) {
      vTaskDelay(pdMS_TO_TICKS(25));
      continue;
    }
    if (!micMutex || xSemaphoreTake(micMutex, pdMS_TO_TICKS(10)) != pdTRUE) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    size_t idx = 0;
    while (idx < 320 && g_micEnabled && g_micStream && wsConnected && !echoMode) {
      size_t want = min((size_t)64, 320 - idx) * 2 * sizeof(int32_t);
      size_t got = i2sMic.readBytes((char *)rxBuf, want);
      int frames = got / (2 * sizeof(int32_t));
      if (frames <= 0) break;
      for (int i = 0; i < frames && idx < 320; i++) {
        int32_t s = (rxBuf[i * 2] >> 13) + (rxBuf[i * 2 + 1] >> 13);
        dc = (dc * 31 + s) / 32;
        int32_t v = (s - dc) * 2;
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        pcm[idx++] = (int16_t)v;
      }
    }
    xSemaphoreGive(micMutex);
    if (idx == 320 && wsConnected) {
      wsWriteHdr(pkt, WS_T_MIC, 0);
      if (!wsMutex || xSemaphoreTake(wsMutex, pdMS_TO_TICKS(15)) == pdTRUE) {
        webSocket.sendBIN(pkt, sizeof(pkt));
        if (wsMutex) xSemaphoreGive(wsMutex);
      }
    } else {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
}

void initAudio() {
  micMutex = xSemaphoreCreateMutex();
  if (!wsMutex) wsMutex = xSemaphoreCreateMutex();
  i2s.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT);
  if (!i2s.begin(I2S_MODE_STD, AUDIO_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                 I2S_SLOT_MODE_STEREO)) {
    Serial.println("I2S speaker init failed");
    return;
  }
  audioReady = true;
  Serial.printf("I2S speaker ready (BCLK=%d, LRC=%d, DOUT=%d)\n", I2S_BCLK,
                I2S_LRC, I2S_DOUT);
  playSoundPreset("chime");

  i2sMic.setPins(MIC_BCLK, MIC_WS, -1, MIC_DIN);
  if (!i2sMic.begin(I2S_MODE_STD, AUDIO_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT,
                    I2S_SLOT_MODE_STEREO)) {
    Serial.println("I2S mic init failed");
    return;
  }
  echoBuf = (int16_t *)ps_malloc(ECHO_SAMPLES * sizeof(int16_t));
  if (!echoBuf) {
    echoBuf = (int16_t *)malloc(ECHO_SAMPLES * sizeof(int16_t));
  }
  micReady = (echoBuf != nullptr);
  if (micReady) {
    Serial.printf("I2S mic ready (BCLK=%d, WS=%d, DIN=%d)\n", MIC_BCLK, MIC_WS,
                  MIC_DIN);
    xTaskCreatePinnedToCore(echoTask, "echoTask", 8192, nullptr, 1, nullptr, 0);
    xTaskCreatePinnedToCore(micStreamTask, "micStreamTask", 4096, nullptr, 2, nullptr, 1);
  }
}

void setTftMode(TftMode mode) {
  if (!tftReady)
    return;
  tftMode = mode;
  sensor_t *s = esp_camera_sensor_get();
  if (mode == TFT_CAM) {
    if (s) {
      s->set_framesize(s, FRAMESIZE_QQVGA);
      s->set_quality(s, 14);
    }
    jpgScaleForTft = 1;
    TJpgDec.setJpgScale(1);
    tft.fillScreen(ST77XX_BLACK);
    tft.enableDisplay(true);
  } else if (mode == TFT_OFF) {
    if (s) {
      s->set_framesize(s, FRAMESIZE_VGA);
      s->set_quality(s, 10);
    }
    jpgScaleForTft = 4;
    TJpgDec.setJpgScale(4);
    tft.fillScreen(ST77XX_BLACK);
    tft.enableDisplay(false);
  } else {
    if (s) {
      s->set_framesize(s, FRAMESIZE_VGA);
      s->set_quality(s, 10);
    }
    jpgScaleForTft = 4;
    TJpgDec.setJpgScale(4);
    tft.enableDisplay(true);
  }
}

void setFaceStateByName(const String &name) {
  lastActivityMs = millis();
  faceRevertAtMs = 0;
  String s = name;
  s.toUpperCase();
  if (s == "LISTENING")
    faceState = FACE_LISTENING;
  else if (s == "THINKING") {
    faceState = FACE_THINKING;
    faceRevertTarget = FACE_IDLE;
    faceRevertAtMs = millis() + 12000;
  } else if (s == "SCANNING") {
    faceState = FACE_SCANNING;
    faceRevertTarget = FACE_IDLE;
    faceRevertAtMs = millis() + 12000;
  } else if (s == "SPEAKING")
    faceState = FACE_SPEAKING;
  else if (s == "HAPPY")
    faceState = FACE_HAPPY;
  else if (s == "SLEEPY")
    faceState = FACE_SLEEPY;
  else if (s == "SLEEPING")
    faceState = FACE_SLEEPING;
  else if (s == "RECORDING")
    faceState = FACE_RECORDING;
  else if (s == "BLUSH")
    faceState = FACE_BLUSH;
  else if (s == "ANGRY")
    faceState = FACE_ANGRY;
  else if (s == "BLINK") {
    faceState = FACE_BLINK;
    faceRevertTarget = FACE_IDLE;
    faceRevertAtMs = millis() + 1600;
  } else if (s == "MUSIC")
    faceState = FACE_MUSIC;
  else if (s == "RANDOM") {
    FaceState choices[] = {FACE_IDLE, FACE_HAPPY, FACE_BLUSH, FACE_ANGRY,
                           FACE_THINKING};
    faceState = choices[esp_random() % 5];
  } else
    faceState = FACE_IDLE;
}

void initTFT() {
  tftSPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1); // 160x128 landscape
  tft.setSPISpeed(40000000);
  tft.fillScreen(ST77XX_BLACK);

  TJpgDec.setJpgScale(jpgScaleForTft);
  TJpgDec.setSwapBytes(
      true); // big-endian RGB565 for direct 40MHz SPI DMA writeBytes
  TJpgDec.setCallback(tftOutput);

  faceCanvas = new GFXcanvas16(TFT_W, TFT_H);
  tftJpgBuf = (uint8_t *)heap_caps_malloc(
      65536, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!tftJpgBuf) {
    tftJpgBuf = (uint8_t *)ps_malloc(65536);
  }
  tftRgbBuf =
      (uint16_t *)heap_caps_malloc(TFT_IMG_W * TFT_IMG_H * sizeof(uint16_t),
                                   MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!tftRgbBuf) {
    tftRgbBuf = (uint16_t *)ps_malloc(TFT_IMG_W * TFT_IMG_H * sizeof(uint16_t));
  }
  tftMutex = xSemaphoreCreateMutex();
  tftReady = (faceCanvas != nullptr && tftJpgBuf != nullptr &&
              tftRgbBuf != nullptr && tftMutex != nullptr);
  if (tftReady) {
    lastActivityMs = millis();
    tftMode = TFT_FACE;
    faceState = FACE_IDLE;
    tft.enableDisplay(true);
    xTaskCreatePinnedToCore(tftTask, "tftTask", 8192, nullptr, 2,
                            &tftTaskHandle, 0);
  }
  Serial.println("OceanLabz ST7735 128x160 TFT ready (FACE mode)");
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true);
  delay(200);

  String savedSsid = prefs.getString("wifi_ssid", "");
  String savedPass = prefs.getString("wifi_pass", "");

  if (savedSsid.length() > 0) {
    Serial.printf("Connecting to saved NVS WiFi: %s\n", savedSsid.c_str());
    WiFi.begin(savedSsid.c_str(), savedPass.length() > 0 ? savedPass.c_str() : nullptr);
  } else {
    Serial.println("Scanning WiFi networks...");
    int n = WiFi.scanNetworks();
    String targetSsid = "";
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      wifi_auth_mode_t auth = WiFi.encryptionType(i);
      if (ssid == "spark-5730" || ssid == "5730") {
        targetSsid = ssid;
      } else if (targetSsid.isEmpty() && auth == WIFI_AUTH_OPEN &&
                 strcasestr(ssid.c_str(), "spark") != nullptr) {
        targetSsid = ssid;
      }
    }
    if (targetSsid.isEmpty()) targetSsid = "spark-5730";
    Serial.printf("Connecting to WiFi: %s\n", targetSsid.c_str());
    WiFi.begin(targetSsid.c_str());
  }

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 12000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    g_captivePortal = false;
    WiFi.setSleep(false);
    esp_wifi_set_ps(WIFI_PS_NONE);
    WiFi.setTxPower(WIFI_TX_POWER);
    MDNS.begin("jelly-esp");
    Serial.print("WIFI_IP: ");
    Serial.println(WiFi.localIP());
    Serial.print("STREAM_URL: http://");
    Serial.print(WiFi.localIP());
    Serial.println(":81/stream");
  } else {
    Serial.println("STA WiFi failed; starting captive portal AP Jelly-Setup");
    WiFi.mode(WIFI_AP);
    WiFi.softAP("Jelly-Setup");
    dnsServer.start(53, "*", WiFi.softAPIP());
    g_captivePortal = true;
    Serial.print("AP_IP: ");
    Serial.println(WiFi.softAPIP());
  }
}

void handleSerialCommand(const String &cmd);

const char *faceStateName() {
  switch (faceState) {
  case FACE_LISTENING: return "LISTENING";
  case FACE_THINKING: return "THINKING";
  case FACE_SCANNING: return "SCANNING";
  case FACE_SPEAKING: return "SPEAKING";
  case FACE_HAPPY: return "HAPPY";
  case FACE_SLEEPY: return "SLEEPY";
  case FACE_SLEEPING: return "SLEEPING";
  case FACE_RECORDING: return "RECORDING";
  case FACE_BLUSH: return "BLUSH";
  case FACE_ANGRY: return "ANGRY";
  case FACE_BLINK: return "BLINK";
  case FACE_MUSIC: return "MUSIC";
  default: return "IDLE";
  }
}

const char *resetReasonStr() {
  switch (esp_reset_reason()) {
  case ESP_RST_BROWNOUT: return "BROWNOUT";
  case ESP_RST_POWERON:  return "POWERON";
  case ESP_RST_PANIC:    return "PANIC";
  case ESP_RST_TASK_WDT: return "TASK_WDT";
  case ESP_RST_INT_WDT:  return "INT_WDT";
  case ESP_RST_WDT:      return "WDT";
  case ESP_RST_SW:       return "SW";
  case ESP_RST_DEEPSLEEP:return "DEEPSLEEP";
  default:               return "OTHER";
  }
}

void sendWsStatus(const String &lastCmd) {
  if (!wsConnected)
    return;
  const char *tftStr =
      tftMode == TFT_CAM ? "CAM" : (tftMode == TFT_OFF ? "OFF" : "FACE");
  String json = String("{\"type\":\"esp_status\",\"tft\":\"") + tftStr +
                "\",\"face\":\"" + faceStateName() +
                "\",\"echo\":" + (echoMode ? "true" : "false") +
                ",\"vflip\":" + (camVflip ? "true" : "false") +
                ",\"hmirror\":" + (camHmirror ? "true" : "false") +
                ",\"cam\":" + (cameraEnabled ? "true" : "false") +
                ",\"link\":\"" + (g_link == LINK_LAN ? "LAN" : "FUNNEL") + "\"" +
                ",\"reset_reason\":\"" + resetReasonStr() + "\"" +
                ",\"uptime_s\":" + String(millis() / 1000) +
                ",\"rtt_ms\":" + String(g_rttMs) +
                ",\"underruns\":" + String(g_underruns) +
                ",\"drops\":" + String(g_drops) +
                ",\"ring_fill_ms\":" + String(ring.available() / BYTES_PER_MS) +
                ",\"fps\":" + String(g_fpsCap) +
                ",\"jpeg_q\":" + String(g_jpegQuality) +
                ",\"ws_send_ms_p95\":" + String(g_wsSendMsMax) +
                ",\"free_heap\":" + String(ESP.getFreeHeap()) +
                ",\"free_psram\":" + String(ESP.getFreePsram()) +
                ",\"ip\":\"" + WiFi.localIP().toString() + "\"" +
                ",\"cmd\":\"" + lastCmd + "\"}";
  g_wsSendMsMax = 0;
  wsSendFrame(WS_T_STATUS, (const uint8_t *)json.c_str(), json.length());
}

void recalibrateHardware() {
  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    s->set_whitebal(s, 1);
    s->set_awb_gain(s, 1);
    s->set_exposure_ctrl(s, 1);
    s->set_aec2(s, 1);
    s->set_gain_ctrl(s, 1);
    s->set_brightness(s, 0);
    s->set_contrast(s, 0);
    s->set_vflip(s, camVflip ? 1 : 0);
    s->set_hmirror(s, camHmirror ? 1 : 0);
  }
  if (tftReady) {
    tft.setRotation(1);
    tft.setSPISpeed(40000000);
    setTftMode(tftMode);
  }
  playSoundPreset("beep");
}

void onWsEvent(WStype_t type, uint8_t *payload, size_t length) {
  if (type == WStype_CONNECTED) {
    wsConnected = true;
    wsNeedReselect = false;
    Serial.printf("[WS] Connected (%s)\n", g_link == LINK_LAN ? "LAN" : "FUNNEL");
    sendWsStatus("CONNECTED");
  } else if (type == WStype_DISCONNECTED) {
    wsConnected = false;
    wsNeedReselect = true;
    Serial.println("[WS] Disconnected");
  } else if (type == WStype_TEXT) {
    String cmd((char *)payload, length);
    cmd.trim();
    if (cmd.length() > 0)
      handleSerialCommand(cmd);
  } else if (type == WStype_BIN) {
    if (length > 2 && payload[0] == 0x55 && payload[1] == 0xAA) {
      g_ttsActive = true;
      lastTtsRxMs = millis();
      ringWriteSafe(payload + 2, length - 2);
    } else if (length >= 8) {
      uint8_t msgType = payload[0];
      const uint8_t *body = payload + 8;
      size_t bodyLen = length - 8;
      if (msgType == WS_T_CMD && bodyLen > 0) {
        String cmd((const char *)body, bodyLen);
        cmd.trim();
        if (cmd.length() > 0)
          handleSerialCommand(cmd);
      } else if (msgType == WS_T_TTS && bodyLen > 0) {
        g_ttsActive = true;
        lastTtsRxMs = millis();
        ringWriteSafe(body, bodyLen);
      } else if (msgType == WS_T_MUSIC && bodyLen > 0) {
        if (!g_ttsActive) {
          if (ring.available() > HIGH_WATER_BYTES) {
            g_drops++;
          } else {
            ringWriteSafe(body, bodyLen);
          }
        }
      } else if (msgType == WS_T_FLUSH) {
        ring.flushReq = true;
      } else if (msgType == WS_T_PONG && bodyLen >= 4) {
        uint32_t sentMs = (uint32_t)body[0] | ((uint32_t)body[1] << 8) |
                          ((uint32_t)body[2] << 16) | ((uint32_t)body[3] << 24);
        g_rttMs = (int32_t)((uint32_t)millis() - sentMs);
      }
    }
  }
}

void startFunnelClient() {
  if (WiFi.status() != WL_CONNECTED)
    return;
  String path = "/ws/esp?token=" + funnelToken;
  wsLastSelectMs = millis();
  IPAddress lanIp = MDNS.queryHost(LAN_MDNS_HOST, 1000);
  if (lanIp == IPAddress(0, 0, 0, 0)) {
    lanIp = MDNS.queryHost(LAN_MDNS_ALT, 800);
  }
  if (lanIp != IPAddress(0, 0, 0, 0)) {
    g_link = LINK_LAN;
    Serial.printf("[WS] Connecting LAN ws://%s:%d%s\n", lanIp.toString().c_str(),
                  LAN_WS_PORT, path.c_str());
    webSocket.begin(lanIp.toString().c_str(), LAN_WS_PORT, path.c_str());
  } else if (funnelHost.length() > 0) {
    g_link = LINK_FUNNEL;
    Serial.printf("[WSS] Connecting Funnel wss://%s:%d%s\n", funnelHost.c_str(),
                  FUNNEL_WS_PORT, path.c_str());
    webSocket.beginSSL(funnelHost.c_str(), FUNNEL_WS_PORT, path.c_str());
  } else {
    return;
  }
  webSocket.onEvent(onWsEvent);
  webSocket.setReconnectInterval(2000);
  webSocket.enableHeartbeat(15000, 3000, 2);
}

bool initBestCamera() {
  bool camOk = false;
  if (psramFound()) {
    camOk =
        initCameraWithPins(PINS_S3_EYE, FRAMESIZE_VGA, 2, CAMERA_FB_IN_PSRAM);
  }
  if (!camOk) {
    esp_camera_deinit();
    delay(50);
    camOk =
        initCameraWithPins(PINS_S3_EYE, FRAMESIZE_QVGA, 1, CAMERA_FB_IN_DRAM);
  }
  if (!camOk) {
    esp_camera_deinit();
    delay(50);
    camOk =
        initCameraWithPins(PINS_XIAO_S3, FRAMESIZE_QVGA, 1, CAMERA_FB_IN_DRAM);
  }
  if (!camOk) {
    Serial.println("FATAL: Camera init failed on all pinouts");
  }
  return camOk;
}

void camTask(void *param);
void netVideoTask(void *param);

void setup() {
  Serial.setRxBufferSize(8192);
  Serial.begin(2000000);
  Serial.setTimeout(50);
  delay(500);
  Serial.println("\nBooting ESP32-S3 AI Lab Node...");

  initTFT();
  if (esp_reset_reason() == ESP_RST_BROWNOUT && tftReady) {
    tft.fillScreen(ST77XX_BLACK);
    tft.setTextColor(0xF800);
    tft.setTextSize(1);
    tft.setCursor(18, 56);
    tft.print("BROWNOUT RESET!");
    delay(3000);
  }
  faceState = FACE_THINKING;
  prefs.begin("jelly", false);
  connectWiFi();
  delay(300);

  Serial.printf("PSRAM found=%d size=%u\n", psramFound(),
                (unsigned)ESP.getPsramSize());
  cameraEnabled = initBestCamera();

  ring.begin(AUDIO_RING_SIZE);
  wsTxBuf = (uint8_t *)ps_malloc(65536 + 8);
  camQ = xQueueCreate(1, sizeof(camera_fb_t *));
  initAudio();
  xTaskCreatePinnedToCore(audioPlayTask, "audioPlay", 4096, nullptr, 6, nullptr, 1);
  xTaskCreatePinnedToCore(camTask, "cam", 4096, nullptr, 4, nullptr, 1);
  xTaskCreatePinnedToCore(netVideoTask, "vid", 6144, nullptr, 3, nullptr, 0);
  faceState = FACE_IDLE;

  server.on("/", []() {
    server.send(200, "text/html",
                "<html><body><h3>ESP32-S3 AI Lab Node</h3><img src='http://" +
                    (WiFi.status() == WL_CONNECTED
                         ? WiFi.localIP().toString()
                         : WiFi.softAPIP().toString()) +
                    ":81/stream' /></body></html>");
  });
  server.on("/capture", []() {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      server.send(500, "text/plain", "Camera capture failed");
      return;
    }
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send_P(200, "image/jpeg", (const char *)fb->buf, fb->len);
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
      if (m == "face")
        setTftMode(TFT_FACE);
      else if (m == "cam")
        setTftMode(TFT_CAM);
      else
        setTftMode(TFT_OFF);
    } else if (server.hasArg("on")) {
      setTftMode((server.arg("on") == "1" || server.arg("on") == "true")
                     ? TFT_FACE
                     : TFT_OFF);
    }
    server.send(200, "text/plain",
                tftMode == TFT_FACE
                    ? "tft=face"
                    : (tftMode == TFT_CAM ? "tft=cam" : "tft=off"));
  });
  server.on("/face", []() {
    String st = server.hasArg("state") ? server.arg("state") : "idle";
    setFaceStateByName(st);
    setTftMode(TFT_FACE);
    server.send(200, "text/plain", "face=" + st);
  });
  server.on("/mic", []() {
    int sec =
        server.hasArg("sec") ? constrain(server.arg("sec").toInt(), 1, 5) : 3;
    size_t samples = (size_t)AUDIO_SAMPLE_RATE * (size_t)sec;
    size_t dataBytes = samples * sizeof(int16_t);
    uint8_t *wav = (uint8_t *)ps_malloc(44 + dataBytes);
    if (!wav || !recordMicPcm((int16_t *)(wav + 44), samples)) {
      if (wav)
        free(wav);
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
    uint32_t fmtLen = 16;
    uint16_t pcmFmt = 1, ch = 1, align = 2, bps = 16;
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
    server.send_P(200, "audio/wav", (const char *)wav, 44 + dataBytes);
    free(wav);
  });
  server.on("/play_pcm", HTTP_POST, []() {
    String body = server.arg("plain");
    if (body.length() >= 2) {
      playMonoPcm((const int16_t *)body.c_str(), body.length() / 2);
    }
    server.send(200, "text/plain", "ok");
  });
  server.on("/funnel", []() {
    if (server.hasArg("host")) {
      funnelHost = server.arg("host");
      funnelHost.trim();
      prefs.putString("funnel_host", funnelHost);
      if (server.hasArg("token")) {
        funnelToken = server.arg("token");
        prefs.putString("funnel_tok", funnelToken);
      }
      startFunnelClient();
    }
    server.send(200, "text/plain", "funnel=" + funnelHost);
  });
  server.on("/wifi", HTTP_GET, []() {
    String cur = prefs.getString("wifi_ssid", "");
    server.send(200, "text/html",
                "<html><body style='font-family:sans-serif;max-width:360px;margin:24px auto'>"
                "<h3>Jelly Wi-Fi Setup</h3><p>Saved SSID: <b>" + cur + "</b></p>"
                "<form method='POST' action='/wifi'>"
                "SSID:<br><input name='ssid' style='width:100%;padding:8px'><br><br>"
                "Password (blank if open):<br><input name='pass' type='password' style='width:100%;padding:8px'><br><br>"
                "<button type='submit' style='padding:10px 18px'>Save & Reboot</button>"
                "</form></body></html>");
  });
  server.on("/wifi", HTTP_POST, []() {
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    ssid.trim();
    if (ssid.length() > 0) {
      prefs.putString("wifi_ssid", ssid);
      prefs.putString("wifi_pass", pass);
      server.send(200, "text/html", "<html><body><h3>Saved! Rebooting...</h3></body></html>");
      delay(400);
      ESP.restart();
    } else {
      server.send(400, "text/plain", "SSID required");
    }
  });
  server.onNotFound([]() {
    if (g_captivePortal) {
      server.sendHeader("Location", "/wifi", true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Not found");
    }
  });
  server.begin();
  streamServer.begin();
  audioUdp.begin(8888);

  funnelHost =
      prefs.getString("funnel_host", FUNNEL_DEFAULT_HOST);
  funnelToken = prefs.getString("funnel_tok", "jelly-lab-2026");
  startFunnelClient();
  Serial.println("HTTP servers ready (port 80 and 81).");
}

void sendHttpFrame(WiFiClient &client, camera_fb_t *fb) {
  char hdr[96];
  int hlen = snprintf(
      hdr, sizeof(hdr),
      "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
      (unsigned)fb->len);
  client.write((const uint8_t *)hdr, hlen);
  client.write(fb->buf, fb->len);
  client.write((const uint8_t *)"\r\n", 2);
}

void sendSerialFrame(camera_fb_t *fb) {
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

void sendSerialMicPcm(int sec) {
  sec = constrain(sec, 1, 5);
  size_t samples = (size_t)AUDIO_SAMPLE_RATE * (size_t)sec;
  size_t dataBytes = samples * sizeof(int16_t);
  int16_t *pcm = (int16_t *)ps_malloc(dataBytes);
  if (!pcm || !recordMicPcm(pcm, samples)) {
    if (pcm)
      free(pcm);
    return;
  }
  uint8_t header[8] = {0xBB,
                       0x66,
                       0xBB,
                       0x66,
                       (uint8_t)(dataBytes & 0xFF),
                       (uint8_t)((dataBytes >> 8) & 0xFF),
                       (uint8_t)((dataBytes >> 16) & 0xFF),
                       (uint8_t)((dataBytes >> 24) & 0xFF)};
  if (!wsConnected || serialStreamMode) {
    Serial.write(header, 8);
    Serial.write((const uint8_t *)pcm, dataBytes);
  }
  if (wsConnected) {
    uint8_t *wsPkt = (uint8_t *)ps_malloc(8 + dataBytes);
    if (wsPkt) {
      wsWriteHdr(wsPkt, WS_T_MIC, 0);
      memcpy(wsPkt + 8, pcm, dataBytes);
      if (!wsMutex || xSemaphoreTake(wsMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        webSocket.sendBIN(wsPkt, 8 + dataBytes);
        if (wsMutex) xSemaphoreGive(wsMutex);
      }
      free(wsPkt);
    }
  }
  free(pcm);
}

void handleSerialCommand(const String &cmd) {
  if (cmd != "STREAM" && cmd != "STOP") {
    lastActivityMs = millis();
  }
  if (cmd.startsWith("TRACK:")) {
    haveUdpSeq = false;
    String rest = cmd.substring(6);
    int sep = rest.indexOf('|');
    if (sep >= 0) {
      musicTitle = rest.substring(0, sep);
      musicArtist = rest.substring(sep + 1);
    } else {
      musicTitle = rest;
      musicArtist = "";
    }
    musicTitle.trim();
    musicArtist.trim();
    return;
  }
  if (cmd == "STREAM") {
    serialStreamMode = true;
    sensor_t *s = esp_camera_sensor_get();
    if (s && tftMode != TFT_CAM) {
      s->set_framesize(s, FRAMESIZE_QVGA);
      s->set_quality(s, 22);
    }
  } else if (cmd == "STOP") {
    serialStreamMode = false;
    sensor_t *s = esp_camera_sensor_get();
    if (s && tftMode != TFT_CAM) {
      s->set_framesize(s, FRAMESIZE_VGA);
      s->set_quality(s, 10);
    }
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
  } else if (cmd == "RECAL") {
    recalibrateHardware();
  } else if (cmd == "CAM_FLIP") {
    camVflip = !camVflip;
    sensor_t *s = esp_camera_sensor_get();
    if (s)
      s->set_vflip(s, camVflip ? 1 : 0);
  } else if (cmd == "CAM_MIRROR") {
    camHmirror = !camHmirror;
    sensor_t *s = esp_camera_sensor_get();
    if (s)
      s->set_hmirror(s, camHmirror ? 1 : 0);
  } else if (cmd == "WS_VID_ON") {
    wsVideoEnabled = true;
    sensor_t *s = esp_camera_sensor_get();
    if (s && tftMode != TFT_CAM) {
      s->set_framesize(s, FRAMESIZE_QVGA);
      s->set_quality(s, g_link == LINK_FUNNEL ? 30 : 20);
    }
  } else if (cmd == "WS_VID_OFF") {
    wsVideoEnabled = false;
    sensor_t *s = esp_camera_sensor_get();
    if (s && tftMode != TFT_CAM) {
      s->set_framesize(s, FRAMESIZE_VGA);
      s->set_quality(s, 10);
    }
  } else if (cmd == "CAM_OFF") {
    cameraEnabled = false;
    wsVideoEnabled = false;
    vTaskDelay(pdMS_TO_TICKS(60));
    if (tftMode == TFT_CAM)
      setTftMode(TFT_FACE);
    esp_camera_deinit();
  } else if (cmd == "CAM_ON") {
    if (!cameraEnabled) {
      cameraEnabled = initBestCamera();
    }
  } else if (cmd.startsWith("FPS:")) {
    int f = constrain(cmd.substring(4).toInt(), 4, 30);
    g_fpsCap = (uint8_t)f;
  } else if (cmd.startsWith("Q:")) {
    int q = constrain(cmd.substring(2).toInt(), 10, 60);
    g_jpegQuality = (uint8_t)q;
    sensor_t *s = esp_camera_sensor_get();
    if (s)
      s->set_quality(s, g_jpegQuality);
  } else if (cmd == "SNAP") {
    if (wsConnected && cameraEnabled) {
      camera_fb_t *fb = esp_camera_fb_get();
      if (fb) {
        if (fb->len <= 65536) {
          wsSendFrame(WS_T_VIDEO, fb->buf, fb->len, wsVideoSeq++);
        }
        esp_camera_fb_return(fb);
      }
    }
  } else if (cmd.startsWith("MIC_SAMPLE ")) {
    int sec = cmd.substring(11).toInt();
    sendSerialMicPcm(sec > 0 ? sec : 2);
  } else if (cmd.startsWith("FUNNEL ")) {
    funnelHost = cmd.substring(7);
    funnelHost.trim();
    prefs.putString("funnel_host", funnelHost);
    startFunnelClient();
  } else if (cmd.startsWith("FACE:")) {
    setFaceStateByName(cmd.substring(5));
  } else if (cmd == "WIFI_RESET") {
    prefs.remove("wifi_ssid");
    prefs.remove("wifi_pass");
    delay(200);
    ESP.restart();
    return;
  } else if (cmd == "MIC_ON") {
    g_micEnabled = true;
    return;
  } else if (cmd == "MIC_OFF") {
    g_micEnabled = false;
    g_micStream = false;
    return;
  } else if (cmd == "MIC_STREAM_ON") {
    g_micEnabled = true;
    g_micStream = true;
    return;
  } else if (cmd == "MIC_STREAM_OFF") {
    g_micStream = false;
    return;
  } else if (cmd == "TTS_BEGIN") {
    g_ttsActive = true;
    lastTtsRxMs = millis();
    setFaceStateByName("SPEAKING");
    return;
  } else if (cmd == "TTS_END") {
    g_ttsActive = false;
    return;
  } else if (cmd == "AUDIO_START") {
    g_ttsActive = true;
    lastTtsRxMs = millis();
    return;
  } else if (cmd == "AUDIO_END") {
    return;
  } else if (cmd == "AUDIO_RAW") {
    unsigned long lastRx = millis();
    int16_t monoBuf[512];
    int16_t stereoBuf[1024];
    uint8_t state = 0;
    uint16_t pktBytes = 0;
    uint16_t gotBytes = 0;
    uint8_t *rawPtr = (uint8_t *)monoBuf;
    Serial.setTimeout(200);
    while (millis() - lastRx < 1500) {
      if (state == 0) {
        if (Serial.available()) {
          uint8_t b = Serial.read();
          lastRx = millis();
          if (b == 0x55)
            state = 1;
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
          state =
              (pktBytes == 0 || pktBytes > sizeof(monoBuf) || (pktBytes & 1))
                  ? 0
                  : 3;
        } else {
          delay(1);
        }
      } else if (state == 3) {
        int avail = Serial.available();
        if (avail > 0) {
          int want = min(avail, (int)(pktBytes - gotBytes));
          int n = Serial.readBytes((char *)(rawPtr + gotBytes), want);
          if (n > 0) {
            gotBytes += n;
            lastRx = millis();
          }
          if (gotBytes >= pktBytes) {
            int samples = pktBytes / 2;
            for (int i = 0; i < samples; i++) {
              int32_t v = ((int32_t)monoBuf[i] * 3) >> 1;
              if (v > 32767)
                v = 32767;
              else if (v < -32768)
                v = -32768;
              int16_t s = (int16_t)v;
              stereoBuf[i * 2] = s;
              stereoBuf[i * 2 + 1] = s;
            }
            i2s.write((const uint8_t *)stereoBuf, samples * 4);
            state = 0;
          }
        } else {
          delay(1);
        }
      }
    }
    Serial.setTimeout(50);
  }
  if (cmd != "AUDIO_RAW" && !cmd.startsWith("MIC_SAMPLE ")) {
    sendWsStatus(cmd);
  }
}

void adaptDown() {
  if (g_jpegQuality < 40) {
    g_jpegQuality += 4;
    sensor_t *s = esp_camera_sensor_get();
    if (s) s->set_quality(s, g_jpegQuality);
  } else if (g_fpsCap > 8) {
    g_fpsCap -= 2;
  }
}

void adaptUp() {
  uint8_t maxFps = (g_link == LINK_FUNNEL) ? 10 : 25;
  uint8_t minQ = (g_link == LINK_FUNNEL) ? 30 : 18;
  if (g_fpsCap < maxFps) {
    g_fpsCap += 2;
  } else if (g_jpegQuality > minQ) {
    g_jpegQuality -= 2;
    sensor_t *s = esp_camera_sensor_get();
    if (s) s->set_quality(s, g_jpegQuality);
  }
}

void netVideoTask(void *param) {
  uint32_t slow = 0;
  for (;;) {
    camera_fb_t *fb = nullptr;
    if (!camQ || xQueueReceive(camQ, &fb, pdMS_TO_TICKS(100)) != pdTRUE || !fb) {
      continue;
    }
    if (wsConnected && wsVideoEnabled && fb->len <= 65536) {
      unsigned long t0 = millis();
      wsSendFrame(WS_T_VIDEO, fb->buf, fb->len, wsVideoSeq++);
      unsigned long dt = millis() - t0;
      if (dt > g_wsSendMsMax) g_wsSendMsMax = (uint32_t)dt;
      if (dt > 45) {
        if (++slow >= 3) { adaptDown(); slow = 0; }
      } else if (dt < 12 && ++slow >= 60) {
        adaptUp();
        slow = 0;
      }
    }
    esp_camera_fb_return(fb);
  }
}

void camTask(void *param) {
  unsigned long lastMs = 0;
  for (;;) {
    bool needHttp = streamClient && streamClient.connected();
    bool needTftCam = (tftReady && tftMode == TFT_CAM);
    bool needWs = wsConnected && wsVideoEnabled;
    if (!cameraEnabled || !(needHttp || serialStreamMode || needTftCam || needWs)) {
      vTaskDelay(pdMS_TO_TICKS(25));
      continue;
    }
    uint32_t cap = g_fpsCap > 0 ? g_fpsCap : 20;
    if (g_link == LINK_FUNNEL && needWs && !serialStreamMode && !needTftCam) {
      cap = min((uint32_t)cap, (uint32_t)10);
    }
    uint32_t minGap = serialStreamMode ? 0 : (1000 / cap);
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      vTaskDelay(1);
      continue;
    }
    unsigned long now = millis();
    if (minGap > 0 && (now - lastMs < minGap)) {
      esp_camera_fb_return(fb);
      vTaskDelay(1);
      continue;
    }
    lastMs = now;

    if (needTftCam && fb->len <= 65536) {
      if (xSemaphoreTake(tftMutex, 0) == pdTRUE) {
        memcpy(tftJpgBuf, fb->buf, fb->len);
        tftJpgLen = fb->len;
        tftHasNewFrame = true;
        xSemaphoreGive(tftMutex);
        if (tftTaskHandle)
          xTaskNotifyGive(tftTaskHandle);
      }
    }
    if (needHttp) {
      sendHttpFrame(streamClient, fb);
    }
    if (serialStreamMode) {
      sendSerialFrame(fb);
    }
    if (needWs && camQ) {
      camera_fb_t *old = nullptr;
      if (xQueueReceive(camQ, &old, 0) == pdTRUE && old) {
        esp_camera_fb_return(old);
      }
      if (xQueueSend(camQ, &fb, 0) != pdTRUE) {
        esp_camera_fb_return(fb);
      }
    } else {
      esp_camera_fb_return(fb);
    }
  }
}

void loop() {
  if (g_captivePortal) dnsServer.processNextRequest();
  server.handleClient();
  if (wsNeedReselect && !wsConnected && millis() - wsLastSelectMs > 5000) {
    wsNeedReselect = false;
    startFunnelClient();
  }
  if (funnelHost.length() > 0 || g_link == LINK_LAN) {
    if (!wsMutex || xSemaphoreTake(wsMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      webSocket.loop();
      if (wsMutex) xSemaphoreGive(wsMutex);
    }
  }
  if (wsConnected && millis() - lastPingMs >= 2000) {
    lastPingMs = millis();
    uint32_t nowMs = (uint32_t)millis();
    uint8_t p[4] = {(uint8_t)(nowMs & 0xFF), (uint8_t)((nowMs >> 8) & 0xFF),
                    (uint8_t)((nowMs >> 16) & 0xFF), (uint8_t)((nowMs >> 24) & 0xFF)};
    wsSendFrame(WS_T_PING, p, 4);
  }

  while (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd.length() > 0) {
      handleSerialCommand(cmd);
    }
  }

  if (g_ttsActive && millis() - lastTtsRxMs > 400) {
    g_ttsActive = false;
  }
  for (int up = 0; up < 6; up++) {
    int pktLen = audioUdp.parsePacket();
    if (pktLen <= 2)
      break;
    static uint8_t udpBuf[1460];
    int r = audioUdp.read(udpBuf, min(pktLen, (int)sizeof(udpBuf)));
    if (r > 2 && !g_ttsActive) {
      uint16_t seq = (uint16_t)udpBuf[0] | ((uint16_t)udpBuf[1] << 8);
      if (haveUdpSeq) {
        int16_t gap = (int16_t)(seq - (uint16_t)(lastUdpSeq + 1));
        if (gap < 0) continue;
        static const uint8_t z[640] = {0};
        for (int i = 0; i < gap && i < 4; i++) {
          ringWriteSafe(z, sizeof(z));
        }
      }
      lastUdpSeq = seq;
      haveUdpSeq = true;
      if (ring.available() > HIGH_WATER_BYTES) {
        g_drops++;
        continue;
      }
      ringWriteSafe(udpBuf + 2, r - 2);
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
          if (line == "\r" || line.length() == 0)
            break;
        }
      }
      streamClient.print(
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
          "Access-Control-Allow-Origin: *\r\n\r\n");
    }
  }

  bool needHttp = streamClient && streamClient.connected();
  delay(needHttp ? 2 : 5);
}

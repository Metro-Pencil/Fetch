/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
/*
 * ESP32-C3 Super Mini — Standalone Wi-Fi Web Portal + Firebase + ESP-NOW Hybrid Node
 *
 * Features:
 *   - Shares the exact same secrets.h as Room Logger (saved Wi-Fi networks, static IP presets,
 *     Firebase RTDB host/auth, and admin credentials).
 *   - Hosts its own local web server (port 80):
 *       /          -> Live status, Blue LED toggle, All-Pins 3.3V multimeter tester
 *       /wifi      -> View, add, and remove saved Wi-Fi networks (persisted in LittleFS)
 *       /update    -> Direct .bin firmware upload (no ESP Hub required) + Flash from URL
 *       /firebase  -> Edit Firebase RTDB host/auth, device name, and CPU power preset
 *   - Publishes its live website URL, IP, SSID, RSSI, and firmware version to Firebase
 *     at /c3Status.json so it appears automatically in your Room Logger Dashboard app.
 *   - Keeps full ESP-NOW Hub compatibility (auto-pair, ping, messaging, LED/Pin commands,
 *     and ESP-NOW OTA from your main Room Logger ESP32 Hub).
 *
 * Arduino IDE / CLI settings:
 *   Board:            ESP32C3 Dev Module
 *   USB CDC On Boot:  Enabled
 *   Partition Scheme: Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)
 */

#include <WiFi.h>
#include <Wire.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Update.h>
#include <Preferences.h>
#include <time.h>
#include <vector>

#if __has_include("secrets.h")
  #include "secrets.h"
  #define HAS_SECRETS_H 1
#else
  #define HAS_SECRETS_H 0
  #define FIREBASE_HOST_DEFAULT ""
  #define FIREBASE_AUTH_DEFAULT ""
  #define OTA_USERNAME_DEFAULT  "admin"
  #define OTA_PASSWORD_DEFAULT  "admin"
  struct WifiNetwork {
    const char* ssid;
    const char* password;
    IPAddress staticIP;
    IPAddress gateway;
    IPAddress subnet;
    IPAddress dns;
  };
  static const WifiNetwork WIFI_NETWORKS[] = {
    { "", "", IPAddress(0,0,0,0), IPAddress(0,0,0,0), IPAddress(255,255,255,0), IPAddress(0,0,0,0) }
  };
#endif

#define C3_FW_VERSION "2.5.7"
#define C3_FW_BUILD   19
#define FW_NAME       C3_FW_VERSION "#19"
#define LED_PIN       8         // ESP32-C3 Super Mini onboard blue LED (active LOW)
#define ESPNOW_MAGIC  0xE5
#define OTA_CHUNK_MAX 224
#define MAX_WIFI_NETS 20

enum EspNowPktType : uint8_t {
  PKT_PING      = 0x01,
  PKT_PONG      = 0x02,
  PKT_MSG       = 0x03,
  PKT_HELLO     = 0x04,
  PKT_HELLO_ACK = 0x05,
  PKT_OTA_BEGIN = 0x10,
  PKT_OTA_DATA  = 0x11,
  PKT_OTA_END   = 0x12,
  PKT_OTA_ABORT = 0x13,
  PKT_ACK       = 0x20,
  PKT_NACK      = 0x21
};

struct __attribute__((packed)) EspNowPacket {
  uint8_t  magic;
  uint8_t  type;
  uint32_t seq;
  uint16_t len;
  uint16_t crc16;
  uint8_t  data[OTA_CHUNK_MAX];
};

struct WifiEntry {
  String ssid;
  String password;
  IPAddress staticIP;
  IPAddress gateway;
  IPAddress subnet;
  IPAddress dns;
};

static const uint8_t ALL_TEST_PINS[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 21 };
static const size_t  ALL_TEST_PIN_COUNT = sizeof(ALL_TEST_PINS) / sizeof(ALL_TEST_PINS[0]);
static const uint8_t BCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const int WIFI_SEED_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);

static std::vector<WifiEntry> wifiNetworks;
static WebServer   server(80);
static Preferences prefs;

static String currentFirebaseHost = FIREBASE_HOST_DEFAULT;
static String currentFirebaseAuth = FIREBASE_AUTH_DEFAULT;
static String currentDeviceName   = "ESP32-C3 Super Mini";
static String currentPowerPreset  = "normal"; // "normal" (160MHz) or "low" (80MHz)
static String preferredSsid       = "";
static bool   allowOpenWifi       = true;
static String currentGhRepo       = "metro-pencil/Fetch";
static String currentGhBranch     = "main";
static bool   webAuthEnabled      = true;
static String webAuthUser         = OTA_USERNAME_DEFAULT;
static String webAuthPass         = OTA_PASSWORD_DEFAULT;

// Direct Wi-Fi Cloud OTA state (published live to /c3Status.json)
static String otaState            = "idle"; // idle | checking | downloading | flashing | ok | error
static int    otaPct              = 0;
static String otaMsg              = "Checking GitHub for updates...";
static int    otaTargetBuild      = 0;
static unsigned long lastGhCheckMs   = 0;
static unsigned long lastCmdPollMs   = 0;
static bool          bootGhChecked   = false;

static bool   ledUserOn   = false;
static bool   pinTestHigh = false;
static bool   ntpStarted  = false;
static String lastFbResult = "Not published yet";
static unsigned long lastFbPublishMs = 0;
static unsigned long lastWifiRetryMs = 0;

// ESP-NOW state
static portMUX_TYPE  c3RxMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool rxReady = false;
static EspNowPacket  rxPkt;
static uint8_t       rxMac[6] = {0};

static bool          hubLocked = false;
static uint8_t       hubMac[6] = {0};
static uint8_t       currentChannel = 1;
static unsigned long lastHubHeardMs = 0;
static unsigned long lastSweepMs = 0;

static bool          otaActive = false;
static uint32_t      otaTotalBytes = 0;
static uint32_t      otaWrittenBytes = 0;
static uint32_t      otaExpectedSeq = 0;
static unsigned long otaLastActivityMs = 0;
static const unsigned long OTA_TIMEOUT_MS = 15000;

static bool          httpOtaFailed = false;
static String        httpOtaError  = "";

// ---------------- Utility helpers ----------------

static String htmlEsc(const String& s) {
  String o;
  o.reserve(s.length() + 16);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else if (c == '\'') o += "&#39;";
    else o += c;
  }
  return o;
}

static String jsonEsc(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '\\') o += "\\\\";
    else if (c == '"') o += "\\\"";
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else if ((uint8_t)c >= 0x20) o += c;
  }
  return o;
}

static String cleanHost(String h) {
  h.trim();
  if (h.startsWith("https://")) h = h.substring(8);
  if (h.startsWith("http://"))  h = h.substring(7);
  while (h.endsWith("/")) h.remove(h.length() - 1);
  return h;
}

static IPAddress parseIpOrZero(const String& s) {
  IPAddress ip(0, 0, 0, 0);
  if (s.length() > 0) ip.fromString(s);
  return ip;
}

static String ipToStr(const IPAddress& ip) {
  if ((uint32_t)ip == 0) return "";
  return ip.toString();
}


// ---------------- 0.96" I2C SSD1306 OLED (128x64, zero external libs) ----------------
static uint8_t oledSdaPin       = 6;
static uint8_t oledSclPin       = 7;
static uint8_t oledAddr         = 0x3C;
static bool    oledPresent      = false;
static bool    oledPowerOn      = true;
static bool    oledInvert       = false;
static uint8_t oledContrast     = 200;
static String  oledText         = "ESP32-C3 Ready!";
static uint8_t oledTextSize     = 2;     // 1..6 (8px..48px tall)
static bool    oledScrollMode   = true;  // true = scroll Right -> Left, false = static centered
static uint8_t oledSpeedPreset  = 2;     // 1=Slow, 2=Normal, 3=Fast, 4=Turbo
static int     oledScrollX      = 128;
static unsigned long lastOledFrameMs = 0;
static uint8_t oledBuf[1024];            // 128 * 64 / 8 framebuffer
static uint8_t oledMediaMode    = 0;     // 0 = Text/Marquee, 1 = Image / Live Video Frame
static uint32_t oledStreamToken = 0;     // Active exclusive OLED media stream owner

// Standard 5x7 ASCII font (0x20..0x7E)
static const uint8_t OLED_FONT5X7[95][5] = {
  {0x00,0x00,0x00,0x00,0x00}, // ' '
  {0x00,0x00,0x5F,0x00,0x00}, // !
  {0x00,0x07,0x00,0x07,0x00}, // "
  {0x14,0x7F,0x14,0x7F,0x14}, // #
  {0x24,0x2A,0x7F,0x2A,0x12}, // $
  {0x23,0x13,0x08,0x64,0x62}, // %
  {0x36,0x49,0x55,0x22,0x50}, // &
  {0x00,0x05,0x03,0x00,0x00}, // '
  {0x00,0x1C,0x22,0x41,0x00}, // (
  {0x00,0x41,0x22,0x1C,0x00}, // )
  {0x14,0x08,0x3E,0x08,0x14}, // *
  {0x08,0x08,0x3E,0x08,0x08}, // +
  {0x00,0x50,0x30,0x00,0x00}, // ,
  {0x08,0x08,0x08,0x08,0x08}, // -
  {0x00,0x60,0x60,0x00,0x00}, // .
  {0x20,0x10,0x08,0x04,0x02}, // /
  {0x3E,0x51,0x49,0x45,0x3E}, // 0
  {0x00,0x42,0x7F,0x40,0x00}, // 1
  {0x42,0x61,0x51,0x49,0x46}, // 2
  {0x21,0x41,0x45,0x4B,0x31}, // 3
  {0x18,0x14,0x12,0x7F,0x10}, // 4
  {0x27,0x45,0x45,0x45,0x39}, // 5
  {0x3C,0x4A,0x49,0x49,0x30}, // 6
  {0x01,0x71,0x09,0x05,0x03}, // 7
  {0x36,0x49,0x49,0x49,0x36}, // 8
  {0x06,0x49,0x49,0x29,0x1E}, // 9
  {0x00,0x36,0x36,0x00,0x00}, // :
  {0x00,0x56,0x36,0x00,0x00}, // ;
  {0x08,0x14,0x22,0x41,0x00}, // <
  {0x14,0x14,0x14,0x14,0x14}, // =
  {0x00,0x41,0x22,0x14,0x08}, // >
  {0x02,0x01,0x51,0x09,0x06}, // ?
  {0x32,0x49,0x79,0x41,0x3E}, // @
  {0x7E,0x11,0x11,0x11,0x7E}, // A
  {0x7F,0x49,0x49,0x49,0x36}, // B
  {0x3E,0x41,0x41,0x41,0x22}, // C
  {0x7F,0x41,0x41,0x22,0x1C}, // D
  {0x7F,0x49,0x49,0x49,0x41}, // E
  {0x7F,0x09,0x09,0x09,0x01}, // F
  {0x3E,0x41,0x49,0x49,0x7A}, // G
  {0x7F,0x08,0x08,0x08,0x7F}, // H
  {0x00,0x41,0x7F,0x41,0x00}, // I
  {0x20,0x40,0x41,0x3F,0x01}, // J
  {0x7F,0x08,0x14,0x22,0x41}, // K
  {0x7F,0x40,0x40,0x40,0x40}, // L
  {0x7F,0x02,0x0C,0x02,0x7F}, // M
  {0x7F,0x04,0x08,0x10,0x7F}, // N
  {0x3E,0x41,0x41,0x41,0x3E}, // O
  {0x7F,0x09,0x09,0x09,0x06}, // P
  {0x3E,0x41,0x51,0x21,0x5E}, // Q
  {0x7F,0x09,0x19,0x29,0x46}, // R
  {0x46,0x49,0x49,0x49,0x31}, // S
  {0x01,0x01,0x7F,0x01,0x01}, // T
  {0x3F,0x40,0x40,0x40,0x3F}, // U
  {0x1F,0x20,0x40,0x20,0x1F}, // V
  {0x3F,0x40,0x38,0x40,0x3F}, // W
  {0x63,0x14,0x08,0x14,0x63}, // X
  {0x07,0x08,0x70,0x08,0x07}, // Y
  {0x61,0x51,0x49,0x45,0x43}, // Z
  {0x00,0x7F,0x41,0x41,0x00}, // [
  {0x02,0x04,0x08,0x10,0x20}, // backslash
  {0x00,0x41,0x41,0x7F,0x00}, // ]
  {0x04,0x02,0x01,0x02,0x04}, // ^
  {0x40,0x40,0x40,0x40,0x40}, // _
  {0x00,0x01,0x02,0x04,0x00}, // `
  {0x20,0x54,0x54,0x54,0x78}, // a
  {0x7F,0x48,0x44,0x44,0x38}, // b
  {0x38,0x44,0x44,0x44,0x20}, // c
  {0x38,0x44,0x44,0x48,0x7F}, // d
  {0x38,0x54,0x54,0x54,0x18}, // e
  {0x08,0x7E,0x09,0x01,0x02}, // f
  {0x0C,0x52,0x52,0x52,0x3E}, // g
  {0x7F,0x08,0x04,0x04,0x78}, // h
  {0x00,0x44,0x7D,0x40,0x00}, // i
  {0x20,0x40,0x44,0x3D,0x00}, // j
  {0x7F,0x10,0x28,0x44,0x00}, // k
  {0x00,0x41,0x7F,0x40,0x00}, // l
  {0x7C,0x04,0x18,0x04,0x78}, // m
  {0x7C,0x08,0x04,0x04,0x78}, // n
  {0x38,0x44,0x44,0x44,0x38}, // o
  {0x7C,0x14,0x14,0x14,0x08}, // p
  {0x08,0x14,0x14,0x18,0x7C}, // q
  {0x7C,0x08,0x04,0x04,0x08}, // r
  {0x48,0x54,0x54,0x54,0x20}, // s
  {0x04,0x3F,0x44,0x40,0x20}, // t
  {0x3C,0x40,0x40,0x20,0x7C}, // u
  {0x1C,0x20,0x40,0x20,0x1C}, // v
  {0x3C,0x40,0x30,0x40,0x3C}, // w
  {0x44,0x28,0x10,0x28,0x44}, // x
  {0x0C,0x50,0x50,0x50,0x3C}, // y
  {0x44,0x64,0x54,0x4C,0x44}, // z
  {0x00,0x08,0x36,0x41,0x00}, // {
  {0x00,0x00,0x7F,0x00,0x00}, // |
  {0x00,0x41,0x36,0x08,0x00}, // }
  {0x10,0x08,0x08,0x10,0x08}  // ~
};

static void oledSendCmd(uint8_t cmd) {
  Wire.beginTransmission(oledAddr);
  Wire.write(0x00);
  Wire.write(cmd);
  Wire.endTransmission();
}

static void oledFlush() {
  if (!oledPresent) return;
  oledSendCmd(0x21); oledSendCmd(0); oledSendCmd(127); // Column 0..127
  oledSendCmd(0x22); oledSendCmd(0); oledSendCmd(7);   // Page 0..7
  for (int i = 0; i < 1024; i += 32) {
    Wire.beginTransmission(oledAddr);
    Wire.write(0x40);
    Wire.write(&oledBuf[i], 32);
    Wire.endTransmission();
  }
}

static void oledSetPixel(int x, int y) {
  if (x < 0 || x >= 128 || y < 0 || y >= 64) return;
  oledBuf[x + (y >> 3) * 128] |= (uint8_t)(1u << (y & 7));
}

static void oledDrawCharScaled(int x0, int y0, char c, uint8_t scale) {
  if (c < 0x20 || c > 0x7E) c = '?';
  const uint8_t* glyph = OLED_FONT5X7[c - 0x20];
  int charW = 5 * (int)scale;
  if (x0 + charW < 0 || x0 >= 128) return;
  for (int col = 0; col < 5; col++) {
    uint8_t bits = glyph[col];
    for (int row = 0; row < 7; row++) {
      if (bits & (1u << row)) {
        for (int sx = 0; sx < (int)scale; sx++) {
          for (int sy = 0; sy < (int)scale; sy++) {
            oledSetPixel(x0 + col * (int)scale + sx, y0 + row * (int)scale + sy);
          }
        }
      }
    }
  }
}

static void oledRenderFrame() {
  if (!oledPresent) return;
  memset(oledBuf, 0, sizeof(oledBuf));
  if (oledPowerOn && oledText.length() > 0) {
    uint8_t sc = oledTextSize;
    if (sc < 1) sc = 1;
    if (sc > 6) sc = 6;
    int charAdvance = 6 * (int)sc;
    int totalW = (int)oledText.length() * charAdvance;
    int y0 = (64 - 7 * (int)sc) / 2;
    if (y0 < 0) y0 = 0;
    int startX = oledScrollMode ? oledScrollX : ((128 - totalW) / 2);
    for (size_t i = 0; i < oledText.length(); i++) {
      oledDrawCharScaled(startX + (int)i * charAdvance, y0, oledText[i], sc);
    }
  }
  oledFlush();
}

static void oledApplyDisplayFlags() {
  if (!oledPresent) return;
  oledSendCmd(oledPowerOn ? 0xAF : 0xAE);
  oledSendCmd(oledInvert ? 0xA7 : 0xA6);
  oledSendCmd(0x81);
  oledSendCmd(oledContrast);
}

static bool initOledDisplay() {
  Wire.end();
  Wire.begin(oledSdaPin, oledSclPin);
  Wire.setClock(400000);
  oledPresent = false;
  uint8_t candidates[2] = { 0x3C, 0x3D };
  for (int i = 0; i < 2; i++) {
    Wire.beginTransmission(candidates[i]);
    if (Wire.endTransmission() == 0) {
      oledAddr = candidates[i];
      oledPresent = true;
      break;
    }
  }
  if (!oledPresent) {
    Serial.printf("[OLED] No SSD1306 detected on SDA=GPIO%u SCL=GPIO%u\n", oledSdaPin, oledSclPin);
    return false;
  }
  static const uint8_t initSeq[] = {
    0xAE,       // Display OFF
    0xD5, 0x80, // Clock divide
    0xA8, 0x3F, // Multiplex 64
    0xD3, 0x00, // Display offset 0
    0x40,       // Start line 0
    0x8D, 0x14, // Charge pump ON
    0x20, 0x00, // Horizontal addressing mode
    0xA1,       // Segment remap
    0xC8,       // COM scan dec
    0xDA, 0x12, // COM pins
    0x81, 0xCF, // Contrast
    0xD9, 0xF1, // Pre-charge
    0xDB, 0x40, // VCOMH deselect
    0xA4,       // Resume RAM display
    0xA6,       // Normal display
    0x2E,       // Deactivate hardware scroll
    0xAF        // Display ON
  };
  for (size_t i = 0; i < sizeof(initSeq); i++) oledSendCmd(initSeq[i]);
  oledApplyDisplayFlags();
  oledMediaMode = 0;
  oledScrollX = 128;
  oledRenderFrame();
  Serial.printf("[OLED] SSD1306 128x64 ready at 0x%02X (SDA=GPIO%u, SCL=GPIO%u)\n", oledAddr, oledSdaPin, oledSclPin);
  return true;
}

static void serviceOled(unsigned long now) {
  if (!oledPresent || !oledPowerOn || oledMediaMode != 0 || !oledScrollMode || oledText.length() == 0) return;
  unsigned long frameMs = 45;
  int stepPx = 2;
  if (oledSpeedPreset == 1)      { frameMs = 70; stepPx = 1; }
  else if (oledSpeedPreset == 2) { frameMs = 40; stepPx = 2; }
  else if (oledSpeedPreset == 3) { frameMs = 26; stepPx = 3; }
  else if (oledSpeedPreset >= 4) { frameMs = 18; stepPx = 4; }
  if (now - lastOledFrameMs < frameMs) return;
  lastOledFrameMs = now;
  int totalW = (int)oledText.length() * 6 * (int)oledTextSize;
  oledScrollX -= stepPx;
  if (oledScrollX < -totalW) oledScrollX = 128;
  oledRenderFrame();
}

static void applyBlueLed(bool on) {
  ledUserOn = on;
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, on ? LOW : HIGH);
}

static void applyAllPinsTest(bool high) {
  pinTestHigh = high;
  for (size_t i = 0; i < ALL_TEST_PIN_COUNT; i++) {
    uint8_t p = ALL_TEST_PINS[i];
    if (p == 9 || p == 20 || p == 21 || (oledPresent && (p == oledSdaPin || p == oledSclPin))) {
      // GPIO 9 is BOOT button to GND; GPIO 20/21 are UART0 RX/TX — use safe INPUT_PULLUP instead of hard OUTPUT HIGH
      pinMode(p, high ? INPUT_PULLUP : INPUT);
      continue;
    }
    pinMode(p, OUTPUT);
    if (high) {
      digitalWrite(p, HIGH);
    } else {
      digitalWrite(p, (p == LED_PIN) ? (ledUserOn ? LOW : HIGH) : LOW);
    }
  }
  if (high) ledUserOn = false;
}

static void applyPowerPreset(const String& preset) {
  if (preset == "low") {
    currentPowerPreset = "low";
    setCpuFrequencyMhz(80);
    WiFi.setSleep(false); // keep modem sleep off so ESP-NOW stays responsive
  } else {
    currentPowerPreset = "normal";
    setCpuFrequencyMhz(160);
    WiFi.setSleep(false);
  }
}

// ---------------- Persistence (NVS Settings + Wi-Fi list) ----------------

static void loadSettings() {
  prefs.begin("c3node", true);
  if (prefs.isKey("fbHost")) currentFirebaseHost = prefs.getString("fbHost", FIREBASE_HOST_DEFAULT);
  if (prefs.isKey("fbAuth")) currentFirebaseAuth = prefs.getString("fbAuth", FIREBASE_AUTH_DEFAULT);
  currentDeviceName  = prefs.getString("devName", "ESP32-C3 Super Mini");
  currentPowerPreset = prefs.getString("pwrMode", "normal");
  preferredSsid      = prefs.getString("prefSsid", "");
  allowOpenWifi      = prefs.getBool("openWifi", true);
  currentGhRepo      = prefs.getString("ghRepo", "metro-pencil/Fetch");
  currentGhBranch    = prefs.getString("ghBranch", "main");
  oledText           = prefs.getString("oledTxt", "ESP32-C3 Ready!");
  oledTextSize       = (uint8_t)constrain((int)prefs.getUChar("oledSz", 2), 1, 6);
  oledScrollMode     = prefs.getBool("oledScr", true);
  oledSpeedPreset    = (uint8_t)constrain((int)prefs.getUChar("oledSpd", 2), 1, 4);
  oledPowerOn        = prefs.getBool("oledPwr", true);
  oledInvert         = prefs.getBool("oledInv", false);
  oledContrast       = prefs.getUChar("oledCtr", 200);
  oledSdaPin         = prefs.getUChar("oledSda", 6);
  oledSclPin         = prefs.getUChar("oledScl", 7);
  webAuthEnabled     = prefs.getBool("authEn", true);
  webAuthUser        = prefs.getString("authUser", OTA_USERNAME_DEFAULT);
  webAuthPass        = prefs.getString("authPass", OTA_PASSWORD_DEFAULT);
  if (webAuthUser.length() == 0) webAuthUser = OTA_USERNAME_DEFAULT;
  prefs.end();
  currentFirebaseHost = cleanHost(currentFirebaseHost);
  applyPowerPreset(currentPowerPreset);
}

static void saveSettings() {
  prefs.begin("c3node", false);
  prefs.putString("fbHost", currentFirebaseHost);
  prefs.putString("fbAuth", currentFirebaseAuth);
  prefs.putString("devName", currentDeviceName);
  prefs.putString("pwrMode", currentPowerPreset);
  prefs.putString("prefSsid", preferredSsid);
  prefs.putBool("openWifi", allowOpenWifi);
  prefs.putString("ghRepo", currentGhRepo);
  prefs.putString("ghBranch", currentGhBranch);
  prefs.putString("oledTxt", oledText);
  prefs.putUChar("oledSz", oledTextSize);
  prefs.putBool("oledScr", oledScrollMode);
  prefs.putUChar("oledSpd", oledSpeedPreset);
  prefs.putBool("oledPwr", oledPowerOn);
  prefs.putBool("oledInv", oledInvert);
  prefs.putUChar("oledCtr", oledContrast);
  prefs.putUChar("oledSda", oledSdaPin);
  prefs.putUChar("oledScl", oledSclPin);
  prefs.putBool("authEn", webAuthEnabled);
  prefs.putString("authUser", webAuthUser);
  prefs.putString("authPass", webAuthPass);
  prefs.end();
}

static String sanitizeTabField(String s) {
  s.replace("\t", " ");
  s.replace("\n", "");
  s.replace("\r", "");
  return s;
}

static bool saveWifiNetworksToDisk() {
  String blob;
  for (size_t i = 0; i < wifiNetworks.size(); i++) {
    const WifiEntry& e = wifiNetworks[i];
    blob += sanitizeTabField(e.ssid) + "\t" + sanitizeTabField(e.password) + "\t" + ipToStr(e.staticIP) + "\t" +
            ipToStr(e.gateway) + "\t" + ipToStr(e.subnet) + "\t" + ipToStr(e.dns) + "\n";
  }
  prefs.begin("c3node", false);
  size_t written = prefs.putString("wifiList", blob);
  prefs.end();
  if (blob.length() > 0 && written == 0) {
    Serial.println("[NVS] WARNING: Failed to persist wifiList to NVS");
    return false;
  }
  return true;
}

static void loadWifiNetworksFromDisk() {
  wifiNetworks.clear();
  prefs.begin("c3node", true);
  String blob = prefs.getString("wifiList", "");
  prefs.end();

  int lineStart = 0;
  while (lineStart < (int)blob.length() && (int)wifiNetworks.size() < MAX_WIFI_NETS) {
    int nl = blob.indexOf('\n', lineStart);
    if (nl < 0) nl = blob.length();
    String line = blob.substring(lineStart, nl);
    lineStart = nl + 1;
    line.trim();
    if (!line.length()) continue;
    String parts[6];
    int p = 0, start = 0;
    for (int i = 0; i <= (int)line.length() && p < 6; i++) {
      if (i == (int)line.length() || line[i] == '\t') {
        parts[p++] = line.substring(start, i);
        start = i + 1;
      }
    }
    if (parts[0].length() > 0) {
      WifiEntry e;
      e.ssid     = parts[0];
      e.password = parts[1];
      e.staticIP = parseIpOrZero(parts[2]);
      e.gateway  = parseIpOrZero(parts[3]);
      e.subnet   = parseIpOrZero(parts[4]);
      e.dns      = parseIpOrZero(parts[5]);
      wifiNetworks.push_back(e);
    }
  }
  if (wifiNetworks.empty()) {
    for (int i = 0; i < WIFI_SEED_COUNT && (int)wifiNetworks.size() < MAX_WIFI_NETS; i++) {
      if (WIFI_NETWORKS[i].ssid && strlen(WIFI_NETWORKS[i].ssid) > 0) {
        WifiEntry e;
        e.ssid     = WIFI_NETWORKS[i].ssid;
        e.password = WIFI_NETWORKS[i].password ? WIFI_NETWORKS[i].password : "";
        e.staticIP = WIFI_NETWORKS[i].staticIP;
        e.gateway  = WIFI_NETWORKS[i].gateway;
        e.subnet   = WIFI_NETWORKS[i].subnet;
        e.dns      = WIFI_NETWORKS[i].dns;
        wifiNetworks.push_back(e);
      }
    }
    if (!wifiNetworks.empty()) saveWifiNetworksToDisk();
  }
}

static bool tryConnectEntry(const void* entryPtr) {
  const WifiEntry& e = *reinterpret_cast<const WifiEntry*>(entryPtr);
  if ((uint32_t)e.staticIP != 0) {
    WiFi.config(e.staticIP, e.gateway, e.subnet, e.dns);
  } else {
    WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
  }
  if (e.password.length() > 0) WiFi.begin(e.ssid.c_str(), e.password.c_str());
  else                         WiFi.begin(e.ssid.c_str());
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 7000) delay(100);
  return (WiFi.status() == WL_CONNECTED);
}

static bool connectToSavedWifi() {
  if (wifiNetworks.empty() && !allowOpenWifi) return false;
  WiFi.mode(WIFI_STA);
  // Scan visible SSIDs first (~1.5s) so offline reconnects do not block 20 x 7s = 140s
  int found = WiFi.scanNetworks(false, false, false, 200);
  if (preferredSsid.length() > 0) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (wifiNetworks[i].ssid == preferredSsid && tryConnectEntry(&wifiNetworks[i])) {
        WiFi.scanDelete();
        return true;
      }
    }
  }
  if (found > 0) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (wifiNetworks[i].ssid == preferredSsid) continue;
      bool visible = false;
      for (int s = 0; s < found; s++) {
        if (WiFi.SSID(s) == wifiNetworks[i].ssid) { visible = true; break; }
      }
      if (visible && tryConnectEntry(&wifiNetworks[i])) {
        WiFi.scanDelete();
        return true;
      }
    }

    // Fallback: connect to nearby open (no-password) Wi-Fi networks sorted by strongest signal
    if (allowOpenWifi) {
      struct OpenNet { String ssid; int32_t rssi; };
      std::vector<OpenNet> openNets;
      for (int s = 0; s < found; s++) {
        if (WiFi.encryptionType(s) != WIFI_AUTH_OPEN) continue;
        String cand = WiFi.SSID(s);
        if (!cand.length()) continue;
        int32_t rssi = WiFi.RSSI(s);
        bool exists = false;
        for (size_t k = 0; k < openNets.size(); k++) {
          if (openNets[k].ssid == cand) {
            if (rssi > openNets[k].rssi) openNets[k].rssi = rssi;
            exists = true;
            break;
          }
        }
        if (!exists) openNets.push_back({cand, rssi});
      }
      for (size_t a = 0; a < openNets.size(); a++) {
        for (size_t b = a + 1; b < openNets.size(); b++) {
          if (openNets[b].rssi > openNets[a].rssi) {
            OpenNet tmp = openNets[a];
            openNets[a] = openNets[b];
            openNets[b] = tmp;
          }
        }
      }
      size_t maxTry = openNets.size() > 6 ? 6 : openNets.size();
      for (size_t i = 0; i < maxTry; i++) {
        Serial.printf("[WiFi] Trying open AP: %s (%d dBm)\n", openNets[i].ssid.c_str(), (int)openNets[i].rssi);
        WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
        WiFi.begin(openNets[i].ssid.c_str());
        unsigned long t0 = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - t0 < 7000) delay(100);
        if (WiFi.status() == WL_CONNECTED) {
          Serial.printf("[WiFi] Connected to open AP: %s (%s)\n", openNets[i].ssid.c_str(), WiFi.localIP().toString().c_str());
          WiFi.scanDelete();
          return true;
        }
      }
    }
  }
  WiFi.scanDelete();
  return false;
}

// ---------------- Firebase /c3Status.json publisher ----------------

static bool publishC3StatusToFirebase() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!currentFirebaseHost.length()) {
    lastFbResult = "Firebase host not configured";
    return false;
  }
  String ipStr = WiFi.localIP().toString();
  String urlStr = "http://" + ipStr + "/";
  time_t nowEp = time(nullptr);
  long lastSeen = (nowEp > 1700000000) ? (long)nowEp : 0;

  String json = "{";
  json += "\"name\":\"" + jsonEsc(currentDeviceName) + "\",";
  json += "\"ip\":\"" + ipStr + "\",";
  json += "\"url\":\"" + urlStr + "\",";
  json += "\"ghBranch\":\"" + jsonEsc(currentGhBranch) + "\",";
  json += "\"ssid\":\"" + jsonEsc(WiFi.SSID()) + "\",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"channel\":" + String(WiFi.channel()) + ",";
  json += "\"mac\":\"" + WiFi.macAddress() + "\",";
  json += "\"fwVersion\":\"" C3_FW_VERSION "\",";
  json += "\"fwBuild\":" + String(C3_FW_BUILD) + ",";
  json += "\"ledOn\":" + String(ledUserOn ? "true" : "false") + ",";
  json += "\"pinTestHigh\":" + String(pinTestHigh ? "true" : "false") + ",";
  json += "\"powerPreset\":\"" + jsonEsc(currentPowerPreset) + "\",";
  json += "\"heap\":" + String(ESP.getFreeHeap()) + ",";
  json += "\"otaState\":\"" + jsonEsc(otaState) + "\",";
  json += "\"otaPct\":" + String(otaPct) + ",";
  json += "\"otaMsg\":\"" + jsonEsc(otaMsg) + "\",";
  json += "\"otaTargetBuild\":" + String(otaTargetBuild) + ",";
  json += "\"ghRepo\":\"" + jsonEsc(currentGhRepo) + "\",";
  json += "\"uptimeSec\":" + String(millis() / 1000UL) + ",";
  json += "\"lastSeen\":" + String(lastSeen);
  json += "}";

  String target = "https://" + currentFirebaseHost + "/c3Status.json";
  if (currentFirebaseAuth.length() > 0) target += "?auth=" + currentFirebaseAuth;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(client, target)) {
    lastFbResult = "HTTP begin failed";
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  int code = http.PUT(json);
  http.end();
  if (code == 200) {
    lastFbResult = "Published OK (" + urlStr + ")";
    lastFbPublishMs = millis();
    return true;
  }
  lastFbResult = "Firebase HTTP " + String(code);
  return false;
}


static String jsonExtractStr(const String& body, const String& key) {
  String pat = "\"" + key + "\"";
  int k = body.indexOf(pat);
  if (k < 0) return "";
  int col = body.indexOf(':', k + pat.length());
  if (col < 0) return "";
  int p = col + 1;
  while (p < (int)body.length() && (body[p] == ' ' || body[p] == '\t')) p++;
  if (p >= (int)body.length()) return "";
  if (body[p] == '"') {
    int end = body.indexOf('"', p + 1);
    return end > p ? body.substring(p + 1, end) : "";
  }
  int end = p;
  while (end < (int)body.length() && body[end] != ',' && body[end] != '}' && body[end] != '\n' && body[end] != ' ') end++;
  return body.substring(p, end);
}

static bool performDirectHttpsOta(const String& url, int targetBld) {
  if (WiFi.status() != WL_CONNECTED) {
    otaState = "error"; otaPct = 0; otaMsg = "Wi-Fi not connected";
    return false;
  }
  if (!url.startsWith("https://")) {
    otaState = "error"; otaPct = 0; otaMsg = "URL must start with https://";
    publishC3StatusToFirebase();
    return false;
  }
  otaTargetBuild = targetBld;
  otaState = "downloading";
  otaPct = 2;
  otaMsg = "Connecting to GitHub...";
  publishC3StatusToFirebase();

  WiFi.setSleep(false);
  String cb = String(url.indexOf('?') >= 0 ? "&_=" : "?_=") + String(millis());
  String tryUrls[2];
  tryUrls[0] = url + cb;
  int slash = currentGhRepo.indexOf('/');
  if (slash > 0) {
    String owner = currentGhRepo.substring(0, slash);
    String repo  = currentGhRepo.substring(slash + 1);
    tryUrls[1] = "https://" + owner + ".github.io/" + repo + "/firmware/c3_latest.bin?_=" + String(millis());
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setHandshakeTimeout(15);
  HTTPClient http;
  http.setReuse(false);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);

  int code = -1;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!tryUrls[attempt].length()) continue;
    if (attempt > 0) {
      otaMsg = "Retrying via GitHub Pages...";
      publishC3StatusToFirebase();
      delay(250);
    }
    if (!http.begin(client, tryUrls[attempt])) { code = -1; continue; }
    code = http.GET();
    if (code == 200) break;
    http.end();
  }
  if (code != 200) {
    otaState = "error"; otaPct = 0; otaMsg = "GitHub HTTP " + String(code);
    publishC3StatusToFirebase();
    return false;
  }
  int totalLen = http.getSize();
  if (!Update.begin(totalLen > 0 ? (size_t)totalLen : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
    String err = Update.errorString();
    http.end();
    otaState = "error"; otaPct = 0; otaMsg = "Update.begin failed: " + err;
    publishC3StatusToFirebase();
    return false;
  }

  otaState = "flashing";
  otaPct = 5;
  otaMsg = "Downloading & flashing (" + String(totalLen > 0 ? totalLen / 1024 : 0) + " KB)...";
  Serial.println("[C3 OTA] " + otaMsg);

  WiFiClient* st = http.getStreamPtr();
  uint8_t buf[2048];
  size_t written = 0;
  int lastReportedStep = 0;
  unsigned long lastDataMs = millis();

  digitalWrite(LED_PIN, LOW);
  while (true) {
    if (totalLen > 0 && (int)written >= totalLen) break;
    size_t avail = st->available();
    if (avail > 0) {
      size_t want = avail > sizeof(buf) ? sizeof(buf) : avail;
      size_t got = st->readBytes(buf, want);
      if (got > 0) {
        lastDataMs = millis();
        if (Update.write(buf, got) != got) {
          String err = Update.errorString();
          Update.abort();
          http.end();
          digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
          otaState = "error"; otaMsg = "Flash write error: " + err;
          publishC3StatusToFirebase();
          return false;
        }
        written += got;
        if ((written / 16384) % 2 == 0) digitalWrite(LED_PIN, LOW); else digitalWrite(LED_PIN, HIGH);
        if (totalLen > 0) {
          int pct = (int)((written * 100UL) / (size_t)totalLen);
          if (pct > 99) pct = 99;
          int step = pct / 25;
          if (step > lastReportedStep && step < 4) {
            lastReportedStep = step;
            otaPct = pct;
            otaMsg = "Flashing " + String(pct) + "% (" + String(written / 1024) + "/" + String(totalLen / 1024) + " KB)";
          }
        }
      }
    } else {
      if (!http.connected() && !st->available()) break;
      if (millis() - lastDataMs > 15000) {
        Update.abort();
        http.end();
        digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
        otaState = "error"; otaMsg = "Download stalled at " + String(written / 1024) + " KB";
        publishC3StatusToFirebase();
        return false;
      }
      delay(2);
    }
  }
  http.end();

  bool ok = (totalLen <= 0 || (int)written == totalLen) && Update.end(true);
  digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
  if (!ok) {
    String err = Update.errorString();
    Update.abort();
    otaState = "error"; otaMsg = "Verify failed: " + err;
    publishC3StatusToFirebase();
    return false;
  }

  otaState = "ok";
  otaPct = 100;
  otaMsg = "Updated to Build " + String(targetBld > 0 ? targetBld : C3_FW_BUILD + 1) + " (" + String(written / 1024) + " KB) — rebooting!";
  publishC3StatusToFirebase();
  delay(400);
  ESP.restart();
  return true;
}

static bool checkGithubForC3Update(bool forceFlash) {
  if (WiFi.status() != WL_CONNECTED || !currentGhRepo.length()) return false;
  WiFi.setSleep(false);
  String cb = "?_=" + String(millis());
  String urls[2];
  urls[0] = "https://raw.githubusercontent.com/" + currentGhRepo + "/" + currentGhBranch + "/firmware/c3_version.json" + cb;
  int slash = currentGhRepo.indexOf('/');
  if (slash > 0) {
    urls[1] = "https://" + currentGhRepo.substring(0, slash) + ".github.io/" + currentGhRepo.substring(slash + 1) + "/firmware/c3_version.json" + cb;
  }
  WiFiClientSecure client;
  client.setInsecure();
  client.setHandshakeTimeout(12);
  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(10000);
  int code = -1;
  String body = "";
  for (int i = 0; i < 2; i++) {
    if (!urls[i].length()) continue;
    if (!http.begin(client, urls[i])) continue;
    code = http.GET();
    if (code == 200) { body = http.getString(); http.end(); break; }
    http.end();
  }
  if (code != 200 || !body.length()) return false;

  int remoteBuild = jsonExtractStr(body, "build").toInt();
  String remoteVer = jsonExtractStr(body, "version");
  if (remoteBuild > C3_FW_BUILD || (forceFlash && remoteBuild > 0)) {
    String binUrl = "https://raw.githubusercontent.com/" + currentGhRepo + "/" + currentGhBranch + "/firmware/c3_latest.bin";
    Serial.printf("[C3 Auto-OTA] New GitHub build %d (%s) > current %d -> flashing directly over Wi-Fi!\n",
                  remoteBuild, remoteVer.c_str(), C3_FW_BUILD);
    return performDirectHttpsOta(binUrl, remoteBuild);
  }
  otaState = "idle";
  otaPct = 0;
  otaMsg = "Up to date (Build " + String(C3_FW_BUILD) + ", GitHub Build " + String(remoteBuild) + ")";
  return false;
}

static void pollC3FirebaseCommand() {
  if (WiFi.status() != WL_CONNECTED || !currentFirebaseHost.length()) return;
  String target = "https://" + currentFirebaseHost + "/c3Cmd.json";
  if (currentFirebaseAuth.length() > 0) target += "?auth=" + currentFirebaseAuth;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(6000);
  if (!http.begin(client, target)) return;
  int code = http.GET();
  String body = (code == 200) ? http.getString() : "";
  http.end();
  body.trim();
  if (!body.length() || body == "null") return;

  // Clear /c3Cmd.json immediately so it won't loop
  if (http.begin(client, target)) {
    http.sendRequest("DELETE");
    http.end();
  }

  String action = jsonExtractStr(body, "action");
  if (action == "c3OtaUrl") {
    String url = jsonExtractStr(body, "url");
    int targetBld = jsonExtractStr(body, "targetBuild").toInt();
    bool force = (jsonExtractStr(body, "force") == "true") || (jsonExtractStr(body, "source") == "dashboard_c3_direct");
    if (!force && targetBld > 0 && targetBld <= C3_FW_BUILD) {
      otaState = "idle"; otaPct = 0;
      otaMsg = "Already on Build " + String(C3_FW_BUILD) + " (skipped duplicate)";
      publishC3StatusToFirebase();
      return;
    }
    if (!url.length()) {
      url = "https://raw.githubusercontent.com/" + currentGhRepo + "/" + currentGhBranch + "/firmware/c3_latest.bin";
    }
    performDirectHttpsOta(url, targetBld);
  } else if (action == "checkUpdate") {
    bool force = (jsonExtractStr(body, "force") == "true");
    checkGithubForC3Update(force);
    publishC3StatusToFirebase();
  } else if (action == "ledOn") {
    applyBlueLed(true); publishC3StatusToFirebase();
  } else if (action == "ledOff") {
    applyBlueLed(false); publishC3StatusToFirebase();
  } else if (action == "pinsHigh") {
    applyAllPinsTest(true); publishC3StatusToFirebase();
  } else if (action == "pinsLow") {
    applyAllPinsTest(false); publishC3StatusToFirebase();
  }
}

// ---------------- ESP-NOW Hub Protocol ----------------

static uint16_t calcCrc16(const void* pktPtr) {
  const EspNowPacket& pkt = *reinterpret_cast<const EspNowPacket*>(pktPtr);
  uint16_t crc = 0xFFFF;
  const uint8_t* hdr = reinterpret_cast<const uint8_t*>(&pkt);
  for (int i = 0; i < 8; i++) {
    crc ^= (uint16_t)hdr[i] << 8;
    for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : (crc << 1);
  }
  uint16_t n = pkt.len <= OTA_CHUNK_MAX ? pkt.len : OTA_CHUNK_MAX;
  for (uint16_t i = 0; i < n; i++) {
    crc ^= (uint16_t)pkt.data[i] << 8;
    for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : (crc << 1);
  }
  return crc;
}

static void addPeerOnCurrentChannel(const uint8_t* mac) {
  if (esp_now_is_peer_exist(mac)) esp_now_del_peer(mac);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0;
  peer.ifidx   = WIFI_IF_STA;
  peer.encrypt = false;
  esp_now_add_peer(&peer);
}

static void sendPacket(const uint8_t* mac, uint8_t type, uint32_t seq, const void* payload, uint16_t len) {
  if (!esp_now_is_peer_exist(mac)) addPeerOnCurrentChannel(mac);
  EspNowPacket out = {};
  out.magic = ESPNOW_MAGIC;
  out.type  = (uint8_t)type;
  out.seq   = seq;
  out.len   = len > OTA_CHUNK_MAX ? OTA_CHUNK_MAX : len;
  if (payload && out.len > 0) memcpy(out.data, payload, out.len);
  out.crc16 = calcCrc16(&out);
  esp_now_send(mac, reinterpret_cast<const uint8_t*>(&out), 10 + out.len);
}

static void espNowNodeHandleRx(const uint8_t* mac, const uint8_t* data, int len);

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onEspNowRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  espNowNodeHandleRx(info->src_addr, data, len);
}
#else
static void onEspNowRecv(const uint8_t* mac, const uint8_t* data, int len) {
  espNowNodeHandleRx(mac, data, len);
}
#endif

static void espNowNodeHandleRx(const uint8_t* mac, const uint8_t* data, int len) {
  if (len < 10 || len > (int)sizeof(EspNowPacket)) return;
  if (data[0] != ESPNOW_MAGIC) return;
  if (rxReady) return;
  memset(&rxPkt, 0, sizeof(rxPkt));
  memcpy(&rxPkt, data, len);
  memcpy(rxMac, mac, 6);
  rxReady = true;
}

static void handleIncomingPacket(const uint8_t* mac, const void* pktPtr) {
  const EspNowPacket& pkt = *reinterpret_cast<const EspNowPacket*>(pktPtr);
  if (pkt.len > OTA_CHUNK_MAX || calcCrc16(&pkt) != pkt.crc16) {
    sendPacket(mac, PKT_NACK, otaExpectedSeq, nullptr, 0);
    return;
  }
  lastHubHeardMs = millis();

  switch ((EspNowPktType)pkt.type) {
    case PKT_HELLO_ACK: {
      memcpy(hubMac, mac, 6);
      addPeerOnCurrentChannel(hubMac);
      hubLocked = true;
      Serial.printf("[HUB] Locked onto Room Logger Hub on channel %u!\n", currentChannel);
      break;
    }

    case PKT_PING: {
      if (!hubLocked) { memcpy(hubMac, mac, 6); addPeerOnCurrentChannel(hubMac); hubLocked = true; }
      const char* info = FW_NAME;
      sendPacket(mac, PKT_PONG, pkt.seq, info, (uint16_t)strlen(info));
      break;
    }

    case PKT_MSG: {
      String msg;
      msg.reserve(pkt.len + 1);
      for (uint16_t i = 0; i < pkt.len; i++) msg += (char)pkt.data[i];
      String cmd = msg;
      cmd.trim();
      String reply;
      if (cmd.equalsIgnoreCase("LED:ON")) {
        applyBlueLed(true);
        reply = "LED:ON | PINS:" + String(pinTestHigh ? "3.3V" : "0V");
      } else if (cmd.equalsIgnoreCase("LED:OFF")) {
        applyBlueLed(false);
        reply = "LED:OFF | PINS:" + String(pinTestHigh ? "3.3V" : "0V");
      } else if (cmd.equalsIgnoreCase("PINS:HIGH")) {
        applyAllPinsTest(true);
        reply = "PINS:3.3V (GPIO 0-10,20,21 HIGH) | LED:OFF";
      } else if (cmd.equalsIgnoreCase("PINS:LOW")) {
        applyAllPinsTest(false);
        reply = "PINS:0V (GPIO 0-7,9,10,20,21 LOW) | LED:" + String(ledUserOn ? "ON" : "OFF");
      } else if (cmd.equalsIgnoreCase("STATUS")) {
        reply = "STATUS | LED:" + String(ledUserOn ? "ON" : "OFF") +
                " | PINS:" + String(pinTestHigh ? "3.3V" : "0V") +
                " | IP:" + (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("offline")) +
                " | FW:" FW_NAME;
      } else {
        reply = "C3 (" FW_NAME ") got: " + msg;
      }
      sendPacket(mac, PKT_MSG, pkt.seq, reply.c_str(), (uint16_t)min<size_t>(reply.length(), OTA_CHUNK_MAX));
      break;
    }

    case PKT_OTA_BEGIN: {
      if (otaActive) Update.abort();
      otaTotalBytes = pkt.seq;
      otaWrittenBytes = 0;
      otaExpectedSeq = 0;
      if (otaTotalBytes == 0 || !Update.begin(otaTotalBytes, U_FLASH)) {
        otaActive = false;
        sendPacket(mac, PKT_NACK, 0, nullptr, 0);
        return;
      }
      otaActive = true;
      otaLastActivityMs = millis();
      digitalWrite(LED_PIN, LOW);
      sendPacket(mac, PKT_ACK, 0, nullptr, 0);
      break;
    }

    case PKT_OTA_DATA: {
      if (!otaActive) { sendPacket(mac, PKT_NACK, 0, nullptr, 0); return; }
      otaLastActivityMs = millis();
      if (pkt.seq < otaExpectedSeq) { sendPacket(mac, PKT_ACK, pkt.seq, nullptr, 0); return; }
      if (pkt.seq > otaExpectedSeq) { sendPacket(mac, PKT_NACK, otaExpectedSeq, nullptr, 0); return; }
      size_t w = Update.write(const_cast<uint8_t*>(pkt.data), pkt.len);
      if (w != pkt.len) {
        Update.abort();
        otaActive = false;
        digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
        sendPacket(mac, PKT_NACK, otaExpectedSeq, nullptr, 0);
        return;
      }
      otaWrittenBytes += w;
      otaExpectedSeq++;
      if ((otaExpectedSeq % 64) == 0) digitalWrite(LED_PIN, !digitalRead(LED_PIN));
      sendPacket(mac, PKT_ACK, pkt.seq, nullptr, 0);
      break;
    }

    case PKT_OTA_END: {
      if (!otaActive) { sendPacket(mac, PKT_NACK, 0, nullptr, 0); return; }
      bool ok = (otaWrittenBytes == otaTotalBytes) && Update.end(true);
      otaActive = false;
      digitalWrite(LED_PIN, HIGH);
      if (ok) {
        sendPacket(mac, PKT_ACK, pkt.seq, nullptr, 0);
        delay(250);
        ESP.restart();
      } else {
        Update.abort();
        sendPacket(mac, PKT_NACK, otaExpectedSeq, nullptr, 0);
      }
      break;
    }

    case PKT_OTA_ABORT: {
      if (otaActive) { Update.abort(); otaActive = false; digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH); }
      sendPacket(mac, PKT_ACK, 0, nullptr, 0);
      break;
    }

    default:
      break;
  }
}

static void announceToHub() {
  if (WiFi.status() == WL_CONNECTED) {
    currentChannel = WiFi.channel();
    addPeerOnCurrentChannel(BCAST_MAC);
    sendPacket(BCAST_MAC, PKT_HELLO, currentChannel, FW_NAME, (uint16_t)strlen(FW_NAME));
    return;
  }
  currentChannel = (currentChannel % 13) + 1;
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(currentChannel, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  addPeerOnCurrentChannel(BCAST_MAC);
  sendPacket(BCAST_MAC, PKT_HELLO, currentChannel, FW_NAME, (uint16_t)strlen(FW_NAME));
}

// ---------------- Local Web Portal HTML ----------------

static String pageShell(const String& title, const String& bodyHtml) {
  String h = "<!DOCTYPE html><html><head><meta charset='utf-8'>"
             "<meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>" + htmlEsc(title) + "</title>"
             "<style>"
             "body{font-family:system-ui,-apple-system,sans-serif;max-width:600px;margin:16px auto;padding:0 14px;background:#0f172a;color:#e2e8f0;}"
             "nav{display:flex;flex-wrap:wrap;gap:10px;margin-bottom:14px;padding-bottom:10px;border-bottom:1px solid #334155;font-size:14px;}"
             "nav a{color:#38bdf8;text-decoration:none;font-weight:600;}"
             "h2{margin:6px 0 12px;font-size:20px;}"
             ".card{background:#1e293b;border:1px solid #334155;border-radius:10px;padding:14px;margin-bottom:12px;}"
             ".row{display:flex;justify-content:space-between;gap:10px;padding:4px 0;font-size:14px;border-bottom:1px solid #263348;}"
             ".row:last-child{border-bottom:none;}"
             "input[type=text],input[type=password],input[type=file],select{width:100%;box-sizing:border-box;padding:8px;margin:5px 0 10px;border-radius:6px;border:1px solid #475569;background:#0f172a;color:#f8fafc;}"
             "button,input[type=submit]{padding:9px 14px;border:none;border-radius:6px;background:#2563eb;color:#fff;font-weight:600;cursor:pointer;}"
             "button.sec{background:#475569;} button.ok{background:#059669;} button.err{background:#dc2626;}"
             "small{color:#94a3b8;display:block;margin-top:6px;line-height:1.4;}"
             "pre{background:#0b1220;border:1px solid #334155;border-radius:6px;padding:8px;font-size:12px;white-space:pre-wrap;margin:8px 0 0;}"
             "</style></head><body>"
             "<nav>"
             "<a href='/'>Home</a>"
             "<a href='/wifi'>WiFi Settings</a>"
             "<a href='/update'>Upload .bin (OTA)</a>"
             "<a href='/oled'>OLED Display</a>"
             "<a href='/firebase'>Firebase &amp; Presets</a>"
             "</nav>" + bodyHtml + "</body></html>";
  return h;
}

static bool ensureAuth() {
  if (!webAuthEnabled) return true;
  if (server.authenticate(webAuthUser.c_str(), webAuthPass.c_str())) return true;
  server.requestAuthentication(DIGEST_AUTH, "ESP32-C3 Super Mini");
  return false;
}

static void handleRoot() {
  if (!ensureAuth()) return;
  bool conn = (WiFi.status() == WL_CONNECTED);
  String ipStr = conn ? WiFi.localIP().toString() : "Offline";
  String urlStr = conn ? ("http://" + ipStr + "/") : "Not connected";
  String b = "<h2>" + htmlEsc(currentDeviceName) + "</h2>";
  b += "<div class='card'>";
  b += "<div class='row'><span>Website URL</span><b>" + (conn ? ("<a href='" + htmlEsc(urlStr) + "' style='color:#38bdf8;'>" + htmlEsc(urlStr) + "</a>") : String("Not connected")) + "</b></div>";
  b += "<div class='row'><span>Wi-Fi SSID</span><b>" + htmlEsc(conn ? WiFi.SSID() : "Disconnected") + "</b></div>";
  b += "<div class='row'><span>Signal / Channel</span><b>" + (conn ? (String(WiFi.RSSI()) + " dBm · Ch " + String(WiFi.channel())) : "—") + "</b></div>";
  b += "<div class='row'><span>MAC Address</span><b>" + WiFi.macAddress() + "</b></div>";
  b += "<div class='row'><span>Firmware</span><b>" FW_NAME "</b></div>";
  b += "<div class='row'><span>Power Preset</span><b>" + htmlEsc(currentPowerPreset) + "</b></div>";
  b += "<div class='row'><span>ESP-NOW Hub</span><b>" + String(hubLocked ? "Paired" : "Searching...") + "</b></div>";
  b += "<div class='row'><span>Firebase Sync</span><b>" + htmlEsc(lastFbResult) + "</b></div>";
  b += "</div>";

  b += "<div class='card'><b>Blue LED &amp; Multimeter Pin Test</b>"
       "<div style='display:flex;flex-wrap:wrap;gap:8px;margin-top:10px;'>"
       "<button id='ledBtn' class='" + String(ledUserOn ? "" : "sec") + "' onclick='cmd(\"led\")'>" +
         String(ledUserOn ? "Blue LED: ON (Tap OFF)" : "Blue LED: OFF (Tap ON)") + "</button>"
       "<button class='ok' onclick='cmd(\"pins-hi\")'>All Pins 3.3V (HIGH)</button>"
       "<button class='err' onclick='cmd(\"pins-lo\")'>All Pins 0V (LOW)</button>"
       "<button class='sec' onclick='cmd(\"fb-sync\")'>Sync URL to Firebase</button>"
       "</div>"
       "<small>Drives all 13 C3 Super Mini GPIOs (0–10, 20, 21) to ~3.3V for multimeter probing (black probe on GND). GPIO 8 is the active-LOW blue LED (~0V when ON, ~3.3V when OFF).</small>"
       "<pre id='out'>Ready.</pre></div>"
       "<script>"
       "let ledOn=" + String(ledUserOn ? "true" : "false") + ";"
       "async function cmd(a){"
       "  const ep = a==='led' ? (ledOn?'/api/led?on=0':'/api/led?on=1') : ('/api/'+a);"
       "  const r = await fetch(ep,{method:'POST'}); const t = await r.text();"
       "  document.getElementById('out').textContent = t;"
       "  if(t.includes('LED:ON')) ledOn=true; else if(t.includes('LED:OFF')) ledOn=false;"
       "  const btn=document.getElementById('ledBtn');"
       "  btn.textContent = ledOn ? 'Blue LED: ON (Tap OFF)' : 'Blue LED: OFF (Tap ON)';"
       "  btn.className = ledOn ? '' : 'sec';"
       "}"
       "</script>";
  b += "<div class='card'><b>Login &amp; Password</b>"
       "<div class='row'><span>Login Protection</span><b>" + String(webAuthEnabled ? ("Enabled (" + htmlEsc(webAuthUser) + ")") : "Disabled (No Password)") + "</b></div>"
       "<form method='POST' action='/auth/save'>"
       "<label style='display:flex;align-items:center;gap:8px;margin:8px 0 10px;font-size:14px;'>"
       "<input type='checkbox' name='enabled' value='1'" + String(webAuthEnabled ? " checked" : "") + "> Require Login Password"
       "</label>"
       "<label>Username</label>"
       "<input type='text' name='user' maxlength='48' value='" + htmlEsc(webAuthUser) + "' placeholder='Username'>"
       "<label>New Password</label>"
       "<input type='password' name='pass' maxlength='64' placeholder='Leave blank to keep current password'>"
       "<small style='display:block;margin-bottom:8px;'>Uncheck &quot;Require Login Password&quot; and save to open the C3 website without any login prompt.</small>"
       "<input type='submit' class='ok' value='Save Login Settings'>"
       "</form></div>";
  server.send(200, "text/html; charset=utf-8", pageShell("ESP32-C3 Super Mini", b));
}

static void handleAuthSave() {
  if (!ensureAuth()) return;
  webAuthEnabled = (server.arg("enabled") == "1");
  String u = server.arg("user");
  u.trim();
  if (u.length() > 0) webAuthUser = u.substring(0, 48);
  String p = server.arg("pass");
  if (p.length() > 0) webAuthPass = p.substring(0, 64);
  saveSettings();
  server.sendHeader("Location", "/");
  server.send(303);
}

static void handleWifiPage() {
  if (!ensureAuth()) return;
  String b = "<h2>Wi-Fi Settings</h2>";
  b += "<div class='card'><b>Saved Networks (" + String(wifiNetworks.size()) + ")</b>";
  if (wifiNetworks.empty()) {
    b += "<small>No networks saved yet.</small>";
  } else {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      const WifiEntry& e = wifiNetworks[i];
      b += "<div class='row'><span><b>" + htmlEsc(e.ssid) + "</b>" +
           ((uint32_t)e.staticIP ? (" <small style='display:inline;'>(" + e.staticIP.toString() + ")</small>") : "") +
           (e.ssid == preferredSsid ? " <small style='display:inline;color:#38bdf8;'>[Preferred]</small>" : "") +
           "</span>"
           "<form method='POST' action='/wifi/remove' style='margin:0;'>"
           "<input type='hidden' name='idx' value='" + String(i) + "'>"
           "<button class='err' style='padding:4px 8px;font-size:12px;' type='submit'>Remove</button></form></div>";
    }
  }
  b += "</div>";

  b += "<div class='card'><b>Open Wi-Fi Auto-Fallback</b>"
       "<div class='row'><span>Status</span><b>" + String(allowOpenWifi ? "Enabled (auto-joins strongest open AP)" : "Disabled (saved networks only)") + "</b></div>"
       "<form method='POST' action='/wifi/open'>"
       "<label style='display:flex;align-items:center;gap:8px;margin:8px 0 12px;font-size:14px;'>"
       "<input type='checkbox' name='allow' value='1'" + String(allowOpenWifi ? " checked" : "") + "> Connect to nearby open (no-password) Wi-Fi if no saved network is in range"
       "</label>"
       "<input type='submit' class='sec' value='Save Open Wi-Fi Setting'>"
       "</form></div>";

  b += "<div class='card'><b>Add / Update Wi-Fi Network</b>"
       "<form method='POST' action='/wifi/add'>"
       "<label>SSID</label><input type='text' name='ssid' required>"
       "<label>Password</label><input type='password' name='pass'>"
       "<label>Static IP (optional)</label><input type='text' name='ip' placeholder='Leave blank for DHCP'>"
       "<label>Gateway (optional)</label><input type='text' name='gw'>"
       "<label>Subnet (optional)</label><input type='text' name='sn' placeholder='255.255.255.0'>"
       "<label>DNS (optional)</label><input type='text' name='dns' placeholder='8.8.8.8'>"
       "<label><input type='checkbox' name='pref' value='1'> Set as Preferred Wi-Fi</label><br><br>"
       "<input type='submit' value='Save Network &amp; Reconnect'>"
       "</form></div>";
  server.send(200, "text/html; charset=utf-8", pageShell("C3 Wi-Fi Settings", b));
}

static void handleWifiAdd() {
  if (!ensureAuth()) return;
  String ssid = sanitizeTabField(server.arg("ssid")); ssid.trim();
  String pass = sanitizeTabField(server.arg("pass"));
  if (!ssid.length()) { server.send(400, "text/plain", "SSID required"); return; }
  WifiEntry e;
  e.ssid     = ssid;
  e.password = pass;
  e.staticIP = parseIpOrZero(server.arg("ip"));
  e.gateway  = parseIpOrZero(server.arg("gw"));
  e.subnet   = parseIpOrZero(server.arg("sn"));
  e.dns      = parseIpOrZero(server.arg("dns"));
  if ((uint32_t)e.staticIP != 0) {
    if ((uint32_t)e.gateway == 0) { server.send(400, "text/plain", "Gateway required when Static IP is set"); return; }
    if ((uint32_t)e.subnet == 0) e.subnet = IPAddress(255, 255, 255, 0);
  }

  bool replaced = false;
  for (size_t i = 0; i < wifiNetworks.size(); i++) {
    if (wifiNetworks[i].ssid == ssid) { wifiNetworks[i] = e; replaced = true; break; }
  }
  if (!replaced) {
    if ((int)wifiNetworks.size() >= MAX_WIFI_NETS) {
      server.send(400, "text/plain", "Saved Wi-Fi list full (max 20)");
      return;
    }
    wifiNetworks.push_back(e);
  }
  if (server.arg("pref") == "1") { preferredSsid = ssid; saveSettings(); }
  saveWifiNetworksToDisk();
  server.sendHeader("Location", "/wifi");
  server.send(303);
  delay(150);
  connectToSavedWifi();
  publishC3StatusToFirebase();
}

static void handleWifiOpenToggle() {
  if (!ensureAuth()) return;
  allowOpenWifi = (server.arg("allow") == "1");
  saveSettings();
  server.sendHeader("Location", "/wifi");
  server.send(303);
}

static void handleWifiRemove() {
  if (!ensureAuth()) return;
  String rawIdx = server.arg("idx"); rawIdx.trim();
  if (!server.hasArg("idx") || !rawIdx.length() || !isDigit(rawIdx[0])) { server.send(400, "text/plain", "Invalid index"); return; }
  int idx = rawIdx.toInt();
  if (idx >= 0 && idx < (int)wifiNetworks.size()) {
    if (wifiNetworks[idx].ssid == preferredSsid) { preferredSsid = ""; saveSettings(); }
    wifiNetworks.erase(wifiNetworks.begin() + idx);
    saveWifiNetworksToDisk();
  }
  server.sendHeader("Location", "/wifi");
  server.send(303);
}

static void handleUpdatePage() {
  if (!ensureAuth()) return;
  String b = "<h2>Direct Firmware Upload (No Hub Needed)</h2>";
  b += "<div class='card'><b>1. Upload compiled .bin file</b>"
       "<form id='uf'><input type='file' id='bf' accept='.bin' required>"
       "<input type='submit' value='Upload &amp; Flash C3'></form>"
       "<pre id='upOut'>Select a compiled ESP32-C3 .bin file.</pre>"
       "<small>Board: ESP32C3 Dev Module · Fits default 1.25 MB OTA slot (or Minimal SPIFFS 1.9 MB). Current: <b>" FW_NAME "</b>.</small>"
       "</div>";

  b += "<div class='card'><b>2. Flash directly from GitHub / HTTPS URL</b>"
       "<form id='urlf'><input type='text' id='uIn' placeholder='https://raw.githubusercontent.com/.../firmware/c3_latest.bin' required>"
       "<input type='submit' value='Download &amp; Flash'></form>"
       "<pre id='urlOut'>Ready.</pre></div>";

  b += "<script>"
       "document.getElementById('uf').onsubmit=e=>{"
       "  e.preventDefault(); const f=document.getElementById('bf').files[0]; if(!f)return;"
       "  const out=document.getElementById('upOut'); const xhr=new XMLHttpRequest();"
       "  xhr.open('POST','/update',true);"
       "  xhr.upload.onprogress=ev=>{if(ev.lengthComputable) out.textContent='Uploading '+Math.round(ev.loaded*100/ev.total)+'%...';};"
       "  xhr.onload=()=>{out.textContent=xhr.responseText || ('HTTP '+xhr.status);};"
       "  xhr.onerror=()=>{out.textContent='Upload failed (connection dropped).';};"
       "  const fd=new FormData(); fd.append('firmware',f,f.name); xhr.send(fd);"
       "};"
       "document.getElementById('urlf').onsubmit=async e=>{"
       "  e.preventDefault(); const out=document.getElementById('urlOut');"
       "  out.textContent='Downloading & flashing... (C3 will reboot on success)';"
       "  const r=await fetch('/update-url?url='+encodeURIComponent(document.getElementById('uIn').value.trim()),{method:'POST'});"
       "  out.textContent=await r.text();"
       "};"
       "</script>";
  server.send(200, "text/html; charset=utf-8", pageShell("C3 Direct OTA", b));
}

static void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    if (!ensureAuth()) { httpOtaFailed = true; httpOtaError = "Auth required"; return; }
    httpOtaFailed = false;
    httpOtaError = "";
    digitalWrite(LED_PIN, LOW);
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      httpOtaFailed = true;
      httpOtaError = Update.errorString();
    }
  } else if (up.status == UPLOAD_FILE_WRITE && !httpOtaFailed) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      httpOtaFailed = true;
      httpOtaError = Update.errorString();
      Update.abort();
    }
  } else if (up.status == UPLOAD_FILE_END && !httpOtaFailed) {
    if (!Update.end(true)) {
      httpOtaFailed = true;
      httpOtaError = Update.errorString();
    }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    httpOtaFailed = true;
    httpOtaError = "Upload aborted";
  }
}

static void handleUpdateFinish() {
  if (!ensureAuth()) return;
  digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
  if (httpOtaFailed) {
    server.send(500, "text/plain", "OTA failed: " + httpOtaError);
    return;
  }
  server.send(200, "text/plain", "OTA success! ESP32-C3 rebooting now...");
  delay(400);
  ESP.restart();
}

static void handleUpdateFromUrl() {
  if (!ensureAuth()) return;
  String url = server.arg("url"); url.trim();
  if (!url.startsWith("https://")) { server.send(400, "text/plain", "URL must start with https://"); return; }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);
  if (!http.begin(client, url)) { server.send(500, "text/plain", "HTTP begin failed"); return; }
  int code = http.GET();
  if (code != 200) { http.end(); server.send(500, "text/plain", "HTTP " + String(code)); return; }
  int len = http.getSize();
  if (!Update.begin(len > 0 ? (size_t)len : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
    String err = Update.errorString();
    http.end();
    server.send(500, "text/plain", "Update.begin failed: " + err);
    return;
  }
  WiFiClient* st = http.getStreamPtr();
  size_t written = Update.writeStream(*st);
  bool ok = (len <= 0 || (int)written == len) && Update.end(true);
  String err = ok ? "" : String(Update.errorString());
  http.end();
  if (!ok) { Update.abort(); server.send(500, "text/plain", "Flash failed: " + err); return; }
  server.send(200, "text/plain", "Flashed " + String(written) + " bytes! Rebooting...");
  delay(400);
  ESP.restart();
}

static void handleFirebasePage() {
  if (!ensureAuth()) return;
  String b = "<h2>Firebase &amp; Device Presets</h2>";
  b += "<div class='card'><form method='POST' action='/firebase'>"
       "<label>Device Name</label><input type='text' name='name' value='" + htmlEsc(currentDeviceName) + "'>"
       "<label>Firebase RTDB Host</label><input type='text' name='host' value='" + htmlEsc(currentFirebaseHost) + "' placeholder='your-db.firebaseio.com'>"
       "<label>Firebase Auth Token (" + String(currentFirebaseAuth.length() ? "saved — leave blank to keep" : "optional") + ")</label><input type='password' name='auth' placeholder='Enter new token or leave blank'>"
              "<label>GitHub Repo (Auto-OTA)</label><input type='text' name='ghRepo' value='" + htmlEsc(currentGhRepo) + "' placeholder='owner/repo'>"
       "<label>GitHub Branch</label><input type='text' name='ghBranch' value='" + htmlEsc(currentGhBranch) + "' placeholder='main'>"
       "<label>Power Preset</label><select name='pwr'>"
       "<option value='normal'" + String(currentPowerPreset == "normal" ? " selected" : "") + ">Normal (160 MHz, fastest web UI)</option>"
       "<option value='low'" + String(currentPowerPreset == "low" ? " selected" : "") + ">Low Power (80 MHz, Wi-Fi modem sleep)</option>"
       "</select>"
       "<input type='submit' value='Save &amp; Publish to Firebase'>"
       "</form><small>Status: " + htmlEsc(lastFbResult) + "</small></div>";
  server.send(200, "text/html; charset=utf-8", pageShell("C3 Firebase & Presets", b));
}

static void handleFirebaseSave() {
  if (!ensureAuth()) return;
  String n = server.arg("name"); n.trim();
  if (n.length()) currentDeviceName = n;
  currentFirebaseHost = cleanHost(server.arg("host"));
  String newAuth = server.arg("auth"); newAuth.trim();
  if (newAuth.length()) currentFirebaseAuth = newAuth;
  String gr = server.arg("ghRepo"); gr.trim(); if (gr.length()) currentGhRepo = gr;
  String gb = server.arg("ghBranch"); gb.trim(); if (gb.length()) currentGhBranch = gb;
  applyPowerPreset(server.arg("pwr"));
  saveSettings();
  publishC3StatusToFirebase();
  server.sendHeader("Location", "/firebase");
  server.send(303);
}



static int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

static const char OLED_MEDIA_HTML[] PROGMEM = R"rawliteral(
<div class='card'><b>Picture &amp; Video to OLED (<span id='oledResLbl'>128&times;64</span> B&amp;W)</b>
<small style='display:block;margin:4px 0 8px;'>Preview is rendered bit-for-bit from the exact 1-bit OLED buffer at integer pixel scale so every pixel matches your physical display 1:1.</small>
<input type='file' id='mediaFile' accept='image/*,video/*' style='width:100%;margin:4px 0 8px;'>
<div style='display:flex;justify-content:space-between;align-items:center;margin-bottom:6px;font-size:12px;'>
  <span id='oledScaleInfo'>Exact 2&times; integer scale (256&times;128 px)</span>
  <div style='display:flex;gap:6px;'>
    <button type='button' id='btnScale1' class='sec' style='padding:3px 8px;font-size:12px;'>1&times; (1:1 px)</button>
    <button type='button' id='btnScale2' class='ok' style='padding:3px 8px;font-size:12px;'>2&times; (Exact)</button>
  </div>
</div>
<div style='background:#000;border:2px solid #334155;border-radius:8px;padding:8px;display:flex;justify-content:center;overflow-x:auto;margin-bottom:10px;'>
  <canvas id='oledPrev' width='128' height='64' style='width:256px;height:128px;image-rendering:pixelated;image-rendering:crisp-edges;background:#000;flex-shrink:0;'></canvas>
</div>
<div style='display:grid;grid-template-columns:1fr 1fr;gap:8px;'>
  <div><label>Fit Mode</label>
    <select id='mFit'>
      <option value='contain' selected>Contain (Fit inside)</option>
      <option value='cover'>Cover (Fill &amp; crop)</option>
      <option value='stretch'>Stretch (Fill screen)</option>
    </select>
  </div>
  <div><label>B&amp;W Conversion</label>
    <select id='mDither'>
      <option value='otsu' selected>Solid B&amp;W (Auto)</option>
      <option value='thresh'>Solid B&amp;W (Manual)</option>
      <option value='fs'>Floyd-Steinberg (Photos)</option>
    </select>
  </div>
</div>
<label><span id='mThrTitle'>Threshold / Offset</span>: <b id='mThrVal'>128</b></label>
<input type='range' id='mThr' min='10' max='245' value='128' style='width:100%;margin:4px 0 8px;'>
<div style='display:flex;gap:14px;flex-wrap:wrap;align-items:center;margin-bottom:10px;font-size:14px;'>
  <label style='margin:0;'><input type='checkbox' id='mCrisp'> Crisp Pixels (Pixel Art)</label>
  <label style='margin:0;'><input type='checkbox' id='mInv'> Invert B&amp;W</label>
  <label id='vidLoopWrap' style='margin:0;display:none;'><input type='checkbox' id='mLoop' checked> Loop Video</label>
  <label id='vidSoundWrap' style='margin:0;display:none;'><input type='checkbox' id='mSound' checked> Play Sound</label>
  <label id='vidFpsWrap' style='margin:0;display:none;'>FPS:
    <select id='mFps' style='width:auto;display:inline;padding:3px 6px;'>
      <option value='5'>5</option>
      <option value='8'>8</option>
      <option value='10' selected>10</option>
      <option value='15'>15</option>
    </select>
  </label>
</div>
<div style='display:flex;gap:8px;flex-wrap:wrap;'>
  <button type='button' id='btnSendImg' class='ok' disabled>Send Image to OLED</button>
  <button type='button' id='btnPlayVid' class='ok' style='display:none;'>Stream Video to OLED</button>
  <button type='button' id='btnStopVid' class='sec' style='display:none;'>Stop Video</button>
</div>
<video id='mVid' playsinline style='display:none;'></video>
<pre id='mediaOut'>Loading OLED dimensions...</pre>
</div>
<script>
(function(){
  let OLED_W=128, OLED_H=64, prevScale=2;
  const fileEl=document.getElementById('mediaFile');
  const prev=document.getElementById('oledPrev');
  const pctx=prev.getContext('2d');
  const work=document.createElement('canvas');
  work.width=OLED_W;work.height=OLED_H;
  const wctx=work.getContext('2d',{willReadFrequently:true});
  const vid=document.getElementById('mVid');
  const out=document.getElementById('mediaOut');
  const btnImg=document.getElementById('btnSendImg');
  const btnPlay=document.getElementById('btnPlayVid');
  const btnStop=document.getElementById('btnStopVid');
  const fitEl=document.getElementById('mFit');
  const dithEl=document.getElementById('mDither');
  const thrEl=document.getElementById('mThr');
  const crispEl=document.getElementById('mCrisp');
  const invEl=document.getElementById('mInv');
  const loopEl=document.getElementById('mLoop');
  const soundEl=document.getElementById('mSound');
  const fpsEl=document.getElementById('mFps');
  let curImg=null, isVid=false, streaming=false, objUrl=null, lastHex='', sentFrames=0, fpsStart=0;

  function applyCanvasScale(sc){
    prevScale=sc;
    prev.width=OLED_W; prev.height=OLED_H;
    work.width=OLED_W; work.height=OLED_H;
    prev.style.width=(OLED_W*sc)+'px';
    prev.style.height=(OLED_H*sc)+'px';
    document.getElementById('oledResLbl').innerHTML=OLED_W+'&times;'+OLED_H;
    document.getElementById('oledScaleInfo').innerHTML='Exact '+sc+'&times; integer scale ('+(OLED_W*sc)+'&times;'+(OLED_H*sc)+' px)';
    document.getElementById('btnScale1').className=(sc===1?'ok':'sec');
    document.getElementById('btnScale2').className=(sc===2?'ok':'sec');
  }
  document.getElementById('btnScale1').onclick=function(){applyCanvasScale(1);refreshPreview();};
  document.getElementById('btnScale2').onclick=function(){applyCanvasScale(2);refreshPreview();};

  fetch('/api/oled/info').then(r=>r.ok?r.json():null).then(info=>{
    if(info && info.width && info.height){
      OLED_W=info.width; OLED_H=info.height;
    }
    applyCanvasScale(2);
    out.textContent='OLED ready ('+OLED_W+'x'+OLED_H+'). Attach an image or video to preview.';
  }).catch(()=>{
    applyCanvasScale(2);
    out.textContent='Attach an image or video to preview.';
  });

  function computeOtsuThreshold(gray){
    const hist=new Int32Array(256);
    const total=gray.length;
    for(let i=0;i<total;i++){
      const v=Math.max(0,Math.min(255,Math.round(gray[i])));
      hist[v]++;
    }
    let sum=0;
    for(let i=0;i<256;i++) sum+=i*hist[i];
    let sumB=0, wB=0, maxVar=-1, best=128;
    for(let t=0;t<256;t++){
      wB+=hist[t];
      if(wB===0) continue;
      const wF=total-wB;
      if(wF===0) break;
      sumB+=t*hist[t];
      const mB=sumB/wB;
      const mF=(sum-sumB)/wF;
      const diff=mB-mF;
      const v=wB*wF*diff*diff;
      if(v>maxVar){maxVar=v;best=t;}
    }
    return best;
  }

  function drawSourceToWork(src,sw,sh){
    wctx.imageSmoothingEnabled=!crispEl.checked;
    wctx.fillStyle='#000';
    wctx.fillRect(0,0,OLED_W,OLED_H);
    const mode=fitEl.value;
    let dx=0,dy=0,dw=OLED_W,dh=OLED_H;
    if(mode==='contain'){
      const s=Math.min(OLED_W/sw,OLED_H/sh);
      dw=Math.round(sw*s);dh=Math.round(sh*s);
      dx=Math.floor((OLED_W-dw)/2);dy=Math.floor((OLED_H-dh)/2);
    }else if(mode==='cover'){
      const s=Math.max(OLED_W/sw,OLED_H/sh);
      dw=Math.round(sw*s);dh=Math.round(sh*s);
      dx=Math.floor((OLED_W-dw)/2);dy=Math.floor((OLED_H-dh)/2);
    }
    wctx.drawImage(src,dx,dy,dw,dh);
  }

  function convertWorkToOled(){
    const N=OLED_W*OLED_H;
    const img=wctx.getImageData(0,0,OLED_W,OLED_H);
    const d=img.data;
    const gray=new Float32Array(N);
    const sliderVal=parseInt(thrEl.value,10);
    const inv=invEl.checked;
    const mode=dithEl.value;
    for(let i=0;i<N;i++){
      const o=i*4;
      gray[i]=0.299*d[o]+0.587*d[o+1]+0.114*d[o+2];
    }
    const buf=new Uint8Array((OLED_W*OLED_H)>>3);
    if(mode==='fs'){
      // Brightness offset (-118..+117) + deadzone clamping so solid dark/light areas never dither
      const bias=sliderVal-128;
      for(let i=0;i<N;i++){
        let v=gray[i]+bias;
        if(v<=16) v=0;
        else if(v>=239) v=255;
        gray[i]=v;
      }
      for(let y=0;y<OLED_H;y++){
        for(let x=0;x<OLED_W;x++){
          const idx=y*OLED_W+x;
          const old=gray[idx];
          let on=old>=128;
          const err=old-(on?255:0);
          if(x+1<OLED_W) gray[idx+1]+=err*7/16;
          if(y+1<OLED_H){
            if(x>0) gray[idx+OLED_W-1]+=err*3/16;
            gray[idx+OLED_W]+=err*5/16;
            if(x+1<OLED_W) gray[idx+OLED_W+1]+=err*1/16;
          }
          if(inv) on=!on;
          if(on) buf[x+(y>>3)*OLED_W]|=(1<<(y&7));
        }
      }
    }else{
      const thr=(mode==='otsu')
        ? Math.max(1,Math.min(254,computeOtsuThreshold(gray)+(sliderVal-128)))
        : sliderVal;
      for(let y=0;y<OLED_H;y++){
        for(let x=0;x<OLED_W;x++){
          let on=gray[y*OLED_W+x]>=thr;
          if(inv) on=!on;
          if(on) buf[x+(y>>3)*OLED_W]|=(1<<(y&7));
        }
      }
    }

    // Render preview canvas BIT-FOR-BIT directly from buf[] so it is a guaranteed 1:1 OLED replica
    const pImg=pctx.createImageData(OLED_W,OLED_H);
    const pd=pImg.data;
    for(let y=0;y<OLED_H;y++){
      const pageOff=(y>>3)*OLED_W;
      const bitMask=1<<(y&7);
      for(let x=0;x<OLED_W;x++){
        const on=(buf[pageOff+x]&bitMask)!==0;
        const po=(y*OLED_W+x)*4;
        if(on){pd[po]=56;pd[po+1]=189;pd[po+2]=248;pd[po+3]=255;}
        else{pd[po]=0;pd[po+1]=0;pd[po+2]=0;pd[po+3]=255;}
      }
    }
    pctx.putImageData(pImg,0,0);

    let hex='';
    for(let i=0;i<buf.length;i++) hex+=buf[i].toString(16).padStart(2,'0');
    lastHex=hex;
    return hex;
  }

  function refreshPreview(){
    const mode=dithEl.value;
    document.getElementById('mThrTitle').textContent=(mode==='thresh'?'Threshold':'Brightness Offset');
    document.getElementById('mThrVal').textContent=(mode==='thresh'?thrEl.value:((parseInt(thrEl.value,10)-128)>=0?'+':'')+(parseInt(thrEl.value,10)-128));
    if(curImg && !isVid){
      drawSourceToWork(curImg,curImg.naturalWidth||curImg.width,curImg.naturalHeight||curImg.height);
      convertWorkToOled();
    }else if(isVid && vid.readyState>=2){
      drawSourceToWork(vid,vid.videoWidth||OLED_W,vid.videoHeight||OLED_H);
      convertWorkToOled();
    }
  }

  let activeFramePromise=null;
  let streamSid=0;
  function newStreamSid(){ return (Math.floor(Math.random()*0x7FFFFFFE)+1); }
  async function pushFrame(hex, claim){
    const url='/api/oled/frame?sid='+encodeURIComponent(String(streamSid))+(claim?'&claim=1':'');
    const p=fetch(url,{method:'POST',headers:{'Content-Type':'text/plain'},body:hex}).then(r=>{
      if(r.status===409){ const e=new Error('TAKEOVER'); e.takeover=true; throw e; }
      if(!r.ok) throw new Error('HTTP '+r.status);
      return r;
    });
    activeFramePromise=p;
    try{return await p;}finally{if(activeFramePromise===p) activeFramePromise=null;}
  }

  async function streamLoop(){
    let firstFrame=true;
    while(streaming){
      const t0=performance.now();
      if(vid.ended){
        if(loopEl.checked){vid.currentTime=0;await vid.play().catch(()=>{});}
        else{stopVideo();break;}
      }
      if(vid.readyState>=2){
        drawSourceToWork(vid,vid.videoWidth||OLED_W,vid.videoHeight||OLED_H);
        const hex=convertWorkToOled();
        if(!streaming) break;
        try{
          await pushFrame(hex, firstFrame);
          firstFrame=false;
          sentFrames++;
          const elapsed=(performance.now()-fpsStart)/1000;
          const afps=elapsed>0.2?(sentFrames/elapsed).toFixed(1):'...';
          out.textContent='Streaming video to OLED... ('+sentFrames+' frames · '+afps+' FPS)';
        }catch(err){
          stopVideo();
          out.textContent=err.takeover
            ? 'Stopped: another user or Text mode took over the OLED.'
            : ('Stream error: '+err.message);
          break;
        }
      }
      const targetMs=1000/parseInt(fpsEl.value,10);
      const wait=Math.max(0,targetMs-(performance.now()-t0));
      if(wait>1) await new Promise(res=>setTimeout(res,wait));
    }
  }

  function stopVideo(){
    streaming=false;
    try{vid.pause();}catch(e){}
    btnPlay.disabled=false;
    btnStop.disabled=true;
    if(isVid && sentFrames>0) out.textContent='Video paused ('+sentFrames+' frames sent).';
    return activeFramePromise ? activeFramePromise.catch(()=>{}) : Promise.resolve();
  }
  window.stopOledVideoStream=stopVideo;

  fileEl.onchange=function(){
    stopVideo();
    const f=fileEl.files&&fileEl.files[0];
    if(!f) return;
    if(objUrl){URL.revokeObjectURL(objUrl);objUrl=null;}
    objUrl=URL.createObjectURL(f);
    if(f.type.startsWith('video/')){
      isVid=true;curImg=null;
      btnImg.style.display='none';
      btnPlay.style.display='inline-block';btnPlay.disabled=false;
      btnStop.style.display='inline-block';btnStop.disabled=true;
      document.getElementById('vidLoopWrap').style.display='inline';
      document.getElementById('vidSoundWrap').style.display='inline';
      vid.muted=!soundEl.checked;
      document.getElementById('vidFpsWrap').style.display='inline';
      vid.src=objUrl;
      vid.loop=loopEl.checked;
      vid.onloadeddata=function(){
        refreshPreview();
        out.textContent='Video ready ('+vid.videoWidth+'x'+vid.videoHeight+' -> '+OLED_W+'x'+OLED_H+' B&W). Click Stream Video to OLED.';
      };
    }else{
      isVid=false;
      btnImg.style.display='inline-block';btnImg.disabled=false;
      btnPlay.style.display='none';btnStop.style.display='none';
      document.getElementById('vidLoopWrap').style.display='none';
      document.getElementById('vidSoundWrap').style.display='none';
      document.getElementById('vidFpsWrap').style.display='none';
      const im=new Image();
      im.onload=function(){
        curImg=im;
        refreshPreview();
        out.textContent='Image ready ('+im.naturalWidth+'x'+im.naturalHeight+' -> '+OLED_W+'x'+OLED_H+' B&W). Click Send Image to OLED.';
      };
      im.src=objUrl;
    }
  };

  [fitEl,dithEl,thrEl,crispEl,invEl].forEach(el=>el.addEventListener('input',refreshPreview));
  loopEl.addEventListener('change',()=>{vid.loop=loopEl.checked;});
  soundEl.addEventListener('change',()=>{vid.muted=!soundEl.checked;});

  btnImg.onclick=async function(){
    if(!lastHex) return;
    streamSid=newStreamSid();
    out.textContent='Sending '+OLED_W+'x'+OLED_H+' frame to OLED...';
    try{
      await pushFrame(lastHex, true);
      out.textContent='Image displayed on OLED!';
    }catch(err){
      out.textContent='Send failed: '+err.message;
    }
  };

  btnPlay.onclick=async function(){
    if(!isVid || streaming) return;
    streamSid=newStreamSid();
    streaming=true;sentFrames=0;fpsStart=performance.now();
    btnPlay.disabled=true;btnStop.disabled=false;
    vid.loop=loopEl.checked;
    vid.muted=!soundEl.checked;
    try{await vid.play();}catch(e){}
    streamLoop();
  };

  btnStop.onclick=stopVideo;
})();
</script>
)rawliteral";

static void handleOledInfoApi() {
  if (!ensureAuth()) return;
  String j = "{\"width\":128,\"height\":64,\"pages\":8,\"present\":" + String(oledPresent ? "true" : "false") +
             ",\"addr\":\"0x" + String(oledAddr, HEX) + "\"}";
  server.send(200, "application/json", j);
}

static void handleOledFrameApi() {
  if (!ensureAuth()) return;
  uint32_t sid = server.hasArg("sid") ? (uint32_t)strtoul(server.arg("sid").c_str(), nullptr, 10) : 0;
  bool claim = (server.arg("claim") == "1");
  if (claim && sid != 0) {
    oledStreamToken = sid;
  } else if (oledStreamToken != 0 && sid != oledStreamToken) {
    server.send(409, "text/plain", "OLED stream taken over by another user");
    return;
  }
  String hex = server.arg("plain");
  hex.trim();
  if (hex.length() != 2048) {
    server.send(400, "text/plain", "Expected 2048 hex chars (1024-byte 128x64 frame)");
    return;
  }
  for (int i = 0; i < 1024; i++) {
    int hi = hexNibble(hex[i * 2]);
    int lo = hexNibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) {
      server.send(400, "text/plain", "Invalid hex frame data");
      return;
    }
    oledBuf[i] = (uint8_t)((hi << 4) | lo);
  }
  if (!oledPresent) initOledDisplay();
  if (oledPresent) {
    oledPowerOn = true;
    oledSendCmd(0xAF);         // Display ON
    oledSendCmd(0xA6);         // Normal polarity: bit 1 = LIT, bit 0 = BLACK (matches browser 1:1)
    oledSendCmd(0x81);
    oledSendCmd(oledContrast);
  }
  oledMediaMode = 1;
  oledFlush();
  server.send(200, "text/plain", oledPresent ? "OK" : "No SSD1306 detected");
}

static void handleOledPage() {
  if (!ensureAuth()) return;
  String stBadge = oledPresent
    ? ("Connected (0x" + String(oledAddr, HEX) + " · SDA=GPIO" + String(oledSdaPin) + ", SCL=GPIO" + String(oledSclPin) + ")")
    : ("Not detected (SDA=GPIO" + String(oledSdaPin) + ", SCL=GPIO" + String(oledSclPin) + ")");
  String b = "<h2>0.96&quot; SSD1306 OLED Display</h2>";
  b += "<div class='card'>"
       "<div class='row'><span>OLED Status</span><b>" + htmlEsc(stBadge) + "</b></div>"
       "<div class='row'><span>Current Text Size</span><b id='szLbl'>" + String(oledTextSize) + "x (" + String(oledTextSize * 8) + "px)</b></div>"
       "<div class='row'><span>Mode</span><b>" + String(oledScrollMode ? "Scroll Right &rarr; Left" : "Static Centered") + "</b></div>"
       "</div>";

  b += "<div class='card'><b>Display Text &amp; Marquee Controls</b>"
       "<form id='oledForm' method='POST' action='/api/oled'>"
       "<label>Words to show on OLED</label>"
       "<input type='text' id='oledTxt' name='text' maxlength='160' value='" + htmlEsc(oledText) + "' placeholder='Type any words to scroll right-to-left...'>"
       "<label>Text Size: <b id='szVal'>" + String(oledTextSize) + "x (" + String(oledTextSize * 8) + "px)</b></label>"
       "<input type='range' id='oledSz' name='size' min='1' max='6' value='" + String(oledTextSize) + "' style='width:100%;margin:6px 0 12px;' oninput=\"var v=this.value;document.getElementById('szVal').textContent=v+'x ('+(v*8)+'px)';document.getElementById('szLbl').textContent=v+'x ('+(v*8)+'px)';\">"
       "<label>Display Mode</label>"
       "<select id='oledMode' name='mode'>"
       "<option value='scroll'" + String(oledScrollMode ? " selected" : "") + ">Scroll Right &rarr; Left (Marquee)</option>"
       "<option value='static'" + String(!oledScrollMode ? " selected" : "") + ">Static Centered</option>"
       "</select>"
       "<label>Scroll Speed</label>"
       "<select id='oledSpd' name='speed'>"
       "<option value='1'" + String(oledSpeedPreset == 1 ? " selected" : "") + ">Slow</option>"
       "<option value='2'" + String(oledSpeedPreset == 2 ? " selected" : "") + ">Normal</option>"
       "<option value='3'" + String(oledSpeedPreset == 3 ? " selected" : "") + ">Fast</option>"
       "<option value='4'" + String(oledSpeedPreset == 4 ? " selected" : "") + ">Turbo</option>"
       "</select>"
       "<label>Brightness: <b id='brVal'>" + String(oledContrast) + "</b></label>"
       "<input type='range' id='oledBr' name='brightness' min='10' max='255' value='" + String(oledContrast) + "' style='width:100%;margin:6px 0 12px;' oninput=\"document.getElementById('brVal').textContent=this.value;\">"
       "<label style='display:flex;gap:14px;margin:8px 0 12px;font-size:14px;'>"
       "<span><input type='checkbox' id='oledPwr' name='power' value='1'" + String(oledPowerOn ? " checked" : "") + "> Display ON</span>"
       "<span><input type='checkbox' id='oledInv' name='invert' value='1'" + String(oledInvert ? " checked" : "") + "> Invert Colors</span>"
       "</label>"
       "<div style='display:flex;gap:8px;flex-wrap:wrap;'>"
       "<button type='submit' class='ok'>Show on OLED</button>"
       "<button type='button' class='sec' onclick=\"clearOled()\">Clear Screen</button>"
       "</div>"
       "</form><pre id='oledOut'>Ready.</pre></div>";

  b += FPSTR(OLED_MEDIA_HTML);
  b += "<div class='card'><b>I2C Wiring (4-Pin SSD1306)</b>"
       "<form method='POST' action='/oled/pins'>"
       "<small>Wire VCC&rarr;3.3V, GND&rarr;GND, SDA&rarr;GPIO" + String(oledSdaPin) + ", SCL&rarr;GPIO" + String(oledSclPin) + ". Change pins below if you wired differently:</small>"
       "<div style='display:flex;gap:8px;margin-top:6px;'>"
       "<input type='text' name='sda' value='" + String(oledSdaPin) + "' placeholder='SDA GPIO (default 6)'>"
       "<input type='text' name='scl' value='" + String(oledSclPin) + "' placeholder='SCL GPIO (default 7)'>"
       "</div>"
       "<input type='submit' class='sec' value='Save Pins &amp; Rescan I2C'>"
       "</form></div>";

  b += "<script>"
       "async function sendOled(params){if(window.stopOledVideoStream)await window.stopOledVideoStream();"
       "  const out=document.getElementById('oledOut');"
       "  out.textContent='Updating OLED...';"
       "  const r=await fetch('/api/oled',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:params});"
       "  out.textContent=await r.text();"
       "}"
       "document.getElementById('oledForm').onsubmit=function(e){"
       "  e.preventDefault();"
       "  const p=new URLSearchParams();"
       "  p.set('text',document.getElementById('oledTxt').value);"
       "  p.set('size',document.getElementById('oledSz').value);"
       "  p.set('mode',document.getElementById('oledMode').value);"
       "  p.set('speed',document.getElementById('oledSpd').value);"
       "  p.set('brightness',document.getElementById('oledBr').value);"
       "  p.set('power',document.getElementById('oledPwr').checked?'1':'0');"
       "  p.set('invert',document.getElementById('oledInv').checked?'1':'0');"
       "  sendOled(p.toString());"
       "};"
       "function clearOled(){document.getElementById('oledTxt').value='';document.getElementById('oledForm').dispatchEvent(new Event('submit'));}"
       "</script>";

  server.send(200, "text/html; charset=utf-8", pageShell("C3 OLED Display", b));
}

static void handleOledApi() {
  if (!ensureAuth()) return;
  if (server.hasArg("text"))       oledText = server.arg("text").substring(0, 160);
  if (server.hasArg("size"))       oledTextSize = (uint8_t)constrain(server.arg("size").toInt(), 1, 6);
  if (server.hasArg("mode"))       oledScrollMode = (server.arg("mode") != "static");
  if (server.hasArg("speed"))      oledSpeedPreset = (uint8_t)constrain(server.arg("speed").toInt(), 1, 4);
  if (server.hasArg("brightness")) oledContrast = (uint8_t)constrain(server.arg("brightness").toInt(), 10, 255);
  if (server.hasArg("power"))      oledPowerOn = (server.arg("power") == "1");
  if (server.hasArg("invert"))     oledInvert = (server.arg("invert") == "1");
  saveSettings();
  if (!oledPresent) initOledDisplay();
  oledMediaMode = 0;
  oledStreamToken = (oledStreamToken + 1u) | 1u; // Kick any active remote video streamer cleanly
  lastOledFrameMs = 0;
  oledApplyDisplayFlags();
  oledScrollX = 128;
  oledRenderFrame();
  String msg = oledPresent
    ? ("Updated OLED: \"" + oledText + "\" | Size " + String(oledTextSize) + "x | " + String(oledScrollMode ? "Scroll R->L" : "Static"))
    : ("Saved settings, but no SSD1306 detected on SDA=GPIO" + String(oledSdaPin) + " SCL=GPIO" + String(oledSclPin));
  server.send(200, "text/plain", msg);
}

static void handleOledPinsSave() {
  if (!ensureAuth()) return;
  int sda = server.arg("sda").toInt();
  int scl = server.arg("scl").toInt();
  if (sda >= 0 && sda <= 21 && scl >= 0 && scl <= 21 && sda != scl) {
    oledSdaPin = (uint8_t)sda;
    oledSclPin = (uint8_t)scl;
    saveSettings();
    initOledDisplay();
  }
  server.sendHeader("Location", "/oled");
  server.send(303);
}

static void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/auth/save", HTTP_POST, handleAuthSave);
  server.on("/wifi", HTTP_GET, handleWifiPage);
  server.on("/wifi/open", HTTP_POST, handleWifiOpenToggle);
  server.on("/wifi/add", HTTP_POST, handleWifiAdd);
  server.on("/wifi/remove", HTTP_POST, handleWifiRemove);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateFinish, handleUpdateUpload);
  server.on("/update-url", HTTP_POST, handleUpdateFromUrl);
  server.on("/firebase", HTTP_GET, handleFirebasePage);
  server.on("/firebase", HTTP_POST, handleFirebaseSave);
  server.on("/oled", HTTP_GET, handleOledPage);
  server.on("/api/oled", HTTP_POST, handleOledApi);
  server.on("/api/oled/info", HTTP_GET, handleOledInfoApi);
  server.on("/api/oled/frame", HTTP_POST, handleOledFrameApi);
  server.on("/oled/pins", HTTP_POST, handleOledPinsSave);
  server.on("/api/led", HTTP_POST, []() {
    if (!ensureAuth()) return;
    bool on = (server.arg("on") == "1");
    applyBlueLed(on);
    server.send(200, "text/plain", String(on ? "LED:ON" : "LED:OFF") + " | PINS:" + String(pinTestHigh ? "3.3V" : "0V"));
  });
  server.on("/api/pins-hi", HTTP_POST, []() {
    if (!ensureAuth()) return;
    applyAllPinsTest(true);
    server.send(200, "text/plain", "PINS:3.3V (GPIO 0-8,10 HIGH; GPIO 9,20,21 INPUT_PULLUP) | LED:OFF");
  });
  server.on("/api/pins-lo", HTTP_POST, []() {
    if (!ensureAuth()) return;
    applyAllPinsTest(false);
    server.send(200, "text/plain", "PINS:0V (GPIO 0-7,10 LOW; GPIO 9,20,21 INPUT) | LED:" + String(ledUserOn ? "ON" : "OFF"));
  });
  server.on("/api/fb-sync", HTTP_POST, []() {
    if (!ensureAuth()) return;
    bool ok = publishC3StatusToFirebase();
    server.send(ok ? 200 : 500, "text/plain", lastFbResult);
  });
  server.begin();
}

// ---------------- setup() & loop() ----------------

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  delay(250);

  loadSettings();
  loadWifiNetworksFromDisk();

  Serial.println("\n=== ESP32-C3 Super Mini (v" FW_NAME ") ===");
  Serial.println("MAC: " + WiFi.macAddress());

  WiFi.mode(WIFI_STA);
  if (connectToSavedWifi()) {
    Serial.println("[WiFi] Connected: " + WiFi.SSID() + " -> http://" + WiFi.localIP().toString() + "/");
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    ntpStarted = true;
    publishC3StatusToFirebase();
  } else {
    Serial.println("[WiFi] Not connected yet; will retry in background.");
  }

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(onEspNowRecv);
    announceToHub();
  }

  initOledDisplay();
  setupWebServer();
}

void loop() {
  server.handleClient();

  if (rxReady) {
    EspNowPacket localPkt;
    uint8_t localMac[6];
    portENTER_CRITICAL(&c3RxMux);
    memcpy(&localPkt, &rxPkt, sizeof(EspNowPacket));
    memcpy(localMac, rxMac, 6);
    rxReady = false;
    portEXIT_CRITICAL(&c3RxMux);
    handleIncomingPacket(localMac, &localPkt);
  }

  unsigned long now = millis();
  if (!otaActive) serviceOled(now);

  if (otaActive && (now - otaLastActivityMs > OTA_TIMEOUT_MS)) {
    Update.abort();
    otaActive = false;
    digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
  }

  // Keep Wi-Fi connected & publish /c3Status.json heartbeat every 60s
  if (!otaActive) {
    if (WiFi.status() == WL_CONNECTED) {
      if (!ntpStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); ntpStarted = true; }
      if (lastFbPublishMs == 0 || (now - lastFbPublishMs >= 60000UL)) {
        lastFbPublishMs = now;
        publishC3StatusToFirebase();
      }
      if (now - lastCmdPollMs >= 15000UL) {
        lastCmdPollMs = now;
        pollC3FirebaseCommand();
      }
      if ((!bootGhChecked && now >= 15000UL) || (now - lastGhCheckMs >= 120000UL)) {
        bootGhChecked = true;
        lastGhCheckMs = now;
        checkGithubForC3Update(false);
        publishC3StatusToFirebase();
      }
    } else if (now - lastWifiRetryMs >= 30000UL) {
      lastWifiRetryMs = now;
      if (connectToSavedWifi()) {
        publishC3StatusToFirebase();
      }
    }
  }

  // ESP-NOW Hub pairing / keepalive
  if (!otaActive) {
    if (!hubLocked) {
      if (now - lastSweepMs >= 1500UL) {
        lastSweepMs = now;
        announceToHub();
      }
    } else {
      if (now - lastSweepMs >= 20000UL) {
        lastSweepMs = now;
        currentChannel = (WiFi.status() == WL_CONNECTED) ? WiFi.channel() : currentChannel;
        sendPacket(hubMac, PKT_HELLO, currentChannel, FW_NAME, (uint16_t)strlen(FW_NAME));
      }
      if (lastHubHeardMs > 0 && (now - lastHubHeardMs > 90000UL)) {
        hubLocked = false;
      }
    }
  }
}

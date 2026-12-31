/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <esp_system.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include <DHT.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <Update.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>
#include <sys/time.h>
#include <string.h>
#include <vector>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "secrets.h"

Preferences syncCodePrefs;

// Guards currentSyncCode/currentFirebaseHost/currentFirebaseAuth against a
// real cross-core race: sendLedgerEvents() (ledgerUploadTask, core 0) reads
// currentSyncCode, and putReading() (sensorUploadTask, core 0) reads
// currentFirebaseHost/currentFirebaseAuth, while the /sync-code and
// /firebase POST handlers (core 1) can reassign those same Strings at any
// time. Unlike the plain bool/int globals read unguarded elsewhere in this
// file (see ledAvailableForStatus()'s comment on why those are fine), a
// String is a heap-backed object -- reassigning one while another core is
// mid-read (copying its buffer pointer, appending to it, etc.) is undefined
// behavior, not a benign one-tick glitch. Exactly the same class of risk
// powerPresetsMutex already exists to prevent for the powerPresets vector;
// it just never got applied here. Created in setup(), before either
// background task starts.
SemaphoreHandle_t settingsMutex;

// Same idea as currentSyncCode above, for the login shared by every
// protected page (/sync-code, /wifi, /credentials). Starts from
// the secrets.h defaults, then setup() overwrites them with whatever was
// last saved via the /credentials page, if anything was. Stored in the same
// "roomlogger" Preferences namespace as the sync code -- see
// loadOtaCredentials()/saveOtaCredentials() further down.
String currentOtaUser = OTA_USERNAME_DEFAULT;
String currentOtaPass = OTA_PASSWORD_DEFAULT;

// Same idea again, for the Firebase host + auth token. Starts from the
// secrets.h defaults, then setup() overwrites them with whatever was last
// saved via the /firebase page, if anything was. See
// loadFirebaseSettings()/saveFirebaseSettings() further down.
String currentFirebaseHost = FIREBASE_HOST_DEFAULT;
String currentFirebaseAuth = FIREBASE_AUTH_DEFAULT;

// Derived from the array itself rather than trusted from WIFI_NETWORK_COUNT in
// secrets.h -- a manually-maintained count can drift out of sync with the
// array and read past its end. This assumes WIFI_NETWORKS is declared as a
// plain array (e.g. "WifiNetwork WIFI_NETWORKS[] = {...};"), which is the
// standard pattern and matches how the rest of this file already indexes it.
// Only used once, to seed the very first boot -- see loadWifiNetworksFromDisk().
const int WIFI_SEED_NETWORK_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);

// ---------------- Live, editable WiFi network list ----------------
// This -- not WIFI_NETWORKS in secrets.h -- is what the device actually
// connects with from the first boot onward. It's loaded from (and saved to)
// LittleFS by loadWifiNetworksFromDisk()/saveWifiNetworksToDisk() further
// down, and managed from a phone at the /wifi page. Same String-based
// approach as currentSyncCode above, for the same reason: it has to be
// editable at runtime, which a const array from secrets.h can't be.
struct WifiEntry {
  String ssid;
  String password;
  IPAddress staticIP;
  IPAddress gateway;
  IPAddress subnet;
  IPAddress dns;
};
std::vector<WifiEntry> wifiNetworks;
// Optional preferred SSID (persisted in NVS, editable on /wifi). Whenever the
// board is connected to a DIFFERENT network, wifiMaintenanceTask scans every
// PREFERRED_WIFI_SCAN_INTERVAL_MS and switches over if this SSID appears with
// RSSI >= PREFERRED_WIFI_MIN_RSSI. Guarded by wifiNetworksMutex.
String preferredWifiSsid = "";
// Last OTA .bin URL used on /update (persisted in NVS for one-tap re-flashing).
String currentOtaBinUrl = "";
const unsigned long PREFERRED_WIFI_SCAN_INTERVAL_MS = 60000UL;
const int32_t       PREFERRED_WIFI_MIN_RSSI         = -82;

// Result of an add/update, so the /wifi POST handler can tell the person
// (and decide) whether a restart is actually needed:
//  - a brand-new SSID can be handed straight to wifiMulti.addAP() live, no
//    restart needed -- WiFiMulti supports adding entries at any time.
//  - editing an EXISTING SSID (new password and/or IP settings) can't be
//    applied live -- WiFiMulti has no way to update or remove an AP entry
//    it already has, so the stale one would linger until reboot regardless.
// (Declared up here, rather than next to addOrUpdateWifiNetwork() below,
// because arduino-cli auto-generates that function's forward declaration
// and inserts it before the sketch's first function definition -- if this
// enum were declared later in the file, that auto-generated prototype
// would reference WifiSaveResult before it existed and fail to compile.)
enum WifiSaveResult { WIFI_SAVE_INVALID, WIFI_SAVE_LIMIT_REACHED, WIFI_SAVE_ADDED, WIFI_SAVE_UPDATED };

// Four built-in power modes, selectable from /power-saving or the BOOT button.
enum PowerMode {
  POWER_NORMAL = 0, // 240 MHz, WiFi PS off,      19.5 dBm, read 60s,  LED on
  POWER_LOW    = 1, //  80 MHz, WiFi min modem PS, 15 dBm,   read 120s, LED off
  POWER_MEDIUM = 2, //  80 MHz, WiFi max modem PS, 11 dBm,   read 300s, LED off
  POWER_HIGH   = 3  //  80 MHz, WiFi duty-cycled (off 30m, 60s sync/admin window), read 600s, LED off
};

// Explicit forward declarations so ArduinoDroid never misses custom-enum prototypes.
const char* powerModeName(PowerMode mode);
const char* powerModeLabel(PowerMode mode);
void applyWifiRadioProfileLocked(PowerMode mode);
void applyPowerMode(PowerMode newMode, bool publishStatus);
String buildHealthStatusJson();
WifiSaveResult addOrUpdateWifiNetwork(const String& ssid, const String& password,
                                      const String& ipStr, const String& gwStr,
                                      const String& snStr, const String& dnsStr);
bool removeWifiNetworkByIndex(int index, String& outRemovedSsid);
bool savePreferredWifi(const String& ssid);
bool saveOtaCredentials(const String& newUser, const String& newPass);
void saveOpenNetworkSetting(bool enabled);
bool saveFirebaseSettings(const String& newHost, const String& newAuth);
void otaStreamLog(const String& msg, bool streamToHttp = true);
bool performOtaFromUrl(const String& url, String& errOut, bool streamToHttp = false);
bool publishStatusToFirebase();
bool publishStatusUsingClient(WiFiClientSecure& client, HTTPClient& http, const String& fbHost, const String& fbAuth);
void fbSseClose();
void serviceFirebaseSse();
void drainFirebaseCmdQueue();
bool publishAnalyticsToFirebase(float liveT, float liveH, unsigned long epoch);
bool publishClimateRollupToFirebase(unsigned long epoch);
bool publishHourly48hToFirebase(unsigned long epoch);
bool publishPerfStatsToFirebase(unsigned long epoch, unsigned long computeMs, unsigned long uploadMs, unsigned long totalMs);
void logHwEvent(const char* device, const char* state, const String& cause, unsigned long downtimeSec = 0);
bool syncHwEventsToFirebase();
void recordUnindexedSample(unsigned long relSec, float temp, float hum);
bool uploadUnindexedSessionsToFirebase(unsigned long nowEpoch);
bool runEspUnindexedMatch(unsigned long nowEpoch);
bool runEspChaosTest(unsigned long nowEpoch, bool isAuto);
void recordChaosRingSample(unsigned long ep, float temp, float hum);
void loadHourly48hFromDisk();
void recordHourly48hSample(unsigned long epoch, float temp, float hum);
void recordDailyAnalyticsSample(unsigned long epoch, float temp, float hum);
void loadDailyAnalyticsFromDisk();
String jsonEscape(const String& s);
bool isValidSsid(const String& ssid);
bool checkInternetReachable();

// Hard cap on how many networks /wifi will let you save. LittleFS and the
// device's RAM could handle a lot more than this, but a page rendering
// hundreds of rows stops being usable from a phone long before that -- this
// is "many, generously," not "unlimited."
const int MAX_WIFI_NETWORKS = 25;

const char* WIFI_CONFIG_FILE     = "/wifi_networks.txt";
const char* WIFI_CONFIG_TMP_FILE = "/wifi_networks.tmp";

// Onboard BOOT button, active LOW -- confirm this matches what you actually
// wire the button to; unlike LED_PIN below, nothing in the existing sketch
// already told me this one.
#define BUTTON_PIN 0

#define DHTPIN      27
#define DHT_PWR_PIN 26 // Optional: wire DHT22 VCC here for automatic hard power-cycle on latch-up
#define DHTTYPE     DHT22

// DS1307 RTC module, over I2C. These are the ESP32's default I2C pins --
// also what's silkscreened "21"/"22" on most DevKitV1 boards -- so wiring
// is just VCC/GND/SDA/SCL, nothing else. See the DS1307 section below.
#define RTC_SDA_PIN 21
#define RTC_SCL_PIN 22

// Battery ADC1 sense pin (GPIO 34, 100k + 100k 1:1 voltage divider + 100nF cap).
// Wall input is a fixed 5V USB rail with no external sense divider; charging vs.
// discharging is detected automatically from the rolling battery-voltage slope (mV/hr).
#define BATT_ADC_PIN           34
#define BATT_DIVIDER_RATIO     2.0f   // 100k + 100k -> V_actual = V_pin * 2.0
#define WALL_NOMINAL_V         5.00f  // Fixed 5V USB charger input when charging
#define BATT_PACK_MAH          3600   // 3 x 1200 mAh 1S3P Li-ion parallel pack
#define BATT_SLOPE_RING_CAP    32
#define BATT_SLOPE_WINDOW_MS   (45UL * 60UL * 1000UL)
#define BATT_SLOPE_MIN_SPAN_MS (5UL * 60UL * 1000UL)
#define BATT_SLOPE_SAMPLE_GAP  (45UL * 1000UL)

struct BattSlopePt {
  uint32_t ms;
  float v;
};

static BattSlopePt battSlopeRing[BATT_SLOPE_RING_CAP];
static uint8_t battSlopeHead = 0;
static uint8_t battSlopeCount = 0;
static uint32_t battSlopeLastMs = 0;

struct PowerSample {
  float battV;
  float battPct;
  float wallV;
  float slopeMvHr;
  bool slopeValid;
  bool wallOn;
  bool valid;
  const char* state;
};

static float readAdcPinVolts(uint8_t pin, float ratio) {
  // Span ~72 ms (24 x 3 ms) so a single Wi-Fi TX current burst cannot pull
  // every sample down; discard the 8 lowest (TX sags) and 4 highest (spikes).
  const int N = 24;
  const int DROP_LO = 8;
  const int DROP_HI = 4;
  uint32_t samples[N];
  for (int i = 0; i < N; i++) {
    samples[i] = analogReadMilliVolts(pin);
    if (i + 1 < N) delay(3);
  }
  for (int i = 1; i < N; i++) {
    uint32_t key = samples[i];
    int j = i - 1;
    while (j >= 0 && samples[j] > key) {
      samples[j + 1] = samples[j];
      j--;
    }
    samples[j + 1] = key;
  }
  uint32_t sum = 0;
  for (int i = DROP_LO; i < N - DROP_HI; i++) sum += samples[i];
  float avgMv = (float)sum / (float)(N - DROP_LO - DROP_HI);
  return (avgMv / 1000.0f) * ratio;
}

static float battVoltsToPct(float v) {
  static const float kVolts[] = { 4.20f, 4.10f, 4.00f, 3.90f, 3.85f, 3.80f, 3.75f, 3.70f, 3.65f, 3.55f, 3.30f };
  static const float kPcts[]  = { 100.0f, 90.0f, 80.0f, 70.0f, 60.0f, 50.0f, 40.0f, 30.0f, 20.0f, 10.0f, 0.0f };
  const int count = sizeof(kVolts) / sizeof(kVolts[0]);
  if (v >= kVolts[0]) return 100.0f;
  if (v <= kVolts[count - 1]) return 0.0f;
  for (int i = 0; i < count - 1; i++) {
    if (v <= kVolts[i] && v >= kVolts[i + 1]) {
      float t = (v - kVolts[i + 1]) / (kVolts[i] - kVolts[i + 1]);
      return kPcts[i + 1] + t * (kPcts[i] - kPcts[i + 1]);
    }
  }
  return 0.0f;
}

static void recordBattSlopeSample(float v) {
  uint32_t nowMs = millis();
  if (battSlopeCount > 0 && (nowMs - battSlopeLastMs) < BATT_SLOPE_SAMPLE_GAP) return;
  battSlopeRing[battSlopeHead].ms = nowMs;
  battSlopeRing[battSlopeHead].v  = v;
  battSlopeHead = (battSlopeHead + 1) % BATT_SLOPE_RING_CAP;
  if (battSlopeCount < BATT_SLOPE_RING_CAP) battSlopeCount++;
  battSlopeLastMs = nowMs;
}

static bool computeBattSlope(float &outSlopeMvHr, float &outDeltaMv) {
  outSlopeMvHr = 0.0f;
  outDeltaMv = 0.0f;
  if (battSlopeCount < 3) return false;

  uint32_t nowMs = millis();
  BattSlopePt pts[BATT_SLOPE_RING_CAP];
  int n = 0;
  uint8_t startIdx = (battSlopeHead + BATT_SLOPE_RING_CAP - battSlopeCount) % BATT_SLOPE_RING_CAP;
  for (uint8_t i = 0; i < battSlopeCount; i++) {
    BattSlopePt p = battSlopeRing[(startIdx + i) % BATT_SLOPE_RING_CAP];
    if ((nowMs - p.ms) <= BATT_SLOPE_WINDOW_MS) {
      pts[n++] = p;
    }
  }
  if (n < 3) return false;

  uint32_t t0 = pts[0].ms;
  uint32_t spanMs = pts[n - 1].ms - t0;
  if (spanMs < BATT_SLOPE_MIN_SPAN_MS) return false;

  // 3-point median despike so a single brownout/TX sag cannot blow up mV/hr
  float vClean[BATT_SLOPE_RING_CAP];
  for (int i = 0; i < n; i++) {
    if (n >= 5 && i > 0 && i < n - 1) {
      float a = pts[i - 1].v, b = pts[i].v, c = pts[i + 1].v;
      if (a > b) { float tmp = a; a = b; b = tmp; }
      if (b > c) { float tmp = b; b = c; c = tmp; }
      if (a > b) { float tmp = a; a = b; b = tmp; }
      vClean[i] = b;
    } else {
      vClean[i] = pts[i].v;
    }
  }

  int edgeN = (n >= 6) ? 2 : 1;
  float startAvg = 0.0f, endAvg = 0.0f;
  for (int i = 0; i < edgeN; i++) {
    startAvg += vClean[i];
    endAvg   += vClean[n - 1 - i];
  }
  startAvg /= (float)edgeN;
  endAvg   /= (float)edgeN;
  outDeltaMv = (endAvg - startAvg) * 1000.0f;

  double sx = 0, sy = 0, sxx = 0, sxy = 0;
  for (int i = 0; i < n; i++) {
    double x = (double)(pts[i].ms - t0) / 3600000.0; // hours
    double y = (double)vClean[i] * 1000.0;           // mV
    sx += x; sy += y; sxx += x * x; sxy += x * y;
  }
  double denom = (double)n * sxx - sx * sx;
  if (denom <= 1e-9) return false;
  outSlopeMvHr = (float)(((double)n * sxy - sx * sy) / denom);
  return true;
}

static PowerSample samplePowerRails() {
  PowerSample s;
  s.battV      = readAdcPinVolts(BATT_ADC_PIN, BATT_DIVIDER_RATIO);
  s.valid      = (s.battV >= 2.00f && s.battV <= 5.50f);
  s.battPct    = s.valid ? battVoltsToPct(s.battV) : 0.0f;
  s.slopeMvHr  = 0.0f;
  s.slopeValid = false;
  s.wallOn     = false;
  s.wallV      = 0.0f;
  s.state      = "unwired";

  if (s.valid) {
    recordBattSlopeSample(s.battV);
    float deltaMv = 0.0f;
    s.slopeValid = computeBattSlope(s.slopeMvHr, deltaMv);
    if (s.slopeValid && s.slopeMvHr >= 12.0f && deltaMv >= 15.0f) {
      s.wallOn = true;
      s.state  = "charging";
    } else if (s.battV >= 4.14f && (!s.slopeValid || s.slopeMvHr > -12.0f)) {
      s.wallOn = true;
      s.state  = "full";
    } else if (s.slopeValid && s.slopeMvHr <= -12.0f && deltaMv <= -15.0f) {
      s.wallOn = false;
      s.state  = "battery";
    } else {
      s.wallOn = false;
      s.state  = "steady";
    }
    s.wallV = s.wallOn ? WALL_NOMINAL_V : 0.0f;
  }
  return s;
}

static String buildBatteryStatusJson() {
  PowerSample p = samplePowerRails();
  String j = "{\"v\":" + String(p.battV, 2) +
             ",\"pct\":" + String(p.battPct, 1) +
             ",\"wallV\":" + String(p.wallV, 2) +
             ",\"wallOn\":" + String(p.wallOn ? "true" : "false") +
             ",\"slopeMvHr\":" + String(p.slopeMvHr, 1) +
             ",\"slopeValid\":" + String(p.slopeValid ? "true" : "false") +
             ",\"detectMode\":\"bv-slope\"" +
             ",\"state\":\"" + String(p.state) +
             "\",\"packMah\":" + String(BATT_PACK_MAH) +
             ",\"valid\":" + String(p.valid ? "true" : "false") + "}";
  return j;
}


// ============================================================================
// ESP-NOW Hub for ESP32-C3 Super Mini (v3.26.0)
// Runs on the Room Logger's active WiFi STA channel (peer.channel = 0) so it
// never disrupts WiFi/Firebase. Auto-discovers the C3 via PKT_HELLO broadcasts
// and streams .bin OTA updates in CRC-16 verified 224-byte chunks with ACK/retry.
// ============================================================================
#define ESPNOW_MAGIC        0xE5
#define OTA_CHUNK_MAX       224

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

static uint16_t espNowCalcCrc16(const void* pktPtr) {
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

static bool              espNowHubReady = false;
static bool              espNowHasPeer = false;
static uint8_t           espNowPeerMac[6] = {0};
static String            espNowPeerFw = "";
static long              espNowPeerBuild = 0;
static String            espNowLastMsg = "";
static unsigned long     espNowLastSeenMs = 0;

static volatile bool     espNowAckReady = false;
static volatile uint8_t  espNowAckType = 0;
static volatile uint32_t espNowAckSeq = 0;
static char              espNowReplyText[OTA_CHUNK_MAX + 1] = {0};

static portMUX_TYPE      espNowMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     espNowHelloPending = false;
static uint8_t           espNowHelloMac[6] = {0};
static char              espNowHelloFw[64] = {0};

static volatile bool     espNowAsyncMsgPending = false;
static char              espNowAsyncMsg[OTA_CHUNK_MAX + 1] = {0};

static bool              espNowOtaActive = false;
static bool              espNowOtaFailed = false;
static uint32_t          espNowOtaSeq = 0;
static uint32_t          espNowOtaSentBytes = 0;
static uint32_t          espNowOtaTotalBytes = 0;
static uint8_t           espNowOtaBuf[OTA_CHUNK_MAX];
static size_t            espNowOtaBufLen = 0;
static String            espNowOtaStatusMsg = "Idle";

static String espNowFormatMac(const uint8_t* m) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(buf);
}

static bool espNowParseMac(const String& s, uint8_t out[6]) {
  unsigned int b[6];
  if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (b[i] > 0xFF) return false;
    out[i] = (uint8_t)b[i];
  }
  return true;
}

static bool espNowSetPeerMac(const uint8_t mac[6], bool persistNvs) {
  if (!espNowHubReady) return false;
  if (espNowHasPeer && memcmp(espNowPeerMac, mac, 6) == 0) return true;
  if (espNowHasPeer) esp_now_del_peer(espNowPeerMac);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0; // Follow Room Logger's active WiFi STA channel automatically
  peer.ifidx   = WIFI_IF_STA;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) return false;
  memcpy(espNowPeerMac, mac, 6);
  espNowHasPeer = true;
  if (persistNvs) {
    Preferences p;
    if (p.begin("roomlogger", false)) {
      p.putString("c3_mac", espNowFormatMac(mac));
      p.end();
    }
  }
  return true;
}

static void espNowSendRaw(const uint8_t* mac, uint8_t type, uint32_t seq, const void* payload, uint16_t len) {
  EspNowPacket pkt = {};
  pkt.magic = ESPNOW_MAGIC;
  pkt.type  = (uint8_t)type;
  pkt.seq   = seq;
  pkt.len   = len > OTA_CHUNK_MAX ? OTA_CHUNK_MAX : len;
  if (payload && pkt.len > 0) memcpy(pkt.data, payload, pkt.len);
  pkt.crc16 = espNowCalcCrc16(&pkt);
  esp_now_send(mac, reinterpret_cast<const uint8_t*>(&pkt), 10 + pkt.len);
}

static bool espNowSendAndWait(uint8_t type, uint32_t seq, const void* payload, uint16_t len,
                              uint8_t expectType, int maxRetries = 8, uint32_t waitMs = 350) {
  if (!espNowHubReady || !espNowHasPeer) return false;
  EspNowPacket pkt = {};
  pkt.magic = ESPNOW_MAGIC;
  pkt.type  = (uint8_t)type;
  pkt.seq   = seq;
  pkt.len   = len > OTA_CHUNK_MAX ? OTA_CHUNK_MAX : len;
  if (payload && pkt.len > 0) memcpy(pkt.data, payload, pkt.len);
  pkt.crc16 = espNowCalcCrc16(&pkt);

  for (int attempt = 1; attempt <= maxRetries; attempt++) {
    espNowAckReady = false;
    esp_now_send(espNowPeerMac, reinterpret_cast<const uint8_t*>(&pkt), 10 + pkt.len);
    unsigned long t0 = millis();
    while (millis() - t0 < waitMs) {
      if (espNowAckReady) {
        bool seqOk = (expectType != PKT_ACK) || (type == PKT_OTA_BEGIN ? (espNowAckSeq == 0 || espNowAckSeq == seq) : (espNowAckSeq == seq));
        if (espNowAckType == (uint8_t)expectType && seqOk) {
          espNowLastSeenMs = millis();
          return true;
        }
        if (espNowAckType == PKT_NACK) break;
      }
      delay(1);
    }
  }
  return false;
}

static bool espNowFlushOtaBuf() {
  if (espNowOtaBufLen == 0) return true;
  if (!espNowSendAndWait(PKT_OTA_DATA, espNowOtaSeq, espNowOtaBuf, (uint16_t)espNowOtaBufLen, PKT_ACK, 10, 400)) {
    espNowOtaFailed = true;
    espNowOtaStatusMsg = "Failed at chunk " + String(espNowOtaSeq);
    return false;
  }
  espNowOtaSentBytes += espNowOtaBufLen;
  espNowOtaSeq++;
  espNowOtaBufLen = 0;
  return true;
}

static void espNowHubHandleRx(const uint8_t* mac, const uint8_t* data, int len);

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onEspNowHubRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  espNowHubHandleRx(info->src_addr, data, len);
}
#else
static void onEspNowHubRecv(const uint8_t* mac, const uint8_t* data, int len) {
  espNowHubHandleRx(mac, data, len);
}
#endif

static void espNowHubHandleRx(const uint8_t* mac, const uint8_t* data, int len) {
  if (len < 10 || len > (int)sizeof(EspNowPacket)) return;
  if (data[0] != ESPNOW_MAGIC) return;
  EspNowPacket pkt = {};
  memcpy(&pkt, data, len);
  if (pkt.len > OTA_CHUNK_MAX || espNowCalcCrc16(&pkt) != pkt.crc16) return;

  if (pkt.type == PKT_HELLO) {
    memcpy(espNowHelloMac, mac, 6);
    uint16_t n = pkt.len < (sizeof(espNowHelloFw) - 1) ? pkt.len : (sizeof(espNowHelloFw) - 1);
    memcpy(espNowHelloFw, pkt.data, n);
    espNowHelloFw[n] = '\0';
    espNowHelloPending = true;
    return;
  }

  espNowAckType = pkt.type;
  espNowAckSeq  = pkt.seq;
  if (pkt.type == PKT_PONG || pkt.type == PKT_MSG) {
    uint16_t n = pkt.len;
    memcpy(espNowReplyText, pkt.data, n);
    espNowReplyText[n] = '\0';
    if (pkt.type == PKT_MSG) {
      memcpy(espNowAsyncMsg, pkt.data, n);
      espNowAsyncMsg[n] = '\0';
      espNowAsyncMsgPending = true;
    }
  }
  espNowAckReady = true;
}

static void initEspNowHub() {
  if (espNowHubReady) return;
  if (esp_now_init() != ESP_OK) {
    Serial.println("[ESP-NOW Hub] esp_now_init() failed.");
    return;
  }
  esp_now_register_recv_cb(onEspNowHubRecv);
  espNowHubReady = true;

  Preferences p;
  if (p.begin("roomlogger", true)) {
    String savedMac = p.getString("c3_mac", "");
    p.end();
    uint8_t m[6];
    if (savedMac.length() == 17 && espNowParseMac(savedMac, m)) {
      espNowSetPeerMac(m, false);
      Serial.println("[ESP-NOW Hub] Loaded saved C3 MAC: " + savedMac);
    }
  }
  Serial.println("[ESP-NOW Hub] Ready on WiFi channel " + String(WiFi.channel()) + " (Hub MAC: " + WiFi.macAddress() + ")");
}

static void espNowUpdatePeerFwInfo(const String& fwTag) {
  espNowPeerFw = fwTag;
  int hashIdx = fwTag.indexOf('#');
  if (hashIdx >= 0 && hashIdx + 1 < (int)fwTag.length()) {
    long b = fwTag.substring(hashIdx + 1).toInt();
    if (b > 0) espNowPeerBuild = b;
  }
}

static void serviceEspNowHub() {
  if (!espNowHubReady) return;
  if (espNowHelloPending) {
    uint8_t mac[6];
    char fw[64];
    portENTER_CRITICAL(&espNowMux);
    memcpy(mac, espNowHelloMac, 6);
    memcpy(fw, espNowHelloFw, sizeof(fw));
    espNowHelloPending = false;
    portEXIT_CRITICAL(&espNowMux);

    espNowSetPeerMac(mac, true);
    espNowUpdatePeerFwInfo(String(fw));
    espNowLastSeenMs = millis();
    uint8_t ch = (uint8_t)WiFi.channel();
    espNowSendRaw(mac, PKT_HELLO_ACK, ch, nullptr, 0);
    Serial.println("[ESP-NOW Hub] Auto-paired C3 " + espNowFormatMac(mac) + " (" + espNowPeerFw + ") on ch " + String(ch));
  }
  if (espNowAsyncMsgPending) {
    char buf[OTA_CHUNK_MAX + 1];
    portENTER_CRITICAL(&espNowMux);
    memcpy(buf, espNowAsyncMsg, sizeof(buf));
    espNowAsyncMsgPending = false;
    portEXIT_CRITICAL(&espNowMux);
    espNowLastMsg = String(buf);
    espNowLastSeenMs = millis();
  }
}

static const char* espNowPage = R"rawliteral(<!DOCTYPE html>
<html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>
<title>ESP-NOW Hub (C3 Super Mini)</title>
<style>
  body { font-family: -apple-system, sans-serif; max-width: 520px; margin: 28px auto; padding: 0 16px; color: #222; }
  nav { font-size: 14px; margin-bottom: 18px; }
  nav a { color: #0b5ed7; text-decoration: none; }
  nav a:hover { text-decoration: underline; }
  h2 { margin: 0 0 6px; }
  .card { border: 1px solid #ddd; border-radius: 8px; padding: 14px; margin-bottom: 14px; }
  .row { display: flex; justify-content: space-between; gap: 10px; padding: 6px 0; border-bottom: 1px solid #f0f0f0; font-size: 14px; }
  .row:last-child { border-bottom: none; }
  input[type=text], input[type=file] { width: 100%; box-sizing: border-box; padding: 8px; font-size: 14px; margin: 6px 0 8px; }
  button, input[type=submit] { padding: 8px 14px; border: none; border-radius: 6px; background: #1565c0; color: #fff; font-size: 14px; cursor: pointer; }
  pre { background: #f6f8fa; border: 1px solid #e1e4e8; border-radius: 6px; padding: 10px; font-size: 12px; white-space: pre-wrap; margin: 8px 0 0; }
  small { color: #666; display: block; margin-top: 4px; }
</style></head><body>
<nav>
  <a href='/wifi'>WiFi networks</a> &middot;
  <a href='/firebase'>Firebase</a> &middot;
  <a href='/credentials'>Dashboard login</a> &middot;
  <a href='/power-saving'>Power saving</a> &middot;
  <a href='/health'>Device health</a> &middot;
  <a href='/update'>OTA update</a>
</nav>
<h2>ESP-NOW Hub &rarr; C3 Super Mini</h2>
<div class='card'>
  <div class='row'><span>Hub WiFi Channel</span><b id='hubCh'>—</b></div>
  <div class='row'><span>Hub MAC</span><b id='hubMac'>—</b></div>
  <div class='row'><span>Paired C3 MAC</span><b id='c3Mac'>Not paired yet</b></div>
  <div class='row'><span>C3 Firmware</span><b id='c3Fw'>—</b></div>
  <div class='row'><span>Last Seen</span><b id='c3Seen'>—</b></div>
  <div class='row'><span>Last Message</span><b id='c3Msg'>—</b></div>
  <div class='row'><span>Last C3 OTA</span><b id='c3Ota'>—</b></div>
  <small>Power on your ESP32-C3 Super Mini with <code>c3_node.ino</code> and it will auto-pair within ~2 seconds.</small>
</div>
<div class='card'>
  <b>Manual C3 MAC (optional)</b>
  <input type='text' id='macIn' placeholder='AA:BB:CC:DD:EE:FF'>
  <button onclick='saveMac()'>Save MAC</button>
  <button onclick='pingC3()' style='margin-left:6px;'>Ping C3</button>
  <pre id='linkOut'>Ready.</pre>
</div>
<div class='card'>
  <b>C3 Controls &amp; Multimeter Pin Test</b>
  <div style='display:flex;flex-wrap:wrap;gap:8px;margin-top:8px;'>
    <button id='ledBtn' onclick='toggleLed()' style='background:#475569;'>Blue LED: OFF</button>
    <button id='pinsHiBtn' onclick='setPins(true)' style='background:#059669;'>All Pins 3.3V (HIGH)</button>
    <button id='pinsLoBtn' onclick='setPins(false)' style='background:#dc2626;'>All Pins 0V (LOW)</button>
  </div>
  <small>Drives all 13 C3 Super Mini GPIOs (0&ndash;10, 20, 21) to ~3.3V so you can check every solder joint with a multimeter (black probe on GND). GPIO 8 is the active-LOW blue LED (~0V when LED ON, ~3.3V when LED OFF).</small>
  <pre id='hwOut'>Ready.</pre>
</div>
<div class='card'>
  <b>Send Message over ESP-NOW</b>
  <input type='text' id='msgIn' placeholder='Hello C3!'>
  <button onclick='sendMsg()'>Send</button>
  <pre id='msgOut'>—</pre>
</div>
<div class='card'>
  <b>Push Firmware (.bin) to C3 over ESP-NOW</b>
  <form id='otaForm'>
    <input type='file' id='binFile' accept='.bin' required>
    <input type='submit' value='Flash C3 over ESP-NOW'>
  </form>
  <small>Export a compiled binary for <b>ESP32C3 Dev Module</b> (~25–45s transfer, CRC-16 verified).</small>
  <pre id='otaOut'>Select a .bin file.</pre>
</div>
<script>
async function refresh(){
  try {
    const r = await fetch('/espnow-status');
    const s = await r.json();
    document.getElementById('hubCh').textContent = s.channel;
    document.getElementById('hubMac').textContent = s.hubMac;
    document.getElementById('c3Mac').textContent = s.hasPeer ? s.peerMac : 'Waiting for C3 auto-pair...';
    document.getElementById('c3Fw').textContent = s.peerFw || '—';
    document.getElementById('c3Seen').textContent = s.seenAgoSec >= 0 ? (s.seenAgoSec + 's ago') : 'never';
    document.getElementById('c3Msg').textContent = s.lastMsg || '—';
    document.getElementById('c3Ota').textContent = s.otaStatus || '—';
    if (s.hasPeer && !document.getElementById('macIn').value) document.getElementById('macIn').value = s.peerMac;
  } catch(e){}
}
async function saveMac(){
  const mac = document.getElementById('macIn').value.trim();
  const r = await fetch('/espnow-mac?mac=' + encodeURIComponent(mac), { method: 'POST' });
  document.getElementById('linkOut').textContent = await r.text();
  refresh();
}
async function pingC3(){
  document.getElementById('linkOut').textContent = 'Pinging C3...';
  const r = await fetch('/espnow-ping');
  document.getElementById('linkOut').textContent = await r.text();
  refresh();
}
let c3LedOn = false;
function syncHwUi(txt){
  if (!txt) return;
  if (txt.includes('LED:ON')) c3LedOn = true;
  else if (txt.includes('LED:OFF')) c3LedOn = false;
  const b = document.getElementById('ledBtn');
  if (b) {
    b.textContent = c3LedOn ? 'Blue LED: ON (Tap to turn OFF)' : 'Blue LED: OFF (Tap to turn ON)';
    b.style.background = c3LedOn ? '#2563eb' : '#475569';
  }
}
async function sendHwCmd(cmd){
  const out = document.getElementById('hwOut');
  out.textContent = 'Sending ' + cmd + '...';
  const r = await fetch('/espnow-msg?t=' + encodeURIComponent(cmd), { method: 'POST' });
  const txt = await r.text();
  out.textContent = txt;
  syncHwUi(txt);
  refresh();
}
function toggleLed(){ sendHwCmd(c3LedOn ? 'LED:OFF' : 'LED:ON'); }
function setPins(high){ sendHwCmd(high ? 'PINS:HIGH' : 'PINS:LOW'); }
async function sendMsg(){
  const t = document.getElementById('msgIn').value;
  const r = await fetch('/espnow-msg?t=' + encodeURIComponent(t), { method: 'POST' });
  const txt = await r.text();
  document.getElementById('msgOut').textContent = txt;
  syncHwUi(txt);
  refresh();
}
document.getElementById('otaForm').onsubmit = async (e) => {
  e.preventDefault();
  const f = document.getElementById('binFile').files[0];
  if (!f) return;
  const out = document.getElementById('otaOut');
  out.textContent = 'Streaming ' + f.size + ' bytes to C3 over ESP-NOW... (do not close this tab)';
  const fd = new FormData();
  fd.append('firmware', f, f.name);
  const r = await fetch('/espnow-ota?size=' + f.size, { method: 'POST', body: fd });
  out.textContent = await r.text();
  refresh();
};
refresh();
setInterval(refresh, 4000);
</script></body></html>)rawliteral";

DHT dht(DHTPIN, DHTTYPE);
WebServer server(80);
WiFiMulti wifiMulti;

// Guards every call that actually MUTATES live WiFi state -- wifiMulti.run(),
// connectToAnyOpenNetwork(), wifiMulti.addAP() (a brand-new network saved via
// /wifi), and the WiFi.mode() flip in enterPowerSaving()/exitPowerSaving().
// Needed because the periodic reconnect check used to live inline in loop()
// (core 1) -- now it runs on its own background task (wifiMaintenanceTask,
// core 0; see its comment for why) so it can no longer block the button/HTTP
// server the way it used to. That means it can now run at the same time as
// the handful of other places that touch live WiFi state from core 1 (an
// admin adding a network, or a power-saving entry/exit) -- this lock keeps
// those from stepping on each other. Read-only status calls (WiFi.status(),
// WiFi.SSID(), WiFi.localIP(), WiFi.RSSI(), used all over this file to build
// pages/JSON) are NOT guarded by this -- they're safe to call from any core
// without one. Created in setup(), before either background task starts.
SemaphoreHandle_t wifiMutex;
// Serializes outbound WiFiClientSecure/mbedTLS calls across Core 0 tasks and
// Core 1 HTTP handlers so at most one TLS session allocates heap (~40-50 KB)
// at a time.
SemaphoreHandle_t tlsMutex;
volatile bool cmdPollPriority = false; // pauses background queue drain so app commands execute immediately
// Guards wifiNetworks (std::vector<WifiEntry>) against concurrent mutation on
// Core 1 (/wifi handlers) and iteration on Core 0 (onNetworkConnected()).
SemaphoreHandle_t wifiNetworksMutex;
// Guards Wire (I2C) transactions between Core 1 (retryRtcIfNeeded()) and
// Core 0 (syncTimeSources()).
SemaphoreHandle_t i2cMutex;

const char* QUEUE_FILE     = "/pending.txt";
const char* QUEUE_TMP_FILE = "/pending.tmp";

// Lets some browsers/OSes reach the device at http://roomlogger.local/
// without needing to know its IP -- works fine on iOS and most desktops,
// but Android's mDNS support is inconsistent and this hostname often just
// won't resolve from a phone's own browser. The dashboard's Device row
// (built from status.json's reported IP, not this hostname) is the
// reliable way in from a phone. Change this if you run more than one of
// these devices (each needs a unique hostname).
const char* MDNS_HOSTNAME  = "roomlogger";

const unsigned long READ_UPLOAD_INTERVAL_MS = 60000;        // read + upload once per minute
const unsigned long WIFI_CHECK_INTERVAL_MS  = 10000;        // check/retry WiFi every 10s
const unsigned long STATUS_REPUBLISH_INTERVAL_MS = 45000;   // heartbeat re-publish of status.json (with lastSeen epoch) for live ONLINE/OFFLINE detection
const unsigned long DRAIN_INTERVAL_MS       = 3000;         // try to flush queued readings every 3s when online
const unsigned long HIGH_POWER_SLEEP_MS       = 1800000UL;    // 30 min WiFi-off interval in High Power Saving
const unsigned long HIGH_POWER_WAKE_WINDOW_MS = 60000UL;      // 60 s WiFi-on sync & web-UI window in High Power Saving
const int           DRAIN_BATCH_SIZE        = 10;           // upload at most this many queued readings per attempt (2x faster backlog drain)
const unsigned long MIN_VALID_EPOCH         = 1600000000UL; // sanity floor for "is the system clock actually set" (RTC or NTP)
const size_t MAX_QUEUE_BYTES = 250000; // <40% of 640 KB LittleFS so copy-on-write drain never fills flash       // ~500 KB safety cap (~15+ days at 1/min inside 640 KB LittleFS)
// ---------------- Button timing (ms) ----------------
const unsigned long DEBOUNCE_MS            = 50;
const unsigned long LONG_PRESS_MS          = 1000; // hold-to-power-save

// %WIFI_ROWS% is filled in server-side (see the GET /wifi handler) with
// buildWifiRowsHtml() before this is sent.
const char* wifiPage = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<style>
  body { font-family: sans-serif; max-width: 460px; margin: 40px auto; padding: 0 16px; }
  #status { margin-top:14px; font-weight:bold; min-height:1.2em; }
  .ok   { color:#2e7d32; }
  .fail { color:#c62828; }
  .busy { color:#555; }
  input[type=text], input[type=password] { width:100%; box-sizing:border-box; padding:8px; font-size:16px; margin-top:6px; }
  input[type=submit] { margin-top:14px; }
  ul#wifi-list { list-style:none; padding:0; margin:14px 0; }
  li.wifi-row { display:flex; align-items:center; justify-content:space-between; gap:10px;
                border:1px solid #ddd; border-radius:6px; padding:10px 12px; margin-bottom:8px; }
  .wifi-name { font-weight:bold; }
  .wifi-meta { color:#666; font-size:0.9em; margin-top:2px; }
  .remove-btn { background:#c62828; color:#fff; border:none; border-radius:4px; padding:6px 10px; flex-shrink:0; }
  details { margin-top:10px; }
  summary { cursor:pointer; color:#555; }
  .ip-grid input { margin-top:8px; }
  hr { margin:24px 0; border:none; border-top:1px solid #ddd; }
  .conn-box { border:1px solid #ddd; border-radius:6px; padding:10px 12px; margin:14px 0 0 0;
              background:#fafafa; font-size:0.95em; }
  .saved-tag { color:#2e7d32; font-weight:bold; }
  .open-tag  { color:#c62828; font-weight:bold; }
  .switch-row { display:flex; align-items:center; gap:8px; font-weight:normal; cursor:pointer; }
  .switch-row input { width:auto; margin:0; }
  .switch-note { color:#666; font-size:0.9em; margin:6px 0 0 0; }
</style>
</head><body>
<nav>
  <a href='/firebase'>Firebase</a> &middot;
  <a href='/credentials'>Dashboard login</a> &middot;
  <a href='/power-saving'>Power saving</a> &middot;
  <a href='/update'>OTA update</a> &middot;
  <a href='/health'>Device health</a> &middot;
  <a href='/espnow'>ESP-NOW Hub</a>
</nav>
<h2>WiFi Networks</h2>
<div id='conn-status' class='conn-box'>Checking connection...</div>
<ul id='wifi-list'>%WIFI_ROWS%</ul>

<hr>
<h3>Preferred WiFi (auto-switch)</h3>
<form id='prefForm'>
  <label for='prefSsid'>If this saved network appears in range, switch to it even while connected to another WiFi</label>
  <select id='prefSsid' name='ssid' style='width:100%;padding:8px;font-size:16px;margin-top:6px;'>
    %PREFERRED_OPTIONS%
  </select>
  <input type='submit' value='Save preferred WiFi'>
</form>

<hr>
<h3>Connect to free WiFi</h3>
<label class='switch-row'>
  <input type='checkbox' id='openFallbackToggle'>
  Automatically join an open (password-free) network if none of the ones above are in range
</label>
<div class='switch-note'>
  Off means the board just stays disconnected in that situation instead -- safer anywhere an open
  network nearby might not be one you control.
</div>

<hr>
<h3>Add a network</h3>
<form id='addForm'>
  <label for='ssid'>Network name (SSID)</label>
  <input type='text' id='ssid' name='ssid' autocomplete='off' autocapitalize='off' maxlength='32' required>

  <label for='password'>Password (leave blank for an open network)</label>
  <input type='password' id='password' name='password' autocomplete='off' minlength='8' maxlength='63'>

  <details>
    <summary>Advanced: static IP (optional)</summary>
    <div class='ip-grid'>
      <label for='ip'>Device IP</label>
      <input type='text' id='ip' name='ip' placeholder='e.g. 192.168.1.50' autocomplete='off'>
      <label for='gateway'>Gateway</label>
      <input type='text' id='gateway' name='gateway' placeholder='e.g. 192.168.1.1' autocomplete='off'>
      <label for='subnet'>Subnet mask</label>
      <input type='text' id='subnet' name='subnet' placeholder='e.g. 255.255.255.0' autocomplete='off'>
      <label for='dns'>DNS (optional, defaults to gateway)</label>
      <input type='text' id='dns' name='dns' placeholder='optional' autocomplete='off'>
    </div>
  </details>

  <input type='submit' value='Save network'>
</form>
<div id='status'></div>
<script>
// Small helper so an SSID containing HTML-special characters can't do
// anything unexpected when dropped into innerHTML below -- same reasoning
// as htmlEscape() on the device side, just needed client-side too since
// this box is filled in by JS rather than rendered at page-load time.
function escapeHtml(s) {
  var div = document.createElement('div');
  div.textContent = s;
  return div.innerHTML;
}

function refreshConnStatus() {
  var box = document.getElementById('conn-status');
  var xhr = new XMLHttpRequest();
  xhr.open('GET', '/wifi/status?_=' + Date.now(), true);
  xhr.timeout = 4000;
  xhr.addEventListener('load', function () {
    if (xhr.status !== 200) { box.textContent = 'Could not check connection status.'; return; }
    var d;
    try { d = JSON.parse(xhr.responseText); } catch (err) { return; }

    document.getElementById('openFallbackToggle').checked = !!d.openFallbackEnabled;

    if (!d.connected) {
      box.innerHTML = '<strong>Not connected</strong> to any WiFi right now.';
      return;
    }
    var tag = d.isSaved
      ? '<span class="saved-tag">one of your saved networks</span>'
      : '<span class="open-tag">an open network \u2014 not password protected</span>';
    box.innerHTML = 'Connected to <strong>' + escapeHtml(d.ssid) + '</strong> (' + tag + ')' +
      ' &middot; ' + escapeHtml(d.ip) + ' &middot; signal ' + d.rssi + ' dBm';
  });
  xhr.addEventListener('error', function () { box.textContent = 'Could not check connection status.'; });
  xhr.addEventListener('timeout', function () { box.textContent = 'Could not check connection status.'; });
  xhr.send();
}
refreshConnStatus();
setInterval(refreshConnStatus, 8000);

document.getElementById('prefForm').addEventListener('submit', function (e) {
  e.preventDefault();
  var sel = document.getElementById('prefSsid');
  var btn = e.target.querySelector('input[type=submit]');
  var status = document.getElementById('status');
  sel.disabled = true; btn.disabled = true;
  status.className = 'busy'; status.textContent = 'Saving preferred WiFi...';

  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/wifi/preferred', true);
  xhr.timeout = 8000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    if (ok) { setTimeout(function () { window.location.reload(); }, 700); }
    else { sel.disabled = false; btn.disabled = false; }
  });
  xhr.addEventListener('error', function () {
    status.className = 'fail'; status.textContent = 'Connection lost -- NOT saved.';
    sel.disabled = false; btn.disabled = false;
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail'; status.textContent = 'Request timed out -- NOT saved.';
    sel.disabled = false; btn.disabled = false;
  });
  xhr.send('ssid=' + encodeURIComponent(sel.value));
});

document.getElementById('openFallbackToggle').addEventListener('change', function () {
  var checkbox = this;
  var status = document.getElementById('status');
  checkbox.disabled = true;
  status.className = 'busy';
  status.textContent = 'Saving...';

  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/wifi/open-fallback', true);
  xhr.timeout = 8000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    checkbox.disabled = false;
    if (!ok) checkbox.checked = !checkbox.checked; // revert on failure
  });
  xhr.addEventListener('error', function () {
    status.className = 'fail';
    status.textContent = 'Connection lost -- setting NOT saved. Check WiFi and try again.';
    checkbox.disabled = false;
    checkbox.checked = !checkbox.checked;
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail';
    status.textContent = 'Request timed out -- setting NOT saved. Try again.';
    checkbox.disabled = false;
    checkbox.checked = !checkbox.checked;
  });
  xhr.send('enabled=' + (checkbox.checked ? '1' : '0'));
});

document.getElementById('addForm').addEventListener('submit', function (e) {
  e.preventDefault();
  var form = e.target;
  var status = document.getElementById('status');
  var ssid = document.getElementById('ssid').value.trim();
  if (!ssid) return;

  var body = 'ssid=' + encodeURIComponent(ssid) +
    '&password=' + encodeURIComponent(document.getElementById('password').value) +
    '&ip=' + encodeURIComponent(document.getElementById('ip').value.trim()) +
    '&gateway=' + encodeURIComponent(document.getElementById('gateway').value.trim()) +
    '&subnet=' + encodeURIComponent(document.getElementById('subnet').value.trim()) +
    '&dns=' + encodeURIComponent(document.getElementById('dns').value.trim());

  var fields = form.querySelectorAll('input');
  fields.forEach(function (el) { el.disabled = true; });
  status.className = 'busy';
  status.textContent = 'Saving...';

  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/wifi', true);
  xhr.timeout = 10000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    if (ok && xhr.responseText.indexOf('restarting') !== -1) {
      pollForReboot(status);
    } else if (ok) {
      setTimeout(function () { window.location.reload(); }, 800);
    } else {
      fields.forEach(function (el) { el.disabled = false; });
    }
  });
  xhr.addEventListener('error', function () {
    status.className = 'fail';
    status.textContent = 'Connection lost while saving -- check the device is still on WiFi.';
    fields.forEach(function (el) { el.disabled = false; });
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail';
    status.textContent = 'Request timed out -- the device may be busy or unreachable. Try again.';
    fields.forEach(function (el) { el.disabled = false; });
  });
  xhr.send(body);
});

document.getElementById('wifi-list').addEventListener('click', function (e) {
  if (!e.target.classList.contains('remove-btn')) return;
  var btn = e.target;
  var ssid = btn.getAttribute('data-ssid');
  if (!window.confirm('Remove "' + ssid + '"? The device will restart to apply this.')) return;

  var status = document.getElementById('status');
  btn.disabled = true;
  status.className = 'busy';
  status.textContent = 'Removing...';

  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/wifi/remove', true);
  xhr.timeout = 10000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    if (ok) { pollForReboot(status); } else { btn.disabled = false; }
  });
  xhr.addEventListener('error', function () {
    status.className = 'fail';
    status.textContent = 'Connection lost while removing -- it may or may not have been removed. Reload to check.';
    btn.disabled = false;
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail';
    status.textContent = 'Request timed out -- try again.';
    btn.disabled = false;
  });
  xhr.send('index=' + encodeURIComponent(btn.getAttribute('data-index')));
});

// Same reboot-polling approach as the OTA update page.
function pollForReboot(status) {
  var elapsed = 0, STEP_MS = 2000, MAX_MS = 60000;
  function attempt() {
    var ping = new XMLHttpRequest();
    ping.open('GET', '/?_=' + Date.now(), true);
    ping.timeout = 2000;
    ping.onload = function () {
      if (ping.status === 200) {
        status.className = 'ok';
        status.textContent = 'Device is back online \u2014 reloading...';
        setTimeout(function () { window.location.reload(); }, 1000);
      } else {
        scheduleRetry();
      }
    };
    ping.onerror = scheduleRetry;
    ping.ontimeout = scheduleRetry;
    ping.send();
  }
  function scheduleRetry() {
    elapsed += STEP_MS;
    if (elapsed >= MAX_MS) {
      status.className = 'fail';
      status.textContent = 'Device hasn\u2019t come back online yet \u2014 check it manually.';
      return;
    }
    setTimeout(attempt, STEP_MS);
  }
  setTimeout(attempt, 6000);
}
</script>
</body></html>
)rawliteral";

const char* credentialsPage = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<style>
  body { font-family: sans-serif; max-width: 420px; margin: 40px auto; padding: 0 16px; }
  #status { margin-top:14px; font-weight:bold; min-height:1.2em; }
  .ok   { color:#2e7d32; }
  .fail { color:#c62828; }
  .busy { color:#555; }
  input[type=text], input[type=password] { width:100%; box-sizing:border-box; padding:8px; font-size:16px; margin-top:6px; }
  input[type=submit] { margin-top:14px; }
  label { display:block; margin-top:12px; }
</style>
</head><body>
<nav>
  <a href='/wifi'>WiFi networks</a> &middot;
  <a href='/firebase'>Firebase</a> &middot;
  <a href='/power-saving'>Power saving</a> &middot;
  <a href='/update'>OTA update</a> &middot;
  <a href='/health'>Device health</a> &middot;
  <a href='/espnow'>ESP-NOW Hub</a>
</nav>
<h2>Dashboard Login</h2>
<p>This is the username/password for every protected page here, including this one.</p>
<form id='credForm'>
  <label for='user'>New username</label>
  <input type='text' id='user' name='user' autocomplete='off' autocapitalize='off' maxlength='64' required>

  <label for='pass'>New password (8+ characters)</label>
  <input type='password' id='pass' name='pass' autocomplete='new-password' minlength='8' maxlength='64' required>

  <label for='pass2'>Confirm new password</label>
  <input type='password' id='pass2' autocomplete='new-password' minlength='8' maxlength='64' required>

  <input type='submit' value='Save login'>
</form>
<div id='status'></div>
<script>
document.getElementById('credForm').addEventListener('submit', function (e) {
  e.preventDefault();
  var form = e.target;
  var status = document.getElementById('status');
  var user = document.getElementById('user').value.trim();
  var pass = document.getElementById('pass').value;
  var pass2 = document.getElementById('pass2').value;

  if (!user) {
    status.className = 'fail';
    status.textContent = 'Username cannot be blank.';
    return;
  }
  if (pass.length < 8) {
    status.className = 'fail';
    status.textContent = 'Password must be at least 8 characters.';
    return;
  }
  if (pass !== pass2) {
    status.className = 'fail';
    status.textContent = 'Passwords do not match.';
    return;
  }

  var fields = form.querySelectorAll('input');
  fields.forEach(function (el) { el.disabled = true; });
  status.className = 'busy';
  status.textContent = 'Saving...';

  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/credentials', true);
  xhr.timeout = 8000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    fields.forEach(function (el) { el.disabled = false; });
    if (ok) {
      document.getElementById('pass').value = '';
      document.getElementById('pass2').value = '';
      status.textContent += ' You may be asked to log in again with the new details.';
    }
  });
  xhr.addEventListener('error', function () {
    status.className = 'fail';
    status.textContent = 'Connection lost -- login was NOT changed. Check WiFi and try again.';
    fields.forEach(function (el) { el.disabled = false; });
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail';
    status.textContent = 'Request timed out -- login was NOT changed. Try again.';
    fields.forEach(function (el) { el.disabled = false; });
  });
  xhr.send('user=' + encodeURIComponent(user) + '&pass=' + encodeURIComponent(pass));
});
</script>
</body></html>
)rawliteral";

// %FB_HOST% and %MASKED_FB_AUTH% are filled in server-side (see the GET
// /firebase handler) before this is sent -- the raw auth token itself is
// never embedded in the page source, same reasoning as syncCodePage above.
const char* firebasePage = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<style>
  body { font-family: sans-serif; max-width: 420px; margin: 40px auto; padding: 0 16px; }
  #status { margin-top:14px; font-weight:bold; min-height:1.2em; }
  .ok   { color:#2e7d32; }
  .fail { color:#c62828; }
  .busy { color:#555; }
  input[type=text], input[type=password] { width:100%; box-sizing:border-box; padding:8px; font-size:16px; margin-top:6px; }
  input[type=submit] { margin-top:14px; }
  label { display:block; margin-top:12px; }
  .checkbox-row { display:flex; align-items:center; gap:8px; margin-top:14px; }
  .checkbox-row label { display:inline; margin-top:0; }
  code { background:#eee; padding:2px 6px; border-radius:4px; }
  small { color:#666; }
</style>
</head><body>
<nav>
  <a href='/wifi'>WiFi networks</a> &middot;
  <a href='/credentials'>Dashboard login</a> &middot;
  <a href='/power-saving'>Power saving</a> &middot;
  <a href='/update'>OTA update</a> &middot;
  <a href='/health'>Device health</a> &middot;
  <a href='/espnow'>ESP-NOW Hub</a>
</nav>
<h2>Firebase Realtime Database</h2>
<p>Current auth token: <code>%MASKED_FB_AUTH%</code></p>
<form id='fbForm'>
  <label for='host'>Database host (no https://, no path)</label>
  <input type='text' id='host' name='host' value='%FB_HOST%' autocomplete='off' autocapitalize='off' required>

  <label for='auth'>New auth token</label>
  <input type='password' id='auth' name='auth' autocomplete='off'>
  <small>Leave blank to keep the current token. Check the box below to remove it entirely instead.</small>

  <div class='checkbox-row'>
    <input type='checkbox' id='clearAuth' name='clear_auth'>
    <label for='clearAuth'>Remove auth token (use open database rules)</label>
  </div>

  <input type='submit' value='Save'>
</form>
<div id='status'></div>
<script>
document.getElementById('fbForm').addEventListener('submit', function (e) {
  e.preventDefault();
  var form = e.target;

  var host   = document.getElementById('host').value.trim();
  var auth   = document.getElementById('auth').value;
  var clear  = document.getElementById('clearAuth').checked;
  var status = document.getElementById('status');
  if (!host) {
    status.className = 'fail';
    status.textContent = 'Database host cannot be blank.';
    return;
  }

  var fields = form.querySelectorAll('input');
  fields.forEach(function (el) { el.disabled = true; });
  status.className = 'busy';
  status.textContent = 'Saving...';

  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/firebase', true);
  xhr.timeout = 8000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');

  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    if (ok) {
      document.getElementById('auth').value = '';
      document.getElementById('clearAuth').checked = false;
      setTimeout(function () { window.location.reload(); }, 800);
    } else {
      fields.forEach(function (el) { el.disabled = false; });
    }
  });

  xhr.addEventListener('error', function () {
    status.className = 'fail';
    status.textContent = 'Connection lost -- settings NOT saved. Check WiFi and try again.';
    fields.forEach(function (el) { el.disabled = false; });
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail';
    status.textContent = 'Request timed out -- settings NOT saved. Try again.';
    fields.forEach(function (el) { el.disabled = false; });
  });

  xhr.send('host=' + encodeURIComponent(host) +
    '&auth=' + encodeURIComponent(auth) +
    '&clear_auth=' + (clear ? '1' : '0'));
});
</script>
</body></html>
)rawliteral";

// %CONTENT% is filled in server-side by buildPowerSavingContentHtml().
const char* powerSavingPage = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<title>Power Saving</title>
<style>
  body { font-family: sans-serif; max-width: 520px; margin: 40px auto; padding: 0 16px; color:#222; }
  #status { margin-top:14px; font-weight:bold; min-height:1.2em; }
  .ok   { color:#2e7d32; }
  .fail { color:#c62828; }
  .busy { color:#555; }
  .mode-card { display:block; border:1px solid #ddd; border-radius:8px; padding:12px 14px;
               margin:10px 0; cursor:pointer; }
  .mode-card.active { border-color:#1565c0; background:#f3f8ff; }
  .mode-title { font-weight:bold; }
  .mode-meta { color:#555; font-size:0.88em; margin-top:4px; line-height:1.4; }
  input[type=submit] { margin-top:14px; padding:9px 18px; border:none; border-radius:6px;
                       background:#1565c0; color:#fff; font-size:15px; cursor:pointer; }
  input[type=submit]:disabled { opacity:0.5; cursor:default; }
  nav { font-size:0.9em; margin-bottom:14px; }
  a { color:#1565c0; }
</style>
</head><body>
<nav>
  <a href='/wifi'>WiFi networks</a> &middot;
  <a href='/firebase'>Firebase</a> &middot;
  <a href='/credentials'>Dashboard login</a> &middot;
  <a href='/update'>OTA update</a> &middot;
  <a href='/health'>Device health</a> &middot;
  <a href='/espnow'>ESP-NOW Hub</a>
</nav>
<h2>Power Saving</h2>
%CONTENT%
<div id='status'></div>
<script>
var form = document.getElementById('modeForm');
if (form) {
  form.addEventListener('submit', function (e) {
    e.preventDefault();
    var selected = document.querySelector("input[name=mode]:checked");
    if (!selected) return;
    var mode = selected.value;
    var status = document.getElementById('status');
    var els = form.querySelectorAll('input');
    els.forEach(function (el) { el.disabled = true; });
    status.className = 'busy';
    status.textContent = 'Applying power mode...';

    var xhr = new XMLHttpRequest();
    xhr.open('POST', '/power-saving', true);
    xhr.timeout = 8000;
    xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
    xhr.addEventListener('load', function () {
      var ok = xhr.status === 200;
      status.className = ok ? 'ok' : 'fail';
      status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
      if (ok && mode !== 'high') {
        setTimeout(function () { window.location.reload(); }, 700);
      } else {
        els.forEach(function (el) { el.disabled = false; });
      }
    });
    xhr.addEventListener('error', function () {
      status.className = 'fail';
      status.textContent = 'Connection lost -- reload to check active mode.';
      els.forEach(function (el) { el.disabled = false; });
    });
    xhr.addEventListener('timeout', function () {
      status.className = 'fail';
      status.textContent = 'Request timed out -- reload to check active mode.';
      els.forEach(function (el) { el.disabled = false; });
    });
    xhr.send('mode=' + encodeURIComponent(mode));
  });
}
</script>
</body></html>
)rawliteral";

const char* healthPage = R"rawliteral(<!DOCTYPE html>
<html>
<head>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<title>Device Health</title>
<style>
  body { font-family: -apple-system, BlinkMacSystemFont, sans-serif; max-width: 480px;
         margin: 20px auto; padding: 0 14px; color: #222; }
  h2 { margin-bottom: 4px; }
  .subtitle { color: #666; font-size: 0.9em; margin: 0 0 14px 0; }
  .health-row { display: flex; align-items: center; justify-content: space-between;
                gap: 12px; border: 1px solid #ddd; border-radius: 8px;
                padding: 12px 14px; margin: 10px 0; }
  .health-name { font-weight: 600; }
  .health-detail { color: #666; font-size: 0.85em; margin-top: 2px; }
  .badge { display: inline-block; padding: 4px 10px; border-radius: 12px;
           font-size: 0.85em; font-weight: bold; white-space: nowrap; flex-shrink: 0; }
  .badge-ok   { background: #e6f4ea; color: #1e7e34; }
  .badge-bad  { background: #fdecea; color: #c62828; }
  .badge-warn { background: #fff8e1; color: #8a6d00; }
  a { color: #1565c0; }
  .back-link { display: block; margin-top: 18px; }
  nav { font-size: 0.9em; margin-bottom: 14px; }
</style>
</head>
<body>
<nav>
  <a href='/wifi'>WiFi networks</a> &middot;
  <a href='/firebase'>Firebase</a> &middot;
  <a href='/credentials'>Dashboard login</a> &middot;
  <a href='/power-saving'>Power saving</a> &middot;
  <a href='/update'>OTA update</a> &middot;
  <a href='/espnow'>ESP-NOW Hub</a>
</nav>
<h2>Device Health</h2>
<div class='subtitle' id='pageSubtitle'>Refreshes automatically every few seconds.</div>

<div class='health-row'>
  <div>
    <div class='health-name'>Cloud &mdash; Firebase</div>
    <div class='health-detail' id='fb-detail'>Checking...</div>
  </div>
  <span class='badge' id='fb-badge'>...</span>
</div>

<div class='health-row'>
  <div>
    <div class='health-name'>RTC (clock)</div>
    <div class='health-detail' id='rtc-detail'>Checking...</div>
  </div>
  <span class='badge' id='rtc-badge'>...</span>
</div>

<div class='health-row'>
  <div>
    <div class='health-name'>DHT22 (temp/humidity)</div>
    <div class='health-detail' id='dht-detail'>Checking...</div>
  </div>
  <span class='badge' id='dht-badge'>...</span>
</div>

<div class='health-row'>
  <div>
    <div class='health-name'>Power mode</div>
    <div class='health-detail' id='power-detail'>Checking...</div>
  </div>
  <span class='badge' id='power-badge'>...</span>
</div>

<div class='health-row'>
  <div>
    <div class='health-name'>OTA partition slot</div>
    <div class='health-detail' id='ota-detail'>Checking...</div>
  </div>
  <span class='badge' id='ota-badge'>...</span>
</div>

<a class='back-link' href='/'>&larr; Back</a>

<script>
function setBadge(id, text, cls) {
  var el = document.getElementById(id);
  el.textContent = text;
  el.className = 'badge ' + cls;
}
function setDetail(id, text) {
  document.getElementById(id).textContent = text;
}
function fmtAgo(sec) {
  if (sec === null || sec === undefined) return 'never';
  if (sec < 60) return sec + 's ago';
  if (sec < 3600) return Math.floor(sec / 60) + 'm ago';
  return Math.floor(sec / 3600) + 'h ago';
}

function refreshHealth() {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', '/health/status?_=' + Date.now(), true);
  xhr.timeout = 4000;
  xhr.addEventListener('load', function () {
    if (xhr.status !== 200) return;
    var d;
    try { d = JSON.parse(xhr.responseText); } catch (e) { return; }

    if (!d.wifiConnected) {
      setBadge('fb-badge', 'No WiFi', 'badge-bad');
      setDetail('fb-detail', 'Not connected to WiFi.');
    } else {
      if (!d.firebase.attempted) {
        setBadge('fb-badge', 'No data yet', 'badge-warn');
        setDetail('fb-detail', 'No upload attempted yet this boot.');
      } else if (d.firebase.ok) {
        setBadge('fb-badge', 'OK', 'badge-ok');
        setDetail('fb-detail', 'Last upload succeeded ' + fmtAgo(d.firebase.secondsAgo) + '.');
      } else {
        setBadge('fb-badge', 'Failing', 'badge-bad');
        setDetail('fb-detail', 'Last attempt failed, ' + fmtAgo(d.firebase.secondsAgo) + '.');
      }

    }

    var rtcInfo = d.rtc.diag ? (' (' + d.rtc.diag + ')') : '';
    if (!d.rtc.present) {
      setBadge('rtc-badge', 'Not found', 'badge-bad');
      setDetail('rtc-detail', 'No RTC detected on I2C' + rtcInfo + '.');
    } else if (!d.rtc.timeValid) {
      setBadge('rtc-badge', 'Unset', 'badge-warn');
      setDetail('rtc-detail', 'Present, but clock unset' + rtcInfo + '.');
    } else {
      setBadge('rtc-badge', 'OK', 'badge-ok');
      setDetail('rtc-detail', 'Present and keeping time' + rtcInfo + '.');
    }

    if (!d.dht.everRead) {
      setBadge('dht-badge', 'No data yet', 'badge-bad');
      setDetail('dht-detail', 'No successful reading yet this boot -- check wiring.');
    } else if (d.dht.stale) {
      setBadge('dht-badge', 'Stale', 'badge-bad');
      setDetail('dht-detail', 'Last good reading ' + fmtAgo(d.dht.secondsAgo) + ' -- check wiring.');
    } else {
      setBadge('dht-badge', 'OK', 'badge-ok');
      var reading = (d.dht.temp !== null ? d.dht.temp.toFixed(1) + '\u00b0C' : '--') +
                    ' / ' + (d.dht.hum !== null ? d.dht.hum.toFixed(0) + '%' : '--');
      setDetail('dht-detail', reading + ' (' + fmtAgo(d.dht.secondsAgo) + ')');
    }

    if (d.power) {
      var pm = d.power.mode || 'normal';
      var label = pm.charAt(0).toUpperCase() + pm.slice(1);
      setBadge('power-badge', label, pm === 'normal' ? 'badge-ok' : 'badge-warn');
      setDetail('power-detail', d.power.cpuMhz + ' MHz \u00b7 read every ' + Math.round(d.power.readIntervalMs / 1000) + 's');
    }

    if (d.ota) {
      var slotKb = d.ota.slotKb || 0;
      var sketchKb = d.ota.sketchKb || 0;
      var okSlot = slotKb >= 1500;
      setBadge('ota-badge', okSlot ? (slotKb + ' KB') : (slotKb + ' KB (Small)'), okSlot ? 'badge-ok' : 'badge-warn');
      setDetail('ota-detail', 'App ' + sketchKb + ' KB / ' + slotKb + ' KB slot' + (okSlot ? ' \u00b7 OTA ready' : ' \u00b7 flash partitions.csv over USB'));
    }

    document.getElementById('pageSubtitle').textContent = 'Refreshes automatically every few seconds. Last updated ' + new Date().toLocaleTimeString() + '.';
  });
  xhr.addEventListener('error', function () {
    document.getElementById('pageSubtitle').textContent =
      'Connection lost -- showing the last known state from ' + new Date().toLocaleTimeString() + '. Retrying...';
  });
  xhr.addEventListener('timeout', function () {
    document.getElementById('pageSubtitle').textContent =
      'Device not responding (timed out) -- retrying...';
  });
  xhr.send();
}
refreshHealth();
setInterval(refreshHealth, 5000);
</script>
</body></html>
)rawliteral";
// Rate-limits repeated failed logins to this device's admin pages, to slow
// down password-guessing. Note what this does NOT protect against:
// credentials being sniffable on plain HTTP -- that needs a server-side TLS
// cert, which this sketch doesn't have and can't safely generate on its own.
// It only blunts brute-forcing the password.
const char* updatePage = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<title>OTA Firmware Update</title>
<style>
  body { font-family: sans-serif; max-width: 480px; margin: 40px auto; padding: 0 16px; color:#222; }
  #status { margin-top:14px; font-weight:bold; min-height:1.2em; }
  .ok   { color:#2e7d32; }
  .fail { color:#c62828; }
  .busy { color:#555; }
  input[type=text], input[type=file] { width:100%; box-sizing:border-box; padding:8px; font-size:15px; margin-top:6px; }
  input[type=submit] { margin-top:12px; padding:9px 16px; border:none; border-radius:6px; background:#1565c0; color:#fff; font-size:15px; cursor:pointer; }
  input:disabled { opacity:0.5; }
  label { display:block; margin-top:10px; font-size:0.95em; }
  hr { margin:24px 0; border:none; border-top:1px solid #ddd; }
  nav { font-size:0.9em; margin-bottom:14px; }
  a { color:#1565c0; }
  small { color:#666; display:block; margin-top:4px; }
</style>
</head><body>
<nav>
  <a href='/wifi'>WiFi networks</a> &middot;
  <a href='/firebase'>Firebase</a> &middot;
  <a href='/credentials'>Dashboard login</a> &middot;
  <a href='/power-saving'>Power saving</a> &middot;
  <a href='/health'>Device health</a> &middot;
  <a href='/espnow'>ESP-NOW Hub</a>
</nav>
<h2>OTA Firmware Update</h2>
<p><small>Available OTA slot: <b>%OTA_SLOT_KB% KB</b> (use custom 1.66 MB OTA / 640 KB LittleFS partition (partitions.csv) for plenty of headroom)</small></p>

<h3>1. Pull from GitHub Pages / HTTPS URL</h3>
<form id='urlForm'>
  <label for='binUrl'>Firmware <code>.bin</code> URL (https://...)</label>
  <input type='text' id='binUrl' name='url' value='%OTA_BIN_URL%' placeholder='https://user.github.io/repo/firmware/latest.bin' autocomplete='off' required>
  <small>The ESP32 downloads the .bin directly over HTTPS and reboots automatically.</small>
  <input type='submit' value='Flash from URL'>
</form>

<hr>
<h3>2. Upload compiled <code>.bin</code> file manually</h3>
<form id='fileForm'>
  <label for='binFile'>Select compiled firmware (.bin)</label>
  <input type='file' id='binFile' name='update' accept='.bin' required>
  <input type='submit' value='Upload &amp; Flash'>
</form>

<div id='status'></div>
<pre id='otaLog' style='display:none;background:#111;color:#d6e2f0;font-family:monospace;font-size:12px;padding:12px;border-radius:8px;max-height:260px;overflow-y:auto;white-space:pre-wrap;margin-top:12px;line-height:1.45;'></pre>
<script>
// Allow Dashboard PWA to pass ?url=https://.../latest.bin for 1-tap flashing.
(function () {
  var params = new URLSearchParams(window.location.search);
  var qUrl = params.get('url');
  if (qUrl) document.getElementById('binUrl').value = qUrl;
})();

var logEl = document.getElementById('otaLog');
function clearLog() {
  logEl.style.display = 'block';
  logEl.textContent = '';
}
function appendLog(line) {
  logEl.style.display = 'block';
  var t = new Date().toLocaleTimeString([], { hour12: false });
  logEl.textContent += '[' + t + '] ' + line + '\n';
  logEl.scrollTop = logEl.scrollHeight;
}

function setBusy(busy) {
  document.querySelectorAll('input').forEach(function (el) { el.disabled = busy; });
}

function pollAfterReboot(status) {
  var elapsed = 0, step = 2500, maxMs = 60000;
  appendLog('Waiting for ESP32 to finish 5s solid-LED confirmation & reboot...');
  function ping() {
    var x = new XMLHttpRequest();
    x.open('GET', '/?_=' + Date.now(), true);
    x.timeout = 2000;
    x.onload = function () {
      if (x.status === 200) {
        status.className = 'ok';
        status.textContent = 'Device rebooted with new firmware! Reloading...';
        appendLog('ESP32 is back online! Reloading page...');
        setTimeout(function () { window.location.reload(); }, 1000);
      } else retry();
    };
    x.onerror = retry;
    x.ontimeout = retry;
    x.send();
  }
  function retry() {
    elapsed += step;
    if (elapsed >= maxMs) {
      status.className = 'fail';
      status.textContent = 'Device has not come back online yet -- check power/WiFi.';
      appendLog('Timed out waiting for ESP32 to come back online.');
      setBusy(false);
      return;
    }
    appendLog('Still waiting for reboot (' + Math.round(elapsed / 1000) + 's)...');
    setTimeout(ping, step);
  }
  setTimeout(ping, 7500);
}

document.getElementById('urlForm').addEventListener('submit', function (e) {
  e.preventDefault();
  var url = document.getElementById('binUrl').value.trim();
  if (!url) return;
  var status = document.getElementById('status');
  setBusy(true);
  clearLog();
  status.className = 'busy';
  status.textContent = 'Starting OTA pull...';
  appendLog('Sending URL to ESP32: ' + url);

  var xhr = new XMLHttpRequest();
  var seenLen = 0;
  function flushStream() {
    var txt = xhr.responseText || '';
    if (txt.length > seenLen) {
      var chunk = txt.slice(seenLen);
      seenLen = txt.length;
      chunk.split('\n').forEach(function (line) {
        if (line.trim()) appendLog(line.trim());
      });
    }
  }
  xhr.open('POST', '/update-url', true);
  xhr.timeout = 120000;
  xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
  xhr.addEventListener('progress', flushStream);
  xhr.addEventListener('load', function () {
    flushStream();
    var all = xhr.responseText || '';
    var ok = xhr.status === 200 && all.indexOf('[OTA] DONE') !== -1;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = ok
      ? 'OTA succeeded! Blue LED solid for 5s, then rebooting...'
      : 'OTA failed -- see live log below.';
    if (ok) pollAfterReboot(status);
    else setBusy(false);
  });
  xhr.addEventListener('error', function () {
    flushStream();
    status.className = 'fail';
    status.textContent = 'Connection lost during update -- checking if device rebooted...';
    appendLog('Connection dropped during update -- probing ESP32...');
    pollAfterReboot(status);
  });
  xhr.addEventListener('timeout', function () {
    flushStream();
    status.className = 'fail';
    status.textContent = 'Update timed out -- check Serial or /health.';
    appendLog('Request timed out after 120s.');
    setBusy(false);
  });
  xhr.send('url=' + encodeURIComponent(url));
});

document.getElementById('fileForm').addEventListener('submit', function (e) {
  e.preventDefault();
  var fileInput = document.getElementById('binFile');
  if (!fileInput.files || !fileInput.files.length) return;
  var file = fileInput.files[0];
  var status = document.getElementById('status');
  var fd = new FormData();
  fd.append('update', file);

  setBusy(true);
  clearLog();
  status.className = 'busy';
  status.textContent = 'Uploading firmware (0%)...';
  appendLog('Starting upload: ' + file.name + ' (' + (file.size / 1024).toFixed(1) + ' KB)');

  var lastPct = -10;
  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/update', true);
  xhr.timeout = 120000;
  xhr.upload.addEventListener('progress', function (ev) {
    if (ev.lengthComputable) {
      var pct = Math.round(ev.loaded * 100 / ev.total);
      status.textContent = 'Uploading & flashing (' + pct + '%)...';
      if (pct >= lastPct + 10 || pct === 100) {
        lastPct = pct;
        appendLog('Uploading to ESP32: ' + pct + '% (' + Math.round(ev.loaded / 1024) + ' / ' + Math.round(ev.total / 1024) + ' KB)');
      }
      if (pct === 100) appendLog('Upload sent -- ESP32 is verifying flash image...');
    }
  });
  xhr.addEventListener('load', function () {
    var ok = xhr.status === 200;
    status.className = ok ? 'ok' : 'fail';
    status.textContent = xhr.responseText || ('Failed (HTTP ' + xhr.status + ').');
    appendLog('ESP32: ' + (xhr.responseText || ('HTTP ' + xhr.status)));
    if (ok) pollAfterReboot(status);
    else setBusy(false);
  });
  xhr.addEventListener('error', function () {
    status.className = 'fail';
    status.textContent = 'Upload interrupted -- check WiFi and try again.';
    appendLog('Upload interrupted (network error).');
    setBusy(false);
  });
  xhr.addEventListener('timeout', function () {
    status.className = 'fail';
    status.textContent = 'Upload timed out.';
    appendLog('Upload timed out after 120s.');
    setBusy(false);
  });
  xhr.send(fd);
});
</script>
</body></html>
)rawliteral";

int otaFailedAttempts = 0;
bool otaLockoutActive = false;
unsigned long otaLockoutStart = 0;
const int OTA_MAX_ATTEMPTS = 5;
const unsigned long OTA_LOCKOUT_MS = 60000;

bool otaLockedOut() {
  if (!otaLockoutActive) return false;
  if (millis() - otaLockoutStart >= OTA_LOCKOUT_MS) {
    otaLockoutActive = false;
    return false;
  }
  return true;
}

void otaRegisterAuthFailure() {
  otaFailedAttempts++;
  if (otaFailedAttempts >= OTA_MAX_ATTEMPTS) {
    otaLockoutActive = true;
    otaLockoutStart = millis();
    otaFailedAttempts = 0;
    Serial.println("OTA: too many failed auth attempts -- locked out for 60s");
  }
}

// Shared gate for every protected page (/sync-code, /wifi, /credentials,
// /firebase, /power-saving, /power-presets): checks the lockout, checks the
// current (possibly web-changed) username/password, and on failure sends
// whatever response the caller needs (429 or a 401 challenge) itself -- so a
// handler can just do "if (!requireAdminAuth()) return;" and nothing else.
// Renamed from requireOtaAuth() per spec Decision #1 -- now that OTA is
// gone, this gates ordinary admin pages, not an update flow, so the old
// name was misleading (behavior is unchanged). Uses currentOtaUser/
// currentOtaPass rather than the OTA_USERNAME_DEFAULT/OTA_PASSWORD_DEFAULT
// macros directly, so a credential change from /credentials takes effect on
// the very next request, no restart needed.
bool requireAdminAuth() {
  if (otaLockedOut()) {
    server.send(429, "text/plain", "Too many failed attempts -- try again shortly.");
    return false;
  }
  if (!server.authenticate(currentOtaUser.c_str(), currentOtaPass.c_str())) {
    // Only count as a failed login when the browser actually sent credentials,
    // not on the initial unauthenticated challenge that triggers the login popup.
    if (server.hasHeader("Authorization")) {
      otaRegisterAuthFailure();
    }
    server.requestAuthentication();
    return false;
  }
  otaFailedAttempts = 0;
  return true;
}

bool  fsReady   = false;
float lastTemp  = NAN;
float lastHum   = NAN;

// ---------------- Health tracking, for the /health page ----------------
// Plain bool/unsigned long/float globals -- safe to read from any core
// without a lock, same reasoning used throughout this file for small values
// (see settingsMutex's comment for the contrast: that one's specifically
// about Strings, which DO need one). Written from core 0
// (sensorUploadTask/ledgerUploadTask), read from core 1 (the /health page).
bool lastFirebaseUploadOk = false;
unsigned long lastFirebaseAttemptMillis = 0; // 0 = no attempt yet this boot
unsigned long lastFirebaseSuccessMillis = 0; // 0 = no successful upload yet this boot --
                                              // used by wifiMaintenanceTask's zombie-connection
                                              // watchdog (see there) to tell "genuinely still
                                              // connected" apart from "WiFi.status() says
                                              // connected but this AP is actually gone"
unsigned long lastGoodDhtReadMillis = 0;     // 0 = no successful read yet this boot

// Cached from the last actual rtcHasValidTime() I2C check (setup()'s boot
// check, and syncTimeSources()'s periodic recheck) rather than the /health
// page calling rtcHasValidTime() itself fresh -- that would be a brand new
// cross-core I2C access (core 1's HTTP handler vs. core 0's
// wifiMaintenanceTask, which is what now calls syncTimeSources()), and I2C
// transactions aren't safe to run concurrently from two cores. Reusing the
// result of a call that already exists avoids adding a new one.
bool rtcTimeValid = false;

// ---------------- Filesystem mount safety ----------------
// LittleFS.begin(true) will silently FORMAT the whole partition if a normal
// mount fails -- wiping the WiFi network list, the queued sensor readings,
// and any not-yet-uploaded study session events. That's the right behavior
// on a genuinely fresh device (nothing to lose), but wrong on one that's
// already had a working filesystem: a single unclean power loss (very
// plausible on a battery/hotspot-powered device away from a wall outlet)
// can leave LittleFS's internal state torn enough that the next mount
// fails, and auto-formatting at that point destroys real data instead of
// just recovering from "never initialized." This flag -- kept in NVS, a
// completely separate flash partition from LittleFS, so it survives even a
// LittleFS wipe -- is how setup() tells the two cases apart. Uses its own
// tiny Preferences handle rather than the shared syncCodePrefs, since it
// needs to be readable before anything else in setup() has run.
bool fsHasMountedBefore() {
  Preferences p;
  p.begin("roomlogger", /*readOnly=*/true);
  bool ok = p.getBool("fs_ok_once", false);
  p.end();
  return ok;
}
void markFsMountedOnce() {
  Preferences p;
  p.begin("roomlogger", /*readOnly=*/false);
  p.putBool("fs_ok_once", true);
  p.end();
}

// ---------------- Blue status LED ----------------
// Assumption: blue LED wired to GPIO2, active-HIGH (HIGH = lit). If yours is
// on a different pin, or wired active-LOW, this is the only line to change.
const int LED_PIN = 2;

const int NORMAL_CPU_MHZ       = 160;
const int POWER_SAVING_CPU_MHZ = 80;

volatile PowerMode powerMode = POWER_NORMAL;
// In POWER_HIGH, WiFi is duty-cycled: off for HIGH_POWER_SLEEP_MS, then on for
// HIGH_POWER_WAKE_WINDOW_MS so queued readings drain and the web UI is reachable.
volatile bool highPowerWifiAwake = true;
unsigned long highPowerSleepStartMs = 0;
unsigned long highPowerWakeStartMs  = 0;
volatile bool statusPublishRequested = false;
volatile bool highPowerPendingSleep  = false;

volatile bool otaInProgress = false;
bool otaLedState = false;
unsigned long otaLedLastToggleMs = 0;

bool ledAvailableForStatus() {
  return powerMode == POWER_NORMAL && !otaInProgress;
}

void serviceOtaLed() {
  unsigned long now = millis();
  if (now - otaLedLastToggleMs >= 200) {
    otaLedLastToggleMs = now;
    otaLedState = !otaLedState;
    digitalWrite(LED_PIN, otaLedState ? HIGH : LOW);
  }
}

// Registers every network in the live list (loadWifiNetworksFromDisk() must
// have already populated it) with WiFiMulti. It will connect to whichever
// configured network has the strongest signal in range, and will
// automatically hop to another one if the current AP drops.

// Whether the fallback below is allowed to run at all. Used to be a
// compile-time const you could only flip by reflashing; now it's a runtime
// setting toggled from the /wifi page (the "Connect to free WiFi" switch)
// and persisted in the same "roomlogger" Preferences namespace as the sync
// code/credentials/Firebase settings -- see loadOpenNetworkSetting()/
// saveOpenNetworkSetting() further down. Defaults to true (the old
// compile-time default) the very first time a device boots with no saved
// value yet.
bool allowOpenNetworkFallback = true;

// Last resort when none of the saved networks (WiFiMulti's list) are
// reachable: scan for nearby networks, and if any are open (no password at
// all -- not just one we don't have saved), join whichever one has the
// strongest signal instead of just sitting disconnected. Always tried AFTER
// wifiMulti.run() has already failed to find a known network -- a saved
// network is preferred over an unknown open one every time; this never
// competes with or interrupts an existing connection. Bypasses WiFiMulti
// entirely (it only ever tries pre-registered SSIDs) and talks to
// WiFi.begin() directly instead.
//
// Worth knowing before relying on this: it means the board will join ANY
// open network in range with no way to vet it first -- fine sitting on a
// home desk, worth switching the "Connect to free WiFi" toggle off on
// /wifi anywhere else an open network might belong to someone else, since
// sensor uploads would then be going out over a connection you don't control.
bool connectToAnyOpenNetwork() {
  if (!allowOpenNetworkFallback) return false;

  int count = WiFi.scanNetworks();
  if (count <= 0) {
    WiFi.scanDelete();
    return false;
  }

  int bestIndex = -1;
  int32_t bestRssi = -1000;
  for (int i = 0; i < count; i++) {
    if (WiFi.encryptionType(i) == WIFI_AUTH_OPEN && WiFi.RSSI(i) > bestRssi) {
      bestRssi = WiFi.RSSI(i);
      bestIndex = i;
    }
  }

  if (bestIndex < 0) {
    WiFi.scanDelete();
    return false;
  }

  String openSsid = WiFi.SSID(bestIndex);
  WiFi.scanDelete();

  Serial.println("No configured network reachable -- trying open network: " + openSsid);
  WiFi.begin(openSsid.c_str());

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(250);
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (!checkInternetReachable()) {
      Serial.println("Open network '" + openSsid + "' has no working internet (captive portal?) -- disconnecting.");
      WiFi.disconnect(false, false);
      return false;
    }
    Serial.println("Connected to open network with working internet: " + openSsid);
    return true;
  }
  return false;
}

// Brownout-loop survival shield: tracks consecutive ESP_RST_BROWNOUT resets in NVS.
// On >=2 consecutive brownouts, skips WiFi at boot and records offline at 80MHz (~30mA)
// with periodic 5dBm flush windows so weak batteries/USB rails never cause data loss.
volatile uint32_t consecBrownouts = 0;
volatile bool brownoutSurvivalMode = false;
volatile bool brownoutWifiAwake = false;
unsigned long brownoutPhaseStartMs = 0;
unsigned long brownoutWifiOnlineMs = 0;
bool wifiMultiInitialized = false;

void connectWiFi() {
  WiFi.persistent(false);      // prevent stale BSSID/channel caching across hotspot restarts
  WiFi.setAutoReconnect(true);
  WiFi.mode(WIFI_STA);
  // Nerf TX power immediately BEFORE any scan/association spike (prevents 350-400mA brownouts)
  WiFi.setTxPower((consecBrownouts >= 1 || brownoutSurvivalMode) ? WIFI_POWER_5dBm : WIFI_POWER_11dBm);
  esp_wifi_set_ps((consecBrownouts >= 1 || brownoutSurvivalMode) ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM);
  if (!wifiMultiInitialized) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      wifiMulti.addAP(wifiNetworks[i].ssid.c_str(), wifiNetworks[i].password.c_str());
    }
    wifiMultiInitialized = true;
  }
}

// Tracks which SSID we last set things up for, so this is only redone when
// the device actually switches (or reconnects to) a network -- not on every
// WiFi check. Cleared to "" on any disconnect, so a hotspot that drops and
// comes back on the SAME SSID but a DIFFERENT subnet (common on Android,
// which randomizes its hotspot subnet each time it's toggled on) still
// triggers a fresh setup instead of being skipped as "unchanged".
String lastConnectedSSID = "";
String lastPublishedIp = "";
volatile bool forceWifiSetupReset = false;
volatile bool restartWebServerRequested = false;
String lastProcessedCmdId = "";
String lastCmdResult = "";
String lastCmdStage = "idle";
String cloudOtaState = "idle";
String cloudOtaMsg = "";
bool staticIpWasActive = false;

bool onNetworkConnected() {
  if (forceWifiSetupReset) {
    lastConnectedSSID = "";
    forceWifiSetupReset = false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    lastConnectedSSID = "";  // force re-setup next time we connect
    return false;
  }

  String currentSSID = WiFi.SSID();
  String currentIp   = WiFi.localIP().toString();
  if (currentSSID == lastConnectedSSID && currentIp == lastPublishedIp && currentIp != "0.0.0.0") {
    return false;
  }
  lastConnectedSSID = currentSSID;

  bool hasStaticConfig = false;
  IPAddress targetIp, targetGw, targetSn, targetDns;
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (currentSSID != wifiNetworks[i].ssid) continue;
      if (wifiNetworks[i].staticIP != IPAddress(0, 0, 0, 0)) {
        hasStaticConfig = true;
        targetIp  = wifiNetworks[i].staticIP;
        targetGw  = wifiNetworks[i].gateway;
        targetSn  = wifiNetworks[i].subnet;
        targetDns = (wifiNetworks[i].dns == IPAddress(0, 0, 0, 0)) ? targetGw : wifiNetworks[i].dns;
      }
      break;
    }
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }

  bool staticIpApplied = false;
  if (hasStaticConfig) {
    if (WiFi.localIP() == targetIp) {
      staticIpApplied = true;
      staticIpWasActive = true;
    } else if (WiFi.config(targetIp, targetGw, targetSn, targetDns)) {
      delay(200);
      Serial.println("Static IP applied: " + targetIp.toString());
      staticIpApplied = true;
      staticIpWasActive = true;
    } else {
      Serial.println("Failed to apply static IP for " + currentSSID + " -- staying on DHCP-assigned address");
    }
  }

  // Only reset WiFi.config() back to DHCP when switching AWAY from a network
  // that previously had a static IP applied. Calling WiFi.config(0,0,0,0) on
  // an already-connected DHCP interface wipes the live lease to 0.0.0.0 and
  // restarts the DHCP client, breaking mDNS and status.json immediately after.
  if (!staticIpApplied && staticIpWasActive) {
    WiFi.config(IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0));
    staticIpWasActive = false;
    unsigned long waitStart = millis();
    while (WiFi.localIP() == IPAddress(0, 0, 0, 0) && millis() - waitStart < 3000) {
      delay(100);
    }
  }

  MDNS.end();
  if (MDNS.begin(MDNS_HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("Reachable at: http://" + String(MDNS_HOSTNAME) + ".local/");
  } else {
    Serial.println("mDNS responder failed to start");
  }

  lastPublishedIp = WiFi.localIP().toString();
  restartWebServerRequested = true;
  return true;
}


// TLS validation was previously implicit (http.begin(url) with a bare URL),
// which behaves differently across ESP32 core versions -- sometimes checked
// against a bundled root store, sometimes not checked at all. This makes the
// behavior explicit and consistent instead. Each call site builds its own
// WiFiClientSecure on the stack (rather than sharing one global instance)
// since these calls happen from both core 1 (loop()) and core 0
// (ledgerUploadTask) and a shared client wouldn't be safe to use from two
// tasks at once.
//
// To turn on real certificate validation: add a line like
//   #define ROOT_CA_CERT "-----BEGIN CERTIFICATE-----\n...\n-----END CERTIFICATE-----\n"
// to secrets.h (a PEM root cert covering *.firebaseio.com and
// *.workers.dev -- e.g. a current ISRG Root / Google Trust root); this file
// will pick it up automatically. Until then it falls back to setInsecure(),
// which is the same trust-on-first-use posture the sketch already had, just
// stated on purpose instead of left to chance.
bool tlsWarningPrinted = false;
void configureSecureClient(WiFiClientSecure& client) {
#ifdef ROOT_CA_CERT
  client.setCACert(ROOT_CA_CERT);
#else
  client.setInsecure();
  if (!tlsWarningPrinted) {
    Serial.println("TLS: certificate validation is OFF (setInsecure). Define ROOT_CA_CERT in secrets.h to turn it on.");
    tlsWarningPrinted = true;
  }
#endif
}

// Temporarily boosts CPU to 240 MHz during TLS handshakes or microsecond-critical DHT22
// bit-banging so 80 MHz Low/Medium power modes never starve Core 0 IDLE (Task Watchdog)
// or delay interrupts (Int Watchdog). Restores the power-mode clock on exit.
static portMUX_TYPE cpuBoostMux = portMUX_INITIALIZER_UNLOCKED;
static int cpuBoostRefCount = 0;

struct ScopedCpuBoost {
  ScopedCpuBoost() {
    bool needBoost = false;
    portENTER_CRITICAL(&cpuBoostMux);
    if (cpuBoostRefCount == 0) needBoost = true;
    cpuBoostRefCount++;
    portEXIT_CRITICAL(&cpuBoostMux);
    uint32_t maxBoostMhz = (consecBrownouts >= 1 || brownoutSurvivalMode) ? 80 : 160;
    if (needBoost && getCpuFrequencyMhz() < maxBoostMhz) {
      setCpuFrequencyMhz(maxBoostMhz);
    }
  }
  ~ScopedCpuBoost() {
    bool needRestore = false;
    portENTER_CRITICAL(&cpuBoostMux);
    if (cpuBoostRefCount > 0) cpuBoostRefCount--;
    if (cpuBoostRefCount == 0) needRestore = true;
    portEXIT_CRITICAL(&cpuBoostMux);
    if (needRestore) {
      uint32_t targetMhz = (consecBrownouts >= 1 || brownoutSurvivalMode) ? 80 : ((powerMode == POWER_NORMAL) ? 160 : 80);
      if (getCpuFrequencyMhz() != targetMhz) setCpuFrequencyMhz(targetMhz);
    }
  }
};


// Reports the device's current local IP + SSID to Firebase, so it can be
// found from any browser (even over cellular data) by checking
// https://<host>/status.json -- doesn't depend on mDNS support, which many
// Android versions still don't have for plain .local lookups.
//
// §3.3 also requires this extended with powerSavingActive, the current
// WiFi-on/off mode, and the three toggle states, so the dashboard can
// reflect live power-saving status. Called on every reconnect as before,
// plus now from enterPowerSaving()/exitPowerSaving()/the toggles handler
// whenever any of those five fields actually changes -- see the call sites
// there for why (a WiFi-on session doesn't reconnect when toggled, so
// nothing would otherwise trigger a fresh publish).
// Lightweight real-internet probe: resolves Firebase host via DNS and opens a
// short TCP connection on port 443. Catches dead hotspots and captive portals
// where WiFi.status() still claims WL_CONNECTED with no working internet.
bool checkInternetReachable() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (WiFi.localIP() == IPAddress(0, 0, 0, 0)) return false;

  String fbHost;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return true; // avoid false negative on lock contention
  fbHost = currentFirebaseHost;
  xSemaphoreGive(settingsMutex);

  // Strip optional :port for DNS/TCP check
  int colon = fbHost.indexOf(':');
  String bareHost = (colon >= 0) ? fbHost.substring(0, colon) : fbHost;
  IPAddress resolved;
  if (!WiFi.hostByName(bareHost.c_str(), resolved)) {
    return false;
  }
  WiFiClient probe;
  probe.setTimeout(3); // seconds
  bool ok = probe.connect(resolved, 443, 3000); // 3000ms connect timeout
  if (ok) probe.stop();
  return ok;
}

// ---------------- Battery-run & Telemetry Tracker (NVS persisted) ----------------
// Tracks active session uptime, per-power-mode time, WiFi connected/disconnected
// durations, reconnect counts & connect speed, plus boot/crash history.
// Toggleable ON/OFF from the Dashboard so charging periods aren't mixed into
// battery-life measurements. Periodically saved to NVS ("rl_telem") every 5 min
// and on mode changes/reboots so stats survive brownouts when the battery dies.
Preferences telemPrefs;
SemaphoreHandle_t telemMutex        = NULL;
SemaphoreHandle_t fsMutex           = NULL;
// Independent ESP32 firmware version & build counter (single source of truth for build.yml & PWA).
// Increment FW_BUILD by +1 on EVERY change to room_logger.ino; NEVER bump for dashboard-only changes!
#define FW_VERSION "3.32.1"
#define FW_BUILD   42
volatile bool ntpSyncedThisBoot     = false;
bool          battTrackEnabled       = false;
bool          wifiTrackEnabled       = false;
float         battStartVolts         = 0.0f;
uint32_t      telemSessionStartEpoch = 0;
uint32_t      telemUptimeSec         = 0;
uint32_t      telemModeSec[4]        = {0, 0, 0, 0};
uint32_t      telemWifiConnSec       = 0;
uint32_t      telemWifiDiscSec       = 0;
uint32_t      telemWifiReconnects    = 0;
uint32_t      telemWifiConnMsSum     = 0;
uint32_t      telemWifiConnSamples   = 0;
uint32_t      telemBootCount         = 0;
uint32_t      telemCrashCount        = 0;
String        telemLastReset         = "Unknown";
String        telemResetLog          = "";
unsigned long telemLastTickMs        = 0;
unsigned long telemLastSaveMs        = 0;
bool          telemWasWifiConn       = false;
unsigned long telemDiscStartMs       = 0;
const unsigned long TELEM_SAVE_INTERVAL_MS = 5UL * 60UL * 1000UL;

const char* resetReasonLabel(esp_reset_reason_t r, bool& isCrash) {
  isCrash = false;
  switch (r) {
    case ESP_RST_POWERON:   return "Power-On";
    case ESP_RST_EXT:       return "External Reset";
    case ESP_RST_SW:        return "Software/OTA";
    case ESP_RST_PANIC:     isCrash = true; return "Panic/Crash";
    case ESP_RST_INT_WDT:   isCrash = true; return "Int Watchdog";
    case ESP_RST_TASK_WDT:  isCrash = true; return "Task Watchdog";
    case ESP_RST_WDT:       isCrash = true; return "Watchdog";
    case ESP_RST_DEEPSLEEP: return "Deep Sleep";
    case ESP_RST_BROWNOUT:  isCrash = true; return "Brownout (Low Batt)";
    case ESP_RST_SDIO:      return "SDIO Reset";
    default:                return "Other";
  }
}

void saveTelemetryToNvsLocked() {
  if (!telemPrefs.begin("rl_telem", false)) return;
  telemPrefs.putBool("battEn", battTrackEnabled);
  telemPrefs.putBool("wifiEn", wifiTrackEnabled);
  telemPrefs.putFloat("bvolt", battStartVolts);
  telemPrefs.putULong("start", telemSessionStartEpoch);
  telemPrefs.putULong("up", telemUptimeSec);
  telemPrefs.putULong("m0", telemModeSec[0]);
  telemPrefs.putULong("m1", telemModeSec[1]);
  telemPrefs.putULong("m2", telemModeSec[2]);
  telemPrefs.putULong("m3", telemModeSec[3]);
  telemPrefs.putULong("wc", telemWifiConnSec);
  telemPrefs.putULong("wd", telemWifiDiscSec);
  telemPrefs.putULong("wr", telemWifiReconnects);
  telemPrefs.putULong("wsum", telemWifiConnMsSum);
  telemPrefs.putULong("wsmp", telemWifiConnSamples);
  telemPrefs.putULong("boots", telemBootCount);
  telemPrefs.putULong("crash", telemCrashCount);
  telemPrefs.putString("lrst", telemLastReset);
  telemPrefs.putString("rlog", telemResetLog);
  telemPrefs.putULong("cbrn", consecBrownouts);
  telemPrefs.end();
  telemLastSaveMs = millis();
}

void saveTelemetryToNvs() {
  if (telemMutex != NULL && xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  saveTelemetryToNvsLocked();
  if (telemMutex != NULL) xSemaphoreGive(telemMutex);
}

void loadAndInitTelemetryOnBoot() {
  if (telemMutex != NULL && xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  if (telemPrefs.begin("rl_telem", true)) {
    battTrackEnabled       = telemPrefs.getBool("battEn", false);
    wifiTrackEnabled       = telemPrefs.getBool("wifiEn", false);
    battStartVolts         = telemPrefs.getFloat("bvolt", 0.0f);
    telemSessionStartEpoch = telemPrefs.getULong("start", 0);
    telemUptimeSec         = telemPrefs.getULong("up", 0);
    telemModeSec[0]        = telemPrefs.getULong("m0", 0);
    telemModeSec[1]        = telemPrefs.getULong("m1", 0);
    telemModeSec[2]        = telemPrefs.getULong("m2", 0);
    telemModeSec[3]        = telemPrefs.getULong("m3", 0);
    telemWifiConnSec       = telemPrefs.getULong("wc", 0);
    telemWifiDiscSec       = telemPrefs.getULong("wd", 0);
    telemWifiReconnects    = telemPrefs.getULong("wr", 0);
    telemWifiConnMsSum     = telemPrefs.getULong("wsum", 0);
    telemWifiConnSamples   = telemPrefs.getULong("wsmp", 0);
    telemBootCount         = telemPrefs.getULong("boots", 0);
    telemCrashCount        = telemPrefs.getULong("crash", 0);
    telemResetLog          = telemPrefs.getString("rlog", "");
    consecBrownouts        = telemPrefs.getULong("cbrn", 0);
    telemPrefs.end();
  }

  esp_reset_reason_t rstReason = esp_reset_reason();
  bool isCrash = false;
  telemLastReset = String(resetReasonLabel(rstReason, isCrash));
  if (rstReason == ESP_RST_BROWNOUT) {
    consecBrownouts++;
    brownoutSurvivalMode = (consecBrownouts >= 2);
  } else if (consecBrownouts >= 2) {
    // Recovering from a brownout storm via Power-On/manual reset: stay cautious (5dBm/80MHz) for 90s
    consecBrownouts = 1;
    brownoutSurvivalMode = false;
  }
  time_t nowSec = time(nullptr);
  uint32_t ts = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (uint32_t)nowSec : 0;
  String entry = telemLastReset + "@" + String(ts);
  if (telemResetLog.length() > 0) {
    telemResetLog = entry + "|" + telemResetLog;
    // Keep at most 6 entries in NVS
    int pipes = 0;
    for (size_t i = 0; i < telemResetLog.length(); i++) {
      if (telemResetLog[i] == '|') {
        pipes++;
        if (pipes >= 6) { telemResetLog = telemResetLog.substring(0, i); break; }
      }
    }
  } else {
    telemResetLog = entry;
  }

  if (battTrackEnabled) {
    telemBootCount++;
    if (isCrash) telemCrashCount++;
  }
  telemLastTickMs = millis();
  telemDiscStartMs = millis();
  telemWasWifiConn = false;
  if (battTrackEnabled || wifiTrackEnabled || isCrash || consecBrownouts > 0 || rstReason == ESP_RST_BROWNOUT) {
    saveTelemetryToNvsLocked();
  }
  if (telemMutex != NULL) xSemaphoreGive(telemMutex);
}

void serviceTelemetryTick() {
  if (telemMutex != NULL && xSemaphoreTake(telemMutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
  unsigned long nowMs = millis();
  if (telemLastTickMs == 0) {
    telemLastTickMs = nowMs;
    if (telemMutex != NULL) xSemaphoreGive(telemMutex);
    return;
  }
  unsigned long elapsedMs = nowMs - telemLastTickMs;
  if (elapsedMs < 1000UL) {
    if (telemMutex != NULL) xSemaphoreGive(telemMutex);
    return;
  }
  uint32_t dtSec = (uint32_t)(elapsedMs / 1000UL);
  telemLastTickMs += (unsigned long)dtSec * 1000UL;

  if (battTrackEnabled) {
    if (telemSessionStartEpoch == 0) {
      time_t nowSec = time(nullptr);
      if ((unsigned long)nowSec >= MIN_VALID_EPOCH) telemSessionStartEpoch = (uint32_t)nowSec;
    }
    telemUptimeSec += dtSec;
    int pmIdx = (int)powerMode;
    if (pmIdx >= 0 && pmIdx < 4) telemModeSec[pmIdx] += dtSec;
  }

  if (wifiTrackEnabled) {
    bool intentionalSleep = (powerMode == POWER_HIGH && !highPowerWifiAwake);
    bool isConn = (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0));
    if (isConn) {
      telemWifiConnSec += dtSec;
      if (!telemWasWifiConn) {
        telemWifiReconnects++;
        if (telemDiscStartMs > 0) {
          unsigned long connDur = nowMs - telemDiscStartMs; // rollover-safe unsigned subtraction
          if (connDur < 180000UL) {
            telemWifiConnMsSum += (uint32_t)connDur;
            telemWifiConnSamples++;
          }
        }
      }
    } else if (!intentionalSleep) {
      telemWifiDiscSec += dtSec;
      if (telemWasWifiConn) telemDiscStartMs = nowMs;
    }
    telemWasWifiConn = isConn;
  }

  if ((battTrackEnabled || wifiTrackEnabled) && (nowMs - telemLastSaveMs >= TELEM_SAVE_INTERVAL_MS)) {
    saveTelemetryToNvsLocked();
  }
  if (telemMutex != NULL) xSemaphoreGive(telemMutex);
}

String buildTelemetryJson() {
  String j;
  j.reserve(512);
  j = "{";
  if (telemMutex == NULL || xSemaphoreTake(telemMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    uint32_t avgConnMs = telemWifiConnSamples ? (telemWifiConnMsSum / telemWifiConnSamples) : 0;
    float safeVolts = isfinite(battStartVolts) ? battStartVolts : 0.0f;
    j += "\"battEnabled\":" + String(battTrackEnabled ? "true" : "false") + ",";
    j += "\"wifiEnabled\":" + String(wifiTrackEnabled ? "true" : "false") + ",";
    j += "\"startVolts\":" + String(safeVolts, 2) + ",";
    j += "\"bootUptimeSec\":" + String((unsigned long)(millis() / 1000UL)) + ",";
    j += "\"sessionStartEpoch\":" + String(telemSessionStartEpoch) + ",";
    j += "\"sessionUptimeSec\":" + String(telemUptimeSec) + ",";
    j += "\"normalSec\":" + String(telemModeSec[0]) + ",";
    j += "\"lowSec\":" + String(telemModeSec[1]) + ",";
    j += "\"mediumSec\":" + String(telemModeSec[2]) + ",";
    j += "\"highSec\":" + String(telemModeSec[3]) + ",";
    j += "\"wifiConnSec\":" + String(telemWifiConnSec) + ",";
    j += "\"wifiDiscSec\":" + String(telemWifiDiscSec) + ",";
    j += "\"wifiReconnects\":" + String(telemWifiReconnects) + ",";
    j += "\"avgWifiConnMs\":" + String(avgConnMs) + ",";
    j += "\"bootCount\":" + String(telemBootCount) + ",";
    j += "\"crashCount\":" + String(telemCrashCount) + ",";
    j += "\"lastReset\":\"" + jsonEscape(telemLastReset) + "\",";
    j += "\"resetLog\":\"" + jsonEscape(telemResetLog) + "\"";
    if (telemMutex != NULL) xSemaphoreGive(telemMutex);
  }
  j += "}";
  return j;
}

String buildStorageJson() {
  unsigned long flashKb   = (unsigned long)(ESP.getFlashChipSize() / 1024UL);
  unsigned long sketchKb  = (unsigned long)(ESP.getSketchSize() / 1024UL);
  unsigned long otaSlotKb = (unsigned long)(ESP.getFreeSketchSpace() / 1024UL);
  unsigned long fsTotalB  = fsReady ? (unsigned long)LittleFS.totalBytes() : 0UL;
  unsigned long fsUsedB   = fsReady ? (unsigned long)LittleFS.usedBytes()  : 0UL;
  unsigned long pendB     = 0UL;
  unsigned long pendLines = 0UL;
  unsigned long wifiB     = 0UL;

  if (fsReady && (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(500)) == pdTRUE)) {
    if (LittleFS.exists(QUEUE_FILE)) {
      File f = LittleFS.open(QUEUE_FILE, "r");
      if (f) {
        pendB = (unsigned long)f.size();
        uint8_t buf[512];
        size_t n;
        while ((n = f.read(buf, sizeof(buf))) > 0) {
          for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\n') pendLines++;
          }
        }
        f.close();
      }
    }
    if (LittleFS.exists(WIFI_CONFIG_FILE)) {
      File wf = LittleFS.open(WIFI_CONFIG_FILE, "r");
      if (wf) {
        wifiB = (unsigned long)wf.size();
        wf.close();
      }
    }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }

  unsigned long heapTotalKb    = (unsigned long)(ESP.getHeapSize() / 1024UL);
  unsigned long heapFreeKb     = (unsigned long)(ESP.getFreeHeap() / 1024UL);
  unsigned long heapMinKb      = (unsigned long)(ESP.getMinFreeHeap() / 1024UL);
  unsigned long heapMaxAllocKb = (unsigned long)(ESP.getMaxAllocHeap() / 1024UL);

  String j;
  j.reserve(384);
  j = "{";
  j += "\"flashKb\":" + String(flashKb) + ",";
  j += "\"sketchKb\":" + String(sketchKb) + ",";
  j += "\"otaSlotKb\":" + String(otaSlotKb) + ",";
  j += "\"fsTotalBytes\":" + String(fsTotalB) + ",";
  j += "\"fsUsedBytes\":" + String(fsUsedB) + ",";
  j += "\"queueCapBytes\":" + String((unsigned long)MAX_QUEUE_BYTES) + ",";
  j += "\"pendingBytes\":" + String(pendB) + ",";
  j += "\"pendingCount\":" + String(pendLines) + ",";
  j += "\"wifiBytes\":" + String(wifiB) + ",";
  j += "\"heapTotalKb\":" + String(heapTotalKb) + ",";
  j += "\"heapFreeKb\":" + String(heapFreeKb) + ",";
  j += "\"heapMinFreeKb\":" + String(heapMinKb) + ",";
  j += "\"heapMaxAllocKb\":" + String(heapMaxAllocKb) + ",";
  j += "\"fwVersion\":\"" FW_VERSION "\",\"fwBuild\":" + String(FW_BUILD);
  j += "}";
  return j;
}


// ---------------- ESP32 Air Intelligence (7 Psychrometric & Statistical Metrics) ----------------
const char* DAILY_STATS_FILE = "/daily_stats.txt";
const int MAX_DAILY_STATS = 30;
struct DailyStat {
  uint32_t dayNum; // epoch / 86400 (UTC day bucket)
  float tSum;
  float hSum;
  float ahSum;
  uint32_t count;
};
DailyStat dailyRing[MAX_DAILY_STATS];
int dailyRingCount = 0;
unsigned long lastAnalyticsPublishMs = 0;
const unsigned long ANALYTICS_PUBLISH_INTERVAL_MS = 5UL * 60UL * 1000UL; // every 5 min
unsigned long lastRollupPublishMs = 0;
const unsigned long ROLLUP_PUBLISH_INTERVAL_MS = 60UL * 60UL * 1000UL; // every 1 hour

static float calcVaporPressureHpa(float tempC, float rhPct) {
  float es = 6.112f * expf((17.67f * tempC) / (tempC + 243.5f));
  return (rhPct / 100.0f) * es;
}

static float calcAbsoluteHumidity(float tempC, float rhPct) {
  float e = calcVaporPressureHpa(tempC, rhPct);
  return (216.679f * e) / (tempC + 273.15f);
}

static float calcEnthalpyKjKg(float tempC, float rhPct) {
  float e = calcVaporPressureHpa(tempC, rhPct);
  float denom = 1013.25f - e;
  if (denom < 1.0f) denom = 1.0f;
  float W = 0.62198f * (e / denom);
  return 1.006f * tempC + W * (2501.0f + 1.86f * tempC);
}

static float calcHeatIndexC(float tempC, float rhPct) {
  if (tempC < 26.7f || rhPct < 40.0f) return tempC;
  float T = tempC * 1.8f + 32.0f;
  float R = rhPct;
  float hiF = -42.379f
    + 2.04901523f * T
    + 10.14333127f * R
    - 0.22475541f * T * R
    - 0.00683783f * T * T
    - 0.05481717f * R * R
    + 0.00122874f * T * T * R
    + 0.00085282f * T * R * R
    - 0.00000199f * T * T * R * R;
  if (R > 85.0f && T >= 80.0f && T <= 87.0f) {
    hiF += ((R - 85.0f) / 10.0f) * ((87.0f - T) / 5.0f);
  }
  return (hiF - 32.0f) / 1.8f;
}

static String dayNumToIso(uint32_t dayNum) {
  time_t ep = (time_t)((uint64_t)dayNum * 86400ULL);
  struct tm t;
  gmtime_r(&ep, &t);
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  return String(buf);
}

void loadDailyAnalyticsFromDisk() {
  if (!fsReady) return;
  if (fsMutex != NULL && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  dailyRingCount = 0;
  if (LittleFS.exists(DAILY_STATS_FILE)) {
    File f = LittleFS.open(DAILY_STATS_FILE, "r");
    if (f) {
      while (f.available() && dailyRingCount < MAX_DAILY_STATS) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() < 5) continue;
        DailyStat s = {0, 0, 0, 0, 0};
        if (sscanf(line.c_str(), "%u,%f,%f,%f,%u", &s.dayNum, &s.tSum, &s.hSum, &s.ahSum, &s.count) == 5 && s.count > 0) {
          dailyRing[dailyRingCount++] = s;
        }
      }
      f.close();
    }
  }
  if (fsMutex != NULL) xSemaphoreGive(fsMutex);
}

static void saveDailyAnalyticsToDisk() {
  if (!fsReady) return;
  if (fsMutex != NULL && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  File f = LittleFS.open("/daily_stats.tmp", "w");
  if (f) {
    for (int i = 0; i < dailyRingCount; i++) {
      f.printf("%u,%.2f,%.2f,%.2f,%u\n", dailyRing[i].dayNum, dailyRing[i].tSum, dailyRing[i].hSum, dailyRing[i].ahSum, dailyRing[i].count);
    }
    f.close();
    LittleFS.rename("/daily_stats.tmp", DAILY_STATS_FILE);
  }
  if (fsMutex != NULL) xSemaphoreGive(fsMutex);
}

void recordDailyAnalyticsSample(unsigned long epoch, float temp, float hum) {
  if (epoch < MIN_VALID_EPOCH) return;
  uint32_t dNum = (uint32_t)(epoch / 86400UL);
  float ah = calcAbsoluteHumidity(temp, hum);
  int foundIdx = -1;
  for (int i = dailyRingCount - 1; i >= 0; i--) {
    if (dailyRing[i].dayNum == dNum) { foundIdx = i; break; }
  }
  if (foundIdx >= 0) {
    DailyStat& cur = dailyRing[foundIdx];
    cur.tSum += temp;
    cur.hSum += hum;
    cur.ahSum += ah;
    cur.count++;
    if (cur.count % 10 == 1) saveDailyAnalyticsToDisk();
  } else {
    if (dailyRingCount >= MAX_DAILY_STATS) {
      for (int i = 1; i < MAX_DAILY_STATS; i++) dailyRing[i - 1] = dailyRing[i];
      dailyRingCount = MAX_DAILY_STATS - 1;
    }
    dailyRing[dailyRingCount++] = { dNum, temp, hum, ah, 1 };
    saveDailyAnalyticsToDisk();
  }
}

static void calcMeanStdArr(const float* arr, int n, float& outMean, float& outStd) {
  if (n <= 0) { outMean = 0; outStd = 0; return; }
  float sum = 0;
  for (int i = 0; i < n; i++) sum += arr[i];
  outMean = sum / (float)n;
  if (n < 2) { outStd = 0; return; }
  float sq = 0;
  for (int i = 0; i < n; i++) { float d = arr[i] - outMean; sq += d * d; }
  outStd = sqrtf(sq / (float)n);
}

bool publishAnalyticsToFirebase(float liveT, float liveH, unsigned long epoch) {
  if (WiFi.status() != WL_CONNECTED || !isfinite(liveT) || !isfinite(liveH)) return false;
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  float vp = calcVaporPressureHpa(liveT, liveH);
  float ah = calcAbsoluteHumidity(liveT, liveH);
  float enth = calcEnthalpyKjKg(liveT, liveH);
  float hi = calcHeatIndexC(liveT, liveH);
  bool comfortNow = (liveT >= 20.0f && liveT <= 26.0f && liveH >= 30.0f && liveH <= 60.0f);

  float dT[MAX_DAILY_STATS], dH[MAX_DAILY_STATS], dAH[MAX_DAILY_STATS];
  int totalDays = dailyRingCount;
  int compliantDays = 0, moldStreak = 0, moldMaxStreak = 0, moldHighDays = 0, moldStrictDays = 0;
  for (int i = 0; i < totalDays; i++) {
    float n = (float)(dailyRing[i].count > 0 ? dailyRing[i].count : 1);
    dT[i]  = dailyRing[i].tSum / n;
    dH[i]  = dailyRing[i].hSum / n;
    dAH[i] = dailyRing[i].ahSum / n;
    if (dT[i] >= 20.0f && dT[i] <= 26.0f && dH[i] >= 30.0f && dH[i] <= 60.0f) compliantDays++;
    if (dH[i] > 60.0f && dT[i] >= 20.0f && dT[i] <= 30.0f) {
      moldHighDays++;
      moldStreak++;
      if (moldStreak > moldMaxStreak) moldMaxStreak = moldStreak;
    } else {
      moldStreak = 0;
    }
    if (dH[i] > 65.0f && dT[i] >= 20.0f && dT[i] <= 30.0f) moldStrictDays++;
  }
  float comfortPct = totalDays > 0 ? ((float)compliantDays / (float)totalDays) * 100.0f : (comfortNow ? 100.0f : 0.0f);
  const char* moldLevel = (moldStreak >= 7) ? "High" : (moldStreak >= 3 ? "Elevated" : (moldStreak >= 1 ? "Low" : "Safe"));

  int start7 = (totalDays > 7) ? (totalDays - 7) : 0;
  int n7 = totalDays - start7;
  float t7 = liveT, vol7T = 0, h7 = liveH, vol7H = 0, ah7 = ah, vol7AH = 0;
  float t30 = liveT, h30 = liveH, ah30 = ah, tmpStd = 0;
  if (n7 > 0) {
    calcMeanStdArr(dT + start7, n7, t7, vol7T);
    calcMeanStdArr(dH + start7, n7, h7, vol7H);
    calcMeanStdArr(dAH + start7, n7, ah7, vol7AH);
  }
  if (totalDays > 0) {
    calcMeanStdArr(dT, totalDays, t30, tmpStd);
    calcMeanStdArr(dH, totalDays, h30, tmpStd);
    calcMeanStdArr(dAH, totalDays, ah30, tmpStd);
  }

  float latestZT = 0, latestZH = 0, latestZAH = 0;
  int zCount = 0;
  String zArrJson = "[";
  for (int i = 3; i < totalDays; i++) {
    int ws = (i > 14) ? (i - 14) : 0;
    int wn = i - ws;
    float mT, sT, mH, sH, mA, sA;
    calcMeanStdArr(dT + ws, wn, mT, sT);
    calcMeanStdArr(dH + ws, wn, mH, sH);
    calcMeanStdArr(dAH + ws, wn, mA, sA);
    float zt = (sT > 0.05f) ? ((dT[i] - mT) / sT) : 0.0f;
    float zh = (sH > 0.10f) ? ((dH[i] - mH) / sH) : 0.0f;
    float za = (sA > 0.05f) ? ((dAH[i] - mA) / sA) : 0.0f;
    if (i == totalDays - 1) { latestZT = zt; latestZH = zh; latestZAH = za; }
    if (fabsf(zt) > 2.5f || fabsf(zh) > 2.5f || fabsf(za) > 2.5f) {
      if (zCount > 0) zArrJson += ",";
      String flg = "";
      if (fabsf(zt) > 2.5f) flg += "T " + String(zt, 1) + "s";
      if (fabsf(zh) > 2.5f) { if (flg.length()) flg += ", "; flg += "RH " + String(zh, 1) + "s"; }
      if (fabsf(za) > 2.5f) { if (flg.length()) flg += ", "; flg += "AH " + String(za, 1) + "s"; }
      zArrJson += "{\"day\":\"" + dayNumToIso(dailyRing[i].dayNum) + "\",\"t\":" + String(dT[i], 1) +
                  ",\"h\":" + String(dH[i], 1) + ",\"flags\":\"" + flg + "\"}";
      zCount++;
    }
  }
  zArrJson += "]";

  String payload;
  payload.reserve(900);
  payload = "{\"computedBy\":\"esp32\",\"updatedAt\":" + String(epoch) +
    ",\"live\":{\"temp\":" + String(liveT, 1) + ",\"hum\":" + String(liveH, 1) +
    ",\"vaporPressureHpa\":" + String(vp, 2) + ",\"absHumidity\":" + String(ah, 2) +
    ",\"enthalpy\":" + String(enth, 1) + ",\"heatIndex\":" + String(hi, 1) +
    ",\"comfortNow\":" + (comfortNow ? "true" : "false") +
    "},\"comfort\":{\"pct\":" + String(comfortPct, 1) + ",\"compliantDays\":" + String(compliantDays) +
    ",\"totalDays\":" + String(totalDays) +
    "},\"mold\":{\"level\":\"" + String(moldLevel) + "\",\"streak\":" + String(moldStreak) +
    ",\"maxStreak\":" + String(moldMaxStreak) + ",\"highRiskDays\":" + String(moldHighDays) +
    ",\"strictDays\":" + String(moldStrictDays) +
    "},\"rolling\":{\"days7\":" + String(n7) + ",\"days30\":" + String(totalDays) +
    ",\"t7\":" + String(t7, 1) + ",\"h7\":" + String(h7, 1) + ",\"ah7\":" + String(ah7, 2) +
    ",\"t30\":" + String(t30, 1) + ",\"h30\":" + String(h30, 1) + ",\"ah30\":" + String(ah30, 2) +
    ",\"vol7T\":" + String(vol7T, 2) + ",\"vol7H\":" + String(vol7H, 2) + ",\"vol7AH\":" + String(vol7AH, 2) +
    "},\"zscore\":{\"latestT\":" + String(latestZT, 2) + ",\"latestH\":" + String(latestZH, 2) +
    ",\"latestAH\":" + String(latestZAH, 2) + ",\"anomalyCount\":" + String(zCount) +
    ",\"anomalies\":" + zArrJson + "}}";

  String url = "https://" + fbHost + "/analytics.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
  fbSseClose(); // strictly 1 TLS session in RAM
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  if (code == 200) {
    lastAnalyticsPublishMs = millis();
    Serial.println("[Analytics] Published 7 metrics to Firebase /analytics.json");
    return true;
  }
  return false;
}

bool publishClimateRollupToFirebase(unsigned long epoch) {
  if (WiFi.status() != WL_CONNECTED || dailyRingCount <= 0) return false;
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  int totalDays = dailyRingCount;
  float dT[MAX_DAILY_STATS], dH[MAX_DAILY_STATS], dAH[MAX_DAILY_STATS], dEn[MAX_DAILY_STATS], dFL[MAX_DAILY_STATS];
  bool dOk[MAX_DAILY_STATS], dMold60[MAX_DAILY_STATS], dMold65[MAX_DAILY_STATS];

  for (int i = 0; i < totalDays; i++) {
    float n = (float)(dailyRing[i].count > 0 ? dailyRing[i].count : 1);
    dT[i]  = dailyRing[i].tSum / n;
    dH[i]  = dailyRing[i].hSum / n;
    dAH[i] = dailyRing[i].ahSum / n;
    dEn[i] = calcEnthalpyKjKg(dT[i], dH[i]);
    dFL[i] = calcHeatIndexC(dT[i], dH[i]);
    dOk[i] = (dT[i] >= 20.0f && dT[i] <= 26.0f && dH[i] >= 30.0f && dH[i] <= 60.0f);
    dMold60[i] = (dH[i] > 60.0f && dT[i] >= 20.0f && dT[i] <= 30.0f);
    dMold65[i] = (dH[i] > 65.0f && dT[i] >= 20.0f && dT[i] <= 30.0f);
  }

  auto buildPeriodJson = [&](int startIdx, int endIdx, bool includeMaxStreak) -> String {
    int cnt = endIdx - startIdx;
    if (cnt <= 0) return "null";
    float tMin = dT[startIdx], tMax = dT[startIdx], hMin = dH[startIdx], hMax = dH[startIdx];
    float enSum = 0, flSum = 0;
    int okN = 0, m60 = 0, m65 = 0, curSt = 0, maxSt = 0;
    for (int i = startIdx; i < endIdx; i++) {
      if (dT[i] < tMin) tMin = dT[i];
      if (dT[i] > tMax) tMax = dT[i];
      if (dH[i] < hMin) hMin = dH[i];
      if (dH[i] > hMax) hMax = dH[i];
      enSum += dEn[i];
      flSum += dFL[i];
      if (dOk[i]) okN++;
      if (dMold60[i]) { m60++; curSt++; if (curSt > maxSt) maxSt = curSt; } else { curSt = 0; }
      if (dMold65[i]) m65++;
    }
    float tAvg = 0, volT = 0, hAvg = 0, volH = 0, ahAvg = 0, tmpS = 0;
    calcMeanStdArr(dT + startIdx, cnt, tAvg, volT);
    calcMeanStdArr(dH + startIdx, cnt, hAvg, volH);
    calcMeanStdArr(dAH + startIdx, cnt, ahAvg, tmpS);
    float okPct = ((float)okN / (float)cnt) * 100.0f;
    String s = "{\"days\":" + String(cnt) +
      ",\"tMin\":" + String(tMin, 1) + ",\"tAvg\":" + String(tAvg, 1) + ",\"tMax\":" + String(tMax, 1) +
      ",\"rhMin\":" + String(hMin, 1) + ",\"rhAvg\":" + String(hAvg, 1) + ",\"rhMax\":" + String(hMax, 1) +
      ",\"ahAvg\":" + String(ahAvg, 2) + ",\"enthalpyAvg\":" + String(enSum / (float)cnt, 1) +
      ",\"feelsLikeAvg\":" + String(flSum / (float)cnt, 1) +
      ",\"comfortPct\":" + String(okPct, 1) +
      ",\"moldHighDays\":" + String(m60) + ",\"moldStrictDays\":" + String(m65);
    if (includeMaxStreak) s += ",\"maxMoldStreak\":" + String(maxSt);
    s += ",\"volT\":" + String(volT, 2) + ",\"volH\":" + String(volH, 2) + "}";
    return s;
  };

  int start7 = (totalDays > 7) ? (totalDays - 7) : 0;
  String weeklyJson = buildPeriodJson(start7, totalDays, false);
  String monthlyJson = buildPeriodJson(0, totalDays, true);

  // Weekly buckets (7-day chunks across the 30-day ring)
  String wbJson = "[";
  int wIdx = 0;
  for (int i = 0; i < totalDays; i += 7) {
    int j = (i + 7 < totalDays) ? (i + 7) : totalDays;
    int cnt = j - i;
    float sT = 0, sH = 0, sA = 0;
    int okN = 0, mN = 0;
    for (int k = i; k < j; k++) {
      sT += dT[k]; sH += dH[k]; sA += dAH[k];
      if (dOk[k]) okN++;
      if (dMold60[k]) mN++;
    }
    if (wIdx > 0) wbJson += ",";
    wIdx++;
    String dFrom = dayNumToIso(dailyRing[i].dayNum).substring(5);
    String dTo   = dayNumToIso(dailyRing[j - 1].dayNum).substring(5);
    wbJson += "{\"week\":\"W" + String(wIdx) + "\",\"from\":\"" + dFrom + "\",\"to\":\"" + dTo +
              "\",\"days\":" + String(cnt) + ",\"tAvg\":" + String(sT / cnt, 1) +
              ",\"rhAvg\":" + String(sH / cnt, 1) + ",\"ahAvg\":" + String(sA / cnt, 2) +
              ",\"comfortPct\":" + String((int)roundf(((float)okN / cnt) * 100.0f)) +
              ",\"moldDays\":" + String(mN) + "}";
  }
  wbJson += "]";

  // Low-res 30-day daily trail
  String d30Json = "[";
  for (int i = 0; i < totalDays; i++) {
    if (i > 0) d30Json += ",";
    String mmdd = dayNumToIso(dailyRing[i].dayNum).substring(5);
    d30Json += "{\"d\":\"" + mmdd + "\",\"t\":" + String(dT[i], 1) +
               ",\"h\":" + String(dH[i], 1) + ",\"ah\":" + String(dAH[i], 1) +
               ",\"ok\":" + String(dOk[i] ? 1 : 0) + ",\"m\":" + String(dMold60[i] ? 1 : 0) + "}";
  }
  d30Json += "]";

  char msBuf[24];
  snprintf(msBuf, sizeof(msBuf), "%llu", (unsigned long long)epoch * 1000ULL);

  String payload;
  payload.reserve(2200);
  payload = "{\"computedBy\":\"esp32\",\"updatedAt\":" + String(msBuf) +
    ",\"resolution\":\"daily-30d+weekly-4w+monthly\",\"weekly\":" + weeklyJson +
    ",\"monthly\":" + monthlyJson + ",\"weeklyBuckets\":" + wbJson +
    ",\"daily30d\":" + d30Json + "}";

  String url = "https://" + fbHost + "/climateRollup.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  if (code == 200) {
    lastRollupPublishMs = millis();
    Serial.println("[Analytics] Published hourly weekly/monthly rollup to /climateRollup.json");
    return true;
  }
  return false;
}

// ---------- 48-Hour Hourly Ring Buffer on LittleFS (~2.2 KB) + /hourly48h.json ----------
const char* HOURLY_48H_FILE = "/hourly_48h.txt";
const int MAX_HOURLY_48H = 48;
struct HourlyStat {
  uint32_t hourNum; // epoch / 3600
  float tSum;
  float tMin;
  float tMax;
  float hSum;
  float ahSum;
  uint32_t okN;
  uint32_t count;
};
HourlyStat hourlyRing[MAX_HOURLY_48H];
int hourlyRingCount = 0;

static String hourNumToShort(uint32_t hourNum) {
  time_t ep = (time_t)((uint64_t)hourNum * 3600ULL);
  struct tm t;
  gmtime_r(&ep, &t);
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d-%02d %02d:00", t.tm_mon + 1, t.tm_mday, t.tm_hour);
  return String(buf);
}

void loadHourly48hFromDisk() {
  if (!fsReady) return;
  if (fsMutex != NULL && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  hourlyRingCount = 0;
  if (LittleFS.exists(HOURLY_48H_FILE)) {
    File f = LittleFS.open(HOURLY_48H_FILE, "r");
    if (f) {
      while (f.available() && hourlyRingCount < MAX_HOURLY_48H) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() < 8) continue;
        HourlyStat s = {0, 0, 0, 0, 0, 0, 0, 0};
        if (sscanf(line.c_str(), "%u,%f,%f,%f,%f,%f,%u,%u",
                   &s.hourNum, &s.tSum, &s.tMin, &s.tMax, &s.hSum, &s.ahSum, &s.okN, &s.count) == 8 && s.count > 0) {
          hourlyRing[hourlyRingCount++] = s;
        }
      }
      f.close();
    }
  }
  if (fsMutex != NULL) xSemaphoreGive(fsMutex);
}

static void saveHourly48hToDisk() {
  if (!fsReady) return;
  if (fsMutex != NULL && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  File f = LittleFS.open("/hourly_48h.tmp", "w");
  if (f) {
    for (int i = 0; i < hourlyRingCount; i++) {
      f.printf("%u,%.2f,%.1f,%.1f,%.2f,%.2f,%u,%u\n",
               hourlyRing[i].hourNum, hourlyRing[i].tSum, hourlyRing[i].tMin, hourlyRing[i].tMax,
               hourlyRing[i].hSum, hourlyRing[i].ahSum, hourlyRing[i].okN, hourlyRing[i].count);
    }
    f.close();
    LittleFS.rename("/hourly_48h.tmp", HOURLY_48H_FILE);
  }
  if (fsMutex != NULL) xSemaphoreGive(fsMutex);
}

void recordHourly48hSample(unsigned long epoch, float temp, float hum) {
  if (epoch < MIN_VALID_EPOCH) return;
  uint32_t hNum = (uint32_t)(epoch / 3600UL);
  float ah = calcAbsoluteHumidity(temp, hum);
  uint32_t ok = (temp >= 20.0f && temp <= 26.0f && hum >= 30.0f && hum <= 60.0f) ? 1 : 0;
  int foundIdx = -1;
  for (int i = hourlyRingCount - 1; i >= 0; i--) {
    if (hourlyRing[i].hourNum == hNum) { foundIdx = i; break; }
  }
  if (foundIdx >= 0) {
    HourlyStat& cur = hourlyRing[foundIdx];
    cur.tSum += temp;
    if (temp < cur.tMin) cur.tMin = temp;
    if (temp > cur.tMax) cur.tMax = temp;
    cur.hSum += hum;
    cur.ahSum += ah;
    cur.okN += ok;
    cur.count++;
    if (cur.count % 10 == 1) saveHourly48hToDisk();
  } else {
    if (hourlyRingCount >= MAX_HOURLY_48H) {
      for (int i = 1; i < MAX_HOURLY_48H; i++) hourlyRing[i - 1] = hourlyRing[i];
      hourlyRingCount = MAX_HOURLY_48H - 1;
    }
    hourlyRing[hourlyRingCount++] = { hNum, temp, temp, temp, hum, ah, ok, 1 };
    saveHourly48hToDisk();
  }
}

bool publishHourly48hToFirebase(unsigned long epoch) {
  if (WiFi.status() != WL_CONNECTED || hourlyRingCount <= 0) return false;
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  uint32_t totalSamples = 0;
  String arr = "[";
  for (int i = 0; i < hourlyRingCount; i++) {
    float n = (float)(hourlyRing[i].count > 0 ? hourlyRing[i].count : 1);
    float avgT = hourlyRing[i].tSum / n;
    float avgH = hourlyRing[i].hSum / n;
    float avgA = hourlyRing[i].ahSum / n;
    float avgFL = calcHeatIndexC(avgT, avgH);
    int okPct = (int)roundf(((float)hourlyRing[i].okN / n) * 100.0f);
    totalSamples += hourlyRing[i].count;
    if (i > 0) arr += ",";
    arr += "{\"hr\":\"" + hourNumToShort(hourlyRing[i].hourNum) + "\",\"t\":" + String(avgT, 1) +
           ",\"tMin\":" + String(hourlyRing[i].tMin, 1) + ",\"tMax\":" + String(hourlyRing[i].tMax, 1) +
           ",\"rh\":" + String(avgH, 1) + ",\"fl\":" + String(avgFL, 1) +
           ",\"ah\":" + String(avgA, 1) + ",\"okPct\":" + String(okPct) +
           ",\"n\":" + String(hourlyRing[i].count) + "}";
  }
  arr += "]";

  char msBuf[24];
  snprintf(msBuf, sizeof(msBuf), "%llu", (unsigned long long)epoch * 1000ULL);
  String payload;
  payload.reserve(4200);
  payload = "{\"computedBy\":\"esp32\",\"updatedAt\":" + String(msBuf) +
            ",\"readingCount48h\":" + String(totalSamples) +
            ",\"hoursCount\":" + String(hourlyRingCount) +
            ",\"hourly48h\":" + arr + "}";

  String url = "https://" + fbHost + "/hourly48h.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  if (code == 200) {
    Serial.println("[Analytics] Published 48h hourly ring to /hourly48h.json");
    return true;
  }
  return false;
}

// ---------- Adaptive ESP32 Sync Timing Telemetry (/perfStats.json, ~320 bytes) ----------
int espPerfSamples = 0;
float espPerfEwmaComputeMs = 0;
float espPerfEwmaUploadMs = 0;
float espPerfEwmaTotalMs = 0;
unsigned long espPerfHist[8] = {0};
int espPerfHistCount = 0;

bool publishPerfStatsToFirebase(unsigned long epoch, unsigned long computeMs, unsigned long uploadMs, unsigned long totalMs) {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (espPerfSamples == 0) {
    espPerfEwmaComputeMs = (float)computeMs;
    espPerfEwmaUploadMs  = (float)uploadMs;
    espPerfEwmaTotalMs   = (float)totalMs;
  } else {
    espPerfEwmaComputeMs = 0.35f * (float)computeMs + 0.65f * espPerfEwmaComputeMs;
    espPerfEwmaUploadMs  = 0.35f * (float)uploadMs  + 0.65f * espPerfEwmaUploadMs;
    espPerfEwmaTotalMs   = 0.35f * (float)totalMs   + 0.65f * espPerfEwmaTotalMs;
  }
  espPerfSamples++;
  if (espPerfHistCount < 8) {
    espPerfHist[espPerfHistCount++] = totalMs;
  } else {
    for (int i = 1; i < 8; i++) espPerfHist[i - 1] = espPerfHist[i];
    espPerfHist[7] = totalMs;
  }

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  String histJson = "[";
  for (int i = 0; i < espPerfHistCount; i++) {
    if (i > 0) histJson += ",";
    histJson += String(espPerfHist[i]);
  }
  histJson += "]";

  char msBuf[24];
  snprintf(msBuf, sizeof(msBuf), "%llu", (unsigned long long)epoch * 1000ULL);
  String payload = "{\"samples\":" + String(espPerfSamples) +
    ",\"updatedAt\":" + String(msBuf) +
    ",\"ewmaComputeMs\":" + String((unsigned long)roundf(espPerfEwmaComputeMs)) +
    ",\"ewmaUploadMs\":" + String((unsigned long)roundf(espPerfEwmaUploadMs)) +
    ",\"ewmaTotalMs\":" + String((unsigned long)roundf(espPerfEwmaTotalMs)) +
    ",\"lastRun\":{\"computeMs\":" + String(computeMs) + ",\"uploadMs\":" + String(uploadMs) +
    ",\"totalMs\":" + String(totalMs) + "},\"historyMs\":" + histJson + "}";

  String url = "https://" + fbHost + "/perfStats.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(8000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(8);
    HTTPClient http;
    http.setConnectTimeout(6000);
    http.setTimeout(8000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  return code == 200;
}

// ---------- Continuous DHT22 & RTC Failure/Recovery Event Logger (/hw_events.txt -> /hwEvents.json) ----------
const char* HW_EVENTS_FILE   = "/hw_events.txt";
const char* UNINDEXED_FILE   = "/unindexed.txt";
const char* LAST_EPOCH_FILE  = "/last_epoch.txt";
const char* BOOT_SEQ_FILE    = "/boot_seq.txt";
const char* LOSS_LEDGER_FILE = "/loss_ledger.txt";
bool lossLedgerDirty         = false;
const int   MAX_HW_EVENTS    = 100;
String currentBootId         = "";
String prevBootId            = "";
unsigned long currentBootSeq = 1;
unsigned long lastKnownGoodEpoch = 0;
bool dhtFaultActive          = false;
unsigned long dhtFaultStartMs = 0;
bool rtcFaultActive          = false;
unsigned long rtcFaultStartMs = 0;
bool hwEventsDirty           = false;
bool unindexedDirty          = false;

static void initBootIdAndLastEpoch() {
  char buf[20];
  snprintf(buf, sizeof(buf), "b_%06x", (unsigned)(esp_random() & 0xFFFFFF));
  currentBootId = String(buf);
  if (!fsReady) return;
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    if (LittleFS.exists(LAST_EPOCH_FILE)) {
      File f = LittleFS.open(LAST_EPOCH_FILE, "r");
      if (f) {
        String s = f.readStringUntil('\n');
        s.trim();
        unsigned long ep = strtoul(s.c_str(), nullptr, 10);
        if (ep >= MIN_VALID_EPOCH) lastKnownGoodEpoch = ep;
        f.close();
      }
    }
    if (LittleFS.exists(BOOT_SEQ_FILE)) {
      File bf = LittleFS.open(BOOT_SEQ_FILE, "r");
      if (bf) {
        String bs = bf.readStringUntil('\n');
        bs.trim();
        int sep = bs.indexOf('|');
        if (sep > 0) {
          unsigned long prevSeq = strtoul(bs.substring(0, sep).c_str(), nullptr, 10);
          currentBootSeq = prevSeq + 1;
          prevBootId = bs.substring(sep + 1);
          prevBootId.trim();
        }
        bf.close();
      }
    }
    File bwf = LittleFS.open(BOOT_SEQ_FILE, "w");
    if (bwf) {
      bwf.printf("%lu|%s\n", currentBootSeq, currentBootId.c_str());
      bwf.close();
    }
    if (LittleFS.exists(UNINDEXED_FILE)) unindexedDirty = true;
    if (LittleFS.exists(HW_EVENTS_FILE)) hwEventsDirty = true;
    if (LittleFS.exists(LOSS_LEDGER_FILE)) lossLedgerDirty = true;
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
}

static unsigned long lastKnownGoodSavedEpoch = 0;

static void persistLastKnownEpoch(unsigned long epoch) {
  if (epoch < MIN_VALID_EPOCH) return;
  // Always keep RAM copy fresh to the exact second so offline unindexed spools have a tight lower bound
  if (epoch > lastKnownGoodEpoch) lastKnownGoodEpoch = epoch;
  if (lastKnownGoodSavedEpoch != 0 && (epoch - lastKnownGoodSavedEpoch) < 120UL) return; // throttle flash wear to 2 min
  lastKnownGoodSavedEpoch = epoch;
  if (!fsReady) return;
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    File f = LittleFS.open(LAST_EPOCH_FILE, "w");
    if (f) { f.println(epoch); f.close(); }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
}

static String sanitizeCsvField(String s) {
  s.replace("\r", " ");
  s.replace("\n", " ");
  s.replace("|", "/");
  s.replace("\"", "'");
  if (s.length() > 140) s = s.substring(0, 140);
  return s;
}

void recordDataLossLedgerEvent(const char* category, unsigned long startEp, unsigned long endEp, bool espRecording, int ptsAffected, const String& cause) {
  if (!fsReady) return;
  unsigned long dur = (endEp > startEp) ? (endEp - startEp) : 0;
  String safeCause = sanitizeCsvField(cause);
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    // Roll up consecutive low_power brownout events into a single span with real durationSec
    // instead of flooding the ledger with dozens of 0s rows.
    bool rolledUp = false;
    if (strcmp(category, "low_power") == 0 && LittleFS.exists(LOSS_LEDGER_FILE)) {
      String allLines[64];
      int cnt = 0;
      File rf = LittleFS.open(LOSS_LEDGER_FILE, "r");
      if (rf) {
        while (rf.available() && cnt < 64) {
          String l = rf.readStringUntil('\n');
          l.trim();
          if (l.length() >= 10) allLines[cnt++] = l;
        }
        rf.close();
      }
      if (cnt > 0 && allLines[cnt - 1].startsWith("low_power|")) {
        String prev = allLines[cnt - 1];
        int p1 = prev.indexOf('|');
        int p2 = (p1 >= 0) ? prev.indexOf('|', p1 + 1) : -1;
        if (p1 >= 0 && p2 > p1) {
          unsigned long prevStart = strtoul(prev.substring(p1 + 1, p2).c_str(), nullptr, 10);
          unsigned long mergedStart = (prevStart >= MIN_VALID_EPOCH) ? prevStart : startEp;
          unsigned long mergedEnd = (endEp >= mergedStart) ? endEp : mergedStart;
          unsigned long mergedDur = (mergedEnd > mergedStart) ? (mergedEnd - mergedStart) : 0;
          int estPts = (int)(mergedDur / 60);
          String mergedCause = "Brownout storm (" + String(consecBrownouts) + " resets, " + safeCause + ")";
          allLines[cnt - 1] = "low_power|" + String(mergedStart) + "|" + String(mergedEnd) + "|" +
                              String(mergedDur) + "|0|" + String(estPts) + "|" + currentBootId + "|" +
                              String(currentBootSeq) + "|" + sanitizeCsvField(mergedCause);
          File wf = LittleFS.open(LOSS_LEDGER_FILE, "w");
          if (wf) {
            for (int i = 0; i < cnt; i++) wf.println(allLines[i]);
            wf.close();
            lossLedgerDirty = true;
            rolledUp = true;
          }
        }
      }
    }
    if (!rolledUp) {
      String line = String(category) + "|" + String(startEp) + "|" + String(endEp) + "|" + String(dur) + "|" +
                    String(espRecording ? 1 : 0) + "|" + String(ptsAffected) + "|" + currentBootId + "|" +
                    String(currentBootSeq) + "|" + safeCause;
      File wf = LittleFS.open(LOSS_LEDGER_FILE, "a");
      if (wf) {
        if (wf.size() < 16384) {
          wf.println(line);
          lossLedgerDirty = true;
        }
        wf.close();
      }
    }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
}

bool syncLossLedgerToFirebase() {
  if (!lossLedgerDirty || !fsReady || WiFi.status() != WL_CONNECTED) return false;
  ScopedCpuBoost cpuBoost;
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  String json = "{";
  int n = 0;
  time_t nowSec = time(nullptr);
  unsigned long fallbackEp = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;

  const char* LOSS_SENDING_FILE = "/loss_ledger.sending";
  String remainingLines = "";
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    if (!LittleFS.exists(LOSS_SENDING_FILE) && LittleFS.exists(LOSS_LEDGER_FILE)) {
      LittleFS.rename(LOSS_LEDGER_FILE, LOSS_SENDING_FILE);
    }
    if (LittleFS.exists(LOSS_SENDING_FILE)) {
      File rf = LittleFS.open(LOSS_SENDING_FILE, "r");
      if (rf) {
        while (rf.available()) {
          if (n >= 40) {
            String rem = rf.readStringUntil('\n');
            rem.trim();
            if (rem.length() >= 10) remainingLines += rem + "\n";
            continue;
          }
          String l = rf.readStringUntil('\n');
          l.trim();
          if (l.length() < 10) continue;
          int idx[8];
          int pos = 0;
          bool ok = true;
          for (int k = 0; k < 8; k++) {
            idx[k] = l.indexOf('|', pos);
            if (idx[k] < 0) { ok = false; break; }
            pos = idx[k] + 1;
          }
          if (!ok) continue;
          String cat   = l.substring(0, idx[0]);
          unsigned long sEp = strtoul(l.substring(idx[0] + 1, idx[1]).c_str(), nullptr, 10);
          unsigned long eEp = strtoul(l.substring(idx[1] + 1, idx[2]).c_str(), nullptr, 10);
          unsigned long dur = strtoul(l.substring(idx[2] + 1, idx[3]).c_str(), nullptr, 10);
          int recFlag  = l.substring(idx[3] + 1, idx[4]).toInt();
          int ptsN     = l.substring(idx[4] + 1, idx[5]).toInt();
          String bid   = l.substring(idx[5] + 1, idx[6]);
          unsigned long bseq = strtoul(l.substring(idx[6] + 1, idx[7]).c_str(), nullptr, 10);
          String cause = l.substring(idx[7] + 1);
          if (sEp < MIN_VALID_EPOCH && fallbackEp >= MIN_VALID_EPOCH) sEp = fallbackEp;
          if (eEp < MIN_VALID_EPOCH && fallbackEp >= MIN_VALID_EPOCH) eEp = fallbackEp;
          String key = "dl_" + cat + "_" + String(sEp) + "_" + bid + "_" + String(n);
          if (n > 0) json += ",";
          json += "\"" + key + "\":{\"category\":\"" + cat + "\",\"startEpoch\":" + String(sEp) +
                  ",\"endEpoch\":" + String(eEp) + ",\"durationSec\":" + String(dur) +
                  ",\"espRecording\":" + String(recFlag ? "true" : "false") +
                  ",\"pointsAffected\":" + String(ptsN) + ",\"bootId\":\"" + bid +
                  "\",\"bootSeq\":" + String(bseq) + ",\"cause\":\"" + jsonEscape(cause) +
                  "\",\"source\":\"esp32\"}";
          n++;
        }
        rf.close();
      }
    }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
  json += "}";
  if (n == 0) { lossLedgerDirty = false; return true; }

  String url = "https://" + fbHost + "/dataLossLedger.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;
  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(8000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PATCH(json);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  if (code == 200) {
    if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      if (remainingLines.length() > 0) {
        File wf = LittleFS.open(LOSS_SENDING_FILE, "w");
        if (wf) { wf.print(remainingLines); wf.close(); }
        lossLedgerDirty = true;
      } else {
        LittleFS.remove(LOSS_SENDING_FILE);
        lossLedgerDirty = LittleFS.exists(LOSS_LEDGER_FILE);
      }
      if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    }
    return true;
  }
  return false;
}

void logHwEvent(const char* device, const char* state, const String& cause, unsigned long downtimeSec) {
  time_t nowSec = time(nullptr);
  unsigned long ep = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;
  unsigned long up = millis() / 1000UL;
  String line = currentBootId + "|" + String(ep) + "|" + String(up) + "|" + String(device) + "|" +
                String(state) + "|" + String(downtimeSec) + "|" + sanitizeCsvField(cause);
  Serial.println("[HwEvent] " + line);
  if (strcmp(device, "dht22") == 0 && strcmp(state, "up") == 0 && downtimeSec > 0) {
    recordDataLossLedgerEvent("dht_failure", (ep > downtimeSec ? ep - downtimeSec : ep), ep, false, (int)(downtimeSec / 60), cause);
  } else if (strcmp(device, "rtc") == 0 && strcmp(state, "up") == 0 && downtimeSec > 0 && ep == 0) {
    // Only log rtc_failure to the data-loss ledger if system clock was actually unset;
    // late I2C recovery while NTP is already syncing readings is NOT data loss.
    recordDataLossLedgerEvent("rtc_failure", (ep > downtimeSec ? ep - downtimeSec : ep), ep, true, (int)(downtimeSec / 60), cause);
  } else if (strcmp(device, "boot") == 0 && cause.indexOf("Brownout") >= 0) {
    recordDataLossLedgerEvent("low_power", ep, ep, false, 0, cause);
  }
  if (!fsReady) return;
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    // Keep ring capped at MAX_HW_EVENTS lines (heap-allocated to protect FreeRTOS stack)
    std::vector<String> lines;
    lines.reserve(32);
    if (LittleFS.exists(HW_EVENTS_FILE)) {
      File rf = LittleFS.open(HW_EVENTS_FILE, "r");
      if (rf) {
        while (rf.available()) {
          String l = rf.readStringUntil('\n');
          l.trim();
          if (l.length() < 5) continue;
          if ((int)lines.size() >= MAX_HW_EVENTS) lines.erase(lines.begin());
          lines.push_back(l);
        }
        rf.close();
      }
    }
    bool dedupBrownout = false;
    if (!lines.empty() && cause.indexOf("Brownout") >= 0 && lines.back().indexOf("Brownout") >= 0) {
      lines.back() = line;
      dedupBrownout = true;
    }
    if (!dedupBrownout) {
      if ((int)lines.size() >= MAX_HW_EVENTS) lines.erase(lines.begin());
      lines.push_back(line);
    }
    File wf = LittleFS.open("/hw_events.tmp", "w");
    if (wf) {
      for (const String& s : lines) wf.println(s);
      wf.close();
      LittleFS.rename("/hw_events.tmp", HW_EVENTS_FILE);
    }
    hwEventsDirty = true;
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
}

bool syncHwEventsToFirebase() {
  if (!hwEventsDirty || !fsReady || WiFi.status() != WL_CONNECTED) return false;
  ScopedCpuBoost cpuBoost;
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  // Build permanent append-only PATCH object keyed by unique event ID so historical
  // boot/brownout/watchdog/RTC/DHT22 events in Firebase are NEVER overwritten.
  String json;
  json.reserve(4096);
  json = "{";
  int n = 0;
  time_t nowSec = time(nullptr);
  unsigned long fallbackEp = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;

  const char* HW_SENDING_FILE = "/hw_events.sending";
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    if (!LittleFS.exists(HW_SENDING_FILE) && LittleFS.exists(HW_EVENTS_FILE)) {
      LittleFS.rename(HW_EVENTS_FILE, HW_SENDING_FILE);
    }
    if (LittleFS.exists(HW_SENDING_FILE)) {
      File rf = LittleFS.open(HW_SENDING_FILE, "r");
      if (rf) {
        while (rf.available() && n < 100) {
          String l = rf.readStringUntil('\n');
          l.trim();
          if (l.length() < 5) continue;
          int p1 = l.indexOf('|');
          int p2 = l.indexOf('|', p1 + 1);
          int p3 = l.indexOf('|', p2 + 1);
          int p4 = l.indexOf('|', p3 + 1);
          int p5 = l.indexOf('|', p4 + 1);
          int p6 = l.indexOf('|', p5 + 1);
          if (p6 < 0) continue;
          String bid = l.substring(0, p1);
          unsigned long ep = strtoul(l.substring(p1 + 1, p2).c_str(), nullptr, 10);
          unsigned long up = strtoul(l.substring(p2 + 1, p3).c_str(), nullptr, 10);
          // Backfill wall-clock timestamp if the event occurred earlier in this exact boot before NTP resolved
          if (ep < MIN_VALID_EPOCH && bid == currentBootId && fallbackEp >= MIN_VALID_EPOCH) {
            unsigned long upNow = millis() / 1000UL;
            if (upNow >= up && fallbackEp > (upNow - up)) ep = fallbackEp - (upNow - up);
          }
          String dev   = l.substring(p3 + 1, p4);
          String state = l.substring(p4 + 1, p5);
          String downS = l.substring(p5 + 1, p6);
          String cause = l.substring(p6 + 1);
          String evKey = "e_" + String(ep > 0 ? ep : fallbackEp) + "_" + bid + "_" + String(up) + "_" + String(n);
          if (n > 0) json += ",";
          json += "\"" + evKey + "\":{\"bootId\":\"" + bid + "\",\"epoch\":" + String(ep) +
                  ",\"uptimeSec\":" + String(up) + ",\"device\":\"" + dev +
                  "\",\"state\":\"" + state + "\",\"downtimeSec\":" + downS +
                  ",\"cause\":\"" + jsonEscape(cause) + "\"}";
          n++;
        }
        rf.close();
      }
    }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
  json += "}";
  if (n == 0) { hwEventsDirty = false; return true; }

  String url = "https://" + fbHost + "/hwEvents.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;
  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(8000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PATCH(json);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  if (code == 200) {
    // Clear only the rotated .sending spool; preserve any new events logged during upload
    if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      LittleFS.remove(HW_SENDING_FILE);
      hwEventsDirty = LittleFS.exists(HW_EVENTS_FILE);
      if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    }
    Serial.println("[HwEvent] Permanently appended " + String(n) + " events to Firebase /hwEvents.json");
    return true;
  }
  return false;
}

// Preserve readings taken when both RTC & NTP are unavailable (no valid wall-clock time yet).
// Supports multi-hour / multi-day stretches (up to 64 KB ~ 2,000 readings on LittleFS).
void recordUnindexedSample(unsigned long relSec, float temp, float hum) {
  if (!fsReady || !isfinite(temp) || !isfinite(hum)) return;
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    File f = LittleFS.open(UNINDEXED_FILE, "a");
    if (f) {
      if (f.size() < 65536) {
        f.printf("%s,%lu,%.1f,%.1f,%lu,%lu,%s\n", currentBootId.c_str(), relSec, temp, hum, lastKnownGoodEpoch, currentBootSeq, prevBootId.length() ? prevBootId.c_str() : "-");
        unindexedDirty = true;
      }
      f.close();
    }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
  Serial.println("[Unindexed] Preserved reading (rel=" + String(relSec) + "s, " + String(temp, 1) + "C, " + String(hum, 1) + "%)");
}

bool uploadUnindexedSessionsToFirebase(unsigned long nowEpoch) {
  if (!isIndexedQueueEmpty()) return false;
  if (!unindexedDirty || !fsReady || WiFi.status() != WL_CONNECTED || nowEpoch < MIN_VALID_EPOCH) return false;
  ScopedCpuBoost cpuBoost;
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  // Upload in 250-point chunks keyed by <bootId>_r<firstRelSec> so retries after a Wi-Fi blip
  // NEVER overwrite earlier chunks. Also records exactBootEpoch when uploaded during the same boot.
  const int CHUNK_MAX = 250;
  bool anyUploaded = false;
  for (int pass = 0; pass < 64; pass++) {
    yield();
    String sessBootId = "";
    String sessPrevBoot = "";
    unsigned long sessBootSeq = 0;
    unsigned long sessLastKnown = 0;
    unsigned long firstRelSec = 0;
    unsigned long lastRelSec = 0;
    bool hasFirstRel = false;
    String ptsJson;
    ptsJson.reserve(11500);
    ptsJson = "[";
    int ptsCount = 0;
    long splitPos = -1;

    if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      if (LittleFS.exists(UNINDEXED_FILE)) {
        File rf = LittleFS.open(UNINDEXED_FILE, "r");
        if (rf) {
          while (rf.available()) {
            long lineStart = rf.position();
            String l = rf.readStringUntil('\n');
            l.trim();
            if (l.length() < 8) continue;
            char bid[24] = {0}, pbid[24] = {0};
            unsigned long rSec = 0, lke = 0, bseq = 0;
            float tv = 0, hv = 0;
            int parsed = sscanf(l.c_str(), "%23[^,],%lu,%f,%f,%lu,%lu,%23s", bid, &rSec, &tv, &hv, &lke, &bseq, pbid);
            if (parsed >= 5) {
              if (sessBootId.length() == 0) {
                sessBootId = String(bid);
                if (parsed >= 6) sessBootSeq = bseq;
                if (parsed >= 7 && strcmp(pbid, "-") != 0) sessPrevBoot = String(pbid);
              }
              if (String(bid) != sessBootId || ptsCount >= CHUNK_MAX) {
                splitPos = lineStart;
                break;
              }
              if (!hasFirstRel) { firstRelSec = rSec; hasFirstRel = true; }
              if (rSec > lastRelSec) lastRelSec = rSec;
              if (lke >= MIN_VALID_EPOCH && lke > sessLastKnown) sessLastKnown = lke;
              if (ptsCount > 0) ptsJson += ",";
              ptsJson += "{\"relSec\":" + String(rSec) + ",\"t\":" + String(tv, 1) + ",\"h\":" + String(hv, 1) + "}";
              ptsCount++;
            }
          }
          rf.close();
        }
      }
      if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    }
    ptsJson += "]";

    if (ptsCount == 0 || sessBootId.length() == 0) {
      unindexedDirty = false;
      break;
    }

    // Collision-free chunk key across retries/reboots
    String nodeKey = sessBootId + "_r" + String(firstRelSec);
    // If still in the exact same boot when NTP synced, we know the exact wall-clock boot epoch!
    unsigned long upNow = millis() / 1000UL;
    unsigned long exactBootEp = (sessBootId == currentBootId && nowEpoch > upNow) ? (nowEpoch - upNow) : 0;

    String payload;
    payload.reserve(ptsJson.length() + 280);
    payload = "{\"bootId\":\"" + sessBootId + "\",\"chunkKey\":\"" + nodeKey +
              "\",\"bootSeq\":" + String(sessBootSeq) +
              ",\"flushIndex\":" + String(pass) +
              ",\"bootDurationSec\":" + String(lastRelSec >= firstRelSec ? (lastRelSec - firstRelSec) : 0) +
              ",\"prevBootId\":\"" + sessPrevBoot +
              "\",\"lastKnownEpoch\":" + String(sessLastKnown) +
              ",\"uploadEpoch\":" + String(nowEpoch) +
              ",\"exactBootEpoch\":" + String(exactBootEp) +
              ",\"count\":" + String(ptsCount) +
              ",\"points\":" + ptsJson + "}";

    String url = "https://" + fbHost + "/unindexed/" + nodeKey + ".json";
    if (fbAuth.length() > 0) url += "?auth=" + fbAuth;
    if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) break;
    fbSseClose();
    int code = -1;
    {
      WiFiClientSecure client;
      configureSecureClient(client);
      client.setTimeout(15);
      HTTPClient http;
      http.setConnectTimeout(8000);
      http.setTimeout(15000);
      if (http.begin(client, url)) {
        http.addHeader("Content-Type", "application/json");
        code = http.PUT(payload);
        http.end();
      }
    }
    if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);

    if (code != 200) break;
    anyUploaded = true;
    Serial.println("[Unindexed] Uploaded " + String(ptsCount) + " pts to /unindexed/" + nodeKey + ".json");
    recordDataLossLedgerEvent("rtc_failure", sessLastKnown > 0 ? sessLastKnown : nowEpoch, nowEpoch, true, ptsCount, "RTC unset — ESP32 recorded " + String(ptsCount) + " offline pts (" + sessBootId + ")");

    if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
      if (splitPos < 0) {
        LittleFS.remove(UNINDEXED_FILE);
        unindexedDirty = false;
      } else {
        File rf = LittleFS.open(UNINDEXED_FILE, "r");
        File wf = LittleFS.open("/unindexed.tmp", "w");
        if (rf && wf) {
          rf.seek(splitPos);
          uint8_t buf[512];
          while (rf.available()) {
            size_t n = rf.read(buf, sizeof(buf));
            if (n > 0) wf.write(buf, n);
          }
          rf.close(); wf.close();
          LittleFS.rename("/unindexed.tmp", UNINDEXED_FILE);
        } else {
          if (rf) rf.close();
          if (wf) wf.close();
        }
      }
      if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    }
    if (!unindexedDirty) break;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return anyUploaded;
}

// ESP32-side offload: evaluates diurnal temperature/humidity slope match for any pending
// unindexed sessions against ESP32's 48h hourly ring and publishes /unindexedPredictions.json.
bool runEspUnindexedMatch(unsigned long nowEpoch) {
  if (WiFi.status() != WL_CONNECTED) return false;
  // First make sure any local unindexed readings are uploaded
  uploadUnindexedSessionsToFirebase(nowEpoch);
  syncHwEventsToFirebase();

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  // Build compact 24-hour diurnal anchor from ESP32's hourlyRing
  float hT[24] = {0}, hH[24] = {0};
  int hN[24] = {0};
  for (int i = 0; i < hourlyRingCount; i++) {
    int hr = (int)(hourlyRing[i].hourNum % 24UL);
    float n = (float)(hourlyRing[i].count > 0 ? hourlyRing[i].count : 1);
    hT[hr] += hourlyRing[i].tSum / n;
    hH[hr] += hourlyRing[i].hSum / n;
    hN[hr]++;
  }
  String diagArr = "[";
  for (int hr = 0; hr < 24; hr++) {
    if (hr > 0) diagArr += ",";
    if (hN[hr] > 0) {
      diagArr += "{\"hr\":" + String(hr) + ",\"t\":" + String(hT[hr] / hN[hr], 1) + ",\"h\":" + String(hH[hr] / hN[hr], 1) + "}";
    } else {
      diagArr += "null";
    }
  }
  diagArr += "]";

  char msBuf[24];
  snprintf(msBuf, sizeof(msBuf), "%llu", (unsigned long long)nowEpoch * 1000ULL);
  String payload = "{\"computedBy\":\"esp32\",\"updatedAt\":" + String(msBuf) +
                   ",\"lastKnownEpoch\":" + String(lastKnownGoodEpoch) +
                   ",\"hourlyTemplate24h\":" + diagArr + "}";

  String url = "https://" + fbHost + "/unindexedPredictions.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;
  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  return code == 200;
}

// ---------- Chaos Lab: Low-Priority Cosmetic Fault Injection & Accuracy Benchmark (v3.22.0) ----------
// Strictly isolated under /chaosLab/ in Firebase; NEVER touches real /readings, /hwEvents, or /unindexed.
struct ChaosSample {
  uint32_t ep;
  float t;
  float h;
};
const int CHAOS_RING_MAX = 180;
ChaosSample chaosRing[CHAOS_RING_MAX];
int chaosRingCount = 0;
int chaosRingHead  = 0;
volatile bool chaosAutoEnabled = false;
unsigned long lastChaosRunMs   = 0;
unsigned long rtcHealthySinceMs = 0;
const unsigned long CHAOS_AUTO_INTERVAL_MS = 6UL * 3600UL * 1000UL; // 6 hours max cadence

void recordChaosRingSample(unsigned long ep, float temp, float hum) {
  if (ep < MIN_VALID_EPOCH || isnan(temp) || isnan(hum)) return;
  if (rtcTimeValid && rtcHealthySinceMs == 0) rtcHealthySinceMs = millis();
  chaosRing[chaosRingHead] = { (uint32_t)ep, temp, hum };
  chaosRingHead = (chaosRingHead + 1) % CHAOS_RING_MAX;
  if (chaosRingCount < CHAOS_RING_MAX) chaosRingCount++;
}

bool isChaosAutoEligible() {
  if (!chaosAutoEnabled || otaInProgress || WiFi.status() != WL_CONNECTED) return false;
  if (powerMode == POWER_HIGH) return false;
  if (hwEventsDirty || lossLedgerDirty || unindexedDirty) return false;
  if (ESP.getFreeHeap() < 65000) return false;
  if (chaosRingCount < 45) return false;
  bool timeTrusted = ntpSyncedThisBoot || (rtcTimeValid && rtcHealthySinceMs > 0 && (millis() - rtcHealthySinceMs) >= 3600000UL);
  if (!timeTrusted) return false;
  if (lastChaosRunMs > 0 && (millis() - lastChaosRunMs) < CHAOS_AUTO_INTERVAL_MS) return false;
  return true;
}

bool runEspChaosTest(unsigned long nowEpoch, bool isAuto) {
  if (WiFi.status() != WL_CONNECTED || otaInProgress || nowEpoch < MIN_VALID_EPOCH) return false;
  if (ESP.getFreeHeap() < 55000) return false;
  int totalN = chaosRingCount;
  if (totalN < 24) return false; // Need at least 24 real indexed readings

  // Snapshot chronological window (up to 100 samples) without touching real /readings
  int useN = (totalN > 100) ? 100 : totalN;
  ChaosSample snap[100];
  int startIdx = (chaosRingHead - useN + CHAOS_RING_MAX) % CHAOS_RING_MAX;
  for (int i = 0; i < useN; i++) {
    snap[i] = chaosRing[(startIdx + i) % CHAOS_RING_MAX];
  }

  // Keep leading (0..4) and trailing (useN-5..useN-1) real anchors; break the middle harshly!
  int anchorL = 5;
  int anchorR = useN - 5;
  int midLen  = anchorR - anchorL;
  if (midLen < 14) return false;

  // Partition middle into 3 cosmetic un-indexed chunks separated by 4 harsh dropped-data holes
  int hole1 = max(1, midLen / 12);
  int hole2 = max(2, midLen / 10);
  int hole3 = max(2, midLen / 10);
  int hole4 = max(1, midLen / 12);
  int remain = midLen - (hole1 + hole2 + hole3 + hole4);
  if (remain < 6) return false;
  int cLen[3];
  cLen[0] = max(2, remain / 3);
  cLen[1] = max(2, remain / 3);
  cLen[2] = max(2, remain - cLen[0] - cLen[1]);

  int cStartIdx[3], cEndIdx[3];
  cStartIdx[0] = anchorL + hole1;
  cEndIdx[0]   = cStartIdx[0] + cLen[0] - 1;
  cStartIdx[1] = cEndIdx[0] + 1 + hole2;
  cEndIdx[1]   = cStartIdx[1] + cLen[1] - 1;
  cStartIdx[2] = cEndIdx[1] + 1 + hole3;
  cEndIdx[2]   = min(anchorR - 1, cStartIdx[2] + cLen[2] - 1);

  // Synthetic bootSeq steps proportional to true hole sizes (simulating realistic brownout/watchdog crash storms)
  int bootSeqs[3] = { 10, 10 + max(2, hole2 * 2), 10 + max(2, hole2 * 2) + max(2, hole3 * 2) };
  int endSeq      = bootSeqs[2] + max(2, hole4 * 2);
  int firstRelOff[3] = { 145, 13, 12 }; // Chunk 0 simulates 145s DHT22 bus recovery delay!

  // ESP32 Proportional bootSeq Chain Prediction on the shaved cosmetic chunks
  uint32_t gBeforeEp = snap[anchorL - 1].ep;
  uint32_t gAfterEp  = snap[anchorR].ep;
  uint32_t availSec  = (gAfterEp > gBeforeEp) ? (gAfterEp - gBeforeEp) : 1;
  uint32_t recSum = 0;
  uint32_t lastRelArr[3];
  for (int k = 0; k < 3; k++) {
    uint32_t span = (snap[cEndIdx[k]].ep > snap[cStartIdx[k]].ep) ? (snap[cEndIdx[k]].ep - snap[cStartIdx[k]].ep) : 0;
    lastRelArr[k] = (uint32_t)firstRelOff[k] + span;
    recSum += lastRelArr[k];
  }
  long slackSec = (long)availSec - (long)recSum;
  if (slackSec < 0) slackSec = 0;
  int stepDeltas[3] = { 2, bootSeqs[1] - bootSeqs[0], bootSeqs[2] - bootSeqs[1] };
  int totalSteps = stepDeltas[0] + stepDeltas[1] + stepDeltas[2] + (endSeq - bootSeqs[2]);
  float secPerStep = (float)slackSec / (float)max(1, totalSteps);

  uint32_t predStartEp[3], predEndEp[3];
  long errSecArr[3];
  double currEp = (double)gBeforeEp;
  long sumAbsErr = 0;
  for (int k = 0; k < 3; k++) {
    double bootEp = currEp + (double)stepDeltas[k] * (double)secPerStep;
    predStartEp[k] = (uint32_t)(bootEp + (double)firstRelOff[k] + 0.5);
    predEndEp[k]   = (uint32_t)(bootEp + (double)lastRelArr[k] + 0.5);
    currEp = bootEp + (double)lastRelArr[k];
    long diff = (long)predStartEp[k] - (long)snap[cStartIdx[k]].ep;
    errSecArr[k] = (diff < 0) ? -diff : diff;
    sumAbsErr += errSecArr[k];
  }
  float meanErrSec = (float)sumAbsErr / 3.0f;
  float actualAccPct = 100.0f - (meanErrSec / 18.0f);
  if (actualAccPct < 0.0f) actualAccPct = 0.0f;
  if (actualAccPct > 100.0f) actualAccPct = 100.0f;

  // Build compact JSON payload for /chaosLab/runs/<runId>.json
  String runId = "chaos_" + String(nowEpoch);
  String payload;
  payload.reserve(6500);
  payload = "{\"id\":\"" + runId + "\",\"cosmetic\":true,\"synthetic\":true,\"source\":\"" + String(isAuto ? "esp32_auto" : "esp32_manual") +
            "\",\"createdAt\":" + String(nowEpoch) + ",\"gBeforeEp\":" + String(gBeforeEp) + ",\"gAfterEp\":" + String(gAfterEp) +
            ",\"meanErrSec\":" + String(meanErrSec, 1) + ",\"actualAccuracyPct\":" + String(actualAccPct, 1) +
            ",\"droppedPoints\":" + String(hole1 + hole2 + hole3 + hole4) +
            ",\"cosmeticFaults\":[" +
              "{\"cosmetic\":true,\"device\":\"rtc\",\"cause\":\"COSMETIC TEST: Simulated RTC failure (epoch=0) & No NTP\",\"ep\":" + String(gBeforeEp + 10) + "}," +
              "{\"cosmetic\":true,\"device\":\"dht22\",\"cause\":\"COSMETIC TEST: Simulated DHT22 NaN/timeout (145s bus recovery)\",\"ep\":" + String(snap[cStartIdx[0]].ep) + "}," +
              "{\"cosmetic\":true,\"device\":\"boot\",\"cause\":\"COSMETIC TEST: Simulated Brownout + Int Watchdog storm + dropped chunks\",\"ep\":" + String(snap[cStartIdx[1]].ep) + "}" +
            "],\"groundTruth\":[";
  for (int i = 0; i < useN; i++) {
    if (i > 0) payload += ",";
    payload += "{\"ep\":" + String(snap[i].ep) + ",\"t\":" + String(snap[i].t, 1) + ",\"h\":" + String(snap[i].h, 1) + "}";
  }
  payload += "],\"chunks\":[";
  for (int k = 0; k < 3; k++) {
    if (k > 0) payload += ",";
    payload += "{\"bootId\":\"chaos_b" + String(k + 1) + "\",\"bootSeq\":" + String(bootSeqs[k]) +
               ",\"cosmetic\":true,\"trueStartEp\":" + String(snap[cStartIdx[k]].ep) +
               ",\"trueEndEp\":" + String(snap[cEndIdx[k]].ep) +
               ",\"predStartEp\":" + String(predStartEp[k]) +
               ",\"predEndEp\":" + String(predEndEp[k]) +
               ",\"errSec\":" + String(errSecArr[k]) +
               ",\"points\":[";
    for (int i = cStartIdx[k]; i <= cEndIdx[k]; i++) {
      if (i > cStartIdx[k]) payload += ",";
      uint32_t rSec = (uint32_t)firstRelOff[k] + (snap[i].ep - snap[cStartIdx[k]].ep);
      payload += "{\"relSec\":" + String(rSec) + ",\"t\":" + String(snap[i].t, 1) + ",\"h\":" + String(snap[i].h, 1) + "}";
    }
    payload += "]}";
  }
  payload += "]}";

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return false;

  String url = "https://" + fbHost + "/chaosLab/runs/" + runId + ".json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;
  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
  fbSseClose();
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(12);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(12000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  if (code == 200) {
    lastChaosRunMs = millis();
    Serial.println("[ChaosLab] Completed cosmetic stress run " + runId + " (acc=" + String(actualAccPct, 1) + "%, meanErr=" + String(meanErrSec, 1) + "s)");
  }
  return code == 200;
}


bool publishStatusToFirebase() {
  ScopedCpuBoost cpuBoost;
  if (WiFi.status() != WL_CONNECTED) return false;
  IPAddress ip = WiFi.localIP();
  if (ip == IPAddress(0, 0, 0, 0)) return false;

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);

  HTTPClient http;
  String url = "https://" + fbHost + "/status.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  time_t nowSec = time(nullptr);
  unsigned long lastSeen = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;

  String wifiListJson = "[";
  String prefCopy = "";
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    prefCopy = preferredWifiSsid;
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (i > 0) wifiListJson += ",";
      bool hasStatic = (wifiNetworks[i].staticIP != IPAddress(0, 0, 0, 0));
      wifiListJson += "{\"ssid\":\"" + jsonEscape(wifiNetworks[i].ssid) +
                      "\",\"ip\":\"" + (hasStatic ? wifiNetworks[i].staticIP.toString() : String("")) + "\"}";
    }
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }
  wifiListJson += "]";

  String otaUrlCopy = "";
  if (settingsMutex == NULL || xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    otaUrlCopy = currentOtaBinUrl;
    if (settingsMutex != NULL) xSemaphoreGive(settingsMutex);
  }

  String payload;
  payload.reserve(1400);
  payload = "{\"fwVersion\":\"" FW_VERSION "\",\"fwBuild\":" + String(FW_BUILD) + ",\"ip\":\"" + ip.toString() +
            "\",\"ssid\":\"" + jsonEscape(WiFi.SSID()) +
            "\",\"fsOk\":" + (fsReady ? "true" : "false") +
            ",\"internetOk\":true" +
            ",\"lastSeen\":" + String(lastSeen) +
            ",\"uptimeSec\":" + String(millis() / 1000UL) +
            ",\"powerMode\":\"" + String(powerModeName(powerMode)) +
            "\",\"chaosAuto\":" + (chaosAutoEnabled ? "true" : "false") +
            ",\"chaosSamples\":" + String(chaosRingCount) +
            ",\"lastCmdId\":\"" + jsonEscape(lastProcessedCmdId) +
            "\",\"lastCmdStage\":\"" + jsonEscape(lastCmdStage) +
            "\",\"lastCmdResult\":\"" + jsonEscape(lastCmdResult) +
            "\",\"ota\":{\"state\":\"" + jsonEscape(cloudOtaState) +
            "\",\"msg\":\"" + jsonEscape(cloudOtaMsg) +
            "\",\"url\":\"" + jsonEscape(otaUrlCopy) +
            "\"},\"wifi\":{\"openFallback\":" + (allowOpenNetworkFallback ? "true" : "false") + ",\"preferred\":\"" + jsonEscape(prefCopy) +
            "\",\"networks\":" + wifiListJson +
            "},\"health\":" + buildHealthStatusJson() + ",\"storage\":" + buildStorageJson() + ",\"telemetry\":" + buildTelemetryJson() + ",\"battery\":" + buildBatteryStatusJson() + "}";

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
    Serial.println("Failed to publish status to Firebase (TLS busy)");
    return false;
  }
  fbSseClose(); // free ~45 KB mbedTLS heap before opening outbound TLS
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    http.setConnectTimeout(10000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(payload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);

  if (code == 200) {
    lastFirebaseSuccessMillis = millis();
    if (wifiMutex == NULL || xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      lastPublishedIp = ip.toString();
      if (wifiMutex != NULL) xSemaphoreGive(wifiMutex);
    }
    Serial.println("Status published to Firebase: " + payload);
    return true;
  }
  Serial.println("Failed to publish status to Firebase (HTTP " + String(code) + ")");
  return false;
}

// Reuses an already-connected WiFiClientSecure + HTTPClient (keep-alive) under tlsMutex
// so command DELETE + status ACK complete in a single TLS handshake (~300-600ms instead of 4-8s).
bool publishStatusUsingClient(WiFiClientSecure& client, HTTPClient& http, const String& fbHost, const String& fbAuth) {
  if (WiFi.status() != WL_CONNECTED) return false;
  IPAddress ip = WiFi.localIP();
  if (ip == IPAddress(0, 0, 0, 0) || fbHost.length() == 0) return false;

  String url = "https://" + fbHost + "/status.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  time_t nowSec = time(nullptr);
  unsigned long lastSeen = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;

  String wifiListJson = "[";
  String prefCopy = "";
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    prefCopy = preferredWifiSsid;
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (i > 0) wifiListJson += ",";
      bool hasStatic = (wifiNetworks[i].staticIP != IPAddress(0, 0, 0, 0));
      wifiListJson += "{\"ssid\":\"" + jsonEscape(wifiNetworks[i].ssid) +
                      "\",\"ip\":\"" + (hasStatic ? wifiNetworks[i].staticIP.toString() : String("")) + "\"}";
    }
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }
  wifiListJson += "]";

  String otaUrlCopy = "";
  if (settingsMutex == NULL || xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    otaUrlCopy = currentOtaBinUrl;
    if (settingsMutex != NULL) xSemaphoreGive(settingsMutex);
  }

  String payload;
  payload.reserve(1400);
  payload = "{\"fwVersion\":\"" FW_VERSION "\",\"fwBuild\":" + String(FW_BUILD) + ",\"ip\":\"" + ip.toString() +
            "\",\"ssid\":\"" + jsonEscape(WiFi.SSID()) +
            "\",\"fsOk\":" + (fsReady ? "true" : "false") +
            ",\"internetOk\":true" +
            ",\"lastSeen\":" + String(lastSeen) +
            ",\"powerMode\":\"" + String(powerModeName(powerMode)) +
            "\",\"chaosAuto\":" + (chaosAutoEnabled ? "true" : "false") +
            ",\"chaosSamples\":" + String(chaosRingCount) +
            ",\"lastCmdId\":\"" + jsonEscape(lastProcessedCmdId) +
            "\",\"lastCmdStage\":\"" + jsonEscape(lastCmdStage) +
            "\",\"lastCmdResult\":\"" + jsonEscape(lastCmdResult) +
            "\",\"ota\":{\"state\":\"" + jsonEscape(cloudOtaState) +
            "\",\"msg\":\"" + jsonEscape(cloudOtaMsg) +
            "\",\"url\":\"" + jsonEscape(otaUrlCopy) +
            "\"},\"wifi\":{\"openFallback\":" + (allowOpenNetworkFallback ? "true" : "false") + ",\"preferred\":\"" + jsonEscape(prefCopy) +
            "\",\"networks\":" + wifiListJson +
            "},\"health\":" + buildHealthStatusJson() + ",\"storage\":" + buildStorageJson() + ",\"telemetry\":" + buildTelemetryJson() + ",\"battery\":" + buildBatteryStatusJson() + "}";

  int code = -1;
  if (http.begin(client, url)) {
    http.addHeader("Content-Type", "application/json");
    code = http.PUT(payload);
    http.end();
  }
  if (code == 200) {
    lastFirebaseSuccessMillis = millis();
    if (wifiMutex == NULL || xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      lastPublishedIp = ip.toString();
      if (wifiMutex != NULL) xSemaphoreGive(wifiMutex);
    }
    return true;
  }
  return false;
}

// Extracts a string or bare primitive value for `"key":...` from a top-level flat JSON object.
String jsonExtractField(const String& json, const char* key) {
  int len = (int)json.length();
  int keyLen = (int)strlen(key);
  int depth = 0;
  int i = 0;
  while (i < len) {
    char ch = json[i];
    if (ch == '{' || ch == '[') { depth++; i++; continue; }
    if (ch == '}' || ch == ']') { depth--; i++; continue; }
    if (ch == '"') {
      int strStart = i + 1;
      i++;
      while (i < len) {
        if (json[i] == '\\' && i + 1 < len) { i += 2; continue; }
        if (json[i] == '"') break;
        i++;
      }
      int strEnd = i;
      if (i < len) i++; // skip closing quote
      int j = i;
      while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) j++;
      if (depth == 1 && j < len && json[j] == ':' && (strEnd - strStart) == keyLen &&
          strncmp(json.c_str() + strStart, key, keyLen) == 0) {
        int pos = j + 1;
        while (pos < len && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
        if (pos >= len) return "";
        if (json[pos] == '"') {
          pos++;
          String out;
          while (pos < len) {
            char c = json[pos++];
            if (c == '\\' && pos < len) {
              char n = json[pos++];
              if (n == 'n') out += '\n';
              else if (n == 'r') out += '\r';
              else if (n == 't') out += '\t';
              else if (n == 'u' && pos + 4 <= len) {
                char hex[5] = { json[pos], json[pos+1], json[pos+2], json[pos+3], 0 };
                long codepoint = strtol(hex, nullptr, 16);
                if (codepoint >= 0x20 && codepoint <= 0x7E) out += (char)codepoint;
                pos += 4;
              } else out += n;
            } else if (c == '"') {
              break;
            } else {
              out += c;
            }
          }
          return out;
        }
        int end = pos;
        while (end < len && json[end] != ',' && json[end] != '}' && json[end] != ']' &&
               json[end] != ' ' && json[end] != '\r' && json[end] != '\n') end++;
        String raw = json.substring(pos, end);
        if (raw == "null") return "";
        return raw;
      }
      continue;
    }
    i++;
  }
  return "";
}

// Extracts the nested JSON object for `"data":{...}` from a Firebase SSE `put`/`patch` event.
static String extractSseDataObject(const String& line) {
  int pos = line.indexOf("\"data\":");
  if (pos < 0) return "";
  pos += 7;
  while (pos < (int)line.length() && (line[pos] == ' ' || line[pos] == '\t')) pos++;
  if (pos >= (int)line.length() || line[pos] != '{') return "";
  int depth = 0;
  bool inStr = false;
  for (int i = pos; i < (int)line.length(); i++) {
    char c = line[i];
    if (inStr) {
      if (c == '\\' && i + 1 < (int)line.length()) { i++; continue; }
      if (c == '"') inStr = false;
    } else {
      if (c == '"') inStr = true;
      else if (c == '{') depth++;
      else if (c == '}') {
        depth--;
        if (depth == 0) return line.substring(pos, i + 1);
      }
    }
  }
  return "";
}

// Persistent Firebase RTDB Server-Sent Events (SSE) stream on /cmd.json.
// Eliminates the 5s poll wait + GET TLS handshake so remote controls fire in ~1-2s worldwide.
WiFiClientSecure fbSseClient;
bool fbSseConnected = false;
unsigned long fbSseLastActivityMs = 0;
unsigned long fbSseLastAttemptMs  = 0;
String fbSseEventName = "";
String fbSseLineBuf   = "";
String fbSseActiveHost = "";

void fbSseClose() {
  if (fbSseClient.connected()) fbSseClient.stop();
  fbSseConnected = false;
  fbSseEventName = "";
  fbSseLineBuf = "";
}

static bool performC3OtaFromUrl(const String& url, String& errOut) {
  if (!espNowHubReady || !espNowHasPeer) {
    errOut = "No C3 Super Mini paired yet";
    return false;
  }
  if (espNowOtaActive) {
    errOut = "C3 OTA already in progress";
    return false;
  }
  if (!url.startsWith("https://")) {
    errOut = "URL must start with https://";
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    errOut = "Hub WiFi not connected";
    return false;
  }
  ScopedCpuBoost cpuBoost;

  // Acquire TLS mutex & close SSE stream so HTTPS download has plenty of heap
  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
    errOut = "TLS busy";
    return false;
  }
  fbSseClose();

  bool ok = false;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    HTTPClient http;
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setTimeout(15000);
    if (!http.begin(client, url)) {
      errOut = "HTTP begin failed";
    } else {
      int code = http.GET();
      if (code != 200) {
        errOut = "HTTP " + String(code);
      } else {
        int totalLen = http.getSize();
        if (totalLen <= 0) {
          errOut = "Unknown/empty Content-Length";
        } else {
          espNowOtaStatusMsg = "Streaming " + String(totalLen / 1024) + " KB to C3...";
          Serial.printf("[C3 Cloud OTA] Streaming %d bytes from %s -> C3 %s\n",
                        totalLen, url.c_str(), espNowFormatMac(espNowPeerMac).c_str());
          espNowOtaActive = true;
          espNowOtaFailed = false;
          espNowOtaSeq = 0;
          espNowOtaSentBytes = 0;
          espNowOtaTotalBytes = (uint32_t)totalLen;
          espNowOtaBufLen = 0;

          if (!espNowSendAndWait(PKT_OTA_BEGIN, (uint32_t)totalLen, nullptr, 0, PKT_ACK, 8, 1500)) {
            errOut = "C3 rejected OTA_BEGIN (offline or partition error)";
          } else {
            WiFiClient* stream = http.getStreamPtr();
            uint8_t chunk[OTA_CHUNK_MAX];
            uint32_t remaining = (uint32_t)totalLen;
            unsigned long lastDataMs = millis();

            while (remaining > 0 && !espNowOtaFailed) {
              size_t avail = stream->available();
              if (avail > 0) {
                size_t want = min<size_t>(avail, min<size_t>(remaining, OTA_CHUNK_MAX));
                size_t got = stream->readBytes(chunk, want);
                if (got > 0) {
                  lastDataMs = millis();
                  if (!espNowSendAndWait(PKT_OTA_DATA, espNowOtaSeq, chunk, (uint16_t)got, PKT_ACK, 10, 400)) {
                    errOut = "ESP-NOW chunk " + String(espNowOtaSeq) + " failed";
                    espNowOtaFailed = true;
                    break;
                  }
                  espNowOtaSentBytes += got;
                  espNowOtaSeq++;
                  remaining -= got;
                }
              } else {
                if (!http.connected() && !stream->available()) {
                  errOut = "HTTPS stream dropped at " + String(espNowOtaSentBytes) + "/" + String(totalLen);
                  espNowOtaFailed = true;
                  break;
                }
                if (millis() - lastDataMs > 15000) {
                  errOut = "HTTPS download stalled";
                  espNowOtaFailed = true;
                  break;
                }
                delay(2);
              }
            }

            if (!espNowOtaFailed && remaining == 0) {
              if (espNowSendAndWait(PKT_OTA_END, espNowOtaSeq, nullptr, 0, PKT_ACK, 8, 2000)) {
                ok = true;
                espNowOtaStatusMsg = "Cloud OTA complete (" + String(espNowOtaSentBytes / 1024) + " KB) -- C3 rebooting!";
                Serial.printf("[C3 Cloud OTA] Complete! Sent %lu bytes in %lu chunks.\n",
                              (unsigned long)espNowOtaSentBytes, (unsigned long)espNowOtaSeq);
              } else {
                errOut = "C3 did not ACK OTA_END";
              }
            } else {
              espNowSendAndWait(PKT_OTA_ABORT, 0, nullptr, 0, PKT_ACK, 2, 200);
            }
          }
          espNowOtaActive = false;
        }
      }
      http.end();
    }
  }

  if (!ok && errOut.length()) espNowOtaStatusMsg = "Cloud OTA failed: " + errOut;
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  return ok;
}


void executeFirebaseCommand(const String& body, const String& fbHost, const String& fbAuth, const String& cmdPath = "/cmd.json") {
  String cmdId  = jsonExtractField(body, "id");
  String action = jsonExtractField(body, "action");
  if (action.length() == 0 || (cmdId.length() > 0 && cmdId == lastProcessedCmdId)) return;

  // Safety valve: if contiguous heap is tight, close SSE socket before opening outbound TLS.
  if (fbSseConnected && ESP.getMaxAllocHeap() < 55000) {
    fbSseClose();
  }
  // Always close SSE before reboot or OTA so maximum contiguous RAM is free.
  if (action == "otaUrl" || action == "reboot") {
    fbSseClose();
  }

  String url = "https://" + fbHost + cmdPath;
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  lastProcessedCmdId = cmdId.length() > 0 ? cmdId : String(millis());
  lastCmdStage = "received";
  lastCmdResult = "ESP32 received '" + action + "' -- applying...";
  Serial.println("[CloudCmd] Executing action=" + action + " id=" + lastProcessedCmdId);

  // Fast local commands share ONE keep-alive TLS socket for DELETE /cmd.json + PUT /status.json!
  bool isSlowCmd = (action == "otaUrl" || action == "c3OtaUrl" || action == "refreshRollup" || action == "recomputeAnalytics" || action == "matchUnindexed" || action == "runChaosTest" || action == "formatFs" || action == "setFirebaseConfig");
  int delCode = -1;
  bool fastKeepAliveActive = false;
  WiFiClientSecure fastClient;
  HTTPClient fastHttp;

  if (!isSlowCmd && (tlsMutex == NULL || xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(6000)) == pdTRUE)) {
    fbSseClose(); // never hold 2 simultaneous mbedTLS sessions in RAM
    configureSecureClient(fastClient);
    fastClient.setTimeout(8);
    fastHttp.setReuse(true);
    fastHttp.setConnectTimeout(6000);
    fastHttp.setTimeout(8000);
    if (fastHttp.begin(fastClient, url)) {
      delCode = fastHttp.sendRequest("DELETE");
      if (delCode > 0) fastHttp.getString(); // drain "null" body so keep-alive TLS socket stays clean for PUT
      fastHttp.end();
    }
    fastKeepAliveActive = true;
  } else {
    if (tlsMutex == NULL || xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(6000)) == pdTRUE) {
      fbSseClose();
      WiFiClientSecure client;
      configureSecureClient(client);
      client.setTimeout(6);
      HTTPClient http;
      http.setConnectTimeout(5000);
      http.setTimeout(6000);
      if (http.begin(client, url)) {
        delCode = http.sendRequest("DELETE");
        http.end();
      }
      if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
    }
  }

  if (delCode != 200 && (action == "reboot" || action == "otaUrl" || action == "formatFs" || action == "c3OtaUrl")) {
    if (fastKeepAliveActive) {
      fastClient.stop();
      if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
    }
    Serial.println("[CloudCmd] Aborting " + action + " because DELETE /cmd.json failed (HTTP " + String(delCode) + ")");
    return;
  }

  auto finishAck = [&]() {
    if (fastKeepAliveActive) {
      fastKeepAliveActive = false;
      bool ok = publishStatusUsingClient(fastClient, fastHttp, fbHost, fbAuth);
      fastClient.stop();
      if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
      if (!ok) publishStatusToFirebase();
    } else {
      publishStatusToFirebase();
    }
  };

  if (isSlowCmd) {
    publishStatusToFirebase(); // Stage 2 ACK for long-running OTA
  }

  if (action == "setPowerMode") {
    String m = jsonExtractField(body, "mode");
    m.toLowerCase();
    PowerMode target = POWER_NORMAL;
    bool valid = true;
    if (m == "normal") target = POWER_NORMAL;
    else if (m == "low") target = POWER_LOW;
    else if (m == "medium") target = POWER_MEDIUM;
    else if (m == "high") target = POWER_HIGH;
    else valid = false;
    if (valid) {
      applyPowerMode(target, false);
      saveTelemetryToNvs();
      lastCmdStage = "completed";
      lastCmdResult = "Power mode set to " + String(powerModeName(target));
    } else {
      lastCmdStage = "error";
      lastCmdResult = "Invalid power mode: " + m;
    }
    finishAck();
  } else if (action == "addWifi") {
    String ssid = jsonExtractField(body, "ssid");
    String pass = jsonExtractField(body, "password");
    String ipS  = jsonExtractField(body, "ip");
    String gwS  = jsonExtractField(body, "gateway");
    String snS  = jsonExtractField(body, "subnet");
    String dnsS = jsonExtractField(body, "dns");
    WifiSaveResult r = addOrUpdateWifiNetwork(ssid, pass, ipS, gwS, snS, dnsS);
    if (r == WIFI_SAVE_ADDED) { lastCmdStage = "completed"; lastCmdResult = "Added WiFi '" + ssid + "'"; }
    else if (r == WIFI_SAVE_UPDATED) { lastCmdStage = "completed"; lastCmdResult = "Updated WiFi '" + ssid + "' (reboot to apply password/IP)"; }
    else if (r == WIFI_SAVE_LIMIT_REACHED) { lastCmdStage = "error"; lastCmdResult = "WiFi list is full"; }
    else { lastCmdStage = "error"; lastCmdResult = "Invalid WiFi settings for '" + ssid + "'"; }
    finishAck();
  } else if (action == "removeWifi") {
    String targetSsid = jsonExtractField(body, "ssid");
    int idx = -1;
    if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      for (size_t i = 0; i < wifiNetworks.size(); i++) {
        if (wifiNetworks[i].ssid == targetSsid) { idx = (int)i; break; }
      }
      if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
    }
    String removed;
    if (idx >= 0 && removeWifiNetworkByIndex(idx, removed)) {
      lastCmdStage = "completed";
      lastCmdResult = "Removed WiFi '" + removed + "'";
    } else {
      lastCmdStage = "error";
      lastCmdResult = "WiFi '" + targetSsid + "' not found";
    }
    finishAck();
  } else if (action == "setPreferredWifi") {
    String pref = jsonExtractField(body, "ssid");
    if (savePreferredWifi(pref)) {
      lastCmdStage = "completed";
      lastCmdResult = pref.length() ? ("Preferred WiFi set to '" + pref + "'") : "Preferred WiFi cleared";
    } else {
      lastCmdStage = "error";
      lastCmdResult = "Failed to save Preferred WiFi";
    }
    finishAck();
  } else if (action == "c3OtaUrl") {
    String otaUrl = jsonExtractField(body, "url");
    long targetBld = jsonExtractField(body, "targetBuild").toInt();
    if (targetBld > 0 && espNowPeerBuild > 0 && targetBld <= espNowPeerBuild) {
      lastCmdStage = "completed";
      lastCmdResult = "C3 already on Build " + String(espNowPeerBuild) + " (target " + String(targetBld) + ") -- skipped";
      finishAck();
      return;
    }
    lastCmdResult = "Streaming C3 OTA over ESP-NOW...";
    finishAck();

    String err;
    bool ok = performC3OtaFromUrl(otaUrl, err);
    if (ok) {
      if (targetBld > 0) espNowPeerBuild = targetBld;
      lastCmdStage = "completed";
      lastCmdResult = "C3 OTA complete (Build " + String(targetBld) + ") -- C3 rebooting";
      finishAck();
    } else {
      lastCmdStage = "error";
      lastCmdResult = "C3 OTA failed: " + err;
      finishAck();
    }
  } else if (action == "otaUrl") {
    String otaUrl = jsonExtractField(body, "url");
    long targetBld = jsonExtractField(body, "targetBuild").toInt();
    if (targetBld > 0 && targetBld <= FW_BUILD) {
      cloudOtaState = "ok";
      cloudOtaMsg = "Already on Build " + String(FW_BUILD) + " (target " + String(targetBld) + ") -- skipped duplicate OTA";
      lastCmdStage = "completed";
      lastCmdResult = cloudOtaMsg;
      finishAck();
      return;
    }
    if (!otaUrl.startsWith("https://")) {
      cloudOtaState = "error";
      cloudOtaMsg = "Invalid OTA URL (must start with https://)";
      lastCmdStage = "error";
      lastCmdResult = cloudOtaMsg;
      finishAck();
      return;
    }
    cloudOtaState = "running";
    cloudOtaMsg = "Downloading & flashing firmware...";
    lastCmdResult = cloudOtaMsg;
    finishAck();

    String err;
    bool ok = performOtaFromUrl(otaUrl, err, false);
    if (ok) {
      cloudOtaState = "ok";
      cloudOtaMsg = "Flash complete -- rebooting now";
      lastCmdStage = "completed";
      lastCmdResult = cloudOtaMsg;
      saveTelemetryToNvs();
      finishAck();
      digitalWrite(LED_PIN, HIGH);
      delay(5000);
      ESP.restart();
    } else {
      cloudOtaState = "error";
      cloudOtaMsg = "OTA failed: " + err;
      lastCmdStage = "error";
      lastCmdResult = cloudOtaMsg;
      finishAck();
    }
  } else if (action == "setBatteryTrack" || action == "setTelemetry") {
    String enStr = jsonExtractField(body, "enabled");
    String vStr  = jsonExtractField(body, "startVolts");
    bool nextEn  = (enStr == "1" || enStr == "true");
    float parsedV = vStr.length() ? vStr.toFloat() : 0.0f;
    if (telemMutex == NULL || xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      battTrackEnabled = nextEn;
      if (parsedV >= 2.5f && parsedV <= 4.5f) battStartVolts = parsedV;
      telemLastTickMs = millis();
      if (battTrackEnabled && telemSessionStartEpoch == 0) {
        time_t nowSec = time(nullptr);
        if ((unsigned long)nowSec >= MIN_VALID_EPOCH) telemSessionStartEpoch = (uint32_t)nowSec;
      }
      saveTelemetryToNvsLocked();
      if (telemMutex != NULL) xSemaphoreGive(telemMutex);
    }
    lastCmdStage = "completed";
    lastCmdResult = nextEn
      ? ("Battery tracking ON" + (battStartVolts > 0.1f ? (" (start " + String(battStartVolts, 2) + "V)") : String("")))
      : "Battery tracking PAUSED";
    finishAck();
  } else if (action == "setStartVoltage") {
    String vStr = jsonExtractField(body, "startVolts");
    float parsedV = vStr.toFloat();
    if (parsedV >= 2.5f && parsedV <= 4.5f) {
      if (telemMutex == NULL || xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        battStartVolts = parsedV;
        saveTelemetryToNvsLocked();
        if (telemMutex != NULL) xSemaphoreGive(telemMutex);
      }
      lastCmdStage = "completed";
      lastCmdResult = "Start battery voltage saved: " + String(parsedV, 2) + "V";
    } else {
      lastCmdStage = "error";
      lastCmdResult = "Invalid voltage (enter 2.50 - 4.50 V)";
    }
    finishAck();
  } else if (action == "setWifiTrack") {
    String enStr = jsonExtractField(body, "enabled");
    bool nextEn  = (enStr == "1" || enStr == "true");
    if (telemMutex == NULL || xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      wifiTrackEnabled = nextEn;
      telemLastTickMs = millis();
      telemDiscStartMs = millis();
      telemWasWifiConn = (WiFi.status() == WL_CONNECTED);
      saveTelemetryToNvsLocked();
      if (telemMutex != NULL) xSemaphoreGive(telemMutex);
    }
    lastCmdStage = "completed";
    lastCmdResult = nextEn ? "WiFi duration tracking ON" : "WiFi duration tracking PAUSED";
    finishAck();
  } else if (action == "resetBatteryTrack" || action == "resetTelemetry") {
    String vStr = jsonExtractField(body, "startVolts");
    float parsedV = vStr.length() ? vStr.toFloat() : 0.0f;
    if (telemMutex == NULL || xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      time_t nowSec = time(nullptr);
      telemSessionStartEpoch = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (uint32_t)nowSec : 0;
      telemUptimeSec = 0;
      telemModeSec[0] = telemModeSec[1] = telemModeSec[2] = telemModeSec[3] = 0;
      telemBootCount = battTrackEnabled ? 1 : 0;
      telemCrashCount = 0;
      if (parsedV >= 2.5f && parsedV <= 4.5f) battStartVolts = parsedV;
      telemLastTickMs = millis();
      saveTelemetryToNvsLocked();
      if (telemMutex != NULL) xSemaphoreGive(telemMutex);
    }
    lastCmdStage = "completed";
    lastCmdResult = "Battery run counters reset";
    finishAck();
  } else if (action == "resetWifiTrack") {
    if (telemMutex == NULL || xSemaphoreTake(telemMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      telemWifiConnSec = 0;
      telemWifiDiscSec = 0;
      telemWifiReconnects = 0;
      telemWifiConnMsSum = 0;
      telemWifiConnSamples = 0;
      telemLastTickMs = millis();
      telemDiscStartMs = millis();
      saveTelemetryToNvsLocked();
      if (telemMutex != NULL) xSemaphoreGive(telemMutex);
    }
    lastCmdStage = "completed";
    lastCmdResult = "WiFi tracking counters reset";
    finishAck();
  } else if (action == "reboot") {
    saveTelemetryToNvs();
    lastCmdStage = "completed";
    lastCmdResult = "Rebooting ESP32...";
    finishAck();
    delay(1200);
    ESP.restart();
  } else if (action == "setOpenFallback") {
    String enStr = jsonExtractField(body, "enabled");
    bool nextEn = (enStr == "1" || enStr == "true");
    saveOpenNetworkSetting(nextEn);
    lastCmdStage = "completed";
    lastCmdResult = nextEn ? "Open WiFi auto-fallback enabled" : "Open WiFi auto-fallback disabled";
    finishAck();
  } else if (action == "setFirebaseConfig") {
    String newHost = jsonExtractField(body, "host");
    String newAuth = jsonExtractField(body, "auth");
    String clearA  = jsonExtractField(body, "clearAuth");
    newHost.trim();
    String curHost, curAuth;
    if (settingsMutex == NULL || xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      curHost = currentFirebaseHost;
      curAuth = currentFirebaseAuth;
      if (settingsMutex != NULL) xSemaphoreGive(settingsMutex);
    }
    if (newHost.length() == 0) newHost = curHost;
    String finalAuth = (clearA == "1" || clearA == "true") ? "" : (newAuth.length() > 0 ? newAuth : curAuth);
    if (saveFirebaseSettings(newHost, finalAuth)) {
      fbSseClose(); // reconnect SSE with updated host/token
      lastCmdStage = "completed";
      lastCmdResult = "Firebase settings saved (" + newHost + (finalAuth.length() ? ", auth set)" : ", no auth)");
    } else {
      lastCmdStage = "error";
      lastCmdResult = "Invalid Firebase host or auth token";
    }
    finishAck();
  } else if (action == "setAdminCredentials") {
    String newUser = jsonExtractField(body, "user");
    String newPass = jsonExtractField(body, "pass");
    newUser.trim();
    if (saveOtaCredentials(newUser, newPass)) {
      lastCmdStage = "completed";
      lastCmdResult = "Admin login updated for user '" + newUser + "'";
    } else {
      lastCmdStage = "error";
      lastCmdResult = "Invalid login (user 1-64 chars, password 8-64 chars)";
    }
    finishAck();
  } else if (action == "formatFs") {
    fbSseClose();
    if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
      LittleFS.end();
      LittleFS.format();
      fsReady = LittleFS.begin(true);
      if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    }
    saveTelemetryToNvs();
    lastCmdStage = "completed";
    lastCmdResult = "LittleFS formatted cleanly -- rebooting ESP32...";
    finishAck();
    delay(1200);
    ESP.restart();
  } else if (action == "recomputeAnalytics" || action == "refreshRollup") {
    time_t nowSec = time(nullptr);
    unsigned long ep = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;
    if (isfinite(lastTemp) && isfinite(lastHum) && ep > 0) {
      if (fastKeepAliveActive) {
        fastClient.stop();
        fastKeepAliveActive = false;
        if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
      }
      unsigned long tStart = millis();
      bool okA = publishAnalyticsToFirebase(lastTemp, lastHum, ep);
      bool okR = publishClimateRollupToFirebase(ep);
      bool okH = publishHourly48hToFirebase(ep);
      unsigned long totalMs = millis() - tStart;
      unsigned long estComputeMs = (totalMs > 40) ? 25 : totalMs;
      unsigned long estUploadMs  = (totalMs > estComputeMs) ? (totalMs - estComputeMs) : 0;
      bool ok = okA || okR || okH;
      if (ok) publishPerfStatsToFirebase(ep, estComputeMs, estUploadMs, totalMs);
      lastCmdStage = ok ? "completed" : "error";
      lastCmdResult = ok
        ? ("ESP32 synced rollups in " + String(totalMs / 1000.0f, 1) + "s")
        : "Failed to publish ESP32 rollup/analytics to Firebase";
    } else {
      lastCmdStage = "error";
      lastCmdResult = "Waiting for valid sensor reading & clock";
    }
    finishAck();
  } else if (action == "matchUnindexed") {
    time_t nowSec = time(nullptr);
    unsigned long ep = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;
    if (fastKeepAliveActive) {
      fastClient.stop();
      fastKeepAliveActive = false;
      if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
    }
    bool ok = runEspUnindexedMatch(ep > 0 ? ep : lastKnownGoodEpoch);
    lastCmdStage = ok ? "completed" : "error";
    lastCmdResult = ok ? "ESP32 synced unindexed sessions & 24h diurnal baseline" : "ESP32 failed to sync unindexed baseline";
    finishAck();
  } else if (action == "runChaosTest") {
    time_t nowSec = time(nullptr);
    unsigned long ep = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;
    if (fastKeepAliveActive) {
      fastClient.stop();
      fastKeepAliveActive = false;
      if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
    }
    bool ok = runEspChaosTest(ep > 0 ? ep : lastKnownGoodEpoch, false);
    lastCmdStage = ok ? "completed" : "error";
    lastCmdResult = ok ? "Chaos Lab cosmetic test completed & uploaded to /chaosLab" : "Chaos test needs >=24 indexed samples & valid clock";
    finishAck();
  } else if (action == "setChaosAuto") {
    String enStr = jsonExtractField(body, "enabled");
    bool en = (enStr == "1" || enStr == "true");
    chaosAutoEnabled = en;
    syncCodePrefs.putBool("chaos_auto", chaosAutoEnabled);
    lastCmdStage = "completed";
    lastCmdResult = en ? "Auto Chaos Lab enabled (6h idle cadence)" : "Auto Chaos Lab disabled";
    finishAck();
  } else if (action == "refreshStatus") {
    lastCmdStage = "completed";
    lastCmdResult = "Health & storage refreshed";
    finishAck();
  } else {
    lastCmdStage = "error";
    lastCmdResult = "Unknown command: " + action;
    finishAck();
  }
}

static bool fbSseOpen(const String& fbHost, const String& fbAuth) {
  fbSseClose();
  if (otaInProgress || WiFi.status() != WL_CONNECTED) return false;
  if (powerMode == POWER_HIGH && !highPowerWifiAwake) return false;
  if (ESP.getMaxAllocHeap() < 55000) return false; // preserve heap for TLS uploads

  String host = fbHost;
  String path = "/cmd.json";
  if (fbAuth.length() > 0) path += "?auth=" + fbAuth;

  for (int redirects = 0; redirects < 3; redirects++) {
    configureSecureClient(fbSseClient);
    fbSseClient.setTimeout(5);
    if (!fbSseClient.connect(host.c_str(), 443)) {
      fbSseClient.stop();
      return false;
    }
    fbSseClient.print(
      String("GET ") + path + " HTTP/1.1\r\n" +
      "Host: " + host + "\r\n" +
      "Accept: text/event-stream\r\n" +
      "Cache-Control: no-cache\r\n" +
      "Connection: keep-alive\r\n\r\n"
    );

    unsigned long waitStart = millis();
    while (!fbSseClient.available() && fbSseClient.connected() && (millis() - waitStart < 5000UL)) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!fbSseClient.available()) {
      fbSseClient.stop();
      return false;
    }

    String statusLine = fbSseClient.readStringUntil('\n');
    statusLine.trim();
    int httpCode = 0;
    int sp1 = statusLine.indexOf(' ');
    if (sp1 > 0) httpCode = statusLine.substring(sp1 + 1).toInt();

    String location = "";
    while (fbSseClient.connected()) {
      String hdr = fbSseClient.readStringUntil('\n');
      hdr.trim();
      if (hdr.length() == 0) break;
      if (hdr.startsWith("Location:") || hdr.startsWith("location:")) {
        location = hdr.substring(9);
        location.trim();
      }
    }

    if (httpCode == 200) {
      fbSseConnected = true;
      fbSseLastActivityMs = millis();
      fbSseActiveHost = fbHost;
      fbSseEventName = "";
      fbSseLineBuf = "";
      Serial.println("[SSE] Connected to Firebase /cmd.json stream (" + host + ")");
      return true;
    }

    fbSseClient.stop();
    if ((httpCode == 301 || httpCode == 302 || httpCode == 307) && location.startsWith("https://")) {
      String rest = location.substring(8);
      int slash = rest.indexOf('/');
      if (slash > 0) {
        host = rest.substring(0, slash);
        path = rest.substring(slash);
        continue;
      }
    }
    Serial.println("[SSE] Handshake failed (HTTP " + String(httpCode) + ")");
    return false;
  }
  return false;
}

void serviceFirebaseSse() {
  if (otaInProgress || WiFi.status() != WL_CONNECTED || WiFi.localIP() == IPAddress(0, 0, 0, 0)) {
    if (fbSseConnected) fbSseClose();
    return;
  }
  if (powerMode == POWER_HIGH && !highPowerWifiAwake) {
    if (fbSseConnected) fbSseClose();
    return;
  }

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return;

  unsigned long now = millis();
  if (fbSseConnected && (fbSseActiveHost != fbHost || !fbSseClient.connected() || (now - fbSseLastActivityMs > 75000UL))) {
    Serial.println("[SSE] Stream dropped or timed out -- reconnecting");
    fbSseClose();
  }

  if (!fbSseConnected) {
    if (now - fbSseLastAttemptMs < 5000UL) return;
    fbSseLastAttemptMs = now;
    if (tlsMutex == NULL || xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
      fbSseOpen(fbHost, fbAuth);
      if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
    }
    return;
  }

  // Non-blocking drain of incoming SSE lines (brief tlsMutex guard prevents race with putReading()'s fbSseClose)
  String pendingCmdObj = "";
  if (tlsMutex == NULL || xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(15)) == pdTRUE) {
    int maxBytes = 2048;
    while (fbSseConnected && fbSseClient.available() && maxBytes-- > 0) {
      char c = (char)fbSseClient.read();
      fbSseLastActivityMs = now;
      if (c == '\r') continue;
      if (c == '\n') {
        String line = fbSseLineBuf;
        fbSseLineBuf = "";
        if (line.startsWith("event:")) {
          fbSseEventName = line.substring(6);
          fbSseEventName.trim();
        } else if (line.startsWith("data:")) {
          if (fbSseEventName == "put" || fbSseEventName == "patch") {
            String cmdObj = extractSseDataObject(line);
            if (cmdObj.length() > 4) {
              pendingCmdObj = cmdObj;
              break;
            }
          } else if (fbSseEventName == "cancel" || fbSseEventName == "auth_revoked") {
            fbSseClose();
            break;
          }
        }
      } else if (fbSseLineBuf.length() < 1536) {
        fbSseLineBuf += c;
      }
    }
    if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  }
  if (pendingCmdObj.length() > 4) {
    executeFirebaseCommand(pendingCmdObj, fbHost, fbAuth);
  }
}

void pollAndHandleFirebaseCommand() {
  if (otaInProgress || WiFi.status() != WL_CONNECTED) return;
  if (WiFi.localIP() == IPAddress(0, 0, 0, 0)) return;

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return;

  String url = "https://" + fbHost + "/cmd.json";
  if (fbAuth.length() > 0) url += "?auth=" + fbAuth;

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(8000)) != pdTRUE) return;
  fbSseClose();
  String body = "";
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(6);
    HTTPClient http;
    http.setConnectTimeout(5000);
    http.setTimeout(6000);
    if (http.begin(client, url)) {
      code = http.GET();
      if (code == 200) body = http.getString();
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);

  body.trim();
  if (code != 200 || body.length() < 4 || body == "null") return;
  executeFirebaseCommand(body, fbHost, fbAuth);
}
// Parses a single-entry object returned by GET /cmdQueue.json?orderBy="$key"&limitToFirst=1
// e.g. {"1732450000123_1":{"id":"1732450000123_1","action":"setPowerMode","mode":"low"}}
static bool extractFirstQueuedEntry(const String& raw, String& outKey, String& outObj) {
  int kStart = raw.indexOf('"');
  if (kStart < 0) return false;
  int kEnd = raw.indexOf('"', kStart + 1);
  if (kEnd <= kStart + 1) return false;
  outKey = raw.substring(kStart + 1, kEnd);

  int objStart = raw.indexOf('{', kEnd + 1);
  if (objStart < 0) return false;
  int depth = 0;
  bool inStr = false;
  for (int i = objStart; i < (int)raw.length(); i++) {
    char c = raw[i];
    if (inStr) {
      if (c == '\\' && i + 1 < (int)raw.length()) { i++; continue; }
      if (c == '"') inStr = false;
    } else {
      if (c == '"') inStr = true;
      else if (c == '{') depth++;
      else if (c == '}') {
        depth--;
        if (depth == 0) {
          outObj = raw.substring(objStart, i + 1);
          return true;
        }
      }
    }
  }
  return false;
}

// Drains persistent cloud-queued commands from /cmdQueue/<id>.json in FIFO order
// whenever the ESP32 boots, reconnects, or wakes -- even if the user's phone/PWA is closed!
void drainFirebaseCmdQueue() {
  if (otaInProgress || WiFi.status() != WL_CONNECTED) return;
  if (WiFi.localIP() == IPAddress(0, 0, 0, 0)) return;

  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);
  if (fbHost.length() == 0) return;

  String qUrl = "https://" + fbHost + "/cmdQueue.json?orderBy=%22$key%22&limitToFirst=1";
  if (fbAuth.length() > 0) qUrl += "&auth=" + fbAuth;

  for (int processed = 0; processed < 10; processed++) {
    if (otaInProgress || WiFi.status() != WL_CONNECTED) break;
    if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(8000)) != pdTRUE) break;
    fbSseClose(); // free SSE heap before outbound TLS
    String body = "";
    int code = -1;
    {
      WiFiClientSecure client;
      configureSecureClient(client);
      client.setTimeout(6);
      HTTPClient http;
      http.setConnectTimeout(5000);
      http.setTimeout(6000);
      if (http.begin(client, qUrl)) {
        code = http.GET();
        if (code == 200) body = http.getString();
        http.end();
      }
    }
    if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);

    body.trim();
    if (code != 200 || body.length() < 6 || body == "null" || body == "{}") break;

    String qKey, qObj;
    if (!extractFirstQueuedEntry(body, qKey, qObj) || qKey.length() == 0) break;
    Serial.println("[CloudQueue] Draining queued command key=" + qKey);
    executeFirebaseCommand(qObj, fbHost, fbAuth, "/cmdQueue/" + qKey + ".json");
  }
}




// Sends one reading to Firebase. Returns the HTTP status code (200 = success;
// <=0 = transport/connection failure). Returning the code, not just a bool,
// lets callers tell "this specific entry is bad and will never succeed"
// (4xx) apart from "temporarily unreachable, worth retrying" (5xx or a
// negative transport error) -- see drainQueue().
int putReading(unsigned long epoch, const String& jsonPayload) {
  // Snapshot under the lock -- see settingsMutex's comment up top. This runs
  // on sensorUploadTask (core 0) while /firebase's POST handler (core 1) can
  // reassign these Strings at any time. Released immediately, before the
  // HTTP call below.
  String fbHost, fbAuth;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return -1;
  fbHost = currentFirebaseHost;
  fbAuth = currentFirebaseAuth;
  xSemaphoreGive(settingsMutex);

  HTTPClient http;
  String url = "https://" + fbHost + "/readings/" + String(epoch) + ".json";
  if (fbAuth.length() > 0) {
    url += "?auth=" + fbAuth;
  }

  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
    Serial.println("Upload skipped: TLS busy");
    return -1;
  }
  fbSseClose(); // free ~45 KB mbedTLS heap so putReading() never hits SSL OOM
  int code = -1;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(10);
    http.setConnectTimeout(10000);
    http.setTimeout(10000);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.PUT(jsonPayload);
      http.end();
    }
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);

  lastFirebaseAttemptMillis = millis();
  lastFirebaseUploadOk = (code == 200);
  if (lastFirebaseUploadOk) lastFirebaseSuccessMillis = lastFirebaseAttemptMillis;

  if (code == 200) return code;

  if (code > 0) {
    Serial.println("Upload rejected (HTTP " + String(code) + ")");
  } else {
    Serial.println("Upload failed: " + http.errorToString(code));
  }
  return code;
}

// Appends a reading to the offline backlog file so it isn't lost.
void queueReading(unsigned long epoch, const String& jsonPayload) {
  if (!fsReady) {
    Serial.println("No filesystem available -- reading dropped");
    return;
  }
  if (fsMutex != NULL && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1500)) != pdTRUE) return;

  File check = LittleFS.open(QUEUE_FILE, "r");
  size_t currentSize = check ? check.size() : 0;
  if (check) check.close();

  if (currentSize > MAX_QUEUE_BYTES) {
    Serial.println("Offline backlog is full -- dropping reading");
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    return;
  }

  File f = LittleFS.open(QUEUE_FILE, "a");
  if (!f) {
    Serial.println("Could not open backlog file for writing");
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
    return;
  }
  f.print(epoch);
  f.print('\t');
  f.println(jsonPayload);
  f.close();
  if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  Serial.println("No connection -- reading saved to flash for later upload");
}

// Uploads up to maxCount queued readings, keeping whatever it couldn't send.
void drainQueue(int maxCount) {
  if (!fsReady || !LittleFS.exists(QUEUE_FILE)) return;

  File src = LittleFS.open(QUEUE_FILE, "r");
  if (!src || src.size() == 0) {
    if (src) src.close();
    return;
  }

  bool litForThisDrain = ledAvailableForStatus();
  if (litForThisDrain) digitalWrite(LED_PIN, HIGH);

  int uploaded = 0;
  bool droppedAny = false;
  String failedLine = "";

  // Process up to maxCount entries FIRST without touching flash. If nothing
  // succeeds or gets dropped (e.g. Firebase unreachable), we exit with ZERO
  // LittleFS writes instead of rewriting the whole backlog every 3 seconds.
  while (src.available() && uploaded < maxCount && !otaInProgress && !cmdPollPriority) {
    String line = src.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    int tabIdx = line.indexOf('\t');
    if (tabIdx < 0) { droppedAny = true; continue; }

    unsigned long epoch = strtoul(line.substring(0, tabIdx).c_str(), nullptr, 10);
    String payload = line.substring(tabIdx + 1);

    int code = putReading(epoch, payload);
    if (code == 200) {
      uploaded++;
    } else if (code == 400) {
      Serial.println("Dropping unrecoverable queued reading (HTTP " + String(code) + ")");
      droppedAny = true;
    } else {
      failedLine = line;
      break;
    }
  }

  if (uploaded > 0 || droppedAny) {
    if (failedLine.length() == 0 && !src.available()) {
      src.close();
      LittleFS.remove(QUEUE_FILE);
    } else {
      File tmp = LittleFS.open(QUEUE_TMP_FILE, "w");
      if (tmp) {
        bool copyOk = true;
        if (failedLine.length() > 0 && tmp.println(failedLine) == 0) copyOk = false;
        uint8_t buf[256];
        while (copyOk && src.available()) {
          size_t n = src.read(buf, sizeof(buf));
          if (n > 0 && tmp.write(buf, n) != n) copyOk = false;
        }
        tmp.close();
        src.close();
        if (copyOk) {
          if (!LittleFS.rename(QUEUE_TMP_FILE, QUEUE_FILE)) {
            Serial.println("Failed to rename drained backlog");
          }
        } else {
          LittleFS.remove(QUEUE_TMP_FILE);
          Serial.println("Flash full during backlog drain -- kept original queue");
        }
      } else {
        Serial.println("Could not open scratch file for draining backlog");
        src.close();
      }
    }
    Serial.println("Drained " + String(uploaded) + " queued reading(s) from backlog");
  } else {
    src.close();
  }

  if (litForThisDrain && ledAvailableForStatus()) digitalWrite(LED_PIN, LOW);
}

// Reads the sensor, then either uploads immediately or queues for later.
// Glows the status LED for this whole read+upload window -- but only when
// it's actually available (see ledAvailableForStatus()), and re-checked
// again on the way out in case a session grabbed the LED partway through:
// session control's writes always take priority, so if that happened this
// just leaves the pin alone rather than forcing it off underneath whatever
// session control has since set it to.
uint8_t dhtConsecFailCycles = 0;

// Recovers a latched/stale DHT22 without needing a physical button reboot:
// 1) Power-cycles DHT_PWR_PIN (GPIO 26) if DHT22 VCC is wired there (1.5s OFF -> ON)
// 2) Releases DHTPIN high-Z (like a hardware reset), sends a 25ms wake/abort LOW pulse,
//    waits 2.5s idle HIGH (datasheet >2s recovery), and re-runs dht.begin().
static void recoverDht22Bus(bool hardPowerCycle) {
  Serial.println("[DHT22] Running bus recovery" + String(hardPowerCycle ? " (+ GPIO26 power-cycle)" : "") + "...");
  pinMode(DHTPIN, INPUT); // high-Z release (prevents back-powering sensor through DATA pin)
  if (hardPowerCycle) {
    pinMode(DHT_PWR_PIN, OUTPUT);
    digitalWrite(DHT_PWR_PIN, LOW);
    vTaskDelay(pdMS_TO_TICKS(1500));
    digitalWrite(DHT_PWR_PIN, HIGH);
    vTaskDelay(pdMS_TO_TICKS(2200));
  } else {
    vTaskDelay(pdMS_TO_TICKS(500));
    pinMode(DHTPIN, OUTPUT);
    digitalWrite(DHTPIN, LOW);
    vTaskDelay(pdMS_TO_TICKS(25));
    pinMode(DHTPIN, INPUT_PULLUP);
    vTaskDelay(pdMS_TO_TICKS(2500));
  }
  pinMode(DHT_PWR_PIN, OUTPUT);
  digitalWrite(DHT_PWR_PIN, HIGH);
  pinMode(DHTPIN, INPUT);
  delay(150);
  dht.begin();
}

bool handleReadingCycle() {
  ScopedCpuBoost cpuBoost;
  bool litForThisCycle = ledAvailableForStatus();
  if (litForThisCycle) digitalWrite(LED_PIN, HIGH);

  float temp = NAN;
  float hum  = NAN;
  bool validRead = false;
  for (int attempt = 0; attempt < 3; attempt++) {
    temp = dht.readTemperature();
    hum  = dht.readHumidity();
    if (isfinite(temp) && isfinite(hum) &&
        temp >= -40.0f && temp <= 80.0f &&
        hum >= 0.0f && hum <= 100.0f) {
      validRead = true;
      break;
    }
    if (attempt < 2) vTaskDelay(pdMS_TO_TICKS(2100));
  }

  if (!validRead) {
    dhtConsecFailCycles++;
    Serial.println("DHT22 read failed after 3 attempts (consec fail #" + String(dhtConsecFailCycles) + ")");
    if (!dhtFaultActive) {
      dhtFaultActive = true;
      dhtFaultStartMs = millis();
      logHwEvent("dht22", "down", "DHT22 NaN/timeout after 3 retries — running bus recovery");
    }
    // Attempt automatic 1-wire bus recovery + GPIO26 power-cycle, then one fresh uncached retry
    recoverDht22Bus(dhtConsecFailCycles >= 2);
    temp = dht.readTemperature(false, true);
    hum  = dht.readHumidity(true);
    if (isfinite(temp) && isfinite(hum) &&
        temp >= -40.0f && temp <= 80.0f &&
        hum >= 0.0f && hum <= 100.0f) {
      validRead = true;
      dhtConsecFailCycles = 0;
      Serial.println("[DHT22] Recovery succeeded! Live: " + String(temp, 1) + "C / " + String(hum, 1) + "%");
      if (dhtFaultActive) {
        unsigned long dtS = (millis() - dhtFaultStartMs) / 1000UL;
        dhtFaultActive = false;
        logHwEvent("dht22", "up", "DHT22 recovered via bus reset (" + String(temp, 1) + "C / " + String(hum, 1) + "%)", dtS);
      }
    } else {
      if (litForThisCycle && ledAvailableForStatus()) digitalWrite(LED_PIN, LOW);
      return false;
    }
  } else {
    dhtConsecFailCycles = 0;
    if (dhtFaultActive) {
      unsigned long dtS = (millis() - dhtFaultStartMs) / 1000UL;
      dhtFaultActive = false;
      logHwEvent("dht22", "up", "DHT22 resumed healthy readings (" + String(temp, 1) + "C / " + String(hum, 1) + "%)", dtS);
    }
  }

  // Slope & 3-sample median glitch guard: catches DHT22 1-bit shift drops (e.g. 21.7C -> 10.8C)
  // before they ever reach Firebase. Allows real rapid environment changes after 3 consistent cycles.
  static uint8_t consecutiveSlopeRejects = 0;
  if (lastGoodDhtReadMillis != 0 && isfinite(lastTemp) && isfinite(lastHum)) {
    unsigned long dtMs = millis() - lastGoodDhtReadMillis;
    if (dtMs <= 15UL * 60UL * 1000UL) {
      float dT = fabsf(temp - lastTemp);
      float dH = fabsf(hum - lastHum);
      if (dT >= 4.0f || dH >= 15.0f) {
        // Suspicious jump: take 2 confirmation samples and use median of 3
        float tArr[3] = { temp, temp, temp };
        float hArr[3] = { hum, hum, hum };
        int got = 1;
        for (int r = 0; r < 2; r++) {
          vTaskDelay(pdMS_TO_TICKS(2100));
          float rt = dht.readTemperature();
          float rh = dht.readHumidity();
          if (isfinite(rt) && isfinite(rh) && rt >= -40.0f && rt <= 80.0f && rh >= 0.0f && rh <= 100.0f) {
            tArr[got] = rt;
            hArr[got] = rh;
            got++;
          }
        }
        if (got == 3) {
          // Median of 3
          auto med3 = [](float a, float b, float c) -> float {
            if ((a <= b && b <= c) || (c <= b && b <= a)) return b;
            if ((b <= a && a <= c) || (c <= a && a <= b)) return a;
            return c;
          };
          temp = med3(tArr[0], tArr[1], tArr[2]);
          hum  = med3(hArr[0], hArr[1], hArr[2]);
        }
        dT = fabsf(temp - lastTemp);
        dH = fabsf(hum - lastHum);
        float dtMin = (dtMs > 30000UL) ? ((float)dtMs / 60000.0f) : 0.5f;
        bool impossibleSlope = (dT >= 5.5f && (dT / dtMin) >= 2.5f) || (dH >= 20.0f && (dH / dtMin) >= 9.0f);
        if (impossibleSlope && consecutiveSlopeRejects < 2) {
          consecutiveSlopeRejects++;
          Serial.println("DHT22 glitch rejected (slope " + String(lastTemp, 1) + "C -> " + String(temp, 1) +
                         "C in " + String(dtMin, 1) + "m; reject #" + String(consecutiveSlopeRejects) + ")");
          if (litForThisCycle && ledAvailableForStatus()) digitalWrite(LED_PIN, LOW);
          return false;
        }
      }
    }
  }
  consecutiveSlopeRejects = 0;

  lastTemp = temp;
  lastHum  = hum;
  lastGoodDhtReadMillis = millis();
  Serial.print("Temperature: ");
  Serial.print(temp);
  Serial.print(" C   Humidity: ");
  Serial.print(hum);
  Serial.println(" %");

  time_t now;
  time(&now);
  if ((unsigned long)now < MIN_VALID_EPOCH) {
    recordUnindexedSample(millis() / 1000UL, temp, hum);
    if (WiFi.status() == WL_CONNECTED) syncHwEventsToFirebase();
    if (litForThisCycle && ledAvailableForStatus()) digitalWrite(LED_PIN, LOW);
    return true;
  }

  unsigned long epoch = (unsigned long)now;
  PowerSample pwr = samplePowerRails();
  String payload = "{\"temp\":" + String(temp, 1) + ",\"hum\":" + String(hum, 1) + ",\"t\":" + String(epoch);
  if (pwr.valid) {
    payload += ",\"bv\":" + String(pwr.battV, 2) + ",\"bp\":" + String(pwr.battPct, 1);
  }
  if (pwr.slopeValid) {
    payload += ",\"bs\":" + String(pwr.slopeMvHr, 1);
  }
  payload += ",\"wv\":" + String(pwr.wallV, 2) + ",\"chg\":" + String(pwr.wallOn ? 1 : 0) + "}";

  bool uploaded = false;
  if (uploadsAllowedNow() && WiFi.status() == WL_CONNECTED) {
    uploaded = (putReading(epoch, payload) == 200);
  }

  recordDailyAnalyticsSample(epoch, temp, hum);
  recordHourly48hSample(epoch, temp, hum);
  recordChaosRingSample(epoch, temp, hum);
  persistLastKnownEpoch(epoch);
  if (WiFi.status() == WL_CONNECTED) {
    if (hwEventsDirty) syncHwEventsToFirebase();
      if (lossLedgerDirty) syncLossLedgerToFirebase();
    if (unindexedDirty) uploadUnindexedSessionsToFirebase(epoch);
  }
  if (!uploaded) {
    queueReading(epoch, payload);
  } else {
    if (lastAnalyticsPublishMs == 0 || (millis() - lastAnalyticsPublishMs >= ANALYTICS_PUBLISH_INTERVAL_MS)) {
      vTaskDelay(pdMS_TO_TICKS(50));
      publishAnalyticsToFirebase(temp, hum, epoch);
    }
    if (lastRollupPublishMs == 0 || (millis() - lastRollupPublishMs >= ROLLUP_PUBLISH_INTERVAL_MS)) {
      unsigned long t0 = millis();
      vTaskDelay(pdMS_TO_TICKS(50));
      bool rOk = publishClimateRollupToFirebase(epoch);
      vTaskDelay(pdMS_TO_TICKS(50));
      bool hOk = publishHourly48hToFirebase(epoch);
      unsigned long dt = millis() - t0;
      if (rOk || hOk) {
        vTaskDelay(pdMS_TO_TICKS(50));
        publishPerfStatsToFirebase(epoch, 20, (dt > 20 ? dt - 20 : 0), dt);
      }
    }
  }

  if (litForThisCycle && ledAvailableForStatus()) digitalWrite(LED_PIN, LOW);
  return true;
}

// ---------------- DS1307 real-time clock ----------------
// Battery-backed hardware clock over I2C (pins above). Its whole job: make
// correct wall-clock time available immediately at boot, before WiFi/NTP
// have had any chance to run -- see its use in setup() below, right where
// the old code could only ever wait on NTP. NTP still runs as before (see
// configTime() further down) and periodically re-stamps the RTC with the
// corrected time via syncTimeSources() below, so the RTC's own (much less
// accurate) crystal doesn't drift unchecked between reboots.
//
// This talks to the DS1307 directly over I2C rather than pulling in a
// library for it -- the register map is small, stable, and well documented,
// and it keeps this sketch dependency-free the same way the WiFi network
// list and Ledger event log parse their own simple formats above rather
// than reaching for a JSON library.
const uint8_t DS1307_I2C_ADDR = 0x68;
bool rtcPresent = false;
String rtcDiag = "not probed";

uint8_t bcdToDec(uint8_t bcd) { return ((bcd >> 4) * 10) + (bcd & 0x0F); }
uint8_t decToBcd(uint8_t dec) { return ((dec / 10) << 4) | (dec % 10); }

// Standard I2C bus recovery (UM10204): tears down Wire, clocks up to 16 open-drain
// pulses on SCL if a slave (e.g. DS1307 across a soft reboot) is holding SDA LOW,
// then issues an explicit STOP condition before re-initializing Wire.
static void i2cRecoverBus(int& sdaIdleOut, int& sclIdleOut) {
  Wire.end();
  pinMode(RTC_SDA_PIN, INPUT_PULLUP);
  pinMode(RTC_SCL_PIN, INPUT_PULLUP);
  delayMicroseconds(20);

  if (digitalRead(RTC_SDA_PIN) == LOW) {
    pinMode(RTC_SCL_PIN, OUTPUT_OPEN_DRAIN);
    for (int i = 0; i < 16; i++) {
      digitalWrite(RTC_SCL_PIN, LOW);
      delayMicroseconds(10);
      digitalWrite(RTC_SCL_PIN, HIGH);
      delayMicroseconds(10);
      if (digitalRead(RTC_SDA_PIN) == HIGH) break;
    }
    pinMode(RTC_SDA_PIN, OUTPUT_OPEN_DRAIN);
    digitalWrite(RTC_SDA_PIN, LOW);
    delayMicroseconds(10);
    digitalWrite(RTC_SCL_PIN, HIGH);
    delayMicroseconds(10);
    digitalWrite(RTC_SDA_PIN, HIGH);
    delayMicroseconds(10);
  }

  pinMode(RTC_SDA_PIN, INPUT_PULLUP);
  pinMode(RTC_SCL_PIN, INPUT_PULLUP);
  delay(5);
  sdaIdleOut = digitalRead(RTC_SDA_PIN);
  sclIdleOut = digitalRead(RTC_SCL_PIN);
}

// Minimal open-drain bit-bang I2C driver (~25 kHz) for DS1307 fallback when ESP32
// Arduino Core 3.x hardware Wire returns err 4 despite valid ACK (bbAck=1).
bool rtcUseBitBang = false;

static inline void bbDelay() { delayMicroseconds(20); }
static inline void bbSdaHigh() { pinMode(RTC_SDA_PIN, INPUT_PULLUP); }
static inline void bbSdaLow()  { digitalWrite(RTC_SDA_PIN, LOW); pinMode(RTC_SDA_PIN, OUTPUT); digitalWrite(RTC_SDA_PIN, LOW); }
static inline void bbSclHigh() { pinMode(RTC_SCL_PIN, INPUT_PULLUP); }
static inline void bbSclLow()  { digitalWrite(RTC_SCL_PIN, LOW); pinMode(RTC_SCL_PIN, OUTPUT); digitalWrite(RTC_SCL_PIN, LOW); }

static void bbInitPins() {
  Wire.end();
  // Fully detach ESP32 I2C peripheral matrix from GPIO 21/22 before software bit-bang
  gpio_reset_pin((gpio_num_t)RTC_SDA_PIN);
  gpio_reset_pin((gpio_num_t)RTC_SCL_PIN);
  bbSdaHigh();
  bbSclHigh();
  bbDelay();
}
static void bbStart() {
  bbSdaHigh();
  bbSclHigh(); bbDelay();
  bbSdaLow();  bbDelay();
  bbSclLow();  bbDelay();
}
static void bbStop() {
  bbSdaLow();  bbDelay();
  bbSclHigh(); bbDelay();
  bbSdaHigh(); bbDelay();
}
static bool bbWriteByte(uint8_t b) {
  for (int i = 7; i >= 0; i--) {
    if (b & (1 << i)) bbSdaHigh(); else bbSdaLow();
    bbDelay();
    bbSclHigh(); bbDelay();
    bbSclLow();  bbDelay();
  }
  bbSdaHigh(); // release SDA for slave ACK
  bbDelay();
  bbSclHigh(); bbDelay();
  bool ack = (digitalRead(RTC_SDA_PIN) == LOW);
  bbSclLow();  bbDelay();
  return ack;
}
static uint8_t bbReadByte(bool sendAck) {
  uint8_t b = 0;
  bbSdaHigh(); // release SDA so slave drives data
  for (int i = 7; i >= 0; i--) {
    bbDelay();
    bbSclHigh(); bbDelay();
    if (digitalRead(RTC_SDA_PIN) == HIGH) b |= (1 << i);
    bbSclLow();
  }
  if (sendAck) bbSdaLow(); else bbSdaHigh();
  bbDelay();
  bbSclHigh(); bbDelay();
  bbSclLow();  bbDelay();
  bbSdaHigh();
  return b;
}
static bool i2cBitBangProbe(uint8_t addr7) {
  bbInitPins();
  bbStart();
  bool ack = bbWriteByte((uint8_t)(addr7 << 1));
  bbStop();
  return ack;
}
static bool bbReadRegs7(uint8_t out[7], const char** failStepOut = nullptr) {
  bbInitPins();
  bbStart();
  if (!bbWriteByte((uint8_t)(DS1307_I2C_ADDR << 1))) { bbStop(); if (failStepOut) *failStepOut = "addrW-NACK"; return false; }
  if (!bbWriteByte(0x00)) { bbStop(); if (failStepOut) *failStepOut = "reg00-NACK"; return false; }
  bbStop();
  delayMicroseconds(50);
  bbStart();
  if (!bbWriteByte((uint8_t)((DS1307_I2C_ADDR << 1) | 1))) { bbStop(); if (failStepOut) *failStepOut = "addrR-NACK"; return false; }
  for (int i = 0; i < 7; i++) out[i] = bbReadByte(i < 6);
  bbStop();
  // Sanity: if all 7 bytes are 0x00, SDA was stuck LOW or chip is uninitialized/not driving
  bool allZero = true;
  for (int i = 0; i < 7; i++) { if (out[i] != 0) { allZero = false; break; } }
  if (allZero) { if (failStepOut) *failStepOut = "all-0x00"; return false; }
  if (failStepOut) *failStepOut = "OK";
  return true;
}
static bool bbWriteRegs7(const uint8_t in[7]) {
  bbInitPins();
  bbStart();
  if (!bbWriteByte((uint8_t)(DS1307_I2C_ADDR << 1))) { bbStop(); return false; }
  if (!bbWriteByte(0x00)) { bbStop(); return false; }
  for (int i = 0; i < 7; i++) {
    if (!bbWriteByte(in[i])) { bbStop(); return false; }
  }
  bbStop();
  return true;
}

static bool rtcReadRegs7Locked(uint8_t out[7]) {
  if (rtcUseBitBang) return bbReadRegs7(out);
  Wire.beginTransmission(DS1307_I2C_ADDR);
  Wire.write((uint8_t)0x00);
  if (Wire.endTransmission(true) == 0 && Wire.requestFrom((uint8_t)DS1307_I2C_ADDR, (uint8_t)7) == 7) {
    for (int i = 0; i < 7; i++) out[i] = Wire.read();
    return true;
  }
  if (bbReadRegs7(out)) {
    rtcUseBitBang = true;
    return true;
  }
  return false;
}

static bool rtcWriteRegs7Locked(const uint8_t in[7]) {
  if (rtcUseBitBang) return bbWriteRegs7(in);
  Wire.beginTransmission(DS1307_I2C_ADDR);
  Wire.write((uint8_t)0x00);
  for (int i = 0; i < 7; i++) Wire.write(in[i]);
  if (Wire.endTransmission(true) == 0) return true;
  if (bbWriteRegs7(in)) {
    rtcUseBitBang = true;
    return true;
  }
  return false;
}

// Bus-recovery + Wire.begin() with 100/50/20 kHz tiers + automatic software bit-bang
// I2C fallback when hardware Wire returns err 4 on DS1307 modules.
bool rtcBegin() {
  if (i2cMutex != NULL && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;

  int sdaIdle = 1, sclIdle = 1;
  uint8_t err = 4;
  uint32_t okFreq = 0;
  rtcUseBitBang = false;
  const uint32_t freqs[3] = { 100000UL, 50000UL, 20000UL };

  Wire.end();
  gpio_reset_pin((gpio_num_t)RTC_SDA_PIN);
  gpio_reset_pin((gpio_num_t)RTC_SCL_PIN);
  pinMode(RTC_SDA_PIN, INPUT);
  pinMode(RTC_SCL_PIN, INPUT);
  delayMicroseconds(50);
  int extSda = digitalRead(RTC_SDA_PIN);
  int extScl = digitalRead(RTC_SCL_PIN);

  for (int f = 0; f < 3; f++) {
    i2cRecoverBus(sdaIdle, sclIdle);
    Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN, freqs[f]);
    Wire.setTimeOut(80);
    delay(60);

    for (int attempt = 0; attempt < 3; attempt++) {
      Wire.beginTransmission(DS1307_I2C_ADDR);
      Wire.write((uint8_t)0x00);
      err = Wire.endTransmission(true);
      if (err == 0) { okFreq = freqs[f]; break; }
      delay(30);
    }
    if (err == 0) break;
  }

  bool ok = (err == 0);
  if (ok) {
    rtcDiag = "hw-i2c OK @ " + String(okFreq / 1000UL) + "kHz";
  } else {
    const char* bbStep = "unknown";
    uint8_t regs[7] = {0};
    i2cRecoverBus(sdaIdle, sclIdle);
    delay(150);
    for (int r = 0; r < 3; r++) {
      if (bbReadRegs7(regs, &bbStep)) { ok = true; break; }
      delay(60);
    }
    if (ok) {
      rtcUseBitBang = true;
      rtcDiag = "auto-fixed via sw-i2c (after hw 100/50/20k err " + String(err) + ")";
    } else {
      String found = "";
      Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN, 50000UL);
      Wire.setTimeOut(50);
      if (sdaIdle == HIGH && sclIdle == HIGH && err != 5) {
        for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
          Wire.beginTransmission(addr);
          if (Wire.endTransmission(true) == 0) {
            if (found.length() > 0) found += ",";
            found += "0x";
            if (addr < 16) found += "0";
            found += String(addr, HEX);
          }
        }
      }
      bool bbAck = i2cBitBangProbe(DS1307_I2C_ADDR);
      if (bbAck) {
        delay(30);
        if (bbReadRegs7(regs, &bbStep)) {
          rtcUseBitBang = true;
          ok = true;
          rtcDiag = "auto-fixed via sw-i2c after bus-wake (hw err " + String(err) + ")";
        }
      }
      if (!ok) {
        Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN, 100000UL);
        Wire.setTimeOut(50);
        rtcDiag = "tried bus-reset + hw 100/50/20k (err " + String(err) + ") + sw-i2c (" + String(bbStep) +
                  ", extPU=" + String(extSda) + "/" + String(extScl) + " bbAck=" + String(bbAck ? 1 : 0) +
                  "); bus: " + (found.length() ? found : "empty");
      }
    }
  }
  if (i2cMutex != NULL) xSemaphoreGive(i2cMutex);
  if (!ok && !rtcFaultActive) {
    rtcFaultActive = true;
    rtcFaultStartMs = millis();
    logHwEvent("rtc", "down", rtcDiag);
  } else if (ok && rtcFaultActive) {
    unsigned long dtS = (millis() - rtcFaultStartMs) / 1000UL;
    rtcFaultActive = false;
    logHwEvent("rtc", "up", rtcDiag, dtS);
  }
  return ok;
}

bool rtcHasValidTime() {
  if (i2cMutex != NULL && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  bool valid = false;
  uint8_t regs[7] = {0};
  if (rtcReadRegs7Locked(regs)) {
    uint8_t rawSec   = regs[0];
    uint8_t rawMin   = regs[1];
    uint8_t rawHour  = regs[2];
    uint8_t rawDate  = regs[4];
    uint8_t rawMonth = regs[5];
    uint8_t rawYear  = regs[6];
    bool oscRunning  = (rawSec & 0x80) == 0;
    int sec          = bcdToDec(rawSec & 0x7F);
    int minute       = bcdToDec(rawMin & 0x7F);
    int hour         = (rawHour & 0x40)
      ? ((bcdToDec(rawHour & 0x1F) % 12) + ((rawHour & 0x20) ? 12 : 0))
      : bcdToDec(rawHour & 0x3F);
    int year2000     = 2000 + bcdToDec(rawYear);
    int month        = bcdToDec(rawMonth & 0x1F);
    int day          = bcdToDec(rawDate & 0x3F);
    valid = oscRunning && (year2000 >= 2021 && year2000 <= 2099) &&
            (month >= 1 && month <= 12) && (day >= 1 && day <= 31) &&
            (hour >= 0 && hour <= 23) && (minute >= 0 && minute <= 59) && (sec >= 0 && sec <= 59);
    char rawHex[24];
    snprintf(rawHex, sizeof(rawHex), "%02X%02X%02X%02X%02X%02X%02X",
             regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6]);
    rtcDiag = String(year2000) + "-" + String(month) + "-" + String(day) +
              (oscRunning ? "" : " (CH halted)") +
              (rtcUseBitBang ? " [sw-i2c]" : "") +
              (valid ? "" : (" raw=" + String(rawHex)));
  } else {
    rtcDiag = "read failed (" + String(rtcUseBitBang ? "sw-i2c" : "hw-i2c") + ")";
  }
  if (i2cMutex != NULL) xSemaphoreGive(i2cMutex);
  return valid;
}

static time_t utcCivilToEpoch(int y, int m, int d, int hh, int mm, int ss) {
  y -= (m <= 2);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
  return (time_t)(days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + ss);
}

time_t rtcGetEpoch() {
  if (i2cMutex != NULL && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) != pdTRUE) return 0;
  time_t result = 0;
  uint8_t regs[7] = {0};
  if (rtcReadRegs7Locked(regs)) {
    int sec   = bcdToDec(regs[0] & 0x7F);
    int min   = bcdToDec(regs[1] & 0x7F);
    int hour  = (regs[2] & 0x40)
      ? ((bcdToDec(regs[2] & 0x1F) % 12) + ((regs[2] & 0x20) ? 12 : 0))
      : bcdToDec(regs[2] & 0x3F);
    int day   = bcdToDec(regs[4] & 0x3F);
    int month = bcdToDec(regs[5] & 0x1F);
    int year  = 2000 + bcdToDec(regs[6]);
    if (year >= 2021 && year <= 2099 && month >= 1 && month <= 12 &&
        day >= 1 && day <= 31 && hour >= 0 && hour <= 23 &&
        min >= 0 && min <= 59 && sec >= 0 && sec <= 59) {
      result = utcCivilToEpoch(year, month, day, hour, min, sec);
    }
  }
  if (i2cMutex != NULL) xSemaphoreGive(i2cMutex);
  return result;
}

bool rtcSetEpoch(time_t epoch) {
  struct tm t;
  gmtime_r(&epoch, &t);

  uint8_t regs[7];
  regs[0] = (uint8_t)(decToBcd(t.tm_sec) & 0x7F);  // clear CH bit so oscillator runs
  regs[1] = decToBcd(t.tm_min);
  regs[2] = (uint8_t)(decToBcd(t.tm_hour) & 0x3F); // 24-hour mode
  regs[3] = decToBcd(t.tm_wday == 0 ? 7 : t.tm_wday);
  regs[4] = decToBcd(t.tm_mday);
  regs[5] = decToBcd(t.tm_mon + 1);
  regs[6] = decToBcd(t.tm_year - 100);

  if (i2cMutex != NULL && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  bool ok = rtcWriteRegs7Locked(regs);
  if (i2cMutex != NULL) xSemaphoreGive(i2cMutex);
  return ok;
}

// ---------------- Session control (button + LED + event log) ----------------
// Persists to SESSION_LOG_FILE on LittleFS as it happens, so a reboot mid-
// session can restore the LED to the right state by reading just the LAST
// line -- no separate "current state" flag needed -- and so a WiFi outage
// never loses an event, just delays its upload. No duration math happens on
// this device: every event (START/PAUSE/RESUME/STOP) is stored with only a
// subject and a raw epoch timestamp. Ledger's own Worker merges arrays by
// "id", and the app side is expected to turn this sequence into a real
// studyLogs entry (subtracting any paused spans) -- not built yet.
//
// SESSION_LOG_FILE is the one thing in this file touched from two different
// tasks: handleSession() below writes to it from the main loop (core 1) and
// ledgerUploadTask() reads/clears it from the background task (core 0).
// eventLogMutex serializes that. pending.txt/pending.tmp (the sensor queue)
// used to be touched from loop() too but now live exclusively on
// sensorUploadTask (core 0) -- see the comment above that task -- so they
// don't need a mutex of their own.

// SessionState / sessionState itself now live up near the LED section (see
// ledAvailableForStatus() there) -- everything below still uses them exactly
// as before, just declared earlier in the file now.

unsigned long lastButtonPress      = 0;
volatile bool timeSynced           = false;
bool          holdingForPowerSave  = false;
unsigned long longPressStart       = 0;

bool sessionButtonPressed() {
  static bool lastState = HIGH;
  bool current = digitalRead(BUTTON_PIN);
  bool edge = false;
  if (lastState == HIGH && current == LOW) {
    unsigned long now = millis();
    if (now - lastButtonPress > DEBOUNCE_MS) {
      edge = true;
      lastButtonPress = now;
    }
  }
  lastState = current;
  return edge;
}

unsigned long lastRtcCalibrationMillis = 0;
const unsigned long RTC_RECALIBRATE_INTERVAL_MS = 6UL * 60 * 60 * 1000; // check for RTC drift at most this often
const long RTC_DRIFT_TOLERANCE_SEC = 2; // don't bother rewriting the RTC for anything this small

// Keeps the two time sources -- the DS1307 (if present) and NTP -- pointed
// at each other. Unlike the old checkTimeSynced() this replaces, it does
// NOT require WiFi to become synced in the first place: with an RTC on
// board that's already been set, timeSynced is already true from setup(),
// WiFi or not (see setup() below). This only handles the other direction --
// once NTP successfully resolves (system clock crosses MIN_VALID_EPOCH),
// mark synced if that hadn't happened yet (the no-RTC/not-yet-set fallback,
// same as the old behavior), and periodically check the RTC's own reading
// against the system clock, rewriting it only if they've actually drifted
// apart -- so its own much-less-accurate crystal doesn't drift unchecked
// between reboots, without hammering it over I2C when nothing's changed.
void syncTimeSources() {
  if (WiFi.status() != WL_CONNECTED) return;
  time_t now = time(nullptr);
  if ((unsigned long)now < MIN_VALID_EPOCH) return; // NTP hasn't resolved yet

  if (!timeSynced) {
    timeSynced = true; // no RTC, or an unset one -- NTP is this boot's first valid time
    Serial.println("Time synced via NTP -- system clock synced.");
  }

  if (!rtcPresent) return;

  // If RTC is currently valid, only re-check every 6 hours. If it is still
  // unset/invalid, retry every cycle (30s) until calibration actually succeeds.
  ntpSyncedThisBoot = true;
  bool firstCheckThisBoot = (lastRtcCalibrationMillis == 0);
  unsigned long interval = rtcTimeValid ? RTC_RECALIBRATE_INTERVAL_MS : 30000UL;
  if (!firstCheckThisBoot && millis() - lastRtcCalibrationMillis < interval) return;

  bool rtcWasValid = rtcHasValidTime();
  rtcTimeValid = rtcWasValid;
  time_t rtcNow = rtcWasValid ? rtcGetEpoch() : 0;
  long driftSec = (long)now - (long)rtcNow;
  if (!rtcWasValid || driftSec < -RTC_DRIFT_TOLERANCE_SEC || driftSec > RTC_DRIFT_TOLERANCE_SEC) {
    if (rtcSetEpoch(now)) {
      // Read back to verify the write actually stuck (catches 3.3V-powered DS1307 lockouts).
      rtcTimeValid = rtcHasValidTime();
      lastRtcCalibrationMillis = millis();
      if (!rtcTimeValid) rtcDiag += " | NTP write failed";
      Serial.println(rtcTimeValid
        ? ("RTC calibrated from NTP (was off by " + String(driftSec) + "s).")
        : "RTC write ACKed but read-back still invalid -- check DS1307 crystal/battery.");
    } else {
      lastRtcCalibrationMillis = millis(); // retry in 30s since rtcTimeValid is false
      Serial.println("RTC calibration write failed -- will retry in 30s.");
    }
  } else {
    lastRtcCalibrationMillis = millis();
  }
}

unsigned long lastRtcRetryMillis = 0;
const unsigned long RTC_RETRY_INTERVAL_MS = 30UL * 1000; // how often to retry a failed boot-time RTC read

// Covers what setup()'s one-shot rtcBegin() can't: an RTC that's actually
// present and correctly battery-backed, but whose very first I2C probe at
// boot happened to fail -- a real, intermittently-seen "No RTC found" here,
// not a one-off. Without this, that single bad read leaves rtcPresent/
// timeSynced false for the rest of the boot with no way to recover --
// fatal in particular for a WiFi-off power-saving session, which skips NTP
// entirely (see setup()), making the RTC the ONLY time source available.
// Cheap to retry: pure I2C, no WiFi involved, so it runs the same whether
// WiFi is on, off, or mid-power-saving.
void retryRtcIfNeeded() {
  if (rtcPresent) return; // already detected on I2C -- syncTimeSources() handles calibration
  unsigned long nowMs = millis();
  if (nowMs - lastRtcRetryMillis < RTC_RETRY_INTERVAL_MS) return;
  lastRtcRetryMillis = nowMs;

  rtcPresent = rtcBegin();
  if (!rtcPresent) return; // still nothing there -- try again next interval

  rtcTimeValid = rtcHasValidTime();
  if (!rtcTimeValid) {
    Serial.println("RTC found on retry (" + rtcDiag + "), waiting on NTP calibration.");
    return;
  }

  if (!timeSynced) {
    time_t rtcEpoch = rtcGetEpoch();
    struct timeval tv = { .tv_sec = rtcEpoch, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    timeSynced = true;
    Serial.println("RTC found on retry (" + String((unsigned long)rtcEpoch) + ") -- system clock synced.");
  } else {
    Serial.println("RTC found on retry (" + rtcDiag + ").");
  }
}

// ---------------- Admin username/password storage (NVS) ----------------
// Same "roomlogger" Preferences namespace as the sync code above -- lets the
// dashboard login be changed from a phone (see the /credentials routes in
// setup()) without reflashing.

// A tab or newline in the username/password would corrupt other things that
// assume clean single-line values (e.g. Serial logging); a blank one would
// mean a page nobody can log into. Otherwise deliberately permissive --
// unlike WiFi passwords, there's no WPA2-style length rule to enforce here.
bool isValidOtaUsername(const String& user) {
  if (user.length() < 1 || user.length() > 64) return false;
  for (unsigned int i = 0; i < user.length(); i++) {
    if (user[i] == '\t' || user[i] == '\n' || user[i] == '\r') return false;
  }
  return true;
}
bool isValidOtaPassword(const String& pass) {
  if (pass.length() < 8 || pass.length() > 64) return false;
  for (unsigned int i = 0; i < pass.length(); i++) {
    if (pass[i] == '\t' || pass[i] == '\n' || pass[i] == '\r') return false;
  }
  return true;
}

void loadOtaCredentials() {
  // syncCodePrefs is already begin()'d by loadSyncCode(), which setup()
  // always calls first -- reused here rather than opening a second
  // Preferences handle on the same namespace.
  String savedUser = syncCodePrefs.getString("ota_user", "");
  String savedPass = syncCodePrefs.getString("ota_pass", "");
  if (savedUser.length() > 0 && savedPass.length() > 0) {
    currentOtaUser = savedUser;
    currentOtaPass = savedPass;
    Serial.println("Dashboard login loaded from saved settings.");
  } else {
    Serial.println("Dashboard login: using the defaults from secrets.h.");
  }
}

bool saveOtaCredentials(const String& newUser, const String& newPass) {
  if (!isValidOtaUsername(newUser) || !isValidOtaPassword(newPass)) return false;
  currentOtaUser = newUser;
  currentOtaPass = newPass;
  syncCodePrefs.putString("ota_user", currentOtaUser);
  syncCodePrefs.putString("ota_pass", currentOtaPass);
  return true;
}

// ---------------- Open-network-fallback toggle storage (NVS) ----------------
// Same "roomlogger" Preferences namespace as everything else here -- lets
// the /wifi page's "Connect to free WiFi" switch survive a restart instead
// of resetting to the compile-time default every boot.
void loadOpenNetworkSetting() {
  // syncCodePrefs is already begin()'d by loadSyncCode(), which setup()
  // always calls first -- reused here rather than opening a second
  // Preferences handle on the same namespace.
  allowOpenNetworkFallback = syncCodePrefs.getBool("open_fallback", true);
  chaosAutoEnabled = syncCodePrefs.getBool("chaos_auto", false);
  Serial.println(String("Open-network fallback: ") + (allowOpenNetworkFallback ? "ON" : "OFF") +
                 (syncCodePrefs.isKey("open_fallback") ? " (saved setting)." : " (default)."));
}

void saveOpenNetworkSetting(bool enabled) {
  allowOpenNetworkFallback = enabled;
  syncCodePrefs.putBool("open_fallback", allowOpenNetworkFallback);
}

void loadPreferredWifi() {
  String saved = syncCodePrefs.getString("pref_ssid", "");
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    preferredWifiSsid = saved;
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }
  if (saved.length() > 0) {
    Serial.println("Preferred WiFi: " + saved);
  }
}

bool savePreferredWifi(const String& ssid) {
  if (ssid.length() > 0 && !isValidSsid(ssid)) return false;
  if (wifiNetworksMutex != NULL && xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return false;
  }
  bool exists = (ssid.length() == 0);
  if (!exists) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (wifiNetworks[i].ssid == ssid) { exists = true; break; }
    }
  }
  if (exists) {
    preferredWifiSsid = ssid;
  }
  if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  if (!exists) return false;
  syncCodePrefs.putString("pref_ssid", ssid);
  return true;
}

void loadOtaBinUrl() {
  currentOtaBinUrl = syncCodePrefs.getString("ota_bin_url", "");
}

void saveOtaBinUrl(const String& url) {
  if (settingsMutex == NULL || xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    currentOtaBinUrl = url;
    syncCodePrefs.putString("ota_bin_url", url);
    if (settingsMutex != NULL) xSemaphoreGive(settingsMutex);
  }
}

void otaStreamLog(const String& msg, bool streamToHttp) {
  Serial.println(msg);
  if (streamToHttp) {
    server.sendContent(msg + "\n");
  }
}

// Downloads a compiled .bin from an https:// URL, flashes via Update.h, blinks
// the blue LED every 200ms, and optionally streams live status lines to Core 1 HTTP.
bool performOtaFromUrl(const String& url, String& errOut, bool streamToHttp) {
  ScopedCpuBoost otaFullBoost;
  if (!url.startsWith("https://") || url.length() > 256 || url.indexOf(' ') >= 0) {
    errOut = "URL must start with https:// and contain no spaces.";
    otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    errOut = "WiFi is not connected.";
    otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
    return false;
  }

  // Pre-OTA safety: sync all queued offline readings & climate rollups to Firebase,
  // then clean temporary LittleFS queue files before allocating OTA TLS buffers.
  otaInProgress = true;
  otaStreamLog("[OTA] Syncing local LittleFS readings & rollups to cloud...", streamToHttp);
  for (int pass = 0; pass < 5 && fsReady && LittleFS.exists(QUEUE_FILE); pass++) {
    drainQueue(50);
    yield();
  }
  {
    time_t nowSec = time(nullptr);
    unsigned long ep = ((unsigned long)nowSec >= MIN_VALID_EPOCH) ? (unsigned long)nowSec : 0;
    ScopedCpuBoost otaCpuBoost;
    if (hwEventsDirty) syncHwEventsToFirebase();
      if (lossLedgerDirty) syncLossLedgerToFirebase();
    if (ep > 0) {
      if (unindexedDirty) uploadUnindexedSessionsToFirebase(ep);
      if (isfinite(lastTemp) && isfinite(lastHum)) publishAnalyticsToFirebase(lastTemp, lastHum, ep);
      bool rOk = publishClimateRollupToFirebase(ep);
      bool hOk = publishHourly48hToFirebase(ep);
      if (fsReady && (rOk || hOk)) {
        if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
          if (LittleFS.exists(QUEUE_TMP_FILE)) LittleFS.remove(QUEUE_TMP_FILE);
          if (LittleFS.exists("/unindexed.tmp")) LittleFS.remove("/unindexed.tmp");
          if (fsMutex != NULL) xSemaphoreGive(fsMutex);
        }
        otaStreamLog("[OTA] Cloud sync complete & temp storage cleaned.", streamToHttp);
      }
    }
  }

  otaStreamLog("[OTA] Waiting for TLS lock...", streamToHttp);
  if (tlsMutex != NULL && xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
    otaInProgress = false;
    errOut = "Device busy with another HTTPS request -- try again.";
    otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
    return false;
  }
  fbSseClose(); // maximize contiguous heap for OTA TLS download

  otaInProgress = true;
  otaLedState = true;
  otaLedLastToggleMs = millis();
  digitalWrite(LED_PIN, HIGH);

  bool ok = false;
  {
    WiFiClientSecure client;
    configureSecureClient(client);
    client.setTimeout(30);
    HTTPClient http;
    http.setConnectTimeout(15000);
    http.setTimeout(30000);
    http.useHTTP10(true); // disable chunked transfer framing so raw stream bytes match binary image
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

    otaStreamLog("[OTA] Connecting to firmware server...", streamToHttp);
    if (!http.begin(client, url)) {
      errOut = "Could not initialize HTTPS connection.";
      otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
    } else {
      int httpCode = http.GET();
      if (httpCode != HTTP_CODE_OK) {
        errOut = "Download failed (HTTP " + String(httpCode) + ").";
        otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
      } else {
        int contentLength = http.getSize();
        size_t updateSize = (contentLength > 0) ? (size_t)contentLength : UPDATE_SIZE_UNKNOWN;
        if (contentLength > 0) {
          otaStreamLog("[OTA] Connected (HTTP 200) -- firmware size: " + String(contentLength / 1024.0, 1) + " KB", streamToHttp);
        } else {
          otaStreamLog("[OTA] Connected (HTTP 200) -- HTTP/1.0 stream", streamToHttp);
        }
        otaStreamLog("[OTA] Preparing OTA flash partition...", streamToHttp);
        if (!Update.begin(updateSize)) {
          errOut = "Not enough OTA space: " + String(Update.errorString());
          otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
        } else {
          otaStreamLog("[OTA] Downloading & flashing (blue LED blinking every 200ms)...", streamToHttp);
          WiFiClient* stream = http.getStreamPtr();
          uint8_t buf[1024];
          size_t written = 0;
          int lastPctLogged = -10;
          unsigned long lastProgressMs = millis();
          unsigned long lastDataMs = millis();
          bool writeErr = false;

          while ((http.connected() || stream->available() > 0) && (contentLength < 0 || (int)written < contentLength)) {
            serviceOtaLed();
            size_t avail = stream->available();
            if (avail > 0) {
              size_t toRead = avail > sizeof(buf) ? sizeof(buf) : avail;
              int n = stream->readBytes(buf, toRead);
              if (n > 0) {
                lastDataMs = millis();
                if (Update.write(buf, (size_t)n) != (size_t)n) {
                  writeErr = true;
                  break;
                }
                written += (size_t)n;
                if (contentLength > 0) {
                  int pct = (int)((written * 100UL) / (size_t)contentLength);
                  if (pct >= lastPctLogged + 10 || pct == 100) {
                    lastPctLogged = pct;
                    lastProgressMs = millis();
                    otaStreamLog("[OTA] Flashing... " + String(pct) + "% (" +
                                 String(written / 1024) + " / " + String(contentLength / 1024) + " KB)", streamToHttp);
                  }
                } else if (millis() - lastProgressMs >= 2000) {
                  lastProgressMs = millis();
                  otaStreamLog("[OTA] Flashing... " + String(written / 1024) + " KB written", streamToHttp);
                }
              }
            } else {
              if (millis() - lastDataMs > 15000) break;
              delay(5);
            }
          }

          if (writeErr) {
            Update.abort();
            errOut = "Flash write error: " + String(Update.errorString());
            otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
          } else if (written == 0 || (contentLength > 0 && (int)written != contentLength)) {
            Update.abort();
            errOut = "Incomplete download (" + String(written) + "/" + String(contentLength) + " bytes).";
            otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
          } else {
            otaStreamLog("[OTA] Verifying written image & switching boot partition...", streamToHttp);
            if (!Update.end(true)) {
              errOut = "Flash verification failed: " + String(Update.errorString());
              otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
            } else if (!Update.isFinished()) {
              errOut = "Update did not finish cleanly.";
              otaStreamLog("[OTA] FAILED: " + errOut, streamToHttp);
            } else {
              otaStreamLog("[OTA] DONE! " + String(written / 1024.0, 1) + " KB flashed & verified. Holding blue LED solid for 5s, then rebooting...", streamToHttp);
              ok = true;
            }
          }
        }
      }
      http.end();
    }
  }
  if (!ok) {
    digitalWrite(LED_PIN, LOW);
    otaInProgress = false;
  }
  if (tlsMutex != NULL) xSemaphoreGive(tlsMutex);
  return ok;
}

// ---------------- Firebase host/auth storage (NVS) ----------------
// Same "roomlogger" Preferences namespace again -- lets the Firebase target
// be changed from a phone (see the /firebase routes in setup()) without
// reflashing. Nothing here needs a restart to take effect: both
// publishStatusToFirebase() and putReading() read currentFirebaseHost/
// currentFirebaseAuth fresh on every call.

// Goes straight after "https://" into a URL with no separate encoding step
// (same reasoning as isValidSyncCode() above), so this is what keeps a
// saved host from ever breaking that URL. Deliberately doesn't try to be a
// full hostname validator -- just rules out characters that would corrupt
// the request (whitespace, slashes, quotes) or obviously aren't part of a
// bare "host[:port]" (no scheme, no path).
bool isValidFirebaseHost(const String& host) {
  if (host.length() < 1 || host.length() > 128) return false;
  if (host.indexOf("://") >= 0 || host.indexOf('/') >= 0) return false;
  for (unsigned int i = 0; i < host.length(); i++) {
    char c = host[i];
    bool ok = isAlphaNumeric(c) || c == '.' || c == '-' || c == ':';
    if (!ok) return false;
  }
  return true;
}

// Empty is allowed on purpose -- that's how "no auth, open database rules"
// is represented, same meaning FIREBASE_AUTH_DEFAULT="" already has in
// secrets.h. Otherwise just rules out characters that would corrupt the URL
// query string it gets appended to.
bool isValidFirebaseAuth(const String& auth) {
  if (auth.length() == 0) return true;
  if (auth.length() > 256) return false;
  for (unsigned int i = 0; i < auth.length(); i++) {
    char c = auth[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/' || c == '?' || c == '&') return false;
  }
  return true;
}

// Same masking approach as maskSyncCode()/maskWifiPassword() above, for the
// same reason -- this page has no HTTPS on this device.
String maskFirebaseAuth(const String& auth) {
  if (auth.length() == 0) return "(none -- open rules)";
  String masked = auth.substring(0, auth.length() < 2 ? auth.length() : 2);
  while (masked.length() < auth.length()) masked += '*';
  return masked;
}

void loadFirebaseSettings() {
  // syncCodePrefs is already begin()'d by loadSyncCode() -- reused here
  // rather than opening a second Preferences handle on the same namespace.
  String savedHost = syncCodePrefs.getString("fb_host", "");
  // getString()'s own default only covers a totally missing key -- an
  // explicitly-saved empty auth token (the open-rules case) is a real,
  // intentional value and has to be told apart from "never saved", or a
  // saved blank would wrongly fall back to the secrets.h default forever.
  String savedAuth = syncCodePrefs.getString("fb_auth", FIREBASE_AUTH_DEFAULT);

  if (savedHost.length() > 0) {
    if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      currentFirebaseHost = savedHost;
      currentFirebaseAuth = savedAuth;
      xSemaphoreGive(settingsMutex);
    }
    Serial.println("Firebase host/auth loaded from saved settings.");
  } else {
    Serial.println("Firebase host/auth: using the defaults from secrets.h.");
  }
}

bool saveFirebaseSettings(const String& newHost, const String& newAuth) {
  if (!isValidFirebaseHost(newHost) || !isValidFirebaseAuth(newAuth)) return false;
  if (xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
  currentFirebaseHost = newHost;
  currentFirebaseAuth = newAuth;
  xSemaphoreGive(settingsMutex);
  syncCodePrefs.putString("fb_host", newHost);
  syncCodePrefs.putString("fb_auth", newAuth);
  return true;
}

// ---------------- WiFi network list storage (LittleFS) ----------------
// Lets networks be added/removed/edited from a phone (see the /wifi routes
// in setup()) without reflashing. Stored as one line per network in its own
// file, tab-separated -- same idea as the ledger event log further up, and
// kept out of NVS/Preferences because it's a variable-length list rather
// than a handful of fixed scalar settings.
//
// Line format: ssid \t password \t staticIP \t gateway \t subnet \t dns
// IPs are stored as dotted strings; "0.0.0.0" means "not set" (DHCP), same
// meaning it already has in the WifiCred struct in secrets.h.
//
// Passwords land here in plain text, same as they already sit in plain text
// in the compiled firmware today (secrets.h) -- this isn't a new exposure,
// just the same trust level in a different place.

// 802.11 caps an SSID at 32 bytes. A tab/newline would corrupt the storage
// file's line format, so those are rejected regardless of length.
bool isValidSsid(const String& ssid) {
  if (ssid.length() < 1 || ssid.length() > 32) return false;
  for (unsigned int i = 0; i < ssid.length(); i++) {
    char c = ssid[i];
    if (c == '\t' || c == '\n' || c == '\r') return false;
  }
  return true;
}

// Empty is allowed on purpose -- that's how an open (unsecured) network is
// represented, both here and to WiFiMulti::addAP(). Otherwise WPA2's own
// 8-63 character rule, since anything outside that range can never actually
// associate.
bool isValidWifiPassword(const String& pass) {
  if (pass.length() == 0) return true;
  if (pass.length() < 8 || pass.length() > 63) return false;
  for (unsigned int i = 0; i < pass.length(); i++) {
    char c = pass[i];
    if (c == '\t' || c == '\n' || c == '\r') return false;
  }
  return true;
}

// Parses "a.b.c.d" into an IPAddress. Returns false (leaving out unchanged)
// for a blank string or anything that isn't 4 valid octets -- callers treat
// "blank" and "invalid" the same way (DHCP), but keep the distinction
// available since a genuinely malformed value is worth rejecting outright
// in the form handler rather than silently falling back to DHCP.
bool parseIPv4(const String& s, IPAddress& out) {
  if (s.length() == 0) { out = IPAddress(0, 0, 0, 0); return true; }
  int parts[4];
  int idx = 0, start = 0;
  for (int i = 0; i <= (int)s.length(); i++) {
    if (i == (int)s.length() || s[i] == '.') {
      if (idx >= 4) return false;
      String part = s.substring(start, i);
      if (part.length() == 0 || part.length() > 3) return false;
      for (unsigned int j = 0; j < part.length(); j++) {
        if (!isDigit(part[j])) return false;
      }
      int val = part.toInt();
      if (val < 0 || val > 255) return false;
      parts[idx++] = val;
      start = i + 1;
    }
  }
  if (idx != 4) return false;
  out = IPAddress(parts[0], parts[1], parts[2], parts[3]);
  return true;
}

// Shows enough of the password to recognize it without putting the whole
// thing on screen -- same reasoning as maskSyncCode() above.
String maskWifiPassword(const String& pass) {
  if (pass.length() == 0) return "(open network)";
  String masked = pass.substring(0, pass.length() < 2 ? pass.length() : 2);
  while (masked.length() < pass.length()) masked += '*';
  return masked;
}

// SSIDs (and, in the masked form, passwords) come from whatever someone
// typed into the /wifi form and get echoed back into HTML on every later
// GET -- without escaping, a name like `<script>` would be stored fine but
// then execute in the browser of anyone who opens the page.
String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length());
  for (unsigned int i = 0; i < s.length(); i++) {
    switch (s[i]) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;";  break;
      default:   out += s[i];
    }
  }
  return out;
}

// Same idea as htmlEscape() above, but for embedding a String inside a JSON
// string value -- used by buildWifiStatusJson() below, since an SSID is
// whatever the network broadcasts and could in principle contain a quote or
// backslash.
String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (unsigned int i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b";  break;
      case '\f': out += "\\f";  break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (c < 0x20) {
          char esc[7];
          snprintf(esc, sizeof(esc), "\\u%04x", c);
          out += esc;
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

// Backs the /wifi/status endpoint the "Connected to..." box on the /wifi
// page polls. isSaved tells the two ways a live connection can exist apart:
// true means it's one of the entries in wifiNetworks (added via the "Add a
// network" form above), false means the connection is currently on
// something NOT in that list -- which, since normal WiFiMulti connections
// only ever come from that list, can only mean connectToAnyOpenNetwork()'s
// fallback is what's actually holding the connection right now.
String buildWifiStatusJson() {
  bool connected = WiFi.status() == WL_CONNECTED;
  String ssid = connected ? WiFi.SSID() : "";

  bool isSaved = false;
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (wifiNetworks[i].ssid == ssid) { isSaved = true; break; }
    }
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }

  String json = "{\"connected\":" + String(connected ? "true" : "false") +
                ",\"ssid\":\"" + jsonEscape(ssid) + "\"" +
                ",\"ip\":\"" + (connected ? WiFi.localIP().toString() : String("")) + "\"" +
                ",\"rssi\":" + String(connected ? WiFi.RSSI() : 0) +
                ",\"isSaved\":" + (isSaved ? "true" : "false") +
                ",\"openFallbackEnabled\":" + (allowOpenNetworkFallback ? "true" : "false") + "}";
  return json;
}

// Backs the /health page's three status rows (Cloud/RTC/DHT22). Everything
// read here is a plain bool/unsigned long/float -- safe from this core-1
// HTTP handler without a lock, per each variable's own declaration comment.
// "Attempted"/"everRead" being false means genuinely "no data yet this
// boot" (0 is the sentinel), told apart from a real 0-seconds-ago result.
String buildHealthStatusJson() {
  bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  unsigned long now = millis();

  bool fbAttempted = (lastFirebaseAttemptMillis != 0);
  bool dhtEverRead = (lastGoodDhtReadMillis != 0);

  // Scales with whatever read interval is CURRENTLY in effect (Normal or a
  // power-saving preset) rather than a fixed number -- a fixed threshold
  // would false-positive "stale" under any preset with a longer-than-usual
  // read interval.
  bool dhtStale = dhtEverRead &&
                  ((now - lastGoodDhtReadMillis) > (effectiveReadUploadIntervalMs() * 5 / 2));

  String json = "{";
  json += "\"wifiConnected\":" + String(wifiConnected ? "true" : "false") + ",";

  json += "\"firebase\":{\"attempted\":" + String(fbAttempted ? "true" : "false") +
          ",\"ok\":" + String(lastFirebaseUploadOk ? "true" : "false") +
          ",\"secondsAgo\":" + (fbAttempted ? String((now - lastFirebaseAttemptMillis) / 1000) : String("null")) +
          "},";

  String diagCopy;
  if (i2cMutex == NULL || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    diagCopy = rtcDiag;
    if (i2cMutex != NULL) xSemaphoreGive(i2cMutex);
  }
  json += "\"rtc\":{\"present\":" + String(rtcPresent ? "true" : "false") +
          ",\"timeValid\":" + String(rtcTimeValid ? "true" : "false") +
          ",\"diag\":\"" + jsonEscape(diagCopy) + "\"},";

  json += "\"dht\":{\"everRead\":" + String(dhtEverRead ? "true" : "false") +
          ",\"secondsAgo\":" + (dhtEverRead ? String((now - lastGoodDhtReadMillis) / 1000) : String("null")) +
          ",\"stale\":" + String(dhtStale ? "true" : "false") +
          ",\"temp\":" + (isnan(lastTemp) ? String("null") : String(lastTemp, 1)) +
          ",\"hum\":" + (isnan(lastHum) ? String("null") : String(lastHum, 0)) +
          "},";

  int cpuMhz = (int)getCpuFrequencyMhz();
  json += "\"power\":{\"mode\":\"" + String(powerModeName(powerMode)) + "\"" +
          ",\"cpuMhz\":" + String(cpuMhz) +
          ",\"readIntervalMs\":" + String(effectiveReadUploadIntervalMs()) +
          ",\"brownoutSurvival\":" + String(brownoutSurvivalMode ? "true" : "false") +
          ",\"consecBrownouts\":" + String(consecBrownouts) +
          "},";
  unsigned long otaSlotKb = (unsigned long)(ESP.getFreeSketchSpace() / 1024UL);
  unsigned long sketchKb  = (unsigned long)(ESP.getSketchSize() / 1024UL);
  json += "\"ota\":{\"slotKb\":" + String(otaSlotKb) +
          ",\"sketchKb\":" + String(sketchKb) +
          "}";
  json += "}";
  return json;
}


// Builds the <li> rows for the /wifi page: one per configured network, each
// with a Remove button carrying that network's index -- except when it's
// the last remaining network, since removeWifiNetworkByIndex() won't allow
// that removal anyway (see its comment).
String buildWifiRowsHtml() {
  String html;
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      const WifiEntry& e = wifiNetworks[i];
      String ipMode = (e.staticIP == IPAddress(0, 0, 0, 0))
        ? "DHCP" : ("Static " + e.staticIP.toString());

      html += "<li class='wifi-row'>";
      html += "<div class='wifi-name'>" + htmlEscape(e.ssid) + (e.ssid == preferredWifiSsid ? " <span class='saved-tag'>(preferred)</span>" : "") + "</div>";
      html += "<div class='wifi-meta'>" + htmlEscape(maskWifiPassword(e.password)) + " &middot; " + ipMode + "</div>";
      if (wifiNetworks.size() > 1) {
        html += "<button type='button' class='remove-btn' data-index='" + String(i) + "' data-ssid='" +
                htmlEscape(e.ssid) + "'>Remove</button>";
      }
      html += "</li>";
    }
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }
  if (html.length() == 0) html = "<li class='wifi-row'>No networks configured.</li>";
  return html;
}

// Turns one network back into its storage line. A helper so
// saveWifiNetworksToDisk() and the seeding path in loadWifiNetworksFromDisk()
// (which writes the very first file) can't drift apart from each other.
String buildPreferredWifiOptionsHtml() {
  String html;
  if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    html += "<option value=''" + String(preferredWifiSsid.length() == 0 ? " selected" : "") + ">None (disabled)</option>";
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      const String& s = wifiNetworks[i].ssid;
      html += "<option value='" + htmlEscape(s) + "'" + (s == preferredWifiSsid ? " selected" : "") + ">" + htmlEscape(s) + "</option>";
    }
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  }
  return html;
}

String wifiEntryToLine(const WifiEntry& e) {
  return e.ssid + '\t' + e.password + '\t' +
         e.staticIP.toString() + '\t' + e.gateway.toString() + '\t' +
         e.subnet.toString() + '\t' + e.dns.toString();
}

// Parses one storage line back into a WifiEntry. Returns false (line
// dropped) for anything that doesn't have all 6 fields -- e.g. a line torn
// by a power cut mid-write, though the atomic tmp+rename in
// saveWifiNetworksToDisk() should make that rare.
bool parseWifiLine(const String& line, WifiEntry& out) {
  int tabs[5];
  int from = 0;
  for (int i = 0; i < 5; i++) {
    int t = line.indexOf('\t', from);
    if (t < 0) return false;
    tabs[i] = t;
    from = t + 1;
  }
  out.ssid     = line.substring(0, tabs[0]);
  out.password = line.substring(tabs[0] + 1, tabs[1]);
  bool ok = true;
  ok &= parseIPv4(line.substring(tabs[1] + 1, tabs[2]), out.staticIP);
  ok &= parseIPv4(line.substring(tabs[2] + 1, tabs[3]), out.gateway);
  ok &= parseIPv4(line.substring(tabs[3] + 1, tabs[4]), out.subnet);
  ok &= parseIPv4(line.substring(tabs[4] + 1), out.dns);
  return ok && out.ssid.length() > 0;
}

// Atomic write, same tmp-file-then-rename pattern used for the reading
// backlog above -- avoids a power cut mid-write leaving a half-written file
// that then fails to parse on next boot.
bool saveWifiNetworksToDisk() {
  if (!fsReady) return false;
  if (fsMutex != NULL && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return false;

  bool ok = false;
  File tmp = LittleFS.open(WIFI_CONFIG_TMP_FILE, "w");
  if (!tmp) {
    Serial.println("Could not open scratch file for saving WiFi networks");
  } else {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      tmp.println(wifiEntryToLine(wifiNetworks[i]));
    }
    tmp.close();
    if (!LittleFS.rename(WIFI_CONFIG_TMP_FILE, WIFI_CONFIG_FILE)) {
      Serial.println("Could not save WiFi network list");
    } else {
      ok = true;
    }
  }
  if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  return ok;
}

// Populates wifiNetworks from LittleFS. On a genuinely fresh device (or
// after the saved file is cleared), seeds it from the WIFI_NETWORKS array in
// secrets.h instead, then immediately writes that out as the starting
// LittleFS file -- mirroring how loadSyncCode() falls back to
// LEDGER_SYNC_CODE_DEFAULT.
void loadWifiNetworksFromDisk() {
  wifiNetworks.clear();

  if (fsReady && LittleFS.exists(WIFI_CONFIG_FILE)) {
    File f = LittleFS.open(WIFI_CONFIG_FILE, "r");
    if (f) {
      while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) continue;
        WifiEntry e;
        if (parseWifiLine(line, e)) wifiNetworks.push_back(e);
      }
      f.close();
    }
  }

  if (wifiNetworks.size() > 0) {
    Serial.println("WiFi network list loaded from saved settings (" + String(wifiNetworks.size()) + ").");
    return;
  }

  Serial.println("WiFi network list: seeding from secrets.h.");
  for (int i = 0; i < WIFI_SEED_NETWORK_COUNT; i++) {
    WifiEntry e;
    e.ssid     = WIFI_NETWORKS[i].ssid;
    e.password = WIFI_NETWORKS[i].password;
    e.staticIP = WIFI_NETWORKS[i].staticIP;
    e.gateway  = WIFI_NETWORKS[i].gateway;
    e.subnet   = WIFI_NETWORKS[i].subnet;
    e.dns      = WIFI_NETWORKS[i].dns;
    wifiNetworks.push_back(e);
  }
  saveWifiNetworksToDisk();
}

WifiSaveResult addOrUpdateWifiNetwork(const String& ssid, const String& password,
                                       const String& ipStr, const String& gwStr,
                                       const String& snStr, const String& dnsStr) {
  if (!isValidSsid(ssid) || !isValidWifiPassword(password)) return WIFI_SAVE_INVALID;

  WifiEntry e;
  e.ssid = ssid;
  e.password = password;

  // Static IP is all-or-nothing across ip/gateway/subnet -- a partial set
  // can't be applied by WiFi.config() later, so it's rejected here rather
  // than silently falling back to DHCP with two of the three fields lost.
  bool anyIpField = ipStr.length() > 0 || gwStr.length() > 0 || snStr.length() > 0;
  bool allIpFields = ipStr.length() > 0 && gwStr.length() > 0 && snStr.length() > 0;
  if (anyIpField && !allIpFields) return WIFI_SAVE_INVALID;

  if (!parseIPv4(ipStr, e.staticIP) || !parseIPv4(gwStr, e.gateway) ||
      !parseIPv4(snStr, e.subnet) || !parseIPv4(dnsStr, e.dns)) {
    return WIFI_SAVE_INVALID;
  }

  if (wifiNetworksMutex != NULL && xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return WIFI_SAVE_INVALID;
  }

  for (size_t i = 0; i < wifiNetworks.size(); i++) {
    if (wifiNetworks[i].ssid != ssid) continue;
    WifiEntry previous = wifiNetworks[i];
    wifiNetworks[i] = e;
    bool saved = saveWifiNetworksToDisk();
    if (!saved) wifiNetworks[i] = previous;
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
    return saved ? WIFI_SAVE_UPDATED : WIFI_SAVE_INVALID;
  }

  if ((int)wifiNetworks.size() >= MAX_WIFI_NETWORKS) {
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
    return WIFI_SAVE_LIMIT_REACHED;
  }

  wifiNetworks.push_back(e);
  if (!saveWifiNetworksToDisk()) {
    wifiNetworks.pop_back();
    if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
    return WIFI_SAVE_INVALID;
  }
  if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  // Safe to do live: addAP() only ever appends to WiFiMulti's own list, and
  // this SSID wasn't in it before. Still needs the lock -- wifiMaintenanceTask
  // (core 0) could be mid a multi-second reconnect/open-network-scan cycle
  // at this exact moment, which is why this waits longer than the
  // button-reachable WiFi.mode() calls in enterPowerSaving()/
  // exitPowerSaving() do: this is an infrequent, deliberate admin action
  // (not something that needs to stay button-snappy), so it's fine to wait
  // out a in-progress reconnect rather than give up quickly.
  if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {
    wifiMulti.addAP(e.ssid.c_str(), e.password.c_str());
    xSemaphoreGive(wifiMutex);
  } else {
    // Already safely saved to disk above either way -- this only means the
    // live add didn't happen THIS boot. connectWiFi() re-registers every
    // saved network with WiFiMulti on the next boot regardless, so nothing
    // is lost, it just won't be tried until then.
    Serial.println("Could not add '" + ssid + "' to WiFiMulti live (busy reconnecting) -- "
                    "saved to disk; it'll be tried starting next reboot.");
  }
  return WIFI_SAVE_ADDED;
}

// Removing always needs a restart to fully take effect (see the enum
// comment above), so this only updates storage -- the /wifi/remove handler
// is the one that decides to reboot. Refuses to remove the last remaining
// network so the device is never left with nothing to connect to.
bool removeWifiNetworkByIndex(int index, String& outRemovedSsid) {
  if (wifiNetworksMutex != NULL && xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return false;
  }
  bool ok = false;
  if (index >= 0 && index < (int)wifiNetworks.size() && wifiNetworks.size() > 1) {
    WifiEntry removed = wifiNetworks[index];
    wifiNetworks.erase(wifiNetworks.begin() + index);
    if (saveWifiNetworksToDisk()) {
      ok = true;
      outRemovedSsid = removed.ssid;
      if (removed.ssid == preferredWifiSsid) {
        preferredWifiSsid = "";
        syncCodePrefs.putString("pref_ssid", "");
      }
    } else {
      wifiNetworks.insert(wifiNetworks.begin() + index, removed);
    }
  }
  if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
  return ok;
}

// =================================================================
// ---------------- Power-saving modes (Normal / Low / Medium / High) ----------------
// =================================================================

const char* powerModeName(PowerMode mode) {
  switch (mode) {
    case POWER_LOW:    return "low";
    case POWER_MEDIUM: return "medium";
    case POWER_HIGH:   return "high";
    default:           return "normal";
  }
}

const char* powerModeLabel(PowerMode mode) {
  switch (mode) {
    case POWER_LOW:    return "Low Power Saving";
    case POWER_MEDIUM: return "Medium Power Saving";
    case POWER_HIGH:   return "High Power Saving";
    default:           return "Normal (Off)";
  }
}

unsigned long effectiveReadUploadIntervalMs() {
  switch (powerMode) {
    case POWER_LOW:    return 120000UL; // 2 min
    case POWER_MEDIUM: return 300000UL; // 5 min
    case POWER_HIGH:   return 600000UL; // 10 min (queued locally while WiFi sleeps)
    default:           return READ_UPLOAD_INTERVAL_MS; // 60 s
  }
}

unsigned long effectiveWifiCheckIntervalMs() {
  switch (powerMode) {
    case POWER_LOW:    return 30000UL;  // 30 s
    case POWER_MEDIUM: return 60000UL;  // 60 s
    case POWER_HIGH:   return 10000UL;  // fast connect during the 60 s wake window
    default:           return WIFI_CHECK_INTERVAL_MS; // 10 s
  }
}

unsigned long effectiveDrainIntervalMs() {
  switch (powerMode) {
    case POWER_LOW:    return 10000UL;  // 10 s
    case POWER_MEDIUM: return 30000UL;  // 30 s
    case POWER_HIGH:   return 3000UL;   // drain rapidly during the 60 s wake window
    default:           return DRAIN_INTERVAL_MS; // 3 s
  }
}

bool uploadsAllowedNow() {
  return (powerMode != POWER_HIGH) || highPowerWifiAwake;
}

bool wifiCheckAllowedNow() {
  return (powerMode != POWER_HIGH) || highPowerWifiAwake;
}

void savePowerMode() {
  syncCodePrefs.putInt("power_mode", (int)powerMode);
}

void loadPowerMode() {
  int saved = syncCodePrefs.getInt("power_mode", (int)POWER_NORMAL);
  if (saved < (int)POWER_NORMAL || saved > (int)POWER_HIGH) saved = (int)POWER_NORMAL;
  powerMode = (PowerMode)saved;
  Serial.println("Power mode loaded: " + String(powerModeLabel(powerMode)));
}

// Applies hardware WiFi modem sleep + TX power settings for the current mode.
// Caller must hold wifiMutex (or be inside setup() before tasks start).
void applyWifiRadioProfileLocked(PowerMode mode) {
  if (consecBrownouts >= 1 || brownoutSurvivalMode) {
    esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    WiFi.setTxPower(WIFI_POWER_5dBm);
    return;
  }
  switch (mode) {
    case POWER_NORMAL:
      // Permanently capped from 19.5dBm -> 11dBm + MIN_MODEM to eliminate 350-400mA brownout spikes
      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
      WiFi.setTxPower(WIFI_POWER_11dBm);
      break;
    case POWER_LOW:
      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
      WiFi.setTxPower(WIFI_POWER_8_5dBm);
      break;
    case POWER_MEDIUM:
    case POWER_HIGH:
      esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
      WiFi.setTxPower(WIFI_POWER_7dBm);
      break;
  }
}

void applyPowerMode(PowerMode newMode, bool publishStatus) {
  serviceTelemetryTick(); // bill elapsed seconds to prevMode before switching
  PowerMode prevMode = powerMode;
  powerMode = newMode;
  savePowerMode();

  // Bluetooth is unused -- ensure it stays off to save power.
  btStop();

  if (newMode != POWER_NORMAL) {
    digitalWrite(LED_PIN, LOW);
  }

  if (newMode == POWER_HIGH) {
    setCpuFrequencyMhz(POWER_SAVING_CPU_MHZ);
    // Let wifiMaintenanceTask (Core 0) publish status.json and cut WiFi cleanly
    // so Core 1's HTTP handler never stalls for a blocking HTTPS request.
    if (publishStatus) statusPublishRequested = true;
    highPowerPendingSleep = true;
    Serial.println("Power mode -> High Power Saving (80 MHz, WiFi sleeping for 30m after status publish).");
    return;
  }

  // Normal / Low / Medium: WiFi stays on with mode-appropriate modem sleep & TX power.
  highPowerPendingSleep = false;
  bool brownoutCapped = (consecBrownouts >= 1 || brownoutSurvivalMode);
  setCpuFrequencyMhz((newMode == POWER_NORMAL && !brownoutCapped) ? NORMAL_CPU_MHZ : POWER_SAVING_CPU_MHZ);
  highPowerWifiAwake = true;

  if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
    if (prevMode == POWER_HIGH) {
      WiFi.mode(WIFI_STA);
      lastConnectedSSID = "";
      if (!espNowHubReady) initEspNowHub();
    }
    applyWifiRadioProfileLocked(newMode);
    xSemaphoreGive(wifiMutex);
  } else if (prevMode == POWER_HIGH) {
    forceWifiSetupReset = true;
  }

  if (publishStatus) statusPublishRequested = true;
  Serial.println("Power mode -> " + String(powerModeLabel(newMode)));
}

String buildPowerSavingContentHtml() {
  String html;
  html += "<p><b>Current mode:</b> " + String(powerModeLabel(powerMode)) + "</p>";
  html += "<form id='modeForm'>";

  struct ModeInfo { PowerMode m; const char* val; const char* title; const char* desc; };
  const ModeInfo modes[4] = {
    { POWER_NORMAL, "normal", "Normal (Off)",
      "160 MHz CPU, WiFi modem sleep OFF, 15 dBm TX power, 60 s reads, status LED on. Fastest web UI." },
    { POWER_LOW, "low", "Low Power Saving",
      "80 MHz CPU, WiFi min modem sleep, 15 dBm TX power, Bluetooth off, 2 min reads, LED off. Website stays fast and always reachable." },
    { POWER_MEDIUM, "medium", "Medium Power Saving",
      "80 MHz CPU, WiFi max modem sleep, 11 dBm TX power, Bluetooth off, 5 min reads, LED off. Lower idle draw; website stays reachable with slightly higher latency." },
    { POWER_HIGH, "high", "High Power Saving",
      "80 MHz CPU, Bluetooth off, 10 min reads queued to flash, LED off. WiFi turns OFF for 30 min then wakes for a 60 s sync &amp; web-UI window. Single-click the board BOOT button anytime to return to Normal immediately." }
  };

  for (int i = 0; i < 4; i++) {
    bool active = (powerMode == modes[i].m);
    html += "<label class='mode-card" + String(active ? " active" : "") + "'>";
    html += "<input type='radio' name='mode' value='" + String(modes[i].val) + "'" + (active ? " checked" : "") + "> ";
    html += "<span class='mode-title'>" + String(modes[i].title) + "</span>";
    html += "<div class='mode-meta'>" + String(modes[i].desc) + "</div>";
    html += "</label>";
  }

  html += "<input type='submit' value='Apply power mode'>";
  html += "</form>";
  return html;
}

// Runs forever on core 0. handleReadingCycle()
// and drainQueue() both make blocking HTTPClient calls (a stalled Firebase
// PUT can hang for the full HTTP timeout) and used to run inside loop() on
// core 1 -- the same core that debounces the button. A press-and-release
// landing entirely inside one of those calls was invisible to the edge
// detector, not delayed, just silently dropped. Moving them here mirrors
// why Ledger sync was already pulled off core 1. pending.txt/pending.tmp are
// now touched exclusively from this task (loop() no longer calls either
// function), so -- unlike SESSION_LOG_FILE -- no mutex is needed for them.
bool isIndexedQueueEmpty() {
  if (!fsReady) return true;
  bool empty = true;
  if (fsMutex == NULL || xSemaphoreTake(fsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (LittleFS.exists(QUEUE_FILE)) {
      File qf = LittleFS.open(QUEUE_FILE, "r");
      if (qf) {
        empty = (qf.size() == 0);
        qf.close();
      }
    }
    if (fsMutex != NULL) xSemaphoreGive(fsMutex);
  }
  return empty;
}

void sensorUploadTask(void* param) {
  bool firstReadDone                  = false;
  unsigned long lastReadUploadLocal   = 0;
  unsigned long lastDrainAttemptLocal = 0;

  vTaskDelay(pdMS_TO_TICKS(2000)); // let DHT22 stabilize after boot

  for (;;) {
    if (otaInProgress) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    unsigned long now = millis();

    unsigned long readInterval = firstReadDone ? effectiveReadUploadIntervalMs() : 10000UL;
    if (lastReadUploadLocal == 0 || (now - lastReadUploadLocal >= readInterval)) {
      lastReadUploadLocal = now;
      if (handleReadingCycle()) {
        firstReadDone = true;
      }
    }

    if (!otaInProgress && (now - lastDrainAttemptLocal >= effectiveDrainIntervalMs())) {
      lastDrainAttemptLocal = now;
      if (uploadsAllowedNow() && WiFi.status() == WL_CONNECTED) {
        drainQueue(DRAIN_BATCH_SIZE);
        if (cmdPollPriority) vTaskDelay(pdMS_TO_TICKS(350));
        if (hwEventsDirty && !cmdPollPriority) syncHwEventsToFirebase();
        if (cmdPollPriority) vTaskDelay(pdMS_TO_TICKS(350));
        if (lossLedgerDirty && !cmdPollPriority) syncLossLedgerToFirebase();
        if (cmdPollPriority) vTaskDelay(pdMS_TO_TICKS(350));
        // Wait until /pending.txt (real indexed readings) is 100% drained before uploading /unindexed,
        // so the dashboard solver always has complete backward & forward anchors before placing chunks.
        if (unindexedDirty && !cmdPollPriority && isIndexedQueueEmpty()) {
          time_t epNow = time(nullptr);
          if ((unsigned long)epNow >= MIN_VALID_EPOCH) uploadUnindexedSessionsToFirebase((unsigned long)epNow);
        } else if (!unindexedDirty && isChaosAutoEligible()) {
          time_t epNow = time(nullptr);
          if ((unsigned long)epNow >= MIN_VALID_EPOCH) runEspChaosTest((unsigned long)epNow, true);
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// Runs forever on core 0, alongside ledgerUploadTask/sensorUploadTask. This
// USED TO be the tail end of loop() (core 1) -- but wifiMulti.run() and
// connectToAnyOpenNetwork() can each block for several seconds (scanning,
// connecting, or just waiting out WiFiMulti's own internal timeout), and
// loop() is also where the button gets debounced (handleSession()) and HTTP
// gets served (server.handleClient()). A press-and-release landing entirely
// inside one of those calls was invisible to the edge detector, not
// delayed, just silently dropped -- the exact failure mode already fixed
// once for sensor/ledger uploads (see sensorUploadTask's comment); it just
// never got applied to WiFi's own reconnect logic until now.
//
// wifiMutex guards this task's connect attempts against the other places
// that mutate live WiFi state from core 1 (addOrUpdateWifiNetwork()'s live
// wifiMulti.addAP(), and the WiFi.mode() flip in enterPowerSaving()/
// exitPowerSaving()) -- see wifiMutex's own comment up top for the full
// reasoning. Read-only status calls (WiFi.status()/SSID()/localIP()/RSSI(),
// used all over this file to build pages/JSON) stay lock-free -- safe from
// any core without one.
void wifiMaintenanceTask(void* param) {
  unsigned long lastCheckLocal = 0;
  // Two separate, complementary fixes for status.json getting stuck showing
  // a stale SSID/IP after the device actually changed networks -- see each
  // one at its own site below for the full reasoning:
  //
  // 1. The zombie-connection watchdog (right before wifiMulti.run() below)
  //    catches the actual root cause found in practice: WiFi.status() can
  //    keep reporting WL_CONNECTED to an AP that's already gone, so
  //    onNetworkConnected() never even sees a change to react to.
  //
  // 2. lastStatusPublishMs / STATUS_REPUBLISH_INTERVAL_MS below is a
  //    general safety net for a DIFFERENT failure: publishStatusToFirebase()
  //    itself has no retry (see its own comment) -- it's a single blocking
  //    HTTPS PUT, on purpose, so a bad connection can't stall this task's
  //    next check for multiple retries' worth of timeouts -- so if the
  //    one-shot call on a genuine SSID change fails for some transient
  //    reason (a fresh hotspot's DNS/routing not being ready for a second
  //    or two, say), this periodic republish catches it within
  //    STATUS_REPUBLISH_INTERVAL_MS instead of leaving it stuck until the
  //    next actual SSID change.
  //
  // Neither one makes the other redundant: (1) fixes the case where the
  // driver itself never notices anything changed; (2) fixes the case where
  // it does notice, but the one attempt that follows doesn't stick.
  unsigned long lastStatusPublishMs = 0;
  unsigned long lastZombieReconnectMs = 0;
  unsigned long lastPreferredScanMs = 0;
  int consecutiveNetFailures = 0;
  int consecutiveDisconnectTries = 0;
  unsigned long lastCmdPollMs = 0;
  unsigned long lastQueueDrainMs = 0;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(100));

    if (otaInProgress) {
      if (fbSseConnected) fbSseClose();
      continue;
    }

    unsigned long now = millis();
    serviceTelemetryTick();

    // Instant Firebase SSE stream on /cmd.json (fast 4s fallback poll with priority yield if SSE is down during uploads)
    serviceFirebaseSse();
    if (!fbSseConnected && WiFi.status() == WL_CONNECTED && (now - lastCmdPollMs >= 4000UL)) {
      lastCmdPollMs = now;
      cmdPollPriority = true;
      pollAndHandleFirebaseCommand();
      cmdPollPriority = false;
    }
    // Periodically drain /cmdQueue.json every 15s with priority yield so queued app commands never starve
    if (WiFi.status() == WL_CONNECTED && (lastQueueDrainMs == 0 || (now - lastQueueDrainMs >= 15000UL))) {
      lastQueueDrainMs = now;
      cmdPollPriority = true;
      drainFirebaseCmdQueue();
      cmdPollPriority = false;
    }

    // Handle async status publish / High Power Saving sleep handoff requested from Core 1.
    if (statusPublishRequested) {
      statusPublishRequested = false;
      if (WiFi.status() == WL_CONNECTED) {
        publishStatusToFirebase();
        lastStatusPublishMs = now;
      }
    }
    if (highPowerPendingSleep && powerMode == POWER_HIGH) {
      fbSseClose();
      highPowerPendingSleep = false;
      highPowerWifiAwake = false;
      highPowerSleepStartMs = now;
      if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
        if (espNowHubReady) { esp_now_deinit(); espNowHubReady = false; }
        WiFi.mode(WIFI_OFF);
        lastConnectedSSID = "";
        lastPublishedIp = "";
        xSemaphoreGive(wifiMutex);
      }
      continue;
    }

    // Clear cautious brownout counter once device survives 90s stably without browning out
    if (!brownoutSurvivalMode && consecBrownouts > 0 && now >= 90000UL) {
      consecBrownouts = 0;
      saveTelemetryToNvs();
      if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        applyWifiRadioProfileLocked(powerMode);
        xSemaphoreGive(wifiMutex);
      }
      setCpuFrequencyMhz((powerMode == POWER_NORMAL) ? 160 : POWER_SAVING_CPU_MHZ);
      Serial.println("[BrownoutShield] 90s stable uptime reached -- cleared brownout caution state.");
    }

    // Brownout-Loop Survival Shield: keep WiFi completely OFF at 80MHz (~30mA) for 10-20 min
    // so sensorUploadTask captures every reading safely to LittleFS, then gently probe WiFi at 5dBm.
    if (brownoutSurvivalMode) {
      unsigned long offlineWindowMs = (consecBrownouts >= 4) ? (20UL * 60UL * 1000UL) : (10UL * 60UL * 1000UL);
      const unsigned long probeWindowMs = 90UL * 1000UL;
      if (!brownoutWifiAwake) {
        if (now - brownoutPhaseStartMs < offlineWindowMs) continue;
        if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          connectWiFi();
          applyWifiRadioProfileLocked(powerMode);
          lastConnectedSSID = "";
          xSemaphoreGive(wifiMutex);
          brownoutWifiAwake = true;
          brownoutPhaseStartMs = now;
          brownoutWifiOnlineMs = 0;
          lastCheckLocal = 0;
          Serial.println("[BrownoutShield] Waking WiFi gently at 5dBm/80MHz for 90s queue flush...");
        }
      } else {
        if (WiFi.status() == WL_CONNECTED) {
          if (brownoutWifiOnlineMs == 0) brownoutWifiOnlineMs = now;
          if (now - brownoutWifiOnlineMs >= 45000UL) {
            // Survived 45s connected at 5dBm without browning out -> power rail has recovered!
            consecBrownouts = 0;
            brownoutSurvivalMode = false;
            brownoutWifiAwake = false;
            saveTelemetryToNvs();
            if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
              applyWifiRadioProfileLocked(powerMode);
              xSemaphoreGive(wifiMutex);
            }
            setCpuFrequencyMhz((powerMode == POWER_NORMAL) ? 160 : POWER_SAVING_CPU_MHZ);
            Serial.println("[BrownoutShield] Power rail stable -- exiting Brownout Survival Mode!");
          }
        } else if (now - brownoutPhaseStartMs >= probeWindowMs) {
          fbSseClose();
          if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (espNowHubReady) { esp_now_deinit(); espNowHubReady = false; }
            WiFi.mode(WIFI_OFF);
            lastConnectedSSID = "";
            xSemaphoreGive(wifiMutex);
          }
          brownoutWifiAwake = false;
          brownoutPhaseStartMs = now;
          Serial.println("[BrownoutShield] Probe window done -- turning WiFi OFF to keep logging offline.");
          continue;
        }
      }
    }

    // High Power Saving duty-cycle: keep WiFi off for HIGH_POWER_SLEEP_MS, then
    // wake for HIGH_POWER_WAKE_WINDOW_MS so queued readings drain and the admin
    // website can be reached before turning WiFi back off.
    if (powerMode == POWER_HIGH) {
      if (!highPowerWifiAwake) {
        if (now - highPowerSleepStartMs < HIGH_POWER_SLEEP_MS) continue;
        if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          WiFi.mode(WIFI_STA);
          applyWifiRadioProfileLocked(POWER_HIGH);
          lastConnectedSSID = "";
          xSemaphoreGive(wifiMutex);
          if (!espNowHubReady) initEspNowHub();
          highPowerWifiAwake = true;
          highPowerWakeStartMs = now;
          lastCheckLocal = 0; // trigger immediate connect attempt
          Serial.println("High Power Saving: waking WiFi for 60s sync & web window.");
        }
      } else if (now - highPowerWakeStartMs >= HIGH_POWER_WAKE_WINDOW_MS) {
        fbSseClose();
        if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          if (espNowHubReady) { esp_now_deinit(); espNowHubReady = false; }
          WiFi.mode(WIFI_OFF);
          lastConnectedSSID = "";
          xSemaphoreGive(wifiMutex);
        }
        highPowerWifiAwake = false;
        highPowerSleepStartMs = now;
        Serial.println("High Power Saving: sync window done -- turning WiFi back off for 30m.");
        continue;
      }
    }
    unsigned long checkInterval = (WiFi.status() == WL_CONNECTED)
      ? effectiveWifiCheckIntervalMs()
      : 4000UL; // retry quickly (every 4s) while disconnected
    if (now - lastCheckLocal < checkInterval) continue;
    lastCheckLocal = now;

    if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1000)) != pdTRUE) continue;

    // Recover from a dropped connection, or a failed connect attempt at
    // boot. wifiMulti.run() handles reconnecting and switching to whichever
    // configured network currently has the best signal -- no manual
    // disconnect/reconnect needed. Only the reconnect ATTEMPT is gated by
    // wifiCheckAllowedNow() (§2.7.3, "OFF means no automatic reconnect") --
    // onNetworkConnected()/syncTimeSources() still run either way, since
    // they're just reflecting whatever the connection already is, not
    // attempting anything themselves.
    //
    // connectToAnyOpenNetwork() only runs when we're still not connected to
    // anything after that -- so a saved network already being connected (or
    // wifiMulti finding one) always wins, and this never interrupts an
    // existing connection just to look for something else.
    if (wifiCheckAllowedNow()) {
      // Zombie-connection watchdog, checked before wifiMulti.run() so a
      // positive hit gets retried in this very same cycle. WiFi.status()
      // == WL_CONNECTED only means the radio associated with an AP at SOME
      // point -- it does not mean that AP is still there. If a hotspot is
      // simply switched off (or swapped for a different one) rather than
      // the board walking out of range, the ESP32 WiFi driver commonly
      // never sees a deauth and just keeps reporting WL_CONNECTED to a
      // network that's actually gone, sometimes indefinitely. wifiMulti.run()
      // is a no-op whenever WiFi.status() already says connected, so a
      // zombie association like this was never retried on its own -- this,
      // not onNetworkConnected() or publishStatusToFirebase(), turned out to
      // be why the dashboard's SSID/IP got stuck on the old hotspot after
      // switching to a new one. (STATUS_REPUBLISH_INTERVAL_MS below checks
      // onNetworkConnected() and is still worth keeping -- it's a real
      // safety net for a publish that fails for some OTHER transient reason
      // -- but on its own it can't fix this specific case: republishing
      // more often doesn't help when WiFi.SSID()/WiFi.localIP() themselves
      // are still reporting the stale network, because the driver never
      // budged from WL_CONNECTED in the first place.)
      //
      // Detected via the existing sensor-upload heartbeat (putReading(),
      // already running every effectiveReadUploadIntervalMs()) instead of
      // adding a separate probe: uploads succeeding regularly is real
      // end-to-end proof the association is alive; three missed intervals
      // in a row while nominally connected isn't something an ordinary
      // transient Firebase/DNS hiccup explains. Explicitly re-checking
      // uploadsAllowedNow() here (independent from the wifiCheckAllowedNow()
      // gate we're already inside) excludes a WiFi-on power-saving session
      // with uploads paused, where lastFirebaseSuccessMillis wouldn't
      // advance for a reason unrelated to connectivity; != 0 excludes a
      // fresh boot that hasn't had a chance to succeed yet. WiFi.disconnect()
      // just drops the stale association -- wifiMulti.run() right below
      // then does a real scan-and-connect, exactly as if the AP had sent a
      // normal deauth to begin with.
      unsigned long zombieWindowMs = effectiveReadUploadIntervalMs() * 3;
      if (uploadsAllowedNow() && WiFi.status() == WL_CONNECTED &&
          lastFirebaseSuccessMillis != 0 &&
          (now - lastFirebaseSuccessMillis) > zombieWindowMs &&
          (lastZombieReconnectMs == 0 || (now - lastZombieReconnectMs) > zombieWindowMs)) {
        Serial.println("WiFi reports connected but uploads have failed for a while -- "
                        "forcing a clean reconnect in case the AP is actually gone.");
        lastZombieReconnectMs = now;
        WiFi.disconnect();
        lastConnectedSSID = "";  // force onNetworkConnected() to redo setup + republish once reconnected
      }

      if (WiFi.status() == WL_CONNECTED) {
        consecutiveDisconnectTries = 0;
      } else {
        // Every 3rd failed attempt, reset the STA driver to clear wedged
        // Android-hotspot / 4-way handshake states on ESP32.
        if (consecutiveDisconnectTries > 0 && (consecutiveDisconnectTries % 3) == 0) {
          Serial.println("Resetting WiFi STA state to clear stale association...");
          WiFi.disconnect(false, false);
          delay(150);
          WiFi.mode(WIFI_STA);
          applyWifiRadioProfileLocked(powerMode);
        }
        wifiMulti.run(6000);
        if (WiFi.status() == WL_CONNECTED) {
          consecutiveDisconnectTries = 0;
        } else {
          consecutiveDisconnectTries++;
          Serial.println("WiFi not connected (attempt " + String(consecutiveDisconnectTries) + ")...");
          // Give saved networks 2 clean tries before falling back to open WiFi
          if (consecutiveDisconnectTries >= 2) {
            if (connectToAnyOpenNetwork()) {
              consecutiveDisconnectTries = 0;
            }
          }
        }
      }

      // Preferred WiFi check: if connected to a different SSID, periodically scan
      // and switch over whenever the preferred saved network comes into range.
      if (WiFi.status() == WL_CONNECTED && (now - lastPreferredScanMs >= PREFERRED_WIFI_SCAN_INTERVAL_MS)) {
        String prefSsid, prefPass;
        bool hasPref = false;
        if (wifiNetworksMutex == NULL || xSemaphoreTake(wifiNetworksMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
          if (preferredWifiSsid.length() > 0 && WiFi.SSID() != preferredWifiSsid) {
            for (size_t i = 0; i < wifiNetworks.size(); i++) {
              if (wifiNetworks[i].ssid == preferredWifiSsid) {
                prefSsid = wifiNetworks[i].ssid;
                prefPass = wifiNetworks[i].password;
                hasPref = true;
                break;
              }
            }
          }
          if (wifiNetworksMutex != NULL) xSemaphoreGive(wifiNetworksMutex);
        }

        if (hasPref) {
          lastPreferredScanMs = now;
          int n = WiFi.scanNetworks();
          bool foundPref = false;
          for (int i = 0; i < n; i++) {
            if (WiFi.SSID(i) == prefSsid && WiFi.RSSI(i) >= PREFERRED_WIFI_MIN_RSSI) {
              foundPref = true;
              break;
            }
          }
          WiFi.scanDelete();

          if (foundPref) {
            Serial.println("Preferred WiFi '" + prefSsid + "' is in range -- switching...");
            WiFi.disconnect();
            delay(100);
            if (prefPass.length() > 0) WiFi.begin(prefSsid.c_str(), prefPass.c_str());
            else WiFi.begin(prefSsid.c_str());
            int tries = 0;
            while (WiFi.status() != WL_CONNECTED && tries < 30) {
              delay(250);
              tries++;
            }
            lastConnectedSSID = ""; // trigger onNetworkConnected() setup + status.json publish
          }
        }
      }
    }
    bool justConnected = onNetworkConnected();
    syncTimeSources();

    xSemaphoreGive(wifiMutex);

    // Deliberately outside the lock above: publishStatusToFirebase() makes a
    // blocking HTTPS PUT that can take seconds under a bad connection, and
    // enterPowerSaving()/exitPowerSaving() (reachable straight from a button
    // press in handleSession(), core 1) need wifiMutex too -- holding it
    // through this call would let a slow/stalled Firebase request stall a
    // button press again, just via this mutex instead of via WiFi itself.
    //
    // justConnected fires the immediate, "be fresh right now" attempt on an
    // actual SSID change. The periodic branch is the safety net described
    // in this function's opening comment -- it deliberately does NOT skip
    // just because justConnected already fired this same iteration (the two
    // are mutually exclusive per iteration below only to avoid firing the
    // blocking PUT twice back-to-back for no reason, not because the
    // periodic one is redundant with it).
    unsigned long heartbeatMs = STATUS_REPUBLISH_INTERVAL_MS;
    if (powerMode == POWER_LOW)    heartbeatMs = 90000UL;
    if (powerMode == POWER_MEDIUM) heartbeatMs = 150000UL;

    if (justConnected) {
      lastZombieReconnectMs = now;
      drainFirebaseCmdQueue();
      lastQueueDrainMs = now;
      if (publishStatusToFirebase()) {
        consecutiveNetFailures = 0;
      } else {
        consecutiveNetFailures++;
      }
      lastStatusPublishMs = now;
    } else if (WiFi.status() == WL_CONNECTED && (now - lastStatusPublishMs >= heartbeatMs)) {
      bool alive = checkInternetReachable() && publishStatusToFirebase();
      lastStatusPublishMs = now;
      if (alive) {
        consecutiveNetFailures = 0;
      } else {
        consecutiveNetFailures++;
        Serial.println("WiFi connected but internet check/heartbeat failed (" + String(consecutiveNetFailures) + "/2).");
        if (consecutiveNetFailures >= 2 && wifiCheckAllowedNow()) {
          Serial.println("No working internet on '" + WiFi.SSID() + "' -- disconnecting to look for a working network.");
          consecutiveNetFailures = 0;
          if (xSemaphoreTake(wifiMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            WiFi.disconnect();
            lastConnectedSSID = "";
            lastPublishedIp = "";
            xSemaphoreGive(wifiMutex);
          }
        }
      }
    }
  }
}

// Physical BOOT button handler:
// - In any power-saving mode (Low/Medium/High): single click returns to Normal immediately.
// - In Normal mode: hold for 1 second to enter High Power Saving.
void handleButton() {
  static unsigned long modeChangeCooldownMs = 0;
  bool rawPress = sessionButtonPressed();
  unsigned long now = millis();

  if (modeChangeCooldownMs != 0 && (now - modeChangeCooldownMs < 500UL)) {
    return;
  }

  if (powerMode != POWER_NORMAL) {
    holdingForPowerSave = false;
    if (rawPress) {
      modeChangeCooldownMs = now;
      applyPowerMode(POWER_NORMAL, true);
    }
    return;
  }

  if (rawPress) {
    holdingForPowerSave = true;
    longPressStart = now;
    return;
  }

  if (holdingForPowerSave) {
    if (digitalRead(BUTTON_PIN) == LOW) {
      if (now - longPressStart >= LONG_PRESS_MS) {
        holdingForPowerSave = false;
        modeChangeCooldownMs = now;
        applyPowerMode(POWER_HIGH, true);
      }
    } else {
      holdingForPowerSave = false;
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  pinMode(DHT_PWR_PIN, OUTPUT);
  digitalWrite(DHT_PWR_PIN, HIGH);
  pinMode(DHTPIN, INPUT);
  delay(150);
  dht.begin();

  btStop(); // Bluetooth is unused -- disable immediately to save power.

  wifiMutex         = xSemaphoreCreateMutex();
  tlsMutex          = xSemaphoreCreateMutex();
  wifiNetworksMutex = xSemaphoreCreateMutex();
  i2cMutex          = xSemaphoreCreateMutex();
  settingsMutex     = xSemaphoreCreateMutex();
  telemMutex        = xSemaphoreCreateMutex();
  fsMutex           = xSemaphoreCreateMutex();

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  analogReadResolution(12);
  analogSetPinAttenuation(BATT_ADC_PIN, ADC_11db);

  // Try the RTC before anything else needs time. If it's present and has
  // been set before (not a brand-new, never-powered module -- see
  // rtcHasValidTime()), the system clock is correct from this line on, and
  // the session button works immediately below, with no WiFi/NTP wait at
  // all. If it's absent or not set yet, this falls through to exactly the
  // old NTP-only behavior -- see syncTimeSources() further down, which also
  // handles writing NTP's corrected time into the RTC once it's available,
  // either to set it for the first time or to correct its drift.
  rtcPresent = rtcBegin();
  rtcTimeValid = rtcPresent && rtcHasValidTime(); // cached for /health -- see its declaration
  if (rtcTimeValid) {
    time_t rtcEpoch = rtcGetEpoch();
    struct timeval tv = { .tv_sec = rtcEpoch, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    timeSynced = true;
    Serial.println("Time set from RTC (" + String((unsigned long)rtcEpoch) + ") -- system clock synced.");
  } else if (rtcPresent) {
    Serial.println("RTC found but not set yet -- waiting on NTP once WiFi connects, then will set it.");
  } else {
    Serial.println("No RTC found -- waiting on NTP once WiFi connects, same as before.");
  }

  // Try a normal mount first -- do NOT auto-format yet. Only safe to format
  // outright if this device has never had a working filesystem before (see
  // fsHasMountedBefore() above); otherwise a failed mount almost certainly
  // means real, saved data is sitting there corrupted, not absent, and
  // formatting would destroy it instead of recovering it.
  loadAndInitTelemetryOnBoot();

  bool fsEverMountedBefore = fsHasMountedBefore();
  fsReady = LittleFS.begin(false);
  if (!fsReady) {
    if (!fsEverMountedBefore) {
      Serial.println("LittleFS: first-time setup, formatting...");
      fsReady = LittleFS.begin(true);
    } else {
      Serial.println("LittleFS: mount FAILED on a device that has mounted before -- "
                      "NOT auto-formatting to avoid wiping saved data. This boot is running on "
                      "in-RAM defaults (see /wifi -- it may be showing secrets.h's networks "
                      "instead of your saved ones). To force a clean reformat once you're sure "
                      "there's nothing worth recovering, POST to /filesystem/format (same login "
                      "as /wifi).");
    }
  }
  if (fsReady && !fsEverMountedBefore) markFsMountedOnce();

  syncCodePrefs.begin("roomlogger", /*readOnly=*/false);
  loadOtaCredentials();       // pulls in any login saved earlier via /credentials, else secrets.h defaults
  loadFirebaseSettings();     // pulls in any host/auth saved earlier via /firebase, else secrets.h defaults
  loadOpenNetworkSetting();   // pulls in the free-WiFi toggle saved earlier via /wifi, else defaults to ON
  loadWifiNetworksFromDisk();
  loadDailyAnalyticsFromDisk();
  loadHourly48hFromDisk();
  initBootIdAndLastEpoch();
  logHwEvent("boot", "up", "ESP32 boot (" + telemLastReset + ")");
  if (!rtcPresent || !rtcTimeValid) {
    logHwEvent("rtc", "down", rtcPresent ? "RTC clock unset at boot" : "No RTC detected at boot");
  }
  loadPreferredWifi();
  loadOtaBinUrl();
  loadPowerMode();            // pulls in Normal / Low / Medium / High power mode

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  if (consecBrownouts >= 1 || brownoutSurvivalMode) {
    setCpuFrequencyMhz(POWER_SAVING_CPU_MHZ); // 80MHz cuts digital draw ~55%
  } else {
    setCpuFrequencyMhz(powerMode == POWER_NORMAL ? 160 : POWER_SAVING_CPU_MHZ);
  }
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");

  if (brownoutSurvivalMode) {
    WiFi.mode(WIFI_OFF);
    brownoutWifiAwake = false;
    brownoutPhaseStartMs = millis();
    Serial.println("[BrownoutShield] Consecutive brownouts (" + String(consecBrownouts) +
                   ") -- skipping WiFi at boot! Recording offline at 80MHz (~30mA).");
  } else {
    Serial.println("Connecting to WiFi (" + String(wifiNetworks.size()) + " network(s) configured, TX capped)...");
    connectWiFi();
    applyWifiRadioProfileLocked(powerMode);

    if (timeSynced) {
      wifiMulti.run(5000);
      Serial.println("RTC already provided the time -- connecting to WiFi in the background.");
    } else {
      // Each wifiMulti.run(6000) already scans and waits up to 6s; 2 tries (~12-15s)
      // is plenty at boot before handing off to wifiMaintenanceTask in the background.
      for (int attempt = 0; attempt < 2 && WiFi.status() != WL_CONNECTED; attempt++) {
        if (wifiMulti.run(6000) == WL_CONNECTED) break;
        delay(300);
        Serial.print(".");
      }
      if (WiFi.status() != WL_CONNECTED) {
        connectToAnyOpenNetwork();
      }
    }

    if (onNetworkConnected()) publishStatusToFirebase();
    syncTimeSources();
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println();
    Serial.println("Connected to: " + WiFi.SSID());
    Serial.print("IP address: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println();
    Serial.println("Not connected yet -- will keep retrying in the background.");
  }

  if (powerMode == POWER_HIGH) {
    // Give a 60 s reachable window on boot before turning WiFi off for 30 min.
    highPowerWifiAwake = true;
    highPowerWakeStartMs = millis();
    Serial.println("High Power Saving active -- WiFi will stay reachable for 60s, then sleep for 30m.");
  }

  server.on("/", HTTP_GET, []() {
    server.send(200, "text/plain",
      "ESP32 Room Logger is running.\n"
      "Manage WiFi networks: /wifi\n"
      "Change Firebase host/auth: /firebase\n"
      "Change dashboard login: /credentials\n"
      "Power saving: /power-saving\n"
      "OTA update: /update\n"
      "Device health: /health\nESP-NOW Hub: /espnow");
  });

  server.on("/health", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html", healthPage);
  });

  server.on("/health/status", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "application/json", buildHealthStatusJson());
  });

  server.on("/wifi", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    String page = String(wifiPage);
    page.replace("%WIFI_ROWS%", buildWifiRowsHtml());
    page.replace("%PREFERRED_OPTIONS%", buildPreferredWifiOptionsHtml());
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html", page);
  });

  server.on("/wifi", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    if (!server.hasArg("ssid")) {
      return server.send(400, "text/plain", "Missing 'ssid' field.");
    }
    String ssid = server.arg("ssid");
    ssid.trim();
    String password = server.hasArg("password") ? server.arg("password") : "";
    String ip      = server.hasArg("ip")      ? server.arg("ip")      : "";
    String gateway = server.hasArg("gateway") ? server.arg("gateway") : "";
    String subnet  = server.hasArg("subnet")  ? server.arg("subnet")  : "";
    String dns     = server.hasArg("dns")     ? server.arg("dns")     : "";
    ip.trim(); gateway.trim(); subnet.trim(); dns.trim();

    WifiSaveResult result = addOrUpdateWifiNetwork(ssid, password, ip, gateway, subnet, dns);

    switch (result) {
      case WIFI_SAVE_INVALID:
        return server.send(400, "text/plain",
          "Invalid entry -- check the SSID (1-32 chars), password (blank or 8-63 chars), "
          "and that IP/Gateway/Subnet are either all filled in or all left blank.");
      case WIFI_SAVE_LIMIT_REACHED:
        return server.send(400, "text/plain",
          "Network list is full (" + String(MAX_WIFI_NETWORKS) + " max) -- remove one first.");
      case WIFI_SAVE_ADDED:
        Serial.println("WiFi network added via /wifi: " + ssid);
        return server.send(200, "text/plain", "Saved '" + ssid + "' -- the device will try it now.");
      case WIFI_SAVE_UPDATED:
        // Unlike a brand-new SSID, WiFiMulti has no way to update an entry
        // it's already holding -- see the WifiSaveResult comment above -- so
        // this one actually needs the restart the response text promises.
        Serial.println("WiFi network updated via /wifi: " + ssid);
        server.sendHeader("Connection", "close");
        server.send(200, "text/plain", "Saved '" + ssid + "' -- device is restarting to apply the change.");
        delay(500);
        ESP.restart();
        return;
    }
  });

  server.on("/wifi/status", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "application/json", buildWifiStatusJson());
  });

  server.on("/wifi/preferred", HTTP_POST, []() {
    if (!requireAdminAuth()) return;
    String ssid = server.hasArg("ssid") ? server.arg("ssid") : "";
    ssid.trim();
    if (!savePreferredWifi(ssid)) {
      return server.send(400, "text/plain", "Invalid SSID -- choose one of your saved networks or None.");
    }
    Serial.println("Preferred WiFi updated via /wifi/preferred: " + (ssid.length() ? ssid : String("(none)")));
    server.send(200, "text/plain", ssid.length()
      ? ("Saved -- board will automatically switch to '" + ssid + "' whenever it is in range.")
      : "Preferred WiFi cleared -- board will stay on whichever saved network it connects to.");
  });

  server.on("/wifi/open-fallback", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    bool enabled = server.hasArg("enabled") && server.arg("enabled") == "1";
    saveOpenNetworkSetting(enabled);

    Serial.println(String("Open-network fallback ") + (enabled ? "enabled" : "disabled") +
                    " via /wifi/open-fallback from " + server.client().remoteIP().toString());
    server.send(200, "text/plain", enabled
      ? "Saved -- if none of your saved networks are in range, the board will now join whichever "
        "open (password-free) network nearby has the strongest signal."
      : "Saved -- if none of your saved networks are in range, the board will now just stay "
        "disconnected instead of joining an open network you don't control.");
  });

  server.on("/wifi/remove", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    if (!server.hasArg("index")) {
      return server.send(400, "text/plain", "Missing 'index' field.");
    }
    int index = server.arg("index").toInt();
    String removedSsid;

    if (!removeWifiNetworkByIndex(index, removedSsid)) {
      return server.send(400, "text/plain",
        "Could not remove that network -- it may already be gone, or it's the only one left.");
    }

    Serial.println("WiFi network removed via /wifi/remove: " + removedSsid);
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", "Removed '" + removedSsid + "' -- device is restarting to apply the change.");

    delay(500);
    ESP.restart();
  });

  server.on("/filesystem/format", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    // Deliberate, explicit escape hatch for the "mount failed, NOT
    // auto-formatting" case in setup() above -- only reachable by someone
    // choosing to hit this on purpose, with the same login as everything
    // else here. Formats, then restarts so every piece of in-RAM state that
    // depends on the filesystem (the WiFi network list, the event/reading
    // queues) gets freshly re-initialized through the normal setup() path,
    // rather than trying to hand-reset all of it here.
    Serial.println("LittleFS: manual reformat requested via /filesystem/format from " +
                    server.client().remoteIP().toString());
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", "Reformatting and restarting...");
    delay(500);
    if (fsMutex != NULL) xSemaphoreTake(fsMutex, pdMS_TO_TICKS(3000));
    LittleFS.end();
    LittleFS.format();
    ESP.restart();
  });

  server.on("/credentials", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html", credentialsPage);
  });

  server.on("/credentials", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    if (!server.hasArg("user") || !server.hasArg("pass")) {
      return server.send(400, "text/plain", "Missing 'user' or 'pass' field.");
    }
    String newUser = server.arg("user");
    newUser.trim();
    String newPass = server.arg("pass");

    if (!saveOtaCredentials(newUser, newPass)) {
      return server.send(400, "text/plain",
        "Invalid login -- username 1-64 chars, password 8-64 chars, no tabs/newlines in either.");
    }

    Serial.println("Dashboard login changed via /credentials from " + server.client().remoteIP().toString());
    server.send(200, "text/plain", "Saved. Use the new username/password next time you log in.");
  });

  server.on("/firebase", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    String page = String(firebasePage);
    page.replace("%FB_HOST%", htmlEscape(currentFirebaseHost));
    page.replace("%MASKED_FB_AUTH%", htmlEscape(maskFirebaseAuth(currentFirebaseAuth)));
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html", page);
  });

  server.on("/firebase", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    if (!server.hasArg("host")) {
      return server.send(400, "text/plain", "Missing 'host' field.");
    }
    String newHost = server.arg("host");
    newHost.trim();
    String authField = server.hasArg("auth") ? server.arg("auth") : "";
    bool clearAuth = server.hasArg("clear_auth") && server.arg("clear_auth") == "1";

    // Three distinct outcomes for the token, matching the form's own
    // options: an explicit new value, an explicit clear, or -- the common
    // case, just changing the host -- left alone entirely.
    String newAuth;
    if (clearAuth) {
      newAuth = "";
    } else if (authField.length() > 0) {
      newAuth = authField;
    } else {
      newAuth = currentFirebaseAuth;
    }

    if (!saveFirebaseSettings(newHost, newAuth)) {
      return server.send(400, "text/plain",
        "Invalid entry -- host must be a bare hostname[:port] (no https://, no path), "
        "auth token up to 256 chars with no spaces/slashes.");
    }

    Serial.println("Firebase settings changed via /firebase from " + server.client().remoteIP().toString());
    server.send(200, "text/plain",
      "Saved. Host is now: " + currentFirebaseHost + " -- auth token: " + maskFirebaseAuth(currentFirebaseAuth));
  });

  server.on("/power-saving", HTTP_GET, []() {
    if (!requireAdminAuth()) return;

    String page = String(powerSavingPage);
    page.replace("%CONTENT%", buildPowerSavingContentHtml());
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html", page);
  });

  server.on("/power-saving", HTTP_POST, []() {
    if (!requireAdminAuth()) return;

    String m = server.hasArg("mode") ? server.arg("mode") : "";
    PowerMode target;
    if (m == "normal")      target = POWER_NORMAL;
    else if (m == "low")    target = POWER_LOW;
    else if (m == "medium") target = POWER_MEDIUM;
    else if (m == "high")   target = POWER_HIGH;
    else {
      return server.send(400, "text/plain", "Invalid mode (expected normal, low, medium, or high).");
    }

    String msg;
    switch (target) {
      case POWER_NORMAL:
        msg = "Switched to Normal (Off) -- 160 MHz, WiFi modem sleep off, 60 s sensor reads.";
        break;
      case POWER_LOW:
        msg = "Switched to Low Power Saving -- 80 MHz, WiFi min modem sleep, 15 dBm TX, 2 min reads.";
        break;
      case POWER_MEDIUM:
        msg = "Switched to Medium Power Saving -- 80 MHz, WiFi max modem sleep, 11 dBm TX, 5 min reads.";
        break;
      case POWER_HIGH:
        msg = "Switched to High Power Saving -- 80 MHz, 10 min local reads, WiFi turning OFF now for 30 min (wakes 60 s every 30 min, or single-click BOOT button to exit immediately).";
        break;
    }

    server.send(200, "text/plain", msg);
    if (target == POWER_HIGH) delay(300); // let HTTP response flush before turning WiFi off
    applyPowerMode(target, true);
  });

  server.on("/update", HTTP_GET, []() {
    if (!requireAdminAuth()) return;
    String otaUrlCopy;
    if (settingsMutex == NULL || xSemaphoreTake(settingsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      otaUrlCopy = currentOtaBinUrl;
      if (settingsMutex != NULL) xSemaphoreGive(settingsMutex);
    }
    String page = String(updatePage);
    page.replace("%OTA_BIN_URL%", htmlEscape(otaUrlCopy));
    page.replace("%OTA_SLOT_KB%", String((unsigned long)(ESP.getFreeSketchSpace() / 1024)));
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html", page);
  });

  server.on("/update", HTTP_POST,
    []() {
      if (!requireAdminAuth()) return;
      bool ok = !Update.hasError() && Update.isFinished();
      server.sendHeader("Connection", "close");
      server.send(ok ? 200 : 500, "text/plain",
        ok ? "Firmware flashed -- LED solid 5s, then restarting..." : ("Update failed: " + String(Update.errorString())));
      if (ok) {
        saveTelemetryToNvs();
        digitalWrite(LED_PIN, HIGH);
        delay(5000);
        ESP.restart();
      } else {
        digitalWrite(LED_PIN, LOW);
        otaInProgress = false;
      }
    },
    []() {
      if (otaLockedOut() || !server.authenticate(currentOtaUser.c_str(), currentOtaPass.c_str())) return;
      HTTPUpload& upload = server.upload();
      if (upload.status == UPLOAD_FILE_START) {
        if (otaInProgress) return;
        otaInProgress = true;
        otaLedState = true;
        otaLedLastToggleMs = millis();
        digitalWrite(LED_PIN, HIGH);
        Serial.println("OTA upload start: " + upload.filename);
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
          Serial.println("OTA begin failed: " + String(Update.errorString()));
          digitalWrite(LED_PIN, LOW);
          otaInProgress = false;
        }
      } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (!otaInProgress) return;
        serviceOtaLed();
        if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
          Serial.println("OTA write failed: " + String(Update.errorString()));
          Update.abort();
          digitalWrite(LED_PIN, LOW);
          otaInProgress = false;
        }
      } else if (upload.status == UPLOAD_FILE_END) {
        if (!otaInProgress) return;
        if (Update.end(true)) {
          Serial.println("OTA upload complete: " + String(upload.totalSize) + " bytes");
        } else {
          Serial.println("OTA end failed: " + String(Update.errorString()));
          digitalWrite(LED_PIN, LOW);
          otaInProgress = false;
        }
      } else if (upload.status == UPLOAD_FILE_ABORTED) {
        Update.abort();
        digitalWrite(LED_PIN, LOW);
        otaInProgress = false;
      }
    }
  );

  server.on("/update-url", HTTP_POST, []() {
    if (!requireAdminAuth()) return;
    if (otaInProgress) {
      return server.send(409, "text/plain", "OTA already in progress.");
    }
    if (!server.hasArg("url")) {
      return server.send(400, "text/plain", "Missing 'url' field.");
    }
    String url = server.arg("url");
    url.trim();
    saveOtaBinUrl(url);

    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", "");

    String err;
    otaStreamLog("[OTA] Request accepted -- starting pull update.", true);
    bool ok = performOtaFromUrl(url, err, true);
    server.sendContent(""); // finish chunked response

    if (ok) {
      saveTelemetryToNvs();
      digitalWrite(LED_PIN, HIGH);
      delay(5000);
      ESP.restart();
    }
  });


  server.on("/espnow", HTTP_GET, []() {
    if (!requireAdminAuth()) return;
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "text/html; charset=utf-8", espNowPage);
  });

  server.on("/espnow-status", HTTP_GET, []() {
    if (!requireAdminAuth()) return;
    long seenAgo = espNowLastSeenMs ? (long)((millis() - espNowLastSeenMs) / 1000UL) : -1;
    String j = "{\"ready\":" + String(espNowHubReady ? "true" : "false") +
               ",\"channel\":" + String(WiFi.channel()) +
               ",\"hubMac\":\"" + WiFi.macAddress() +
               "\",\"hasPeer\":" + String(espNowHasPeer ? "true" : "false") +
               ",\"peerMac\":\"" + (espNowHasPeer ? espNowFormatMac(espNowPeerMac) : String("")) +
               "\",\"peerFw\":\"" + jsonEscape(espNowPeerFw) +
               "\",\"lastMsg\":\"" + jsonEscape(espNowLastMsg) +
               "\",\"otaStatus\":\"" + jsonEscape(espNowOtaStatusMsg) + "\",\"seenAgoSec\":" + String(seenAgo) + "}";
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send(200, "application/json", j);
  });

  server.on("/espnow-mac", HTTP_POST, []() {
    if (!requireAdminAuth()) return;
    String macStr = server.arg("mac");
    uint8_t m[6];
    if (!espNowParseMac(macStr, m)) {
      server.send(400, "text/plain", "Invalid MAC format. Use AA:BB:CC:DD:EE:FF");
      return;
    }
    if (espNowSetPeerMac(m, true)) {
      server.send(200, "text/plain", "Saved C3 MAC: " + espNowFormatMac(m));
    } else {
      server.send(500, "text/plain", "Failed to add ESP-NOW peer.");
    }
  });

  server.on("/espnow-ping", HTTP_GET, []() {
    if (!requireAdminAuth()) return;
    if (!espNowHasPeer) {
      server.send(400, "text/plain", "No C3 paired yet. Power on the C3 or enter its MAC.");
      return;
    }
    unsigned long t0 = millis();
    if (espNowSendAndWait(PKT_PING, (uint32_t)t0, nullptr, 0, PKT_PONG, 5, 250)) {
      espNowUpdatePeerFwInfo(String(espNowReplyText));
      server.send(200, "text/plain", "PONG in " + String(millis() - t0) + " ms | FW: " + espNowPeerFw);
    } else {
      server.send(504, "text/plain", "No reply from C3 (make sure it is powered on; it auto-sweeps channels within ~2s).");
    }
  });

  server.on("/espnow-msg", HTTP_POST, []() {
    if (!requireAdminAuth()) return;
    if (!espNowHasPeer) {
      server.send(400, "text/plain", "No C3 paired yet.");
      return;
    }
    String txt = server.arg("t");
    if (espNowSendAndWait(PKT_MSG, (uint32_t)millis(), txt.c_str(), (uint16_t)min<size_t>(txt.length(), OTA_CHUNK_MAX), PKT_MSG, 5, 300)) {
      espNowLastMsg = String(espNowReplyText);
      server.send(200, "text/plain", "C3 replied: " + espNowLastMsg);
    } else {
      server.send(504, "text/plain", "Message timed out.");
    }
  });

  server.on(
    "/espnow-ota", HTTP_POST,
    []() {
      if (!requireAdminAuth()) return;
      server.send(espNowOtaFailed ? 500 : 200, "text/plain", espNowOtaStatusMsg);
    },
    []() {
      HTTPUpload& up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        if (!requireAdminAuth()) { espNowOtaFailed = true; espNowOtaStatusMsg = "Auth required"; return; }
        if (espNowOtaActive) { espNowOtaFailed = true; espNowOtaStatusMsg = "C3 OTA already in progress"; return; }
        espNowOtaTotalBytes = (uint32_t)server.arg("size").toInt();
        espNowOtaActive = true;
        espNowOtaFailed = false;
        espNowOtaSeq = 0;
        espNowOtaSentBytes = 0;
        espNowOtaBufLen = 0;
        espNowOtaStatusMsg = "Starting C3 OTA...";
        if (!espNowHasPeer) {
          espNowOtaFailed = true;
          espNowOtaActive = false;
          espNowOtaStatusMsg = "No C3 paired yet.";
          return;
        }
        Serial.printf("[ESP-NOW OTA] Pushing %lu bytes to %s...\n",
                      (unsigned long)espNowOtaTotalBytes, espNowFormatMac(espNowPeerMac).c_str());
        if (espNowOtaTotalBytes == 0 || !espNowSendAndWait(PKT_OTA_BEGIN, espNowOtaTotalBytes, nullptr, 0, PKT_ACK, 8, 1200)) {
          espNowOtaFailed = true;
          espNowOtaActive = false;
          espNowOtaStatusMsg = "C3 rejected OTA_BEGIN (check C3 partition scheme & power).";
        }
      } else if (up.status == UPLOAD_FILE_WRITE && !espNowOtaFailed) {
        size_t pos = 0;
        while (pos < up.currentSize && !espNowOtaFailed) {
          size_t take = min<size_t>(OTA_CHUNK_MAX - espNowOtaBufLen, up.currentSize - pos);
          memcpy(espNowOtaBuf + espNowOtaBufLen, up.buf + pos, take);
          espNowOtaBufLen += take;
          pos += take;
          if (espNowOtaBufLen == OTA_CHUNK_MAX) espNowFlushOtaBuf();
        }
      } else if (up.status == UPLOAD_FILE_END && !espNowOtaFailed) {
        if (espNowFlushOtaBuf()) {
          if (espNowSendAndWait(PKT_OTA_END, espNowOtaSeq, nullptr, 0, PKT_ACK, 8, 1500)) {
            espNowOtaStatusMsg = "C3 OTA complete! Sent " + String(espNowOtaSentBytes) + " bytes in " + String(espNowOtaSeq) + " chunks. C3 is rebooting.";
          } else {
            espNowOtaFailed = true;
            espNowOtaStatusMsg = "OTA_END not acknowledged by C3.";
          }
        }
        espNowOtaActive = false;
      } else if (up.status == UPLOAD_FILE_ABORTED) {
        espNowSendAndWait(PKT_OTA_ABORT, 0, nullptr, 0, PKT_ACK, 2, 200);
        espNowOtaFailed = true;
        espNowOtaActive = false;
        espNowOtaStatusMsg = "Upload aborted.";
      }
    }
  );

  initEspNowHub();

  const char* authHeaders[] = { "Authorization" };
  server.collectHeaders(authHeaders, 1);
  server.begin();

  // All three pinned to core 0, so a slow/stalled Firebase call, Ledger
  // upload, or WiFi reconnect attempt can never delay or eat a button press
  // -- loop() below (core 1) stays free-running for just
  // server.handleClient()/serviceLed()/handleSession(), nothing blocking.
  xTaskCreatePinnedToCore(sensorUploadTask, "sensorTask", 10240, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(wifiMaintenanceTask, "wifiTask", 10240, NULL, 1, NULL, 0);
}

void loop() {
  if (restartWebServerRequested) {
    restartWebServerRequested = false;
    server.stop();
    server.begin();
    Serial.println("WebServer socket refreshed for current WiFi interface.");
  }
  server.handleClient();
  serviceEspNowHub();
  handleButton();
  retryRtcIfNeeded();
  delay(1); // yield to IDLE1 so Core 1's Task Watchdog is never starved

  // WiFi reconnect/retry logic used to live here -- moved to
  // wifiMaintenanceTask (core 0) so a slow reconnect attempt can never delay
  // a button press or an HTTP response. See that task's comment for why.
}

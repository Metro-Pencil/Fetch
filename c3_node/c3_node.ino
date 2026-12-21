/*
 * ESP32-C3 Super Mini — Standalone Wi-Fi Web Portal + Firebase + ESP-NOW Hybrid Node
 *
 * Features:
 *   - Shares the exact same secrets.h as Room Logger (saved Wi-Fi networks, static IP presets,
 *     Firebase RTDB host/auth, and admin credentials).
 *   - Hosts its own local web server (port 80 + http://c3mini.local):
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
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Update.h>
#include <LittleFS.h>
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

#define C3_FW_VERSION "2.0.0"
#define C3_FW_BUILD   5
#define FW_NAME       C3_FW_VERSION "#5"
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
static WiFiMulti   wifiMulti;
static WebServer   server(80);
static Preferences prefs;
static bool        fsOk = false;

static String currentFirebaseHost = FIREBASE_HOST_DEFAULT;
static String currentFirebaseAuth = FIREBASE_AUTH_DEFAULT;
static String currentDeviceName   = "ESP32-C3 Super Mini";
static String currentPowerPreset  = "normal"; // "normal" (160MHz) or "low" (80MHz)
static String preferredSsid       = "";

static bool   ledUserOn   = false;
static bool   pinTestHigh = false;
static bool   mdnsStarted = false;
static bool   ntpStarted  = false;
static String lastFbResult = "Not published yet";
static unsigned long lastFbPublishMs = 0;
static unsigned long lastWifiRetryMs = 0;

// ESP-NOW state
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
    else o += c;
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

static void applyBlueLed(bool on) {
  ledUserOn = on;
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, on ? LOW : HIGH);
}

static void applyAllPinsTest(bool high) {
  pinTestHigh = high;
  for (size_t i = 0; i < ALL_TEST_PIN_COUNT; i++) {
    uint8_t p = ALL_TEST_PINS[i];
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
    WiFi.setSleep(true);
  } else {
    currentPowerPreset = "normal";
    setCpuFrequencyMhz(160);
    WiFi.setSleep(false);
  }
}

// ---------------- Persistence (NVS + LittleFS Wi-Fi list) ----------------

static void loadSettings() {
  prefs.begin("c3node", true);
  if (prefs.isKey("fbHost")) currentFirebaseHost = prefs.getString("fbHost", FIREBASE_HOST_DEFAULT);
  if (prefs.isKey("fbAuth")) currentFirebaseAuth = prefs.getString("fbAuth", FIREBASE_AUTH_DEFAULT);
  currentDeviceName  = prefs.getString("devName", "ESP32-C3 Super Mini");
  currentPowerPreset = prefs.getString("pwrMode", "normal");
  preferredSsid      = prefs.getString("prefSsid", "");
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
  prefs.end();
}

static void saveWifiNetworksToDisk() {
  if (!fsOk) return;
  File f = LittleFS.open("/wifi_networks.txt", "w");
  if (!f) return;
  for (size_t i = 0; i < wifiNetworks.size(); i++) {
    const WifiEntry& e = wifiNetworks[i];
    f.printf("%s\t%s\t%s\t%s\t%s\t%s\n",
             e.ssid.c_str(), e.password.c_str(),
             ipToStr(e.staticIP).c_str(), ipToStr(e.gateway).c_str(),
             ipToStr(e.subnet).c_str(), ipToStr(e.dns).c_str());
  }
  f.close();
}

static void rebuildWifiMulti() {
  wifiMulti = WiFiMulti();
  for (size_t i = 0; i < wifiNetworks.size(); i++) {
    if (wifiNetworks[i].ssid.length() > 0) {
      wifiMulti.addAP(wifiNetworks[i].ssid.c_str(), wifiNetworks[i].password.c_str());
    }
  }
}

static void loadWifiNetworksFromDisk() {
  wifiNetworks.clear();
  if (fsOk && LittleFS.exists("/wifi_networks.txt")) {
    File f = LittleFS.open("/wifi_networks.txt", "r");
    if (f) {
      while (f.available() && (int)wifiNetworks.size() < MAX_WIFI_NETS) {
        String line = f.readStringUntil('\n');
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
      f.close();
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
  rebuildWifiMulti();
}

static bool connectToSavedWifi() {
  if (wifiNetworks.empty()) return false;
  WiFi.mode(WIFI_STA);
  // Try preferred SSID first if configured
  if (preferredSsid.length() > 0) {
    for (size_t i = 0; i < wifiNetworks.size(); i++) {
      if (wifiNetworks[i].ssid == preferredSsid) {
        if ((uint32_t)wifiNetworks[i].staticIP != 0) {
          WiFi.config(wifiNetworks[i].staticIP, wifiNetworks[i].gateway, wifiNetworks[i].subnet, wifiNetworks[i].dns);
        } else {
          WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
        }
        WiFi.begin(wifiNetworks[i].ssid.c_str(), wifiNetworks[i].password.c_str());
        unsigned long t0 = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000) delay(100);
        if (WiFi.status() == WL_CONNECTED) return true;
      }
    }
  }
  WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
  return (wifiMulti.run(8000) == WL_CONNECTED);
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
  json += "\"mdns\":\"http://c3mini.local/\",";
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
             "<a href='/firebase'>Firebase &amp; Presets</a>"
             "</nav>" + bodyHtml + "</body></html>";
  return h;
}

static void handleRoot() {
  bool conn = (WiFi.status() == WL_CONNECTED);
  String ipStr = conn ? WiFi.localIP().toString() : "Offline";
  String urlStr = conn ? ("http://" + ipStr + "/") : "Not connected";
  String b = "<h2>" + htmlEsc(currentDeviceName) + "</h2>";
  b += "<div class='card'>";
  b += "<div class='row'><span>Website URL</span><b><a href='" + htmlEsc(urlStr) + "' style='color:#38bdf8;'>" + htmlEsc(urlStr) + "</a></b></div>";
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
  server.send(200, "text/html; charset=utf-8", pageShell("ESP32-C3 Super Mini", b));
}

static void handleWifiPage() {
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
  String ssid = server.arg("ssid"); ssid.trim();
  String pass = server.arg("pass");
  if (!ssid.length()) { server.send(400, "text/plain", "SSID required"); return; }
  WifiEntry e;
  e.ssid     = ssid;
  e.password = pass;
  e.staticIP = parseIpOrZero(server.arg("ip"));
  e.gateway  = parseIpOrZero(server.arg("gw"));
  e.subnet   = parseIpOrZero(server.arg("sn"));
  e.dns      = parseIpOrZero(server.arg("dns"));
  if ((uint32_t)e.staticIP != 0 && (uint32_t)e.subnet == 0) e.subnet = IPAddress(255, 255, 255, 0);

  bool replaced = false;
  for (size_t i = 0; i < wifiNetworks.size(); i++) {
    if (wifiNetworks[i].ssid == ssid) { wifiNetworks[i] = e; replaced = true; break; }
  }
  if (!replaced && (int)wifiNetworks.size() < MAX_WIFI_NETS) wifiNetworks.push_back(e);
  if (server.arg("pref") == "1") { preferredSsid = ssid; saveSettings(); }
  saveWifiNetworksToDisk();
  rebuildWifiMulti();
  server.sendHeader("Location", "/wifi");
  server.send(303);
  connectToSavedWifi();
  publishC3StatusToFirebase();
}

static void handleWifiRemove() {
  int idx = server.arg("idx").toInt();
  if (idx >= 0 && idx < (int)wifiNetworks.size()) {
    if (wifiNetworks[idx].ssid == preferredSsid) { preferredSsid = ""; saveSettings(); }
    wifiNetworks.erase(wifiNetworks.begin() + idx);
    saveWifiNetworksToDisk();
    rebuildWifiMulti();
  }
  server.sendHeader("Location", "/wifi");
  server.send(303);
}

static void handleUpdatePage() {
  String b = "<h2>Direct Firmware Upload (No Hub Needed)</h2>";
  b += "<div class='card'><b>1. Upload compiled .bin file</b>"
       "<form id='uf'><input type='file' id='bf' accept='.bin' required>"
       "<input type='submit' value='Upload &amp; Flash C3'></form>"
       "<pre id='upOut'>Select a compiled ESP32-C3 .bin file.</pre>"
       "<small>Board: ESP32C3 Dev Module · Partition: Minimal SPIFFS (1.9MB APP with OTA). Current: <b>" FW_NAME "</b>.</small>"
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
  String b = "<h2>Firebase &amp; Device Presets</h2>";
  b += "<div class='card'><form method='POST' action='/firebase'>"
       "<label>Device Name</label><input type='text' name='name' value='" + htmlEsc(currentDeviceName) + "'>"
       "<label>Firebase RTDB Host</label><input type='text' name='host' value='" + htmlEsc(currentFirebaseHost) + "' placeholder='your-db.firebaseio.com'>"
       "<label>Firebase Auth Token (optional)</label><input type='password' name='auth' value='" + htmlEsc(currentFirebaseAuth) + "'>"
       "<label>Power Preset</label><select name='pwr'>"
       "<option value='normal'" + String(currentPowerPreset == "normal" ? " selected" : "") + ">Normal (160 MHz, fastest web UI)</option>"
       "<option value='low'" + String(currentPowerPreset == "low" ? " selected" : "") + ">Low Power (80 MHz, Wi-Fi modem sleep)</option>"
       "</select>"
       "<input type='submit' value='Save &amp; Publish to Firebase'>"
       "</form><small>Status: " + htmlEsc(lastFbResult) + "</small></div>";
  server.send(200, "text/html; charset=utf-8", pageShell("C3 Firebase & Presets", b));
}

static void handleFirebaseSave() {
  String n = server.arg("name"); n.trim();
  if (n.length()) currentDeviceName = n;
  currentFirebaseHost = cleanHost(server.arg("host"));
  currentFirebaseAuth = server.arg("auth");
  applyPowerPreset(server.arg("pwr"));
  saveSettings();
  publishC3StatusToFirebase();
  server.sendHeader("Location", "/firebase");
  server.send(303);
}

static void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/wifi", HTTP_GET, handleWifiPage);
  server.on("/wifi/add", HTTP_POST, handleWifiAdd);
  server.on("/wifi/remove", HTTP_POST, handleWifiRemove);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateFinish, handleUpdateUpload);
  server.on("/update-url", HTTP_POST, handleUpdateFromUrl);
  server.on("/firebase", HTTP_GET, handleFirebasePage);
  server.on("/firebase", HTTP_POST, handleFirebaseSave);
  server.on("/api/led", HTTP_POST, []() {
    bool on = (server.arg("on") == "1");
    applyBlueLed(on);
    server.send(200, "text/plain", String(on ? "LED:ON" : "LED:OFF") + " | PINS:" + String(pinTestHigh ? "3.3V" : "0V"));
  });
  server.on("/api/pins-hi", HTTP_POST, []() {
    applyAllPinsTest(true);
    server.send(200, "text/plain", "PINS:3.3V (GPIO 0-10,20,21 HIGH) | LED:OFF");
  });
  server.on("/api/pins-lo", HTTP_POST, []() {
    applyAllPinsTest(false);
    server.send(200, "text/plain", "PINS:0V (GPIO 0-7,9,10,20,21 LOW) | LED:" + String(ledUserOn ? "ON" : "OFF"));
  });
  server.on("/api/fb-sync", HTTP_POST, []() {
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

  fsOk = LittleFS.begin(true);
  loadSettings();
  loadWifiNetworksFromDisk();

  Serial.println("\n=== ESP32-C3 Super Mini (v" FW_NAME ") ===");
  Serial.println("MAC: " + WiFi.macAddress());

  WiFi.mode(WIFI_STA);
  if (connectToSavedWifi()) {
    Serial.println("[WiFi] Connected: " + WiFi.SSID() + " -> http://" + WiFi.localIP().toString() + "/");
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    ntpStarted = true;
    mdnsStarted = MDNS.begin("c3mini");
    publishC3StatusToFirebase();
  } else {
    Serial.println("[WiFi] Not connected yet; will retry in background.");
  }

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(onEspNowRecv);
    announceToHub();
  }

  setupWebServer();
}

void loop() {
  server.handleClient();

  if (rxReady) {
    EspNowPacket localPkt;
    uint8_t localMac[6];
    noInterrupts();
    memcpy(&localPkt, &rxPkt, sizeof(EspNowPacket));
    memcpy(localMac, rxMac, 6);
    rxReady = false;
    interrupts();
    handleIncomingPacket(localMac, &localPkt);
  }

  unsigned long now = millis();

  if (otaActive && (now - otaLastActivityMs > OTA_TIMEOUT_MS)) {
    Update.abort();
    otaActive = false;
    digitalWrite(LED_PIN, ledUserOn ? LOW : HIGH);
  }

  // Keep Wi-Fi connected & publish /c3Status.json heartbeat every 60s
  if (!otaActive) {
    if (WiFi.status() == WL_CONNECTED) {
      if (!ntpStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); ntpStarted = true; }
      if (!mdnsStarted) { mdnsStarted = MDNS.begin("c3mini"); }
      if (lastFbPublishMs == 0 || (now - lastFbPublishMs >= 60000UL)) {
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

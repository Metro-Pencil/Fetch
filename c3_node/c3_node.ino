/*
 * ESP32-C3 Super Mini — Auto-Pairing ESP-NOW OTA Receiver & Messaging Node
 * Pairs automatically with your Room Logger Hub (v3.26.0+) on whatever WiFi
 * channel your home router is using (sweeps channels 1..13 on boot/disconnect).
 *
 * Arduino IDE settings for ESP32-C3 Super Mini:
 *   Board:            ESP32C3 Dev Module
 *   USB CDC On Boot:  Enabled
 *   Partition Scheme: Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)
 */

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Update.h>

#define C3_FW_VERSION "1.3.0"
#define C3_FW_BUILD   3
#define FW_NAME       C3_FW_VERSION "#3"
#define LED_PIN       8         // ESP32-C3 Super Mini onboard blue LED (active LOW)
#define ESPNOW_MAGIC  0xE5
#define OTA_CHUNK_MAX 224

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

static const uint8_t BCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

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

// All 13 broken-out GPIO header pins on ESP32-C3 Super Mini
// (excludes SPI flash GPIO 11-17 and USB D-/D+ GPIO 18-19)
static const uint8_t ALL_TEST_PINS[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 21 };
static const size_t  ALL_TEST_PIN_COUNT = sizeof(ALL_TEST_PINS) / sizeof(ALL_TEST_PINS[0]);
static bool          ledUserOn = false;
static bool          pinTestHigh = false;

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
  if (high) ledUserOn = false; // GPIO 8 is HIGH (3.3V), so active-LOW blue LED is off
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
      Serial.println("[MSG] From Hub: " + msg);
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
                " | PINS:" + String(pinTestHigh ? "3.3V" : "0V") + " | FW:" FW_NAME;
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
        Serial.printf("[OTA] Update.begin failed: %s\n", Update.errorString());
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
        digitalWrite(LED_PIN, HIGH);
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
        Serial.println("[OTA] Success! Rebooting...");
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

static void sweepForHub() {
  unsigned long now = millis();
  if (now - lastSweepMs < 150) return;
  lastSweepMs = now;
  currentChannel = (currentChannel % 13) + 1;
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(currentChannel, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  sendPacket(BCAST_MAC, PKT_HELLO, currentChannel, FW_NAME, (uint16_t)strlen(FW_NAME));
}

void setup() {
  Serial.begin(115200);
  delay(800);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(currentChannel, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);

  Serial.println("\n=== ESP32-C3 Super Mini (Auto-Pairing ESP-NOW Node) ===");
  Serial.println("Firmware: " FW_NAME);
  Serial.println("C3 MAC  : " + WiFi.macAddress());

  if (esp_now_init() != ESP_OK) {
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(onEspNowRecv);
  addPeerOnCurrentChannel(BCAST_MAC);
  Serial.println("Sweeping channels 1..13 to find Room Logger Hub...");
}

void loop() {
  if (rxReady) {
    EspNowPacket localPkt;
    uint8_t localMac[6];
    noInterrupts();
    memcpy(&localPkt, &rxPkt, sizeof(localPkt));
    memcpy(localMac, rxMac, 6);
    rxReady = false;
    interrupts();
    handleIncomingPacket(localMac, &localPkt);
  }

  if (otaActive) {
    if (millis() - otaLastActivityMs > OTA_TIMEOUT_MS) {
      Update.abort();
      otaActive = false;
      digitalWrite(LED_PIN, HIGH);
    }
    return;
  }

  // If not locked onto Hub yet (or router changed channel and Hub silent > 60s), sweep channels
  if (!hubLocked) {
    sweepForHub();
  } else if (millis() - lastHubHeardMs > 60000) {
    // Send a quick heartbeat HELLO on current channel first; if still no reply after 5s, re-sweep
    static unsigned long lastBeatMs = 0;
    if (millis() - lastBeatMs > 5000) {
      lastBeatMs = millis();
      sendPacket(hubMac, PKT_HELLO, currentChannel, FW_NAME, (uint16_t)strlen(FW_NAME));
    }
    if (millis() - lastHubHeardMs > 75000) {
      hubLocked = false;
      Serial.println("[HUB] Lost hub, re-sweeping channels...");
    }
  }
  delay(2);
}

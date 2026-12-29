#include <NimBLEDevice.h>  // NimBLE-Arduino 2.x
#include <PubSubClient.h>  // PubSubClient 2.8
#include <WiFi.h>
#include <atomic>
#include <esp_netif_sntp.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <strings.h>
#include <sys/time.h>
#include "BridgeProtocol.h"
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

using namespace horizon3;

const NimBLEUUID CONTROL("65786365-6c70-6f69-6e74-2e636f6d0000");
const NimBLEUUID REPLY_UUID("65786365-6c70-6f69-6e74-2e636f6d0001");
const NimBLEUUID COMMAND_UUID("65786365-6c70-6f69-6e74-2e636f6d0002");
constexpr char WIFI_HOSTNAME[] = "esp-horizonbridge";
constexpr uint32_t SCAN_MS = 5000;
#ifndef HORIZON3_BLE_IDLE_MS
#define HORIZON3_BLE_IDLE_MS 90000
#endif
constexpr uint32_t BLE_IDLE_MS = HORIZON3_BLE_IDLE_MS;
constexpr uint32_t REPLY_MS = 5000;
constexpr uint32_t LIST_QUIET_MS = 1200;
constexpr uint32_t NTP_WAIT_MS = 2500;
constexpr uint32_t NTP_MANUAL_WAIT_MS = 8000;
constexpr uint32_t NTP_MAX_AGE_SECONDS = 6 * 60 * 60;

struct Packet {
  size_t len;
  uint8_t bytes[kReplyBytes];
};
struct Event {
  uint32_t generation;
  char id[kIdChars + 1];
  const char* status;  // Static string, or nullptr for a frame.
  Packet packet;
};

WiFiClient tcp;
PubSubClient mqtt(tcp);
String commandTopic, replyTopic, statusTopic;
char session[kSessionChars + 1] = "";
char recent[12][kIdChars + 1]{};
size_t recentIndex = 0;
std::atomic<uint32_t> generation{0};
std::atomic<bool> rxOverflow{false};
QueueHandle_t requests, events, notifications;
NimBLEClient* ble = nullptr;  // Owned by the BLE worker; no MQTT operations here.
NimBLERemoteCharacteristic* writer = nullptr;
NimBLEAddress lastClockAddress;
char activeNtp[kNtpHostChars + 1] = "";  // Owned by the BLE worker; keep storage alive for SNTP.
std::atomic<uint32_t> lastNtpSync{0};
bool ready = false;

class ClockCallbacks : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient*, int reason) override {
    Serial.printf("BLE disconnected, NimBLE reason 0x%X\n", static_cast<unsigned>(reason));
  }
};
ClockCallbacks clockCallbacks;

void notificationCallback(NimBLERemoteCharacteristic*, uint8_t* data, size_t len, bool) {
  if (len > kReplyBytes) {
    rxOverflow = true;
    return;
  }
  Packet packet{};
  packet.len = len;
  if (len) memcpy(packet.bytes, data, len);
  if (xQueueSend(notifications, &packet, 0) != pdTRUE) rxOverflow = true;
}

void closeBle() {
  writer = nullptr;
  if (ble && ble->isConnected()) {
    ble->disconnect();
    const uint32_t started = millis();
    while (ble->isConnected() && millis() - started < 500) vTaskDelay(pdMS_TO_TICKS(20));
  }
}

const char* scanAndConnect() {
  auto* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setMaxResults(100);
  scan->clearResults();
  auto results = scan->getResults(SCAN_MS);
  const NimBLEAdvertisedDevice* found = nullptr;
  unsigned matches = 0;
  for (int i = 0; i < results.getCount(); ++i) {
    const auto* device = results.getDevice(i);
    if (!device) continue;
    const auto value = CLOCK_ADDRESS[0] ? device->getAddress().toString() : device->getName();
    if (strcasecmp(value.c_str(), CLOCK_ADDRESS[0] ? CLOCK_ADDRESS : CLOCK_NAME) == 0) {
      found = device;
      ++matches;
    }
  }
  if (matches != 1) {
    Serial.printf("BLE scan: %d devices, %u matching clocks\n", results.getCount(), matches);
    scan->clearResults();
    return matches ? "multiple_clocks" : "clock_not_found";
  }
  const NimBLEAddress address = found->getAddress();
  scan->clearResults();
  Serial.printf("BLE connecting to %s\n", address.toString().c_str());
  ble->setConnectTimeout(6000);
  if (ble->connect(address)) return nullptr;
  Serial.printf("BLE connect failed, NimBLE status %d\n", ble->getLastError());
  return "ble_connect";
}

const char* connectBle(bool& newConnection) {
  newConnection = false;
  if (ble && ble->isConnected() && writer) return nullptr;
  closeBle();
  if (!ble) {
    ble = NimBLEDevice::createClient();
    if (!ble) return "ble_client";
    ble->setClientCallbacks(&clockCallbacks, false);
  }
  if (!lastClockAddress.isNull()) {
    Serial.printf("BLE reconnecting to last clock %s\n", lastClockAddress.toString().c_str());
    ble->setConnectTimeout(3000);
    if (!ble->connect(lastClockAddress)) {
      Serial.printf("BLE reconnect failed (%d); scanning again\n", ble->getLastError());
    }
  }
  if (!ble->isConnected()) {
    if (const char* error = scanAndConnect()) return error;
  }
  if (PAIR_ON_CONNECT && !ble->secureConnection()) return "ble_pair";

  auto* service = ble->getService(CONTROL);
  if (!service) service = ble->getService(NimBLEUUID("1801"));
  if (!service) return "ble_service";
  auto* incoming = service->getCharacteristic(REPLY_UUID);
  writer = service->getCharacteristic(COMMAND_UUID);
  if (!incoming || !incoming->canNotify() || !writer ||
      (!writer->canWrite() && !writer->canWriteNoResponse())) return "ble_characteristics";
  if (!incoming->subscribe(true, notificationCallback, true)) return "ble_subscribe";
  lastClockAddress = ble->getPeerAddress();
  newConnection = true;
  Serial.printf("BLE ready, MTU %u\n", static_cast<unsigned>(ble->getMTU()));
  return nullptr;
}

bool queueEvent(const Request& request, const char* status, const Packet* packet = nullptr) {
  Event event{};
  event.generation = request.generation;
  memcpy(event.id, request.id, sizeof(event.id));
  event.status = status;
  if (packet) event.packet = *packet;
  return xQueueSend(events, &event, pdMS_TO_TICKS(500)) == pdTRUE;
}

// Log lighting bytes only; other replies can contain personal alarm settings.
void logLightFrame(const char* direction, const Request& request, const uint8_t* data, size_t len) {
  if (request.bytes[1] != 0x7A && request.bytes[1] != 0x80) return;
  constexpr size_t limit = 48;
  char text[3 * limit + 1];
  constexpr char hex[] = "0123456789ABCDEF";
  size_t pos = 0;
  for (size_t i = 0; i < len && i < limit; ++i) {
    text[pos++] = ' ';
    text[pos++] = hex[data[i] >> 4];
    text[pos++] = hex[data[i] & 15];
  }
  text[pos] = 0;
  Serial.printf("BLE light %s %s:%s%s\n", direction, request.id, text, len > limit ? " ..." : "");
}

uint32_t uptimeSeconds() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000000) + 1;
}

void ntpSynced(struct timeval*) {
  lastNtpSync = uptimeSeconds();
}

void configureNtp(const char* host) {
  if (strcmp(activeNtp, host) == 0) return;
  if (activeNtp[0]) esp_netif_sntp_deinit();
  lastNtpSync = 0;
  strcpy(activeNtp, host);
  if (!activeNtp[0]) return;
  esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(activeNtp);
  config.wait_for_sync = false;
  config.sync_cb = ntpSynced;
  if (esp_netif_sntp_init(&config) != ESP_OK) {
    activeNtp[0] = 0;
    Serial.println("Clock sync: could not start SNTP");
  }
}

const char* syncClock(const Request& request, uint32_t waitMs) {
  if (!activeNtp[0]) return "ntp_unavailable";
  const uint32_t start = millis();
  for (;;) {
    if (request.generation != generation.load()) return "session_changed";
    if (!ble->isConnected()) return "ble_disconnect";
    const uint32_t synced = lastNtpSync.load();
    if (synced && uptimeSeconds() - synced <= NTP_MAX_AGE_SECONDS) break;
    if (millis() - start >= waitMs) return "ntp_unavailable";
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  struct timeval now{};
  uint8_t bytes[kTimestampFrameBytes];
  if (gettimeofday(&now, nullptr) != 0 || now.tv_sec < 0 ||
      !timestampFrame(static_cast<uint64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000,
                      request.utcOffset, bytes)) {
    return "clock_time_invalid";
  }
  if (request.generation != generation.load()) return "session_changed";
  if (!ble->isConnected()) return "ble_disconnect";
  xQueueReset(notifications);
  rxOverflow = false;
  if (writer->writeValue(bytes, sizeof(bytes), writer->canWrite())) {
    const uint32_t started = millis();
    Packet packet;
    while (millis() - started < REPLY_MS && request.generation == generation.load() &&
           ble->isConnected() && !rxOverflow.load()) {
      if (xQueueReceive(notifications, &packet, pdMS_TO_TICKS(80)) != pdTRUE) continue;
      const size_t offset = payloadOffset(packet.bytes, packet.len);
      if (!offset || packet.bytes[1] != 0 || packet.len < offset + 2 || packet.bytes[offset] != 0x88) continue;
      if (packet.bytes[offset + 1] != 0) return "clock_time_rejected";
      Serial.println("Clock timestamp write acknowledged");
      return nullptr;
    }
    const char* error = !ble->isConnected() ? "ble_disconnect" : "clock_time_ack_timeout";
    closeBle();  // A late 0x88 ACK must not satisfy a user's subsequent display write.
    return error;
  }
  closeBle();
  return "ble_write";
}

const char* exchange(const Request& request, bool& newConnection) {
  if (const char* error = connectBle(newConnection)) return error;
  if (request.generation != generation.load()) return "session_changed";
  xQueueReset(notifications);
  rxOverflow = false;
  Serial.printf("BLE TX opcode %02X, request %s\n", request.bytes[1], request.id);
  logLightFrame("TX", request, request.bytes, request.len);
  if (!writer->writeValue(request.bytes, request.len, writer->canWrite())) return "ble_write";

  const bool list = request.bytes[1] == 0x78 && request.bytes[3] == 0;
  const uint32_t start = millis();
  uint32_t last = start;
  unsigned matches = 0;
  Packet packet;
  while (millis() - start < REPLY_MS) {
    if (request.generation != generation.load()) return "session_changed";
    if (rxOverflow.load()) return "ble_rx_overflow";
    if (xQueueReceive(notifications, &packet, pdMS_TO_TICKS(80)) == pdTRUE) {
      if (!matchesReply(request, packet.bytes, packet.len)) continue;
      logLightFrame("RX", request, packet.bytes, packet.len);
      if (!queueEvent(request, nullptr, &packet)) return "bridge_overflow";
      if (!list) return nullptr;
      ++matches;
      last = millis();
    } else {
      if (!ble->isConnected()) return "ble_disconnect";
      if (matches && millis() - last >= LIST_QUIET_MS) return nullptr;
    }
  }
  return matches ? "list_incomplete" : "ble_timeout";
}

void bleWorker(void*) {
  Request request;
  bool syncPending = false;
  while (true) {
    if (xQueueReceive(requests, &request, pdMS_TO_TICKS(BLE_IDLE_MS)) != pdTRUE) {
      if (ble && ble->isConnected()) {
        Serial.printf("BLE idle for %lu ms; releasing the clock\n", static_cast<unsigned long>(BLE_IDLE_MS));
      }
      closeBle();
      syncPending = false;
      continue;
    }
    if (request.generation != generation.load()) continue;
    configureNtp(request.ntpHost);
    bool newConnection;
    if (request.syncOnly) {
      syncPending = false;
      const char* error = connectBle(newConnection);
      if (error) closeBle();
      else error = syncClock(request, NTP_MANUAL_WAIT_MS);
      if (error) Serial.printf("Clock sync on save failed: %s\n", error);
      queueEvent(request, error ? error : "ok");
      continue;
    }
    const char* error = exchange(request, newConnection);
    if (error) {
      Serial.printf("BLE request %s failed: %s\n", request.id, error);
      closeBle();  // Prevent a late reply from satisfying the next transaction.
    }
    queueEvent(request, error ? error : "ok");
    if (error || !request.ntpHost[0]) syncPending = false;
    else if (newConnection) syncPending = true;
    if (syncPending) {
      const char* syncError = syncClock(request, newConnection ? NTP_WAIT_MS : 0);
      syncPending = syncError && strcmp(syncError, "ntp_unavailable") == 0;
      if (syncError && (newConnection || !syncPending)) Serial.printf("Clock sync: %s\n", syncError);
    }
  }
}

void publishEvent(const Event& event) {
  if (event.generation != generation.load()) return;
  char message[kReplyBytes * 2 + 96];
  if (event.status) {
    if (strcmp(event.status, "ok") == 0) snprintf(message, sizeof(message), "%s %s ok", session, event.id);
    else snprintf(message, sizeof(message), "%s %s error %s", session, event.id, event.status);
  } else {
    size_t pos = snprintf(message, sizeof(message), "%s %s frame ", session, event.id);
    constexpr char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < event.packet.len; ++i) {
      const uint8_t b = event.packet.bytes[i];
      message[pos++] = hex[b >> 4];
      message[pos++] = hex[b & 15];
    }
    message[pos] = 0;
  }
  if (!mqtt.publish(replyTopic.c_str(), message, false)) Serial.println("Could not publish MQTT reply");
}

void onMessage(char* topic, uint8_t* payload, unsigned int length) {
  if (strcmp(topic, commandTopic.c_str()) != 0 || !session[0]) return;
  Request request{};
  if (!parseRequest(payload, length, session, request)) return;
  for (const auto& id : recent) if (strcmp(id, request.id) == 0) return;
  memcpy(recent[recentIndex], request.id, sizeof(request.id));
  recentIndex = (recentIndex + 1) % (sizeof(recent) / sizeof(recent[0]));
  request.generation = generation.load();
  const char* error = nullptr;
  if (!isAllowed(request)) error = "command_not_allowed";
  else if (xQueueSend(requests, &request, 0) != pdTRUE) error = "bridge_busy";
  if (error) {
    Event event{};
    event.generation = request.generation;
    memcpy(event.id, request.id, sizeof(event.id));
    event.status = error;
    publishEvent(event);
  }
}

bool validBridgeId() {
  size_t len = 0;
  for (const char* p = BRIDGE_ID; *p; ++p, ++len) {
    if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return false;
  }
  return len && len <= 32;
}

bool connectMqtt() {
  const String id = String("horizon3-") + BRIDGE_ID;
  if (!mqtt.connect(id.c_str(), MQTT_USERNAME, MQTT_PASSWORD, statusTopic.c_str(), 1, true, "offline")) {
    Serial.printf("MQTT connect failed (%d)\n", mqtt.state());
    return false;
  }
  generation.fetch_add(1);
  memset(recent, 0, sizeof(recent));
  recentIndex = 0;
  snprintf(session, sizeof(session), "%08lx%08lx", static_cast<unsigned long>(esp_random()),
           static_cast<unsigned long>(esp_random()));
  if (!mqtt.subscribe(commandTopic.c_str(), 1) ||
      !mqtt.publish(statusTopic.c_str(), (String("v3 ") + session).c_str(), true)) {
    tcp.stop();  // Unexpected close lets the broker publish the LWT.
    session[0] = 0;
    return false;
  }
  Serial.printf("MQTT online: %s\n", statusTopic.c_str());
  return true;
}

void setup() {
  Serial.begin(115200);
  delay(800);
  if (!WIFI_SSID[0] || !MQTT_HOST[0] || !validBridgeId()) {
    Serial.println("Copy secrets.example.h to secrets.h. Set Wi-Fi, MQTT host, and a valid bridge ID.");
    return;
  }
  requests = xQueueCreate(4, sizeof(Request));
  events = xQueueCreate(12, sizeof(Event));
  notifications = xQueueCreate(10, sizeof(Packet));
  if (!requests || !events || !notifications) {
    Serial.println("Cannot allocate bridge queues.");
    return;
  }
  NimBLEDevice::init("Horizon3Bridge");
  NimBLEDevice::setMTU(247);
  if (PAIR_ON_CONNECT) NimBLEDevice::setSecurityAuth(true, false, true);
  if (xTaskCreate(bleWorker, "horizon3_ble", 8192, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("Cannot start BLE worker.");
    return;
  }
  const String root = String("horizon3/") + BRIDGE_ID;
  commandTopic = root + "/command";
  replyTopic = root + "/reply";
  statusTopic = root + "/status";
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMessage);
  if (!mqtt.setBufferSize(1280)) {
    Serial.println("Cannot allocate MQTT buffer.");
    return;
  }
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(4);
  if (!WiFi.setHostname(WIFI_HOSTNAME)) Serial.println("Could not set Wi-Fi hostname");
  WiFi.mode(WIFI_STA);
  const char* hostname = WiFi.getHostname();
  Serial.printf("Wi-Fi hostname: %s\n", hostname ? hostname : "(not set)");
  Serial.printf("Wi-Fi MAC: %s\n", WiFi.macAddress().c_str());
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.println("Horizon 3 MQTT bridge starting");
  ready = true;
}

void loop() {
  if (!ready) {
    delay(1000);
    return;
  }
  static IPAddress lastLoggedIp;
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  if (wifiConnected) {
    const IPAddress ip = WiFi.localIP();
    if (ip != lastLoggedIp) {
      Serial.printf("Wi-Fi IP: %s\n", ip.toString().c_str());
      lastLoggedIp = ip;
    }
  } else {
    lastLoggedIp = IPAddress();
  }
  static uint32_t lastAttempt = millis() - 5000;
  if (!wifiConnected || !mqtt.connected() || !mqtt.loop()) {
    if (session[0]) {
      session[0] = 0;
      generation.fetch_add(1);
      tcp.stop();
    }
    if (wifiConnected && millis() - lastAttempt >= 5000) {
      lastAttempt = millis();
      connectMqtt();
    }
  }
  Event event;
  while (xQueueReceive(events, &event, 0) == pdTRUE) {
    if (session[0] && mqtt.connected()) publishEvent(event);
  }
  delay(10);
}

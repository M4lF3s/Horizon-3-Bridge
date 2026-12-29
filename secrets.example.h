#pragma once

// Copy to secrets.h. Keep secrets.h out of source control.
constexpr char WIFI_SSID[] = "";
constexpr char WIFI_PASSWORD[] = "";
constexpr char MQTT_HOST[] = "";  // Broker's LAN hostname or IP (not Home Assistant's URL).
constexpr uint16_t MQTT_PORT = 1883;
constexpr char MQTT_USERNAME[] = "";
constexpr char MQTT_PASSWORD[] = "";
constexpr char BRIDGE_ID[] = "bedside";  // Also enter this in Home Assistant.
constexpr char CLOCK_NAME[] = "JBL Horizon 3";
constexpr char CLOCK_ADDRESS[] = "";  // Optional override. Leave blank for matching by name.
constexpr bool PAIR_ON_CONNECT = false;
// The default (90000 ms) spans HA's 60 s poll interval. Uncomment to release the clock sooner:
// #define HORIZON3_BLE_IDLE_MS 7000

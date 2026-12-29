# JBL Horizon 3 ESP32 Bridge

>DISCLAIMER: Yes, this Project has been built with the help of AI. I let GPT-6.2 Sol analyze the BLE Protocol and adapt it to replicate the functionality the JBL One App provides. The Goal was to be able to turn off my weekday alarm when I am on the go so noboday at home gets an unexpected wake-up call.

An Arduino sketch that connects a JBL Horizon 3 to Home Assistant over Bluetooth Low Energy and MQTT. It lets you edit existing alarms (including sunrise, recurrence, sound, and volume), control the light and display, schedule bedtime dimming, and sync the clock from NTP.

## Setup

1. In Arduino IDE, install **ESP32 by Espressif** from Boards Manager and **NimBLE-Arduino 2.x** and **PubSubClient 2.8** from Library Manager. Use an ESP32 board with BLE and an app partition with room for a ~1.18 MB sketch. Built with **ESP32 Dev Module**, Arduino-ESP32 **3.3.10**, and NimBLE-Arduino **2.6.1**.
2. Copy [`secrets.example.h`](secrets.example.h) to `secrets.h` in the same folder. Set your Wi-Fi and MQTT broker details. `MQTT_HOST` is the broker’s LAN hostname or IP, not the Home Assistant URL. Keep `BRIDGE_ID` as `bedside` or choose a unique ID for your bridge.
3. Open [`Horizon3Bridge.ino`](Horizon3Bridge.ino), select your board and port, and upload. Open Serial Monitor at **115200 baud** and wait for `MQTT online`.
4. In Home Assistant, set up the built-in **MQTT** integration with the same broker. Install the companion [`jbl_horizon3` integration](https://github.com/M4lF3s/Horizon-3-Home-Assistant). Go to **Settings → Devices & services → Add integration → JBL Horizon 3** and enter your `BRIDGE_ID`.

## Troubleshooting

- **Clock not found?** Disconnect JBL One if it is using the BLE connection. The sketch matches `JBL Horizon 3` by name; if there are multiple clocks, set `CLOCK_ADDRESS` to the intended clock’s BLE address. Enable `PAIR_ON_CONNECT` only if your clock requires pairing.
- **Want to sync time?** In Home Assistant, open **Configure** for the JBL Horizon 3 integration. Set an NTP server reachable from the ESP32 on UDP port 123 and choose your time zone. The Auto-Update toggle lets the ESP either update the time on every reconnect or just once when the configuration gets updated in Home Assistant.

Use an authenticated MQTT broker on a trusted LAN; this sketch currently uses unencrypted MQTT. **Do not publish `secrets.h` or binaries built with your credentials.**

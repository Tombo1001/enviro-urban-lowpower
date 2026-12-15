// Copy to config.h and fill in. config.h is gitignored.
#pragma once

#define NAME "capsule-001"  // MQTT topic, HA device name and hostname

#define WIFI_SSID "your-ssid"
#define WIFI_PASSWORD "your-password"
#define WIFI_TIMEOUT_S 12
// Optional static address, which skips DHCP. Commas, not dots.
// #define WIFI_STATIC_IP 192, 168, 1, 61
// #define WIFI_GATEWAY 192, 168, 1, 1
// #define WIFI_NETMASK 255, 255, 255, 0
// #define WIFI_DNS 192, 168, 1, 1

#define MQTT_BROKER "192.168.1.10"  // an IP address avoids a DNS lookup
#define MQTT_PORT 1883
#define MQTT_USER ""  // empty for no login
#define MQTT_PASSWORD ""
#define MQTT_TOPIC "enviro/" NAME  // state goes to <topic>/state, retained

#define INTERVAL_MIN 15     // minutes between wakes, 1..255
#define HA_DISCOVERY true   // Home Assistant discovery on button and power-on wakes
#define LOW_BATTERY_V 3.3f  // below this, skip WiFi and go straight back to sleep
#define VBAT_CAL 1.0f       // multiply the battery reading by this
#define TEMP_OFFSET 0.0f    // degrees C added to the temperature
#define MAX_AWAKE_S 30      // a hardware timer cuts power after this long

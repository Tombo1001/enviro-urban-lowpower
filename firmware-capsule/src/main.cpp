// M5Capsule + ENV IV low-power firmware. Arduino core for the ESP32-S3.
//
// One wake = hold the power latch -> read the battery -> start WiFi -> read
// the ENV IV while WiFi associates -> one MQTT message -> cut our own power.
// The BM8563 RTC countdown timer powers the board back on. See README.md.
//
// It sends the same topics and field names as the Enviro Urban firmware in
// ../firmware, so the dashboard picks the board up with no changes.
//
// Hang protection, in layers:
//  1. Every network step has a timeout.
//  2. The task watchdog resets the chip if the main task stops running.
//     A reset floats GPIO46 (HOLD). The RTC flag was cleared early in the
//     wake, so nothing else holds the latch and the board powers off.
//  3. A hardware timer cuts power at MAX_AWAKE_S whatever the code is doing.
//  4. The RTC timer reloads itself, so the next wake happens regardless.
//  5. A stage marker kept in the RTC tells the next wake where this one died.
#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <SdFat.h>
#include <time.h>
#include <esp_task_wdt.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <driver/rtc_io.h>
#include <string>

#include "config.h"

#define FW "capsule-lp 0.2"

#ifndef NTP_SERVER
#define NTP_SERVER "pool.ntp.org"
#endif

#ifndef DIAG
#define DIAG 0
#endif

// ---- pins (M5Capsule, K129) -------------------------------------------------
static const int PIN_HOLD = 46;      // high keeps battery power on
static const int PIN_WAKE_BTN = 42;  // WAKE button, low when pressed
static const int PIN_BOOT_BTN = 0;   // G0 on the StampS3
static const int PIN_VBAT = 6;       // battery through a 1:2 divider
static const int PIN_LED = 21;       // RGB LED on the StampS3
static const int PIN_INT_SDA = 8;    // RTC and IMU
static const int PIN_INT_SCL = 10;
static const int PIN_EXT_SDA = 13;   // Grove port
static const int PIN_EXT_SCL = 15;
static const int PIN_SD_CS = 11;     // microSD slot
static const int PIN_SD_MOSI = 12;
static const int PIN_SD_CLK = 14;
static const int PIN_SD_MISO = 39;

static const uint8_t ADDR_RTC = 0x51;
static const uint8_t ADDR_SHT40 = 0x44;
static const uint8_t ADDR_BMP280 = 0x76;

enum Stage { ST_NONE = 0, ST_BOOT = 1, ST_SENSORS = 2, ST_WIFI = 4, ST_MQTT = 5, ST_DONE = 7 };

static const char *stageName(uint8_t s) {
    switch (s) {
        case ST_BOOT: return "boot";
        case ST_SENSORS: return "sensors";
        case ST_WIFI: return "wifi";
        case ST_MQTT: return "mqtt";
    }
    return "unknown";
}

// ---- settings: config.h, overridden by what arrived on <topic>/set ----------
static Preferences prefs;
static int intervalMin = INTERVAL_MIN;
static float tempOffset = TEMP_OFFSET;
static float vbatCal = VBAT_CAL;
static float lowBatteryV = LOW_BATTERY_V;
static bool haDiscovery = HA_DISCOVERY;

static bool wdtOn = false;
static uint8_t currentStage = ST_NONE;

static void feed() {
    if (wdtOn) esp_task_wdt_reset();
}

static void nap(uint32_t ms) {
    uint32_t end = millis() + ms;
    while ((int32_t)(end - millis()) > 0) {
        feed();
        delay(min<uint32_t>(20, end - millis()));
    }
}

#define LOGF(...) do { if (Serial) Serial.printf(__VA_ARGS__); } while (0)

// ---- I2C helpers ---------------------------------------------------------------
static bool i2cRead(TwoWire &w, uint8_t addr, uint8_t reg, uint8_t *buf, size_t n) {
    w.beginTransmission(addr);
    w.write(reg);
    if (w.endTransmission(false) != 0) return false;
    if (w.requestFrom(addr, (uint8_t)n) != n) return false;
    for (size_t i = 0; i < n; i++) buf[i] = w.read();
    return true;
}

static bool i2cWrite(TwoWire &w, uint8_t addr, uint8_t reg, uint8_t val) {
    w.beginTransmission(addr);
    w.write(reg);
    w.write(val);
    return w.endTransmission() == 0;
}

// ---- BM8563 RTC (PCF8563 register map) ----------------------------------------
// Only the countdown timer, its flag and the VL bit are used. The chip has no
// spare RAM, so the stage marker lives in the minute-alarm register with the
// alarm switched off (bit 7 set).
static const uint8_t RTC_CTRL1 = 0x00, RTC_CTRL2 = 0x01, RTC_SECONDS = 0x02;
static const uint8_t RTC_ALARM_MIN = 0x09, RTC_ALARM_HOUR = 0x0A, RTC_CLKOUT = 0x0D, RTC_TIMER_CTRL = 0x0E, RTC_TIMER = 0x0F;
static const uint8_t CTRL2_AF = 0x08, CTRL2_TF = 0x04, CTRL2_AIE = 0x02, CTRL2_TIE = 0x01, CTRL2_TITP = 0x10;
static bool rtcOk = false;

static int rtcGet(uint8_t reg) {
    uint8_t v;
    return i2cRead(Wire, ADDR_RTC, reg, &v, 1) ? v : -1;
}

static bool rtcSet(uint8_t reg, uint8_t v) {
    return i2cWrite(Wire, ADDR_RTC, reg, v);
}

static bool rtcTimerFlag() {
    int c = rtcGet(RTC_CTRL2);
    return c >= 0 && (c & CTRL2_TF);
}

// AF and TF clear when written 0 and keep their value when written 1.
static void rtcClearFlags() {
    rtcSet(RTC_CTRL2, CTRL2_TIE);
}

static void rtcSetStage(uint8_t stage) {
    currentStage = stage;
    if (rtcOk) rtcSet(RTC_ALARM_MIN, 0x80 | (stage & 0x07));
}

// A wake counter, 0..7, kept in the hour-alarm register the same way. Slow jobs
// run when it comes round to 0, which is every eighth wake.
static uint8_t wakeCount = 0;

static void rtcLoadCount() {
    int v = rtcOk ? rtcGet(RTC_ALARM_HOUR) : -1;
    wakeCount = v < 0 ? 0 : (v & 0x07);
}

static void rtcSaveNextCount() {
    if (rtcOk) rtcSet(RTC_ALARM_HOUR, 0x80 | ((wakeCount + 1) & 0x07));
}

static uint8_t bcd(int v) { return ((v / 10) << 4) | (v % 10); }
static int unbcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }

// The RTC's clock, as UTC. Empty until it has been set from the network.
static String rtcTime() {
    uint8_t b[7];
    if (!rtcOk || !prefs.getBool("clk", false) || !i2cRead(Wire, ADDR_RTC, RTC_SECONDS, b, 7) || (b[0] & 0x80)) return "";
    char out[24];
    snprintf(out, sizeof out, "20%02d-%02d-%02dT%02d:%02d:%02dZ", unbcd(b[6]), unbcd(b[5] & 0x1F), unbcd(b[3] & 0x3F),
             unbcd(b[2] & 0x3F), unbcd(b[1] & 0x7F), unbcd(b[0] & 0x7F));
    return out;
}

// Sets the RTC from one NTP request. Needs WiFi up. The SDK's own SNTP client
// waits a random time of up to 5 s before its first request, which is too
// long to stay awake for, so this asks directly and gives up after 1.5 s.
static bool rtcSyncClock() {
    IPAddress server;
    if (!WiFi.hostByName(NTP_SERVER, server)) return false;
    WiFiUDP udp;
    if (!udp.begin(2390)) return false;
    uint8_t pkt[48] = {0x23};  // version 4, client
    udp.beginPacket(server, 123);
    udp.write(pkt, sizeof pkt);
    udp.endPacket();
    uint32_t t0 = millis();
    int got = 0;
    while (!(got = udp.parsePacket()) && millis() - t0 < 1500) nap(10);
    if (got < 48 || udp.read(pkt, 48) != 48) {
        udp.stop();
        return false;
    }
    udp.stop();
    uint32_t secs1900 = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) | ((uint32_t)pkt[42] << 8) | pkt[43];
    if (secs1900 < 3900000000UL) return false;  // before 2023: not a real answer
    time_t now = secs1900 - 2208988800UL;
    struct tm tm;
    gmtime_r(&now, &tm);
    uint8_t v[7] = {bcd(tm.tm_sec), bcd(tm.tm_min), bcd(tm.tm_hour), bcd(tm.tm_mday), (uint8_t)tm.tm_wday,
                    bcd(tm.tm_mon + 1), bcd(tm.tm_year % 100)};
    Wire.beginTransmission(ADDR_RTC);
    Wire.write(RTC_SECONDS);
    Wire.write(v, 7);
    if (Wire.endTransmission() != 0) return false;
    if (!prefs.getBool("clk", false)) prefs.putBool("clk", true);
    return true;
}

// Puts the RTC into the state the wake cycle relies on. Returns true if it had
// to change anything. Up to 4 minutes the timer counts seconds, because the
// 1/60 Hz source can run the first period up to a minute short.
static bool rtcConfigure(int minutes, bool force = false) {
    bool changed = false;
    if (rtcGet(RTC_CTRL1) != 0x00) { rtcSet(RTC_CTRL1, 0x00); changed = true; }
    for (uint8_t reg = RTC_ALARM_MIN; reg <= 0x0C; reg++) {
        int v = rtcGet(reg);
        if (v >= 0 && !(v & 0x80)) { rtcSet(reg, v | 0x80); changed = true; }
    }
    int clk = rtcGet(RTC_CLKOUT);
    if (clk >= 0 && (clk & 0x80)) { rtcSet(RTC_CLKOUT, 0x00); changed = true; }

    uint8_t wantCtrl = minutes <= 4 ? 0x82 : 0x83;
    uint8_t wantValue = minutes <= 4 ? minutes * 60 : minutes;
    // The timer register reads back the count in progress, not the reload
    // value, so the interval it was last set to is remembered in flash. A
    // count above the reload value still gives a wrong setting away.
    int count = rtcGet(RTC_TIMER);
    if (force || rtcGet(RTC_TIMER_CTRL) != wantCtrl || count > wantValue || prefs.getInt("rtcmin", 0) != minutes) {
        rtcSet(RTC_TIMER_CTRL, 0x03);  // stopped while the value changes
        rtcSet(RTC_TIMER, wantValue);
        rtcSet(RTC_TIMER_CTRL, wantCtrl);
        prefs.putInt("rtcmin", minutes);
        changed = true;
    }
    int c2 = rtcGet(RTC_CTRL2);
    if (c2 >= 0 && (c2 & (CTRL2_TITP | CTRL2_AIE | CTRL2_TIE)) != CTRL2_TIE) {
        rtcSet(RTC_CTRL2, CTRL2_AF | CTRL2_TF | CTRL2_TIE);  // flags left as they are
        changed = true;
    }
    return changed;
}

// ---- battery ----------------------------------------------------------------------
static float readBattery() {
    uint32_t mv = 0;
    for (int i = 0; i < 16; i++) mv += analogReadMilliVolts(PIN_VBAT);
    return mv / 16.0f * 2.0f / 1000.0f * vbatCal;
}

// ---- ENV IV: SHT40 and BMP280 on the Grove port --------------------------------------
static uint8_t crc8(const uint8_t *d, size_t n) {
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1;
    }
    return crc;
}

static bool shtStart() {
    Wire1.beginTransmission(ADDR_SHT40);
    Wire1.write(0xFD);  // high precision, no heater, 8.3 ms
    return Wire1.endTransmission() == 0;
}

static bool shtRead(float &t, float &h) {
    uint8_t b[6];
    if (Wire1.requestFrom(ADDR_SHT40, (uint8_t)6) != 6) return false;
    for (int i = 0; i < 6; i++) b[i] = Wire1.read();
    if (crc8(b, 2) != b[2] || crc8(b + 3, 2) != b[5]) return false;
    t = -45.0f + 175.0f * ((b[0] << 8) | b[1]) / 65535.0f;
    h = constrain(-6.0f + 125.0f * ((b[3] << 8) | b[4]) / 65535.0f, 0.0f, 100.0f);
    return true;
}

static bool bmpStart() {
    uint8_t id;
    if (!i2cRead(Wire1, ADDR_BMP280, 0xD0, &id, 1) || (id != 0x58 && id != 0x60)) return false;
    // Temperature x1, pressure x4, forced mode: one conversion, then back to sleep.
    return i2cWrite(Wire1, ADDR_BMP280, 0xF4, 0x2D);
}

static bool bmpRead(float &t, float &hpa) {
    uint8_t st = 0x08;
    for (int i = 0; i < 25 && (st & 0x08); i++) {
        if (!i2cRead(Wire1, ADDR_BMP280, 0xF3, &st, 1)) return false;
        if (st & 0x08) delay(2);
    }
    uint8_t c[24], d[6];
    if (!i2cRead(Wire1, ADDR_BMP280, 0x88, c, 24) || !i2cRead(Wire1, ADDR_BMP280, 0xF7, d, 6)) return false;
    auto u16 = [&](int i) { return (uint16_t)(c[i] | (c[i + 1] << 8)); };
    auto s16 = [&](int i) { return (int16_t)(c[i] | (c[i + 1] << 8)); };
    double T1 = u16(0), T2 = s16(2), T3 = s16(4);
    double P1 = u16(6), P2 = s16(8), P3 = s16(10), P4 = s16(12), P5 = s16(14);
    double P6 = s16(16), P7 = s16(18), P8 = s16(20), P9 = s16(22);
    double adcP = ((uint32_t)d[0] << 12) | ((uint32_t)d[1] << 4) | (d[2] >> 4);
    double adcT = ((uint32_t)d[3] << 12) | ((uint32_t)d[4] << 4) | (d[5] >> 4);
    // Compensation formulas from the BMP280 datasheet, section 8.1.
    double v1 = (adcT / 16384.0 - T1 / 1024.0) * T2;
    double v2 = (adcT / 131072.0 - T1 / 8192.0) * (adcT / 131072.0 - T1 / 8192.0) * T3;
    double tFine = v1 + v2;
    t = tFine / 5120.0;
    v1 = tFine / 2.0 - 64000.0;
    v2 = v1 * v1 * P6 / 32768.0;
    v2 = v2 + v1 * P5 * 2.0;
    v2 = v2 / 4.0 + P4 * 65536.0;
    v1 = (P3 * v1 * v1 / 524288.0 + P2 * v1) / 524288.0;
    v1 = (1.0 + v1 / 32768.0) * P1;
    if (v1 == 0) return false;
    double p = 1048576.0 - adcP;
    p = (p - v2 / 4096.0) * 6250.0 / v1;
    v1 = P9 * p * p / 2147483648.0;
    v2 = p * P8 / 32768.0;
    p = p + (v1 + v2 + P7) / 16.0;
    hpa = p / 100.0;
    return hpa > 300 && hpa < 1200;
}

// ---- WiFi --------------------------------------------------------------------------
// The access point's channel and address are kept in flash. Given both, the
// radio skips the scan, which is most of the time a connection takes. If that
// AP has gone, fall back to a scan and remember the new one.
static uint32_t wifiMs = 0;
static bool wifiCached = false;

static uint32_t wifiT0 = 0;
static uint8_t wifiBssid[6];
static int wifiCh = 0;

static void wifiStart() {
    wifiT0 = millis();
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setHostname(NAME);
#ifdef WIFI_STATIC_IP
    WiFi.config(IPAddress(WIFI_STATIC_IP), IPAddress(WIFI_GATEWAY), IPAddress(WIFI_NETMASK), IPAddress(WIFI_DNS));
#endif
    wifiCh = prefs.getUChar("ch", 0);
    wifiCached = wifiCh > 0 && prefs.getBytes("bssid", wifiBssid, 6) == 6;
    if (wifiCached) WiFi.begin(WIFI_SSID, WIFI_PASSWORD, wifiCh, wifiBssid);
    else WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

static bool wifiWait() {
    uint32_t t0 = wifiT0;
    int ch = wifiCh;
    uint8_t *bssid = wifiBssid;
    bool retried = false;
    while (WiFi.status() != WL_CONNECTED) {
        uint32_t el = millis() - t0;
        if (el > WIFI_TIMEOUT_S * 1000UL) return false;
        if (wifiCached && !retried && el > 3500) {
            retried = true;
            WiFi.disconnect();
            nap(50);
            WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        }
        nap(10);
    }
    wifiMs = millis() - t0;
    uint8_t *now = WiFi.BSSID();
    if (now && (!wifiCached || retried || WiFi.channel() != ch || memcmp(now, bssid, 6) != 0)) {
        prefs.putUChar("ch", WiFi.channel());
        prefs.putBytes("bssid", now, 6);
    }
    wifiCached = wifiCached && !retried;
    return true;
}

// ---- MQTT 3.1.1, just enough: connect, subscribe, publish at QoS 1 -----------------------
static WiFiClient net;
static uint16_t packetId = 0;

static void putStr(std::string &p, const char *s) {
    size_t n = strlen(s);
    p.push_back(n >> 8);
    p.push_back(n & 0xFF);
    p.append(s, n);
}

static bool sendPacket(uint8_t header, const std::string &body) {
    std::string pkt;
    pkt.push_back(header);
    size_t len = body.size();
    do {
        uint8_t b = len % 128;
        len /= 128;
        pkt.push_back(len ? b | 0x80 : b);
    } while (len);
    pkt += body;
    return net.write((const uint8_t *)pkt.data(), pkt.size()) == pkt.size();
}

static bool readExact(uint8_t *buf, size_t n, uint32_t deadline) {
    size_t got = 0;
    while (got < n) {
        if (net.available()) {
            int r = net.read(buf + got, n - got);
            if (r > 0) got += r;
            continue;
        }
        if (!net.connected() || (int32_t)(millis() - deadline) > 0) return false;
        nap(2);
    }
    return true;
}

// Returns the packet's first byte, or 0 on timeout or a closed socket.
static uint8_t readPacket(std::string &body, uint32_t timeoutMs) {
    uint32_t deadline = millis() + timeoutMs;
    uint8_t header, b;
    if (!readExact(&header, 1, deadline)) return 0;
    size_t len = 0;
    int shift = 0;
    do {
        if (!readExact(&b, 1, deadline) || shift > 21) return 0;
        len |= (size_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    if (len > 4096) return 0;
    body.resize(len);
    if (len && !readExact((uint8_t *)&body[0], len, deadline)) return 0;
    return header;
}

static bool mqttConnect(const char *clientId) {
    if (!net.connect(MQTT_BROKER, MQTT_PORT, 4000)) return false;
    net.setNoDelay(true);
    std::string b;
    putStr(b, "MQTT");
    b.push_back(4);  // protocol level 3.1.1
    bool auth = strlen(MQTT_USER) > 0;
    b.push_back(0x02 | (auth ? 0xC0 : 0));  // clean session, user and password
    b.push_back(0);
    b.push_back(0);  // no keepalive
    putStr(b, clientId);
    if (auth) {
        putStr(b, MQTT_USER);
        putStr(b, MQTT_PASSWORD);
    }
    if (!sendPacket(0x10, b)) return false;
    std::string r;
    return readPacket(r, 5000) == 0x20 && r.size() == 2 && r[1] == 0;
}

// Subscribes and returns the retained message on the topic, if there is one.
// The broker sends it straight after the SUBACK, so the wait is short.
static bool mqttFetchRetained(const std::string &topic, std::string &payload) {
    std::string b;
    uint16_t id = ++packetId;
    b.push_back(id >> 8);
    b.push_back(id & 0xFF);
    putStr(b, topic.c_str());
    b.push_back(0);
    if (!sendPacket(0x82, b)) return false;
    bool subscribed = false;
    uint32_t t0 = millis();
    while (millis() - t0 < (subscribed ? 300UL : 5000UL)) {
        std::string r;
        uint8_t h = readPacket(r, subscribed ? 300 : 5000);
        if (h == 0x90) {
            subscribed = true;
            t0 = millis();
        } else if ((h & 0xF0) == 0x30 && r.size() >= 2) {
            size_t tl = ((uint8_t)r[0] << 8) | (uint8_t)r[1];
            size_t skip = 2 + tl + ((h & 0x06) ? 2 : 0);
            if (skip <= r.size()) payload = r.substr(skip);
            return true;
        } else if (h == 0) {
            break;
        }
    }
    return false;
}

static bool mqttPublish(const std::string &topic, const std::string &payload) {
    std::string b;
    uint16_t id = ++packetId;
    putStr(b, topic.c_str());
    b.push_back(id >> 8);
    b.push_back(id & 0xFF);
    b += payload;
    if (!sendPacket(0x33, b)) return false;  // QoS 1, retained
    uint32_t t0 = millis();
    while (millis() - t0 < 5000) {
        std::string r;
        uint8_t h = readPacket(r, 5000);
        if (h == 0) return false;
        if (h == 0x40 && r.size() == 2 && (((uint8_t)r[0] << 8) | (uint8_t)r[1]) == id) return true;
    }
    return false;
}

static void mqttClose() {
    if (net.connected()) {
        sendPacket(0xE0, "");
        net.flush();
    }
    net.stop();
}

// ---- microSD: a CSV line per wake, sent or not ------------------------------------------
// SdFat, because a 128 GB card comes formatted exFAT and the core's own SD
// library only reads FAT32. The card is mounted while WiFi associates.
static SdFs sd;
static bool sdOk = false;
static String sdError;
static uint32_t sdLogKb = 0;
static int32_t sdTotalMb = -1, sdUsedMb = -1;
#define SD_LOG_FILE "/" NAME ".csv"

static void sdMount(bool measure) {
    SPI.begin(PIN_SD_CLK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
    if (!sd.begin(SdSpiConfig(PIN_SD_CS, DEDICATED_SPI, SD_SCK_MHZ(20), &SPI))) {
        sdError = sd.card()->errorCode() ? "no card" : "card not formatted FAT32 or exFAT";
        return;
    }
    sdOk = true;
    FsFile f = sd.open(SD_LOG_FILE, O_RDONLY);
    if (f) {
        sdLogKb = (uint32_t)(f.fileSize() / 1024);
        f.close();
    }
    if (measure) {
        // Counting free clusters reads the whole allocation map, so not every wake.
        feed();
        uint64_t cluster = sd.bytesPerCluster();
        uint32_t total = sd.clusterCount();
        int32_t freeC = sd.freeClusterCount();
        if (freeC >= 0) {
            sdTotalMb = (int32_t)(total * cluster / 1048576ULL);
            sdUsedMb = (int32_t)((uint64_t)(total - freeC) * cluster / 1048576ULL);
        }
        feed();
    }
}

static bool sdAppend(const String &line) {
    if (!sdOk) return false;
    FsFile f = sd.open(SD_LOG_FILE, O_WRONLY | O_CREAT | O_APPEND);
    if (!f) {
        sdError = "cannot open log";
        return false;
    }
    if (f.fileSize() == 0) f.println("time_utc,wake,battery_v,temperature_c,humidity_pct,pressure_hpa,rssi_dbm,awake_ms,sent");
    f.println(line);
    bool ok = f.close();
    if (!ok) sdError = "write failed";
    return ok;
}

// ---- remote config -------------------------------------------------------------------
// A retained JSON object on <topic>/set, for example {"INTERVAL_MIN": 30}.
// PM_EVERY_N is accepted and ignored: the dashboard sends it to every board.
static void loadOverrides() {
    intervalMin = constrain(prefs.getInt("interval", INTERVAL_MIN), 1, 255);
    tempOffset = prefs.getFloat("toffset", TEMP_OFFSET);
    vbatCal = prefs.getFloat("vcal", VBAT_CAL);
    lowBatteryV = prefs.getFloat("lowbatt", LOW_BATTERY_V);
    haDiscovery = prefs.getBool("ha", HA_DISCOVERY);
}

// Returns the changed keys, comma separated. Sets err for a bad payload.
static String applyRemoteConfig(const std::string &raw, String &err) {
    JsonDocument doc;
    if (deserializeJson(doc, raw.data(), raw.size()) || !doc.is<JsonObject>()) {
        err = "set payload must be a JSON object";
        return "";
    }
    for (JsonPair kv : doc.as<JsonObject>()) {
        String k = kv.key().c_str();
        if (k == "INTERVAL_MIN") {
            int v = kv.value().as<int>();
            if (v < 1 || v > 255) { err = "INTERVAL_MIN must be 1..255"; return ""; }
        } else if (k != "PM_EVERY_N" && k != "TEMP_OFFSET" && k != "VBAT_CAL" && k != "LOW_BATTERY_V" && k != "HA_DISCOVERY") {
            err = "unknown key " + k;
            return "";
        }
    }
    String changed;
    auto note = [&](const char *k) { changed += (changed.length() ? "," : ""); changed += k; };
    JsonObject o = doc.as<JsonObject>();
    if (!o["INTERVAL_MIN"].isNull() && o["INTERVAL_MIN"].as<int>() != intervalMin) {
        intervalMin = o["INTERVAL_MIN"].as<int>();
        prefs.putInt("interval", intervalMin);
        note("INTERVAL_MIN");
    }
    if (!o["TEMP_OFFSET"].isNull() && o["TEMP_OFFSET"].as<float>() != tempOffset) {
        tempOffset = o["TEMP_OFFSET"].as<float>();
        prefs.putFloat("toffset", tempOffset);
        note("TEMP_OFFSET");
    }
    if (!o["VBAT_CAL"].isNull() && o["VBAT_CAL"].as<float>() != vbatCal) {
        vbatCal = o["VBAT_CAL"].as<float>();
        prefs.putFloat("vcal", vbatCal);
        note("VBAT_CAL");
    }
    if (!o["LOW_BATTERY_V"].isNull() && o["LOW_BATTERY_V"].as<float>() != lowBatteryV) {
        lowBatteryV = o["LOW_BATTERY_V"].as<float>();
        prefs.putFloat("lowbatt", lowBatteryV);
        note("LOW_BATTERY_V");
    }
    if (!o["HA_DISCOVERY"].isNull() && o["HA_DISCOVERY"].as<bool>() != haDiscovery) {
        haDiscovery = o["HA_DISCOVERY"].as<bool>();
        prefs.putBool("ha", haDiscovery);
        note("HA_DISCOVERY");
    }
    return changed;
}

// ---- Home Assistant discovery -----------------------------------------------------------
struct SensorDef { const char *key, *name, *unit, *deviceClass; };
static const SensorDef SENSORS[] = {
    {"temperature", "Temperature", "°C", "temperature"},
    {"humidity", "Humidity", "%", "humidity"},
    {"pressure", "Pressure", "hPa", "atmospheric_pressure"},
    {"battery_v", "Battery", "V", "voltage"},
    {"rssi", "WiFi signal", "dBm", "signal_strength"},
};

static bool publishDiscovery(const String &uid, const std::string &base) {
    for (const SensorDef &s : SENSORS) {
        JsonDocument d;
        d["name"] = s.name;
        d["unique_id"] = uid + "_" + s.key;
        d["state_topic"] = (base + "/state").c_str();
        d["value_template"] = String("{{ value_json.") + s.key + " }}";
        d["unit_of_measurement"] = s.unit;
        d["state_class"] = "measurement";
        d["device_class"] = s.deviceClass;
        d["expire_after"] = intervalMin * 60 * 3;
        JsonObject dev = d["device"].to<JsonObject>();
        dev["identifiers"][0] = uid;
        dev["name"] = NAME;
        dev["manufacturer"] = "M5Stack";
        dev["model"] = "Capsule (K129) with ENV IV";
        dev["sw_version"] = FW;
        std::string out;
        serializeJson(d, out);
        std::string topic = std::string("homeassistant/sensor/") + uid.c_str() + "_" + s.key + "/config";
        if (!mqttPublish(topic, out)) return false;
        feed();
    }
    return true;
}

// ---- power ---------------------------------------------------------------------------------
static const char *resetCauseName(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON: return "power_on";
        case ESP_RST_DEEPSLEEP: return "deep_sleep";
        case ESP_RST_SW: return "soft";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "watchdog";
        default: return "other";
    }
}

static void led(uint8_t r, uint8_t g, uint8_t b) {
    neopixelWrite(PIN_LED, r, g, b);
}

// Called by the backstop timer. No I2C or flash here, only the latch.
static void hardStop(void *) {
    digitalWrite(PIN_HOLD, LOW);
    esp_sleep_enable_timer_wakeup((uint64_t)intervalMin * 60ULL * 1000000ULL);
    esp_deep_sleep_start();
}

// Cuts battery power. On USB the board stays up, so it deep-sleeps instead and
// the ESP32's own timer brings it back. `window` keeps the USB serial port
// alive for a while first, so the board can be reflashed without the G0 press.
[[noreturn]] static void shutdown(bool window) {
    if (rtcOk) {
        rtcSetStage(ST_DONE);
        rtcClearFlags();
    }
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    digitalWrite(PIN_HOLD, LOW);
    nap(1500);
    // Still running, so something else is powering the board.
    LOGF("still powered after releasing HOLD: on USB\n");
    if (window) {
        led(0, 0, 12);
        LOGF("USB serial stays up for 30 s, then deep sleep for %d min\n", intervalMin);
        nap(30000);
        led(0, 0, 0);
    }
    if (wdtOn) esp_task_wdt_delete(NULL);
    rtc_gpio_pullup_en((gpio_num_t)PIN_BOOT_BTN);
    esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BOOT_BTN, 0);
    esp_sleep_enable_timer_wakeup((uint64_t)intervalMin * 60ULL * 1000000ULL);
    esp_deep_sleep_start();
    for (;;) {}
}

static void saveError(const String &msg) {
    prefs.putString("err", msg.substring(0, 120));
}

// ---- hardware report, for the diag build and maintenance mode -------------------------------------
static void scanBus(TwoWire &w, const char *label) {
    LOGF("%s:", label);
    for (uint8_t a = 8; a < 120; a++) {
        w.beginTransmission(a);
        if (w.endTransmission() == 0) LOGF(" 0x%02X", a);
    }
    LOGF("\n");
}

static void report() {
    LOGF("\n--- %s  %s ---\n", FW, NAME);
    LOGF("reset cause: %s   wake button (G42): %d   G0: %d\n", resetCauseName(esp_reset_reason()),
         digitalRead(PIN_WAKE_BTN), digitalRead(PIN_BOOT_BTN));
    LOGF("battery: %.3f V\n", readBattery());
    scanBus(Wire, "internal I2C (expect 0x51 RTC, 0x69 IMU)");
    scanBus(Wire1, "Grove I2C (expect 0x44 SHT40, 0x76 BMP280)");
    LOGF("RTC regs 00..0F:");
    for (uint8_t r = 0; r <= 0x0F; r++) LOGF(" %02X", rtcGet(r));
    LOGF("\n");
    float t = NAN, h = NAN, bt = NAN, p = NAN;
    bool s = shtStart();
    bool b = bmpStart();
    delay(15);
    s = s && shtRead(t, h);
    b = b && bmpRead(bt, p);
    LOGF("SHT40 %s: %.2f C  %.1f %%\n", s ? "ok" : "FAILED", t, h);
    LOGF("BMP280 %s: %.2f C  %.2f hPa\n", b ? "ok" : "FAILED", bt, p);
    LOGF("RTC clock: %s   wake count %d\n", rtcTime().length() ? rtcTime().c_str() : "not set", wakeCount);
    if (sdOk) LOGF("SD ok: %ld MB total, %ld MB used, log %lu KB\n", (long)sdTotalMb, (long)sdUsedMb, (unsigned long)sdLogKb);
    else LOGF("SD: %s\n", sdError.length() ? sdError.c_str() : "not mounted");
}

// Checks that the countdown timer sets its flag, then restores the real setting.
static void rtcTimerTest() {
    rtcSet(RTC_TIMER_CTRL, 0x03);
    rtcSet(RTC_TIMER, 3);
    rtcClearFlags();
    rtcSet(RTC_TIMER_CTRL, 0x82);
    bool before = rtcTimerFlag();
    delay(4200);
    bool after = rtcTimerFlag();
    LOGF("RTC timer test: flag before %d, after 4 s %d: %s\n", before, after, (!before && after) ? "ok" : "FAILED");
    rtcConfigure(intervalMin, true);
    rtcClearFlags();
    rtcSetStage(ST_DONE);
}

// ---- the wake ----------------------------------------------------------------------------------
// What the SD log line needs after the wake has finished.
static float logVbat = NAN, logT = NAN, logH = NAN, logP = NAN;
static int logRssi = 0;
static bool logHaveRssi = false;

static bool runWake(const char *wake, bool publishAsDiag) {
    JsonDocument state;
    bool timer = strcmp(wake, "timer") == 0;
    state["fw"] = FW;
    esp_reset_reason_t rr = esp_reset_reason();
    state["reset_cause"] = resetCauseName(rr);
    state["wake"] = wake;

    // 1. Battery before the radio starts, so it reads near rest.
    float vbat = readBattery();
    logVbat = vbat;
    state["battery_v"] = serialized(String(vbat, 3));

    // 2. What happened last time.
    if (rtcOk) {
        int prev = rtcGet(RTC_ALARM_MIN);
        if (prev >= 0 && (prev & 0x07) != ST_NONE && (prev & 0x07) != ST_DONE) state["last_fault"] = stageName(prev & 0x07);
        int sec = rtcGet(RTC_SECONDS);
        if (sec >= 0 && (sec & 0x80)) {
            state["rtc_power_lost"] = true;
            rtcSet(RTC_SECONDS, sec & 0x7F);
            if (prefs.getBool("clk", false)) prefs.putBool("clk", false);
        }
        if (rtcConfigure(intervalMin, state["rtc_power_lost"].is<bool>())) state["rtc_reconfigured"] = true;
        rtcClearFlags();
        rtcSetStage(ST_BOOT);
    } else {
        state["rtc_missing"] = true;
    }
    String lastErr = prefs.getString("err", "");
    if (lastErr.length()) state["last_error"] = lastErr;

    if (vbat > 1.0f && vbat < lowBatteryV && !publishAsDiag) {
        LOGF("battery %.2f V is below LOW_BATTERY_V, skipping this wake\n", vbat);
        return true;
    }

    // 3. Start the radio, then read the sensors while it associates.
    rtcSetStage(ST_SENSORS);
    bool sht = shtStart();
    bool bmp = bmpStart();
    uint32_t tSensors = millis();
    rtcSetStage(ST_WIFI);
    // With no network for three wakes running, only every eighth wake tries
    // again. The rest log to the card and switch off, which is cheap.
    int fails = prefs.getUChar("fails", 0);
    bool tryWifi = !timer || publishAsDiag || fails < 3 || wakeCount == 0;
    if (tryWifi) wifiStart();
    while (millis() - tSensors < 15) delay(1);
    float t = NAN, h = NAN, bt = NAN, p = NAN;
    sht = sht && shtRead(t, h);
    bmp = bmp && bmpRead(bt, p);
    logT = sht ? t + tempOffset : (bmp ? bt + tempOffset : NAN);
    logH = sht ? h : NAN;
    logP = bmp ? p : NAN;
    sdMount(!timer || publishAsDiag || wakeCount == 0);
    if (!tryWifi) {
        LOGF("offline: %d failed wakes, not trying WiFi this time\n", fails);
        return false;
    }
    bool up = wifiWait();
    if (sht) {
        state["temperature"] = serialized(String(t + tempOffset, 2));
        state["humidity"] = serialized(String(h, 1));
    } else if (bmp) {
        state["temperature"] = serialized(String(bt + tempOffset, 2));
    }
    if (bmp) state["pressure"] = serialized(String(p, 2));
    if (!sht || !bmp) state["sensor_error"] = !sht && !bmp ? "sht40,bmp280" : (!sht ? "sht40" : "bmp280");

    if (!up) {
        if (fails < 255) prefs.putUChar("fails", fails + 1);
        saveError("wifi: timeout, status " + String(WiFi.status()));
        LOGF("wifi failed, status %d\n", WiFi.status());
        return false;
    }
    if (fails) prefs.putUChar("fails", 0);
    logRssi = WiFi.RSSI();
    logHaveRssi = true;
    state["rssi"] = logRssi;
    if (sdOk) {
        state["sd"] = 1;
        state["sd_log_kb"] = sdLogKb;
        if (sdTotalMb >= 0) {
            state["sd_total_mb"] = sdTotalMb;
            state["sd_used_mb"] = sdUsedMb;
        }
    } else {
        state["sd"] = 0;
        state["sd_error"] = sdError;
    }
    // The card log needs real timestamps. Set the clock when it has never been
    // set, and again on any wake that isn't a timer wake.
    if (rtcOk && (!timer || !prefs.getBool("clk", false))) {
        if (!rtcSyncClock()) state["clock_error"] = "ntp";
    }
    String clock = rtcTime();
    if (clock.length()) state["time"] = clock;
    state["wifi_ms"] = wifiMs;
    state["wifi_fast"] = wifiCached;
    // Waking from deep sleep means the latch could not cut power last time, and
    // only USB does that. A PC on the port shows up as a connected host too.
    state["usb"] = (rr == ESP_RST_DEEPSLEEP || HWCDC::isConnected()) ? 1 : 0;

    // 4. MQTT.
    rtcSetStage(ST_MQTT);
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char uidBuf[24];
    snprintf(uidBuf, sizeof uidBuf, "capsule_%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    String uid = uidBuf;
    std::string base = MQTT_TOPIC;
    if (!mqttConnect(uidBuf)) {
        saveError("mqtt: connect failed");
        LOGF("mqtt connect failed\n");
        return false;
    }
    feed();
    String changed, err;
    std::string setPayload;
    if (mqttFetchRetained(base + "/set", setPayload)) {
        changed = applyRemoteConfig(setPayload, err);
        if (err.length()) state["config_error"] = err;
    }
    if (changed.length()) {
        JsonArray a = state["config_changed"].to<JsonArray>();
        int from = 0;
        while (from < (int)changed.length()) {
            int comma = changed.indexOf(',', from);
            if (comma < 0) comma = changed.length();
            a.add(changed.substring(from, comma));
            from = comma + 1;
        }
        if (rtcOk) rtcConfigure(intervalMin);  // applies from this sleep
    }
    state["interval_min"] = intervalMin;
    state["pm_every_n"] = 0;  // no particulate sensor; the dashboard reads 0 as "PM off"
    feed();

    bool ok = true;
    if (haDiscovery && !publishAsDiag && (strcmp(wake, "timer") != 0 || changed.length())) ok = publishDiscovery(uid, base);
    state["awake_ms"] = millis();
    std::string out;
    serializeJson(state, out);
    ok = ok && mqttPublish(base + (publishAsDiag ? "/diag" : "/state"), out);
    mqttClose();
    LOGF("%s %s\n", ok ? "published" : "publish FAILED", out.c_str());
    if (!ok) {
        saveError("mqtt: publish not acknowledged");
        return false;
    }
    if (lastErr.length()) prefs.remove("err");
    return true;
}

static String num(float v, int digits) {
    return isnan(v) ? String("") : String(v, digits);
}

static String logLine(const char *wake, bool sent) {
    return rtcTime() + "," + wake + "," + num(logVbat, 3) + "," + num(logT, 2) + "," + num(logH, 1) + "," + num(logP, 2) + "," +
           (logHaveRssi ? String(logRssi) : String("")) + "," + String(millis()) + "," + (sent ? "1" : "0");
}

void setup() {
    // First thing: take over the power latch from the RTC INT line or the button.
    pinMode(PIN_HOLD, OUTPUT);
    digitalWrite(PIN_HOLD, HIGH);
    pinMode(PIN_WAKE_BTN, INPUT_PULLUP);
    pinMode(PIN_BOOT_BTN, INPUT_PULLUP);

    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);  // never block on a serial port nobody is reading
    prefs.begin("capsule", false);
    loadOverrides();

    Wire.begin(PIN_INT_SDA, PIN_INT_SCL, 400000);
    Wire1.begin(PIN_EXT_SDA, PIN_EXT_SCL, 100000);
    Wire.setTimeOut(50);
    Wire1.setTimeOut(50);
    rtcOk = rtcGet(RTC_CTRL2) >= 0;
    rtcLoadCount();

    bool timerWake = rtcOk && rtcTimerFlag();
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    bool button = digitalRead(PIN_WAKE_BTN) == LOW || cause == ESP_SLEEP_WAKEUP_EXT0;
    const char *wake = cause == ESP_SLEEP_WAKEUP_TIMER || timerWake ? "timer" : (button ? "button" : "power");

#if DIAG
    uint32_t t0 = millis();
    while (!Serial && millis() - t0 < 5000) delay(50);
    report();
    rtcTimerTest();
    bool ok = runWake(wake, true);
    rtcSetStage(ST_DONE);
    LOGF("SD log line: %s\n", sdAppend(logLine(wake, ok)) ? "written" : "NOT written");
    LOGF("wake cycle: %s, wifi %lu ms (%s), total %lu ms\n", ok ? "ok" : "FAILED", (unsigned long)wifiMs,
         wifiCached ? "cached AP" : "scan", (unsigned long)millis());
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    led(0, 12, 0);
    for (;;) {
        delay(10000);
        report();
    }
#else
    // Maintenance mode: hold WAKE for 3 s at power-on. Stays awake with the
    // serial port up and no watchdog, for up to 10 minutes.
    if (digitalRead(PIN_WAKE_BTN) == LOW) {
        uint32_t t = millis();
        while (digitalRead(PIN_WAKE_BTN) == LOW && millis() - t < 3000) delay(20);
        if (digitalRead(PIN_WAKE_BTN) == LOW) {
            led(12, 12, 12);
            if (rtcOk) {
                rtcConfigure(intervalMin);
                rtcClearFlags();
                rtcSetStage(ST_DONE);
            }
            while (digitalRead(PIN_WAKE_BTN) == LOW) delay(20);
            uint32_t start = millis(), last = 0;
            while (millis() - start < 600000UL && digitalRead(PIN_WAKE_BTN) == HIGH) {
                if (millis() - last > 10000 || !last) {
                    last = millis();
                    report();
                    LOGF("maintenance mode: press WAKE to leave\n");
                }
                delay(50);
            }
            led(0, 0, 0);
            shutdown(false);
        }
    }

    esp_task_wdt_init(8, true);
    esp_task_wdt_add(NULL);
    wdtOn = true;
    esp_timer_handle_t backstop;
    esp_timer_create_args_t args = {};
    args.callback = hardStop;
    args.name = "backstop";
    esp_timer_create(&args, &backstop);
    esp_timer_start_once(backstop, (uint64_t)MAX_AWAKE_S * 1000000ULL);

    bool sent = runWake(wake, false);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    sdAppend(logLine(wake, sent));
    rtcSaveNextCount();
    // A fresh plug-in or a G0 press gets the reflash window. Timer wakes don't.
    shutdown(strcmp(wake, "timer") != 0);
#endif
}

void loop() {}

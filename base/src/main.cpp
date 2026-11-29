// Base station: takes messages from an HTTP API (and USB serial), sends them
// to pagers over LoRa, retries until an ACK arrives, tracks delivered/read
// state, and shows it on the OLED.
//
// WiFi: with no saved network, when the saved one does not connect within
// 30 s, or after holding PRG for 3 s, the base opens its own open access
// point (name on the OLED) with a captive portal to /setup. Holding PRG for
// 10 s also clears the API token. All settings live in NVS.
//
// HTTP:
//   GET  /               send form and message log
//   GET  /setup          WiFi, radio frequency scan, key, base settings
//   POST /api/send       {"text": "...", "to": "Маша" or "1A2B"}; without "to" (or "") it is a broadcast
//   GET  /api/messages   recent messages with their state
//   GET  /api/pagers     pagers heard so far, with names
//   GET  /api/status     base ID, IP, queue length, time
//   GET  /api/settings   all settings (WiFi password excluded)
//   POST /api/settings   any subset of: wifi_ssid, wifi_pass, freq (MHz), mode,
//                        power (dBm), key, hostname, timezone, api_token
//   GET  /api/wifi/scan  nearby WiFi networks
//   POST /api/scan       start a scan of 863-870 MHz; GET /api/scan for results
//   POST /api/time       {"unix_ms": ...}: set the clock from the browser (no internet)
//   POST /api/reboot
// With an API token set, /api/* needs "Authorization: Bearer <token>".
//
// Serial: "hello" broadcasts, "@1A2B hello" or "@Маша hello" goes to one pager.
//
// Optional BME280 on I2C (GPIO 2 SDA / 3 SCL, or on the OLED bus 17/18):
// found at boot, then temperature, humidity and pressure go to all pagers
// every 10 minutes. Wiring: docs/bme280-wiring.svg.

#include <Adafruit_BME280.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <RadioLib.h>
#include <SPI.h>
#include <U8g2lib.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_sntp.h>
#include <sys/time.h>

#include "pager_proto.h"
#include "web_page.h"

namespace {

// Heltec Wireless Stick V3 pins (same as WiFi LoRa 32 V3)
constexpr int kLoraNss = 8, kLoraSck = 9, kLoraMosi = 10, kLoraMiso = 11;
constexpr int kLoraRst = 12, kLoraBusy = 13, kLoraDio1 = 14;
constexpr int kOledSda = 17, kOledScl = 18, kOledRst = 21;
constexpr int kVext = 36;  // active low: powers the OLED
constexpr int kLed = 35;
constexpr int kPrgButton = 0;  // active low
// Second I2C bus for sensors: the SDA/SCL pins Heltec assigns on the Wireless
// Stick V3 family header.
constexpr int kSensorSda = 2, kSensorScl = 3;

// After a message, wait for the pager's ACK airtime (ackSlotMs) plus this.
constexpr uint32_t kAckMarginMs = 3000;
constexpr int kMaxTries = 3;
constexpr int kLogSize = 16;              // ring of recent messages, indexed by seq
constexpr int kMaxQueued = kLogSize / 2;  // so queued entries are never overwritten
constexpr int kMaxPagers = 16;
// The scan steps through the whole band in 125 kHz channels on a grid that
// contains the default 869.525 MHz.
constexpr uint32_t kScanStepKHz = 125;
constexpr uint32_t kScanStartKHz =
    pager::kDefaultFreqKHz - (pager::kDefaultFreqKHz - pager::kFreqMinKHz) / kScanStepKHz * kScanStepKHz;
constexpr int kScanCount = (pager::kFreqMaxKHz - kScanStartKHz) / kScanStepKHz + 1;
constexpr uint32_t kScanRssiMs = 300;  // per frequency: noise level
constexpr uint32_t kScanCadMs = 300;   // per frequency: LoRa preamble detection
inline uint32_t scanFreqKHz(int i) { return kScanStartKHz + i * kScanStepKHz; }

constexpr uint32_t kStaConnectMs = 30000;     // give up on the saved network after this
constexpr uint32_t kStaRetryMs = 5 * 60000;   // retry it from AP mode while nobody is on the AP
// ...and this often even with someone on the AP: a phone that auto-joins
// the AP must not keep the base offline after a power cut.
constexpr uint32_t kStaRetryForcedMs = 15 * 60000;
constexpr uint32_t kApLingerMs = 60000;       // keep the AP after STA connects, to show the new IP
constexpr uint32_t kPrgHoldMs = 3000;
constexpr uint32_t kPrgResetMs = 10000;  // clears the API token
constexpr uint32_t kEnvEveryMs = 10 * 60000;
constexpr uint32_t kEnvFirstMs = 20000;  // first reading after boot

SPIClass loraSpi(FSPI);
SX1262 radio = new Module(kLoraNss, kLoraDio1, kLoraRst, kLoraBusy, loraSpi);
// Wireless Stick V3: 0.49" 64x32 SSD1306
U8G2_SSD1306_64X32_1F_F_HW_I2C oled(U8G2_R0, kOledRst, kOledScl, kOledSda);
WebServer server(80);
DNSServer dns;
Preferences prefs;
pager::Cipher cipher;
Adafruit_BME280 bme;

// What the sensor probe found, and the last reading.
struct {
    bool present = false;
    uint8_t chipId = 0;  // 0x60 BME280, 0x58 BMP280 (no humidity, not supported)
    uint8_t addr = 0;
    const char* bus = "";
    float tempC = NAN, humidity = NAN, pressureHpa = NAN;
    uint32_t nextSend = kEnvFirstMs;
} env;

volatile bool radioIrq = false;
uint16_t myId;
uint16_t txSeq = 0;

// Everything the user can change, kept in NVS.
struct {
    uint32_t freqKHz = pager::kDefaultFreqKHz;
    int mode = pager::kDefaultMode;
    int power = pager::kDefaultTxPowerDbm;
    bool keySet = false;  // false: pager::kDefaultKey
    uint8_t key[pager::kKeyLen] = {};
    String wifiSsid;
    String wifiPass;
    String hostname = "pager-base";
    String timezone = "MSK-3";
    String apiToken;  // empty: API open on the LAN and on the setup AP
} cfg;

// WiFi: STA to the saved network, AP for setup, or both while switching.
enum class Net { Connecting, Online, ApOnly, ApTrying, ApLinger };
Net net = Net::Connecting;
uint32_t netSince = 0;     // when the current Net state began
uint32_t lastStaTry = 0;
char apSsid[24];
bool reconnectRequested = false;  // set by /api/settings, handled in loop()
bool rebootRequested = false;

enum class State : uint8_t { Empty, Queued, Sending, Delivered, Read, Failed };

const char* stateName(State s) {
    switch (s) {
        case State::Queued: return "queued";
        case State::Sending: return "sending";
        case State::Delivered: return "delivered";
        case State::Read: return "read";
        case State::Failed: return "failed";
        default: return "empty";
    }
}

struct Outgoing {
    State state = State::Empty;
    uint16_t seq = 0;
    uint16_t dst = 0;
    uint16_t ackFrom = 0;
    int16_t rssi = 0;
    int tries = 0;
    uint32_t deadline = 0;
    char text[pager::kMaxPayload + 1] = {};
};

Outgoing msgLog[kLogSize];
Outgoing* current = nullptr;  // the message on air, waiting for ACK
uint32_t holdUntil = 0;       // after a broadcast, other pagers may still be busy ACKing

// Pagers we have heard. Names arrive with TIMEREQ and are kept in flash.
struct PagerInfo {
    uint16_t id = 0;
    char name[pager::kMaxName + 1] = "";
    int16_t rssi = 0;
    uint32_t lastSeenMs = 0;
    bool seen = false;  // heard since boot
};
PagerInfo pagers[kMaxPagers];
// NVS writes are deferred and rate-limited so a burst of packets from new
// IDs cannot wear out the flash.
bool pagersDirty = false;
uint32_t lastPagersSave = 0;
constexpr uint32_t kPagersSaveMs = 60000;

// Answer to a pager's TIMEREQ, sent in a random slot so two bases do not collide.
struct {
    bool pending = false;
    uint16_t dst = 0;
    uint32_t at = 0;
} timeReply;

struct ScanResult {
    float rssiAvg = 0;
    float rssiMax = -200;
    int cadTries = 0;
    int cadHits = 0;
};
enum class ScanState { Idle, Queued, Running, Done };
ScanState scanState = ScanState::Idle;
int scanChannelNow = -1;
ScanResult scanResults[kScanCount];

// Copies at most cap-1 bytes without splitting a UTF-8 character.
void copyUtf8(char* dst, size_t cap, const char* src) {
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && (src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

char status[24] = "";
char lastEvent[24] = "";
String serialLine;

void IRAM_ATTR onRadioIrq() { radioIrq = true; }

Outgoing* findBySeq(uint16_t seq) {
    Outgoing& m = msgLog[seq % kLogSize];
    return (m.state != State::Empty && m.seq == seq) ? &m : nullptr;
}

int queuedCount() {
    int n = 0;
    for (auto& m : msgLog) n += (m.state == State::Queued || m.state == State::Sending);
    return n;
}

bool apActive() { return net == Net::ApOnly || net == Net::ApTrying || net == Net::ApLinger; }

// ---- Pager names ----

PagerInfo* findPager(uint16_t id) {
    for (auto& p : pagers) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

int countPagersNamed(const char* name, PagerInfo** first) {
    int n = 0;
    *first = nullptr;
    if (!*name) return 0;
    for (auto& p : pagers) {
        if (p.id && strcmp(p.name, name) == 0) {
            if (!n) *first = &p;
            n++;
        }
    }
    return n;
}

struct StoredPager {
    uint16_t id;
    char name[pager::kMaxName + 1];
};

// Only named pagers are kept; unnamed ones are rediscovered from traffic.
void savePagers() {
    StoredPager stored[kMaxPagers] = {};
    for (int i = 0, j = 0; i < kMaxPagers; i++) {
        if (!pagers[i].id || !pagers[i].name[0]) continue;
        stored[j].id = pagers[i].id;
        memcpy(stored[j].name, pagers[i].name, sizeof(stored[j].name));
        j++;
    }
    prefs.putBytes("pagers", stored, sizeof(stored));
    pagersDirty = false;
    lastPagersSave = millis();
}

void loadPagers() {
    StoredPager stored[kMaxPagers] = {};
    if (prefs.getBytes("pagers", stored, sizeof(stored)) != sizeof(stored)) return;
    for (int i = 0; i < kMaxPagers; i++) {
        pagers[i].id = stored[i].id;
        memcpy(pagers[i].name, stored[i].name, sizeof(pagers[i].name));
        pagers[i].name[pager::kMaxName] = 0;
    }
}

// Records that a pager was heard; name is null unless the packet carries one.
void notePager(uint16_t id, int16_t rssi, const char* name) {
    PagerInfo* p = findPager(id);
    if (!p) {
        // New pager: take a free slot, or the one heard least recently.
        p = &pagers[0];
        for (auto& q : pagers) {
            if (!q.id) {
                p = &q;
                break;
            }
            if (!q.seen || (p->seen && (int32_t)(q.lastSeenMs - p->lastSeenMs) < 0)) p = &q;
        }
        if (p->name[0]) pagersDirty = true;  // a named pager is pushed out
        *p = PagerInfo{};
        p->id = id;
    }
    p->rssi = rssi;
    p->lastSeenMs = millis();
    p->seen = true;
    if (name) {
        char clipped[sizeof(p->name)];
        copyUtf8(clipped, sizeof(clipped), name);
        if (strcmp(p->name, clipped) != 0) {
            memcpy(p->name, clipped, sizeof(clipped));
            pagersDirty = true;
        }
    }
}

enum class Resolve { Ok, Unknown, Ambiguous };

// "Маша", "1A2B" -> id. Names win over hex, so a pager called "abcd" works.
Resolve resolvePager(const char* s, uint16_t& out) {
    PagerInfo* p;
    int named = countPagersNamed(s, &p);
    if (named > 1) return Resolve::Ambiguous;
    if (named == 1) {
        out = p->id;
        return Resolve::Ok;
    }
    size_t n = strlen(s);
    if (n == 0 || n > 4) return Resolve::Unknown;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i])) return Resolve::Unknown;
    }
    out = strtoul(s, nullptr, 16);
    return Resolve::Ok;
}

const char* pagerName(uint16_t id) {
    PagerInfo* p = findPager(id);
    return p && p->name[0] ? p->name : nullptr;
}

// Where the clock came from; NTP overrides a browser setting when it syncs.
const char* volatile timeSource = "none";
void onNtpSync(struct timeval*) { timeSource = "ntp"; }

// ---- Settings ----

void loadSettings() {
    cfg.freqKHz = prefs.getUInt("freq_khz", pager::kDefaultFreqKHz);
    if (!pager::validFreq(cfg.freqKHz)) cfg.freqKHz = pager::kDefaultFreqKHz;
    cfg.power = prefs.getInt("power", pager::kDefaultTxPowerDbm);
    if (!pager::validPower(cfg.power)) cfg.power = pager::kDefaultTxPowerDbm;
    cfg.mode = prefs.getInt("mode", pager::kDefaultMode);
    if (cfg.mode < 0 || cfg.mode >= pager::kModeCount) cfg.mode = pager::kDefaultMode;
    cfg.keySet = prefs.getBytes("key", cfg.key, sizeof(cfg.key)) == sizeof(cfg.key);
    cfg.wifiSsid = prefs.getString("wifi_ssid", "");
    cfg.wifiPass = prefs.getString("wifi_pass", "");
    cfg.hostname = prefs.getString("hostname", "pager-base");
    cfg.timezone = prefs.getString("tz", "MSK-3");
    cfg.apiToken = prefs.getString("api_token", "");
}

void applyRadioConfig() {
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    radio.standby();
    pager::configureRadio(radio, cfg.freqKHz, cfg.mode, cfg.power);
}

void applyTimezone() {
    sntp_set_time_sync_notification_cb(onNtpSync);
    configTzTime(cfg.timezone.c_str(), "pool.ntp.org", "time.cloudflare.com");
}

// ---- Display ----

bool timeValid() { return time(nullptr) > 1700000000; }

int drawnMinute = -1;

// 64x32: four rows of 8 px, 12 characters each in the 5x8 font.
void draw() {
    char line[32];
    char clock[8] = "--:--";
    drawnMinute = -1;
    if (timeValid()) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        strftime(clock, sizeof(clock), "%H:%M", &lt);
        drawnMinute = lt.tm_hour * 60 + lt.tm_min;
    }

    oled.clearBuffer();
    // "12:34 869.525 р1" is 16 characters: the 4x6 font fits exactly. The ID
    // is in the AP name and on the web page.
    oled.setFont(u8g2_font_4x6_t_cyrillic);
    snprintf(line, sizeof(line), "%s %lu.%03lu р%d", clock, (unsigned long)(cfg.freqKHz / 1000),
             (unsigned long)(cfg.freqKHz % 1000), cfg.mode);
    oled.setCursor(0, 6);
    oled.print(line);

    // The 4x6 font fits 16 characters: enough for an IP or the AP name.
    oled.setFont(u8g2_font_4x6_t_cyrillic);
    if (apActive()) {
        // AP name, address.
        oled.setCursor(0, 15);
        oled.print(apSsid);
        oled.setCursor(0, 23);
        oled.print("без пароля");
        oled.setCursor(0, 31);
        oled.print(net == Net::ApLinger ? WiFi.localIP().toString() : WiFi.softAPIP().toString());
        oled.sendBuffer();
        return;
    }
    oled.setCursor(0, 15);
    if (WiFi.status() == WL_CONNECTED) {
        oled.print(WiFi.localIP().toString());
    } else {
        oled.print("WiFi: подключение");
    }

    oled.setFont(u8g2_font_5x8_t_cyrillic);
    oled.setCursor(0, 23);
    oled.print(status);
    oled.setCursor(0, 31);
    oled.print(lastEvent);
    oled.sendBuffer();
}

void splash(const char* step) {
    oled.clearBuffer();
    oled.setFont(u8g2_font_5x8_t_cyrillic);
    oled.setCursor(0, 7);
    oled.print("LoRa база");
    oled.setCursor(0, 19);
    oled.print("Загрузка...");
    oled.setCursor(0, 31);
    oled.print(step);
    oled.sendBuffer();
}

// ---- WiFi ----

void setNet(Net n) {
    net = n;
    netSince = millis();
    draw();
}

void startSta() {
    lastStaTry = millis();
    WiFi.setAutoReconnect(true);
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
}

void startAp() {
    WiFi.mode(WIFI_AP_STA);
    // Open on request: it is up only during setup. An API token, if set,
    // still guards it.
    WiFi.softAP(apSsid);
    dns.start(53, "*", WiFi.softAPIP());  // captive portal: every name -> us
    Serial.printf("AP %s up at %s\n", apSsid, WiFi.softAPIP().toString().c_str());
}

void stopAp() {
    dns.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
}

// While the AP is up, an STA that keeps retrying hops channels and drops the
// phone off the AP. So retries happen only on request or when the AP is idle.
void stopStaRetries() {
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
}

void enterApMode() {
    if (!apActive()) startAp();
    stopStaRetries();
    setNet(Net::ApOnly);
}

void netLoop() {
    bool connected = WiFi.status() == WL_CONNECTED;
    uint32_t inState = millis() - netSince;

    switch (net) {
        case Net::Connecting:
            if (connected) {
                setNet(Net::Online);
            } else if (inState > kStaConnectMs) {
                enterApMode();
            }
            break;
        case Net::Online:
            if (!connected && inState > kStaConnectMs) {
                // Lost the network for a while; the driver keeps retrying.
                // NOTE: no AP here; hold PRG to open it.
                netSince = millis();
                draw();
            }
            break;
        case Net::ApOnly:
            if (!cfg.wifiSsid.isEmpty() &&
                ((WiFi.softAPgetStationNum() == 0 && millis() - lastStaTry > kStaRetryMs) ||
                 millis() - lastStaTry > kStaRetryForcedMs)) {
                startSta();
                setNet(Net::ApTrying);
            }
            break;
        case Net::ApTrying:
            if (connected) {
                Serial.printf("WiFi up: http://%s/\n", WiFi.localIP().toString().c_str());
                setNet(Net::ApLinger);
            } else if (inState > kStaConnectMs) {
                stopStaRetries();
                setNet(Net::ApOnly);
            }
            break;
        case Net::ApLinger:
            if (inState > kApLingerMs) {
                stopAp();
                WiFi.setAutoReconnect(true);
                setNet(Net::Online);
            }
            break;
    }

    if (reconnectRequested) {
        reconnectRequested = false;
        if (cfg.wifiSsid.isEmpty()) {
            enterApMode();
        } else {
            if (!apActive()) startAp();  // keep a way back if the new password is wrong
            startSta();
            setNet(Net::ApTrying);
        }
    }

    // Hold PRG for 3 s to open the AP, 10 s to also clear a forgotten
    // token. (Holding it at power-on would enter the ESP32 ROM bootloader.)
    static uint32_t prgDown = 0;
    static bool tokenCleared = false;
    if (digitalRead(kPrgButton) == LOW) {
        if (!prgDown) prgDown = millis();
        if (millis() - prgDown > kPrgHoldMs && net != Net::ApOnly) enterApMode();
        if (millis() - prgDown > kPrgResetMs && !tokenCleared) {
            tokenCleared = true;
            cfg.apiToken = "";
            prefs.remove("api_token");
            snprintf(status, sizeof(status), "токен сброшен");
            Serial.println("API token cleared");
            // The AP screen has no status row; confirm with three flashes.
            for (int i = 0; i < 3; i++) {
                digitalWrite(kLed, HIGH);
                delay(150);
                digitalWrite(kLed, LOW);
                delay(150);
            }
            draw();
        }
    } else {
        prgDown = 0;
        tokenCleared = false;
    }

    if (apActive()) dns.processNextRequest();
}

// ---- Sensor ----

uint8_t readChipId(TwoWire& w, uint8_t addr) {
    w.beginTransmission(addr);
    w.write(0xD0);  // BME280/BMP280 chip ID register
    if (w.endTransmission(false) != 0) return 0;
    if (w.requestFrom(addr, (uint8_t)1) != 1) return 0;
    return w.read();
}

// Looks for a BME280 at 0x76/0x77 on the sensor bus, then on the OLED bus.
void probeSensor() {
    struct Bus {
        TwoWire* wire;
        const char* name;
    } buses[] = {{&Wire1, "GPIO2/3"}, {&Wire, "OLED 17/18"}};
    for (auto& b : buses) {
        for (uint8_t addr : {0x76, 0x77}) {
            uint8_t id = readChipId(*b.wire, addr);
            if (!id) continue;
            env.chipId = id;
            env.addr = addr;
            env.bus = b.name;
            if (id == 0x60 && bme.begin(addr, b.wire)) {
                // Forced mode: one measurement per read, so the chip does not
                // warm itself up between readings.
                bme.setSampling(Adafruit_BME280::MODE_FORCED, Adafruit_BME280::SAMPLING_X1,
                                Adafruit_BME280::SAMPLING_X1, Adafruit_BME280::SAMPLING_X1,
                                Adafruit_BME280::FILTER_OFF);
                env.present = true;
            }
            Serial.printf("sensor 0x%02X at 0x%02X on %s%s\n", id, addr, b.name,
                          env.present ? "" : " (not a BME280, ignored)");
            return;
        }
    }
    Serial.println("no BME280 found");
}

bool readSensor() {
    if (!env.present || !bme.takeForcedMeasurement()) return false;
    env.tempC = bme.readTemperature();
    env.humidity = bme.readHumidity();
    env.pressureHpa = bme.readPressure() / 100.0f;
    return !isnan(env.tempC) && !isnan(env.pressureHpa);
}

// ---- Radio ----

void listen() { radio.startReceive(); }

void radioSend(const pager::Packet& pkt) {
    uint8_t buf[pager::kMaxPacket];
    size_t n = cipher.seal(pkt, buf, sizeof(buf));
    radio.clearDio1Action();
    digitalWrite(kLed, HIGH);
    int16_t st = radio.transmit(buf, n);
    digitalWrite(kLed, LOW);
    radio.setDio1Action(onRadioIrq);
    if (st != RADIOLIB_ERR_NONE) Serial.printf("tx failed: %d\n", st);
}

int16_t utcOffsetMinutes(time_t now) {
    struct tm lt;
    localtime_r(&now, &lt);
    char z[8];
    strftime(z, sizeof(z), "%z", &lt);  // "+0300"
    int v = atoi(z + 1);
    int mins = (v / 100) * 60 + v % 100;
    return z[0] == '-' ? -mins : mins;
}

// Broadcast, so a second pager that asked meanwhile gets it too.
void sendTime() {
    pager::Packet pkt{};
    pkt.type = pager::Type::Time;
    pkt.dst = pager::kBroadcast;
    pkt.src = myId;
    pkt.nonce = esp_random();
    pkt.len = pager::kTimePayloadLen;
    size_t n = pager::kHeaderLen + pkt.len + pager::kMicLen;

    // Stamp the moment the packet ends, when the pager reads its clock.
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    uint64_t ms = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000 + radio.getTimeOnAir(n) / 1000;
    time_t sec = ms / 1000;
    pager::put32(pkt.payload, sec);
    pager::put16(pkt.payload + 4, (uint16_t)utcOffsetMinutes(sec));
    pager::put16(pkt.payload + 6, ms % 1000);
    radioSend(pkt);

    snprintf(lastEvent, sizeof(lastEvent), "время>%04X", timeReply.dst);
    Serial.println(lastEvent);
    draw();
    listen();
}

// Broadcast, no ACK: a lost reading is replaced 10 minutes later.
void sendEnv() {
    pager::Packet pkt{};
    pkt.type = pager::Type::Env;
    pkt.dst = pager::kBroadcast;
    pkt.src = myId;
    pkt.nonce = esp_random();
    pkt.len = pager::kEnvPayloadLen;
    pager::put16(pkt.payload, (uint16_t)(int16_t)lroundf(env.tempC * 10));
    uint16_t hum = isnan(env.humidity) ? pager::kNoHumidity : (uint16_t)lroundf(env.humidity * 10);
    pager::put16(pkt.payload + 2, hum);
    pager::put16(pkt.payload + 4, (uint16_t)lroundf(env.pressureHpa * 10));
    radioSend(pkt);
    Serial.printf("env %.1f C %.1f %% %.1f hPa sent\n", env.tempC, env.humidity, env.pressureHpa);
    listen();
}

void transmit(Outgoing& m) {
    pager::Packet pkt{};
    pkt.type = pager::Type::Msg;
    pkt.dst = m.dst;
    pkt.src = myId;
    pkt.seq = m.seq;
    pkt.nonce = esp_random();
    pkt.len = strlen(m.text);
    memcpy(pkt.payload, m.text, pkt.len);
    // NOTE: transmit() blocks for ~1.2 s and the web server stalls meanwhile.
    // startTransmit() plus the TX-done IRQ would avoid that.
    radioSend(pkt);

    m.state = State::Sending;
    m.tries++;
    // Pagers ACK a broadcast in random slots, so wait for the last slot.
    // Jitter keeps two colliding senders from colliding again on every retry.
    uint32_t slot = pager::ackSlotMs(radio);
    uint32_t wait = slot + kAckMarginMs + esp_random() % 1500;
    if (m.dst == pager::kBroadcast) wait += (pager::kBroadcastAckSlots - 1) * slot;
    m.deadline = millis() + wait;
    snprintf(status, sizeof(status), "#%03u TX %d/%d", m.seq % 1000, m.tries, kMaxTries);
    Serial.println(status);
    draw();
    listen();
}

// Returns the seq, or 0 when the queue is full.
uint16_t enqueue(uint16_t dst, const char* text) {
    if (queuedCount() >= kMaxQueued) return 0;

    uint16_t seq = ++txSeq;
    if (seq == 0) seq = ++txSeq;  // 0 means "rejected" to callers

    Outgoing& m = msgLog[seq % kLogSize];
    m = Outgoing{};
    m.state = State::Queued;
    m.seq = seq;
    m.dst = dst;
    copyUtf8(m.text, sizeof(m.text), text);
    return seq;
}

void startNext() {
    if (current || (int32_t)(millis() - holdUntil) < 0) return;
    Outgoing* next = nullptr;
    for (auto& m : msgLog) {
        if (m.state == State::Queued && (!next || (int16_t)(m.seq - next->seq) < 0)) next = &m;
    }
    if (next) {
        current = next;
        transmit(*current);
    }
}

void handlePacket() {
    uint8_t buf[256];  // a foreign LoRa packet can be up to 255 bytes
    size_t n = radio.getPacketLength();
    if (n > sizeof(buf)) n = sizeof(buf);
    if (radio.readData(buf, n) != RADIOLIB_ERR_NONE) return;

    pager::Packet pkt;
    if (!cipher.open(buf, n, pkt)) return;
    int16_t rssi = radio.getRSSI();

    if (pkt.type == pager::Type::TimeReq) {
        notePager(pkt.src, rssi, (const char*)pkt.payload);
        if (timeValid() && !timeReply.pending) {
            timeReply.pending = true;
            timeReply.dst = pkt.src;
            timeReply.at = millis() + (esp_random() % pager::kBroadcastAckSlots) * pager::ackSlotMs(radio);
        }
        return;
    }
    if (pkt.dst != myId) return;
    if (pkt.type == pager::Type::Ack || pkt.type == pager::Type::Read) notePager(pkt.src, rssi, nullptr);

    Outgoing* m = findBySeq(pkt.seq);
    if (m && m->dst != pager::kBroadcast && m->dst != pkt.src) m = nullptr;  // not the addressee
    const char* who = pagerName(pkt.src);
    char whoBuf[8];
    if (!who) {
        snprintf(whoBuf, sizeof(whoBuf), "%04X", pkt.src);
        who = whoBuf;
    }
    switch (pkt.type) {
        case pager::Type::Ack:
            copyUtf8(lastEvent, 13, who);  // 12 bytes: one OLED row
            if (m && (m->state == State::Sending || m->state == State::Failed)) {
                // NOTE: a broadcast stops retrying on the first ACK from any pager
                m->state = State::Delivered;
                m->ackFrom = pkt.src;
                m->rssi = rssi;
                if (m == current) {
                    if (m->dst == pager::kBroadcast) holdUntil = m->deadline;
                    current = nullptr;
                }
                snprintf(status, sizeof(status), "#%03u доставл", pkt.seq % 1000);
            }
            break;
        case pager::Type::Read:
            copyUtf8(lastEvent, 13, who);
            if (m) {
                m->state = State::Read;
                m->ackFrom = pkt.src;
                m->rssi = rssi;
                if (m == current) current = nullptr;
                snprintf(status, sizeof(status), "#%03u прочит", pkt.seq % 1000);
            }
            break;
        default:
            return;
    }
    Serial.printf("%s: %s seq %u rssi %d snr %.1f\n", who, stateName(m ? m->state : State::Empty), pkt.seq,
                  rssi, radio.getSNR());
    draw();
}

void checkTimeout() {
    if (!current || (int32_t)(millis() - current->deadline) < 0) return;
    if (current->tries < kMaxTries) {
        transmit(*current);
    } else {
        current->state = State::Failed;
        snprintf(status, sizeof(status), "#%03u нет отв", current->seq % 1000);
        Serial.println(status);
        current = nullptr;
        draw();
    }
}

// ---- Channel scan ----

// Measures each 125 kHz channel of the band: average and peak RSSI while
// listening, then how often CAD sees a LoRa preamble at our SF. Takes about
// half a minute but keeps the web server answering.
void runScan() {
    scanState = ScanState::Running;
    for (int ch = 0; ch < kScanCount; ch++) {
        scanChannelNow = ch;
        ScanResult& r = scanResults[ch];
        r = ScanResult{};
        snprintf(status, sizeof(status), "скан %d/%d", ch + 1, kScanCount);
        draw();

        radio.standby();
        radio.setFrequency(pager::freqMHz(scanFreqKHz(ch)));
        radio.startReceive();
        double sum = 0;
        int samples = 0;
        uint32_t t0 = millis();
        while (millis() - t0 < kScanRssiMs) {
            float v = radio.getRSSI(false);
            sum += v;
            samples++;
            if (v > r.rssiMax) r.rssiMax = v;
            server.handleClient();
            if (apActive()) dns.processNextRequest();
            delay(10);
        }
        r.rssiAvg = samples ? sum / samples : 0;

        t0 = millis();
        while (millis() - t0 < kScanCadMs) {
            int16_t st = radio.scanChannel();
            r.cadTries++;
            if (st == RADIOLIB_LORA_DETECTED) r.cadHits++;
            server.handleClient();
            if (apActive()) dns.processNextRequest();
        }
    }
    scanChannelNow = -1;
    scanState = ScanState::Done;
    radio.standby();
    pager::configureRadio(radio, cfg.freqKHz, cfg.mode, cfg.power);
    radioIrq = false;
    snprintf(status, sizeof(status), "скан готов");
    draw();
    listen();
}

// ---- HTTP ----

bool viaAp() { return apActive() && server.client().localIP() == WiFi.softAPIP(); }

bool authorized() {
    if (cfg.apiToken.isEmpty()) return true;
    if (server.header("Authorization") == "Bearer " + cfg.apiToken) return true;
    server.send(401, "application/json", "{\"error\":\"unauthorized\"}");
    return false;
}

// Requiring application/json forces a CORS preflight, so a web page the
// user happens to open cannot post here with a plain HTML form.
bool readJsonBody(JsonDocument& req) {
    if (!server.header("Content-Type").startsWith("application/json")) {
        server.send(415, "application/json", "{\"error\":\"Content-Type must be application/json\"}");
        return false;
    }
    if (deserializeJson(req, server.arg("plain"))) {
        server.send(400, "application/json", "{\"error\":\"body must be JSON\"}");
        return false;
    }
    return true;
}

void sendJson(int code, JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    server.send(code, "application/json", out);
}

void sendError(int code, const char* msg) {
    JsonDocument doc;
    doc["error"] = msg;
    sendJson(code, doc);
}

void apiSend() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;

    const char* text = req["text"] | "";
    if (!*text) return sendError(400, "text is required");
    uint16_t dst = pager::kBroadcast;
    JsonVariant to = req["to"];
    if (!to.isNull() && !(to.is<const char*>() && !*to.as<const char*>())) {
        if (!to.is<const char*>()) return sendError(400, "to must be a string");
        Resolve r = resolvePager(to.as<const char*>(), dst);
        if (r == Resolve::Ambiguous) return sendError(409, "several pagers have this name; use the hex ID");
        if (r == Resolve::Unknown) return sendError(400, "to must be a known pager name or a hex ID like 1A2B");
    }

    uint16_t seq = enqueue(dst, text);
    if (!seq) return sendError(503, "queue full");
    JsonDocument resp;
    resp["seq"] = seq;
    resp["state"] = "queued";
    resp["truncated"] = strlen(text) > pager::kMaxPayload;
    sendJson(202, resp);
}

void putPager(JsonObject o, const char* idKey, const char* nameKey, uint16_t id) {
    char hex[8];
    snprintf(hex, sizeof(hex), "%04X", id);
    o[idKey] = hex;
    if (const char* name = pagerName(id)) o[nameKey] = name;
}

void apiMessages() {
    if (!authorized()) return;
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    // Newest first
    for (int i = 0; i < kLogSize; i++) {
        Outgoing* m = findBySeq(txSeq - i);
        if (!m) continue;
        JsonObject o = arr.add<JsonObject>();
        o["seq"] = m->seq;
        if (m->dst == pager::kBroadcast) {
            o["to"] = "all";
        } else {
            putPager(o, "to", "to_name", m->dst);
        }
        o["text"] = m->text;
        o["state"] = stateName(m->state);
        o["tries"] = m->tries;
        if (m->ackFrom) {
            putPager(o, "from_pager", "from_name", m->ackFrom);
            o["rssi"] = m->rssi;
        }
    }
    sendJson(200, doc);
}

void apiPagers() {
    if (!authorized()) return;
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (auto& p : pagers) {
        if (!p.id) continue;
        JsonObject o = arr.add<JsonObject>();
        putPager(o, "id", "name", p.id);
        if (p.seen) {
            o["rssi"] = p.rssi;
            o["seen_s_ago"] = (millis() - p.lastSeenMs) / 1000;
        }
    }
    sendJson(200, doc);
}

void apiStatus() {
    if (!authorized()) return;
    JsonDocument doc;
    char id[8];
    snprintf(id, sizeof(id), "%04X", myId);
    doc["id"] = id;
    doc["ip"] = WiFi.localIP().toString();
    doc["wifi_rssi"] = WiFi.RSSI();
    doc["queued"] = queuedCount();
    doc["uptime_s"] = millis() / 1000;
    doc["freq_mhz"] = pager::freqMHz(cfg.freqKHz);
    doc["power_dbm"] = cfg.power;
    doc["mode"] = cfg.mode;
    doc["mode_name"] = pager::modeName(cfg.mode);
    JsonObject s = doc["sensor"].to<JsonObject>();
    if (env.present) {
        s["type"] = "BME280";
        s["bus"] = env.bus;
        if (!isnan(env.tempC)) {
            s["temp_c"] = round(env.tempC * 10) / 10;
            s["humidity"] = round(env.humidity * 10) / 10;
            s["pressure_hpa"] = round(env.pressureHpa * 10) / 10;
        }
    } else if (env.chipId == 0x58) {
        s["type"] = "BMP280";
        s["error"] = "BMP280 has no humidity sensor and is not supported";
    } else {
        s["type"] = "none";
    }
    if (timeValid()) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
        doc["time"] = buf;
    }
    doc["time_source"] = timeSource;
    sendJson(200, doc);
}

void apiTime() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;
    JsonVariant v = req["unix_ms"];
    // 2023-11 .. 2036: catches seconds sent instead of milliseconds, and
    // stays clear of the 32-bit time_t limit in 2038.
    if (!v.is<double>() || v.as<double>() < 1.7e12 || v.as<double>() > 2.1e12) {
        return sendError(400, "unix_ms must be milliseconds since 1970");
    }
    uint64_t ms = (uint64_t)v.as<double>();
    struct timeval tv = {(time_t)(ms / 1000), (suseconds_t)((ms % 1000) * 1000)};
    settimeofday(&tv, nullptr);
    timeSource = "browser";
    draw();
    apiStatus();
}

void settingsJson(JsonDocument& doc) {
    static const char* netNames[] = {"connecting", "online", "ap", "ap_trying", "ap_linger"};
    doc["wifi_ssid"] = cfg.wifiSsid;
    doc["wifi_state"] = netNames[(int)net];
    doc["wifi_connected"] = WiFi.status() == WL_CONNECTED;
    doc["ip"] = WiFi.localIP().toString();
    doc["ap_ssid"] = apSsid;
    char freq[12];
    snprintf(freq, sizeof(freq), "%lu.%03lu", (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000));
    doc["freq"] = freq;  // string, so "869.525" does not come back as 869.5250000001
    doc["freq_min"] = pager::freqMHz(pager::kFreqMinKHz);
    doc["freq_max"] = pager::freqMHz(pager::kFreqMaxKHz);
    doc["power"] = cfg.power;
    doc["power_min"] = pager::kTxPowerMinDbm;
    doc["power_max"] = pager::kTxPowerMaxDbm;
    doc["mode"] = cfg.mode;
    JsonArray modes = doc["modes"].to<JsonArray>();
    for (int m = 0; m < pager::kModeCount; m++) {
        JsonObject o = modes.add<JsonObject>();
        o["name"] = pager::modeName(m);
        o["sf"] = pager::modeSF(m);
    }
    char key[2 * pager::kKeyLen + 1] = "";
    if (cfg.keySet) pager::formatKey(cfg.key, key);
    doc["key"] = key;
    doc["hostname"] = cfg.hostname;
    doc["timezone"] = cfg.timezone;
    doc["api_token_set"] = !cfg.apiToken.isEmpty();
}

void apiSettingsGet() {
    if (!authorized()) return;
    JsonDocument doc;
    settingsJson(doc);
    sendJson(200, doc);
}

// Validates everything first, then saves and applies, so a bad field
// changes nothing.
void apiSettingsPost() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;

    JsonVariant fq = req["freq"];
    JsonVariant md = req["mode"];
    JsonVariant pw = req["power"];
    JsonVariant k = req["key"];
    // The scan serves HTTP between measurements; retuning now would spoil it.
    if ((!fq.isNull() || !md.isNull() || !pw.isNull() || !k.isNull()) &&
        (scanState == ScanState::Queued || scanState == ScanState::Running)) {
        return sendError(409, "frequency scan in progress");
    }
    if (!md.isNull() && (!md.is<int>() || md.as<int>() < 0 || md.as<int>() >= pager::kModeCount)) {
        return sendError(400, "mode must be 0..3");
    }
    if (!pw.isNull() && (!pw.is<int>() || !pager::validPower(pw.as<int>()))) {
        return sendError(400, "power must be -9..22 dBm");
    }
    uint32_t freqKHz = cfg.freqKHz;
    if (!fq.isNull()) {
        // "869.525" or 869.525
        char buf[16];
        if (fq.is<const char*>()) {
            snprintf(buf, sizeof(buf), "%s", fq.as<const char*>());
        } else if (fq.is<float>()) {
            snprintf(buf, sizeof(buf), "%.3f", fq.as<float>());
        } else {
            buf[0] = 0;
        }
        if (!pager::parseFreqMHz(buf, freqKHz) || !pager::validFreq(freqKHz)) {
            return sendError(400, "freq must be in MHz within 863.063..869.937");
        }
    }
    uint8_t key[pager::kKeyLen];
    if (!k.isNull()) {
        if (!k.is<const char*>()) return sendError(400, "key must be a string");
        const char* s = k.as<const char*>();
        if (*s && !pager::parseKey(s, key)) return sendError(400, "key must be 32 hex digits, or empty for the default key");
    }
    for (const char* f : {"wifi_ssid", "wifi_pass", "hostname", "timezone", "api_token"}) {
        if (!req[f].isNull() && !req[f].is<const char*>()) return sendError(400, "text fields must be strings");
    }
    if (req["wifi_ssid"].is<const char*>() && strlen(req["wifi_ssid"].as<const char*>()) > 32) {
        return sendError(400, "wifi_ssid is longer than 32 bytes");
    }
    if (req["wifi_pass"].is<const char*>()) {
        size_t n = strlen(req["wifi_pass"].as<const char*>());
        if (n && (n < 8 || n > 64)) {
            return sendError(400, "wifi_pass must be 8..63 characters (or a 64-hex PSK), or empty for an open network");
        }
    }
    if (req["hostname"].is<const char*>()) {
        const char* h = req["hostname"].as<const char*>();
        size_t n = strlen(h);
        bool ok = n > 0 && n <= 32 && h[0] != '-' && h[n - 1] != '-';
        for (size_t i = 0; ok && i < n; i++) ok = isalnum((unsigned char)h[i]) || h[i] == '-';
        if (!ok) return sendError(400, "hostname: 1..32 of a-z, 0-9, -, not starting or ending with -");
    }
    if (req["timezone"].is<const char*>()) {
        size_t n = strlen(req["timezone"].as<const char*>());
        if (n == 0 || n > 64) return sendError(400, "timezone must be 1..64 characters");
    }
    if (req["api_token"].is<const char*>() && strlen(req["api_token"].as<const char*>()) > 64) {
        return sendError(400, "api_token is longer than 64 characters");
    }

    bool radioChanged = false, wifiChanged = false;
    if (!fq.isNull()) {
        cfg.freqKHz = freqKHz;
        prefs.putUInt("freq_khz", cfg.freqKHz);
        radioChanged = true;
    }
    if (!pw.isNull()) {
        cfg.power = pw.as<int>();
        prefs.putInt("power", cfg.power);
        radioChanged = true;
    }
    if (!md.isNull()) {
        cfg.mode = md.as<int>();
        prefs.putInt("mode", cfg.mode);
        radioChanged = true;
    }
    if (!k.isNull()) {
        cfg.keySet = *k.as<const char*>() != 0;
        if (cfg.keySet) {
            memcpy(cfg.key, key, sizeof(key));
            prefs.putBytes("key", cfg.key, sizeof(cfg.key));
        } else {
            prefs.remove("key");
        }
        radioChanged = true;
    }
    if (req["wifi_ssid"].is<const char*>()) {
        cfg.wifiSsid = req["wifi_ssid"].as<const char*>();
        prefs.putString("wifi_ssid", cfg.wifiSsid);
        wifiChanged = true;
    }
    if (req["wifi_pass"].is<const char*>()) {
        cfg.wifiPass = req["wifi_pass"].as<const char*>();
        prefs.putString("wifi_pass", cfg.wifiPass);
        wifiChanged = true;
    }
    if (req["hostname"].is<const char*>()) {
        cfg.hostname = req["hostname"].as<const char*>();
        prefs.putString("hostname", cfg.hostname);
        MDNS.end();
        if (MDNS.begin(cfg.hostname.c_str())) MDNS.addService("http", "tcp", 80);
    }
    if (req["timezone"].is<const char*>()) {
        cfg.timezone = req["timezone"].as<const char*>();
        prefs.putString("tz", cfg.timezone);
        applyTimezone();
    }
    if (req["api_token"].is<const char*>()) {
        cfg.apiToken = req["api_token"].as<const char*>();
        prefs.putString("api_token", cfg.apiToken);
    }

    if (radioChanged) {
        applyRadioConfig();
        listen();
        snprintf(status, sizeof(status), "р%d %dдБм", cfg.mode, cfg.power);
    }
    if (wifiChanged) reconnectRequested = true;  // after this response is sent
    draw();

    JsonDocument doc;
    settingsJson(doc);
    sendJson(200, doc);
}

void apiWifiScan() {
    if (!authorized()) return;
    // Blocks ~2-3 s; only used from the setup page.
    int n = WiFi.scanNetworks();
    if (n < 0) return sendError(503, "WiFi is busy connecting; try again in a few seconds");
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (int i = 0; i < n; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid.isEmpty()) continue;
        bool dup = false;  // the same network on several APs: keep the strongest
        for (JsonObject o : arr) dup |= o["ssid"] == ssid;
        if (dup) continue;
        JsonObject o = arr.add<JsonObject>();
        o["ssid"] = ssid;
        o["rssi"] = WiFi.RSSI(i);
        o["open"] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    }
    WiFi.scanDelete();
    sendJson(200, doc);
}

void apiScanPost() {
    if (!authorized()) return;
    if (scanState == ScanState::Queued || scanState == ScanState::Running) {
        return sendError(409, "scan already running");
    }
    scanState = ScanState::Queued;
    server.send(202, "application/json", "{\"state\":\"queued\"}");
}

void apiScanGet() {
    if (!authorized()) return;
    static const char* names[] = {"idle", "queued", "running", "done"};
    JsonDocument doc;
    doc["state"] = names[(int)scanState];
    doc["progress"] = scanChannelNow < 0 ? 0 : scanChannelNow;
    doc["total"] = kScanCount;
    if (scanState == ScanState::Done || scanState == ScanState::Running) {
        JsonArray arr = doc["results"].to<JsonArray>();
        int last = scanState == ScanState::Done ? kScanCount : scanChannelNow;
        for (int ch = 0; ch < last; ch++) {
            const ScanResult& r = scanResults[ch];
            JsonObject o = arr.add<JsonObject>();
            char freq[12];
            snprintf(freq, sizeof(freq), "%lu.%03lu", (unsigned long)(scanFreqKHz(ch) / 1000),
                     (unsigned long)(scanFreqKHz(ch) % 1000));
            o["freq"] = freq;
            o["rssi_avg"] = round(r.rssiAvg * 10) / 10;
            o["rssi_max"] = round(r.rssiMax * 10) / 10;
            o["lora_pct"] = r.cadTries ? round(1000.0 * r.cadHits / r.cadTries) / 10 : 0;
        }
    }
    sendJson(200, doc);
}

void apiReboot() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;
    server.send(202, "application/json", "{\"state\":\"rebooting\"}");
    rebootRequested = true;
}

void setupHttp() {
    const char* headers[] = {"Authorization", "Content-Type"};
    server.collectHeaders(headers, 2);
    server.on("/", HTTP_GET, [] {
        // On the setup AP there is nothing to send yet; go straight to setup.
        if (net == Net::ApOnly) {
            server.sendHeader("Location", "/setup");
            server.send(302);
            return;
        }
        server.send_P(200, "text/html; charset=utf-8", kWebPage);
    });
    server.on("/setup", HTTP_GET, [] { server.send_P(200, "text/html; charset=utf-8", kSetupPage); });
    server.on("/api/send", HTTP_POST, apiSend);
    server.on("/api/messages", HTTP_GET, apiMessages);
    server.on("/api/pagers", HTTP_GET, apiPagers);
    server.on("/api/status", HTTP_GET, apiStatus);
    server.on("/api/settings", HTTP_GET, apiSettingsGet);
    server.on("/api/settings", HTTP_POST, apiSettingsPost);
    server.on("/api/wifi/scan", HTTP_GET, apiWifiScan);
    server.on("/api/scan", HTTP_GET, apiScanGet);
    server.on("/api/scan", HTTP_POST, apiScanPost);
    server.on("/api/reboot", HTTP_POST, apiReboot);
    server.on("/api/time", HTTP_POST, apiTime);
    server.onNotFound([] {
        // Captive portal: phones probe random URLs on the AP; send them to setup.
        if (viaAp() && !server.uri().startsWith("/api/")) {
            server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/setup");
            server.send(302);
            return;
        }
        server.send(404, "application/json", "{\"error\":\"not found\"}");
    });
    server.begin();
}

// ---- Serial ----

void handleSerial() {
    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\r') continue;
        if (c != '\n') {
            if (serialLine.length() < pager::kMaxPayload + pager::kMaxName + 2) serialLine += c;
            continue;
        }
        serialLine.trim();
        uint16_t dst = pager::kBroadcast;
        String body = serialLine;
        if (body.startsWith("@")) {
            int space = body.indexOf(' ');
            if (space < 0 || resolvePager(body.substring(1, space).c_str(), dst) != Resolve::Ok) {
                Serial.println("usage: @1A2B text  or  @name text");
                serialLine = "";
                continue;
            }
            body = body.substring(space + 1);
        }
        if (!body.isEmpty()) {
            uint16_t seq = enqueue(dst, body.c_str());
            Serial.println(seq ? "queued" : "queue full");
        }
        serialLine = "";
    }
}

}  // namespace

void setup() {
    Serial.begin(115200);
    // The low 16 bits of getEfuseMac() are the Espressif OUI, the same on
    // every board; the last two MAC bytes differ.
    myId = (ESP.getEfuseMac() >> 32) & 0xFFFF;
    if (myId == pager::kBroadcast) myId = 0xFFFE;
    snprintf(apSsid, sizeof(apSsid), "PagerBase-%04X", myId);

    pinMode(kLed, OUTPUT);
    digitalWrite(kLed, LOW);
    pinMode(kPrgButton, INPUT_PULLUP);
    pinMode(kVext, OUTPUT);
    digitalWrite(kVext, LOW);
    delay(50);
    oled.begin();
    oled.enableUTF8Print();
    splash("настройки");

    prefs.begin("pager");
    loadSettings();
    // Arduino-ESP32 2.x applies the DHCP hostname only if set before the
    // STA interface starts.
    WiFi.setHostname(cfg.hostname.c_str());
    WiFi.mode(WIFI_STA);  // RF on, so esp_random() below is truly random
    loadPagers();
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    // Random start so a rebooted base does not reuse seq numbers that pagers
    // still remember and would drop as duplicates.
    txSeq = esp_random();

    splash("датчик");
    Wire1.begin(kSensorSda, kSensorScl, 100000);
    probeSensor();

    splash("радио");
    loraSpi.begin(kLoraSck, kLoraMiso, kLoraMosi, kLoraNss);
    int16_t st = radio.begin(pager::freqMHz(cfg.freqKHz), pager::kBandwidthKHz,
                             pager::modeSF(cfg.mode), pager::kCodingRate, pager::kSyncWord,
                             cfg.power, pager::modePreambleSymbols(cfg.mode),
                             pager::kTcxoVoltage, false);
    if (st == RADIOLIB_ERR_NONE) st = radio.setDio2AsRfSwitch(true);
    if (st == RADIOLIB_ERR_NONE) st = pager::configureRadio(radio, cfg.freqKHz, cfg.mode, cfg.power);
    if (st != RADIOLIB_ERR_NONE) {
        snprintf(status, sizeof(status), "радио: %d", st);
        draw();
        while (true) delay(1000);
    }
    radio.setDio1Action(onRadioIrq);
    snprintf(status, sizeof(status), "готов");

    splash("WiFi");
    applyTimezone();
    setupHttp();
    if (MDNS.begin(cfg.hostname.c_str())) MDNS.addService("http", "tcp", 80);
    if (cfg.wifiSsid.isEmpty()) {
        enterApMode();
    } else {
        startSta();
        setNet(Net::Connecting);
    }

    Serial.printf("base %04X ready, %.3f MHz, mode %d, %d dBm\n", myId, pager::freqMHz(cfg.freqKHz), cfg.mode,
                  cfg.power);
    draw();
    listen();
}

void loop() {
    netLoop();

    // Clock on the OLED: redraw when the minute changes or NTP first syncs.
    static uint32_t lastClockCheck = 0;
    if (millis() - lastClockCheck >= 1000) {
        lastClockCheck = millis();
        if (timeValid()) {
            time_t now = time(nullptr);
            struct tm lt;
            localtime_r(&now, &lt);
            if (lt.tm_hour * 60 + lt.tm_min != drawnMinute) draw();
        }
    }

    server.handleClient();
    handleSerial();

    if (radioIrq) {
        radioIrq = false;
        handlePacket();
        listen();
    }
    checkTimeout();

    if (pagersDirty && millis() - lastPagersSave >= kPagersSaveMs) savePagers();

    bool idle = !current && (int32_t)(millis() - holdUntil) >= 0;
    // Before startNext(), so a time answer does not wait for the whole queue;
    // held while a pager ACK is due, or the base would be deaf to it.
    if (idle && timeReply.pending && (int32_t)(millis() - timeReply.at) >= 0) {
        timeReply.pending = false;
        sendTime();
    }
    if (idle && env.present && (int32_t)(millis() - env.nextSend) >= 0) {
        env.nextSend = millis() + kEnvEveryMs;
        if (readSensor()) sendEnv();
    }
    // A scan takes the radio off our frequency for ~35 s, so only when idle.
    if (idle && scanState == ScanState::Queued) runScan();
    startNext();

    if (rebootRequested) {
        if (pagersDirty) savePagers();
        delay(300);  // let the HTTP response go out
        ESP.restart();
    }
}

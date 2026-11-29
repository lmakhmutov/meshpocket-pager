// Base station: takes messages from an HTTP API (and USB serial), sends them
// to pagers over LoRa, retries until an ACK arrives, tracks delivered/read
// state, and shows it on the OLED.
//
// WiFi: with no saved network, when the saved one does not connect within
// 30 s, or after holding PRG for 3 s, the base opens its own open access
// point (name on the OLED) with a captive portal to /setup. Holding PRG for
// 10 s also clears the API token and a static IP. All settings live in NVS.
//
// HTTP:
//   GET  /               send form and message log
//   GET  /setup          WiFi, radio frequency scan, key, base settings
//   POST /api/send       {"text": "...", "to": "Маша" or "1A2B"}; without "to" (or "") it is a broadcast
//   GET  /api/messages   recent messages with their state
//   GET  /api/pagers     pager registry: names, IDs, last heard
//   POST /api/pagers     {"action": "add", "name"} registers a name before the pager
//                        reports in; {"action": "rename", "id", "name"};
//                        {"action": "delete", "id" or "name", "confirm": the same
//                        name, or the ID for an unnamed pager}
//   GET  /api/status     base ID, IP, queue length, time
//   GET  /api/settings   all settings (WiFi password excluded)
//   POST /api/settings   any subset of: base_name, wifi_ssid, wifi_pass, ip_mode
//                        ("dhcp" or "static"), ip, gateway, netmask, dns, region,
//                        freq (MHz), mode, cr (5..8), wake_ms (0/1000/2000/4000),
//                        power (dBm), key ("" makes a new one),
//                        hostname, timezone,
//                        api_token, mqtt_host, mqtt_port, mqtt_user, mqtt_pass,
//                        mqtt_topic
//
// MQTT (optional, set on /setup), under the topic prefix (default pager/<ID>):
//   <prefix>/send          in: {"text", "to"} like /api/send, or plain text for all
//   <prefix>/send/<pager>  in: plain text (or {"text"}) to that pager, by ID or name
//   <prefix>/send/result   out: {"seq"} or {"error"}
//   <prefix>/message       out: a message whenever its state changes
//   <prefix>/status        out, retained: "online" / "offline" (last will)
//   <prefix>/info          out, retained: base name, ID, IP, radio settings
//   <prefix>/env           out, retained: sensor reading
//   <prefix>/pagers        out, retained: pager registry (also when battery or
//                          signal change, at most once a minute)
//   <prefix>/pager/<ID>    out, retained: one pager; emptied when it is deleted
//   <prefix>/get           in: "pagers", "messages", "status" or "info", or
//                          {"cmd": "messages", "count": 20}
//   <prefix>/get/result    out: {"cmd", "data"}
// With Home Assistant discovery on, the base also publishes homeassistant/...
// config topics: battery and signal sensors and a notify entity per pager,
// sensor entities for the base's BME280/BMP280, and a notify to all pagers.
//   GET  /api/wifi/scan  nearby WiFi networks
//   POST /api/scan       start a scan of 863-870 MHz; GET /api/scan for results
//   POST /api/time       {"unix_ms": ...}: set the clock from the browser (no internet)
//   GET  /api/export     all settings and the pager registry as a JSON file
//   POST /api/import     the same JSON; applied, then the base reboots. With
//                        "keep_identity": true the base keeps its own name,
//                        hostname, IP settings and MQTT topic (cloning a base)
//   GET  /pager.uf2      pager firmware built together with this base firmware
//   POST /api/pager/release {"name"}: the same firmware with this base's radio
//                        settings and that name baked in; registers the name
//   POST /api/rangetest  {"to", "count" 1..50, "interval" 2..60 s} pings a pager and
//                        records delivery and RSSI/SNR both ways; {"action": "stop"};
//                        GET /api/rangetest for progress and results
//   POST /api/reboot
// With an API token set, /api/* needs "Authorization: Bearer <token>".
//
// Serial: "hello" broadcasts, "@1A2B hello" or "@Маша hello" goes to one pager.
//
// Optional I2C parts (GPIO 2 SDA / 3 SCL, or on the OLED bus 17/18), found
// at boot: a BME280 or BMP280 whose readings go to all pagers every 10
// minutes, and a DS3231 that keeps the time through reboots and internet
// outages. Wiring: docs/i2c-wiring.svg.

#include <Adafruit_BME280.h>
#include <Adafruit_BMP280.h>
#include <Arduino.h>
#include <RTClib.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <RadioLib.h>
#include <SPI.h>
#include <U8g2lib.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_sntp.h>
#include <sys/time.h>

#include "pager_proto.h"
#include "regions.h"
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
constexpr int kLogSize = 64;              // ring of recent messages, indexed by seq
constexpr int kMaxQueued = kLogSize / 2;  // so queued entries are never overwritten
constexpr int kMaxPagers = 32;
// Pager registry and message log live in LittleFS so a power cut loses
// neither names nor queued messages.
constexpr const char* kPagersFile = "/pagers.json";
constexpr const char* kMessagesFile = "/messages.json";
// The scan covers the region's channels, or for the custom region the whole
// band in 125 kHz steps on a grid that contains the default 869.525 MHz.
constexpr uint32_t kScanStepKHz = 125;
constexpr uint32_t kScanStartKHz =
    pager::kDefaultFreqKHz - (pager::kDefaultFreqKHz - pager::kFreqMinKHz) / kScanStepKHz * kScanStepKHz;
constexpr int kScanMax = (pager::kFreqMaxKHz - kScanStartKHz) / kScanStepKHz + 1;
constexpr uint32_t kScanRssiMs = 300;  // per frequency: noise level
constexpr uint32_t kScanCadMs = 300;   // per frequency: LoRa preamble detection
uint32_t scanFreqs[kScanMax];
int scanCount = 0;

constexpr uint32_t kStaConnectMs = 30000;     // give up on the saved network after this
constexpr uint32_t kStaRetryMs = 5 * 60000;   // retry it from AP mode while nobody is on the AP
// ...and this often even with someone on the AP: a phone that auto-joins
// the AP must not keep the base offline after a power cut.
constexpr uint32_t kStaRetryForcedMs = 15 * 60000;
constexpr uint32_t kApLingerMs = 60000;       // keep the AP after STA connects, to show the new IP
constexpr uint32_t kPrgHoldMs = 3000;
constexpr uint32_t kPrgResetMs = 10000;  // clears the API token
constexpr uint32_t kEnvEveryMs = 10 * 60000;  // sensor reading for the OLED and MQTT
constexpr uint32_t kEnvFirstMs = 20000;       // first reading after boot
// Beacon to all pagers: time plus the sensor reading. Pagers keep their clock
// from it, so they rarely transmit TIMEREQ.
constexpr uint32_t kBeaconEveryMs = 30 * 60000UL;
constexpr uint32_t kBeaconFirstMs = 30000;

constexpr uint32_t kStatusShowMs = 3000;  // an event replaces the IP row this long

SPIClass loraSpi(FSPI);
SX1262 radio = new Module(kLoraNss, kLoraDio1, kLoraRst, kLoraBusy, loraSpi);
// Wireless Stick V3: 0.49" 64x32 SSD1306
U8G2_SSD1306_64X32_1F_F_HW_I2C oled(U8G2_R0, kOledRst, kOledScl, kOledSda);
WebServer server(80);
DNSServer dns;
Preferences prefs;
pager::Cipher cipher;
Adafruit_BME280 bme;
Adafruit_BMP280* bmp = nullptr;  // its constructor needs the bus, known after the probe
RTC_DS3231 rtc;

// What the sensor probe found, and the last reading.
enum class Sensor { None, Bme280, Bmp280 };
struct {
    Sensor type = Sensor::None;
    uint8_t addr = 0;
    const char* bus = "";
    float tempC = NAN, humidity = NAN, pressureHpa = NAN;  // humidity stays NAN on a BMP280
    uint32_t nextRead = kEnvFirstMs;
} env;
// Every base beacons (bases at different sites serve different pagers), at a
// random offset within the period so two bases rarely collide.
uint32_t nextBeacon = kBeaconFirstMs;

struct {
    bool present = false;
    bool lostPower = false;  // the backup battery ran out; time comes from NTP/browser
    const char* bus = "";
} rtcInfo;

// Every address that answered on either bus at boot, for the setup page.
struct I2cFound {
    const char* bus;
    uint8_t addr;
};
I2cFound i2cFound[16];
int i2cFoundCount = 0;
volatile bool rtcNeedsWrite = false;  // set when the clock is synced, written in loop()

volatile bool radioIrq = false;
uint16_t myId;
uint16_t txSeq = 0;
uint32_t freqMovedFromKHz = 0;  // set when loadSettings() had to move the frequency
// seq for TIME and Env broadcasts, so their CTR counter blocks differ even if
// two random nonces collide.
uint16_t serviceSeq = 0;

// Pager firmware embedded at build time (scripts/embed_pager.py).
extern const uint8_t pagerUf2Start[] asm("_binary_embed_pager_uf2_start");
extern const uint8_t pagerUf2End[] asm("_binary_embed_pager_uf2_end");

WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);
uint32_t mqttLastTry = 0;
// A failed connect blocks the loop for a few seconds (TCP connect, DNS), so
// retries back off from 15 s to 5 min while the broker stays unreachable.
constexpr uint32_t kMqttRetryMinMs = 15000;
constexpr uint32_t kMqttRetryMaxMs = 5 * 60000;
uint32_t mqttRetryMs = kMqttRetryMinMs;

// Everything the user can change, kept in NVS.
struct {
    String baseName;  // empty: "База <ID>"
    String region = regions::kDefaultRegion;
    uint32_t freqKHz = pager::kDefaultFreqKHz;
    int mode = pager::kDefaultMode;
    int cr = pager::kDefaultCr;
    int wakeMs = 0;

    int power = pager::kDefaultTxPowerDbm;
    int pagerPower = pager::kDefaultTxPowerDbm;  // baked into released pagers (their ACK power)
    bool keySet = false;  // false: pager::kDefaultKey
    uint8_t key[pager::kKeyLen] = {};
    String wifiSsid;
    String wifiPass;
    String hostname = "pager-base";
    String timezone = "MSK-3";
    String apiToken;  // empty: API open on the LAN and on the setup AP
    bool staticIp = false;
    String ip, gateway, netmask, dns;
    String mqttHost, mqttUser, mqttPass, mqttTopic;  // empty host: MQTT off
    bool haDiscovery = true;
    int oledOffMin = 0;  // blank the OLED after this many idle minutes, 0 = never
    int mqttPort = 1883;
} cfg;

// WiFi: STA to the saved network, AP for setup, or both while switching.
enum class Net { Connecting, Online, ApOnly, ApTrying, ApLinger };
Net net = Net::Connecting;
uint32_t netSince = 0;     // when the current Net state began
uint32_t lastStaTry = 0;
char apSsid[24];
bool reconnectRequested = false;  // set by /api/settings, handled in loop()
bool ipOnlyChange = false;        // reconnect without opening the AP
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
    uint32_t created = 0;  // unix time, 0 if the clock was unknown
    uint32_t busySince = 0;  // when CAD first found the channel busy for this send
    char text[pager::kMaxTextUtf8 + 1] = {};  // UTF-8; on air at most kMaxPayload bytes
};
// Flushed to flash from loop(): a new message at once, state changes at most
// every kMessagesSaveMs (the whole log is rewritten each time).
bool messagesDirty = false;
bool messagesUrgent = false;
uint32_t lastMessagesSave = 0;
constexpr uint32_t kMessagesSaveMs = 5000;
void mqttPublishMessage(const Outgoing& m);

// A message changed state: save it and tell MQTT.
void messageChanged(const Outgoing& m) {
    messagesDirty = true;
    mqttPublishMessage(m);
}

Outgoing msgLog[kLogSize];
Outgoing* current = nullptr;  // the message on air, waiting for ACK
uint32_t holdUntil = 0;       // after a broadcast, other pagers may still be busy ACKing

// Pager registry. A name is given on the base (with the pager's UF2)
// and waits with id 0 until that pager first reports in with TIMEREQ, which
// carries its name; from then the base name is authoritative.
struct PagerInfo {
    bool used = false;
    uint16_t id = 0;  // 0: registered, not heard yet
    char name[pager::kMaxName + 1] = "";
    char reported[pager::kMaxName + 1] = "";  // what the pager itself calls itself
    int16_t rssi = 0;
    uint16_t batteryMv = 0;  // from its last ACK/READ/TIMEREQ, 0 if unknown
    uint32_t releasedFp = 0;  // radioFingerprint() when its firmware was released, 0 if unknown
    int8_t pagerRssi = 0;     // how well the pager hears us, from its last ACK
    int8_t pagerSnr4 = 0;     // SNR * 4
    // Since boot: messages addressed to it, ACKed ones, and radio tries spent.
    uint16_t msgs = 0, acked = 0, tries = 0;
    uint32_t lastSeen = 0;  // unix time of the last packet, 0 if unknown
    uint32_t lastSeenMs = 0;
    bool seen = false;  // heard since boot
};
PagerInfo pagers[kMaxPagers];
// Writes caused by radio traffic are deferred and rate-limited, so a burst
// of packets from new IDs cannot wear out the flash. Edits from the web
// are saved at once.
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
ScanResult scanResults[kScanMax];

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

// Short event text ("Маша: доставлено") shown instead of the IP for a moment.
char status[40] = "";
uint32_t statusUntil = 0;

// OLED burn-in guard: the screen blanks after cfg.oledOffMin idle minutes and
// wakes on any event or a PRG press.
uint32_t lastScreenActivity = 0;
bool oledOff = false;
void wakeScreen();

void setStatus(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(status, sizeof(status), fmt, ap);
    va_end(ap);
    statusUntil = millis() + kStatusShowMs;
    wakeScreen();
    Serial.println(status);
}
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
    if (!id) return nullptr;
    for (auto& p : pagers) {
        if (p.used && p.id == id) return &p;
    }
    return nullptr;
}

// Includes registered names still waiting for their pager.
PagerInfo* findPagerByName(const char* name) {
    if (!*name) return nullptr;
    for (auto& p : pagers) {
        if (p.used && strcmp(p.name, name) == 0) return &p;
    }
    return nullptr;
}

uint32_t nowUnix() {
    time_t t = time(nullptr);
    return t > 1700000000 ? (uint32_t)t : 0;
}

// Writes JSON to a temp file and renames it, so a power cut mid-write
// leaves the previous file intact.
bool writeJsonFile(const char* path, JsonDocument& doc) {
    String tmp = String(path) + ".tmp";
    File f = LittleFS.open(tmp, "w");
    if (!f) return false;
    bool ok = serializeJson(doc, f) > 0;
    f.close();
    return ok && LittleFS.rename(tmp, path);
}

bool readJsonFile(const char* path, JsonDocument& doc) {
    File f = LittleFS.open(path, "r");
    if (!f) return false;
    bool ok = !deserializeJson(doc, f);
    f.close();
    return ok;
}

void mqttPublishPagers();
void mqttHaPublish();
void mqttClearPager(uint16_t id);
// Battery, signal or last-seen changed: worth a (rate-limited) MQTT update,
// not a flash write.
bool pagersLiveDirty = false;

void savePagers() {
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (auto& p : pagers) {
        if (!p.used) continue;
        JsonObject o = arr.add<JsonObject>();
        o["id"] = p.id;
        o["name"] = p.name;
        o["reported"] = p.reported;
        o["last_seen"] = p.lastSeen;
        o["fp"] = p.releasedFp;
    }
    if (!writeJsonFile(kPagersFile, doc)) Serial.println("pagers: save failed");
    pagersDirty = false;
    mqttPublishPagers();
    mqttHaPublish();  // pager names and the device list may have changed
    lastPagersSave = millis();
}

void loadPagers() {
    JsonDocument doc;
    if (!readJsonFile(kPagersFile, doc)) return;
    int i = 0;
    for (JsonObject o : doc.as<JsonArray>()) {
        if (i >= kMaxPagers) break;
        PagerInfo& p = pagers[i++];
        p.used = true;
        p.id = o["id"] | 0;
        copyUtf8(p.name, sizeof(p.name), o["name"] | "");
        copyUtf8(p.reported, sizeof(p.reported), o["reported"] | "");
        p.lastSeen = o["last_seen"] | 0;
        p.releasedFp = o["fp"] | 0;
    }
}

// A free slot, else the least recently heard pager without a name, then the
// least recently heard named one. Waiting entries (just provisioned, not
// heard yet) go last.
PagerInfo* allocPager() {
    PagerInfo* best = nullptr;
    for (auto& p : pagers) {
        if (!p.used) return &p;
    }
    for (int pass = 0; pass < 3 && !best; pass++) {
        for (auto& p : pagers) {
            bool unnamed = p.id && !p.name[0], named = p.id && p.name[0];
            if ((pass == 0 && !unnamed) || (pass == 1 && !named)) continue;
            if (!best || p.lastSeen < best->lastSeen) best = &p;
        }
    }
    mqttClearPager(best->id);  // its retained topic would linger otherwise
    *best = PagerInfo{};
    return best;
}

// Records that a pager was heard; name is non-null when the packet carries
// the pager's own name (TIMEREQ).
void notePager(uint16_t id, int16_t rssi, const char* name, uint16_t batteryMv) {
    char clipped[pager::kMaxName + 1] = "";
    if (name) copyUtf8(clipped, sizeof(clipped), name);

    PagerInfo* p = findPager(id);
    if (!p && clipped[0]) {
        // First report from a pager whose name was registered on the base.
        PagerInfo* waiting = findPagerByName(clipped);
        if (waiting && !waiting->id) {
            waiting->id = id;
            p = waiting;
            pagersDirty = true;
        }
    }
    if (!p) {
        p = allocPager();
        p->used = true;
        p->id = id;
        // Unknown to the base: take the pager's name unless it is taken.
        if (clipped[0] && !findPagerByName(clipped)) memcpy(p->name, clipped, sizeof(clipped));
        pagersDirty = true;
    }
    if (name && strcmp(p->reported, clipped) != 0) {
        memcpy(p->reported, clipped, sizeof(clipped));
        if (!p->name[0] && clipped[0] && !findPagerByName(clipped)) memcpy(p->name, clipped, sizeof(clipped));
        pagersDirty = true;
    }
    p->rssi = rssi;
    if (batteryMv) p->batteryMv = batteryMv;
    p->lastSeenMs = millis();
    pagersLiveDirty = true;
    p->seen = true;
    if (uint32_t t = nowUnix()) p->lastSeen = t;
}

// For the web form and the API. Returns an error message or null.
const char* checkPagerName(const char* name, const PagerInfo* self) {
    size_t n = strlen(name);
    if (n == 0 || n > pager::kMaxName) return "name must be 1..16 bytes";
    if (strpbrk(name, "#\r\n")) return "name must not contain # or line breaks";
    PagerInfo* other = findPagerByName(name);
    if (other && other != self) return "this name is already taken";
    return nullptr;
}

enum class Resolve { Ok, Unknown, Waiting };

// "Маша", "1A2B" -> id. Names win over hex, so a pager called "abcd" works.
// Names are unique in the registry; Waiting means the name is registered but
// its pager has not reported in yet.
Resolve resolvePager(const char* s, uint16_t& out) {
    if (PagerInfo* p = findPagerByName(s)) {
        if (!p->id) return Resolve::Waiting;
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
void onNtpSync(struct timeval*) {
    timeSource = "ntp";
    rtcNeedsWrite = true;
}

// ---- Settings ----

void loadSettings() {
    cfg.freqKHz = prefs.getUInt("freq_khz", pager::kDefaultFreqKHz);
    if (!pager::validFreq(cfg.freqKHz)) cfg.freqKHz = pager::kDefaultFreqKHz;
    cfg.power = prefs.getInt("power", pager::kDefaultTxPowerDbm);
    cfg.pagerPower = prefs.getInt("pager_power", pager::kDefaultTxPowerDbm);
    if (!pager::validPower(cfg.pagerPower)) cfg.pagerPower = pager::kDefaultTxPowerDbm;
    if (!pager::validPower(cfg.power)) cfg.power = pager::kDefaultTxPowerDbm;
    cfg.mode = prefs.getInt("mode", pager::kDefaultMode);
    if (cfg.mode < 0 || cfg.mode >= pager::kModeCount) cfg.mode = pager::kDefaultMode;
    cfg.cr = prefs.getInt("cr", pager::kDefaultCr);
    if (!pager::validCr(cfg.cr)) cfg.cr = pager::kDefaultCr;
    cfg.wakeMs = prefs.getInt("wake_ms", 0);
    if (!pager::validWake(cfg.wakeMs)) cfg.wakeMs = 0;

    cfg.region = prefs.getString("region", regions::kDefaultRegion);
    if (!regions::find(cfg.region.c_str())) cfg.region = regions::kDefaultRegion;
    // Never run outside the plan: a frequency from older firmware or another
    // region moves to the region's first channel, power to its limit.
    const regions::Region* reg = regions::find(cfg.region.c_str());
    if (reg->count) {
        const regions::Channel* ch = regions::channel(*reg, cfg.freqKHz);
        if (!ch) {
            ch = regions::channel(*reg, pager::kDefaultFreqKHz);
            if (!ch) ch = &reg->channels[0];
            freqMovedFromKHz = cfg.freqKHz;  // pagers on the old one go quiet: say so
            cfg.freqKHz = ch->khz;
        }
        if (cfg.power > ch->maxDbm) cfg.power = ch->maxDbm;
        if (cfg.pagerPower > ch->maxDbm) cfg.pagerPower = ch->maxDbm;
    }
    cfg.keySet = prefs.getBytes("key", cfg.key, sizeof(cfg.key)) == sizeof(cfg.key);
    // No shared default key on the base: pagers get the key with their
    // firmware, so a fresh base makes its own.
    if (!cfg.keySet) {
        esp_fill_random(cfg.key, sizeof(cfg.key));
        prefs.putBytes("key", cfg.key, sizeof(cfg.key));
        cfg.keySet = true;
    }
    cfg.wifiSsid = prefs.getString("wifi_ssid", "");
    cfg.wifiPass = prefs.getString("wifi_pass", "");
    cfg.hostname = prefs.getString("hostname", "pager-base");
    cfg.timezone = prefs.getString("tz", "MSK-3");
    cfg.apiToken = prefs.getString("api_token", "");
    cfg.baseName = prefs.getString("base_name", "");
    cfg.mqttHost = prefs.getString("mqtt_host", "");
    cfg.mqttPort = prefs.getInt("mqtt_port", 1883);
    cfg.mqttUser = prefs.getString("mqtt_user", "");
    cfg.mqttPass = prefs.getString("mqtt_pass", "");
    cfg.mqttTopic = prefs.getString("mqtt_topic", "");
    cfg.haDiscovery = prefs.getBool("ha_disc", true);
    cfg.oledOffMin = prefs.getInt("oled_off", 0);
    cfg.staticIp = prefs.getBool("static_ip", false);
    cfg.ip = prefs.getString("ip", "");
    cfg.gateway = prefs.getString("gateway", "");
    cfg.netmask = prefs.getString("netmask", "255.255.255.0");
    cfg.dns = prefs.getString("dns", "");
}

// Hash of the settings bases and pagers must share. A pager released under a
// different value needs a new release.
uint32_t radioFingerprint() {
    uint8_t buf[4 + 3 + 2 + pager::kKeyLen];
    pager::put32(buf, cfg.freqKHz);
    buf[4] = cfg.mode;
    buf[5] = cfg.cr;
    buf[6] = 0;
    pager::put16(buf + 7, cfg.wakeMs);
    memcpy(buf + 9, cfg.key, pager::kKeyLen);
    uint32_t fp = pager::crc32(buf, sizeof(buf));
    return fp ? fp : 1;  // 0 means "unknown" in the registry
}

pager::Modem modem() {
    pager::Modem m;
    m.mode = cfg.mode;
    m.cr = cfg.cr;
    m.wakeMs = cfg.wakeMs;
    return m;
}

void applyRadioConfig() {
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    radio.standby();
    pager::configureRadio(radio, cfg.freqKHz, modem(), cfg.power);
}

void applyTimezone() {
    sntp_set_time_sync_notification_cb(onNtpSync);
    configTzTime(cfg.timezone.c_str(), "pool.ntp.org", "time.cloudflare.com");
}

// ---- Display ----

bool timeValid() { return time(nullptr) > 1700000000; }

int drawnMinute = -1;

// 64x32. The top kOledTopMargin rows are hidden under a sticker on the
// case. Then a big HH:MM with WiFi bars (or "AP") on its left and TX/Qn on
// its right, and one text row: an event for a few seconds, else the AP name
// and address in turn, else the IP and the sensor reading in turn.
constexpr int kOledTopMargin = 5;

void draw() {
    char clock[8] = "--:--";
    drawnMinute = -1;
    if (timeValid()) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        strftime(clock, sizeof(clock), "%H:%M", &lt);
        drawnMinute = lt.tm_hour * 60 + lt.tm_min;
    }

    const int clockBase = kOledTopMargin + 16;  // logisoso16 digits are 16 px tall
    const int textBase = clockBase + 8;         // 4x6 row, 2 px gap below the clock

    oled.clearBuffer();
    oled.setFont(u8g2_font_logisoso16_tn);
    oled.drawStr((64 - oled.getStrWidth(clock)) / 2, clockBase, clock);

    oled.setFont(u8g2_font_4x6_t_cyrillic);
    // WiFi at the left of the clock: "AP", or three bars filled by signal.
    if (apActive()) {
        oled.setCursor(0, clockBase);
        oled.print("AP");
    } else {
        int rssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : -200;
        int bars = rssi > -60 ? 3 : rssi > -72 ? 2 : rssi > -85 ? 1 : 0;
        for (int i = 0; i < 3; i++) {
            int h = 2 + 2 * i;
            if (i < bars) {
                oled.drawBox(i * 3, clockBase - h, 2, h);
            } else {
                oled.drawPixel(i * 3, clockBase - 1);
            }
        }
    }
    // Radio state at the right of the clock.
    int q = queuedCount();
    if (current || q) {
        char t[8];
        // Two characters fit beside the clock: "TX", "Q3", "Q+" for 10 or more.
        if (current) {
            snprintf(t, sizeof(t), "TX");
        } else if (q < 10) {
            snprintf(t, sizeof(t), "Q%d", q);
        } else {
            snprintf(t, sizeof(t), "Q+");
        }
        oled.setCursor(64 - oled.getStrWidth(t), clockBase);
        oled.print(t);
    }

    char envText[16] = "";
    if (env.type != Sensor::None && !isnan(env.tempC)) {
        if (isnan(env.humidity)) {
            snprintf(envText, sizeof(envText), "%dC", (int)lroundf(env.tempC));
        } else {
            snprintf(envText, sizeof(envText), "%dC %d%%", (int)lroundf(env.tempC), (int)lroundf(env.humidity));
        }
    }
    bool phase = (millis() / 3000) % 2;
    String row;
    if ((int32_t)(millis() - statusUntil) < 0) {
        row = status;
    } else if (net == Net::ApLinger) {
        row = WiFi.localIP().toString();
    } else if (apActive()) {
        row = phase ? String(apSsid) : WiFi.softAPIP().toString();
    } else if (envText[0] && phase) {
        row = envText;
    } else if (WiFi.status() == WL_CONNECTED) {
        row = WiFi.localIP().toString();
    } else {
        row = "нет сети";
    }
    oled.setCursor(max(0, (64 - (int)oled.getUTF8Width(row.c_str())) / 2), textBase);  // long text: cut on the right
    oled.print(row);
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
    if (cfg.staticIp) {
        IPAddress ip, gw, mask, dns;
        ip.fromString(cfg.ip);
        gw.fromString(cfg.gateway);
        mask.fromString(cfg.netmask);
        if (!dns.fromString(cfg.dns)) dns = gw;
        WiFi.config(ip, gw, mask, dns);
    } else {
        WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);  // back to DHCP
    }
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
        if (ipOnlyChange && !apActive() && !cfg.wifiSsid.isEmpty()) {
            // Same network, new addressing: no need for the open AP. If the
            // new IP does not work, Connecting falls back to the AP in 30 s.
            WiFi.disconnect(false, false);
            startSta();
            setNet(Net::Connecting);
        } else if (cfg.wifiSsid.isEmpty()) {
            enterApMode();
        } else {
            if (!apActive()) startAp();  // keep a way back if the new password is wrong
            startSta();
            setNet(Net::ApTrying);
        }
    }

    // Hold PRG for 3 s to open the AP, 10 s to also clear a forgotten token
    // and a wrong static IP. (Holding it at power-on would enter the ESP32
    // ROM bootloader.)
    static uint32_t prgDown = 0;
    static bool tokenCleared = false;
    if (digitalRead(kPrgButton) == LOW) {
        if (!prgDown) {
            prgDown = millis();
            wakeScreen();
        }
        if (millis() - prgDown > kPrgHoldMs && net != Net::ApOnly) enterApMode();
        if (millis() - prgDown > kPrgResetMs && !tokenCleared) {
            tokenCleared = true;
            cfg.apiToken = "";
            prefs.remove("api_token");
            cfg.staticIp = false;
            prefs.putBool("static_ip", false);
            setStatus("сброс: DHCP, токен");
            // Also confirm with three flashes, in case the screen is off.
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

struct I2cBus {
    TwoWire* wire;
    const char* name;
};
I2cBus i2cBuses[] = {{&Wire1, "GPIO2/3"}, {&Wire, "OLED 17/18"}};

// Looks for a BME280 or BMP280 at 0x76/0x77 on the sensor bus, then on the
// OLED bus.
void scanI2c() {
    for (auto& b : i2cBuses) {
        for (uint8_t a = 0x08; a < 0x78 && i2cFoundCount < 16; a++) {
            b.wire->beginTransmission(a);
            if (b.wire->endTransmission() == 0) i2cFound[i2cFoundCount++] = {b.name, a};
        }
    }
}

void probeSensor() {
    for (auto& b : i2cBuses) {
        for (uint8_t addr : {0x76, 0x77}) {
            uint8_t id = readChipId(*b.wire, addr);
            if (!id) continue;
            env.addr = addr;
            env.bus = b.name;
            // Forced mode: one measurement per read, so the chip does not
            // warm itself up between readings.
            if (id == 0x60 && bme.begin(addr, b.wire)) {
                bme.setSampling(Adafruit_BME280::MODE_FORCED, Adafruit_BME280::SAMPLING_X1,
                                Adafruit_BME280::SAMPLING_X1, Adafruit_BME280::SAMPLING_X1,
                                Adafruit_BME280::FILTER_OFF);
                env.type = Sensor::Bme280;
            } else if (id >= 0x56 && id <= 0x58) {  // 0x56/0x57 are BMP280 samples
                bmp = new Adafruit_BMP280(b.wire);
                if (bmp->begin(addr, id)) {
                    bmp->setSampling(Adafruit_BMP280::MODE_FORCED, Adafruit_BMP280::SAMPLING_X1,
                                     Adafruit_BMP280::SAMPLING_X1, Adafruit_BMP280::FILTER_OFF);
                    env.type = Sensor::Bmp280;
                }
            }
            Serial.printf("sensor 0x%02X at 0x%02X on %s: %s\n", id, addr, b.name,
                          env.type == Sensor::Bme280 ? "BME280" : env.type == Sensor::Bmp280 ? "BMP280" : "unknown");
            return;
        }
    }
    Serial.println("no BME280/BMP280 found");
}

// DS3231 at 0x68. If it kept time, the system clock starts from it.
void probeRtc() {
    for (auto& b : i2cBuses) {
        if (!rtc.begin(b.wire)) continue;
        rtcInfo.present = true;
        rtcInfo.bus = b.name;
        rtcInfo.lostPower = rtc.lostPower();
        if (rtcInfo.lostPower) {
            Serial.printf("DS3231 on %s lost power; waiting for NTP or the browser\n", b.name);
            return;
        }
        // Wait for the seconds register to tick so the system clock starts
        // on a second boundary rather than up to a second behind.
        uint32_t t0 = rtc.now().unixtime(), t = t0;
        for (uint32_t start = millis(); t == t0 && millis() - start < 1100; t = rtc.now().unixtime()) delay(5);
        if (t > 1700000000UL) {  // kept in UTC
            struct timeval tv = {(time_t)t, 0};
            settimeofday(&tv, nullptr);
            timeSource = "rtc";
        }
        Serial.printf("DS3231 on %s, time %lu\n", b.name, (unsigned long)t);
        return;
    }
}

bool readSensor() {
    if (env.type == Sensor::Bme280) {
        if (!bme.takeForcedMeasurement()) return false;
        env.tempC = bme.readTemperature();
        env.humidity = bme.readHumidity();
        env.pressureHpa = bme.readPressure() / 100.0f;
    } else if (env.type == Sensor::Bmp280) {
        if (!bmp->takeForcedMeasurement()) return false;
        env.tempC = bmp->readTemperature();
        env.humidity = NAN;
        env.pressureHpa = bmp->readPressure() / 100.0f;
    } else {
        return false;
    }
    return !isnan(env.tempC) && !isnan(env.pressureHpa);
}

// ---- Radio ----

void listen() { radio.startReceive(); }

// ---- Airtime ----

// Our own TX time over the last hour, in one-minute buckets, checked against
// the channel's duty-cycle limit before each transmission.
uint32_t airtimeBuckets[60];
uint32_t airtimeMinute = 0;

uint32_t airtimeUsedMs() {
    uint32_t now = millis() / 60000;
    if (now - airtimeMinute >= 60) {
        memset(airtimeBuckets, 0, sizeof(airtimeBuckets));
    } else {
        while (airtimeMinute < now) airtimeBuckets[++airtimeMinute % 60] = 0;
    }
    airtimeMinute = now;
    uint32_t sum = 0;
    for (uint32_t b : airtimeBuckets) sum += b;
    return sum;
}

// 0 = no limit (custom region, or a channel without one).
uint32_t airtimeLimitMs() {
    const regions::Region* r = regions::find(cfg.region.c_str());
    const regions::Channel* ch = r ? regions::channel(*r, cfg.freqKHz) : nullptr;
    return ch && ch->dutyPct10 ? ch->dutyPct10 * 3600 : 0;  // 0.1 % of an hour = 3600 ms
}

bool airtimeAllows(uint32_t ms) {
    uint32_t limit = airtimeLimitMs();
    return !limit || airtimeUsedMs() + ms <= limit;
}

// Base packets use the long preamble.
uint32_t packetAirtimeMs(size_t payloadLen) {
    return pager::airtimeMs(modem(), pager::kHeaderLen + payloadLen + pager::kMicLen, pager::preambleSymbols(modem()));
}

// TooLong: the packet alone is longer than the whole hourly allowance, so
// waiting cannot help.
enum class Tx { Sent, Busy, OverBudget, TooLong };

// Checks the duty-cycle budget and listens before talking (CAD), then
// sends. Back to RX straight after the TX, before any bookkeeping (MQTT,
// OLED): a pager answers within ~10-15 ms with a short preamble.
Tx radioSend(const pager::Packet& pkt) {
    uint32_t ms = packetAirtimeMs(pkt.len);
    uint32_t limit = airtimeLimitMs();
    if (limit && ms > limit) return Tx::TooLong;
    if (!airtimeAllows(ms)) return Tx::OverBudget;
    // A packet that landed since the loop last looked would be overwritten by
    // CAD and TX; let the loop read it first.
    if (radioIrq) return Tx::Busy;
    radio.clearDio1Action();
    int16_t cad = radio.scanChannel();  // ~2 symbols: another base or pager on air?
    if (cad == RADIOLIB_LORA_DETECTED) {
        radio.setDio1Action(onRadioIrq);
        listen();
        return Tx::Busy;
    }
    uint8_t buf[pager::kMaxPacket];
    size_t n = cipher.seal(pkt, buf, sizeof(buf));
    digitalWrite(kLed, HIGH);
    int16_t st = radio.transmit(buf, n);
    digitalWrite(kLed, LOW);
    radio.setDio1Action(onRadioIrq);
    listen();
    airtimeUsedMs();  // rolls the buckets forward to now
    airtimeBuckets[airtimeMinute % 60] += ms;
    if (st != RADIOLIB_ERR_NONE) Serial.printf("tx failed: %d\n", st);
    return Tx::Sent;
}

// A short random wait after CAD found the channel busy.
uint32_t busyBackoffMs() { return 300 + esp_random() % 1500; }
constexpr uint32_t kOverBudgetRetryMs = 30000;
// A channel CAD keeps reporting busy this long (another network, or noise)
// fails the message instead of deferring it forever.
constexpr uint32_t kBusyGiveUpMs = 5 * 60000UL;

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
Tx sendTime() {
    pager::Packet pkt{};
    pkt.type = pager::Type::Time;
    pkt.dst = pager::kBroadcast;
    pkt.src = myId;
    pkt.seq = ++serviceSeq;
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
    Tx r = radioSend(pkt);
    if (r != Tx::Sent) return r;

    setStatus("время > %04X", timeReply.dst);
    draw();
    return r;
}

// Broadcast, no ACK: the time (stamped for the end of the packet, like
// TIME) and the last sensor reading. A lost beacon is replaced 30 min later.
Tx sendBeacon() {
    pager::Packet pkt{};
    pkt.type = pager::Type::Beacon;
    pkt.dst = pager::kBroadcast;
    pkt.src = myId;
    pkt.seq = ++serviceSeq;
    pkt.nonce = esp_random();
    pkt.len = pager::kBeaconPayloadLen;
    uint8_t flags = 0;
    if (timeValid()) {
        size_t n = pager::kHeaderLen + pkt.len + pager::kMicLen;
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        uint64_t ms = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000 + radio.getTimeOnAir(n) / 1000;
        time_t sec = ms / 1000;
        pager::put32(pkt.payload, sec);
        pager::put16(pkt.payload + 4, (uint16_t)utcOffsetMinutes(sec));
        pager::put16(pkt.payload + 6, ms % 1000);
        flags |= pager::kBeaconHasTime;
    }
    uint8_t* e = pkt.payload + pager::kTimePayloadLen + 1;
    if (env.type != Sensor::None && !isnan(env.tempC)) {
        pager::put16(e, (uint16_t)(int16_t)lroundf(env.tempC * 10));
        uint16_t hum = isnan(env.humidity) ? pager::kNoHumidity : (uint16_t)lroundf(env.humidity * 10);
        pager::put16(e + 2, hum);
        pager::put16(e + 4, (uint16_t)lroundf(env.pressureHpa * 10));
        flags |= pager::kBeaconHasEnv;
    }
    if (!flags) return Tx::Sent;  // nothing to tell
    pkt.payload[pager::kTimePayloadLen] = flags;
    Tx r = radioSend(pkt);
    if (r == Tx::Sent) {
        Serial.printf("beacon sent (time %d, env %d)\n", !!(flags & pager::kBeaconHasTime),
                      !!(flags & pager::kBeaconHasEnv));
    }
    return r;
}

void transmit(Outgoing& m) {
    pager::Packet pkt{};
    pkt.type = pager::Type::Msg;
    pkt.dst = m.dst;
    pkt.src = myId;
    pkt.seq = m.seq;
    pkt.nonce = esp_random();
    pkt.len = pager::encodeText(m.text, pkt.payload, pager::kMaxPayload);
    // NOTE: transmit() blocks for ~1.2 s and the web server stalls meanwhile.
    // startTransmit() plus the TX-done IRQ would avoid that.
    Tx r = radioSend(pkt);
    if (r == Tx::Busy && !m.busySince) m.busySince = millis();
    if (r == Tx::OverBudget) m.busySince = 0;  // waiting for budget is not a busy channel
    bool busyTooLong = r == Tx::Busy && millis() - m.busySince > kBusyGiveUpMs;
    if (r == Tx::TooLong || busyTooLong) {
        m.state = State::Failed;
        messageChanged(m);
        if (&m == current) current = nullptr;
        setStatus(r == Tx::TooLong ? "#%03u длиннее лимита эфира" : "#%03u канал занят", m.seq % 1000);
        draw();
        return;
    }
    if (r != Tx::Sent) {
        // Not a try: wait for the channel or the budget and come back through
        // checkTimeout(); the state stays as it was.
        m.deadline = millis() + (r == Tx::Busy ? busyBackoffMs() : kOverBudgetRetryMs);
        if (r == Tx::OverBudget) setStatus("лимит эфира, ждём");
        draw();
        return;
    }
    m.busySince = 0;

    m.state = State::Sending;
    m.tries++;
    if (m.tries == 1) {
        messageChanged(m);
        if (PagerInfo* p = findPager(m.dst)) p->msgs++;
    }
    // Pagers ACK a broadcast in random slots, so wait for the last slot.
    // Jitter keeps two colliding senders from colliding again on every retry.
    uint32_t slot = pager::ackSlotMs(modem());
    uint32_t wait = slot + kAckMarginMs + esp_random() % 1500;
    if (m.dst == pager::kBroadcast) wait += (pager::kBroadcastAckSlots - 1) * slot;
    m.deadline = millis() + wait;
    setStatus("#%03u отправка %d/%d", m.seq % 1000, m.tries, kMaxTries);
    draw();
}

void saveMessages() {
    JsonDocument doc;
    doc["last_seq"] = txSeq;
    JsonArray arr = doc["messages"].to<JsonArray>();
    for (auto& m : msgLog) {
        if (m.state == State::Empty) continue;
        JsonObject o = arr.add<JsonObject>();
        o["seq"] = m.seq;
        o["dst"] = m.dst;
        o["state"] = (int)m.state;
        o["tries"] = m.tries;
        o["ack_from"] = m.ackFrom;
        o["rssi"] = m.rssi;
        o["created"] = m.created;
        o["text"] = m.text;
    }
    if (!writeJsonFile(kMessagesFile, doc)) Serial.println("messages: save failed");
    messagesDirty = messagesUrgent = false;
    lastMessagesSave = millis();
}

// Restores the log after a reboot. Messages that were queued or on air go
// back to the queue and are sent again; numbering continues where it was.
bool loadMessages() {
    JsonDocument doc;
    if (!readJsonFile(kMessagesFile, doc)) return false;
    txSeq = doc["last_seq"] | 0;
    for (JsonObject o : doc["messages"].as<JsonArray>()) {
        uint16_t seq = o["seq"] | 0;
        if (!seq) continue;
        Outgoing& m = msgLog[seq % kLogSize];
        m = Outgoing{};
        m.seq = seq;
        m.dst = o["dst"] | pager::kBroadcast;
        int st = o["state"] | 0;
        m.state = st >= (int)State::Queued && st <= (int)State::Failed ? (State)st : State::Failed;
        if (m.state == State::Sending) m.state = State::Queued;
        m.tries = m.state == State::Queued ? 0 : (int)(o["tries"] | 0);
        m.ackFrom = o["ack_from"] | 0;
        m.rssi = o["rssi"] | 0;
        m.created = o["created"] | 0;
        copyUtf8(m.text, sizeof(m.text), o["text"] | "");
    }
    return true;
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
    m.created = nowUnix();
    // Cut where the on-air encoding reaches the payload limit.
    static uint8_t scratch[pager::kMaxPayload];
    size_t used = 0;
    pager::encodeText(text, scratch, sizeof(scratch), &used);
    used = min(used, sizeof(m.text) - 1);
    memcpy(m.text, text, used);
    m.text[used] = 0;
    messageChanged(m);
    messagesUrgent = true;  // a queued message must survive a power cut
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

void wakeScreen() {
    lastScreenActivity = millis();
    if (oledOff) {
        oled.setPowerSave(0);
        oledOff = false;
    }
}

void screenSaverLoop() {
    if (cfg.oledOffMin <= 0 || oledOff || apActive()) return;
    if (millis() - lastScreenActivity > (uint32_t)cfg.oledOffMin * 60000UL) {
        oled.setPowerSave(1);
        oledOff = true;
    }
}

// ---- Range test ----

// Numbered pings to one pager, one try each, every interval seconds. Each
// result holds whether the ACK came back and the signal both ways.
struct RangePing {
    bool acked = false;
    int16_t rssi = 0;  // the pager's ACK as heard here
    float snr = 0;
    int8_t pagerRssi = 0;  // our ping as heard by the pager
    int8_t pagerSnr4 = 0;
};
constexpr int kRangeMax = 50;
struct {
    bool running = false;
    uint16_t dst = 0;
    int count = 0, intervalS = 0, sent = 0;
    bool waiting = false;
    uint16_t seq = 0;
    uint32_t nextAt = 0, deadline = 0;
    RangePing results[kRangeMax];
} rangeTest;
uint16_t pingSeq = 0;

void rangeTestStep() {
    if (!rangeTest.running) return;
    uint32_t now = millis();
    if (rangeTest.waiting && (int32_t)(now - rangeTest.deadline) >= 0) {
        rangeTest.waiting = false;  // no ACK: the result stays "not acked"
        if (rangeTest.sent >= rangeTest.count) rangeTest.running = false;
    }
    if (rangeTest.waiting || rangeTest.sent >= rangeTest.count || (int32_t)(now - rangeTest.nextAt) < 0) return;
    pager::Packet pkt{};
    pkt.type = pager::Type::Ping;
    pkt.dst = rangeTest.dst;
    pkt.src = myId;
    pkt.seq = ++pingSeq;
    pkt.nonce = esp_random();
    Tx r = radioSend(pkt);
    if (r == Tx::TooLong) {
        rangeTest.running = false;
        return;
    }
    if (r != Tx::Sent) {
        rangeTest.nextAt = now + (r == Tx::Busy ? busyBackoffMs() : kOverBudgetRetryMs);
        return;
    }
    rangeTest.seq = pkt.seq;
    rangeTest.results[rangeTest.sent] = RangePing{};
    rangeTest.sent++;
    rangeTest.waiting = true;
    rangeTest.deadline = millis() + pager::ackSlotMs(modem()) + kAckMarginMs;
    rangeTest.nextAt = millis() + rangeTest.intervalS * 1000UL;
    setStatus("тест %d/%d", rangeTest.sent, rangeTest.count);
}

// ---- MQTT ----

String baseDisplayName() {
    if (!cfg.baseName.isEmpty()) return cfg.baseName;
    char buf[16];
    snprintf(buf, sizeof(buf), "База %04X", myId);
    return buf;
}

String mqttTopic(const char* sub) {
    String prefix = cfg.mqttTopic;
    if (prefix.isEmpty()) {
        char buf[16];
        snprintf(buf, sizeof(buf), "pager/%04X", myId);
        prefix = buf;
    }
    return prefix + "/" + sub;
}

void mqttPublishJson(const char* sub, JsonDocument& doc, bool retain) {
    if (!mqtt.connected()) return;
    String out;
    serializeJson(doc, out);
    mqtt.publish(mqttTopic(sub).c_str(), out.c_str(), retain);
}

void messageJson(JsonObject o, const Outgoing& m);  // shared with /api/messages

void mqttPublishMessage(const Outgoing& m) {
    if (!mqtt.connected()) return;
    JsonDocument doc;
    messageJson(doc.to<JsonObject>(), m);
    mqttPublishJson("message", doc, false);
}

void mqttPublishEnv() {
    if (!mqtt.connected() || isnan(env.tempC)) return;
    JsonDocument doc;
    doc["temp_c"] = round(env.tempC * 10) / 10;
    if (!isnan(env.humidity)) doc["humidity"] = round(env.humidity * 10) / 10;
    doc["pressure_hpa"] = round(env.pressureHpa * 10) / 10;
    mqttPublishJson("env", doc, true);
}

void pagersJson(JsonArray arr, bool live = true);  // shared with /api/pagers
void pagerJson(JsonObject o, const PagerInfo& p, bool live = true);
void statusJson(JsonDocument& doc);
void messageJson(JsonObject o, const Outgoing& m);
uint32_t lastPagersPublish = 0;

String pagerTopic(uint16_t id) {
    char sub[16];
    snprintf(sub, sizeof(sub), "pager/%04X", id);
    return sub;
}

// The whole list plus one retained topic per pager, keyed by ID so renames
// keep the same topic (one Home Assistant sensor per pager).
void mqttPublishPagers() {
    pagersLiveDirty = false;
    lastPagersPublish = millis();
    if (!mqtt.connected()) return;
    JsonDocument doc;
    pagersJson(doc.to<JsonArray>(), false);
    mqttPublishJson("pagers", doc, true);
    for (auto& p : pagers) {
        if (!p.used || !p.id) continue;
        JsonDocument one;
        pagerJson(one.to<JsonObject>(), p, false);
        mqttPublishJson(pagerTopic(p.id).c_str(), one, true);
    }
}

void haRemovePager(uint16_t id);

void mqttClearPager(uint16_t id) {
    if (!mqtt.connected() || !id) return;
    mqtt.publish(mqttTopic(pagerTopic(id).c_str()).c_str(), "", true);
    if (cfg.haDiscovery) haRemovePager(id);
}

// Empties everything retained under the current prefix.
void mqttClearRetained() {
    if (!mqtt.connected()) return;
    for (const char* sub : {"status", "info", "env", "pagers"}) mqtt.publish(mqttTopic(sub).c_str(), "", true);
    for (auto& p : pagers) {
        if (p.used) mqttClearPager(p.id);
    }
}

// <prefix>/get: a snapshot on request.
void mqttAnswerGet(const String& raw) {
    JsonDocument req, res;
    String cmd = raw;
    int count = 10;
    if (!deserializeJson(req, raw) && req.is<JsonObject>()) {
        cmd = req["cmd"] | "";
        count = req["count"] | 10;
    }
    cmd.trim();
    count = constrain(count, 1, 20);  // a full 64-entry log would not fit one MQTT packet
    res["cmd"] = cmd;
    if (cmd == "pagers") {
        pagersJson(res["data"].to<JsonArray>());
    } else if (cmd == "messages") {
        // Stop before the reply outgrows one MQTT packet; long Russian texts
        // are ~550 bytes of JSON each.
        const size_t limit = mqtt.getBufferSize() - mqttTopic("get/result").length() - 64;
        JsonArray arr = res["data"].to<JsonArray>();
        for (int i = 0; i < kLogSize && (int)arr.size() < count; i++) {
            Outgoing* m = findBySeq(txSeq - i);
            if (!m) continue;
            messageJson(arr.add<JsonObject>(), *m);
            if (measureJson(res) > limit) {
                arr.remove(arr.size() - 1);
                res["truncated"] = true;
                break;
            }
        }
    } else if (cmd == "status" || cmd == "info") {
        JsonDocument st;
        statusJson(st);
        res["data"] = st;
    } else {
        res["error"] = "cmd must be pagers, messages, status or info";
    }
    mqttPublishJson("get/result", res, false);
}

void mqttPublishInfo() {
    JsonDocument doc;
    char id[8];
    snprintf(id, sizeof(id), "%04X", myId);
    doc["name"] = baseDisplayName();
    doc["id"] = id;
    doc["ip"] = WiFi.localIP().toString();
    doc["freq_mhz"] = pager::freqMHz(cfg.freqKHz);
    doc["mode"] = cfg.mode;
    mqttPublishJson("info", doc, true);
}

// ---- Home Assistant discovery ----

String haBaseId() {
    char buf[20];
    snprintf(buf, sizeof(buf), "pagerbase_%04x", myId);
    return buf;
}

void haPublish(const char* component, const String& objectId, JsonDocument& doc) {
    String topic = String("homeassistant/") + component + "/" + objectId + "/config";
    String out;
    serializeJson(doc, out);
    mqtt.publish(topic.c_str(), out.c_str(), true);
}

void haRemove(const char* component, const String& objectId) {
    String topic = String("homeassistant/") + component + "/" + objectId + "/config";
    mqtt.publish(topic.c_str(), "", true);
}

void haBaseDevice(JsonObject dev) {
    dev["identifiers"][0] = haBaseId();
    dev["name"] = baseDisplayName();
    dev["manufacturer"] = "Heltec";
    dev["model"] = "LoRa pager base";
}

void haCommon(JsonDocument& d, const String& uid, const char* name) {
    d["unique_id"] = uid;
    d["name"] = name;
    d["availability_topic"] = mqttTopic("status");
}

void haPagerConfigs(const PagerInfo& p) {
    char hex[8];
    snprintf(hex, sizeof(hex), "%04X", p.id);
    String base = haBaseId() + "_" + hex;
    String state = mqttTopic(pagerTopic(p.id).c_str());
    auto device = [&](JsonDocument& d) {
        JsonObject dev = d["device"].to<JsonObject>();
        dev["identifiers"][0] = String("pager_") + hex;
        dev["name"] = String("Пейджер ") + (p.name[0] ? p.name : hex);
        dev["manufacturer"] = "Heltec";
        dev["model"] = "MeshPocket";
        dev["via_device"] = haBaseId();
    };
    JsonDocument bat;
    haCommon(bat, base + "_battery", "Батарея");
    bat["state_topic"] = state;
    bat["value_template"] =
        "{{ ((value_json.battery_mv / 1000) | round(2)) if value_json.battery_mv is defined else none }}";
    bat["unit_of_measurement"] = "V";
    bat["device_class"] = "voltage";
    bat["state_class"] = "measurement";
    device(bat);
    haPublish("sensor", base + "_battery", bat);
    JsonDocument sig;
    haCommon(sig, base + "_rssi", "Сигнал");
    sig["state_topic"] = state;
    sig["value_template"] = "{{ value_json.rssi | default(none) }}";
    sig["unit_of_measurement"] = "dBm";
    sig["device_class"] = "signal_strength";
    sig["state_class"] = "measurement";
    device(sig);
    haPublish("sensor", base + "_rssi", sig);
    JsonDocument note;
    haCommon(note, base + "_notify", "Сообщение");
    note["command_topic"] = mqttTopic((String("send/") + hex).c_str());
    device(note);
    haPublish("notify", base + "_notify", note);
}

void haRemovePager(uint16_t id) {
    char hex[8];
    snprintf(hex, sizeof(hex), "%04X", id);
    String base = haBaseId() + "_" + hex;
    haRemove("sensor", base + "_battery");
    haRemove("sensor", base + "_rssi");
    haRemove("notify", base + "_notify");
}

// Base entities plus one device per known pager. Sent on connect and when
// the registry changes; retained so Home Assistant picks them up after a
// restart.
void mqttHaPublish() {
    if (!cfg.haDiscovery || !mqtt.connected()) return;
    String id = haBaseId();
    JsonDocument all;
    haCommon(all, id + "_all", "Всем пейджерам");
    all["command_topic"] = mqttTopic("send");
    haBaseDevice(all["device"].to<JsonObject>());
    haPublish("notify", id + "_all", all);
    if (env.type != Sensor::None) {
        struct {
            const char* key;
            const char* name;
            const char* unit;
            const char* cls;
        } sensors[] = {{"temp_c", "Температура", "°C", "temperature"},
                       {"humidity", "Влажность", "%", "humidity"},
                       {"pressure_hpa", "Давление", "hPa", "atmospheric_pressure"}};
        for (auto& sn : sensors) {
            if (!strcmp(sn.key, "humidity") && env.type != Sensor::Bme280) continue;
            JsonDocument d;
            haCommon(d, id + "_" + sn.key, sn.name);
            d["state_topic"] = mqttTopic("env");
            d["value_template"] = String("{{ value_json.") + sn.key + " }}";
            d["unit_of_measurement"] = sn.unit;
            d["device_class"] = sn.cls;
            d["state_class"] = "measurement";
            haBaseDevice(d["device"].to<JsonObject>());
            haPublish("sensor", id + "_" + sn.key, d);
        }
    }
    for (auto& p : pagers) {
        if (p.used && p.id) haPagerConfigs(p);
    }
}

// <prefix>/send: JSON like /api/send, or plain text for all pagers.
// <prefix>/send/<pager>: text to that pager (ID or name), as Home Assistant's
// notify entities send it.
void onMqttMessage(char* topic, byte* payload, unsigned int len) {
    String raw((const char*)payload, len);
    if (mqttTopic("get") == topic) return mqttAnswerGet(raw);
    String sendPrefix = mqttTopic("send/");
    String t = topic;
    String toFromTopic;
    if (t.startsWith(sendPrefix) && t != mqttTopic("send/result")) {
        toFromTopic = t.substring(sendPrefix.length());
    } else if (mqttTopic("send") != topic) {
        return;
    }
    JsonDocument req, res;
    String text = raw, to = toFromTopic;
    if (!deserializeJson(req, raw) && req.is<JsonObject>()) {
        // Home Assistant notify sends {"message": ...} only with a template;
        // plain text is the default. Accept both shapes.
        text = req["text"] | (req["message"] | "");
        if (toFromTopic.isEmpty()) to = req["to"] | "";
    }
    uint16_t dst = pager::kBroadcast;
    if (text.isEmpty()) {
        res["error"] = "text is required";
    } else if (!to.isEmpty() && resolvePager(to.c_str(), dst) != Resolve::Ok) {
        res["error"] = "unknown pager, or it has not reported in yet";
    } else if (uint16_t seq = enqueue(dst, text.c_str())) {
        res["seq"] = seq;
    } else {
        res["error"] = "queue full";
    }
    mqttPublishJson("send/result", res, false);
}

// Connects when WiFi is up and a broker is set.
// NOTE: connect() blocks for 3-5 s when the broker is unreachable and the
// radio loop waits meanwhile (packets stay in the radio FIFO); the backoff
// keeps that rare.
void mqttLoop() {
    if (cfg.mqttHost.isEmpty() || WiFi.status() != WL_CONNECTED) {
        if (mqtt.connected()) {
            // A clean disconnect does not fire the last will; say it ourselves.
            mqtt.publish(mqttTopic("status").c_str(), "offline", true);
            mqtt.disconnect();
        }
        return;
    }
    if (!mqtt.connected() && (millis() - mqttLastTry > mqttRetryMs || !mqttLastTry)) {
        mqttLastTry = millis() | 1;
        mqtt.setServer(cfg.mqttHost.c_str(), cfg.mqttPort);
        String status = mqttTopic("status");
        bool ok = mqtt.connect(apSsid, cfg.mqttUser.isEmpty() ? nullptr : cfg.mqttUser.c_str(),
                               cfg.mqttPass.isEmpty() ? nullptr : cfg.mqttPass.c_str(), status.c_str(), 0, true,
                               "offline");
        mqttRetryMs = ok ? kMqttRetryMinMs : min(mqttRetryMs * 2, kMqttRetryMaxMs);
        if (ok) {
            mqtt.publish(status.c_str(), "online", true);
            mqttPublishInfo();
            mqttPublishPagers();
            mqttPublishEnv();
            mqtt.subscribe(mqttTopic("send").c_str());
            mqtt.subscribe(mqttTopic("get").c_str());
            mqtt.subscribe(mqttTopic("send/+").c_str());
            mqttHaPublish();
            Serial.printf("MQTT connected to %s\n", cfg.mqttHost.c_str());
        } else {
            Serial.printf("MQTT connect to %s failed: %d\n", cfg.mqttHost.c_str(), mqtt.state());
        }
    }
    mqtt.loop();
}

void handlePacket() {
    uint8_t buf[256];  // a foreign LoRa packet can be up to 255 bytes
    size_t n = radio.getPacketLength();
    if (n > sizeof(buf)) n = sizeof(buf);
    if (radio.readData(buf, n) != RADIOLIB_ERR_NONE) return;

    pager::Packet pkt;
    if (!cipher.open(buf, n, pkt)) return;
    int16_t rssi = radio.getRSSI();

    uint16_t battery = pkt.len >= pager::kBatteryLen ? pager::get16(pkt.payload) : 0;
    if (pkt.type == pager::Type::Beacon) return;  // another base's
    if (pkt.type == pager::Type::TimeReq) {
        const char* name = pkt.len >= pager::kBatteryLen ? (const char*)pkt.payload + pager::kBatteryLen : "";
        notePager(pkt.src, rssi, name, battery);
        if (timeValid() && !timeReply.pending) {
            timeReply.pending = true;
            timeReply.dst = pkt.src;
            timeReply.at = millis() + (esp_random() % pager::kBroadcastAckSlots) * pager::timeSlotMs(modem());
        }
        return;
    }
    // Another base answered the pending TIMEREQ first; one answer is enough
    // and a second one would only risk a collision.
    if (pkt.type == pager::Type::Time && pkt.src != myId) {
        timeReply.pending = false;
        return;
    }
    // ACK/READ to another base still tell us the pager's battery and signal.
    if (pkt.type == pager::Type::Ack || pkt.type == pager::Type::Read || pkt.type == pager::Type::Pong) {
        notePager(pkt.src, rssi, nullptr, battery);
        PagerInfo* p = findPager(pkt.src);
        if (p && pkt.len >= pager::kAckPayloadLen) {
            p->pagerRssi = (int8_t)pkt.payload[2];
            p->pagerSnr4 = (int8_t)pkt.payload[3];
        }
    }
    if (pkt.dst != myId) return;

    if (pkt.type == pager::Type::Pong) {
        // Late or foreign answers are dropped; they never touch the message log.
        if (!rangeTest.waiting || pkt.src != rangeTest.dst || pkt.seq != rangeTest.seq) return;
        RangePing& r = rangeTest.results[rangeTest.sent - 1];
        r.acked = true;
        r.rssi = rssi;
        r.snr = radio.getSNR();
        if (pkt.len >= pager::kAckPayloadLen) {
            r.pagerRssi = (int8_t)pkt.payload[2];
            r.pagerSnr4 = (int8_t)pkt.payload[3];
        }
        rangeTest.waiting = false;
        if (rangeTest.sent >= rangeTest.count) rangeTest.running = false;
        return;
    }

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
            if (m && (m->state == State::Sending || m->state == State::Failed)) {
                // NOTE: a broadcast stops retrying on the first ACK from any pager
                if (PagerInfo* p = findPager(pkt.src)) {
                    p->acked++;
                    p->tries += m->tries;
                }
                m->state = State::Delivered;
                m->ackFrom = pkt.src;
                m->rssi = rssi;
                messageChanged(*m);
                if (m == current) {
                    if (m->dst == pager::kBroadcast) holdUntil = m->deadline;
                    current = nullptr;
                }
                setStatus("%s: доставлено", who);
            }
            break;
        case pager::Type::Read:
            // Only for a message that went out: a READ for a still-queued seq
            // is stale or replayed.
            if (m && m->state != State::Queued) {
                m->state = State::Read;
                m->ackFrom = pkt.src;
                m->rssi = rssi;
                messageChanged(*m);
                if (m == current) current = nullptr;
                setStatus("%s: прочитано", who);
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
    if (current->tries < kMaxTries || current->state == State::Queued) {
        transmit(*current);
    } else {
        current->state = State::Failed;
        messageChanged(*current);
        setStatus("#%03u нет ответа", current->seq % 1000);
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
    // Channels to scan: the region's plan, or the whole band.
    const regions::Region* reg = regions::find(cfg.region.c_str());
    scanCount = 0;
    if (reg && reg->count) {
        for (int i = 0; i < reg->count; i++) scanFreqs[scanCount++] = reg->channels[i].khz;
    } else {
        for (uint32_t f = kScanStartKHz; f <= pager::kFreqMaxKHz && scanCount < kScanMax; f += kScanStepKHz) {
            scanFreqs[scanCount++] = f;
        }
    }
    for (int ch = 0; ch < scanCount; ch++) {
        scanChannelNow = ch;
        ScanResult& r = scanResults[ch];
        r = ScanResult{};
        setStatus("скан %d/%d", ch + 1, scanCount);
        draw();

        radio.standby();
        radio.setFrequency(pager::freqMHz(scanFreqs[ch]));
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
    pager::configureRadio(radio, cfg.freqKHz, modem(), cfg.power);
    radioIrq = false;
    setStatus("скан готов");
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
        if (r == Resolve::Waiting) return sendError(409, "this pager has not reported in yet; flash its firmware and wait for it");
        if (r == Resolve::Unknown) return sendError(400, "to must be a known pager name or a hex ID like 1A2B");
    }

    // A message that alone exceeds the channel's hourly airtime could never go.
    {
        static uint8_t enc[pager::kMaxPayload];
        size_t n = pager::encodeText(text, enc, sizeof(enc));
        uint32_t limit = airtimeLimitMs();
        if (limit && packetAirtimeMs(n) > limit) {
            return sendError(400, "message too long for this channel's airtime limit; shorten it or pick a channel with a larger limit");
        }
    }
    uint16_t seq = enqueue(dst, text);
    if (!seq) return sendError(503, "queue full");
    JsonDocument resp;
    resp["seq"] = seq;
    resp["state"] = "queued";
    resp["truncated"] = pager::encodedTextLen(text) > pager::kMaxPayload;
    sendJson(202, resp);
}

void putPager(JsonObject o, const char* idKey, const char* nameKey, uint16_t id) {
    char hex[8];
    snprintf(hex, sizeof(hex), "%04X", id);
    o[idKey] = hex;
    if (const char* name = pagerName(id)) o[nameKey] = name;
}

void messageJson(JsonObject o, const Outgoing& m) {
    o["seq"] = m.seq;
    if (m.dst == pager::kBroadcast) {
        o["to"] = "all";
    } else {
        putPager(o, "to", "to_name", m.dst);
    }
    o["text"] = m.text;
    if (m.created) o["created"] = m.created;
    o["state"] = stateName(m.state);
    o["tries"] = m.tries;
    if (m.ackFrom) {
        putPager(o, "from_pager", "from_name", m.ackFrom);
        o["rssi"] = m.rssi;
    }
}

void apiMessages() {
    if (!authorized()) return;
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    // Newest first
    for (int i = 0; i < kLogSize; i++) {
        Outgoing* m = findBySeq(txSeq - i);
        if (m) messageJson(arr.add<JsonObject>(), *m);
    }
    sendJson(200, doc);
}

void pagersJson(JsonArray arr, bool live) {
    for (auto& p : pagers) {
        if (p.used) pagerJson(arr.add<JsonObject>(), p, live);
    }
}

void pagerJson(JsonObject o, const PagerInfo& p, bool live) {
    if (p.id) {
        char hex[8];
        snprintf(hex, sizeof(hex), "%04X", p.id);
        o["id"] = hex;
    }
    o["name"] = p.name;
    if (p.reported[0] && strcmp(p.reported, p.name) != 0) o["reported"] = p.reported;
    if (p.seen) {
        o["rssi"] = p.rssi;
        // Only for live answers: in a retained MQTT payload it would be stale
        // the moment it is stored. last_seen (unix) carries the same there.
        if (live) o["seen_s_ago"] = (millis() - p.lastSeenMs) / 1000;
    }
    if (p.lastSeen) o["last_seen"] = p.lastSeen;
    if (p.batteryMv) o["battery_mv"] = p.batteryMv;
    if (p.releasedFp && p.releasedFp != radioFingerprint()) o["outdated"] = true;
    if (p.pagerRssi) {
        o["pager_rssi"] = p.pagerRssi;
        o["pager_snr"] = p.pagerSnr4 / 4.0;
    }
    if (p.msgs) {
        o["msgs"] = p.msgs;
        o["acked"] = p.acked;
        o["avg_tries"] = p.acked ? round(10.0 * p.tries / p.msgs) / 10 : 0;
    }
}

void apiPagers() {
    if (!authorized()) return;
    JsonDocument doc;
    pagersJson(doc.to<JsonArray>());
    sendJson(200, doc);
}

void apiPagersPost() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;
    String action = req["action"] | "";
    const char* name = req["name"] | "";
    const char* idStr = req["id"] | "";

    PagerInfo* target = nullptr;
    if (*idStr) {
        uint16_t id = strtoul(idStr, nullptr, 16);
        target = findPager(id);
        if (!target) return sendError(404, "no pager with this ID");
    } else if (action != "add" && *name) {
        target = findPagerByName(name);
        if (!target) return sendError(404, "no pager with this name");
    }

    if (action == "add") {
        // Registering the same name again (firmware downloaded twice) is fine.
        PagerInfo* existing = findPagerByName(name);
        if (!existing) {
            if (const char* err = checkPagerName(name, nullptr)) return sendError(400, err);
            PagerInfo* p = allocPager();
            p->used = true;
            copyUtf8(p->name, sizeof(p->name), name);
        }
    } else if (action == "rename") {
        if (!target) return sendError(400, "id is required");
        const char* newName = req["new_name"] | name;
        if (const char* err = checkPagerName(newName, target)) return sendError(400, err);
        copyUtf8(target->name, sizeof(target->name), newName);
    } else if (action == "delete") {
        if (!target) return sendError(400, "id or name is required");
        // Deleting needs the name (or ID) typed again, so a stray click or
        // request cannot drop a pager.
        char hex[8];
        snprintf(hex, sizeof(hex), "%04X", target->id);
        const char* confirm = req["confirm"] | "";
        bool ok = target->name[0] ? strcmp(confirm, target->name) == 0 : strcasecmp(confirm, hex) == 0;
        if (!ok) return sendError(409, "confirm must repeat the pager name (or ID if it has no name)");
        mqttClearPager(target->id);
        *target = PagerInfo{};
    } else {
        return sendError(400, "action must be add, rename or delete");
    }
    savePagers();
    apiPagers();
}

void statusJson(JsonDocument& doc) {
    char id[8];
    snprintf(id, sizeof(id), "%04X", myId);
    doc["id"] = id;
    doc["name"] = baseDisplayName();
    doc["ip"] = WiFi.localIP().toString();
    doc["wifi_rssi"] = WiFi.RSSI();
    doc["firmware_built"] = __DATE__ " " __TIME__;
    doc["pager_firmware_bytes"] = (uint32_t)(pagerUf2End - pagerUf2Start);
    doc["mqtt_connected"] = mqtt.connected();
    doc["queued"] = queuedCount();
    doc["uptime_s"] = millis() / 1000;
    doc["freq_mhz"] = pager::freqMHz(cfg.freqKHz);
    doc["power_dbm"] = cfg.power;
    doc["mode"] = cfg.mode;
    doc["mode_name"] = pager::modeName(cfg.mode);
    JsonObject s = doc["sensor"].to<JsonObject>();
    s["type"] = env.type == Sensor::Bme280 ? "BME280" : env.type == Sensor::Bmp280 ? "BMP280" : "none";
    if (env.type != Sensor::None) {
        s["bus"] = env.bus;
        if (!isnan(env.tempC)) {
            s["temp_c"] = round(env.tempC * 10) / 10;
            if (!isnan(env.humidity)) s["humidity"] = round(env.humidity * 10) / 10;
            s["pressure_hpa"] = round(env.pressureHpa * 10) / 10;
        }
    }
    JsonObject r = doc["rtc"].to<JsonObject>();
    r["present"] = rtcInfo.present;
    if (rtcInfo.present) r["lost_power"] = rtcInfo.lostPower;
    if (env.type != Sensor::None) s["addr"] = env.addr;
    JsonArray found = doc["i2c"].to<JsonArray>();
    for (int i = 0; i < i2cFoundCount; i++) {
        JsonObject o = found.add<JsonObject>();
        o["bus"] = i2cFound[i].bus;
        o["addr"] = i2cFound[i].addr;
    }
    if (rtcInfo.present) r["bus"] = rtcInfo.bus;
    if (timeValid()) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
        doc["time"] = buf;
    }
    doc["time_source"] = timeSource;
    static const char* resetNames[] = {"unknown", "power", "ext", "soft", "panic", "int_wdt", "task_wdt", "wdt",
                                       "deepsleep", "brownout", "sdio"};
    int rr = (int)esp_reset_reason();
    doc["reset_reason"] = rr >= 0 && rr < 11 ? resetNames[rr] : "other";
    doc["min_free_heap"] = ESP.getMinFreeHeap();
    doc["airtime_hour_ms"] = airtimeUsedMs();
    doc["airtime_limit_ms"] = airtimeLimitMs();  // 0: no duty-cycle limit
}

void apiStatus() {
    if (!authorized()) return;
    JsonDocument doc;
    statusJson(doc);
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
    rtcNeedsWrite = true;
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
    doc["base_name"] = cfg.baseName;
    doc["mqtt_host"] = cfg.mqttHost;
    doc["mqtt_port"] = cfg.mqttPort;
    doc["mqtt_user"] = cfg.mqttUser;
    doc["mqtt_pass_set"] = !cfg.mqttPass.isEmpty();
    doc["mqtt_topic"] = cfg.mqttTopic;
    doc["mqtt_connected"] = mqtt.connected();
    doc["ha_discovery"] = cfg.haDiscovery;
    doc["oled_off_min"] = cfg.oledOffMin;
    doc["ip_mode"] = cfg.staticIp ? "static" : "dhcp";
    doc["static_ip"] = cfg.ip;
    doc["gateway"] = cfg.gateway;
    doc["netmask"] = cfg.netmask;
    doc["dns"] = cfg.dns;
    char freq[12];
    snprintf(freq, sizeof(freq), "%lu.%03lu", (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000));
    doc["freq"] = freq;  // string, so "869.525" does not come back as 869.5250000001
    doc["region"] = cfg.region;
    if (freqMovedFromKHz) doc["freq_moved_from"] = pager::freqMHz(freqMovedFromKHz);
    JsonArray regs = doc["regions"].to<JsonArray>();
    for (const regions::Region& r : regions::kRegions) {
        JsonObject o = regs.add<JsonObject>();
        o["id"] = r.id;
        o["name"] = r.name;
        JsonArray chs = o["channels"].to<JsonArray>();
        for (int i = 0; i < r.count; i++) {
            JsonObject c = chs.add<JsonObject>();
            char f[12];
            snprintf(f, sizeof(f), "%lu.%03lu", (unsigned long)(r.channels[i].khz / 1000),
                     (unsigned long)(r.channels[i].khz % 1000));
            c["freq"] = f;
            c["max_dbm"] = r.channels[i].maxDbm;
            c["duty_pct"] = r.channels[i].dutyPct10 / 10.0;
        }
    }
    doc["freq_min"] = pager::freqMHz(pager::kFreqMinKHz);
    doc["freq_max"] = pager::freqMHz(pager::kFreqMaxKHz);
    doc["power"] = cfg.power;
    doc["pager_power"] = cfg.pagerPower;
    doc["power_min"] = pager::kTxPowerMinDbm;
    doc["power_max"] = pager::kTxPowerMaxDbm;
    doc["mode"] = cfg.mode;
    doc["cr"] = cfg.cr;
    doc["wake_ms"] = cfg.wakeMs;
    doc["radio_fp"] = radioFingerprint();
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

int settingsError(const char*& err, int code, const char* msg) {
    err = msg;
    return code;
}

// Validates everything first, then saves and applies, so a bad field changes
// nothing. Used by POST /api/settings and by config import. Returns an HTTP
// status; on failure err says why.
int applySettings(JsonObjectConst req, const char*& err) {

    JsonVariantConst fq = req["freq"];
    JsonVariantConst md = req["mode"];
    JsonVariantConst pw = req["power"];
    JsonVariantConst k = req["key"];
    // The scan serves HTTP between measurements; retuning now would spoil it.
    if ((!fq.isNull() || !md.isNull() || !pw.isNull() || !k.isNull() || !req["cr"].isNull() ||
         !req["wake_ms"].isNull()) &&
        (scanState == ScanState::Queued || scanState == ScanState::Running)) {
        return settingsError(err, 409, "frequency scan in progress");
    }
    if (!md.isNull() && (!md.is<int>() || md.as<int>() < 0 || md.as<int>() >= pager::kModeCount)) {
        return settingsError(err, 400, "mode must be 0..3");
    }
    JsonVariantConst crv = req["cr"];
    JsonVariantConst wk = req["wake_ms"];
    if (!crv.isNull() && (!crv.is<int>() || !pager::validCr(crv.as<int>()))) {
        return settingsError(err, 400, "cr must be 5..8 (coding rate 4/5..4/8)");
    }
    if (!wk.isNull() && (!wk.is<int>() || !pager::validWake(wk.as<int>()))) {
        return settingsError(err, 400, "wake_ms must be 0, 1000, 2000 or 4000");
    }
    if (!pw.isNull() && (!pw.is<int>() || !pager::validPower(pw.as<int>()))) {
        return settingsError(err, 400, "power must be -9..22 dBm");
    }
    JsonVariantConst rg = req["region"];
    const regions::Region* region = regions::find(cfg.region.c_str());
    if (!rg.isNull()) {
        region = rg.is<const char*>() ? regions::find(rg.as<const char*>()) : nullptr;
        if (!region) return settingsError(err, 400, "unknown region");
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
            return settingsError(err, 400, "freq must be in MHz within 863.063..869.937");
        }
    }
    // The resulting frequency and power must fit the (new) region's plan.
    // Checked only when one of them changes, so other settings still save.
    JsonVariantConst ppw = req["pager_power"];
    if (!ppw.isNull() && (!ppw.is<int>() || !pager::validPower(ppw.as<int>()))) {
        return settingsError(err, 400, "pager_power must be -9..22 dBm");
    }
    int power = pw.isNull() ? cfg.power : pw.as<int>();
    int pagerPower = ppw.isNull() ? cfg.pagerPower : ppw.as<int>();
    if (region->count && (!rg.isNull() || !fq.isNull() || !pw.isNull() || !ppw.isNull())) {
        const regions::Channel* ch = regions::channel(*region, freqKHz);
        if (!ch) return settingsError(err, 400, "this frequency is not a channel of the selected region");
        if (power > ch->maxDbm || pagerPower > ch->maxDbm) {
            return settingsError(err, 400, "power is above the limit of this channel");
        }
    }
    uint8_t key[pager::kKeyLen];
    if (!k.isNull()) {
        if (!k.is<const char*>()) return settingsError(err, 400, "key must be a string");
        const char* s = k.as<const char*>();
        if (*s && !pager::parseKey(s, key)) return settingsError(err, 400, "key must be 32 hex digits, or empty for the default key");
    }
    for (const char* f : {"wifi_ssid", "wifi_pass", "hostname", "timezone", "api_token"}) {
        if (!req[f].isNull() && !req[f].is<const char*>()) return settingsError(err, 400, "text fields must be strings");
    }
    if (req["wifi_ssid"].is<const char*>() && strlen(req["wifi_ssid"].as<const char*>()) > 32) {
        return settingsError(err, 400, "wifi_ssid is longer than 32 bytes");
    }
    if (req["wifi_pass"].is<const char*>()) {
        size_t n = strlen(req["wifi_pass"].as<const char*>());
        if (n && (n < 8 || n > 64)) {
            return settingsError(err, 400, "wifi_pass must be 8..63 characters (or a 64-hex PSK), or empty for an open network");
        }
    }
    if (req["hostname"].is<const char*>()) {
        const char* h = req["hostname"].as<const char*>();
        size_t n = strlen(h);
        bool ok = n > 0 && n <= 32 && h[0] != '-' && h[n - 1] != '-';
        for (size_t i = 0; ok && i < n; i++) ok = isalnum((unsigned char)h[i]) || h[i] == '-';
        if (!ok) return settingsError(err, 400, "hostname: 1..32 of a-z, 0-9, -, not starting or ending with -");
    }
    if (req["timezone"].is<const char*>()) {
        size_t n = strlen(req["timezone"].as<const char*>());
        if (n == 0 || n > 64) return settingsError(err, 400, "timezone must be 1..64 characters");
    }
    if (req["api_token"].is<const char*>() && strlen(req["api_token"].as<const char*>()) > 64) {
        return settingsError(err, 400, "api_token is longer than 64 characters");
    }

    for (const char* f : {"base_name", "mqtt_host", "mqtt_user", "mqtt_pass", "mqtt_topic"}) {
        if (!req[f].isNull() && !req[f].is<const char*>()) return settingsError(err, 400, "text fields must be strings");
    }
    if (req["base_name"].is<const char*>() && strlen(req["base_name"].as<const char*>()) > 32) {
        return settingsError(err, 400, "base_name is longer than 32 bytes");
    }
    if (!req["mqtt_port"].isNull() && (!req["mqtt_port"].is<int>() || req["mqtt_port"].as<int>() < 1 ||
                                       req["mqtt_port"].as<int>() > 65535)) {
        return settingsError(err, 400, "mqtt_port must be 1..65535");
    }
    if (req["mqtt_topic"].is<const char*>()) {
        const char* t = req["mqtt_topic"].as<const char*>();
        if (strlen(t) > 64 || strpbrk(t, "#+")) return settingsError(err, 400, "mqtt_topic: up to 64 characters, no # or +");
    }
    for (const char* f : {"mqtt_host", "mqtt_user", "mqtt_pass"}) {
        if (req[f].is<const char*>() && strlen(req[f].as<const char*>()) > 64) {
            return settingsError(err, 400, "mqtt fields are limited to 64 characters");
        }
    }

    if (!req["ha_discovery"].isNull() && !req["ha_discovery"].is<bool>()) {
        return settingsError(err, 400, "ha_discovery must be true or false");
    }
    if (!req["oled_off_min"].isNull() &&
        (!req["oled_off_min"].is<int>() || req["oled_off_min"].as<int>() < 0 || req["oled_off_min"].as<int>() > 1440)) {
        return settingsError(err, 400, "oled_off_min must be 0..1440 (0 = never)");
    }

    // Static IP: validate the resulting combination, not just the sent fields.
    bool ipFields = false;
    for (const char* f : {"ip_mode", "ip", "gateway", "netmask", "dns"}) {
        if (req[f].isNull()) continue;
        if (!req[f].is<const char*>()) return settingsError(err, 400, "ip fields must be strings");
        ipFields = true;
    }
    bool newStatic = cfg.staticIp;
    String newIp = cfg.ip, newGw = cfg.gateway, newMask = cfg.netmask, newDns = cfg.dns;
    if (ipFields) {
        if (req["ip_mode"].is<const char*>()) {
            String m = req["ip_mode"].as<const char*>();
            if (m != "dhcp" && m != "static") return settingsError(err, 400, "ip_mode must be dhcp or static");
            newStatic = m == "static";
        }
        if (req["ip"].is<const char*>()) newIp = req["ip"].as<const char*>();
        if (req["gateway"].is<const char*>()) newGw = req["gateway"].as<const char*>();
        if (req["netmask"].is<const char*>()) newMask = req["netmask"].as<const char*>();
        if (req["dns"].is<const char*>()) newDns = req["dns"].as<const char*>();
        if (newStatic) {
            IPAddress a;
            if (!a.fromString(newIp) || !a.fromString(newGw) || !a.fromString(newMask)) {
                return settingsError(err, 400, "static IP needs valid ip, gateway and netmask");
            }
            if (!newDns.isEmpty() && !a.fromString(newDns)) return settingsError(err, 400, "dns is not an IP address");
            IPAddress ip, gw, mask;
            ip.fromString(newIp);
            gw.fromString(newGw);
            mask.fromString(newMask);
            if (((uint32_t)ip & (uint32_t)mask) != ((uint32_t)gw & (uint32_t)mask) || ip == gw) {
                return settingsError(err, 400, "ip and gateway must differ and be in the same subnet");
            }
        }
    }

    bool radioChanged = false, wifiChanged = false;
    if (ipFields) {
        cfg.staticIp = newStatic;
        cfg.ip = newIp;
        cfg.gateway = newGw;
        cfg.netmask = newMask;
        cfg.dns = newDns;
        prefs.putBool("static_ip", cfg.staticIp);
        prefs.putString("ip", cfg.ip);
        prefs.putString("gateway", cfg.gateway);
        prefs.putString("netmask", cfg.netmask);
        prefs.putString("dns", cfg.dns);
        wifiChanged = true;
    }
    if (!rg.isNull()) {
        cfg.region = region->id;
        prefs.putString("region", cfg.region);
    }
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
    if (!ppw.isNull()) {
        cfg.pagerPower = ppw.as<int>();
        prefs.putInt("pager_power", cfg.pagerPower);
    }
    if (!md.isNull()) {
        cfg.mode = md.as<int>();
        prefs.putInt("mode", cfg.mode);
        radioChanged = true;
    }
    if (!crv.isNull()) {
        cfg.cr = crv.as<int>();
        prefs.putInt("cr", cfg.cr);
        radioChanged = true;
    }
    if (!wk.isNull()) {
        cfg.wakeMs = wk.as<int>();
        prefs.putInt("wake_ms", cfg.wakeMs);
        radioChanged = true;
    }
    if (!k.isNull()) {
        // An empty key means "make a new random one", not the shared default.
        if (*k.as<const char*>()) {
            memcpy(cfg.key, key, sizeof(key));
        } else {
            esp_fill_random(cfg.key, sizeof(cfg.key));
        }
        cfg.keySet = true;
        prefs.putBytes("key", cfg.key, sizeof(cfg.key));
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
    if (req["base_name"].is<const char*>()) {
        cfg.baseName = req["base_name"].as<const char*>();
        prefs.putString("base_name", cfg.baseName);
    }
    if (!req["oled_off_min"].isNull()) {
        cfg.oledOffMin = req["oled_off_min"].as<int>();
        prefs.putInt("oled_off", cfg.oledOffMin);
        wakeScreen();
    }
    if (!req["ha_discovery"].isNull() && req["ha_discovery"].as<bool>() != cfg.haDiscovery) {
        cfg.haDiscovery = req["ha_discovery"].as<bool>();
        prefs.putBool("ha_disc", cfg.haDiscovery);
        if (mqtt.connected()) {
            if (cfg.haDiscovery) {
                mqttHaPublish();
            } else {
                // Withdraw the entities from Home Assistant.
                String id = haBaseId();
                haRemove("notify", id + "_all");
                for (const char* k : {"temp_c", "humidity", "pressure_hpa"}) haRemove("sensor", id + "_" + k);
                for (auto& p : pagers) {
                    if (p.used && p.id) haRemovePager(p.id);
                }
            }
        }
    }
    // A new prefix leaves the old retained topics (even "online") behind;
    // empty them while still connected under the old prefix.
    if (req["mqtt_topic"].is<const char*>() && cfg.mqttTopic != req["mqtt_topic"].as<const char*>()) {
        mqttClearRetained();
    }
    bool mqttChanged = false;
    for (const char* f : {"mqtt_host", "mqtt_user", "mqtt_pass", "mqtt_topic"}) {
        if (!req[f].is<const char*>()) continue;
        String v = req[f].as<const char*>();
        String& dst = !strcmp(f, "mqtt_host") ? cfg.mqttHost : !strcmp(f, "mqtt_user") ? cfg.mqttUser
                      : !strcmp(f, "mqtt_pass") ? cfg.mqttPass : cfg.mqttTopic;
        dst = v;
        prefs.putString(f, v);
        mqttChanged = true;
    }
    if (!req["mqtt_port"].isNull()) {
        cfg.mqttPort = req["mqtt_port"].as<int>();
        prefs.putInt("mqtt_port", cfg.mqttPort);
        mqttChanged = true;
    }
    if (mqttChanged || req["base_name"].is<const char*>()) {
        if (mqtt.connected()) mqtt.publish(mqttTopic("status").c_str(), "offline", true);
        mqtt.disconnect();  // reconnect with the new settings (and republish info)
        mqttLastTry = 0;
        mqttRetryMs = kMqttRetryMinMs;
    }

    if (radioChanged) {
        applyRadioConfig();
        listen();
        setStatus("радио: р%d %d дБм", cfg.mode, cfg.power);
    }
    if (wifiChanged) {
        reconnectRequested = true;  // after this response is sent
        ipOnlyChange = req["wifi_ssid"].isNull() && req["wifi_pass"].isNull();
    }
    draw();
    return 200;
}

void apiSettingsPost() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;
    const char* err = nullptr;
    int code = applySettings(req.as<JsonObjectConst>(), err);
    if (code != 200) return sendError(code, err);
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
    doc["total"] = scanCount;
    if (scanState == ScanState::Done || scanState == ScanState::Running) {
        JsonArray arr = doc["results"].to<JsonArray>();
        int last = scanState == ScanState::Done ? scanCount : scanChannelNow;
        for (int ch = 0; ch < last; ch++) {
            const ScanResult& r = scanResults[ch];
            JsonObject o = arr.add<JsonObject>();
            char freq[12];
            snprintf(freq, sizeof(freq), "%lu.%03lu", (unsigned long)(scanFreqs[ch] / 1000),
                     (unsigned long)(scanFreqs[ch] % 1000));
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

// Everything needed to rebuild this base: settings (with WiFi password,
// network key, API token and MQTT password) and the pager registry.
void apiExport() {
    if (!authorized()) return;
    // The file holds the WiFi password and network key; the setup AP is open
    // to anyone in range, so export only from the home network.
    if (viaAp()) return sendError(403, "export is available only from the home network, not the setup AP");
    JsonDocument doc;
    doc["format"] = "pager-base-config";
    doc["version"] = 1;
    JsonObject st = doc["settings"].to<JsonObject>();
    st["base_name"] = cfg.baseName;
    st["wifi_ssid"] = cfg.wifiSsid;
    st["wifi_pass"] = cfg.wifiPass;
    st["ip_mode"] = cfg.staticIp ? "static" : "dhcp";
    st["ip"] = cfg.ip;
    st["gateway"] = cfg.gateway;
    st["netmask"] = cfg.netmask;
    st["dns"] = cfg.dns;
    char freq[12];
    snprintf(freq, sizeof(freq), "%lu.%03lu", (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000));
    st["region"] = cfg.region;
    st["freq"] = freq;
    st["mode"] = cfg.mode;
    st["cr"] = cfg.cr;
    st["wake_ms"] = cfg.wakeMs;
    st["power"] = cfg.power;
    st["pager_power"] = cfg.pagerPower;
    char key[2 * pager::kKeyLen + 1] = "";
    if (cfg.keySet) pager::formatKey(cfg.key, key);
    st["key"] = key;
    st["hostname"] = cfg.hostname;
    st["timezone"] = cfg.timezone;
    st["api_token"] = cfg.apiToken;
    st["mqtt_host"] = cfg.mqttHost;
    st["mqtt_port"] = cfg.mqttPort;
    st["mqtt_user"] = cfg.mqttUser;
    st["mqtt_pass"] = cfg.mqttPass;
    st["mqtt_topic"] = cfg.mqttTopic;
    st["ha_discovery"] = cfg.haDiscovery;
    st["oled_off_min"] = cfg.oledOffMin;
    JsonArray arr = doc["pagers"].to<JsonArray>();
    for (auto& p : pagers) {
        if (!p.used) continue;
        JsonObject o = arr.add<JsonObject>();
        o["id"] = p.id;
        o["name"] = p.name;
        o["fp"] = p.releasedFp;
    }
    String name = cfg.hostname + "-config.json";
    server.sendHeader("Content-Disposition", "attachment; filename=\"" + name + "\"");
    sendJson(200, doc);
}

// Applies an export from this or another base. Settings go through the same
// checks as /setup; the base reboots afterwards so everything takes effect.
void apiImport() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;
    if (strcmp(req["format"] | "", "pager-base-config") != 0) return sendError(400, "not a pager base config file");
    // Cloning: keep what must differ between bases on one network.
    JsonDocument settings;
    settings.set(req["settings"]);
    if (req["keep_identity"] | false) {
        for (const char* f : {"base_name", "hostname", "ip_mode", "ip", "gateway", "netmask", "dns", "mqtt_topic"}) {
            settings.remove(f);
        }
    }
    const char* err = nullptr;
    int code = applySettings(settings.as<JsonObjectConst>(), err);
    if (code != 200) return sendError(code, err);
    if (req["pagers"].is<JsonArrayConst>()) {
        // Clear every old per-pager topic; savePagers() republishes the new set.
        for (auto& p : pagers) {
            if (p.used) mqttClearPager(p.id);
            p = PagerInfo{};
        }
        int i = 0;
        for (JsonObjectConst o : req["pagers"].as<JsonArrayConst>()) {
            if (i >= kMaxPagers) break;
            const char* name = o["name"] | "";
            uint16_t id = o["id"] | 0;
            if (!id && !*name) continue;
            // Names go into baked-in settings text later: same rules as the UI.
            if (*name && strpbrk(name, "#\r\n")) continue;
            // No duplicate IDs or names (a hand-edited file could have them).
            if ((id && findPager(id)) || (*name && findPagerByName(name))) continue;
            PagerInfo& p = pagers[i++];
            p.used = true;
            p.id = id;
            copyUtf8(p.name, sizeof(p.name), name);
            p.releasedFp = o["fp"] | 0;
        }
        savePagers();
    }
    server.send(202, "application/json", "{\"state\":\"imported, rebooting\"}");
    rebootRequested = true;
}

// Settings text in the key=value format the pager parses (config.cpp).
String pagerConfigText(const char* name) {
    char buf[240], key[2 * pager::kKeyLen + 1] = "";
    if (cfg.keySet) pager::formatKey(cfg.key, key);
    snprintf(buf, sizeof(buf), "name=%s\nfreq=%lu.%03lu\npower=%d\nmode=%d\ncr=%d\nwake=%d\nkey=%s\n", name,
             (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000), cfg.pagerPower, cfg.mode, cfg.cr,
             cfg.wakeMs, key);
    return buf;
}

// UF2 block: 32-byte header, 476 bytes of data (256 used), 4-byte end magic.
constexpr size_t kUf2Block = 512;
constexpr uint32_t kUf2Magic0 = 0x0A324655, kUf2Magic1 = 0x9E5D5157, kUf2MagicEnd = 0x0AB16F30;
constexpr uint32_t kUf2FlagFamily = 0x00002000, kUf2FamilyNrf52840 = 0xADA52840;

void putLe32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = v >> (8 * i);
}

void servePagerFirmware() {
    size_t len = pagerUf2End - pagerUf2Start;
    if (!len || len % kUf2Block) return sendError(404, "pager firmware was not embedded in this build");
    server.sendHeader("Content-Disposition", "attachment; filename=\"meshpocket.uf2\"");
    server.send_P(200, "application/octet-stream", (PGM_P)pagerUf2Start, len);
}

// The firmware plus one more flash page that carries the settings
// (pager_proto.h, kProvisionAddr). Every block's total count is rewritten so
// the bootloader waits for the extra blocks. POST with a JSON body, so a
// web page the user happens to open cannot trigger it.
void apiPagerRelease() {
    if (!authorized()) return;  // the image holds the network key
    JsonDocument req;
    if (!readJsonBody(req)) return;
    size_t len = pagerUf2End - pagerUf2Start;
    if (!len || len % kUf2Block) return sendError(404, "pager firmware was not embedded in this build");
    String name = req["name"] | "";
    name.trim();
    PagerInfo* existing = findPagerByName(name.c_str());
    if (!existing) {
        if (const char* err = checkPagerName(name.c_str(), nullptr)) return sendError(400, err);
        existing = allocPager();
        existing->used = true;
        copyUtf8(existing->name, sizeof(existing->name), name.c_str());
    }
    existing->releasedFp = radioFingerprint();
    savePagers();

    static uint8_t page[pager::kProvisionPage];
    memset(page, 0xFF, sizeof(page));
    String text = pagerConfigText(name.c_str());
    putLe32(page, pager::kProvisionMagic);
    putLe32(page + 4, text.length());
    putLe32(page + 8, pager::crc32((const uint8_t*)text.c_str(), text.length()));
    memcpy(page + pager::kProvisionHeader, text.c_str(), text.length());

    const uint32_t fwBlocks = len / kUf2Block;
    const uint32_t extraBlocks = pager::kProvisionPage / 256;
    const uint32_t total = fwBlocks + extraBlocks;
    server.sendHeader("Content-Disposition", "attachment; filename=\"meshpocket-configured.uf2\"");
    server.setContentLength(total * kUf2Block);
    server.send(200, "application/octet-stream", "");

    uint8_t block[kUf2Block];
    for (uint32_t i = 0; i < fwBlocks; i++) {
        memcpy(block, pagerUf2Start + i * kUf2Block, kUf2Block);
        putLe32(block + 24, total);  // numBlocks
        server.sendContent((const char*)block, kUf2Block);
    }
    for (uint32_t i = 0; i < extraBlocks; i++) {
        memset(block, 0, sizeof(block));
        putLe32(block, kUf2Magic0);
        putLe32(block + 4, kUf2Magic1);
        putLe32(block + 8, kUf2FlagFamily);
        putLe32(block + 12, pager::kProvisionAddr + i * 256);
        putLe32(block + 16, 256);
        putLe32(block + 20, fwBlocks + i);
        putLe32(block + 24, total);
        putLe32(block + 28, kUf2FamilyNrf52840);
        memcpy(block + 32, page + i * 256, 256);
        putLe32(block + kUf2Block - 4, kUf2MagicEnd);
        server.sendContent((const char*)block, kUf2Block);
    }
}

void apiRangeTestGet() {
    if (!authorized()) return;
    JsonDocument doc;
    doc["running"] = rangeTest.running;
    if (rangeTest.dst) putPager(doc.as<JsonObject>(), "to", "to_name", rangeTest.dst);
    doc["count"] = rangeTest.count;
    doc["sent"] = rangeTest.sent;
    doc["interval"] = rangeTest.intervalS;
    int acked = 0, done = 0;
    JsonArray arr = doc["results"].to<JsonArray>();
    for (int i = 0; i < rangeTest.sent; i++) {
        const RangePing& r = rangeTest.results[i];
        bool pending = rangeTest.waiting && i == rangeTest.sent - 1;
        JsonObject o = arr.add<JsonObject>();
        o["n"] = i + 1;
        o["state"] = pending ? "waiting" : r.acked ? "ok" : "lost";
        if (r.acked) {
            o["rssi"] = r.rssi;
            o["snr"] = round(r.snr * 10) / 10;
            o["pager_rssi"] = r.pagerRssi;
            o["pager_snr"] = r.pagerSnr4 / 4.0;
            acked++;
        }
        if (!pending) done++;
    }
    doc["delivered_pct"] = done ? round(1000.0 * acked / done) / 10 : 0;
    sendJson(200, doc);
}

void apiRangeTestPost() {
    if (!authorized()) return;
    JsonDocument req;
    if (!readJsonBody(req)) return;
    if (strcmp(req["action"] | "", "stop") == 0) {
        rangeTest.running = false;
        rangeTest.waiting = false;
        return apiRangeTestGet();
    }
    uint16_t dst;
    const char* to = req["to"] | "";
    if (!*to || resolvePager(to, dst) != Resolve::Ok) return sendError(400, "to must be a pager that has reported in");
    int count = req["count"] | 20, interval = req["interval"] | 5;
    if (count < 1 || count > kRangeMax || interval < 2 || interval > 60) {
        return sendError(400, "count 1..50, interval 2..60 seconds");
    }
    rangeTest.running = true;
    rangeTest.waiting = false;
    rangeTest.dst = dst;
    rangeTest.count = count;
    rangeTest.intervalS = interval;
    rangeTest.sent = 0;
    rangeTest.nextAt = millis();
    apiRangeTestGet();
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
    server.on("/api/pagers", HTTP_POST, apiPagersPost);
    server.on("/api/status", HTTP_GET, apiStatus);
    server.on("/api/settings", HTTP_GET, apiSettingsGet);
    server.on("/api/settings", HTTP_POST, apiSettingsPost);
    server.on("/api/wifi/scan", HTTP_GET, apiWifiScan);
    server.on("/api/scan", HTTP_GET, apiScanGet);
    server.on("/api/scan", HTTP_POST, apiScanPost);
    server.on("/api/reboot", HTTP_POST, apiReboot);
    server.on("/api/time", HTTP_POST, apiTime);
    server.on("/api/rangetest", HTTP_GET, apiRangeTestGet);
    server.on("/api/rangetest", HTTP_POST, apiRangeTestPost);
    server.on("/api/export", HTTP_GET, apiExport);
    server.on("/api/import", HTTP_POST, apiImport);
    server.on("/pager.uf2", HTTP_GET, servePagerFirmware);
    server.on("/api/pager/release", HTTP_POST, apiPagerRelease);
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
            if (serialLine.length() < pager::kMaxTextUtf8 + pager::kMaxName + 2) serialLine += c;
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
    if (!LittleFS.begin(true)) Serial.println("LittleFS failed; registry and log will not persist");
    loadPagers();
    bool restored = loadMessages();
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    // With no saved log, start at random so a reflashed base does not reuse
    // seq numbers that pagers still remember and would drop as duplicates.
    if (!restored) txSeq = esp_random();
    pingSeq = esp_random();
    nextBeacon = kBeaconFirstMs + esp_random() % kBeaconEveryMs;
    lastScreenActivity = millis();

    splash("датчики");
    Wire1.begin(kSensorSda, kSensorScl, 100000);
    scanI2c();
    probeSensor();
    probeRtc();

    splash("радио");
    loraSpi.begin(kLoraSck, kLoraMiso, kLoraMosi, kLoraNss);
    int16_t st = radio.begin(pager::freqMHz(cfg.freqKHz), pager::kBandwidthKHz,
                             pager::modeSF(cfg.mode), cfg.cr, pager::kSyncWord,
                             cfg.power, pager::preambleSymbols(modem()),
                             pager::kTcxoVoltage, false);
    if (st == RADIOLIB_ERR_NONE) st = radio.setDio2AsRfSwitch(true);
    if (st == RADIOLIB_ERR_NONE) st = pager::configureRadio(radio, cfg.freqKHz, modem(), cfg.power);
    if (st != RADIOLIB_ERR_NONE) {
        setStatus("радио: ошибка %d", st);
        statusUntil = UINT32_MAX / 2 + millis();  // keep it on screen
        draw();
        while (true) delay(1000);
    }
    radio.setDio1Action(onRadioIrq);

    splash("WiFi");
    applyTimezone();
    setupHttp();
    mqtt.setBufferSize(8192);  // pager list ~100 bytes per pager; get/result up to 20 messages
    mqtt.setSocketTimeout(2);
    mqttNet.setTimeout(2000);
    mqtt.setCallback(onMqttMessage);
    if (MDNS.begin(cfg.hostname.c_str())) MDNS.addService("http", "tcp", 80);
    if (cfg.wifiSsid.isEmpty()) {
        enterApMode();
    } else {
        startSta();
        setNet(Net::Connecting);
    }

    if (freqMovedFromKHz) {
        Serial.printf("frequency %.3f MHz is not a channel of region %s, moved to %.3f\n",
                      pager::freqMHz(freqMovedFromKHz), cfg.region.c_str(), pager::freqMHz(cfg.freqKHz));
        setStatus("частота > %lu.%03lu", (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000));
        statusUntil = millis() + 30000;
    }
    Serial.printf("base %04X ready, %.3f MHz, mode %d, %d dBm\n", myId, pager::freqMHz(cfg.freqKHz), cfg.mode,
                  cfg.power);
    draw();
    listen();
}

void loop() {
    netLoop();

    // OLED, checked once a second: the minute changed or the clock first
    // synced, an event text expired, or the AP row flips name/address.
    static uint32_t lastScreenCheck = 0;
    static bool statusShown = false;
    if (millis() - lastScreenCheck >= 1000) {
        lastScreenCheck = millis();
        bool redrawNow = false;
        if (timeValid()) {
            time_t now = time(nullptr);
            struct tm lt;
            localtime_r(&now, &lt);
            redrawNow |= lt.tm_hour * 60 + lt.tm_min != drawnMinute;
        }
        bool showing = (int32_t)(millis() - statusUntil) < 0;
        redrawNow |= showing != statusShown || (showing && status[0]);
        statusShown = showing;
        // The text row alternates every 3 s on the AP and with a sensor.
        static uint32_t apPhase = 0;
        if ((apActive() || env.type != Sensor::None) && millis() / 3000 != apPhase) {
            apPhase = millis() / 3000;
            redrawNow = true;
        }
        if (redrawNow) draw();
    }

    if (rtcNeedsWrite && rtcInfo.present && timeValid()) {
        rtcNeedsWrite = false;
        // Write on a second boundary: the DS3231 restarts its 1 Hz count at
        // the write, so a mid-second write would leave it behind.
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        time_t sec = tv.tv_sec;
        while (gettimeofday(&tv, nullptr), tv.tv_sec == sec) delay(1);
        rtc.adjust(DateTime((uint32_t)tv.tv_sec));  // UTC; also clears the lost-power flag
        Serial.println("DS3231 set");
    }

    server.handleClient();
    mqttLoop();
    handleSerial();

    if (radioIrq) {
        radioIrq = false;
        handlePacket();
        listen();
    }
    checkTimeout();

    if (pagersDirty && millis() - lastPagersSave >= kPagersSaveMs) savePagers();
    if (pagersLiveDirty && mqtt.connected() && millis() - lastPagersPublish >= kPagersSaveMs) mqttPublishPagers();
    if (messagesDirty && (messagesUrgent || millis() - lastMessagesSave >= kMessagesSaveMs)) saveMessages();

    bool idle = !current && (int32_t)(millis() - holdUntil) >= 0;
    // Before startNext(), so a time answer does not wait for the whole queue;
    // held while a pager ACK is due, or the base would be deaf to it.
    if (idle && timeReply.pending && (int32_t)(millis() - timeReply.at) >= 0) {
        Tx r = sendTime();
        if (r == Tx::Busy) {
            timeReply.at = millis() + busyBackoffMs();
        } else {
            timeReply.pending = false;  // sent, or over budget: the pager asks again later
        }
    }
    if (env.type != Sensor::None && (int32_t)(millis() - env.nextRead) >= 0) {
        env.nextRead = millis() + kEnvEveryMs;
        if (readSensor()) {
            mqttPublishEnv();
            draw();
        }
    }
    if (idle && (int32_t)(millis() - nextBeacon) >= 0) {
        nextBeacon = millis() + kBeaconEveryMs;
        if (sendBeacon() == Tx::Busy) nextBeacon = millis() + busyBackoffMs();
    }
    if (idle) rangeTestStep();
    // A scan takes the radio off our frequency for ~35 s, so only when idle.
    if (idle && !rangeTest.waiting && scanState == ScanState::Queued) runScan();
    screenSaverLoop();
    if (!rangeTest.waiting) startNext();  // a ping's answer is due: do not talk over it

    if (rebootRequested) {
        if (pagersDirty) savePagers();
        if (messagesDirty) saveMessages();
        delay(300);  // let the HTTP response go out
        ESP.restart();
    }
}

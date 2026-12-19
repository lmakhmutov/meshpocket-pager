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
//   POST /api/update     new base firmware as a multipart file upload, base-merged.bin
//                        or firmware.bin, with the header "X-Update: 1", to the base's
//                        IP or <hostname>.local; the base reboots into it. Not over
//                        the setup AP.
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
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <atomic>
#include <vector>
#include <esp_app_format.h>
#include <esp_ota_ops.h>
#include <esp_sntp.h>
#include <lwip/sockets.h>
// lwIP's INADDR_NONE is 255.255.255.255 and would hide Arduino's 0.0.0.0
// constant, which WiFi.config() takes as "use DHCP".
#undef INADDR_NONE
#include <sys/stat.h>
#include <sys/time.h>

#include "pager_proto.h"
#include "regions.h"
#include "web_page.h"

// Web updates count on the bootloader going back to the previous firmware
// when a new one fails on trial (confirmFirmware()).
#ifndef CONFIG_APP_ROLLBACK_ENABLE
#error "the base needs a core built with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE"
#endif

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
constexpr const char* kFsMount = "/littlefs";  // LittleFS mount point in the VFS, for stat()
constexpr const char* kPagersFile = "/pagers.json";
constexpr const char* kOldMessagesFile = "/messages.json";  // the whole log in one file, read once to migrate
constexpr const char* kMessagesDir = "/msg";               // one file per log slot, plus the seq counter
constexpr const char* kMessagesSeqFile = "/msg/seq";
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
// A web-updated firmware that runs this long with WiFi up is kept (confirmFirmware()).
constexpr uint64_t kFirmwareConfirmMs = 60000;
// One on trial that has not finished setup() by then restarts and goes back.
constexpr uint64_t kBootGuardUs = 60 * 1000000ULL;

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
    TwoWire* wire = nullptr;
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
// Milliseconds since boot that do not wrap after 49 days like millis().
uint64_t uptimeMs() { return esp_timer_get_time() / 1000; }
TaskHandle_t radioTask = nullptr;  // woken by DIO1, see radioTaskLoop()
// Every radio (SPI) call takes radioLock: loop(), the web task (settings) and
// radioTaskLoop() all talk to the SX1262. Recursive, so helpers nest. Taken
// after stateLock, never the other way round.
SemaphoreHandle_t radioLock = nullptr;
struct RadioLocked {
    RadioLocked() { xSemaphoreTakeRecursive(radioLock, portMAX_DELAY); }
    ~RadioLocked() { xSemaphoreGiveRecursive(radioLock); }
};

// loop() runs the radio logic, storage, display and sensors; the web server
// has its own task (webTaskLoop). Both touch the message log, the pagers,
// cfg and the OLED, so each holds stateLock while it does. loop() holds it
// for a whole pass and gives it up only for long waits.
SemaphoreHandle_t stateLock = nullptr;  // recursive
TaskHandle_t loopTaskHandle = nullptr;
struct Locked {
    Locked() { xSemaphoreTakeRecursive(stateLock, portMAX_DELAY); }
    ~Locked() { xSemaphoreGiveRecursive(stateLock); }
};
// For a long wait in code that holds stateLock exactly once.
struct Unlocked {
    Unlocked() { xSemaphoreGiveRecursive(stateLock); }
    ~Unlocked() { xSemaphoreTakeRecursive(stateLock, portMAX_DELAY); }
};
uint16_t myId;
uint16_t txSeq = 0;
uint32_t freqMovedFromKHz = 0;  // set when loadSettings() had to move the frequency
// seq for TIME and Env broadcasts, so their CTR counter blocks differ even if
// two random nonces collide.
uint16_t serviceSeq = 0;

// Pager firmware embedded at build time (scripts/embed_pager.py).
extern const uint8_t pagerUf2Start[] asm("_binary_embed_pager_uf2_start");
extern const uint8_t pagerUf2End[] asm("_binary_embed_pager_uf2_end");

// MQTT runs in its own task (mqttTaskLoop), the only user of `mqtt`, so a
// slow or unreachable broker stalls only that task. loop() builds every
// payload, since it owns the message log, the pagers and cfg, and queues it.
WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);
constexpr size_t kMqttBufferSize = 8192;  // pager list ~100 bytes per pager; get/result up to 20 messages
// Retries back off from 15 s to 5 min while the broker stays unreachable.
constexpr uint32_t kMqttRetryMinMs = 15000;
constexpr uint32_t kMqttRetryMaxMs = 5 * 60000;
constexpr int kMqttOutQueue = 64;
constexpr int kMqttInQueue = 32;
// Per-pager topics are queued only while fewer than this many publishes wait,
// so a republish of every pager never holds them all on the heap at once.
constexpr UBaseType_t kMqttTrickleBelow = 8;

// A copy of the broker settings, so the MQTT task never reads cfg.
struct MqttConf {
    String host, user, pass, clientId, statusTopic, resultTopic;
    uint16_t port = 0;
    String subs[3];
};
struct MqttCmd {
    String topic, payload;
    bool retain = false;
    MqttConf* conf = nullptr;  // set: a new broker config instead of a publish
};
struct MqttIn {
    String topic, payload;
};
QueueHandle_t mqttOut = nullptr;  // loop() -> task, MqttCmd*
QueueHandle_t mqttIn = nullptr;   // task -> loop(), MqttIn*
MqttCmd* mqttCfgPending = nullptr;  // a Configure that did not fit the queue yet
std::atomic<bool> mqttUp{false};
std::atomic<bool> mqttJustConnected{false};  // loop() republishes the retained state
std::atomic<uint32_t> mqttDropped{0};
int mqttPagerCursor = -1;  // next pagers[] index for the per-pager state topics, -1 = done
int mqttHaCursor = -1;     // the same for the Home Assistant pager configs
// Retained per-pager topics to empty, also a few at a time: a prefix change
// or turning Home Assistant off can mean ~130 publishes. A new broker config
// waits until this is done, so the old session sends all of it.
struct {
    int next = -1;    // pagers[] index, -1 = idle
    String prefix;    // non-empty: empty <prefix>pager/XXXX
    bool ha = false;  // remove the Home Assistant pager entities
    std::vector<uint16_t> evicted;  // pagers removed mid-wipe, no longer in pagers[]
} mqttWipe;
bool mqttWipeSending = false;  // lets the wipe out after mqttConfigure() closed the old session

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
// Running a web-updated firmware that is not confirmed yet (confirmFirmware()).
bool firmwareTrial = false;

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
    bool dirty = false;  // its slot file needs writing
};
// Flushed to flash from loop(): a new message at once, state changes at most
// every kMessagesSaveMs. Only the changed slots are written.
bool messagesDirty = false;
bool messagesUrgent = false;
uint32_t lastMessagesSave = 0;
constexpr uint32_t kMessagesSaveMs = 5000;
void mqttPublishMessage(const Outgoing& m);

// A message changed state: save it and tell MQTT.
void messageChanged(Outgoing& m) {
    m.dirty = true;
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
    uint64_t lastSeenMs = 0;
    bool seen = false;  // heard since boot
};
PagerInfo pagers[kMaxPagers];
// Writes caused by radio traffic are deferred and rate-limited, so a burst
// of packets from new IDs cannot wear out the flash. Edits from the web
// are saved at once.
bool pagersDirty = false;
bool pagersUrgent = false;  // save on the next loop() pass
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
String scanRegion;  // the region the last scan covered: the one picked on the page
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

void IRAM_ATTR onRadioIrq() {
    radioIrq = true;
    BaseType_t woken = pdFALSE;
    if (radioTask) vTaskNotifyGiveFromISR(radioTask, &woken);
    portYIELD_FROM_ISR(woken);
}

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

// Writes to a temp file and renames it, so a power cut mid-write leaves the
// previous file intact.
bool writeTextFile(const char* path, const String& text) {
    String tmp = String(path) + ".tmp";
    File f = LittleFS.open(tmp, "w");
    if (!f) return false;
    bool ok = f.print(text) == text.length();
    f.close();
    return ok && LittleFS.rename(tmp, path);
}

// Runs a flash write without stateLock when loop() holds it: a write can take
// most of a second. The data is a copy by then. Only loop() writes files (the
// web task defers to it, see savePagers()).
template <typename F>
void withoutStateLock(F write) {
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    bool onLoop = me == loopTaskHandle && xSemaphoreGetMutexHolder(stateLock) == me;
    if (onLoop) xSemaphoreGiveRecursive(stateLock);
    write();
    if (onLoop) xSemaphoreTakeRecursive(stateLock, portMAX_DELAY);
}

bool writeJsonFile(const char* path, JsonDocument& doc) {
    String text;
    serializeJson(doc, text);
    bool ok = false;
    withoutStateLock([&] { ok = writeTextFile(path, text); });
    return ok;
}

// LittleFS.open(path, "r") logs an [E] line when the file is missing, and
// empty log slots are normal; stat() checks quietly.
bool fileExists(const char* path) {
    struct stat st;
    return stat((String(kFsMount) + path).c_str(), &st) == 0;
}

bool readJsonFile(const char* path, JsonDocument& doc) {
    if (!fileExists(path)) return false;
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
    if (xTaskGetCurrentTaskHandle() != loopTaskHandle) {
        // From the web task: loop() writes it at once, without stateLock.
        pagersDirty = pagersUrgent = true;
        return;
    }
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
    pagersDirty = pagersUrgent = false;  // before the write: a change made during it marks it again
    if (!writeJsonFile(kPagersFile, doc)) Serial.println("pagers: save failed");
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
    p->lastSeenMs = uptimeMs();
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

pager::Modem cfgModem() {
    pager::Modem m;
    m.mode = cfg.mode;
    m.cr = cfg.cr;
    m.wakeMs = cfg.wakeMs;
    return m;
}

// What the SX1262 runs with now. cfg can be ahead of it while a radio change
// waits for a delivery to finish (radioConfigPending), so every airtime, slot
// and duty-limit calculation uses this.
struct {
    pager::Modem modem;
    uint32_t freqKHz = 0;
    int power = 0;
    String region;
} radioNow;

void takeRadioSettings() {
    radioNow.modem = cfgModem();
    radioNow.freqKHz = cfg.freqKHz;
    radioNow.power = cfg.power;
    radioNow.region = cfg.region;
}

pager::Modem modem() { return radioNow.modem; }

void applyRadioConfig() {
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    takeRadioSettings();
    RadioLocked rl;
    radio.standby();
    pager::configureRadio(radio, radioNow.freqKHz, modem(), radioNow.power);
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
        WiFi.config(IPAddress(), IPAddress(), IPAddress());  // 0.0.0.0: back to DHCP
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
    Serial.printf("AP %s up at %s\r\n", apSsid, WiFi.softAPIP().toString().c_str());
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

bool wifiScanning = false;  // set by apiWifiScan(); the WiFi driver is not thread-safe

void netLoop() {
    if (wifiScanning) return;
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
                Serial.printf("WiFi up: http://%s/\r\n", WiFi.localIP().toString().c_str());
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
            {
                Unlocked u;
                for (int i = 0; i < 3; i++) {
                    digitalWrite(kLed, HIGH);
                    delay(150);
                    digitalWrite(kLed, LOW);
                    delay(150);
                }
            }
            draw();
        }
    } else {
        prgDown = 0;
        tokenCleared = false;
    }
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
            env.wire = b.wire;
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
            Serial.printf("sensor 0x%02X at 0x%02X on %s: %s\r\n", id, addr, b.name,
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
            Serial.printf("DS3231 on %s lost power; waiting for NTP or the browser\r\n", b.name);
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
        Serial.printf("DS3231 on %s, time %lu\r\n", b.name, (unsigned long)t);
        return;
    }
}

// The library's forced read waits for the BMP280 with no timeout, which would
// hang loop() if the chip dropped off the bus.
bool bmp280Measure() {
    TwoWire& w = *env.wire;
    w.beginTransmission(env.addr);
    w.write(0xF4);  // ctrl_meas: temperature and pressure x1, forced mode
    w.write(0x25);
    if (w.endTransmission()) return false;
    delay(8);  // one x1/x1 conversion is ~6.4 ms
    for (uint32_t t0 = millis(); millis() - t0 < 100; delay(2)) {
        w.beginTransmission(env.addr);
        w.write(0xF3);  // status
        if (w.endTransmission(false) || w.requestFrom(env.addr, (uint8_t)1) != 1) return false;
        if (!(w.read() & 0x08)) return true;  // not measuring
    }
    return false;
}

bool readSensor() {
    if (env.type == Sensor::Bme280) {
        if (!bme.takeForcedMeasurement()) return false;
        env.tempC = bme.readTemperature();
        env.humidity = bme.readHumidity();
        env.pressureHpa = bme.readPressure() / 100.0f;
    } else if (env.type == Sensor::Bmp280) {
        if (!bmp280Measure()) return false;
        env.tempC = bmp->readTemperature();
        env.humidity = NAN;
        env.pressureHpa = bmp->readPressure() / 100.0f;
    } else {
        return false;
    }
    return !isnan(env.tempC) && !isnan(env.pressureHpa);
}

// ---- Radio ----

void listen() {
    RadioLocked rl;
    radio.startReceive();
}

uint32_t timeOnAirUs(size_t len) {
    RadioLocked rl;
    return radio.getTimeOnAir(len);
}

// The packet on air. startTransmit() returns at once, so the web server and
// MQTT keep running during a 1-16 s send. While `active` and not `done`, only
// radioTaskLoop() may touch the radio; loop() takes it back in radioLoop().
struct {
    std::atomic<bool> active{false};
    std::atomic<bool> done{false};
    bool timedOut = false;
    pager::Type type = pager::Type::Msg;
    uint16_t seq = 0;
    uint32_t startedAt = 0, timeoutMs = 0, doneAt = 0;
    uint32_t waitMs = 0;  // ACK/Pong window, counted from TX done
} txNow;
bool radioConfigPending = false;  // settings changed mid-delivery, applied once idle

// A packet as radioTaskLoop() read it from the SX1262.
struct RxPacket {
    uint8_t buf[256];  // a foreign LoRa packet can be up to 255 bytes
    uint16_t len;
    int16_t rssi;
    float snr;
};
constexpr int kRxQueue = 8;
QueueHandle_t rxQueue = nullptr;  // radioTaskLoop() -> loop()
std::atomic<uint32_t> rxDropped{0};

constexpr uint32_t kCadTimeoutMs = 500;  // CAD is ~2 symbols, under 100 ms even at SF12

// One CAD, with a timeout: RadioLib's scanChannel() waits for DIO1 forever.
// Call with radioLock held and the DIO1 interrupt detached.
int16_t cadOnce() {
    int16_t st = radio.startChannelScan();
    if (st != RADIOLIB_ERR_NONE) return st;
    for (uint32_t t0 = millis(); !digitalRead(kLoraDio1); delay(1)) {
        if (millis() - t0 > kCadTimeoutMs) {
            radio.standby();
            return RADIOLIB_ERR_UNKNOWN;
        }
    }
    return radio.getChannelScanResult();
}

void stampTime(pager::Packet& pkt);

bool radioFree() { return !txNow.active; }

// ---- Airtime ----

// Our own TX time over the last hour, in one-minute buckets, checked against
// the channel's duty-cycle limit before each transmission.
uint32_t airtimeBuckets[60];
uint32_t airtimeMinute = 0;

uint32_t airtimeUsedMs() {
    uint32_t now = uptimeMs() / 60000;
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
    const regions::Region* r = regions::find(radioNow.region.c_str());
    const regions::Channel* ch = r ? regions::channel(*r, radioNow.freqKHz) : nullptr;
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
// starts the TX and returns. Sent means started: radioTaskLoop() puts the radio
// back in RX when DIO1 reports TX done.
// NOTE: CAD blocks for ~2 symbols (10 ms at SF9, ~100 ms at SF12).
Tx radioSend(pager::Packet& pkt, bool stamp = false) {
    if (txNow.active) return Tx::Busy;
    uint32_t ms = packetAirtimeMs(pkt.len);
    uint32_t limit = airtimeLimitMs();
    if (limit && ms > limit) return Tx::TooLong;
    if (!airtimeAllows(ms)) return Tx::OverBudget;
    RadioLocked rl;
    // A packet that landed but is not read yet would be overwritten by CAD
    // and TX, and one not parsed yet (an ACK, another base's TIME) may make
    // this TX needless; handle them first.
    if (radioIrq || uxQueueMessagesWaiting(rxQueue)) return Tx::Busy;
    radio.clearDio1Action();
    int16_t cad = cadOnce();  // ~2 symbols: another base or pager on air?
    if (cad != RADIOLIB_CHANNEL_FREE) {
        if (cad != RADIOLIB_LORA_DETECTED) {
            Serial.printf("CAD failed: %d\r\n", cad);
            setStatus("радио: CAD ошибка %d", cad);
        }
        radio.setDio1Action(onRadioIrq);
        listen();
        return Tx::Busy;
    }
    if (stamp) stampTime(pkt);
    uint8_t buf[pager::kMaxPacket];
    size_t n = cipher.seal(pkt, buf, sizeof(buf));
    txNow.type = pkt.type;
    txNow.seq = pkt.seq;
    txNow.startedAt = millis();
    txNow.timeoutMs = ms + ms / 2 + 1000;  // the estimate is close; this only catches a stuck radio
    txNow.waitMs = 0;
    txNow.done = false;
    radio.setDio1Action(onRadioIrq);
    int16_t st = radio.startTransmit(buf, n);
    if (st != RADIOLIB_ERR_NONE) {
        // Nothing went on air: retried like a busy channel, no airtime charged.
        Serial.printf("tx failed: %d\r\n", st);
        setStatus("радио: ошибка %d", st);
        listen();
        return Tx::Busy;
    }
    // radioTaskLoop() reads TX_DONE from the chip once it gets radioLock, so
    // an edge that came before this is not lost.
    digitalWrite(kLed, HIGH);
    txNow.active = true;
    xTaskNotifyGive(radioTask);
    airtimeUsedMs();  // rolls the buckets forward to now
    airtimeBuckets[airtimeMinute % 60] += ms;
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

// Writes the moment the packet will end, when the pager reads its clock.
// radioSend() calls it after CAD, right before the TX starts.
void stampTime(pager::Packet& pkt) {
    size_t n = pager::kHeaderLen + pkt.len + pager::kMicLen;
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    uint64_t ms = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000 + timeOnAirUs(n) / 1000;
    time_t sec = ms / 1000;
    pager::put32(pkt.payload, sec);
    pager::put16(pkt.payload + 4, (uint16_t)utcOffsetMinutes(sec));
    pager::put16(pkt.payload + 6, ms % 1000);
}

// Broadcast, so a second pager that asked meanwhile gets it too.
// Sensor fields of a beacon (pager_proto.h). False when there is no reading.
bool putEnv(uint8_t* e) {
    if (env.type == Sensor::None || isnan(env.tempC)) return false;
    pager::put16(e, (uint16_t)(int16_t)lroundf(env.tempC * 10));
    pager::put16(e + 2, isnan(env.humidity) ? pager::kNoHumidity : (uint16_t)lroundf(env.humidity * 10));
    pager::put16(e + 4, (uint16_t)lroundf(env.pressureHpa * 10));
    return true;
}

Tx sendTime() {
    pager::Packet pkt{};
    pkt.type = pager::Type::Time;
    pkt.dst = pager::kBroadcast;
    pkt.src = myId;
    pkt.seq = ++serviceSeq;
    pkt.nonce = esp_random();
    pkt.len = pager::kTimePayloadLen;
    if (putEnv(pkt.payload + pager::kTimePayloadLen + 1)) {
        pkt.payload[pager::kTimePayloadLen] = pager::kBeaconHasTime | pager::kBeaconHasEnv;
        pkt.len = pager::kBeaconPayloadLen;
    }
    Tx r = radioSend(pkt, true);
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
    if (timeValid()) flags |= pager::kBeaconHasTime;
    if (putEnv(pkt.payload + pager::kTimePayloadLen + 1)) flags |= pager::kBeaconHasEnv;
    if (!flags) return Tx::Sent;  // nothing to tell
    pkt.payload[pager::kTimePayloadLen] = flags;
    Tx r = radioSend(pkt, flags & pager::kBeaconHasTime);
    if (r == Tx::Sent) {
        Serial.printf("beacon sent (time %d, env %d)\r\n", !!(flags & pager::kBeaconHasTime),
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
    txNow.waitMs = wait;
    m.deadline = millis() + wait;  // radioLoop() moves it to TX done + wait
    setStatus("#%03u отправка %d/%d", m.seq % 1000, m.tries, kMaxTries);
    draw();
}

String messageSlotPath(int slot) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%s/%02d", kMessagesDir, slot);
    return buf;
}

void messageToJson(JsonObject o, const Outgoing& m) {
    o["seq"] = m.seq;
    o["dst"] = m.dst;
    o["state"] = (int)m.state;
    o["tries"] = m.tries;
    o["ack_from"] = m.ackFrom;
    o["rssi"] = m.rssi;
    o["created"] = m.created;
    o["text"] = m.text;
}

uint32_t messagesBackoffMs = 0;  // grows while saves keep failing (a full flash)
uint16_t seqSaved = 0;
bool seqSavedValid = false;

void saveMessages() {
    struct Item {
        int slot;
        uint16_t seq;
        String json;
        bool ok;
    };
    std::vector<Item> items;
    for (int i = 0; i < kLogSize; i++) {
        Outgoing& m = msgLog[i];
        if (!m.dirty) continue;
        m.dirty = false;
        JsonDocument doc;
        messageToJson(doc.to<JsonObject>(), m);
        items.push_back({i, m.seq, String(), false});
        serializeJson(doc, items.back().json);
    }
    String seq(txSeq);
    messagesDirty = messagesUrgent = false;  // before the write, as in savePagers()
    lastMessagesSave = millis();
    bool writeSeq = !seqSavedValid || seqSaved != txSeq;
    uint16_t seqNow = txSeq;
    bool seqOk = true;
    withoutStateLock([&] {
        // The counter first: one ahead of the slots is harmless, one behind
        // would reuse a seq after a power cut.
        if (writeSeq) seqOk = writeTextFile(kMessagesSeqFile, seq);
        for (auto& it : items) {
            feedLoopWDT();  // a migration writes all 64 slots in one go
            it.ok = writeTextFile(messageSlotPath(it.slot).c_str(), it.json);
        }
    });
    bool ok = seqOk;
    for (auto& it : items) {
        if (it.ok) continue;
        ok = false;
        Outgoing& m = msgLog[it.slot];
        if (m.seq == it.seq) m.dirty = true;  // retried with the next save
    }
    if (writeSeq && seqOk) {
        seqSaved = seqNow;
        seqSavedValid = true;
    }
    if (!ok) {
        messagesDirty = true;
        messagesBackoffMs = messagesBackoffMs ? min<uint32_t>(messagesBackoffMs * 2, 5 * 60000) : 10000;
        Serial.println("messages: save failed");
    } else {
        messagesBackoffMs = 0;
    }
}

// Restores the log after a reboot. Messages that were queued or on air go
// back to the queue and are sent again; numbering continues where it was.
void messageFromJson(JsonObjectConst o) {
    uint16_t seq = o["seq"] | 0;
    if (!seq) return;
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

bool loadMessages() {
    LittleFS.mkdir(kMessagesDir);
    File f = fileExists(kMessagesSeqFile) ? LittleFS.open(kMessagesSeqFile, "r") : File();
    bool haveSeq = f;
    if (f) {
        txSeq = f.readString().toInt();
        f.close();
        seqSaved = txSeq;
        seqSavedValid = true;
    }
    JsonDocument doc;
    if (!haveSeq && readJsonFile(kOldMessagesFile, doc)) {
        // An older firmware's single file: move it into slot files. Once the
        // counter file exists the slots are the newer copy.
        txSeq = doc["last_seq"] | 0;
        for (JsonObjectConst o : doc["messages"].as<JsonArrayConst>()) messageFromJson(o);
        for (auto& m : msgLog) m.dirty = m.state != State::Empty;
        messagesDirty = messagesUrgent = true;
        return true;
    }
    if (fileExists(kOldMessagesFile)) LittleFS.remove(kOldMessagesFile);
    bool any = false;
    for (int i = 0; i < kLogSize; i++) {
        JsonDocument one;
        if (!readJsonFile(messageSlotPath(i).c_str(), one)) continue;
        messageFromJson(one.as<JsonObjectConst>());
        if (msgLog[i].state == State::Empty) continue;
        // The counter file may be older than a slot, or gone.
        uint16_t seq = msgLog[i].seq;
        if ((!haveSeq && !any) || (int16_t)(seq - txSeq) > 0) txSeq = seq;
        any = true;
    }
    return haveSeq || any;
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

void drainRx();

void rangeTestStep() {
    if (!rangeTest.running) return;
    drainRx();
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
    txNow.waitMs = pager::ackSlotMs(modem()) + kAckMarginMs;
    rangeTest.deadline = millis() + txNow.waitMs;  // radioLoop() moves it to TX done + wait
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

// Queues one publish for the MQTT task; dropped while it is not connected
// or while a new broker config waits to go in first.
void mqttSend(const String& topic, const String& payload, bool retain) {
    if (!mqttWipeSending && (!mqttUp || mqttCfgPending)) return;
    auto* c = new MqttCmd;
    c->topic = topic;
    c->payload = payload;
    c->retain = retain;
    if (xQueueSend(mqttOut, &c, 0) != pdTRUE) {
        delete c;
        mqttDropped++;
    }
}

void mqttPublishJson(const char* sub, JsonDocument& doc, bool retain) {
    if (!mqttUp) return;
    String out;
    serializeJson(doc, out);
    mqttSend(mqttTopic(sub), out, retain);
}

void messageJson(JsonObject o, const Outgoing& m);  // shared with /api/messages

void mqttPublishMessage(const Outgoing& m) {
    if (!mqttUp) return;
    JsonDocument doc;
    messageJson(doc.to<JsonObject>(), m);
    mqttPublishJson("message", doc, false);
}

void mqttPublishEnv() {
    if (!mqttUp || isnan(env.tempC)) return;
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
    if (!mqttUp) return;
    JsonDocument doc;
    pagersJson(doc.to<JsonArray>(), false);
    mqttPublishJson("pagers", doc, true);
    mqttPagerCursor = 0;  // per-pager topics follow from mqttLoop()
}

void mqttPublishPager(const PagerInfo& p) {
    JsonDocument one;
    pagerJson(one.to<JsonObject>(), p, false);
    mqttPublishJson(pagerTopic(p.id).c_str(), one, true);
}

void haRemovePager(uint16_t id);

void mqttClearPager(uint16_t id) {
    if (!id) return;
    if (mqttWipe.next >= 0 && (!mqttWipe.prefix.isEmpty() || mqttWipe.ha)) {
        // A prefix change or an HA switch-off is being cleaned up: this pager's
        // old topics or entities have to go too.
        mqttWipe.evicted.push_back(id);  // sent by the mqttLoop() trickle
        return;
    }
    if (!mqttUp) return;
    mqttSend(mqttTopic(pagerTopic(id).c_str()), "", true);
    if (cfg.haDiscovery) haRemovePager(id);
}

// Empties everything retained under the current prefix.
void mqttClearRetained() {
    // A config still pending means a wipe of the real old prefix is running.
    if (!mqttUp || mqttCfgPending) return;
    for (const char* sub : {"status", "info", "env", "pagers"}) mqttSend(mqttTopic(sub), "", true);
    mqttWipe.next = 0;  // per-pager topics follow from mqttLoop()
    mqttWipe.prefix = mqttTopic("");
    mqttWipe.ha |= cfg.haDiscovery;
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
        const size_t limit = kMqttBufferSize - mqttTopic("get/result").length() - 64;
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
    mqttSend(topic, out, true);
}

void haRemove(const char* component, const String& objectId) {
    String topic = String("homeassistant/") + component + "/" + objectId + "/config";
    mqttSend(topic, "", true);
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
    if (!cfg.haDiscovery || !mqttUp) return;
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
    mqttHaCursor = 0;  // pager devices follow from mqttLoop()
}

// <prefix>/send: JSON like /api/send, or plain text for all pagers.
// <prefix>/send/<pager>: text to that pager (ID or name), as Home Assistant's
// notify entities send it.
void handleMqttMessage(const String& topic, const String& raw) {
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

MqttConf mqttConf;  // owned by the MQTT task

// Runs in the MQTT task, inside mqtt.loop(): hands the message to loop().
void onMqttMessage(char* topic, byte* payload, unsigned int len) {
    if (mqttConf.resultTopic == topic) return;  // our own reply, matched by send/+
    auto* m = new MqttIn;
    m->topic = topic;
    m->payload = String((const char*)payload, len);
    if (xQueueSend(mqttIn, &m, 0) != pdTRUE) {
        delete m;
        // loop() is stuck (a channel scan, a flash write): tell a sender.
        if (mqttConf.subs[1] != topic) {
            mqtt.publish(mqttConf.resultTopic.c_str(), "{\"error\":\"base busy, try again\"}", false);
        }
    }
}

// The MQTT task: connects when WiFi is up and a broker is set, sends what
// loop() queued, and keeps the session alive. Blocking here (DNS, TCP
// connect, a stalled socket) delays nothing else.
void mqttTaskLoop(void*) {
    MqttConf& conf = mqttConf;
    uint32_t lastTry = 0, retryMs = kMqttRetryMinMs;
    auto goOffline = [&](bool sayOffline) {
        if (mqtt.connected()) {
            // A clean disconnect does not fire the last will; say it ourselves.
            if (sayOffline) mqtt.publish(conf.statusTopic.c_str(), "offline", true);
            mqtt.disconnect();
        }
        mqttUp = false;
    };
    for (;;) {
        MqttCmd* c;
        if (xQueueReceive(mqttOut, &c, pdMS_TO_TICKS(10)) == pdTRUE) {
            do {
                if (c->conf) {
                    // A new prefix: loop() has just emptied the old status
                    // topic, and a retained "offline" would bring it back.
                    goOffline(c->conf->statusTopic == conf.statusTopic);
                    conf = std::move(*c->conf);
                    delete c->conf;
                    lastTry = 0;
                    retryMs = kMqttRetryMinMs;
                } else if (mqtt.connected()) {
                    mqtt.publish(c->topic.c_str(), c->payload.c_str(), c->retain);
                }
                delete c;
            } while (xQueueReceive(mqttOut, &c, 0) == pdTRUE);
        }
        if (conf.host.isEmpty() || WiFi.status() != WL_CONNECTED) {
            goOffline(true);
            continue;
        }
        if (!mqtt.connected()) {
            mqttUp = false;
            if (lastTry && millis() - lastTry <= retryMs) continue;
            lastTry = millis() | 1;
            mqtt.setServer(conf.host.c_str(), conf.port);
            bool ok = mqtt.connect(conf.clientId.c_str(), conf.user.isEmpty() ? nullptr : conf.user.c_str(),
                                   conf.pass.isEmpty() ? nullptr : conf.pass.c_str(), conf.statusTopic.c_str(), 0,
                                   true, "offline");
            retryMs = ok ? kMqttRetryMinMs : min(retryMs * 2, kMqttRetryMaxMs);
            if (!ok) {
                Serial.printf("MQTT connect to %s failed: %d\r\n", conf.host.c_str(), mqtt.state());
                continue;
            }
            mqtt.publish(conf.statusTopic.c_str(), "online", true);
            for (auto& t : conf.subs) mqtt.subscribe(t.c_str());
            Serial.printf("MQTT connected to %s\r\n", conf.host.c_str());
            mqttUp = true;
            mqttJustConnected = true;
        }
        mqtt.loop();
    }
}

// Hands the broker settings to the MQTT task, which drops the session (with
// "offline") and reconnects. Queued behind earlier publishes, so retained
// topics cleared under the old prefix go out first.
void mqttConfigure() {
    if (mqttCfgPending) delete mqttCfgPending->conf;
    delete mqttCfgPending;  // superseded
    auto* c = new MqttCmd;
    auto* f = c->conf = new MqttConf;
    f->host = cfg.mqttHost;
    f->port = cfg.mqttPort;
    f->user = cfg.mqttUser;
    f->pass = cfg.mqttPass;
    f->clientId = apSsid;
    f->statusTopic = mqttTopic("status");
    f->resultTopic = mqttTopic("send/result");
    f->subs[0] = mqttTopic("send");
    f->subs[1] = mqttTopic("get");
    f->subs[2] = mqttTopic("send/+");
    mqttUp = false;  // nothing more for the old session
    mqttCfgPending = c;
    if (mqttWipe.next < 0 && xQueueSend(mqttOut, &mqttCfgPending, 0) == pdTRUE) mqttCfgPending = nullptr;
}

// loop() side: commands from the broker, and the retained state after a
// (re)connect.
void mqttLoop() {
    // Session lost with no new config to wait for: whatever the task dropped
    // meanwhile is gone, so start over after the reconnect.
    if (!mqttUp && !mqttCfgPending && mqttWipe.next > 0) mqttWipe.next = 0;
    mqttWipeSending = true;
    while (mqttWipe.next >= 0 && (mqttUp || mqttCfgPending) && uxQueueMessagesWaiting(mqttOut) < kMqttTrickleBelow) {
        uint16_t id = 0;
        if (!mqttWipe.evicted.empty()) {
            id = mqttWipe.evicted.back();
            mqttWipe.evicted.pop_back();
        } else if (mqttWipe.next >= kMaxPagers) {
            mqttWipe.next = -1;
            mqttWipe.prefix = "";
            mqttWipe.ha = false;
            break;
        } else {
            const PagerInfo& p = pagers[mqttWipe.next++];
            if (!p.used || !p.id) continue;
            id = p.id;
        }
        if (!mqttWipe.prefix.isEmpty()) mqttSend(mqttWipe.prefix + pagerTopic(id), "", true);
        if (mqttWipe.ha) haRemovePager(id);
    }
    mqttWipeSending = false;
    if (mqttWipe.next < 0 && mqttCfgPending && xQueueSend(mqttOut, &mqttCfgPending, 0) == pdTRUE) {
        mqttCfgPending = nullptr;
    }
    MqttIn* m;
    while (xQueueReceive(mqttIn, &m, 0) == pdTRUE) {
        handleMqttMessage(m->topic, m->payload);
        delete m;
    }
    // A full queue lost something, maybe a retained topic: once it drains,
    // send all retained state again, as after a reconnect.
    static uint32_t droppedSeen = 0;
    static bool republish = false;
    uint32_t dropped = mqttDropped;
    if (dropped != droppedSeen) {
        Serial.printf("MQTT queue full, %u messages dropped so far\r\n", dropped);
        droppedSeen = dropped;
        republish = true;
    }
    if (mqttJustConnected.exchange(false) || (republish && mqttUp && !uxQueueMessagesWaiting(mqttOut))) {
        republish = false;
        mqttPublishInfo();
        mqttPublishPagers();
        mqttPublishEnv();
        mqttHaPublish();
    }
    if (!mqttUp) {
        mqttPagerCursor = mqttHaCursor = -1;  // a reconnect starts them over
        return;
    }
    while (uxQueueMessagesWaiting(mqttOut) < kMqttTrickleBelow && (mqttPagerCursor >= 0 || mqttHaCursor >= 0)) {
        int& cur = mqttPagerCursor >= 0 ? mqttPagerCursor : mqttHaCursor;
        if (cur >= kMaxPagers) {
            cur = -1;
            continue;
        }
        const PagerInfo& p = pagers[cur++];
        if (!p.used || !p.id) continue;
        if (&cur == &mqttPagerCursor) {
            mqttPublishPager(p);
        } else if (cfg.haDiscovery) {
            haPagerConfigs(p);
        }
    }
}

void handlePacket(const RxPacket& rx) {
    pager::Packet pkt;
    if (!cipher.open(rx.buf, rx.len, pkt)) return;
    int16_t rssi = rx.rssi;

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
        r.snr = rx.snr;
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
    Serial.printf("%s: %s seq %u rssi %d snr %.1f\r\n", who, stateName(m ? m->state : State::Empty), pkt.seq,
                  rssi, rx.snr);
    draw();
}

// Takes what DIO1 announced off the SX1262 and puts it back in RX at once,
// whatever loop() is doing: a pager answers within ~10-15 ms of our TX with a
// short preamble, and the chip holds one received packet, which the next one
// overwrites. Runs above loop() on its core, so it preempts it.
// NOTE: when this task waits for radioLock, loop() inherits priority 5 until
// it gives every mutex up, stateLock included, i.e. until the end of its pass.
// Wake-ups then wait for the next tick (~1 ms); fine at these packet lengths.
void radioTaskLoop(void*) {
    for (;;) {
        uint32_t wait = portMAX_DELAY;
        if (txNow.active && !txNow.done) {
            uint32_t spent = millis() - txNow.startedAt;
            wait = spent >= txNow.timeoutMs ? 0 : pdMS_TO_TICKS(txNow.timeoutMs - spent);
        }
        ulTaskNotifyTake(pdTRUE, wait);
        RadioLocked rl;
        if (txNow.active && !txNow.done) {
            bool sent = radio.getIrqFlags() & RADIOLIB_SX126X_IRQ_TX_DONE;
            bool late = millis() - txNow.startedAt >= txNow.timeoutMs;
            // An edge without TX_DONE is left over from RX or CAD, or it is
            // the "TX started" notification from radioSend().
            if (!sent && !late) continue;
            radio.finishTransmit();
            radioIrq = false;  // before RX, so the next edge is a real packet
            listen();
            digitalWrite(kLed, LOW);
            txNow.timedOut = !sent;
            txNow.doneAt = millis();
            txNow.done = true;
            continue;
        }
        // Cleared before the flags are read: an edge after this is a new packet.
        radioIrq = false;
        uint32_t f = radio.getIrqFlags();
        if (!(f & (RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_CRC_ERR | RADIOLIB_SX126X_IRQ_HEADER_ERR))) {
            continue;  // CAD or a stale edge; whoever started that restores RX
        }
        RxPacket rx;
        size_t n = radio.getPacketLength();
        if (n > sizeof(rx.buf)) n = sizeof(rx.buf);
        int16_t st = radio.readData(rx.buf, n);
        rx.len = n;
        rx.rssi = radio.getRSSI();
        rx.snr = radio.getSNR();
        // The receiver stays in continuous RX and readData() only clears the
        // IRQ; restarting it could cut off the next packet's preamble.
        if (st != RADIOLIB_ERR_NONE && st != RADIOLIB_ERR_CRC_MISMATCH) listen();
        if (st == RADIOLIB_ERR_NONE && xQueueSend(rxQueue, &rx, 0) != pdTRUE) rxDropped++;
    }
}

// Parses what radioTaskLoop() received. Also called right before each
// deadline check, so an answer that came in time counts.
void drainRx() {
    RxPacket rx;
    while (xQueueReceive(rxQueue, &rx, 0) == pdTRUE) handlePacket(rx);
    static uint32_t droppedSeen = 0;
    uint32_t dropped = rxDropped;
    if (dropped != droppedSeen) {
        Serial.printf("rx queue full, %u packets dropped so far\r\n", dropped);
        droppedSeen = dropped;
    }
}

// Called from loop(): handles received packets, and after TX done starts the
// ACK/Pong window from the real end of the packet and hands the radio back.
void radioLoop() {
    drainRx();
    if (txNow.active) {
        if (!txNow.done) return;
        txNow.active = false;
        if (txNow.timedOut) Serial.println("tx timeout");
        uint32_t until = txNow.doneAt + txNow.waitMs;
        if (txNow.type == pager::Type::Msg && current && current->seq == txNow.seq) {
            current->deadline = until;
        } else if (txNow.type == pager::Type::Ping && rangeTest.waiting && rangeTest.seq == txNow.seq) {
            rangeTest.deadline = until;
        }
    }
}

// Nothing on air and nothing expected back: safe to retune.
bool radioQuiet() {
    return radioFree() && !current && !rangeTest.waiting && !timeReply.pending &&
           (int32_t)(millis() - holdUntil) >= 0;
}

void checkTimeout() {
    drainRx();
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
    {
        RadioLocked rl;
        radio.clearDio1Action();  // CAD edges would only wake radioTaskLoop()
    }
    // Channels to scan: the region's plan, or the whole band.
    const regions::Region* reg = regions::find(scanRegion.c_str());
    scanCount = 0;
    if (reg && reg->count) {
        for (int i = 0; i < reg->count; i++) scanFreqs[scanCount++] = reg->channels[i].khz;
    } else {
        for (uint32_t f = kScanStartKHz; f <= pager::kFreqMaxKHz && scanCount < kScanMax; f += kScanStepKHz) {
            scanFreqs[scanCount++] = f;
        }
    }
    for (int ch = 0; ch < scanCount && !rebootRequested; ch++) {
        scanChannelNow = ch;
        scanResults[ch] = ScanResult{};
        setStatus("скан %d/%d", ch + 1, scanCount);
        draw();
        uint32_t khz = scanFreqs[ch];

        // Measured without stateLock, so the web server keeps answering;
        // applySettings() refuses radio changes while the scan runs.
        ScanResult r{};
        {
            Unlocked u;
            RadioLocked rl;
            radio.standby();
            radio.setFrequency(pager::freqMHz(khz));
            radio.startReceive();
            double sum = 0;
            int samples = 0;
            uint32_t t0 = millis();
            while (millis() - t0 < kScanRssiMs) {
                feedLoopWDT();
                float v = radio.getRSSI(false);
                sum += v;
                samples++;
                if (v > r.rssiMax) r.rssiMax = v;
                delay(10);
            }
            r.rssiAvg = samples ? sum / samples : 0;

            t0 = millis();
            while (millis() - t0 < kScanCadMs) {
                feedLoopWDT();
                int16_t st = cadOnce();
                r.cadTries++;
                if (st == RADIOLIB_LORA_DETECTED) r.cadHits++;
            }
        }
        scanResults[ch] = r;
    }
    scanChannelNow = -1;
    scanState = ScanState::Done;
    RadioLocked rl;
    radio.standby();
    pager::configureRadio(radio, radioNow.freqKHz, modem(), radioNow.power);
    radioIrq = false;
    radio.setDio1Action(onRadioIrq);
    setStatus("скан готов");
    draw();
    listen();
}

// ---- HTTP ----

// By the client's address as well: lwIP takes a packet that comes in on the
// AP for the STA's address too, so an AP client can reach the base under its
// home network address.
bool viaAp() {
    if (!apActive()) return false;
    WiFiClient c = server.client();
    IPAddress ap = WiFi.softAPIP(), peer = c.remoteIP();
    return c.localIP() == ap || (peer[0] == ap[0] && peer[1] == ap[1] && peer[2] == ap[2]);  // the AP's /24
}

// Handlers run under stateLock and leave their answer here; locked() sends
// it after giving the lock up, so a slow client never holds loop() back.
struct {
    int code = 0;
    const char* type = nullptr;
    String body;
} webReply;

void reply(int code, const char* type, const String& body) {
    webReply.code = code;
    webReply.type = type;
    webReply.body = body;
}

void flushReply() {
    if (webReply.code) server.send(webReply.code, webReply.type, webReply.body);
    webReply.code = 0;
    webReply.body = String();
}

WebServer::THandlerFunction locked(void (*handler)()) {
    return [handler] {
        webReply.code = 0;
        {
            Locked lk;
            if (rebootRequested) {
                // loop() is saving and restarting; a change now would be lost.
                reply(503, "application/json", "{\"error\":\"rebooting\"}");
            } else {
                handler();
            }
        }
        flushReply();
    };
}

bool tokenOk() { return cfg.apiToken.isEmpty() || server.header("Authorization") == "Bearer " + cfg.apiToken; }

bool authorized() {
    if (tokenOk()) return true;
    reply(401, "application/json", "{\"error\":\"unauthorized\"}");
    return false;
}

// Requiring application/json forces a CORS preflight, so a web page the
// user happens to open cannot post here with a plain HTML form.
bool readJsonBody(JsonDocument& req) {
    if (!server.header("Content-Type").startsWith("application/json")) {
        reply(415, "application/json", "{\"error\":\"Content-Type must be application/json\"}");
        return false;
    }
    if (deserializeJson(req, server.arg("plain"))) {
        reply(400, "application/json", "{\"error\":\"body must be JSON\"}");
        return false;
    }
    return true;
}

void sendJson(int code, JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    reply(code, "application/json", out);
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
        if (live) o["seen_s_ago"] = (uint32_t)((uptimeMs() - p.lastSeenMs) / 1000);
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
    doc["firmware_built"] = BUILD_STAMP;
    doc["firmware_on_trial"] = firmwareTrial;
    doc["pager_firmware_bytes"] = (uint32_t)(pagerUf2End - pagerUf2Start);
    doc["mqtt_connected"] = (bool)mqttUp;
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
    doc["mqtt_connected"] = (bool)mqttUp;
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
        if (mqttUp) {
            if (cfg.haDiscovery) {
                mqttHaPublish();
            } else {
                // Withdraw the entities from Home Assistant.
                String id = haBaseId();
                haRemove("notify", id + "_all");
                for (const char* k : {"temp_c", "humidity", "pressure_hpa"}) haRemove("sensor", id + "_" + k);
                mqttWipe.next = 0;  // pager entities follow from mqttLoop()
                mqttWipe.ha = true;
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
        mqttConfigure();  // reconnect with the new settings (and republish info)
    }

    if (radioChanged) {
        if (!radioQuiet()) {
            // Retuning now would cut a packet off, lose an ACK still due, or
            // send a TIME answer the asking pager cannot hear.
            radioConfigPending = true;
        } else {
            applyRadioConfig();
            listen();
        }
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
    // ~2-3 s, so without stateLock; only used from the setup page.
    int n;
    wifiScanning = true;
    {
        Unlocked u;
        n = WiFi.scanNetworks();
    }
    wifiScanning = false;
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

// Body {"region": id}, optional: the region picked on the page, which may not
// be saved yet. Default: the saved one.
void apiScanPost() {
    if (!authorized()) return;
    if (scanState == ScanState::Queued || scanState == ScanState::Running) {
        return sendError(409, "scan already running");
    }
    String region = cfg.region;
    if (!server.arg("plain").isEmpty()) {
        JsonDocument req;
        if (!readJsonBody(req)) return;
        if (req["region"].is<const char*>()) region = req["region"].as<const char*>();
    }
    if (!regions::find(region.c_str())) return sendError(400, "unknown region");
    scanRegion = region;
    scanState = ScanState::Queued;
    reply(202, "application/json", "{\"state\":\"queued\"}");
}

void apiScanGet() {
    if (!authorized()) return;
    static const char* names[] = {"idle", "queued", "running", "done"};
    JsonDocument doc;
    doc["state"] = names[(int)scanState];
    doc["progress"] = scanChannelNow < 0 ? 0 : scanChannelNow;
    doc["total"] = scanCount;
    doc["region"] = scanRegion;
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
    reply(202, "application/json", "{\"state\":\"rebooting\"}");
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
    reply(202, "application/json", "{\"state\":\"imported, rebooting\"}");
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

constexpr size_t kUf2Block = pager::kUf2BlockSize;

void servePagerFirmware() {
    size_t len = pagerUf2End - pagerUf2Start;
    if (!len || len % kUf2Block) {
        sendError(404, "pager firmware was not embedded in this build");
        return flushReply();
    }
    server.sendHeader("Content-Disposition", "attachment; filename=\"meshpocket.uf2\"");
    server.send_P(200, "application/octet-stream", (PGM_P)pagerUf2Start, len);
}

// The pager firmware with this base's settings written into its settings
// slot (pager_proto.h). POST with a JSON body, so a web page the user
// happens to open cannot trigger it.
// Registers the pager and returns its settings text; empty with webReply
// set on an error. Runs under stateLock.
String preparePagerRelease() {
    if (!authorized()) return "";  // the image holds the network key
    JsonDocument req;
    if (!readJsonBody(req)) return "";
    size_t len = pagerUf2End - pagerUf2Start;
    if (!len || len % kUf2Block) {
        sendError(404, "pager firmware was not embedded in this build");
        return "";
    }
    String name = req["name"] | "";
    name.trim();
    PagerInfo* existing = findPagerByName(name.c_str());
    if (!existing) {
        if (const char* err = checkPagerName(name.c_str(), nullptr)) {
            sendError(400, err);
            return "";
        }
        existing = allocPager();
        existing->used = true;
        copyUtf8(existing->name, sizeof(existing->name), name.c_str());
    }
    existing->releasedFp = radioFingerprint();
    String text = pagerConfigText(name.c_str());
    savePagers();
    return text;
}

// The ~400 KB image streams without stateLock.
void apiPagerRelease() {
    webReply.code = 0;
    String text;
    {
        Locked lk;
        if (rebootRequested) {
            reply(503, "application/json", "{\"error\":\"rebooting\"}");
        } else {
            text = preparePagerRelease();
        }
    }
    if (webReply.code) return flushReply();
    size_t len = pagerUf2End - pagerUf2Start;

    // Same blocks as the plain image; only the settings slot's are replaced.
    static uint8_t page[pager::kProvisionPage];
    long slot = pager::findProvisionSlot(pagerUf2Start, len);
    if (slot < 0) {
        sendError(500, "embedded pager firmware has no settings slot");
        return flushReply();
    }
    if (!pager::makeProvisionPage(page, text.c_str(), text.length())) {
        sendError(500, "settings do not fit");
        return flushReply();
    }

    server.sendHeader("Content-Disposition", "attachment; filename=\"meshpocket-configured.uf2\"");
    server.setContentLength(len);
    server.send(200, "application/octet-stream", "");
    uint8_t block[kUf2Block];
    const uint32_t blocks = len / kUf2Block;
    for (uint32_t i = 0; i < blocks; i++) {
        memcpy(block, pagerUf2Start + i * kUf2Block, kUf2Block);
        if (i >= (uint32_t)slot && i < slot + pager::kProvisionBlocks) {
            memcpy(block + 32, page + (i - slot) * pager::kUf2BlockPayload, pager::kUf2BlockPayload);
        }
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
    if (rangeTest.running) return sendError(409, "a range test is already running; stop it first");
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

// ---- Web update ----
//
// POST /api/update takes firmware.bin (the app) or base-merged.bin, whose
// first 64 KB hold the bootloader, the partition table and otadata; its app
// starts at 0x10000. The app goes to the other OTA slot and becomes the boot
// one only when the whole request is in and the image's checksum and hash
// verify, so a cut or broken upload leaves the running firmware in place.
//
// The bootloader then starts it on trial: until confirmFirmware() runs, any
// reset brings the previous firmware back.

constexpr size_t kMergedAppOffset = 0x10000;
// Image header, first segment header and the magic word of the app
// description that opens the first segment: enough to tell an app image
// from the bootloader image at the start of base-merged.bin.
constexpr size_t kAppHeadLen = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(uint32_t);

// The upload in progress; only the web task touches it.
struct OtaUpload {
    int code = 0;  // HTTP status of the first error, 0 = none so far
    const char* error = "";
    bool begun = false;     // Update.begin() done, the app goes to flash
    bool complete = false;  // the whole file is written; apiUpdate() activates it
    size_t pos = 0;         // bytes of the file seen
    size_t skip = 0;        // leading bytes of the file that are not the app
    uint8_t head[kAppHeadLen] = {};
    size_t headLen = 0;
} ota;

// True while the running firmware came from a web update and is not yet
// confirmed. The boot partition check keeps a newly written image, which
// owns the active otadata entry, from being confirmed in its place.
bool firmwareOnTrial() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    return esp_ota_get_boot_partition() == running && esp_ota_get_state_partition(running, &st) == ESP_OK &&
           st == ESP_OTA_IMG_PENDING_VERIFY;
}

// WL_CONNECTED alone also holds when the base is associated with a useless
// address (0.0.0.0, 255.255.255.255) and nobody can reach it.
bool staReachable() {
    uint32_t ip = WiFi.localIP();
    return WiFi.status() == WL_CONNECTED && ip != 0 && ip != 0xFFFFFFFF;
}

// Keeps a web-updated firmware: after a minute of running with WiFi up,
// before a restart the base asks for itself, and when the next upload
// starts. Under stateLock. False while the firmware stays on trial.
bool confirmFirmware() {
    static uint32_t failedAt = 0;
    if (!firmwareTrial) return true;
    if (failedAt && millis() - failedAt < 60000) return false;  // a failed otadata write: retry in a minute
    if (!firmwareOnTrial()) {  // another image is already set to boot next
        firmwareTrial = false;
        return true;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
        failedAt = millis() | 1;
        Serial.printf("confirming the new firmware failed: %s\r\n", esp_err_to_name(err));
        return false;
    }
    firmwareTrial = false;
    Serial.println("new firmware confirmed");
    return true;
}

// A page on another site that points its own DNS name at the base's address
// (DNS rebinding) is same-origin with the base and can set any header, but
// its requests still name that site in Host.
bool hostIsBase() {
    String host = server.hostHeader();
    int colon = host.indexOf(':');
    if (colon >= 0) host.remove(colon);
    IPAddress ip;
    return ip.fromString(host) || host.equalsIgnoreCase(cfg.hostname) || host.equalsIgnoreCase(cfg.hostname + ".local");
}

// Records the first error and drops the partial image. Rejections of the
// request itself pass screen = false: any web page can cause those.
void otaFail(int code, const char* error, bool screen = true) {
    if (ota.code) return;
    ota.code = code;
    ota.error = error;
    if (Update.isRunning()) Update.abort();
    ota.begun = false;
    if (!screen) return;
    Serial.printf("web update failed: %s\r\n", error);
    Locked lk;
    setStatus("прошивка: ошибка");
    draw();
}

// Runs once the first kAppHeadLen bytes of an image are in ota.head.
void otaCheckHead() {
    esp_image_header_t h;
    memcpy(&h, ota.head, sizeof(h));
    uint32_t descMagic;
    memcpy(&descMagic, ota.head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(descMagic));
    if (h.magic != ESP_IMAGE_HEADER_MAGIC || h.chip_id != ESP_CHIP_ID_ESP32S3) {
        return otaFail(400, "not an ESP32-S3 firmware image");
    }
    if (descMagic != ESP_APP_DESC_MAGIC_WORD) {
        // Not an app. At the start of the file that is the bootloader of
        // base-merged.bin: look for the app at 0x10000.
        if (ota.skip == 0) {
            ota.skip = kMergedAppOffset;
            ota.headLen = 0;
            return;
        }
        return otaFail(400, "no application image in the file");
    }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) return otaFail(500, Update.errorString());
    ota.begun = true;
    if (Update.write(ota.head, kAppHeadLen) != kAppHeadLen) otaFail(500, Update.errorString());
}

void otaFeed(const uint8_t* p, size_t n) {
    while (n && !ota.code) {
        if (ota.pos < ota.skip) {
            size_t k = std::min(n, ota.skip - ota.pos);
            p += k;
            n -= k;
            ota.pos += k;
        } else if (!ota.begun) {
            size_t k = std::min(n, kAppHeadLen - ota.headLen);
            memcpy(ota.head + ota.headLen, p, k);
            ota.headLen += k;
            p += k;
            n -= k;
            ota.pos += k;
            if (ota.headLen == kAppHeadLen) otaCheckHead();
        } else {
            if (Update.write(const_cast<uint8_t*>(p), n) != n) otaFail(500, Update.errorString());
            ota.pos += n;
            n = 0;
        }
    }
}

// The file arrives here in pieces while the request is parsed, before
// apiUpdate() runs. Flash writes happen without stateLock.
void apiUpdateUpload() {
    // WebServer calls this for a POST body that is not multipart too, and
    // then server.upload() refers to nothing.
    if (!server.header("Content-Type").startsWith("multipart/")) return;
    HTTPUpload& up = server.upload();
    switch (up.status) {
        case UPLOAD_FILE_START: {
            if (Update.isRunning()) Update.abort();  // an earlier upload that broke off, or an earlier file part
            ota = OtaUpload{};
            // WebServer waits for each byte of a file as long as the
            // connection looks open, also when the upload is rejected below.
            // Keepalive lets it notice a client that vanished (a phone
            // leaving WiFi) instead of holding the web task.
            int fd = server.client().fd(), on = 1, idleS = 10, intervalS = 5, probes = 3;
            setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idleS, sizeof(idleS));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intervalS, sizeof(intervalS));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes));
            Locked lk;
            if (rebootRequested) return otaFail(503, "rebooting", false);
            if (!tokenOk()) return otaFail(401, "unauthorized", false);
            // A firmware can read every secret in NVS, and the setup AP is
            // open to anyone in range.
            if (viaAp()) {
                return otaFail(403, "firmware update is available only from the home network, not the setup AP", false);
            }
            if (!hostIsBase()) return otaFail(403, "open the base by its IP address or its .local name", false);
            // A plain HTML form on another site cannot set a header.
            if (server.header("X-Update") != "1") return otaFail(400, "the X-Update: 1 header is required", false);
            // The running firmware takes an upload, so it works. Confirmed
            // before the new image owns the active otadata entry, which the
            // confirmation would mark instead.
            if (!confirmFirmware()) return otaFail(500, "could not confirm the running firmware");
            Serial.printf("web update: %s\r\n", up.filename.c_str());
            setStatus("прошивка...");
            statusUntil = millis() + 5 * 60000;  // until the result replaces it
            draw();
            break;
        }
        case UPLOAD_FILE_WRITE:
            otaFeed(up.buf, up.currentSize);
            break;
        case UPLOAD_FILE_END:
            if (!ota.code && !ota.begun) otaFail(400, "no application image in the file");
            if (!ota.code) ota.complete = true;
            break;
        case UPLOAD_FILE_ABORTED:
            otaFail(400, "upload broke off");
            ota = OtaUpload{};  // apiUpdate() does not run for this request
            break;
    }
}

void apiUpdate() {
    webReply.code = 0;
    if (!server.header("Content-Type").startsWith("multipart/")) {
        otaFail(415, "send the firmware as a multipart file upload", false);
    } else if (!ota.code && !ota.complete) {
        otaFail(400, "no firmware file in the request", false);
    }
    // Checks the whole image and makes it the boot one, without stateLock.
    if (!ota.code && !Update.end(true)) otaFail(400, Update.errorString());
    if (ota.code) {
        sendError(ota.code, ota.error);
    } else {
        Serial.printf("web update: %u bytes written\r\n", (unsigned)(ota.pos - ota.skip));
        reply(200, "application/json", "{\"state\":\"updated, rebooting\"}");
        Locked lk;
        setStatus("прошивка ок");
        draw();
        rebootRequested = true;
    }
    ota = OtaUpload{};
    flushReply();
}

void setupHttp() {
    const char* headers[] = {"Authorization", "Content-Type", "X-Update"};
    server.collectHeaders(headers, 3);
    server.on("/", HTTP_GET, [] {
        // On the setup AP there is nothing to send yet; go straight to setup.
        bool apOnly;
        {
            Locked lk;
            apOnly = net == Net::ApOnly;
        }
        if (apOnly) {
            server.sendHeader("Location", "/setup");
            server.send(302);
            return;
        }
        server.send_P(200, "text/html; charset=utf-8", kWebPage);
    });
    server.on("/setup", HTTP_GET, [] { server.send_P(200, "text/html; charset=utf-8", kSetupPage); });
    server.on("/api/send", HTTP_POST, locked(apiSend));
    server.on("/api/messages", HTTP_GET, locked(apiMessages));
    server.on("/api/pagers", HTTP_GET, locked(apiPagers));
    server.on("/api/pagers", HTTP_POST, locked(apiPagersPost));
    server.on("/api/status", HTTP_GET, locked(apiStatus));
    server.on("/api/settings", HTTP_GET, locked(apiSettingsGet));
    server.on("/api/settings", HTTP_POST, locked(apiSettingsPost));
    server.on("/api/wifi/scan", HTTP_GET, locked(apiWifiScan));
    server.on("/api/scan", HTTP_GET, locked(apiScanGet));
    server.on("/api/scan", HTTP_POST, locked(apiScanPost));
    server.on("/api/reboot", HTTP_POST, locked(apiReboot));
    server.on("/api/time", HTTP_POST, locked(apiTime));
    server.on("/api/rangetest", HTTP_GET, locked(apiRangeTestGet));
    server.on("/api/rangetest", HTTP_POST, locked(apiRangeTestPost));
    server.on("/api/export", HTTP_GET, locked(apiExport));
    server.on("/api/import", HTTP_POST, locked(apiImport));
    server.on("/pager.uf2", HTTP_GET, servePagerFirmware);
    server.on("/api/pager/release", HTTP_POST, apiPagerRelease);
    server.on("/api/update", HTTP_POST, apiUpdate, apiUpdateUpload);
    server.onNotFound([] {
        // Captive portal: phones probe random URLs on the AP; send them to setup.
        bool ap;
        {
            Locked lk;
            ap = viaAp();
        }
        if (ap && !server.uri().startsWith("/api/")) {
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

// The Arduino core would confirm a freshly updated firmware before setup();
// returning true leaves that to confirmFirmware().
extern "C" bool verifyRollbackLater() { return true; }

void webTaskLoop(void*);

void setup() {
    Serial.begin(115200);
    // Until the loop watchdog starts at the end of setup(), a hang or a halt
    // here has nothing to reset the base. On trial that would keep a broken
    // firmware, so a timer restarts it and the bootloader goes back.
    firmwareTrial = firmwareOnTrial();
    esp_timer_handle_t bootGuard = nullptr;
    if (firmwareTrial) {
        Serial.println("new firmware on trial");
        esp_timer_create_args_t guard = {};
        guard.callback = [](void*) { esp_restart(); };
        guard.name = "bootguard";
        if (esp_timer_create(&guard, &bootGuard) == ESP_OK) esp_timer_start_once(bootGuard, kBootGuardUs);
    }
    stateLock = xSemaphoreCreateRecursiveMutex();
    radioLock = xSemaphoreCreateRecursiveMutex();
    rxQueue = xQueueCreate(kRxQueue, sizeof(RxPacket));
    if (!stateLock || !radioLock || !rxQueue) {
        Serial.println("out of memory at boot");
        while (true) delay(1000);
    }
    loopTaskHandle = xTaskGetCurrentTaskHandle();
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
    if (!LittleFS.begin(true, kFsMount)) Serial.println("LittleFS failed; registry and log will not persist");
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
    takeRadioSettings();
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
    // Above loopTask (priority 1) on the same core, so it preempts loop().
    if (xTaskCreatePinnedToCore(radioTaskLoop, "radio", 4096, nullptr, 5, &radioTask, ARDUINO_RUNNING_CORE) != pdPASS) {
        setStatus("радио: нет задачи");
        statusUntil = UINT32_MAX / 2 + millis();  // keep it on screen
        draw();
        while (true) delay(1000);
    }

    splash("WiFi");
    applyTimezone();
    setupHttp();
    mqtt.setBufferSize(kMqttBufferSize);
    mqtt.setSocketTimeout(2);
    mqttNet.setTimeout(5);  // seconds in Arduino-ESP32 2.x: TCP connect and stalled writes
    mqtt.setCallback(onMqttMessage);
    mqttOut = xQueueCreate(kMqttOutQueue, sizeof(MqttCmd*));
    mqttIn = xQueueCreate(kMqttInQueue, sizeof(MqttIn*));
    mqttConfigure();
    // Core 0 with the WiFi stack; loop() and the radio stay on core 1.
    if (xTaskCreatePinnedToCore(mqttTaskLoop, "mqtt", 8192, nullptr, 2, nullptr, 0) != pdPASS) {
        Serial.println("MQTT task not started");
        setStatus("MQTT: нет задачи");
    }
    if (MDNS.begin(cfg.hostname.c_str())) MDNS.addService("http", "tcp", 80);
    if (cfg.wifiSsid.isEmpty()) {
        enterApMode();
    } else {
        startSta();
        setNet(Net::Connecting);
    }

    if (freqMovedFromKHz) {
        Serial.printf("frequency %.3f MHz is not a channel of region %s, moved to %.3f\r\n",
                      pager::freqMHz(freqMovedFromKHz), cfg.region.c_str(), pager::freqMHz(cfg.freqKHz));
        setStatus("частота > %lu.%03lu", (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000));
        statusUntil = millis() + 30000;
    }
    Serial.printf("base %04X ready, %.3f MHz, mode %d, %d dBm\r\n", myId, pager::freqMHz(cfg.freqKHz), cfg.mode,
                  cfg.power);
    draw();
    listen();
    // Core 0 next to the WiFi stack and MQTT, at MQTT's priority: PubSubClient
    // spins with yield() while it waits for a packet.
    if (xTaskCreatePinnedToCore(webTaskLoop, "web", 10240, nullptr, 2, nullptr, 0) != pdPASS) {
        setStatus("веб: нет задачи");
        statusUntil = UINT32_MAX / 2 + millis();  // keep it on screen
        draw();
        while (true) delay(1000);
    }
    if (bootGuard) {
        esp_timer_stop(bootGuard);
        esp_timer_delete(bootGuard);
    }
    // A hang in loop() (a stuck bus, a radio that never answers) restarts the
    // base after the task watchdog's 5 s instead of leaving it dead.
    enableLoopWDT();
}

// The web server, and the captive-portal DNS on the setup AP.
void webTaskLoop(void*) {
    for (;;) {
        server.handleClient();
        if (apActive()) {
            Locked lk;  // loop() starts and stops the DNS server with the AP
            if (apActive()) dns.processNextRequest();
        }
        vTaskDelay(2);
    }
}

void loopPass();

void loop() {
    {
        Locked lk;
        loopPass();
    }
    vTaskDelay(1);  // lets the web task take stateLock between passes
}

void loopPass() {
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
        {
            Unlocked u;
            while (gettimeofday(&tv, nullptr), tv.tv_sec == sec) delay(1);
        }
        rtc.adjust(DateTime((uint32_t)tv.tv_sec));  // UTC; also clears the lost-power flag
        Serial.println("DS3231 set");
    }

    mqttLoop();
    handleSerial();

    radioLoop();
    if (radioFree()) checkTimeout();
    if (radioConfigPending && radioQuiet()) {
        radioConfigPending = false;
        applyRadioConfig();
        listen();
    }

    if (pagersDirty && (pagersUrgent || millis() - lastPagersSave >= kPagersSaveMs)) savePagers();
    if (pagersLiveDirty && mqttUp && millis() - lastPagersPublish >= kPagersSaveMs) mqttPublishPagers();
    if (messagesDirty && ((messagesUrgent && !messagesBackoffMs) ||
                          millis() - lastMessagesSave >= kMessagesSaveMs + messagesBackoffMs)) {
        saveMessages();
    }

    drainRx();  // an answer that came during the saves above, before deciding to send
    // A function, not a snapshot: each step below may start a TX.
    auto idle = [] { return radioFree() && !current && (int32_t)(millis() - holdUntil) >= 0; };
    // Before startNext(), so a time answer does not wait for the whole queue;
    // held while a pager ACK is due, or the base would be deaf to it.
    if (idle() && timeReply.pending && (int32_t)(millis() - timeReply.at) >= 0) {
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
    if (idle() && (int32_t)(millis() - nextBeacon) >= 0) {
        nextBeacon = millis() + kBeaconEveryMs;
        if (sendBeacon() == Tx::Busy) nextBeacon = millis() + busyBackoffMs();
    }
    if (idle()) rangeTestStep();
    // A scan takes the radio off our frequency for ~35 s, so only when idle.
    if (idle() && !rangeTest.waiting && scanState == ScanState::Queued) runScan();
    screenSaverLoop();
    // Not while a ping's answer is due, nor before a TIME answer, which must
    // go out in its slot rather than after a whole delivery.
    if (radioFree() && !rangeTest.waiting && !timeReply.pending) startNext();

    if (uptimeMs() >= kFirmwareConfirmMs && staReachable()) confirmFirmware();

    if (rebootRequested && radioFree()) {  // a restart would cut a packet off
        if (pagersDirty) savePagers();
        if (messagesDirty) saveMessages();
        // A restart asked for in the first minute keeps a new firmware that
        // has WiFi; without WiFi it goes back to the previous one.
        if (staReachable()) confirmFirmware();
        delay(300);  // let the web task send the HTTP response
        ESP.restart();
    }
}

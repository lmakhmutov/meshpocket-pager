// Base station: takes messages from an HTTP API (and USB serial), sends them
// to pagers over LoRa, retries until an ACK arrives, tracks delivered/read
// state, and shows it on the OLED.
//
// HTTP:
//   GET  /               web page with a send form and the message log
//   POST /api/send       {"text": "...", "to": "1A2B"}; without "to" (or "") it is a broadcast
//   GET  /api/messages   recent messages with their state
//   GET  /api/status     base ID, IP, queue length
// If API_TOKEN is set in secrets.h, /api/* needs "Authorization: Bearer <token>".
//
// Serial: "hello" broadcasts, "@1A2B hello" goes to pager 1A2B.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <RadioLib.h>
#include <SPI.h>
#include <U8g2lib.h>
#include <WebServer.h>
#include <WiFi.h>

#include "pager_proto.h"
#include "web_page.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Copy include/secrets.h.example to include/secrets.h and fill in WiFi settings"
#endif

namespace {

// Heltec WiFi LoRa 32 V3 pins
constexpr int kLoraNss = 8, kLoraSck = 9, kLoraMosi = 10, kLoraMiso = 11;
constexpr int kLoraRst = 12, kLoraBusy = 13, kLoraDio1 = 14;
constexpr int kOledSda = 17, kOledScl = 18, kOledRst = 21;
constexpr int kVext = 36;  // active low: powers the OLED
constexpr int kLed = 35;

constexpr uint32_t kAckTimeoutMs = 5000;  // pager TX with the long preamble takes ~1.2 s
constexpr int kMaxTries = 3;
constexpr int kLogSize = 16;              // ring of recent messages, indexed by seq
constexpr int kMaxQueued = kLogSize / 2;  // so queued entries are never overwritten
// The driver reconnects on its own; this is a fallback for a failed first
// association, long enough not to interrupt a slow one.
constexpr uint32_t kWifiRetryMs = 120000;

SPIClass loraSpi(FSPI);
SX1262 radio = new Module(kLoraNss, kLoraDio1, kLoraRst, kLoraBusy, loraSpi);
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, kOledRst, kOledScl, kOledSda);
WebServer server(80);

volatile bool radioIrq = false;
uint16_t myId;
uint16_t txSeq = 0;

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

char status[32] = "";
char lastEvent[32] = "";
String serialLine;
uint32_t lastWifiAttempt = 0;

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

void draw() {
    char line[40];
    oled.clearBuffer();
    oled.setFont(u8g2_font_6x13_t_cyrillic);

    snprintf(line, sizeof(line), "База %04X", myId);
    oled.setCursor(0, 11);
    oled.print(line);
    oled.drawHLine(0, 13, 128);

    oled.setCursor(0, 26);
    if (WiFi.status() == WL_CONNECTED) {
        oled.print(WiFi.localIP().toString());
    } else {
        oled.print("WiFi нет связи");
    }
    oled.setCursor(0, 39);
    oled.print(status);
    oled.setCursor(0, 52);
    oled.print(lastEvent);

    oled.sendBuffer();
}

void listen() { radio.startReceive(); }

void transmit(Outgoing& m) {
    pager::Packet pkt{};
    pkt.type = pager::Type::Msg;
    pkt.dst = m.dst;
    pkt.src = myId;
    pkt.seq = m.seq;
    pkt.len = strlen(m.text);
    memcpy(pkt.payload, m.text, pkt.len);
    uint8_t buf[pager::kMaxPacket];
    size_t n = pager::encode(pkt, buf, sizeof(buf));

    // NOTE: transmit() blocks for ~1.2 s and the web server stalls meanwhile.
    // startTransmit() plus the TX-done IRQ would avoid that.
    radio.clearDio1Action();
    digitalWrite(kLed, HIGH);
    int16_t st = radio.transmit(buf, n);
    digitalWrite(kLed, LOW);
    radio.setDio1Action(onRadioIrq);

    m.state = State::Sending;
    m.tries++;
    // Pagers ACK a broadcast in random slots, so wait for the last slot.
    // Jitter keeps two colliding senders from colliding again on every retry.
    uint32_t wait = kAckTimeoutMs + esp_random() % 1500;
    if (m.dst == pager::kBroadcast) wait += (pager::kBroadcastAckSlots - 1) * pager::kAckSlotMs;
    m.deadline = millis() + wait;
    if (st == RADIOLIB_ERR_NONE) {
        snprintf(status, sizeof(status), "TX #%u %d/%d", m.seq, m.tries, kMaxTries);
    } else {
        snprintf(status, sizeof(status), "TX ошибка %d", st);
    }
    Serial.println(status);
    draw();
    listen();
}

// Accepts 1-4 hex digits.
bool parseId(const char* s, uint16_t& out) {
    size_t n = strlen(s);
    if (n == 0 || n > 4) return false;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    out = strtoul(s, nullptr, 16);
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

    // Cut to the payload limit without splitting a UTF-8 character.
    size_t len = strlen(text);
    if (len > pager::kMaxPayload) {
        len = pager::kMaxPayload;
        while (len > 0 && (text[len] & 0xC0) == 0x80) len--;
    }
    memcpy(m.text, text, len);
    m.text[len] = 0;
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
    if (!pager::decode(buf, n, pkt) || pkt.dst != myId) return;

    int16_t rssi = radio.getRSSI();
    Outgoing* m = findBySeq(pkt.seq);
    if (m && m->dst != pager::kBroadcast && m->dst != pkt.src) m = nullptr;  // not the addressee
    switch (pkt.type) {
        case pager::Type::Ack:
            snprintf(lastEvent, sizeof(lastEvent), "%04X доставл. %d", pkt.src, rssi);
            if (m && (m->state == State::Sending || m->state == State::Failed)) {
                // NOTE: a broadcast stops retrying on the first ACK from any pager
                m->state = State::Delivered;
                m->ackFrom = pkt.src;
                m->rssi = rssi;
                if (m == current) {
                    if (m->dst == pager::kBroadcast) holdUntil = m->deadline;
                    current = nullptr;
                }
                snprintf(status, sizeof(status), "#%u доставлено", pkt.seq);
            }
            break;
        case pager::Type::Read:
            snprintf(lastEvent, sizeof(lastEvent), "%04X прочит. %d", pkt.src, rssi);
            if (m) {
                m->state = State::Read;
                m->ackFrom = pkt.src;
                m->rssi = rssi;
                if (m == current) current = nullptr;
            }
            break;
        default:
            return;
    }
    Serial.printf("%s (seq %u, snr %.1f)\n", lastEvent, pkt.seq, radio.getSNR());
    draw();
}

void checkTimeout() {
    if (!current || (int32_t)(millis() - current->deadline) < 0) return;
    if (current->tries < kMaxTries) {
        transmit(*current);
    } else {
        current->state = State::Failed;
        snprintf(status, sizeof(status), "#%u нет ответа", current->seq);
        Serial.println(status);
        current = nullptr;
        draw();
    }
}

// ---- HTTP ----

bool authorized() {
    if (strlen(API_TOKEN) == 0) return true;
    String expected = String("Bearer ") + API_TOKEN;
    if (server.header("Authorization") == expected) return true;
    server.send(401, "application/json", "{\"error\":\"unauthorized\"}");
    return false;
}

void sendJson(int code, JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    server.send(code, "application/json", out);
}

void apiSend() {
    if (!authorized()) return;

    // Requiring application/json forces a CORS preflight, so a web page the
    // user happens to open cannot post here with a plain HTML form.
    if (!server.header("Content-Type").startsWith("application/json")) {
        server.send(415, "application/json", "{\"error\":\"Content-Type must be application/json\"}");
        return;
    }
    JsonDocument req;
    if (deserializeJson(req, server.arg("plain"))) {
        server.send(400, "application/json", "{\"error\":\"body must be JSON\"}");
        return;
    }
    const char* text = req["text"] | "";
    if (!*text) {
        server.send(400, "application/json", "{\"error\":\"text is required\"}");
        return;
    }
    uint16_t dst = pager::kBroadcast;
    JsonVariant to = req["to"];
    if (!to.isNull() && !(to.is<const char*>() && !*to.as<const char*>())) {
        if (!to.is<const char*>() || !parseId(to.as<const char*>(), dst)) {
            server.send(400, "application/json", "{\"error\":\"to must be a hex pager ID like 1A2B\"}");
            return;
        }
    }

    uint16_t seq = enqueue(dst, text);
    if (!seq) {
        server.send(503, "application/json", "{\"error\":\"queue full\"}");
        return;
    }
    JsonDocument resp;
    resp["seq"] = seq;
    resp["state"] = "queued";
    resp["truncated"] = strlen(text) > pager::kMaxPayload;
    sendJson(202, resp);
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
        char id[8];
        o["seq"] = m->seq;
        snprintf(id, sizeof(id), "%04X", m->dst);
        o["to"] = m->dst == pager::kBroadcast ? "all" : id;
        o["text"] = m->text;
        o["state"] = stateName(m->state);
        o["tries"] = m->tries;
        if (m->ackFrom) {
            snprintf(id, sizeof(id), "%04X", m->ackFrom);
            o["from_pager"] = id;
            o["rssi"] = m->rssi;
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
    sendJson(200, doc);
}

void setupHttp() {
    const char* headers[] = {"Authorization", "Content-Type"};
    server.collectHeaders(headers, 2);
    server.on("/", HTTP_GET, [] { server.send_P(200, "text/html; charset=utf-8", kWebPage); });
    server.on("/api/send", HTTP_POST, apiSend);
    server.on("/api/messages", HTTP_GET, apiMessages);
    server.on("/api/status", HTTP_GET, apiStatus);
    server.onNotFound([] { server.send(404, "application/json", "{\"error\":\"not found\"}"); });
    server.begin();
}

void connectWifi() {
    lastWifiAttempt = millis();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

// ---- Serial ----

void handleSerial() {
    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\r') continue;
        if (c != '\n') {
            if (serialLine.length() < pager::kMaxPayload + 6) serialLine += c;
            continue;
        }
        serialLine.trim();
        uint16_t dst = pager::kBroadcast;
        String body = serialLine;
        if (body.startsWith("@")) {
            int space = body.indexOf(' ');
            if (space < 0 || !parseId(body.substring(1, space).c_str(), dst)) {
                Serial.println("usage: @1A2B text");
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

    pinMode(kLed, OUTPUT);
    digitalWrite(kLed, LOW);
    pinMode(kVext, OUTPUT);
    digitalWrite(kVext, LOW);
    delay(50);
    oled.begin();
    oled.enableUTF8Print();

    loraSpi.begin(kLoraSck, kLoraMiso, kLoraMosi, kLoraNss);
    int16_t st = radio.begin(pager::kFreqMHz, pager::kBandwidthKHz, pager::kSpreadingFactor,
                             pager::kCodingRate, pager::kSyncWord, pager::kTxPowerDbm,
                             pager::kPreambleSymbols, pager::kTcxoVoltage, false);
    if (st == RADIOLIB_ERR_NONE) st = radio.setDio2AsRfSwitch(true);
    if (st != RADIOLIB_ERR_NONE) {
        snprintf(status, sizeof(status), "радио ошибка %d", st);
        draw();
        while (true) delay(1000);
    }
    radio.setDio1Action(onRadioIrq);
    snprintf(status, sizeof(status), "готов");

    WiFi.mode(WIFI_STA);
    // Random start so a rebooted base does not reuse seq numbers that pagers
    // still remember and would drop as duplicates. esp_random() is only truly
    // random once the RF is on.
    txSeq = esp_random();
    WiFi.setHostname(HOSTNAME);
    WiFi.setAutoReconnect(true);
    connectWifi();
    setupHttp();
    if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);

    Serial.printf("base %04X ready\n", myId);
    draw();
    listen();
}

void loop() {
    static wl_status_t lastWifi = WL_IDLE_STATUS;
    wl_status_t w = WiFi.status();
    if (w != lastWifi) {
        lastWifi = w;
        lastWifiAttempt = millis();  // give the driver's own reconnect a head start
        if (w == WL_CONNECTED) Serial.printf("WiFi up: http://%s/ or http://%s.local/\n",
                                             WiFi.localIP().toString().c_str(), HOSTNAME);
        draw();
    }
    if (w != WL_CONNECTED && millis() - lastWifiAttempt > kWifiRetryMs) connectWifi();

    server.handleClient();
    handleSerial();

    if (radioIrq) {
        radioIrq = false;
        handlePacket();
        listen();
    }
    checkTimeout();
    startNext();

    // TODO: NTP time, sent to pagers as TIME packets
}

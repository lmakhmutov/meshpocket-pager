// MeshPocket pager: listens in LoRa RX duty-cycle mode, keeps the last few
// messages, shows them on the e-ink with a clock in the header, ACKs
// delivery and sends "read" from the button.
//
// Button: short press marks the shown message read, then pages through it
// and through older messages. Hold (0.8 s) jumps back to the newest.
//
// Settings (name, frequency, mode, power, key) come from CONFIG.TXT on the
// USB drive the pager shows while plugged in.

#include <Adafruit_TinyUSB.h>
#include <Arduino.h>
#include <GxEPD2_BW.h>
#include <RadioLib.h>
#include <SPI.h>
#include <U8g2_for_Adafruit_GFX.h>

#include "config.h"
#include "pager_proto.h"
#include "usb_disk.h"

namespace {

SX1262 radio = new Module(LORA_CS, LORA_DIO1, LORA_RESET, LORA_BUSY, SPI,
                          SPISettings(2000000, MSBFIRST, SPI_MODE0));

GxEPD2_BW<GxEPD2_213_B74, GxEPD2_213_B74::HEIGHT> display(
    GxEPD2_213_B74(PIN_EINK_CS, PIN_EINK_DC, PIN_EINK_RES, PIN_EINK_BUSY));
U8G2_FOR_ADAFRUIT_GFX text;

constexpr uint8_t kRotation = 3;          // landscape; try 1 if upside down
constexpr int kFastRefreshesPerFull = 10;  // full refresh clears ghosting
constexpr int kFullRefreshEveryHours = 3;  // clock ticks ghost the header
// The header clock only shows the pager is alive, so it moves in steps of
// this many minutes: each step costs an e-ink refresh.
constexpr int kClockTickMin = 5;
constexpr int kHistorySize = 8;
constexpr int kBodyLines = 4;
constexpr int kLineHeight = 20;
constexpr int kHeaderHeight = 16;

constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kHoldMs = 800;
constexpr uint32_t kHomeAfterMs = 20000;   // browsing returns to the newest message
constexpr uint32_t kBlinkEveryMs = 20000;  // LED flash while something is unread
constexpr uint32_t kBlinkOnMs = 20;

// If the radio sees a preamble but the header fails, it can stay in RX with
// no IRQ. Re-arming on a timer bounds that.
constexpr uint32_t kRxWatchdogMs = 5 * 60 * 1000;
constexpr uint32_t kIdleWakeMs = 60000;                  // upper bound on any sleep
constexpr uint32_t kTimeRetryMinMs = 10 * 60 * 1000;     // first retry when nobody answers
constexpr uint32_t kTimeRetryMaxMs = 6 * 3600 * 1000UL;  // backoff cap
constexpr uint32_t kTimeResyncMs = 12 * 3600 * 1000UL;   // RTC drift is ~2 s/day

SemaphoreHandle_t wakeSem;
volatile bool radioIrq = false;

// Button state, written by the ISR. Gestures are classified from edge times
// so a press made during a slow e-ink refresh is still measured right.
volatile bool btnDown = false;
volatile uint32_t btnDownTick = 0;
volatile uint8_t pendingShort = 0;
volatile uint8_t pendingHold = 0;

uint16_t myId;
Config cfg;
pager::Cipher cipher;
// Presses that began before this tick are dropped (they started while a new
// message was being received and drawn).
volatile uint32_t ignorePressesBefore = 0;

struct Message {
    bool read = false;
    uint16_t from = 0;
    uint16_t seq = 0;
    int16_t rssi = 0;
    bool local = false;   // generated on the pager (settings notices), never ACKed
    int32_t minute = -1;  // local receive time, -1 if the clock was unknown
    char text[pager::kMaxPayload + 1] = {};
};

Message history[kHistorySize];  // ring, newest at historyHead
int historyHead = -1;
int historyCount = 0;

int viewIdx = 0;   // 0 = newest
int viewPage = 0;  // page of kBodyLines within the shown message
uint32_t lastPressMs = 0;
uint32_t lastBlinkMs = 0;

int fastRefreshes = kFastRefreshesPerFull;  // force a full refresh first
bool drawnUsb = false;     // charging mark state currently on the screen
int32_t drawnMinute = -1;  // local minute shown in the header, -1 if none

// Wall clock from the base's TIME answer, carried forward with the FreeRTOS
// tick (RTC on the 32 kHz crystal). Ticks wrap cleanly at 2^32, unlike the
// core's millis(), which jumps after ~48 days.
struct {
    bool valid = false;
    uint32_t unixAtSync = 0;
    uint32_t tickAtSync = 0;
    int16_t offsetMin = 0;
} clk;

// Latest Env broadcast from a base with a BME280.
struct {
    bool valid = false;
    int16_t temp10 = 0;
    uint16_t hum10 = pager::kNoHumidity;
    uint32_t tick = 0;
} envData;
bool envDirty = false;  // header needs a redraw
bool envShown = false;  // a reading is on screen (to hide it once stale)

uint32_t nextTimeRequest = 0;  // millis() when to send the next TIMEREQ
uint32_t lastTimeRequestMs = 0;
// TIME is only taken shortly after our own TIMEREQ, so a recorded TIME
// replayed later cannot set the clock back. Bases hold the answer while a
// message is in flight, which at SF12 with retries can take about a minute.
constexpr uint32_t kTimeAnswerWindowMs = 180000;
// Sensor readings older than this are no longer shown.
constexpr uint32_t kEnvStaleMs = 30 * 60000;

// Nonces of recent packets. A Msg whose nonce is here is a replay of a
// recorded packet (base retries carry fresh nonces).
// NOTE: catches replays among the last kNonceRing packets, and not across a
// reboot.
constexpr int kNonceRing = 128;
uint32_t recentNonces[kNonceRing];
int nonceHead = 0;

bool seenNonce(uint32_t nonce) {
    for (uint32_t n : recentNonces) {
        if (n == nonce) return true;
    }
    recentNonces[nonceHead] = nonce;
    nonceHead = (nonceHead + 1) % kNonceRing;
    return false;
}
uint32_t timeRetryMs = kTimeRetryMinMs;
uint32_t lastListen = 0;

Message* msgAt(int i) {
    if (i < 0 || i >= historyCount) return nullptr;
    return &history[(historyHead - i + kHistorySize) % kHistorySize];
}

bool anyUnread() {
    for (int i = 0; i < historyCount; i++) {
        if (!msgAt(i)->read) return true;
    }
    return false;
}

uint32_t msSinceSync() {
    return (uint64_t)(xTaskGetTickCount() - clk.tickAtSync) * 1000 / configTICK_RATE_HZ;
}

int32_t tickOf(int32_t minute) { return minute < 0 ? -1 : minute / kClockTickMin; }

bool envFresh() {
    uint32_t ageMs = (uint64_t)(xTaskGetTickCount() - envData.tick) * 1000 / configTICK_RATE_HZ;
    return envData.valid && ageMs < kEnvStaleMs;
}

uint32_t localNow() { return clk.unixAtSync + msSinceSync() / 1000 + clk.offsetMin * 60; }

int32_t currentMinute() { return clk.valid ? (int32_t)(localNow() / 60) : -1; }

void formatMinute(char* buf, size_t n, int32_t minute) {
    if (minute < 0) {
        snprintf(buf, n, "--:--");
    } else {
        uint32_t m = minute % (24 * 60);
        snprintf(buf, n, "%02lu:%02lu", m / 60, m % 60);
    }
}

// VBUS from the USB-C cable. The power-bank chip charges the battery on its
// own; this only tells us a cable is plugged in. Wireless input is not seen.
// NOTE: reads POWER directly, which is fine while the SoftDevice is off.
bool usbPower() { return NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk; }

void drawBolt(int x, int y) {
    display.fillTriangle(x + 6, y, x, y + 7, x + 4, y + 7, GxEPD_BLACK);
    display.fillTriangle(x + 3, y + 5, x + 7, y + 5, x + 1, y + 12, GxEPD_BLACK);
}

void wake() {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(wakeSem, &woken);
    portYIELD_FROM_ISR(woken);
}

void onRadioIrq() {
    radioIrq = true;
    wake();
}

void onButtonIrq() {
    uint32_t t = xTaskGetTickCountFromISR();
    bool down = digitalRead(PIN_BUTTON1) == LOW;
    if (down && !btnDown) {
        btnDown = true;
        btnDownTick = t;
    } else if (!down && btnDown) {
        btnDown = false;
        uint32_t ms = (uint64_t)(t - btnDownTick) * 1000 / configTICK_RATE_HZ;
        if (ms < kDebounceMs) return;  // contact bounce
        if ((int32_t)(btnDownTick - ignorePressesBefore) < 0) return;
        if (ms >= kHoldMs) {
            pendingHold++;
        } else {
            pendingShort++;
        }
        wake();
    }
}

void takeButtonEvents(uint8_t& shorts, uint8_t& holds) {
    noInterrupts();
    shorts = pendingShort;
    holds = pendingHold;
    pendingShort = pendingHold = 0;
    interrupts();
}

// Hardware RNG. Free to use: the SoftDevice, which would own it, is off.
uint32_t hwRandom() {
    NRF_RNG->TASKS_START = 1;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        NRF_RNG->EVENTS_VALRDY = 0;
        while (!NRF_RNG->EVENTS_VALRDY) {
        }
        v = v << 8 | NRF_RNG->VALUE;
    }
    NRF_RNG->TASKS_STOP = 1;
    return v;
}

uint32_t batteryMillivolts() {
    digitalWrite(ADC_CTRL, ADC_CTRL_ENABLED);
    delay(2);
    analogReference(AR_INTERNAL_3_0);
    analogReadResolution(12);
    uint32_t raw = 0;
    for (int i = 0; i < 4; i++) raw += analogRead(BATTERY_PIN);
    digitalWrite(ADC_CTRL, !ADC_CTRL_ENABLED);
    return raw / 4.0f / 4096.0f * 3000.0f * BATTERY_ADC_MULTIPLIER;
}

void listen() {
    lastListen = millis();
    int16_t st = radio.startReceiveDutyCycleAuto(pager::modePreambleSymbols(cfg.mode), pager::kMinRxSymbols);
    if (st != RADIOLIB_ERR_NONE) Serial.printf("rx duty cycle failed: %d\n", st);
}

// Leaves the radio in standby; the caller re-arms RX with listen().
void send(pager::Type type, uint16_t dst, uint16_t seq, const char* payload = "") {
    pager::Packet pkt{};
    pkt.type = type;
    pkt.dst = dst;
    pkt.src = myId;
    pkt.seq = seq;
    pkt.nonce = hwRandom();
    pkt.len = strlen(payload);
    memcpy(pkt.payload, payload, pkt.len);
    uint8_t buf[pager::kMaxPacket];
    size_t n = cipher.seal(pkt, buf, sizeof(buf));
    radio.clearDio1Action();
    int16_t st = radio.transmit(buf, n);
    radio.setDio1Action(onRadioIrq);
    if (st != RADIOLIB_ERR_NONE) Serial.printf("tx failed: %d\n", st);
}

// Word wrap for UTF-8 text. Breaks on spaces and '\n'. Draws lines
// [firstLine, firstLine + maxLines) and returns the total line count.
// With draw = false it only counts.
// NOTE: a single word wider than the screen is clipped, not split.
int drawWrapped(const char* s, int x, int y, int width, int firstLine, int maxLines, bool draw) {
    char line[pager::kMaxPayload + 1] = "";
    char cand[pager::kMaxPayload + 1];
    int lines = 0;

    auto flush = [&]() {
        int row = lines - firstLine;
        if (draw && row >= 0 && row < maxLines) {
            text.setCursor(x, y + row * kLineHeight);
            text.print(line);
        }
        lines++;
        line[0] = 0;
    };

    while (*s) {
        const char* w = s;
        while (*s && *s != ' ' && *s != '\n') s++;
        size_t wl = s - w;

        if (wl) {
            snprintf(cand, sizeof(cand), "%s%s%.*s", line, line[0] ? " " : "", (int)wl, w);
            if (line[0] && text.getUTF8Width(cand) > width) {
                flush();
                snprintf(line, sizeof(line), "%.*s", (int)wl, w);
            } else {
                strcpy(line, cand);
            }
        }
        if (*s == '\n') flush();
        if (*s) s++;
    }
    if (line[0]) flush();
    return lines;
}

int pageCount(const Message& m) {
    text.setFont(u8g2_font_10x20_t_cyrillic);
    int lines = drawWrapped(m.text, 2, 0, display.width() - 4, 0, 0, false);
    return lines <= kBodyLines ? 1 : (lines + kBodyLines - 1) / kBodyLines;
}

// Left: name (or ID) and clock. Right: message state, battery, USB mark.
void drawHeader(const char* left, const char* right) {
    text.setFont(u8g2_font_6x13_t_cyrillic);
    text.setCursor(2, 11);
    text.print(left);
    int x = display.width() - 2;
    if (drawnUsb) {
        x -= 8;
        drawBolt(x, 1);
        x -= 3;
    }
    text.setCursor(x - text.getUTF8Width(right), 11);
    text.print(right);
    display.drawFastHLine(0, 14, display.width(), GxEPD_BLACK);
}

void drawFooter(const Message& m, int pages) {
    text.setFont(u8g2_font_6x13_t_cyrillic);
    int y = display.height() - 3;
    char left[64];
    if (!m.read) {
        snprintf(left, sizeof(left), "нажми: прочитано");
    } else if (viewIdx == 0 && viewPage == 0) {
        snprintf(left, sizeof(left), "нажми: далее, держи: к новому");
    } else if (m.local) {
        snprintf(left, sizeof(left), "сообщение пейджера");
    } else {
        char t[8];
        formatMinute(t, sizeof(t), m.minute);
        snprintf(left, sizeof(left), "получено %s, %d dBm", t, m.rssi);
    }
    text.setCursor(2, y);
    text.print(left);

    char right[16];
    if (pages > 1) {
        snprintf(right, sizeof(right), "%d/%d с%d/%d", viewIdx + 1, historyCount, viewPage + 1, pages);
    } else {
        snprintf(right, sizeof(right), "%d/%d", viewIdx + 1, historyCount);
    }
    text.setCursor(display.width() - text.getUTF8Width(right) - 2, y);
    text.print(right);
}

enum class Refresh { Auto, NoFull, Full, HeaderOnly };

// Auto: partial, or full once kFastRefreshesPerFull partials piled up.
// NoFull: partial even past the limit, for button presses (a full refresh
// takes ~2 s and flashes). HeaderOnly: the clock tick; it does not count
// toward the limit, the periodic full refresh clears its ghosting.
void redraw(Refresh mode = Refresh::Auto) {
    if (mode == Refresh::HeaderOnly) {
        display.setPartialWindow(0, 0, display.width(), kHeaderHeight);
    } else if (mode == Refresh::Full || (mode == Refresh::Auto && fastRefreshes >= kFastRefreshesPerFull)) {
        display.setFullWindow();
        fastRefreshes = 0;
    } else {
        display.setPartialWindow(0, 0, display.width(), display.height());
        fastRefreshes++;
    }

    uint32_t mv = batteryMillivolts();
    char clock[8];
    drawnMinute = currentMinute();
    formatMinute(clock, sizeof(clock), drawnMinute);
    const Message* m = msgAt(viewIdx);
    int pages = m ? pageCount(*m) : 0;

    // Temperature and humidity from the base, if recent: "23° 45%".
    char envStr[16] = "";
    envDirty = false;
    envShown = envFresh();
    if (envShown) {
        int t = (envData.temp10 + (envData.temp10 >= 0 ? 5 : -5)) / 10;
        // The font may lack U+00B0; fall back to "C".
        text.setFont(u8g2_font_6x13_t_cyrillic);
        const char* deg = text.getUTF8Width("°") > 0 ? "°" : "C";
        if (envData.hum10 != pager::kNoHumidity) {
            snprintf(envStr, sizeof(envStr), "%d%s %u%%", t, deg, (envData.hum10 + 5) / 10);
        } else {
            snprintf(envStr, sizeof(envStr), "%d%s", t, deg);
        }
    }

    char left[64], right[32];
    snprintf(right, sizeof(right), "%s%lu.%02luV", m && !m->read ? "НОВОЕ  " : "", mv / 1000,
             (mv % 1000) / 10);
    drawnUsb = usbPower();
    char id[8];
    snprintf(id, sizeof(id), "%04X", myId);
    snprintf(left, sizeof(left), "%s  %s%s%s", cfg.name[0] ? cfg.name : id, clock, envStr[0] ? "  " : "", envStr);
    // A long name plus the sensor reading may not fit beside the right side;
    // the name goes first.
    text.setFont(u8g2_font_6x13_t_cyrillic);
    if (text.getUTF8Width(left) + text.getUTF8Width(right) + (drawnUsb ? 11 : 0) + 10 > display.width()) {
        snprintf(left, sizeof(left), "%s%s%s", clock, envStr[0] ? "  " : "", envStr);
    }

    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        text.setForegroundColor(GxEPD_BLACK);
        text.setBackgroundColor(GxEPD_WHITE);
        drawHeader(left, right);
        if (mode == Refresh::HeaderOnly) continue;

        text.setFont(u8g2_font_10x20_t_cyrillic);
        if (m) {
            drawWrapped(m->text, 2, 34, display.width() - 4, viewPage * kBodyLines, kBodyLines, true);
            drawFooter(*m, pages);
        } else {
            text.setCursor(2, 34);
            text.print("Нет сообщений");
        }
    } while (display.nextPage());

    display.hibernate();  // panel draws ~0 between updates
}

bool inHistory(uint16_t from, uint16_t seq) {
    for (int i = 0; i < historyCount; i++) {
        Message* m = msgAt(i);
        if (m->from == from && m->seq == seq) return true;
    }
    return false;
}

void handlePacket() {
    uint8_t buf[256];  // a foreign LoRa packet can be up to 255 bytes
    size_t n = radio.getPacketLength();
    if (n > sizeof(buf)) n = sizeof(buf);
    int16_t st = radio.readData(buf, n);
    if (st != RADIOLIB_ERR_NONE) {
        Serial.printf("rx error: %d\n", st);
        return;
    }

    pager::Packet pkt;
    if (!cipher.open(buf, n, pkt) || !pager::isForMe(pkt, myId)) return;

    switch (pkt.type) {
        case pager::Type::Msg: {
            // A duplicate means our ACK was lost and the base resent: ACK again,
            // leave the screen alone. ACK goes before the redraw because a full
            // e-ink refresh takes a couple of seconds and the base is waiting.
            bool duplicate = seenNonce(pkt.nonce) || inHistory(pkt.src, pkt.seq);
            int16_t rssi = radio.getRSSI();
            if (pkt.dst == pager::kBroadcast) {
                // Every pager ACKs a broadcast; random slots keep the ACKs apart.
                delay(random(pager::kBroadcastAckSlots) * pager::ackSlotMs(radio));
            }
            send(pager::Type::Ack, pkt.src, pkt.seq);
            if (!duplicate) {
                historyHead = (historyHead + 1) % kHistorySize;
                if (historyCount < kHistorySize) historyCount++;
                Message& m = history[historyHead];
                m = Message{};
                m.from = pkt.src;
                m.seq = pkt.seq;
                m.rssi = rssi;
                m.minute = currentMinute();
                memcpy(m.text, pkt.payload, pkt.len + 1);
                viewIdx = 0;
                viewPage = 0;
                lastBlinkMs = millis();
                redraw(Refresh::Auto);
                ignorePressesBefore = xTaskGetTickCount();
            }
            break;
        }
        case pager::Type::Env:
            if (pkt.len < pager::kEnvPayloadLen) break;
            envData.temp10 = (int16_t)pager::get16(pkt.payload);
            envData.hum10 = pager::get16(pkt.payload + 2);
            envData.tick = xTaskGetTickCount();
            envData.valid = true;
            envDirty = true;
            break;
        case pager::Type::Time: {
            if (pkt.len < pager::kTimePayloadLen) break;
            if (millis() - lastTimeRequestMs > kTimeAnswerWindowMs) break;
            // The base stamps the time for the end of its transmission, with
            // milliseconds; back-date the sync point by those.
            uint16_t ms = pager::get16(pkt.payload + 6);
            clk.unixAtSync = pager::get32(pkt.payload);
            clk.offsetMin = (int16_t)pager::get16(pkt.payload + 4);
            clk.tickAtSync = xTaskGetTickCount() - (uint32_t)ms * configTICK_RATE_HZ / 1000;
            clk.valid = true;
            nextTimeRequest = millis() + kTimeResyncMs;
            timeRetryMs = kTimeRetryMinMs;
            break;  // the loop redraws the header if the minute changed
        }
        default:
            break;
    }
}

// Shows a notice from the pager itself (settings applied, config errors).
void addLocalMessage(const char* textUtf8) {
    historyHead = (historyHead + 1) % kHistorySize;
    if (historyCount < kHistorySize) historyCount++;
    Message& m = history[historyHead];
    m = Message{};
    m.read = true;
    m.local = true;
    m.minute = currentMinute();
    snprintf(m.text, sizeof(m.text), "%s", textUtf8);
    viewIdx = 0;
    viewPage = 0;
}

// Leaves the radio in standby, like send(). Carries our name so bases can
// show it.
void requestTime() {
    send(pager::Type::TimeReq, pager::kBroadcast, 0, cfg.name);
    lastTimeRequestMs = millis();
    // Back off while no base answers, so a base without WiFi does not cost
    // a transmission every 10 minutes.
    nextTimeRequest = millis() + timeRetryMs;
    timeRetryMs = min(timeRetryMs * 2, kTimeRetryMaxMs);
}

// Returns true if it transmitted, so the caller knows RX needs re-arming.
bool handleButton(uint8_t shorts, uint8_t holds) {
    lastPressMs = millis();
    if (historyCount == 0) return false;

    bool sent = false;
    bool changed = false;
    int oldIdx = viewIdx, oldPage = viewPage;
    if (holds) {
        viewIdx = 0;
        viewPage = 0;
    }
    while (shorts--) {
        Message* m = msgAt(viewIdx);
        if (!m->read) {
            // First press on an unread message only marks it read.
            m->read = true;
            // NOTE: READ is sent once without confirmation; if it collides,
            // the base never shows "read".
            send(pager::Type::Read, m->from, m->seq);
            sent = true;
            changed = true;
        } else if (viewPage + 1 < pageCount(*m)) {
            viewPage++;
        } else {
            viewIdx = (viewIdx + 1) % historyCount;
            viewPage = 0;
        }
    }
    // A single read one-page message wraps onto itself; skip the refresh.
    if (changed || viewIdx != oldIdx || viewPage != oldPage) redraw(Refresh::NoFull);
    return sent;
}

// Reads CONFIG.TXT after the host has finished writing it and applies it if
// it changed. Returns true if the radio was reconfigured (RX needs re-arming).
bool applyConfigFromDisk() {
    static char text[2048];
    static uint32_t lastHash = 0;
    size_t len = 0, size = 0;
    DiskRead r = usbDiskReadConfig(text, sizeof(text), len, size);
    if (r == DiskRead::Busy) return false;  // retried on the next pass
    usbDiskDone();
    if (r == DiskRead::Missing) return false;

    uint32_t hash = 2166136261u;  // FNV-1a, to skip writes that left the file as is
    for (size_t i = 0; i < len; i++) hash = (hash ^ (uint8_t)text[i]) * 16777619u;
    if (hash == lastHash) return false;
    lastHash = hash;

    // Fields missing from the file keep their current values.
    Config next = cfg;
    char err[64];
    bool ok = size <= sizeof(text);
    if (!ok) snprintf(err, sizeof(err), "файл больше %u байт", (unsigned)sizeof(text));
    if (ok) ok = parseConfig(text, len, next, err, sizeof(err));
    if (!ok) {
        char msg[96];
        snprintf(msg, sizeof(msg), "CONFIG.TXT не принят: %s", err);
        addLocalMessage(msg);
        redraw(Refresh::Auto);
        return false;
    }
    bool same = strcmp(next.name, cfg.name) == 0 && next.freqKHz == cfg.freqKHz && next.mode == cfg.mode &&
                next.power == cfg.power &&
                next.keySet == cfg.keySet && memcmp(next.key, cfg.key, sizeof(cfg.key)) == 0;
    if (same) return false;

    cfg = next;
    bool saved = saveConfig(cfg);
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    radio.standby();
    pager::configureRadio(radio, cfg.freqKHz, cfg.mode, cfg.power);

    char msg[200];  // Cyrillic takes two bytes a letter
    snprintf(msg, sizeof(msg), "Настройки %s: имя %s, %lu.%03lu МГц, %s, %d дБм, ключ %s",
             saved ? "сохранены" : "НЕ сохранены", cfg.name[0] ? cfg.name : "-",
             (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000),
             pager::modeName(cfg.mode), cfg.power, cfg.keySet ? "свой" : "общий");
    addLocalMessage(msg);
    redraw(Refresh::Auto);
    // Tell the bases our (possibly new) name and pick up the time.
    timeRetryMs = kTimeRetryMinMs;
    requestTime();
    return true;
}

void blinkIfUnread() {
    if (!anyUnread() || millis() - lastBlinkMs < kBlinkEveryMs) return;
    lastBlinkMs = millis();
    digitalWrite(PIN_LED1, LED_STATE_ON);
    delay(kBlinkOnMs);
    digitalWrite(PIN_LED1, !LED_STATE_ON);
}

// Sleep until the earliest of: next minute boundary (clock tick), return to
// the newest message, next LED blink. Capped at kIdleWakeMs.
// Settings are applied on eject. Hosts that never send eject get them this
// long after their last write.
constexpr uint32_t kDiskQuietMs = 10000;

uint32_t sleepMs() {
    uint32_t ms = kIdleWakeMs;
    if (clk.valid) {
        uint32_t intoMinute = ((clk.unixAtSync % 60) * 1000 + msSinceSync()) % 60000;
        ms = min(ms, 60000 - intoMinute + 20);
    }
    uint32_t now = millis();
    if (viewIdx != 0 || viewPage != 0) {
        uint32_t since = now - lastPressMs;
        ms = min(ms, since >= kHomeAfterMs ? 1 : kHomeAfterMs - since);
    }
    if (anyUnread()) {
        uint32_t since = now - lastBlinkMs;
        ms = min(ms, since >= kBlinkEveryMs ? 1 : kBlinkEveryMs - since);
    }
    if (usbDiskPending()) ms = min(ms, (uint32_t)500);  // on USB power anyway
    return ms;
}

}  // namespace

void setup() {
    Serial.begin(115200);
    myId = NRF_FICR->DEVICEID[0] & 0xFFFF;
    if (myId == pager::kBroadcast) myId = 0xFFFE;
    randomSeed(hwRandom());

    wakeSem = xSemaphoreCreateBinary();

    bool fsOk = loadConfig(cfg);
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);
    static char cfgText[2048];
    size_t cfgLen = formatConfig(cfg, cfgText, sizeof(cfgText));
    usbDiskBegin(cfgText, cfgLen, [] { xSemaphoreGive(wakeSem); });

    pinMode(ADC_CTRL, OUTPUT);
    digitalWrite(ADC_CTRL, !ADC_CTRL_ENABLED);
    pinMode(PIN_BUTTON1, INPUT_PULLUP);
    // NOTE: attachInterrupt uses a GPIOTE IN channel, which may add tens of uA
    // in sleep. If the measured idle current is high, switch to PORT/SENSE.
    attachInterrupt(digitalPinToInterrupt(PIN_BUTTON1), onButtonIrq, CHANGE);

    display.epd2.selectSPI(SPI1, SPISettings(4000000, MSBFIRST, SPI_MODE0));
    display.init(0, true, 10, false);
    display.setRotation(kRotation);
    text.begin(display);

    SPI.begin();
    int16_t st = radio.begin(pager::freqMHz(cfg.freqKHz), pager::kBandwidthKHz,
                             pager::modeSF(cfg.mode), pager::kCodingRate, pager::kSyncWord,
                             cfg.power, pager::modePreambleSymbols(cfg.mode),
                             pager::kTcxoVoltage, false);
    if (st == RADIOLIB_ERR_NONE) st = radio.setDio2AsRfSwitch(true);
    if (st == RADIOLIB_ERR_NONE) st = pager::configureRadio(radio, cfg.freqKHz, cfg.mode, cfg.power);
    if (st != RADIOLIB_ERR_NONE) {
        historyHead = 0;
        historyCount = 1;
        history[0].read = true;
        snprintf(history[0].text, sizeof(history[0].text), "Ошибка радио: %d", st);
        redraw(Refresh::Full);
        while (true) delay(1000);
    }
    radio.setDio1Action(onRadioIrq);

    if (!fsOk) addLocalMessage("Ошибка flash: настройки не сохраняются");
    redraw(Refresh::Full);
    requestTime();
    listen();
}

void loop() {
    // Sleep until the radio, the button or a timer. FreeRTOS tickless idle
    // puts the nRF52 into System ON sleep while we wait here.
    xSemaphoreTake(wakeSem, pdMS_TO_TICKS(sleepMs()));
    bool rearm = millis() - lastListen >= kRxWatchdogMs;
    bool drawn = false;

    // Radio first: a packet sitting in the FIFO would be overwritten by a TX.
    uint8_t shorts, holds;
    if (radioIrq) {
        radioIrq = false;
        handlePacket();
        rearm = true;
        // Presses latched while a new message was drawn would mark it read
        // before the user saw it.
        takeButtonEvents(shorts, holds);
    }
    takeButtonEvents(shorts, holds);
    if (shorts || holds) {
        rearm |= handleButton(shorts, holds);
        drawn = true;
    }

    // Not while a packet waits in the FIFO: retuning would discard it.
    if (!radioIrq && usbDiskReady(kDiskQuietMs) && applyConfigFromDisk()) {
        rearm = true;
        drawn = true;
    }

    // Browsing times out back to the newest message.
    if ((viewIdx != 0 || viewPage != 0) && millis() - lastPressMs >= kHomeAfterMs) {
        viewIdx = 0;
        viewPage = 0;
        redraw(Refresh::Auto);
        drawn = true;
    }

    // The loop wakes every minute; the header changes every kClockTickMin.
    int32_t minute = currentMinute();
    bool ticked = tickOf(minute) != tickOf(drawnMinute);
    if (!drawn && ticked && minute >= 0 && minute % (60 * kFullRefreshEveryHours) < kClockTickMin) {
        redraw(Refresh::Full);
    } else if (!drawn && (ticked || usbPower() != drawnUsb ||
                          // With a clock, a new reading waits for the next clock step.
                          (envDirty && !clk.valid) || (envShown && !envFresh()))) {
        // USB plug/unplug shows up at the next wake, at most a minute later.
        redraw(Refresh::HeaderOnly);
    }

    blinkIfUnread();

    // After the redraws, so RX is armed right after TIMEREQ and the base's
    // answer in the first slot is not missed.
    if (!radioIrq && (int32_t)(millis() - nextTimeRequest) >= 0) {
        requestTime();
        rearm = true;
    }

    // A packet that arrived during a redraw is still in the FIFO; let the
    // next pass read it instead of restarting RX over it.
    if (rearm && !radioIrq) listen();
}

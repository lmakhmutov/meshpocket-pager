// MeshPocket pager: listens in LoRa RX duty-cycle mode, keeps the last few
// messages, shows them on the e-ink with a clock in the header, ACKs
// delivery and sends "read" from the button.
//
// Button: short press marks the shown message read, then pages through it
// and through older messages. Hold (0.8 s) jumps back to the newest. A long
// hold (3 s) opens a diagnostics screen.
//
// Settings (name, frequency, mode, power, key) are baked into the UF2 by the
// base (pager_proto.h, kProvisionAddr) and applied at the first boot.
//
// On a nearly empty battery it shows a notice and switches off (powerOff()).

#include <Adafruit_TinyUSB.h>
#include <Arduino.h>
#include <GxEPD2_BW.h>
#include <RadioLib.h>
#include <SPI.h>
#include <U8g2_for_Adafruit_GFX.h>

#include "config.h"
#include "pager_proto.h"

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
// Message body fonts, largest first. A message takes the first one in which
// it fits on one screen; one that fits none is paged in kPagedLayout. The body
// spans y=17..108, between the header window and the footer.
struct BodyLayout {
    const uint8_t* font;
    int8_t pitch;          // line height, px
    int8_t firstBaseline;  // y of the first line's baseline
    int8_t lines;          // lines per page
};
constexpr BodyLayout kLayouts[] = {
    {u8g2_font_inr24_t_cyrillic, 34, 48, 2},  // ~20 characters, readable across a room; Й/Ё stay below the header
    {u8g2_font_10x20_t_cyrillic, 20, 34, 4},
    {u8g2_font_9x15_t_cyrillic, 15, 29, 6},
    {u8g2_font_8x13_t_cyrillic, 13, 28, 7},
    {u8g2_font_7x13_t_cyrillic, 13, 28, 7},  // a full 200-character message
    {u8g2_font_6x13_t_cyrillic, 13, 28, 7},  // long words, many line breaks
};
constexpr int kLayoutCount = sizeof(kLayouts) / sizeof(kLayouts[0]);
constexpr int kPagedLayout = 4;  // 7x13: smallest comfortable size for paging
constexpr int kHeaderHeight = 16;
constexpr uint32_t kSplashMs = 2000;  // boot screen time after its refresh ends

constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kHoldMs = 800;
constexpr uint32_t kDiagHoldMs = 3000;
constexpr uint32_t kDiagTimeoutMs = 30000;
constexpr uint32_t kLowBatteryMv = 3300;      // below: "ЗАРЯДИТЕ", no clock redraws
constexpr uint32_t kNoLinkMs = 75 * 60000UL;  // 2.5 beacon intervals without a base
constexpr uint32_t kHomeAfterMs = 20000;   // browsing returns to the newest message
constexpr uint32_t kBlinkEveryMs = 20000;  // LED flash while something is unread
constexpr uint32_t kBlinkOnMs = 20;

// If the radio sees a preamble but the header fails, it can stay in RX with
// no IRQ. Re-arming on a timer bounds that.
constexpr uint32_t kRxWatchdogMs = 5 * 60 * 1000;
// Upper bound on any sleep, under the 180 s watchdog.
constexpr uint32_t kIdleWakeMs = 150000;
// Retry interval while the radio does not start, doubling up to the cap: a
// dead chip spends seconds in BUSY timeouts on every try.
constexpr uint32_t kRadioRetryMinMs = 60000;
constexpr uint32_t kRadioRetryMaxMs = 3600 * 1000UL;
// Below this, in two readings in a row and without USB, the pager switches
// off with a notice instead of letting a sagging battery cut an e-ink refresh
// in half (which leaves the screen white).
// NOTE: taken from Li-ion discharge curves; the MeshPocket's own cut-off
// voltage is unknown. Raise it if pagers die mid-refresh above it.
constexpr uint32_t kShutdownMv = 3200;
// A switched-off cell recovers a little at rest; booting needs this much so
// that a reset does not start a pager that switches off again minutes later.
constexpr uint32_t kBootMinMv = kShutdownMv + 100;
constexpr uint32_t kBatteryCheckMs = 5 * 60000UL;
constexpr uint32_t kTimeRetryMinMs = 10 * 60 * 1000;     // first retry when nobody answers
constexpr uint32_t kTimeRetryMaxMs = 6 * 3600 * 1000UL;  // backoff cap
// Base beacons carry the time every 30 min; TIMEREQ is the fallback when no
// beacon has set the clock for this long.
constexpr uint32_t kTimeResyncMs = 24 * 3600 * 1000UL;
// A beacon may move a running clock by at most this much, so a recorded
// beacon replayed later cannot set it back.
constexpr int32_t kBeaconMaxStepS = 120;

SemaphoreHandle_t wakeSem;
volatile bool radioIrq = false;

// Button state, written by the ISR. Gestures are classified from edge times
// so a press made during a slow e-ink refresh is still measured right.
volatile bool btnDown = false;
volatile uint32_t btnDownTick = 0;
volatile uint8_t pendingShort = 0;
volatile uint8_t pendingHold = 0;
volatile uint8_t pendingDiag = 0;

uint16_t myId;
uint32_t resetReason = 0;  // RESETREAS at boot (the core reads and clears it), for the diagnostics screen

// What the pager was doing, kept in RAM that a watchdog, pin or soft reset
// leaves alone (a power loss does not), so after a reset the diagnostics
// screen shows how long the previous run lasted and where it stopped.
enum class Stage : uint32_t { Boot, Sleep, Loop, Packet, Send, Listen, Draw, Button, RadioSetup };

const char* stageText(Stage s) {
    static const char* names[] = {"старт", "сон",   "цикл",   "пакет", "передача",
                                  "приём", "экран", "кнопка", "радио"};
    uint32_t i = (uint32_t)s;
    return i < sizeof(names) / sizeof(names[0]) ? names[i] : "?";
}

// Why the previous run ended, when the firmware itself caught it.
enum class Cause : uint32_t { None, Watchdog, Fault };

// LOCKUP is a fault inside the fault handler, which cannot record it.
constexpr uint32_t kCrashResetMask = POWER_RESETREAS_DOG_Msk | POWER_RESETREAS_LOCKUP_Msk;

// No default member initializers: a constructor would clear the record at boot.
struct Crumbs {
    uint32_t magic;
    uint32_t uptimeS;
    uint32_t batteryMv;
    Stage stage;
    Cause cause;
    uint32_t pc;       // where the CPU was when the watchdog or a fault hit, 0 otherwise
    uint32_t crashes;     // watchdog and fault resets since the record was last lost
    uint32_t bootFaults;  // faults in a row, each within a minute of boot
    uint32_t check;
};
// .noinit is placed by linker/meshpocket.ld, in RAM that nothing clears.
static_assert(sizeof(Crumbs) <= 64, "record outgrew the NOINIT region in linker/meshpocket.ld");
__attribute__((section(".noinit"))) volatile Crumbs crumbs;

// Per build, so a record left by the previous firmware (a UF2 update ends in
// a soft reset) is not shown with this build's addresses.
constexpr uint32_t fnv1a(const char* s, uint32_t h = 2166136261u) {
    return *s ? fnv1a(s + 1, (h ^ (uint8_t)*s) * 16777619u) : h;
}
// scripts/build_stamp.py sets BUILD_STAMP anew for every build.
#ifndef BUILD_STAMP
#define BUILD_STAMP __DATE__ " " __TIME__
#endif
constexpr uint32_t kCrumbsMagic = fnv1a(BUILD_STAMP);

// The previous run's record, copied at boot.
bool prevValid = false;
uint32_t prevUptimeS = 0, prevBatteryMv = 0, prevPc = 0;
Stage prevStage = Stage::Boot;
Cause prevCause = Cause::None;

uint32_t crumbsCheck() {
    return crumbs.magic ^ crumbs.uptimeS ^ crumbs.batteryMv ^ (uint32_t)crumbs.stage ^ (uint32_t)crumbs.cause ^
           crumbs.pc ^ crumbs.crashes ^ crumbs.bootFaults ^ 0xA5A5A5A5;
}

// With interrupts off, so the watchdog handler never sees a half-written record.
template <typename F>
void editCrumbs(F f) {
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    f();
    crumbs.check = crumbsCheck();
    __set_PRIMASK(primask);
}

void setStage(Stage s) {
    editCrumbs([s] { crumbs.stage = s; });
}

class StageScope {
   public:
    explicit StageScope(Stage s) : prev_(crumbs.stage) { setStage(s); }
    ~StageScope() { setStage(prev_); }

   private:
    Stage prev_;
};

// What the pager knows about its link to the bases.
uint16_t homeBase = 0;         // base whose messages and TIME we take; its beacons set env
bool baseHeard = false;
uint32_t lastBaseHeardTick = 0;
int16_t lastRssi = 0;
float lastSnr = 0;
uint32_t lastBatteryMv = 0;
bool diagView = false;
uint32_t diagShownMs = 0;
bool drawnNoLink = false;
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
    char text[pager::kMaxTextUtf8 + 1] = {};  // decoded: Russian takes 2 bytes per letter here
};

Message history[kHistorySize];  // ring, newest at historyHead
int historyHead = -1;
int historyCount = 0;

int viewIdx = 0;   // 0 = newest
int viewPage = 0;  // page within the shown message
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
constexpr uint32_t kEnvStaleMs = 75 * 60000UL;  // 2.5 beacon intervals, like kNoLinkMs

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
bool radioDown = false;  // the last listen() could not start RX, even after a reset
uint32_t radioRetryAt = 0;
uint32_t radioRetryMs = kRadioRetryMinMs;
uint32_t lastBatteryCheckMs = 0;
bool batteryWasLow = false;  // the previous periodic reading was below kShutdownMv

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
    // Cleared once stale, so a tick wrap (~48 days) cannot make it fresh again.
    if (envData.valid && ageMs >= kEnvStaleMs) envData.valid = false;
    return envData.valid;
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

volatile uint32_t radioIrqTick = 0;  // when the last packet ended, for clock sync

void onRadioIrq() {
    radioIrqTick = xTaskGetTickCountFromISR();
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
        if (ms >= kDiagHoldMs) {
            pendingDiag++;
        } else if (ms >= kHoldMs) {
            pendingHold++;
        } else {
            pendingShort++;
        }
        wake();
    }
}

void takeButtonEvents(uint8_t& shorts, uint8_t& holds, uint8_t& diags) {
    noInterrupts();
    shorts = pendingShort;
    holds = pendingHold;
    diags = pendingDiag;
    pendingShort = pendingHold = pendingDiag = 0;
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

// The whole radio setup. begin() pulses the SX1262 reset line first, so this
// also revives a chip that stopped answering.
int16_t setupRadio() {
    StageScope stage(Stage::RadioSetup);
    radio.clearDio1Action();
    int16_t st = radio.begin(pager::freqMHz(cfg.freqKHz), pager::kBandwidthKHz, pager::modeSF(cfg.modem.mode),
                             cfg.modem.cr, pager::kSyncWord, cfg.power, pager::preambleSymbols(cfg.modem),
                             pager::kTcxoVoltage, false);
    if (st == RADIOLIB_ERR_NONE) st = radio.setDio2AsRfSwitch(true);
    if (st == RADIOLIB_ERR_NONE) st = pager::configureRadio(radio, cfg.freqKHz, cfg.modem, cfg.power);
    radio.setDio1Action(onRadioIrq);
    return st;
}

int16_t startRx() {
    // Header and CRC errors also raise DIO1, so a garbled packet wakes us to
    // re-arm instead of leaving the radio in continuous RX until the watchdog.
    constexpr RadioLibIrqFlags_t kMask =
        (1UL << RADIOLIB_IRQ_RX_DONE) | (1UL << RADIOLIB_IRQ_HEADER_ERR) | (1UL << RADIOLIB_IRQ_CRC_ERR);
    return radio.startReceiveDutyCycleAuto(pager::preambleSymbols(cfg.modem), pager::kMinRxSymbols,
                                           RADIOLIB_IRQ_RX_DEFAULT_FLAGS, kMask);
}

// The loop keeps feeding the watchdog while the radio is dead, so a chip that
// stops answering is reset here, and again after a growing interval until it
// works. Until then no base is heard, and the header says "нет связи" after
// kNoLinkMs.
void listen() {
    StageScope stage(Stage::Listen);
    lastListen = millis();
    int16_t st = startRx();
    if (st != RADIOLIB_ERR_NONE) {
        radio.standby();  // one retry from a known state
        st = startRx();
    }
    if (st != RADIOLIB_ERR_NONE) {
        Serial.printf("rx start failed: %d, resetting the radio\n", st);
        st = setupRadio();
        if (st == RADIOLIB_ERR_NONE) st = startRx();
    }
    if (st == RADIOLIB_ERR_NONE) {
        radioDown = false;
        radioRetryMs = kRadioRetryMinMs;
        return;
    }
    Serial.printf("rx start failed after reset: %d\n", st);
    radioDown = true;
    radioRetryAt = millis() + radioRetryMs;
    radioRetryMs = min(radioRetryMs * 2, kRadioRetryMaxMs);
}

// Every pager packet goes to a base, which listens continuously, so it uses
// the short preamble, and starts with our battery voltage. extra follows it.
// Leaves the radio in standby; the caller re-arms RX with listen().
void send(pager::Type type, uint16_t dst, uint16_t seq, const uint8_t* extra, size_t extraLen) {
    StageScope stage(Stage::Send);
    pager::Packet pkt{};
    pkt.type = type;
    pkt.dst = dst;
    pkt.src = myId;
    pkt.seq = seq;
    pkt.nonce = hwRandom();
    lastBatteryMv = batteryMillivolts();
    pager::put16(pkt.payload, (uint16_t)lastBatteryMv);
    extraLen = min(extraLen, pager::kMaxPayload - pager::kBatteryLen);
    memcpy(pkt.payload + pager::kBatteryLen, extra, extraLen);
    pkt.len = pager::kBatteryLen + extraLen;
    uint8_t buf[pager::kMaxPacket];
    size_t n = cipher.seal(pkt, buf, sizeof(buf));
    radio.clearDio1Action();
    radio.setPreambleLength(pager::kShortPreambleSymbols);
    int16_t st = radio.transmit(buf, n);
    radio.setPreambleLength(pager::preambleSymbols(cfg.modem));
    radio.setDio1Action(onRadioIrq);
    if (st != RADIOLIB_ERR_NONE) Serial.printf("tx failed: %d\n", st);
}

// ACK/READ: battery (added by send), then RSSI and SNR*4 of the packet acked,
// so the base sees the link quality in both directions.
void sendAck(pager::Type type, uint16_t dst, uint16_t seq, int16_t rssi, float snr) {
    uint8_t extra[2] = {(uint8_t)(int8_t)constrain(rssi, -128, 127),
                        (uint8_t)(int8_t)constrain((int)lroundf(snr * 4), -128, 127)};
    send(type, dst, seq, extra, sizeof(extra));
}

// Word wrap for UTF-8 text. Breaks on spaces and '\n'; a word wider than the
// screen is split between characters. Draws lines [firstLine, firstLine +
// maxLines) and returns the total line count. With draw = false it only counts.
int drawWrapped(const char* s, int x, int y, int pitch, int width, int firstLine, int maxLines, bool draw) {
    // static: keeps ~400 bytes off the small loop-task stack.
    static char line[pager::kMaxTextUtf8 + 1];
    static char cand[pager::kMaxTextUtf8 + 1];
    line[0] = 0;
    int lines = 0;

    auto flush = [&]() {
        int row = lines - firstLine;
        if (draw && row >= 0 && row < maxLines) {
            text.setCursor(x, y + row * pitch);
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
            if (text.getUTF8Width(cand) <= width) {
                strcpy(line, cand);
            } else {
                if (line[0]) flush();
                snprintf(cand, sizeof(cand), "%.*s", (int)wl, w);
                if (text.getUTF8Width(cand) <= width) {
                    strcpy(line, cand);
                } else {
                    // Too long for one line: fill lines character by character.
                    const char* p = w;
                    while (p < w + wl) {
                        const char* q = p + 1;
                        while (q < w + wl && ((uint8_t)*q & 0xC0) == 0x80) q++;  // UTF-8 continuation bytes
                        size_t ll = strlen(line);
                        snprintf(cand, sizeof(cand), "%s%.*s", line, (int)(q - p), p);
                        if (ll && text.getUTF8Width(cand) > width) {
                            flush();
                            snprintf(line, sizeof(line), "%.*s", (int)(q - p), p);
                        } else {
                            strcpy(line, cand);
                        }
                        p = q;
                    }
                }
            }
        }
        if (*s == '\n') flush();
        if (*s) s++;
    }
    if (line[0]) flush();
    return lines;
}

struct Layout {
    const BodyLayout* body;
    int pages;
};

// Depends on the text only, so the page count cannot change between presses.
Layout layoutFor(const Message& m) {
    const int width = display.width() - 4;
    for (const BodyLayout& b : kLayouts) {
        text.setFont(b.font);
        if (drawWrapped(m.text, 2, 0, b.pitch, width, 0, 0, false) <= b.lines) return {&b, 1};
    }
    const BodyLayout& b = kLayouts[kPagedLayout];
    text.setFont(b.font);
    int lines = drawWrapped(m.text, 2, 0, b.pitch, width, 0, 0, false);
    return {&b, (lines + b.lines - 1) / b.lines};
}

int pageCount(const Message& m) { return layoutFor(m).pages; }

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

bool noLink() {
    uint32_t sinceMs = baseHeard ? (uint64_t)(xTaskGetTickCount() - lastBaseHeardTick) * 1000 / configTICK_RATE_HZ
                                 : millis();
    return sinceMs > kNoLinkMs;
}

bool lowBattery() { return lastBatteryMv && lastBatteryMv < kLowBatteryMv; }

const char* resetReasonText() {
    if (prevCause == Cause::Fault) return "сбой";  // a soft reset by our fault handler
    if ((resetReason & POWER_RESETREAS_DOG_Msk) || prevCause == Cause::Watchdog) return "watchdog";
    if (resetReason & POWER_RESETREAS_LOCKUP_Msk) return "lockup";
    if (resetReason & POWER_RESETREAS_SREQ_Msk) return "soft";
    if (resetReason & POWER_RESETREAS_RESETPIN_Msk) return "reset";
    if (resetReason & POWER_RESETREAS_VBUS_Msk) return "USB";  // woken from powerOff()
    // RAM survived, so the power did not go away.
    return prevValid ? "?" : "питание";
}

// Diagnostics body: what a range test or a support call needs.
void drawDiagnostics() {
    char line[80];
    int y = 28;  // first row just under the header
    auto row = [&](const char* t) {
        text.setCursor(2, y);
        text.print(t);
        y += 13;
    };
    text.setFont(u8g2_font_6x13_t_cyrillic);
    snprintf(line, sizeof(line), "ID %04X  база %04X", myId, homeBase);
    row(line);
    snprintf(line, sizeof(line), "%lu.%03lu МГц SF%d 4/%d, пробужд. %u мс, %d дБм",
             (unsigned long)(cfg.freqKHz / 1000), (unsigned long)(cfg.freqKHz % 1000), pager::modeSF(cfg.modem.mode),
             cfg.modem.cr, pager::wakeMs(cfg.modem), cfg.power);
    row(line);
    if (baseHeard) {
        uint32_t ago = (uint64_t)(xTaskGetTickCount() - lastBaseHeardTick) / configTICK_RATE_HZ / 60;
        snprintf(line, sizeof(line), "RSSI %d dBm, SNR %.1f dB, %lu мин назад", lastRssi, lastSnr, (unsigned long)ago);
    } else {
        snprintf(line, sizeof(line), "базу ещё не слышал");
    }
    row(line);
    snprintf(line, sizeof(line), "батарея %lu.%02lu В, USB %s, часы %s", (unsigned long)(lastBatteryMv / 1000),
             (unsigned long)(lastBatteryMv % 1000 / 10), usbPower() ? "да" : "нет", clk.valid ? "есть" : "нет");
    row(line);
    uint32_t up = millis() / 60000;
    int n = snprintf(line, sizeof(line), "работает %lu ч %lu м, сброс: %s", (unsigned long)(up / 60),
                     (unsigned long)(up % 60), resetReasonText());
    bool crashed = prevCause != Cause::None || (resetReason & kCrashResetMask);
    if (crashed && crumbs.crashes > 1) snprintf(line + n, sizeof(line) - n, " x%lu", (unsigned long)crumbs.crashes);
    row(line);
    if (prevValid) {
        uint32_t prevMin = prevUptimeS / 60;
        snprintf(line, sizeof(line), "до сброса %lu ч %lu м, %lu.%02lu В, %s", (unsigned long)(prevMin / 60),
                 (unsigned long)(prevMin % 60), (unsigned long)(prevBatteryMv / 1000),
                 (unsigned long)(prevBatteryMv % 1000 / 10), stageText(prevStage));
    } else {
        snprintf(line, sizeof(line), "до сброса: нет данных");
    }
    row(line);
    // The PC means something only with the ELF of the same build.
    n = snprintf(line, sizeof(line), "сборка %s", BUILD_STAMP);
    if (prevPc) snprintf(line + n, sizeof(line) - n, ", PC %08lX", (unsigned long)prevPc);
    row(line);
    text.setCursor(2, display.height() - 3);
    text.print("нажми: назад");
}

enum class Refresh { Auto, NoFull, Full, HeaderOnly };

// Auto: partial, or full once kFastRefreshesPerFull partials piled up.
// NoFull: partial even past the limit, for button presses (a full refresh
// takes ~2 s and flashes). HeaderOnly: the clock tick; it does not count
// toward the limit, the periodic full refresh clears its ghosting.
void redraw(Refresh mode = Refresh::Auto) {
    StageScope stage(Stage::Draw);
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
    lastBatteryMv = mv;
    char clock[8];
    drawnMinute = currentMinute();
    formatMinute(clock, sizeof(clock), drawnMinute);
    const Message* m = msgAt(viewIdx);
    // The body layout is not needed for a clock tick.
    Layout layout{nullptr, 0};
    if (m && mode != Refresh::HeaderOnly) layout = layoutFor(*m);
    int pages = layout.pages;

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

    char left[64], right[64];
    char volts[24];  // "ЗАРЯДИТЕ" is 16 bytes of UTF-8
    if (lowBattery()) {
        snprintf(volts, sizeof(volts), "ЗАРЯДИТЕ");
    } else {
        snprintf(volts, sizeof(volts), "%lu.%02luV", mv / 1000, (mv % 1000) / 10);
    }
    drawnNoLink = noLink();
    snprintf(right, sizeof(right), "%s%s%s", drawnNoLink ? "нет связи  " : "", m && !m->read ? "НОВОЕ  " : "",
             volts);
    drawnUsb = usbPower();
    char id[8];
    snprintf(id, sizeof(id), "%04X", myId);
    snprintf(left, sizeof(left), "%s  %s%s%s", cfg.name[0] ? cfg.name : id, clock, envStr[0] ? "  " : "", envStr);
    // A long name plus the sensor reading may not fit beside the right side;
    // the name goes first.
    text.setFont(u8g2_font_6x13_t_cyrillic);
    auto fits = [&]() {
        return text.getUTF8Width(left) + text.getUTF8Width(right) + (drawnUsb ? 11 : 0) + 10 <= display.width();
    };
    if (!fits()) snprintf(left, sizeof(left), "%s%s%s", clock, envStr[0] ? "  " : "", envStr);
    if (!fits()) snprintf(left, sizeof(left), "%s", clock);

    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        text.setForegroundColor(GxEPD_BLACK);
        text.setBackgroundColor(GxEPD_WHITE);
        drawHeader(left, right);
        if (mode == Refresh::HeaderOnly) continue;

        text.setFont(u8g2_font_10x20_t_cyrillic);
        if (diagView) {
            drawDiagnostics();
        } else if (m) {
            const BodyLayout& b = *layout.body;
            text.setFont(b.font);
            drawWrapped(m->text, 2, b.firstBaseline, b.pitch, display.width() - 4, viewPage * b.lines, b.lines, true);
            drawFooter(*m, pages);
        } else {
            text.setCursor(2, 34);
            text.print("Нет сообщений");
        }
    } while (display.nextPage());

    display.hibernate();  // panel draws ~0 between updates
}

// Boot screen: a pager with radio waves on the left, the name and the
// author on the right. Shown once per power-on.
void drawSplash() {
    StageScope stage(Stage::Draw);
    const uint16_t ink = GxEPD_BLACK, paper = GxEPD_WHITE;
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(paper);
        display.drawRoundRect(2, 2, display.width() - 4, display.height() - 4, 8, ink);

        // Pager body, screen with text lines, button.
        display.fillRoundRect(18, 40, 54, 62, 8, ink);
        display.fillRoundRect(24, 46, 42, 26, 3, paper);
        display.drawFastHLine(28, 52, 32, ink);
        display.drawFastHLine(28, 58, 24, ink);
        display.drawFastHLine(28, 64, 28, ink);
        display.fillCircle(45, 86, 6, paper);
        display.fillCircle(45, 86, 3, ink);

        // Antenna and waves (top half arcs, two pixels thick).
        display.fillRect(61, 22, 4, 18, ink);
        display.fillCircle(63, 22, 3, ink);
        for (int r = 8; r <= 16; r += 8) {  // a third arc would cross the frame
            display.drawCircleHelper(63, 22, r, 0x1 | 0x2, ink);
            display.drawCircleHelper(63, 22, r + 1, 0x1 | 0x2, ink);
        }

        text.setForegroundColor(ink);
        text.setBackgroundColor(paper);
        text.setFont(u8g2_font_helvB24_tr);
        text.setCursor(98, 52);
        text.print("LoRa");
        text.setFont(u8g2_font_10x20_t_cyrillic);
        text.setCursor(100, 74);
        text.print("пейджер");
        display.drawFastHLine(98, 82, 140, ink);
        text.setFont(u8g2_font_6x13_t_cyrillic);
        text.setCursor(98, 98);
        text.print("разработчик: Lmakhmutov");
        text.setCursor(98, 113);
        text.print("сборка " BUILD_STAMP);
    } while (display.nextPage());
}

bool inHistory(uint16_t from, uint16_t seq) {
    for (int i = 0; i < historyCount; i++) {
        Message* m = msgAt(i);
        if (m->from == from && m->seq == seq) return true;
    }
    return false;
}

// Returns true if it already re-armed RX.
// Sensor fields of a BEACON or TIME payload (pager_proto.h).
void takeEnv(const pager::Packet& pkt) {
    const uint8_t* e = pkt.payload + pager::kTimePayloadLen + 1;
    envData.temp10 = (int16_t)pager::get16(e);
    envData.hum10 = pager::get16(e + 2);
    envData.tick = xTaskGetTickCount();
    envData.valid = true;
    envDirty = true;
}

bool handlePacket() {
    StageScope stage(Stage::Packet);
    uint8_t buf[256];  // a foreign LoRa packet can be up to 255 bytes
    size_t n = radio.getPacketLength();
    if (n > sizeof(buf)) n = sizeof(buf);
    int16_t st = radio.readData(buf, n);
    if (st != RADIOLIB_ERR_NONE) {
        Serial.printf("rx error: %d\n", st);
        return false;
    }

    pager::Packet pkt;
    if (!cipher.open(buf, n, pkt) || !pager::isForMe(pkt, myId)) return false;
    bool armed = false;

    // Anything that opens with the network key and is meant for us came
    // from a base (pagers only talk to bases).
    int16_t rssi = radio.getRSSI();
    float snr = radio.getSNR();
    baseHeard = true;
    lastBaseHeardTick = radioIrqTick;
    lastRssi = rssi;
    lastSnr = snr;

    switch (pkt.type) {
        case pager::Type::Ping:
            // Range test: answer with the link quality, show nothing.
            if (pkt.dst != myId) break;
            sendAck(pager::Type::Pong, pkt.src, pkt.seq, rssi, snr);
            listen();
            armed = true;
            break;
        case pager::Type::Msg: {
            homeBase = pkt.src;
            // A duplicate means our ACK was lost and the base resent: ACK again,
            // leave the screen alone. ACK goes before the redraw because a full
            // e-ink refresh takes a couple of seconds and the base is waiting.
            bool duplicate = seenNonce(pkt.nonce) || inHistory(pkt.src, pkt.seq);
            if (pkt.dst == pager::kBroadcast) {
                // Every pager ACKs a broadcast; random slots keep the ACKs apart.
                delay(random(pager::kBroadcastAckSlots) * pager::ackSlotMs(cfg.modem));
            }
            sendAck(pager::Type::Ack, pkt.src, pkt.seq, rssi, snr);
            // Listen through the e-ink refresh (2-3 s) instead of being deaf.
            // A packet that lands meanwhile waits in the FIFO (see loop()).
            listen();
            armed = true;
            if (!duplicate) {
                historyHead = (historyHead + 1) % kHistorySize;
                if (historyCount < kHistorySize) historyCount++;
                Message& m = history[historyHead];
                m = Message{};
                m.from = pkt.src;
                m.seq = pkt.seq;
                m.rssi = rssi;
                m.minute = currentMinute();
                pager::decodeText(pkt.payload, pkt.len, m.text, sizeof(m.text));
                viewIdx = 0;
                viewPage = 0;
                lastBlinkMs = millis();
                redraw(Refresh::Auto);
                ignorePressesBefore = xTaskGetTickCount();
            }
            break;
        }
        case pager::Type::Beacon: {
            if (pkt.len < pager::kBeaconPayloadLen) break;
            uint8_t flags = pkt.payload[pager::kTimePayloadLen];
            if (flags & pager::kBeaconHasTime) {
                uint32_t unix = pager::get32(pkt.payload);
                uint16_t ms = pager::get16(pkt.payload + 6);
                // A beacon only fine-tunes a running clock. With no clock, or a
                // larger disagreement, ask for TIME (window-checked) instead,
                // so a replayed or wrong beacon cannot set the time.
                int32_t step = clk.valid ? (int32_t)(unix - (clk.unixAtSync + msSinceSync() / 1000)) : 0;
                bool small = clk.valid && step > -kBeaconMaxStepS && step < kBeaconMaxStepS;
                if (!small && millis() - lastTimeRequestMs > kTimeRetryMinMs) nextTimeRequest = millis();
                if (small) {
                    clk.unixAtSync = unix;
                    clk.offsetMin = (int16_t)pager::get16(pkt.payload + 4);
                    clk.tickAtSync = radioIrqTick - (uint32_t)ms * configTICK_RATE_HZ / 1000;
                    clk.valid = true;
                    nextTimeRequest = millis() + kTimeResyncMs;
                    timeRetryMs = kTimeRetryMinMs;
                }
            }
            // Sensor values from our own base only: with two bases they would
            // otherwise alternate.
            if ((flags & pager::kBeaconHasEnv) && (!homeBase || pkt.src == homeBase)) takeEnv(pkt);
            break;
        }
        case pager::Type::Time: {
            if (pkt.len < pager::kTimePayloadLen) break;
            if (millis() - lastTimeRequestMs > kTimeAnswerWindowMs) break;
            if (!homeBase) homeBase = pkt.src;
            // The base stamps the time for the end of its transmission, with
            // milliseconds; back-date the sync point by those.
            uint16_t ms = pager::get16(pkt.payload + 6);
            clk.unixAtSync = pager::get32(pkt.payload);
            clk.offsetMin = (int16_t)pager::get16(pkt.payload + 4);
            clk.tickAtSync = radioIrqTick - (uint32_t)ms * configTICK_RATE_HZ / 1000;
            clk.valid = true;
            nextTimeRequest = millis() + kTimeResyncMs;
            timeRetryMs = kTimeRetryMinMs;
            if (pkt.len >= pager::kBeaconPayloadLen && (pkt.payload[pager::kTimePayloadLen] & pager::kBeaconHasEnv) &&
                pkt.src == homeBase) {
                takeEnv(pkt);
            }
            break;  // the loop redraws the header if the minute changed
        }
        default:
            break;
    }
    return armed;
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

void drawPowerOff(uint32_t mv) {
    StageScope stage(Stage::Draw);
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        text.setForegroundColor(GxEPD_BLACK);
        text.setBackgroundColor(GxEPD_WHITE);
        text.setFont(u8g2_font_10x20_t_cyrillic);
        text.setCursor(2, 24);
        text.print("Батарея разряжена");
        text.setFont(u8g2_font_6x13_t_cyrillic);
        char msg[200];
        snprintf(msg, sizeof(msg),
                 "Пейджер выключен и сообщения не принимает. Подключи кабель USB, и он включится сам.\n"
                 "Батарея %lu.%02lu В",
                 (unsigned long)(mv / 1000), (unsigned long)(mv % 1000 / 10));
        drawWrapped(msg, 2, 46, 13, display.width() - 4, 0, 6, true);
    } while (display.nextPage());
    display.hibernate();
}

// System OFF: the chip draws well under a microamp and RAM is lost. A USB
// cable (VBUS) or the reset button starts it again. The user button does not:
// the UF2 bootloader may take a button held at reset as a request for DFU.
[[noreturn]] void powerOff(uint32_t mv) {
    radio.clearDio1Action();
    radio.standby();  // SetSleep is taken only from standby, not mid RX duty cycle
    radio.sleep(false);
    detachInterrupt(digitalPinToInterrupt(PIN_BUTTON1));
    drawPowerOff(mv);
    digitalWrite(PIN_LED1, !LED_STATE_ON);
    // VBUS wakes the chip only on a rising edge, so a cable plugged in during
    // the notice refresh would leave it off.
    if (usbPower()) NVIC_SystemReset();
    NRF_POWER->SYSTEMOFF = 1;
    __DSB();
    while (true) {
    }
}

bool belowShutdown(uint32_t mv) { return mv && mv < kShutdownMv && !usbPower(); }
// After a crash only kShutdownMv applies: System OFF would wipe the record
// before anyone saw it.
bool belowBoot(uint32_t mv) {
    bool crashRestart =
        prevCause != Cause::None || (resetReason & (kCrashResetMask | POWER_RESETREAS_SREQ_Msk));
    return mv && mv < (crashRestart ? kShutdownMv : kBootMinMv) && !usbPower();
}

// Every kBatteryCheckMs, also while the header is not redrawn (low battery).
void checkBattery() {
    if (millis() - lastBatteryCheckMs < kBatteryCheckMs) return;
    lastBatteryCheckMs = millis();
    lastBatteryMv = batteryMillivolts();
    bool low = belowShutdown(lastBatteryMv);
    if (low && batteryWasLow) powerOff(lastBatteryMv);
    batteryWasLow = low;
}

// Leaves the radio in standby, like send(). Carries our name so bases can
// show it.
void requestTime() {
    send(pager::Type::TimeReq, pager::kBroadcast, 0, (const uint8_t*)cfg.name, strlen(cfg.name));
    lastTimeRequestMs = millis();
    // Back off while no base answers, so a base without WiFi does not cost
    // a transmission every 10 minutes.
    nextTimeRequest = millis() + timeRetryMs;
    timeRetryMs = min(timeRetryMs * 2, kTimeRetryMaxMs);
}

// Returns true if it transmitted, so the caller knows RX needs re-arming.
bool handleButton(uint8_t shorts, uint8_t holds) {
    StageScope stage(Stage::Button);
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
            sendAck(pager::Type::Read, m->from, m->seq, m->rssi, 0);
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

void blinkIfUnread() {
    if (!anyUnread() || millis() - lastBlinkMs < kBlinkEveryMs) return;
    lastBlinkMs = millis();
    digitalWrite(PIN_LED1, LED_STATE_ON);
    delay(kBlinkOnMs);
    digitalWrite(PIN_LED1, !LED_STATE_ON);
}

// Sleep until the earliest of: next clock step (kClockTickMin), return to
// the newest message, end of the diagnostics screen, next LED blink.
// Capped at kIdleWakeMs.

uint32_t sleepMs() {
    uint32_t ms = kIdleWakeMs;
    if (clk.valid) {
        const uint32_t stepMs = kClockTickMin * 60000UL;
        uint32_t localSec = clk.unixAtSync + clk.offsetMin * 60;
        uint32_t intoStep = (uint32_t)(((uint64_t)(localSec % (kClockTickMin * 60)) * 1000 + msSinceSync()) % stepMs);
        ms = min(ms, stepMs - intoStep + 20);
    }
    uint32_t now = millis();
    if (diagView) {
        uint32_t since = now - diagShownMs;
        ms = min(ms, since >= kDiagTimeoutMs ? 1 : kDiagTimeoutMs - since);
    }
    if (viewIdx != 0 || viewPage != 0) {
        uint32_t since = now - lastPressMs;
        ms = min(ms, since >= kHomeAfterMs ? 1 : kHomeAfterMs - since);
    }
    if (anyUnread()) {
        uint32_t since = now - lastBlinkMs;
        ms = min(ms, since >= kBlinkEveryMs ? 1 : kBlinkEveryMs - since);
    }
    return ms;
}

// Copies the previous run's record, if RAM kept it, and starts a new one.
void takeCrumbs() {
    prevValid = crumbs.magic == kCrumbsMagic && crumbs.check == crumbsCheck();
    uint32_t crashes = 0, bootFaults = 0;
    if (prevValid) {
        prevUptimeS = crumbs.uptimeS;
        prevBatteryMv = crumbs.batteryMv;
        prevStage = crumbs.stage;
        prevCause = crumbs.cause;
        prevPc = crumbs.pc;
        bool crashed = prevCause != Cause::None || (resetReason & kCrashResetMask);
        crashes = crumbs.crashes + (crashed ? 1 : 0);
        if (prevCause == Cause::Fault && prevUptimeS < 60) bootFaults = crumbs.bootFaults + 1;
    }
    editCrumbs([crashes, bootFaults] {
        crumbs.magic = kCrumbsMagic;
        crumbs.uptimeS = 0;
        crumbs.batteryMv = 0;
        crumbs.stage = Stage::Boot;
        crumbs.cause = Cause::None;
        crumbs.pc = 0;
        crumbs.crashes = crashes;
        crumbs.bootFaults = bootFaults;
    });
}

}  // namespace

// Both handlers get the stacked exception frame (r0-r3, r12, lr, pc, xpsr)
// from whichever stack the interrupted code used.
#define PASS_EXCEPTION_FRAME_TO(fn) \
    __asm volatile(                 \
        "tst lr, #4\n"              \
        "ite eq\n"                  \
        "mrseq r0, msp\n"           \
        "mrsne r0, psp\n"           \
        "b " #fn "\n")

// The watchdog raises TIMEOUT two 32 kHz cycles before the reset: enough to
// note the interrupted PC. Priority 0 runs above FreeRTOS critical sections,
// so only a hang with interrupts off or inside a fault handler leaves no PC.
extern "C" __attribute__((used)) void watchdogFired(const uint32_t* frame) {
    crumbs.cause = Cause::Watchdog;
    crumbs.pc = frame[6];
    crumbs.check = crumbsCheck();
}

extern "C" __attribute__((naked)) void WDT_IRQHandler() { PASS_EXCEPTION_FRAME_TO(watchdogFired); }

// Without this a fault spins in the startup's default handler until the
// watchdog, which cannot preempt it and so records nothing.
extern "C" __attribute__((used)) void faultFired(const uint32_t* frame) {
    crumbs.cause = Cause::Fault;
    crumbs.pc = frame[6];
    crumbs.check = crumbsCheck();
    NVIC_SystemReset();
}

extern "C" __attribute__((naked)) void HardFault_Handler() { PASS_EXCEPTION_FRAME_TO(faultFired); }

// Hardware watchdog: resets the pager if the loop stops (a hang, or the
// radio failing to start). Runs during sleep; costs about 1 uA.
// NOTE: a pin reset (double-tap into the UF2 bootloader) stops it; a soft
// reset into the bootloader would not, so do not add 1200-baud touch.
void startWatchdog() {
    constexpr uint32_t kWatchdogS = 180;
    NRF_WDT->CONFIG = (WDT_CONFIG_SLEEP_Run << WDT_CONFIG_SLEEP_Pos) | (WDT_CONFIG_HALT_Pause << WDT_CONFIG_HALT_Pos);
    NRF_WDT->CRV = kWatchdogS * 32768;
    NRF_WDT->RREN = WDT_RREN_RR0_Msk;
    NRF_WDT->INTENSET = WDT_INTENSET_TIMEOUT_Msk;
    NVIC_SetPriority(WDT_IRQn, 0);
    NVIC_EnableIRQ(WDT_IRQn);
    NRF_WDT->TASKS_START = 1;
    // After a soft reset the watchdog is still running with its old count and
    // ignores the writes above; give setup() a full period.
    NRF_WDT->RR[0] = WDT_RR_RR_Reload;
}

void setup() {
    Serial.begin(115200);
    resetReason = readResetReason();
    takeCrumbs();
    myId = NRF_FICR->DEVICEID[0] & 0xFFFF;
    if (myId == pager::kBroadcast) myId = 0xFFFE;
    randomSeed(hwRandom());

    wakeSem = xSemaphoreCreateBinary();
    startWatchdog();

    // A fault that recurs at every boot would restart the pager every few
    // seconds, each time with a full e-ink refresh. Slow such a loop down.
    if (crumbs.bootFaults >= 2) {
        uint32_t waitMin = crumbs.bootFaults - 1;
        if (waitMin > 10) waitMin = 10;
        while (waitMin--) {
            NRF_WDT->RR[0] = WDT_RR_RR_Reload;
            delay(60000);
        }
    }

    bool fsOk = loadConfig(cfg);
    bool provisioned = fsOk && applyProvisioning(cfg);
    cipher.setKey(cfg.keySet ? cfg.key : pager::kDefaultKey);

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

    // The radio comes up first so that powerOff() can put it to sleep: an
    // nRF reset leaves the SX1262 in whatever mode it was.
    SPI.begin();
    int16_t st = setupRadio();

    // Before the splash: its full refresh is the load a weak battery fails
    // under. Two readings, so one bad sample does not switch the pager off.
    uint32_t mv = batteryMillivolts();
    if (belowBoot(mv)) {
        delay(50);
        mv = batteryMillivolts();
        if (belowBoot(mv)) powerOff(mv);
    }
    lastBatteryMv = mv;

    drawSplash();
    uint32_t splashShown = millis();
    if (st != RADIOLIB_ERR_NONE) {
        // listen() keeps resetting the chip until it answers.
        char msg[128];  // Cyrillic takes two bytes a letter
        snprintf(msg, sizeof(msg), "При запуске радио не ответило (ошибка %d)", st);
        addLocalMessage(msg);
    }

    if (!fsOk) addLocalMessage("Ошибка flash: настройки не сохраняются");
    if (provisioned) {
        char msg[200];  // Cyrillic takes two bytes a letter
        snprintf(msg, sizeof(msg), "Настройки из прошивки применены: имя %s, %lu.%03lu МГц, %s, %d дБм",
                 cfg.name[0] ? cfg.name : "-", (unsigned long)(cfg.freqKHz / 1000),
                 (unsigned long)(cfg.freqKHz % 1000), pager::modeName(cfg.modem.mode), cfg.power);
        addLocalMessage(msg);
    }
    // Keep the boot screen up for a moment before the first real screen.
    while (millis() - splashShown < kSplashMs) delay(50);
    redraw(Refresh::Full);
    requestTime();
    listen();
}

void loop() {
    // Sleep until the radio, the button or a timer. FreeRTOS tickless idle
    // puts the nRF52 into System ON sleep while we wait here.
    // Fed on both sides of the sleep, so a slow pass (a dead radio's
    // timeouts) does not add to a full kIdleWakeMs sleep.
    NRF_WDT->RR[0] = WDT_RR_RR_Reload;
    setStage(Stage::Sleep);
    xSemaphoreTake(wakeSem, pdMS_TO_TICKS(sleepMs()));
    NRF_WDT->RR[0] = WDT_RR_RR_Reload;  // the loop runs at least every kIdleWakeMs
    editCrumbs([] {
        crumbs.stage = Stage::Loop;
        crumbs.uptimeS = millis() / 1000;
        crumbs.batteryMv = lastBatteryMv;
    });
    bool rearm = radioDown ? (int32_t)(millis() - radioRetryAt) >= 0 : millis() - lastListen >= kRxWatchdogMs;
    bool drawn = false;

    // Before the radio and any redraw, so a message is not ACKed and drawn
    // just ahead of switching off.
    checkBattery();

    // Radio first: a packet sitting in the FIFO would be overwritten by a TX.
    uint8_t shorts, holds, diags;
    if (radioIrq) {
        radioIrq = false;
        rearm = !handlePacket();
        // Presses that began while a new message was drawn are dropped in the
        // ISR (ignorePressesBefore); others, e.g. during a sensor packet, count.
    }
    takeButtonEvents(shorts, holds, diags);
    if (diags && !diagView) {
        diagView = true;
        diagShownMs = millis();
        redraw(Refresh::NoFull);
        drawn = true;
    } else if (diagView && (shorts || holds || diags || millis() - diagShownMs >= kDiagTimeoutMs)) {
        diagView = false;  // any press, or the timeout, goes back
        lastPressMs = millis();
        redraw(Refresh::NoFull);
        drawn = true;
    } else if (shorts || holds) {
        rearm |= handleButton(shorts, holds);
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
    } else if (!drawn && ((ticked && !lowBattery()) || usbPower() != drawnUsb || noLink() != drawnNoLink ||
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

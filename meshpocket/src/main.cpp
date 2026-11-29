// MeshPocket pager: listens in LoRa RX duty-cycle mode, shows the last
// message on the e-ink, ACKs delivery and sends "read" when the button is
// pressed.

#include <Adafruit_TinyUSB.h>
#include <Arduino.h>
#include <GxEPD2_BW.h>
#include <RadioLib.h>
#include <SPI.h>
#include <U8g2_for_Adafruit_GFX.h>

#include "pager_proto.h"

namespace {

SX1262 radio = new Module(LORA_CS, LORA_DIO1, LORA_RESET, LORA_BUSY, SPI,
                          SPISettings(2000000, MSBFIRST, SPI_MODE0));

GxEPD2_BW<GxEPD2_213_B74, GxEPD2_213_B74::HEIGHT> display(
    GxEPD2_213_B74(PIN_EINK_CS, PIN_EINK_DC, PIN_EINK_RES, PIN_EINK_BUSY));
U8G2_FOR_ADAFRUIT_GFX text;

constexpr uint8_t kRotation = 3;          // landscape; try 1 if upside down
constexpr int kFastRefreshesPerFull = 10;  // full refresh clears ghosting
constexpr uint32_t kButtonLockoutMs = 300;
// If the radio sees a preamble but the header fails, it can stay in RX with
// no IRQ. Re-arming on a timer bounds that.
constexpr uint32_t kRxWatchdogMs = 60000;

SemaphoreHandle_t wakeSem;
volatile bool radioIrq = false;
volatile bool buttonIrq = false;

uint16_t myId;

struct Message {
    bool valid = false;
    bool read = false;
    uint16_t from = 0;
    uint16_t seq = 0;
    int16_t rssi = 0;
    char text[pager::kMaxPayload + 1] = {};
} lastMsg;

int fastRefreshes = kFastRefreshesPerFull;  // force a full refresh first

void onRadioIrq() {
    radioIrq = true;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(wakeSem, &woken);
    portYIELD_FROM_ISR(woken);
}

void onButtonIrq() {
    buttonIrq = true;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(wakeSem, &woken);
    portYIELD_FROM_ISR(woken);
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
    int16_t st = radio.startReceiveDutyCycleAuto(pager::kPreambleSymbols, pager::kMinRxSymbols);
    if (st != RADIOLIB_ERR_NONE) Serial.printf("rx duty cycle failed: %d\n", st);
}

// Leaves the radio in standby; the caller re-arms RX with listen().
void send(pager::Type type, uint16_t dst, uint16_t seq) {
    pager::Packet pkt{};
    pkt.type = type;
    pkt.dst = dst;
    pkt.src = myId;
    pkt.seq = seq;
    pkt.len = 0;
    uint8_t buf[pager::kMaxPacket];
    size_t n = pager::encode(pkt, buf, sizeof(buf));
    radio.clearDio1Action();
    int16_t st = radio.transmit(buf, n);
    radio.setDio1Action(onRadioIrq);
    if (st != RADIOLIB_ERR_NONE) Serial.printf("tx failed: %d\n", st);
}

// Word wrap for UTF-8 text. Breaks on spaces and '\n'.
// NOTE: a single word wider than the screen is clipped, not split.
void drawWrapped(const char* s, int x, int y, int width, int lineHeight, int maxLines) {
    char line[pager::kMaxPayload + 1] = "";
    char cand[pager::kMaxPayload + 1];
    int lines = 0;

    auto flush = [&]() {
        if (lines < maxLines) {
            text.setCursor(x, y + lines * lineHeight);
            text.print(line);
        }
        lines++;
        line[0] = 0;
    };

    while (*s && lines < maxLines) {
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
}

void redraw() {
    bool full = fastRefreshes >= kFastRefreshesPerFull;
    if (full) {
        display.setFullWindow();
        fastRefreshes = 0;
    } else {
        display.setPartialWindow(0, 0, display.width(), display.height());
        fastRefreshes++;
    }

    uint32_t mv = batteryMillivolts();
    char header[64];
    snprintf(header, sizeof(header), "%04X  %lu.%02luV", myId, mv / 1000, (mv % 1000) / 10);

    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        text.setForegroundColor(GxEPD_BLACK);
        text.setBackgroundColor(GxEPD_WHITE);

        text.setFont(u8g2_font_6x13_t_cyrillic);
        text.setCursor(2, 11);
        text.print(header);
        if (lastMsg.valid) {
            char right[32];
            snprintf(right, sizeof(right), "%s %ddBm", lastMsg.read ? "прочит." : "НОВОЕ", lastMsg.rssi);
            text.setCursor(display.width() - text.getUTF8Width(right) - 2, 11);
            text.print(right);
        }
        display.drawFastHLine(0, 14, display.width(), GxEPD_BLACK);

        text.setFont(u8g2_font_10x20_t_cyrillic);
        if (lastMsg.valid) {
            drawWrapped(lastMsg.text, 2, 34, display.width() - 4, 20, 5);
        } else {
            text.setCursor(2, 34);
            text.print("Нет сообщений");
        }
    } while (display.nextPage());

    display.hibernate();  // panel draws ~0 between updates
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
    if (!pager::decode(buf, n, pkt) || !pager::isForMe(pkt, myId)) return;

    switch (pkt.type) {
        case pager::Type::Msg: {
            // A duplicate means our ACK was lost and the base resent: ACK again,
            // leave the screen alone. ACK goes before the redraw because a full
            // e-ink refresh takes a couple of seconds and the base is waiting.
            bool duplicate = lastMsg.valid && lastMsg.from == pkt.src && lastMsg.seq == pkt.seq;
            int16_t rssi = radio.getRSSI();
            if (pkt.dst == pager::kBroadcast) {
                // Every pager ACKs a broadcast; random slots keep the ACKs apart.
                delay(random(pager::kBroadcastAckSlots) * pager::kAckSlotMs);
            }
            send(pager::Type::Ack, pkt.src, pkt.seq);
            if (!duplicate) {
                lastMsg.valid = true;
                lastMsg.read = false;
                lastMsg.from = pkt.src;
                lastMsg.seq = pkt.seq;
                lastMsg.rssi = rssi;
                memcpy(lastMsg.text, pkt.payload, pkt.len + 1);
                redraw();
            }
            break;
        }
        case pager::Type::Time:
            // TODO: keep a clock from TIME packets (check len >= 4) and draw it in the header
            break;
        default:
            break;
    }
}

// Returns true if it transmitted, so the caller knows RX needs re-arming.
bool handleButton() {
    static uint32_t lastPress = 0;
    uint32_t now = millis();
    if (now - lastPress < kButtonLockoutMs) return false;  // contact bounce
    lastPress = now;

    if (!lastMsg.valid || lastMsg.read) return false;
    lastMsg.read = true;
    // NOTE: READ is sent once without confirmation; if it collides, the base
    // never shows "read".
    send(pager::Type::Read, lastMsg.from, lastMsg.seq);
    redraw();
    return true;
}

}  // namespace

void setup() {
    Serial.begin(115200);
    myId = NRF_FICR->DEVICEID[0] & 0xFFFF;
    if (myId == pager::kBroadcast) myId = 0xFFFE;
    randomSeed(NRF_FICR->DEVICEID[0] ^ NRF_FICR->DEVICEID[1]);

    wakeSem = xSemaphoreCreateBinary();

    pinMode(ADC_CTRL, OUTPUT);
    digitalWrite(ADC_CTRL, !ADC_CTRL_ENABLED);
    pinMode(PIN_BUTTON1, INPUT_PULLUP);
    // NOTE: attachInterrupt uses a GPIOTE IN channel, which may add tens of uA
    // in sleep. If the measured idle current is high, switch to PORT/SENSE.
    attachInterrupt(digitalPinToInterrupt(PIN_BUTTON1), onButtonIrq, FALLING);

    display.epd2.selectSPI(SPI1, SPISettings(4000000, MSBFIRST, SPI_MODE0));
    display.init(0, true, 10, false);
    display.setRotation(kRotation);
    text.begin(display);

    SPI.begin();
    int16_t st = radio.begin(pager::kFreqMHz, pager::kBandwidthKHz, pager::kSpreadingFactor,
                             pager::kCodingRate, pager::kSyncWord, pager::kTxPowerDbm,
                             pager::kPreambleSymbols, pager::kTcxoVoltage, false);
    if (st == RADIOLIB_ERR_NONE) st = radio.setDio2AsRfSwitch(true);
    if (st != RADIOLIB_ERR_NONE) {
        snprintf(lastMsg.text, sizeof(lastMsg.text), "Ошибка радио: %d", st);
        lastMsg.valid = true;
        lastMsg.read = true;
        redraw();
        while (true) delay(1000);
    }
    radio.setDio1Action(onRadioIrq);

    redraw();
    listen();
}

void loop() {
    // Sleep until the radio or the button fires. FreeRTOS tickless idle puts
    // the nRF52 into System ON sleep while we wait here.
    bool woke = xSemaphoreTake(wakeSem, pdMS_TO_TICKS(kRxWatchdogMs)) == pdTRUE;
    bool rearm = !woke;

    // Radio first: a packet sitting in the FIFO would be overwritten by a TX.
    if (radioIrq) {
        radioIrq = false;
        handlePacket();
        rearm = true;
        // A press latched while a new message was drawn would mark it read
        // before the user saw it.
        buttonIrq = false;
    }
    if (buttonIrq) {
        buttonIrq = false;
        rearm |= handleButton();
    }
    if (rearm) listen();
}

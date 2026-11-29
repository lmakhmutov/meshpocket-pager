// Over-the-air format and radio settings shared by the base and the pager.
// Both sides must use identical values here, otherwise packets are invisible.
#pragma once

#include <RadioLib.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pager {

// Radio. Any frequency the 868 MHz hardware covers (863-870 MHz), set in kHz
// and the same on bases and pagers. Which frequencies and powers are legal
// depends on the country; the firmware only enforces the hardware limits.
// Default: EU868 sub-band 869.4-869.65 MHz (10% duty cycle, up to 27 dBm).
constexpr float kBandwidthKHz = 125.0f;
constexpr uint32_t kFreqMinKHz = 863000 + 63;  // 125 kHz channel inside 863-870 MHz
constexpr uint32_t kFreqMaxKHz = 870000 - 63;
constexpr uint32_t kDefaultFreqKHz = 869525;
inline bool validFreq(uint32_t khz) { return khz >= kFreqMinKHz && khz <= kFreqMaxKHz; }
inline float freqMHz(uint32_t khz) { return khz / 1000.0f; }

// Per device, need not match. SX1262 hardware range.
constexpr int8_t kTxPowerMinDbm = -9;
constexpr int8_t kTxPowerMaxDbm = 22;
constexpr int8_t kDefaultTxPowerDbm = 14;
inline bool validPower(int dbm) { return dbm >= kTxPowerMinDbm && dbm <= kTxPowerMaxDbm; }

// Modem modes: higher SF reaches further (~2.5 dB per step) but each packet
// stays on air longer and the pager's receiver is awake a larger share of
// the time. Set the same on bases and pagers.
constexpr int kModeCount = 4;
constexpr int kDefaultMode = 1;
inline uint8_t modeSF(int mode) {
    static const uint8_t sf[kModeCount] = {7, 9, 11, 12};
    return sf[mode];
}
inline const char* modeName(int mode) {
    static const char* names[kModeCount] = {"быстрый", "средний", "дальний", "максимальный"};
    return names[mode];
}

constexpr uint8_t kCodingRate = 7;     // 4/7
constexpr uint8_t kSyncWord = 0x12;    // private network
constexpr float kTcxoVoltage = 1.8f;   // both boards power the TCXO from DIO3

// The pager listens in RX duty-cycle mode and wakes for kMinRxSymbols at a
// time. Every packet carries a preamble longer than the pager's sleep period
// so the pager always catches it. The preamble is fixed in time per mode; at
// SF11/12 it is longer so the awake share stays reasonable (8 symbols of
// 32 ms each would otherwise be a quarter of every second).
// Packets to the base (ACK, READ, TIMEREQ) use a short preamble instead: the
// base listens continuously, and a short preamble cuts the pager's TX time
// several times over.
constexpr uint8_t kMinRxSymbols = 8;
// 16 symbols: the base needs a few ms after its own TX to be listening again,
// and 12 symbols at SF7 last only 12 ms.
constexpr uint16_t kShortPreambleSymbols = 16;
inline uint16_t modePreambleSymbols(int mode) {
    static const uint16_t ms[kModeCount] = {1000, 1000, 1500, 2000};
    float symbolMs = (float)(1 << modeSF(mode)) / kBandwidthKHz;
    return (uint16_t)(ms[mode] / symbolMs) + kMinRxSymbols;
}

// Sets frequency, SF, preamble and TX power. The radio must be in standby.
inline int16_t configureRadio(SX1262& radio, uint32_t freqKHz, int mode, int powerDbm) {
    int16_t st = radio.setFrequency(freqMHz(freqKHz));
    if (st == RADIOLIB_ERR_NONE) st = radio.setSpreadingFactor(modeSF(mode));  // LDRO follows automatically
    if (st == RADIOLIB_ERR_NONE) st = radio.setPreambleLength(modePreambleSymbols(mode));
    if (st == RADIOLIB_ERR_NONE) st = radio.setOutputPower(powerDbm);
    // begin() limits PA current to 60 mA, which clips the output above
    // about 15 dBm. 140 mA covers the full 22 dBm.
    if (st == RADIOLIB_ERR_NONE) st = radio.setCurrentLimit(140);
    return st;
}

// "869.525" -> 869525. Up to three decimals; false on anything else.
inline bool parseFreqMHz(const char* s, uint32_t& khz) {
    uint32_t whole = 0, frac = 0;
    int digits = 0, fracDigits = 0;
    while (*s >= '0' && *s <= '9' && digits < 4) whole = whole * 10 + (*s++ - '0'), digits++;
    if (!digits) return false;
    if (*s == '.' || *s == ',') {
        s++;
        while (*s >= '0' && *s <= '9' && fracDigits < 3) frac = frac * 10 + (*s++ - '0'), fracDigits++;
    }
    if (*s) return false;
    while (fracDigits++ < 3) frac *= 10;
    khz = whole * 1000 + frac;
    return true;
}

constexpr uint16_t kBroadcast = 0xFFFF;

// Pagers ACK a broadcast in a random slot so their ACKs do not collide.
// A slot fits one ACK (see ackSlotMs()).
constexpr uint32_t kBroadcastAckSlots = 4;

enum class Type : uint8_t {
    Msg = 1,      // base -> pager, payload is UTF-8 text
    Ack = 2,      // pager -> base, "delivered", seq is the acked message; payload uint16 battery mV
    Read = 3,     // pager -> base, "read" (button pressed), seq is the message; payload as Ack
    Time = 4,     // base -> pager: uint32 unix UTC, int16 UTC offset (min), uint16 ms
    TimeReq = 5,  // pager -> broadcast, payload: uint16 battery mV, then the pager's name
    Env = 6,      // base -> broadcast, not ACKed: int16 temp (0.1 C), uint16 humidity
                  // (0.1 %, kNoHumidity if absent), uint16 pressure (0.1 hPa)
};

constexpr size_t kTimePayloadLen = 8;
constexpr size_t kBatteryLen = 2;
constexpr size_t kEnvPayloadLen = 6;
constexpr uint16_t kNoHumidity = 0xFFFF;
constexpr size_t kMaxName = 16;  // bytes of UTF-8

// Header layout: magic, version, type, dst(2), src(2), seq(2), nonce(4).
// Little endian. The header travels in clear (it carries the addressing);
// the payload is AES-128-CTR encrypted and a 4-byte AES-CMAC over header and
// ciphertext follows it.
constexpr uint8_t kMagic = 0xA7;
constexpr uint8_t kVersion = 2;
constexpr size_t kHeaderLen = 13;
constexpr size_t kMicLen = 4;
constexpr size_t kMaxPayload = 200;
constexpr size_t kMaxPacket = kHeaderLen + kMaxPayload + kMicLen;

// LoRa time on air (Semtech formula: explicit header, CRC on, coding rate
// 4/7, low data rate optimisation at SF11/12 with BW125) for a packet of
// len bytes and the given preamble.
inline uint32_t airtimeMs(int mode, size_t len, uint16_t preambleSymbols) {
    int sf = modeSF(mode);
    int de = sf >= 11 ? 1 : 0;
    float symbolMs = (float)(1 << sf) / kBandwidthKHz;
    int num = 8 * (int)len - 4 * sf + 28 + 16;
    int den = 4 * (sf - 2 * de);
    // (CR + 4) in the formula is the coding-rate denominator, 7 for 4/7.
    int payloadSymbols = 8 + (num > 0 ? (num + den - 1) / den * kCodingRate : 0);
    return (uint32_t)((preambleSymbols + 4.25f + payloadSymbols) * symbolMs) + 1;
}

// Airtime of an ACK (short preamble) plus a margin.
inline uint32_t ackSlotMs(int mode) {
    return airtimeMs(mode, kHeaderLen + kBatteryLen + kMicLen, kShortPreambleSymbols) + 150;
}

// Airtime of a TIME answer (long preamble) plus a margin: bases answering one
// TIMEREQ pick different slots of this length so they do not overlap.
inline uint32_t timeSlotMs(int mode) {
    return airtimeMs(mode, kHeaderLen + kTimePayloadLen + kMicLen, modePreambleSymbols(mode)) + 150;
}

constexpr size_t kKeyLen = 16;
// Used until a key is configured. Anyone with this firmware can read and
// forge packets under it.
constexpr uint8_t kDefaultKey[kKeyLen] = {'p', 'a', 'g', 'e', 'r', '-', 'd', 'e',
                                          'f', 'a', 'u', 'l', 't', '-', 'k', '!'};

struct Packet {
    Type type;
    uint16_t dst;
    uint16_t src;
    uint16_t seq;
    uint32_t nonce;  // random per packet; the caller fills it before seal()
    uint8_t len;
    uint8_t payload[kMaxPayload + 1];  // +1 so text payloads can be NUL-terminated
};

inline void put16(uint8_t* p, uint16_t v) {
    p[0] = v & 0xFF;
    p[1] = v >> 8;
}

inline uint16_t get16(const uint8_t* p) { return p[0] | (p[1] << 8); }

inline void put32(uint8_t* p, uint32_t v) {
    put16(p, v & 0xFFFF);
    put16(p + 2, v >> 16);
}

inline uint32_t get32(const uint8_t* p) { return get16(p) | ((uint32_t)get16(p + 2) << 16); }

// Settings baked into a pager UF2 by the base: one 4 KB flash page just
// below the Adafruit core's InternalFS (0xED000). The pager board's
// maximum_size stops the app at 0xEC000 so a build can never overlap it.
// Layout: magic, text length, CRC32 of the text, then CONFIG.TXT text.
constexpr uint32_t kProvisionAddr = 0xEC000;
constexpr uint32_t kProvisionPage = 4096;
constexpr uint32_t kProvisionMagic = 0x47464350;  // "PCFG"
constexpr size_t kProvisionHeader = 12;

inline uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFF;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320 & -(c & 1));
    }
    return ~c;
}

inline bool isForMe(const Packet& pkt, uint16_t myId) {
    return pkt.dst == myId || pkt.dst == kBroadcast;
}

// Parses exactly 32 hex digits.
inline bool parseKey(const char* hex, uint8_t out[kKeyLen]) {
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < kKeyLen; i++) {
        if (!hex[2 * i] || !hex[2 * i + 1]) return false;
        int hi = nib(hex[2 * i]), lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = hi << 4 | lo;
    }
    return hex[2 * kKeyLen] == 0;
}

inline void formatKey(const uint8_t key[kKeyLen], char out[2 * kKeyLen + 1]) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < kKeyLen; i++) {
        out[2 * i] = digits[key[i] >> 4];
        out[2 * i + 1] = digits[key[i] & 0xF];
    }
    out[2 * kKeyLen] = 0;
}

// Encrypts and authenticates packets with one network key. Separate keys
// for CTR and CMAC are derived from it.
class Cipher {
   public:
    void setKey(const uint8_t key[kKeyLen]) {
        RadioLibSoftwareAES128 master;
        uint8_t k[kKeyLen];
        memcpy(k, key, kKeyLen);
        master.init(k);
        uint8_t label[kKeyLen] = {};
        label[0] = 1;
        master.encryptECB(label, kKeyLen, encKey_);
        label[0] = 2;
        master.encryptECB(label, kKeyLen, macKey_);
        enc_.init(encKey_);
        mac_.init(macKey_);
    }

    // Returns the packet length in buf, or 0 if it does not fit.
    size_t seal(const Packet& pkt, uint8_t* buf, size_t cap) {
        if (pkt.len > kMaxPayload || cap < kHeaderLen + pkt.len + kMicLen) return 0;
        writeHeader(pkt, buf);
        crypt(buf, pkt.payload, buf + kHeaderLen, pkt.len);
        size_t n = kHeaderLen + pkt.len;
        uint8_t mic[16];
        mac_.generateCMAC(buf, n, mic);
        memcpy(buf + n, mic, kMicLen);
        return n + kMicLen;
    }

    // False for foreign traffic, a wrong key or a damaged packet.
    bool open(const uint8_t* buf, size_t n, Packet& pkt) {
        if (n < kHeaderLen + kMicLen || n > kMaxPacket) return false;
        if (buf[0] != kMagic || buf[1] != kVersion) return false;
        size_t body = n - kMicLen;
        uint8_t mic[16];
        mac_.generateCMAC(buf, body, mic);
        uint8_t diff = 0;
        for (size_t i = 0; i < kMicLen; i++) diff |= mic[i] ^ buf[body + i];
        if (diff) return false;

        pkt.type = static_cast<Type>(buf[2]);
        pkt.dst = get16(buf + 3);
        pkt.src = get16(buf + 5);
        pkt.seq = get16(buf + 7);
        pkt.nonce = get32(buf + 9);
        pkt.len = body - kHeaderLen;
        crypt(buf, buf + kHeaderLen, pkt.payload, pkt.len);
        pkt.payload[pkt.len] = 0;
        return true;
    }

   private:
    static void writeHeader(const Packet& pkt, uint8_t* buf) {
        buf[0] = kMagic;
        buf[1] = kVersion;
        buf[2] = static_cast<uint8_t>(pkt.type);
        put16(buf + 3, pkt.dst);
        put16(buf + 5, pkt.src);
        put16(buf + 7, pkt.seq);
        put32(buf + 9, pkt.nonce);
    }

    // CTR keystream block i: header bytes 2..12 (type, addresses, seq,
    // nonce), then the block counter.
    void crypt(const uint8_t* header, const uint8_t* in, uint8_t* out, size_t len) {
        uint8_t ctr[16] = {}, ks[16];
        memcpy(ctr, header + 2, kHeaderLen - 2);
        for (size_t off = 0, block = 0; off < len; off += 16, block++) {
            ctr[15] = block;
            enc_.encryptECB(ctr, 16, ks);
            for (size_t i = 0; i < 16 && off + i < len; i++) out[off + i] = in[off + i] ^ ks[i];
        }
    }

    RadioLibSoftwareAES128 enc_, mac_;
    uint8_t encKey_[kKeyLen], macKey_[kKeyLen];
};

}  // namespace pager

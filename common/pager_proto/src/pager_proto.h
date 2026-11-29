// Over-the-air format and radio settings shared by the base and the pager.
// Both sides must use identical values here, otherwise packets are invisible.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pager {

// Radio. 868.7-869.2 MHz is the Russian SRD band at 25 mW; 869.0 MHz with a
// 125 kHz channel stays inside it.
constexpr float kFreqMHz = 869.0f;
constexpr float kBandwidthKHz = 125.0f;
constexpr uint8_t kSpreadingFactor = 9;
constexpr uint8_t kCodingRate = 7;     // 4/7
constexpr uint8_t kSyncWord = 0x12;    // private network
constexpr int8_t kTxPowerDbm = 14;     // 25 mW
constexpr float kTcxoVoltage = 1.8f;   // both boards power the TCXO from DIO3

// The pager listens in RX duty-cycle mode and wakes for a few symbols at a
// time. Every packet carries a preamble longer than the pager's sleep period
// so the pager always catches it. 256 symbols at SF9/125 kHz is about 1 s.
// NOTE: ACKs from the pager also use the long preamble, which keeps one
// setting for everyone. A short preamble for pager->base would save airtime.
constexpr uint16_t kPreambleSymbols = 256;
constexpr uint8_t kMinRxSymbols = 8;

constexpr uint16_t kBroadcast = 0xFFFF;

// Pagers ACK a broadcast in a random slot so their ACKs do not collide.
// A slot fits one ACK with the long preamble.
constexpr uint32_t kAckSlotMs = 1300;
constexpr uint32_t kBroadcastAckSlots = 4;

enum class Type : uint8_t {
    Msg = 1,   // base -> pager, payload is UTF-8 text
    Ack = 2,   // pager -> base, "delivered", seq is the acked message
    Read = 3,  // pager -> base, "read" (button pressed), seq is the message
    Time = 4,  // base -> pager, payload is uint32 unix time, little endian
};

constexpr uint8_t kMagic = 0xA7;
constexpr uint8_t kVersion = 1;
constexpr size_t kHeaderLen = 9;
constexpr size_t kMaxPayload = 200;
constexpr size_t kMaxPacket = kHeaderLen + kMaxPayload;

struct Packet {
    Type type;
    uint16_t dst;
    uint16_t src;
    uint16_t seq;
    uint8_t len;
    uint8_t payload[kMaxPayload + 1];  // +1 so text payloads can be NUL-terminated
};

inline void put16(uint8_t* p, uint16_t v) {
    p[0] = v & 0xFF;
    p[1] = v >> 8;
}

inline uint16_t get16(const uint8_t* p) { return p[0] | (p[1] << 8); }

// Header layout: magic, version, type, dst(2), src(2), seq(2). Little endian.
inline size_t encode(const Packet& pkt, uint8_t* buf, size_t cap) {
    if (pkt.len > kMaxPayload || cap < kHeaderLen + pkt.len) return 0;
    buf[0] = kMagic;
    buf[1] = kVersion;
    buf[2] = static_cast<uint8_t>(pkt.type);
    put16(buf + 3, pkt.dst);
    put16(buf + 5, pkt.src);
    put16(buf + 7, pkt.seq);
    memcpy(buf + kHeaderLen, pkt.payload, pkt.len);
    return kHeaderLen + pkt.len;
}

inline bool decode(const uint8_t* buf, size_t n, Packet& pkt) {
    if (n < kHeaderLen || n > kMaxPacket) return false;
    if (buf[0] != kMagic || buf[1] != kVersion) return false;
    pkt.type = static_cast<Type>(buf[2]);
    pkt.dst = get16(buf + 3);
    pkt.src = get16(buf + 5);
    pkt.seq = get16(buf + 7);
    pkt.len = n - kHeaderLen;
    memcpy(pkt.payload, buf + kHeaderLen, pkt.len);
    pkt.payload[pkt.len] = 0;
    return true;
}

inline bool isForMe(const Packet& pkt, uint16_t myId) {
    return pkt.dst == myId || pkt.dst == kBroadcast;
}

}  // namespace pager

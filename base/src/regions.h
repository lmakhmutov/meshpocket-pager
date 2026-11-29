// Regional channel plans for the 863-870 MHz hardware. A region lists the
// channels (125 kHz, centre in kHz) a user may pick and the highest TX power
// for each. The firmware checks settings against them; the figures follow the
// usual short-range-device rules and are a guide, not legal advice.
#pragma once

#include <stdint.h>
#include <string.h>

namespace regions {

struct Channel {
    uint32_t khz;
    int8_t maxDbm;     // already capped at the SX1262's 22 dBm
    uint8_t dutyPct10; // duty-cycle limit in 0.1 %, 0 = none
};

struct Region {
    const char* id;
    const char* name;
    const Channel* channels;
    int count;  // 0: no plan, any frequency and power within the hardware
};

// EU868 (ETSI EN 300 220 / ERC 70-03 band h1.x).
constexpr Channel kEu868[] = {
    {863500, 14, 1},  {864000, 14, 1},  {864500, 14, 1},                                     // 863-865: 0.1 %
    {865500, 14, 10}, {866000, 14, 10}, {866500, 14, 10}, {867100, 14, 10}, {867300, 14, 10},  // 865-868: 1 %
    {867500, 14, 10}, {867700, 14, 10}, {867900, 14, 10},
    {868100, 14, 10}, {868300, 14, 10}, {868500, 14, 10},                                    // 868.0-868.6: 1 %
    {868800, 14, 1},  {868950, 14, 1},  {869100, 14, 1},                                     // 868.7-869.2: 0.1 %
    {869525, 22, 100},                                                                       // 869.4-869.65: 10 %, 27 dBm
    {869850, 14, 10},                                                                        // 869.7-870.0: 1 %
};

// Russia (GKRCh short-range devices): 864-865 and 868.7-869.2 MHz at 25 mW.
constexpr Channel kRu[] = {
    {864100, 14, 1}, {864300, 14, 1}, {864500, 14, 1}, {864700, 14, 1}, {864900, 14, 1},
    {868800, 14, 0}, {868950, 14, 0}, {869100, 14, 0},
};

// India: 865-867 MHz, 1 W allowed (hardware limit applies).
constexpr Channel kIn865[] = {
    {865100, 22, 0}, {865300, 22, 0}, {865500, 22, 0}, {865700, 22, 0}, {865900, 22, 0},
    {866100, 22, 0}, {866300, 22, 0}, {866500, 22, 0}, {866700, 22, 0}, {866900, 22, 0},
};

constexpr Region kRegions[] = {
    {"eu868", "Европа (EU868)", kEu868, sizeof(kEu868) / sizeof(kEu868[0])},
    {"ru", "Россия", kRu, sizeof(kRu) / sizeof(kRu[0])},
    {"in865", "Индия (IN865)", kIn865, sizeof(kIn865) / sizeof(kIn865[0])},
    {"custom", "Без ограничений (863-870 МГц)", nullptr, 0},
};
constexpr int kRegionCount = sizeof(kRegions) / sizeof(kRegions[0]);
constexpr const char* kDefaultRegion = "eu868";

inline const Region* find(const char* id) {
    for (const Region& r : kRegions) {
        if (strcmp(r.id, id) == 0) return &r;
    }
    return nullptr;
}

// The region's entry for this frequency, or null if it is not one of its
// channels. A custom region has no entries.
inline const Channel* channel(const Region& r, uint32_t khz) {
    for (int i = 0; i < r.count; i++) {
        if (r.channels[i].khz == khz) return &r.channels[i];
    }
    return nullptr;
}

}  // namespace regions

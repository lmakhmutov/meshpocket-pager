// Pager settings: name, frequency, mode, TX power, network key. Stored in internal flash as
// the same text the user edits in CONFIG.TXT.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "pager_proto.h"

struct Config {
    char name[pager::kMaxName + 1] = "";
    uint32_t freqKHz = pager::kDefaultFreqKHz;
    int mode = pager::kDefaultMode;
    int power = pager::kDefaultTxPowerDbm;
    bool keySet = false;  // false: pager::kDefaultKey is in use
    uint8_t key[pager::kKeyLen] = {};
};

// Parses key=value lines; '#' starts a comment. Fields the text leaves out
// keep the values already in out. A text with none of the fields is an
// error (an empty or half-written file must not reset the settings). On
// failure writes a short reason (Russian, for the e-ink) to err and leaves
// out untouched.
bool parseConfig(const char* text, size_t len, Config& out, char* err, size_t errLen);

// Text of CONFIG.TXT with comments, CRLF line ends.
size_t formatConfig(const Config& cfg, char* buf, size_t cap);

// Both return false if the flash file system fails.
bool loadConfig(Config& cfg);
bool saveConfig(const Config& cfg);

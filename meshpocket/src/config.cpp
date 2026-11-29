#include "config.h"

#include <Arduino.h>
#include <InternalFileSystem.h>

using namespace Adafruit_LittleFS_Namespace;

namespace {
constexpr const char* kPath = "/config.txt";
constexpr size_t kMaxText = 2048;

// The base overwrites this slot in a released UF2 (see pager_proto.h). The rest
// stays zero, which reads as "no settings".
__attribute__((used, aligned(256))) const char kSettingsSlot[pager::kProvisionPage] = "PAGER-SETTINGS?";
static_assert(sizeof(pager::kProvisionMarker) == 16, "marker is one 16-byte string");
}  // namespace

bool loadConfig(Config& cfg) {
    if (!InternalFS.begin()) return false;
    File f = InternalFS.open(kPath, FILE_O_READ);
    if (!f) return true;  // first boot: defaults
    static char buf[kMaxText];
    size_t n = f.read(buf, sizeof(buf));
    f.close();
    char err[48];
    parseConfig(buf, n, cfg, err, sizeof(err));  // a bad file keeps the defaults
    return true;
}

bool applyProvisioning(Config& cfg) {
    const uint8_t* page = (const uint8_t*)kSettingsSlot;
    // The compiler knows the slot's build-time contents; make it read flash.
    asm volatile("" : "+r"(page));
    uint32_t magic, len, crc;
    memcpy(&magic, page, 4);
    memcpy(&len, page + 4, 4);
    memcpy(&crc, page + 8, 4);
    if (magic != pager::kProvisionMagic || len == 0 || len > pager::kProvisionPage - pager::kProvisionHeader) return false;
    const char* text = (const char*)page + pager::kProvisionHeader;
    if (pager::crc32((const uint8_t*)text, len) != crc) return false;

    // Applied once per flashing, so later CONFIG.TXT edits win until the
    // next UF2 with new settings.
    static constexpr const char* kCrcPath = "/provision.crc";
    uint32_t applied = 0;
    File f = InternalFS.open(kCrcPath, FILE_O_READ);
    if (f) {
        f.read((uint8_t*)&applied, 4);
        f.close();
    }
    if (applied == crc) return false;

    char err[64];
    if (!parseConfig(text, len, cfg, err, sizeof(err)) || !saveConfig(cfg)) return false;
    // Marked applied only once saved, so a failed save is retried next boot.
    InternalFS.remove(kCrcPath);
    f = InternalFS.open(kCrcPath, FILE_O_WRITE);
    if (f) {
        f.write((const uint8_t*)&crc, 4);
        f.close();
    }
    return true;
}

// Written to a temp file and renamed, so a reset mid-write keeps the old one.
bool saveConfig(const Config& cfg) {
    static constexpr const char* kTmp = "/config.tmp";
    static char buf[kMaxText];
    size_t n = formatConfig(cfg, buf, sizeof(buf));
    InternalFS.remove(kTmp);  // FILE_O_WRITE appends to an existing file
    File f = InternalFS.open(kTmp, FILE_O_WRITE);
    if (!f) return false;
    bool ok = f.write((const uint8_t*)buf, n) == n;
    f.close();
    if (!ok) return false;
    return InternalFS.rename(kTmp, kPath);  // littlefs rename replaces the target
}

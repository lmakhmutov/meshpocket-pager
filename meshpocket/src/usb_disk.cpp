#include "usb_disk.h"

#include <Adafruit_TinyUSB.h>
#include <Arduino.h>

namespace {

// 128 KB: boot sector, one FAT, 4 root-directory sectors (64 entries), data.
// Room for the temp files and metadata (.fseventsd, .Spotlight-V100,
// ._CONFIG.TXT) that editors and macOS write on mount.
constexpr uint32_t kSectorSize = 512;
constexpr uint32_t kSectors = 256;
constexpr uint32_t kFatSector = 1;
constexpr uint32_t kRootSector = 2;
constexpr uint32_t kRootSectors = 4;
constexpr uint32_t kRootEntries = kRootSectors * kSectorSize / 32;
constexpr uint32_t kDataSector = kRootSector + kRootSectors;  // cluster 2
constexpr uint32_t kClusters = kSectors - kDataSector;

uint8_t disk[kSectors * kSectorSize];
Adafruit_USBD_MSC msc;
void (*eventHook)() = nullptr;
// Written by the USB task, read by the loop. writeCount detects host writes
// that race with a read of the image.
volatile uint32_t writeCount = 0;
volatile uint32_t lastWriteMs = 0;
volatile bool ejected = false;
uint32_t handledCount = 0;  // writeCount at the last handled read
uint32_t readCount = 0;     // writeCount the last good read saw

void fatSet(uint32_t n, uint16_t v) {
    uint8_t* fat = disk + kFatSector * kSectorSize;
    uint32_t off = n * 3 / 2;
    if (n & 1) {
        fat[off] = (fat[off] & 0x0F) | ((v << 4) & 0xF0);
        fat[off + 1] = v >> 4;
    } else {
        fat[off] = v & 0xFF;
        fat[off + 1] = (fat[off + 1] & 0xF0) | ((v >> 8) & 0x0F);
    }
}

uint16_t fatGet(uint32_t n) {
    const uint8_t* fat = disk + kFatSector * kSectorSize;
    uint32_t off = n * 3 / 2;
    uint16_t v = fat[off] | (fat[off + 1] << 8);
    return (n & 1) ? v >> 4 : v & 0xFFF;
}

void put16(uint8_t* p, uint16_t v) {
    p[0] = v;
    p[1] = v >> 8;
}

void put32(uint8_t* p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

void buildImage(const char* text, size_t len) {
    memset(disk, 0, sizeof(disk));

    uint8_t* b = disk;
    memcpy(b, "\xEB\x3C\x90" "MSDOS5.0", 11);
    put16(b + 11, kSectorSize);
    b[13] = 1;  // sectors per cluster
    put16(b + 14, 1);  // reserved sectors (the boot sector)
    b[16] = 1;  // number of FATs
    put16(b + 17, kRootEntries);
    put16(b + 19, kSectors);
    b[21] = 0xF8;  // fixed disk
    put16(b + 22, 1);  // sectors per FAT
    put16(b + 24, 1);  // sectors per track
    put16(b + 26, 1);  // heads
    b[36] = 0x80;  // drive number
    b[38] = 0x29;  // extended boot signature
    put32(b + 39, 0x50414745);  // volume serial
    memcpy(b + 43, "PAGER      ", 11);
    memcpy(b + 54, "FAT12   ", 8);
    b[510] = 0x55;
    b[511] = 0xAA;

    fatSet(0, 0xFF8);
    fatSet(1, 0xFFF);

    uint8_t* root = disk + kRootSector * kSectorSize;
    memcpy(root, "PAGER      ", 11);
    root[11] = 0x08;  // volume label

    uint8_t* e = root + 32;
    memcpy(e, "CONFIG  TXT", 11);
    e[11] = 0x20;  // archive
    put16(e + 24, (46 << 9) | (11 << 5) | 29);  // 2026-11-29; the RTC knows no date
    put16(e + 18, (46 << 9) | (11 << 5) | 29);
    put32(e + 28, len);

    uint32_t clusters = (len + kSectorSize - 1) / kSectorSize;
    if (clusters > kClusters) clusters = kClusters;
    put16(e + 26, clusters ? 2 : 0);
    for (uint32_t i = 0; i < clusters; i++) fatSet(2 + i, i + 1 < clusters ? 3 + i : 0xFFF);
    memcpy(disk + kDataSector * kSectorSize, text, min(len, (size_t)(kClusters * kSectorSize)));
}

int32_t onRead(uint32_t lba, void* buf, uint32_t size) {
    if ((uint64_t)lba * kSectorSize + size > sizeof(disk)) return -1;
    memcpy(buf, disk + lba * kSectorSize, size);
    return size;
}

int32_t onWriteBlocks(uint32_t lba, uint8_t* buf, uint32_t size) {
    if ((uint64_t)lba * kSectorSize + size > sizeof(disk)) return -1;
    memcpy(disk + lba * kSectorSize, buf, size);
    lastWriteMs = millis();
    ejected = false;  // a write after an eject starts a new editing session
    writeCount++;
    if (eventHook) eventHook();
    return size;
}

void onFlush() {}

// "Eject" in the file manager sends START STOP UNIT with load_eject; by then
// the host has flushed everything. An eject with nothing written is ignored,
// so it cannot carry over into the next session.
bool onStartStop(uint8_t, bool start, bool loadEject) {
    if (loadEject && !start && writeCount != handledCount) {
        ejected = true;
        if (eventHook) eventHook();
    }
    return true;
}

}  // namespace

void usbDiskBegin(const char* text, size_t len, void (*onEvent)()) {
    eventHook = onEvent;
    buildImage(text, len);
    msc.setID("Heltec", "Pager config", "1.0");
    msc.setReadWriteCallback(onRead, onWriteBlocks, onFlush);
    msc.setStartStopCallback(onStartStop);
    msc.setCapacity(kSectors, kSectorSize);
    msc.setUnitReady(true);
    msc.begin();
    // USB may have enumerated before setup() added the drive; reconnect so
    // the host sees it. Harmless when no host is attached.
    TinyUSBDevice.detach();
    delay(10);
    TinyUSBDevice.attach();
}

bool usbDiskPending() { return writeCount != handledCount; }

bool usbDiskReady(uint32_t quietMs) {
    if (!usbDiskPending()) return false;
    if (ejected) return true;
    return millis() - lastWriteMs >= quietMs;
}

void usbDiskDone() {
    handledCount = readCount;
    ejected = false;
}

DiskRead usbDiskReadConfig(char* out, size_t cap, size_t& len, size_t& size) {
    uint32_t before = writeCount;
    const uint8_t* root = disk + kRootSector * kSectorSize;
    for (uint32_t i = 0; i < kRootEntries; i++) {
        const uint8_t* e = root + i * 32;
        if (e[0] == 0x00) break;  // end of directory
        if (e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x18)) continue;  // deleted, LFN, label, dir
        if (memcmp(e, "CONFIG  TXT", 11) != 0) continue;

        size = e[28] | (e[29] << 8) | (e[30] << 16) | ((uint32_t)e[31] << 24);
        uint16_t cl = e[26] | (e[27] << 8);
        len = 0;
        while (len < size && len < cap && cl >= 2 && cl < 2 + kClusters) {
            size_t chunk = min((size_t)kSectorSize, min((size_t)(size - len), cap - len));
            memcpy(out + len, disk + (kDataSector + cl - 2) * kSectorSize, chunk);
            len += chunk;
            cl = fatGet(cl);
        }
        if (writeCount != before) return DiskRead::Busy;
        readCount = before;
        return DiskRead::Ok;
    }
    if (writeCount != before) return DiskRead::Busy;
    readCount = before;
    return DiskRead::Missing;
}

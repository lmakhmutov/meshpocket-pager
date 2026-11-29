// USB mass-storage drive "PAGER" holding CONFIG.TXT, backed by a FAT12
// image in RAM. It only exists while a USB host is connected.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Builds the image with CONFIG.TXT = text and attaches the drive. Call once
// from setup(). onEvent runs in the USB task after host writes and on eject.
void usbDiskBegin(const char* text, size_t len, void (*onEvent)());

// True while host writes are waiting to be looked at.
bool usbDiskPending();

// True when pending writes should be read now: the host ejected the drive,
// or (fallback, for hosts that never eject) it has been quiet for quietMs.
bool usbDiskReady(uint32_t quietMs);

enum class DiskRead {
    Ok,       // copied
    Missing,  // no CONFIG.TXT in the root directory
    Busy,     // the host wrote during the copy; the writes stay pending
};

// Copies CONFIG.TXT out of the image, following the FAT so a file the editor
// re-created elsewhere is found too. size is the file size from the
// directory (may exceed cap).
DiskRead usbDiskReadConfig(char* out, size_t cap, size_t& len, size_t& size);

// Marks the writes seen by the last successful usbDiskReadConfig() handled.
void usbDiskDone();

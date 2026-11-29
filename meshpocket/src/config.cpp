#include "config.h"

#include <Arduino.h>
#include <InternalFileSystem.h>

using namespace Adafruit_LittleFS_Namespace;

namespace {

constexpr const char* kPath = "/config.txt";
constexpr size_t kMaxText = 2048;

// Trims spaces, tabs and a trailing CR in place.
char* trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
    return s;
}

}  // namespace

bool parseConfig(const char* text, size_t len, Config& out, char* err, size_t errLen) {
    static char buf[kMaxText + 1];  // static: the loop task stack is small
    if (len > kMaxText) {
        snprintf(err, errLen, "файл больше %u байт", (unsigned)kMaxText);
        return false;
    }
    memcpy(buf, text, len);
    buf[len] = 0;

    Config cfg = out;
    int lineNo = 0;
    int fields = 0;
    // Skip a UTF-8 BOM that some editors add.
    char* next = (len >= 3 && memcmp(buf, "\xEF\xBB\xBF", 3) == 0) ? buf + 3 : buf;
    while (next) {
        char* line = next;
        char* nl = strchr(line, '\n');
        next = nl ? nl + 1 : nullptr;
        if (nl) *nl = 0;
        lineNo++;
        char* hash = strchr(line, '#');
        if (hash) *hash = 0;
        char* s = trim(line);
        if (!*s) continue;

        char* eq = strchr(s, '=');
        if (!eq) {
            snprintf(err, errLen, "строка %d: нет '='", lineNo);
            return false;
        }
        *eq = 0;
        char* key = trim(s);
        char* val = trim(eq + 1);

        fields++;
        if (strcmp(key, "name") == 0) {
            if (strlen(val) > pager::kMaxName) {
                snprintf(err, errLen, "имя длиннее %u байт", (unsigned)pager::kMaxName);
                return false;
            }
            strcpy(cfg.name, val);
        } else if (strcmp(key, "freq") == 0) {
            uint32_t khz;
            if (!pager::parseFreqMHz(val, khz) || !pager::validFreq(khz)) {
                snprintf(err, errLen, "freq: МГц от %.3f до %.3f", pager::freqMHz(pager::kFreqMinKHz),
                         pager::freqMHz(pager::kFreqMaxKHz));
                return false;
            }
            cfg.freqKHz = khz;
        } else if (strcmp(key, "power") == 0) {
            char* end;
            long p = strtol(val, &end, 10);
            if (!*val || *end || !pager::validPower(p)) {
                snprintf(err, errLen, "power: дБм от %d до %d", pager::kTxPowerMinDbm, pager::kTxPowerMaxDbm);
                return false;
            }
            cfg.power = p;
        } else if (strcmp(key, "mode") == 0) {
            char* end;
            long m = strtol(val, &end, 10);
            if (!*val || *end || m < 0 || m >= pager::kModeCount) {
                snprintf(err, errLen, "mode: 0..%d", pager::kModeCount - 1);
                return false;
            }
            cfg.modem.mode = m;
        } else if (strcmp(key, "cr") == 0) {
            char* end;
            long cr = strtol(val, &end, 10);
            if (!*val || *end || !pager::validCr(cr)) {
                snprintf(err, errLen, "cr: %d..%d", pager::kCrMin, pager::kCrMax);
                return false;
            }
            cfg.modem.cr = cr;
        } else if (strcmp(key, "wake") == 0) {
            char* end;
            long w = strtol(val, &end, 10);
            if (!*val || *end || !pager::validWake(w)) {
                snprintf(err, errLen, "wake: 0, 1000, 2000 или 4000");
                return false;
            }
            cfg.modem.wakeMs = w;
        } else if (strcmp(key, "key") == 0) {
            if (!*val) {
                cfg.keySet = false;
            } else if (pager::parseKey(val, cfg.key)) {
                cfg.keySet = true;
            } else {
                snprintf(err, errLen, "key: нужно 32 hex-символа");
                return false;
            }
        } else {
            snprintf(err, errLen, "строка %d: неизвестно '%.12s'", lineNo, key);
            return false;
        }
    }
    if (!fields) {
        snprintf(err, errLen, "в файле нет настроек");
        return false;
    }
    out = cfg;
    return true;
}

size_t formatConfig(const Config& cfg, char* buf, size_t cap) {
    char key[2 * pager::kKeyLen + 1] = "";
    if (cfg.keySet) pager::formatKey(cfg.key, key);
    int n = snprintf(buf, cap,
                     "# Настройки пейджера. Сохрани файл и извлеки диск, пейджер применит их сам.\r\n"
                     "#\r\n"
                     "# name: имя на экране и на базе, до %u байт (кириллица занимает 2 байта)\r\n"
                     "name=%s\r\n"
                     "#\r\n"
                     "# freq: частота в МГц (%.3f..%.3f), должна совпадать с базой\r\n"
                     "freq=%lu.%03lu\r\n"
                     "#\r\n"
                     "# power: мощность передачи в дБм (%d..%d), у каждого устройства своя.\r\n"
                     "#   Какая мощность разрешена, зависит от страны и частоты.\r\n"
                     "power=%d\r\n"
                     "#\r\n"
                     "# mode: режим передачи, должен совпадать с базой\r\n"
                     "#   0 = быстрый (SF7), 1 = средний (SF9), 2 = дальний (SF11),\r\n"
                     "#   3 = максимальный (SF12, дальше всего, но приём тратит в ~4 раза больше)\r\n"
                     "mode=%d\r\n"
                     "# cr: кодирование 4/5..4/8 (5..8), wake: интервал пробуждения, мс (0 = авто)\r\n"
                     "cr=%d\r\n"
                     "wake=%d\r\n"
                     "#\r\n"
                     "# key: 32 hex-символа, тот же, что на базе.\r\n"
                     "# Пусто: общий ключ по умолчанию, сообщения может прочитать кто угодно.\r\n"
                     "key=%s\r\n",
                     (unsigned)pager::kMaxName, cfg.name, pager::freqMHz(pager::kFreqMinKHz),
                     pager::freqMHz(pager::kFreqMaxKHz), (unsigned long)(cfg.freqKHz / 1000),
                     (unsigned long)(cfg.freqKHz % 1000), pager::kTxPowerMinDbm, pager::kTxPowerMaxDbm, cfg.power,
                     cfg.modem.mode, cfg.modem.cr, cfg.modem.wakeMs, key);
    return n < 0 ? 0 : min((size_t)n, cap - 1);
}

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
    const uint8_t* page = (const uint8_t*)pager::kProvisionAddr;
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

#include <string.h>
#include <unity.h>

#include "pager_proto.h"
#include "regions.h"
#include "config.h"

// The settings parser is one plain C++ file; build it into the test.
#include "../../../meshpocket/src/config_text.cpp"

using namespace pager;

void setUp() {}
void tearDown() {}

static void test_crc32_check_value() {
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, crc32((const uint8_t*)"123456789", 9));
}

static void test_parse_freq() {
    uint32_t khz = 0;
    TEST_ASSERT_TRUE(parseFreqMHz("869.525", khz));
    TEST_ASSERT_EQUAL_UINT32(869525, khz);
    TEST_ASSERT_TRUE(parseFreqMHz("869,5", khz));
    TEST_ASSERT_EQUAL_UINT32(869500, khz);
    TEST_ASSERT_TRUE(parseFreqMHz("868", khz));
    TEST_ASSERT_EQUAL_UINT32(868000, khz);
    TEST_ASSERT_FALSE(parseFreqMHz("869.5251", khz));
    TEST_ASSERT_FALSE(parseFreqMHz("abc", khz));
    TEST_ASSERT_FALSE(parseFreqMHz("", khz));
    TEST_ASSERT_TRUE(validFreq(869525));
    TEST_ASSERT_FALSE(validFreq(870000));
}

static void test_key_roundtrip() {
    uint8_t key[kKeyLen], back[kKeyLen];
    for (size_t i = 0; i < kKeyLen; i++) key[i] = i * 17;
    char hex[2 * kKeyLen + 1];
    formatKey(key, hex);
    TEST_ASSERT_TRUE(parseKey(hex, back));
    TEST_ASSERT_EQUAL_MEMORY(key, back, kKeyLen);
    TEST_ASSERT_FALSE(parseKey("00112233", back));
    TEST_ASSERT_FALSE(parseKey("zz112233445566778899aabbccddeeff", back));
}

static void roundtrip(const char* text, size_t expectEncoded) {
    uint8_t enc[512];
    char dec[1024];
    size_t used = 0;
    size_t n = encodeText(text, enc, sizeof(enc), &used);
    TEST_ASSERT_EQUAL_UINT32(expectEncoded, n);
    TEST_ASSERT_EQUAL_UINT32(strlen(text), used);
    decodeText(enc, n, dec, sizeof(dec));
    TEST_ASSERT_EQUAL_STRING(text, dec);
}

static void test_codec_ascii_and_russian() {
    roundtrip("Hello", 5);
    roundtrip("Привет, мир!", 12);
    roundtrip("Ёлка ёж", 7);
    uint8_t enc[8];
    TEST_ASSERT_EQUAL_UINT32(2, encodeText("Ёё", enc, sizeof(enc)));
    TEST_ASSERT_EQUAL_HEX8(0xA8, enc[0]);
    TEST_ASSERT_EQUAL_HEX8(0xB8, enc[1]);
}

static void test_codec_typography_one_byte() {
    roundtrip("«тест» — №5… 20°C – “да” ‘нет’ • €", 34);
}

static void test_codec_escapes() {
    roundtrip("ok 👍", 3 + 5);  // emoji: escape byte + 4 UTF-8 bytes
    roundtrip("Ω", 3);         // Greek: escape + 2 bytes
}

static void test_codec_truncation_keeps_characters_whole() {
    uint8_t enc[3];
    size_t used = 0;
    size_t n = encodeText("Привет", enc, sizeof(enc), &used);
    TEST_ASSERT_EQUAL_UINT32(3, n);
    TEST_ASSERT_EQUAL_UINT32(6, used);  // three Cyrillic letters, 2 UTF-8 bytes each
    char dec[5];                        // room for two letters and the NUL
    decodeText(enc, n, dec, sizeof(dec));
    TEST_ASSERT_EQUAL_STRING("Пр", dec);
    // An escape as the last byte decodes to nothing.
    uint8_t lone[2] = {'a', kTextEscape};
    char out[8];
    decodeText(lone, 2, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("a", out);
}

static void test_airtime() {
    Modem m;
    m.mode = 1;  // SF9
    m.cr = 5;
    TEST_ASSERT_EQUAL_UINT16(252, preambleSymbols(m));  // 1 s of 4.096 ms symbols + 8
    // 17-byte ACK with a 16-symbol preamble: (16 + 4.25 + 28) * 4.096 ms.
    TEST_ASSERT_EQUAL_UINT32(198, airtimeMs(m, 17, 16));
    Modem slow;
    slow.mode = 3;  // SF12, low data rate optimisation
    slow.cr = 7;
    TEST_ASSERT_UINT32_WITHIN(2, 12755, airtimeMs(slow, 217, 69));
}

static void test_parse_config_fields_and_errors() {
    Config c;
    char err[64];
    const char* text =
        "# comment\r\n"
        "name=Маша\r\n"
        "\r\n"
        "freq=868.100\r\n"
        "power=10\r\n"
        "mode=2\r\n"
        "cr=6\r\n"
        "wake=2000\r\n"
        "key=00112233445566778899aabbccddeeff\r\n";
    TEST_ASSERT_TRUE(parseConfig(text, strlen(text), c, err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("Маша", c.name);
    TEST_ASSERT_EQUAL_UINT32(868100, c.freqKHz);
    TEST_ASSERT_EQUAL_INT(10, c.power);
    TEST_ASSERT_EQUAL_INT(2, c.modem.mode);
    TEST_ASSERT_EQUAL_INT(6, c.modem.cr);
    TEST_ASSERT_EQUAL_INT(2000, c.modem.wakeMs);
    TEST_ASSERT_TRUE(c.keySet);

    // Missing fields keep their values; an empty file is refused.
    Config keep = c;
    TEST_ASSERT_TRUE(parseConfig("power=5\n", 8, keep, err, sizeof(err)));
    TEST_ASSERT_EQUAL_INT(5, keep.power);
    TEST_ASSERT_EQUAL_UINT32(868100, keep.freqKHz);
    TEST_ASSERT_FALSE(parseConfig("", 0, keep, err, sizeof(err)));
    TEST_ASSERT_FALSE(parseConfig("cr=9\n", 5, keep, err, sizeof(err)));
    TEST_ASSERT_FALSE(parseConfig("wake=1500\n", 10, keep, err, sizeof(err)));
    TEST_ASSERT_FALSE(parseConfig("name=АБВГДЕЁЖЗИЙ\n", strlen("name=АБВГДЕЁЖЗИЙ\n"), keep, err, sizeof(err)));
    // Line numbers count blank lines.
    TEST_ASSERT_FALSE(parseConfig("\n\nbogus\n", 9, keep, err, sizeof(err)));
    TEST_ASSERT_NOT_NULL(strstr(err, "3"));
}

static void test_format_parse_roundtrip() {
    Config c, back;
    strcpy(c.name, "Kitchen");
    c.freqKHz = 869525;
    c.power = 12;
    c.modem.mode = 3;
    c.modem.cr = 8;
    c.modem.wakeMs = 4000;
    c.keySet = true;
    for (size_t i = 0; i < kKeyLen; i++) c.key[i] = 0xA0 + i;
    char buf[2048], err[64];
    size_t n = formatConfig(c, buf, sizeof(buf));
    TEST_ASSERT_TRUE(parseConfig(buf, n, back, err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING(c.name, back.name);
    TEST_ASSERT_EQUAL_UINT32(c.freqKHz, back.freqKHz);
    TEST_ASSERT_EQUAL_INT(c.power, back.power);
    TEST_ASSERT_EQUAL_INT(c.modem.mode, back.modem.mode);
    TEST_ASSERT_EQUAL_INT(c.modem.cr, back.modem.cr);
    TEST_ASSERT_EQUAL_INT(c.modem.wakeMs, back.modem.wakeMs);
    TEST_ASSERT_EQUAL_MEMORY(c.key, back.key, kKeyLen);
}

static void test_regions_fit_hardware() {
    for (const regions::Region& r : regions::kRegions) {
        for (int i = 0; i < r.count; i++) {
            TEST_ASSERT_TRUE_MESSAGE(validFreq(r.channels[i].khz), r.id);
            TEST_ASSERT_TRUE_MESSAGE(r.channels[i].maxDbm <= kTxPowerMaxDbm, r.id);
        }
    }
    const regions::Region* eu = regions::find(regions::kDefaultRegion);
    TEST_ASSERT_NOT_NULL(eu);
    TEST_ASSERT_NOT_NULL(regions::channel(*eu, kDefaultFreqKHz));  // default frequency is in the default plan
}

// A fake UF2 of `n` blocks from 0x26000, with the settings slot at block `at`.
static void fakeUf2(uint8_t* uf2, size_t n, long at) {
    memset(uf2, 0, n * kUf2BlockSize);
    for (size_t i = 0; i < n; i++) {
        uint8_t* b = uf2 + i * kUf2BlockSize;
        put32(b + 12, 0x26000 + i * kUf2BlockPayload);
        put32(b + 16, kUf2BlockPayload);
    }
    if (at >= 0) memcpy(uf2 + at * kUf2BlockSize + 32, kProvisionMarker, sizeof(kProvisionMarker));
}

static void test_provision_slot() {
    static uint8_t uf2[40 * kUf2BlockSize];
    fakeUf2(uf2, 40, 7);
    TEST_ASSERT_EQUAL_INT32(7, findProvisionSlot(uf2, sizeof(uf2)));
    fakeUf2(uf2, 40, -1);
    TEST_ASSERT_EQUAL_INT32(-1, findProvisionSlot(uf2, sizeof(uf2)));
    fakeUf2(uf2, 40, 30);  // only 10 blocks left, the slot needs 16
    TEST_ASSERT_EQUAL_INT32(-1, findProvisionSlot(uf2, sizeof(uf2)));
    fakeUf2(uf2, 40, 7);
    put32(uf2 + 12 * kUf2BlockSize + 12, 0xEC000);  // a gap inside the slot
    TEST_ASSERT_EQUAL_INT32(-1, findProvisionSlot(uf2, sizeof(uf2)));

    static uint8_t page[kProvisionPage];
    const char* text = "name=A\n";
    TEST_ASSERT_TRUE(makeProvisionPage(page, text, strlen(text)));
    TEST_ASSERT_EQUAL_HEX32(kProvisionMagic, get32(page));
    TEST_ASSERT_EQUAL_UINT32(strlen(text), get32(page + 4));
    TEST_ASSERT_EQUAL_HEX32(crc32((const uint8_t*)text, strlen(text)), get32(page + 8));
    TEST_ASSERT_EQUAL_MEMORY(text, page + kProvisionHeader, strlen(text));
    TEST_ASSERT_FALSE(makeProvisionPage(page, text, 0));
    TEST_ASSERT_FALSE(makeProvisionPage(page, text, kProvisionPage));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_crc32_check_value);
    RUN_TEST(test_parse_freq);
    RUN_TEST(test_key_roundtrip);
    RUN_TEST(test_codec_ascii_and_russian);
    RUN_TEST(test_codec_typography_one_byte);
    RUN_TEST(test_codec_escapes);
    RUN_TEST(test_codec_truncation_keeps_characters_whole);
    RUN_TEST(test_airtime);
    RUN_TEST(test_parse_config_fields_and_errors);
    RUN_TEST(test_format_parse_roundtrip);
    RUN_TEST(test_regions_fit_hardware);
    RUN_TEST(test_provision_slot);
    return UNITY_END();
}

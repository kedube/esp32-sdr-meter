/* SPDX-License-Identifier: Apache-2.0
 *
 * Tests of reading wireless M-Bus messages. The encrypted ones are the examples of the Open
 * Metering System specification (Volume 2, Annex N); all others are from made-up meters. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aes.h"
#include "wmbus.h"

static wmbus_layouts_t s_layouts;

static size_t bytes(const char *hex, uint8_t *out)
{
    size_t n = 0;
    for (unsigned v; *hex; hex += *hex == ' ') {
        if (*hex != ' ') {
            assert(sscanf(hex, "%2x", &v) == 1);
            out[n++] = (uint8_t)v;
            hex += 2;
        }
    }
    return n;
}

/* Reads `hex`, which is without the length byte, and checks who it is from. */
static wmbus_message_t read_hex(const char *hex, const char *key, const char *id)
{
    uint8_t frame[256], secret[WMBUS_KEY_SIZE];
    const size_t len = bytes(hex, frame + 1) + 1;
    frame[0] = (uint8_t)(len - 1);
    assert(!key || wmbus_parse_key(key, secret));
    wmbus_message_t m;
    wmbus_address_t a, parsed;
    char text[WMBUS_ID_SIZE];
    assert(wmbus_read(frame, len, key ? secret : NULL, test_aes, &s_layouts, &m));
    assert(wmbus_address(frame, len, &a) && wmbus_same(&a, &m.address));
    wmbus_id(&a, text);
    if (strcmp(text, id)) {
        printf("%s instead of %s\n", text, id);
        assert(0);
    }
    assert(wmbus_parse_id(text, &parsed) && wmbus_same(&a, &parsed));
    return m;
}

static bool shows(const wmbus_message_t *m, wmbus_value_t what, double v)
{
    return m->state == WMBUS_READ && m->known >> what & 1 && fabs(m->value[what] - v) < 1e-6 * (1 + fabs(v));
}

static bool warns(const wmbus_message_t *m, unsigned can, unsigned warnings)
{
    if (m->can_warn != can || m->warnings != warnings) {
        printf("can warn of %x and warns of %x\n", m->can_warn, m->warnings);
    }
    return m->can_warn == can && m->warnings == warnings;
}

static bool billed(const wmbus_message_t *m, wmbus_value_t what, uint32_t date, double v)
{
    return m->billed[what].known && m->billed[what].date == date && fabs(m->billed[what].value - v) < 1e-6 * (1 + fabs(v));
}

static void test_encryption(void)
{
    static const struct {
        const char *what, *key, *message;
    } EXAMPLES[] = {
        { "security profile A", "0102030405060708090A0B0C0D0E0F11",
          "44 9315 78563412 33 03 7A 2A 00 2025 5923C95AAA26D1B2E7493B013EC4A6F6 D3529B520EDFF0EA6DEFC99D6D69EBF3" },
        { "security profile B", "000102030405060708090A0B0C0D0E0F",
          "44 9315 78563412 33 03 8C2075 900F002C25B30A000021924D4F2FB66E01 7A 75 00 2007 10 "
          "9058475F4BC91DF878B80A1B0F98B629 024AAC727942BFC549233C0140829B93" },
        { "security profile D", "000102030405060708090A0B0C0D0E0F",
          "44 9315 78563412 33 03 8C2075 7A 75 00 112A 1001 B30A0000 C882038E223BBC1091CEB8C0A1009D388A 5AF7883A5B5A7FD6" },
    };
    for (size_t i = 0; i < sizeof(EXAMPLES) / sizeof(EXAMPLES[0]); i++) {
        const char *id = "ELS-12345678-33-03", *hex = EXAMPLES[i].message;
        wmbus_message_t m = read_hex(hex, EXAMPLES[i].key, id);
        printf("%s: %.2f m3\n", EXAMPLES[i].what, m.value[WMBUS_VOLUME]);
        assert(shows(&m, WMBUS_VOLUME, 28504.27) && m.encrypted && m.known == 1u << WMBUS_VOLUME);
        m = read_hex(hex, NULL, id);
        assert(m.state == WMBUS_NEEDS_KEY && !m.known);
        m = read_hex(hex, "FF0102030405060708090A0B0C0D0E0F", id);
        assert(m.state == WMBUS_WRONG_KEY && !m.known);
        if (i) { /* these also prove that nobody changed the message */
            char changed[256];
            strcpy(changed, hex);
            changed[strlen(changed) - 1] ^= 1;
            m = read_hex(changed, EXAMPLES[i].key, id);
            assert(m.state == WMBUS_WRONG_KEY && !m.known);
        }
    }
}

/* Kamstrup's way: the link layer encrypts, and most messages leave out what does not change. */
static size_t link_encrypted(const char *key, const char *plain, uint8_t session, uint8_t *frame)
{
    uint8_t secret[16], counter[16] = { 0 };
    size_t len = 1 + bytes("44 2D2C 21436587 1B 16 8D 20 05", frame + 1);
    assert(wmbus_parse_key(key, secret));
    const uint8_t number[4] = { session, 0x43, 0x21, 0x20 };
    memcpy(frame + len, number, 4);
    memcpy(counter, frame + 2, 8);
    counter[8] = 0x20;
    memcpy(counter + 9, number, 4);
    const size_t from = len += 4;
    len += bytes(plain, frame + len);
    for (size_t at = from; at < len; at += 16, counter[15]++) {
        uint8_t mask[16];
        memcpy(mask, counter, 16);
        assert(test_aes(secret, false, mask));
        for (size_t i = 0; i < 16 && at + i < len; i++) {
            frame[at + i] ^= mask[i];
        }
    }
    frame[0] = (uint8_t)(len - 1);
    return len;
}

static uint16_t checksum(const uint8_t *p, size_t len)
{
    uint16_t c = 0;
    for (; len--; p++) {
        c ^= (uint16_t)(*p << 8);
        for (int i = 0; i < 8; i++) {
            c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x3D65 : c << 1);
        }
    }
    return (uint16_t)~c;
}

static void test_shortened(void)
{
    static const char *KEY = "00112233445566778899AABBCCDDEEFF";
    uint8_t frame[256], body[64], secret[16];
    char text[200];
    wmbus_message_t m;
    assert(wmbus_parse_key(KEY, secret));
    memset(&s_layouts, 0, sizeof(s_layouts));

    /* Status, 12.345 m3, last month's reading, and a flow of 0.012 m3/h. */
    memset(body, 0, sizeof(body));
    size_t n = bytes("78 02FF20 0000 0413 39300000 4413 10270000 023B 0C00", body);
    snprintf(text, sizeof(text), "%02X%02X 78 02FF20 0000 0413 39300000 4413 10270000 023B 0C00", checksum(body, n) & 0xFF, checksum(body, n) >> 8);
    size_t whole = link_encrypted(KEY, text, 1, frame);
    uint8_t complete[256];
    memcpy(complete, frame, whole);

    /* The same later without heads: their checksum tells which ones to add. */
    const uint8_t heads[] = { 0x02, 0xFF, 0x20, 0x04, 0x13, 0x44, 0x13, 0x02, 0x3B };
    const uint16_t signature = checksum(heads, sizeof(heads));
    n = bytes("02FF20 0400 0413 3A300000 4413 10270000 023B 0D00", body);
    const uint16_t sum = checksum(body, n);
    uint8_t other[256];
    size_t len = 0;
    for (int wrong = 1; wrong >= 0; wrong--) { /* first with a number that was changed */
        char rest[100];
        snprintf(rest, sizeof(rest), "79 %02X%02X %02X%02X 0400 %s300000 10270000 0D00", signature & 0xFF, signature >> 8,
                 sum & 0xFF, sum >> 8, wrong ? "3B" : "3A");
        n = bytes(rest, body);
        snprintf(text, sizeof(text), "%02X%02X %s", checksum(body, n) & 0xFF, checksum(body, n) >> 8, rest);
        len = link_encrypted(KEY, text, 2, wrong ? other : frame);
    }

    assert(wmbus_read(frame, len, secret, test_aes, &s_layouts, &m) && m.state == WMBUS_WAITING && !m.known);
    assert(wmbus_read(complete, whole, secret, test_aes, &s_layouts, &m));
    assert(shows(&m, WMBUS_VOLUME, 12.345) && shows(&m, WMBUS_FLOW, 0.012) && billed(&m, WMBUS_VOLUME, 0, 10));
    const unsigned can = 1 << WMBUS_LEAK | 1 << WMBUS_BURST | 1 << WMBUS_DRY | 1 << WMBUS_REVERSE;
    assert(warns(&m, can, 0));
    assert(wmbus_read(frame, len, secret, test_aes, &s_layouts, &m));
    assert(shows(&m, WMBUS_VOLUME, 12.346) && shows(&m, WMBUS_FLOW, 0.013) && billed(&m, WMBUS_VOLUME, 0, 10));
    assert(warns(&m, can, 1 << WMBUS_LEAK));
    assert(wmbus_read(other, len, secret, test_aes, &s_layouts, &m) && m.state == WMBUS_WAITING && !m.known);
    secret[0] ^= 1;
    assert(wmbus_read(frame, len, secret, test_aes, &s_layouts, &m) && m.state == WMBUS_WRONG_KEY);
    assert(wmbus_read(frame, len, NULL, test_aes, &s_layouts, &m) && m.state == WMBUS_NEEDS_KEY && m.encrypted);
}

/* Some meters never send the heads. Theirs has a header, and what is not encrypted follows
 * after fillers, which are in the middle of the numbers. */
static void test_always_shortened(void)
{
    static const char HEADS[] = "046D 0406 0413 01FD17 426C 4406 840106 C40106 840206 C40206 840306 C40306 840406 C40406 "
                                "840506 C40506 840606 C40606 840706 C40706 840806 C40806 840906 C40906 840A06 C40A06 "
                                "840B06 C40B06 840C06 C40C06 840D06 C40D06 840E06 C40E06 840F06 C40F06 03FD0C 02FD0B";
    static const char *KEY = "00112233445566778899AABBCCDDEEFF";
    uint8_t frame[256] = { 0 }, heads[128], whole[400], secret[16];
    const size_t n = bytes(HEADS, heads);
    size_t total = 0, len = 1 + bytes("44 C514 78563412 00 04 7B 2A 00 A025 2F2F", frame + 1), at = 0;
    const size_t start = len;
    len += 4; /* checksums */
    for (int i = 0; at < n; i++) {
        const uint8_t size = (uint8_t[]) { 0, 1, 2, 3, 4 }[heads[at] & 15];
        const uint32_t v = i == 0 ? 0x371C0A2F : i == 1 ? 1500 : i == 2 ? 2500 : i == 4 ? 0x3C3F : i == 5 ? 1200 : 0;
        for (int part = 0; part < 2; part++) {
            do {
                whole[total++] = heads[at++];
            } while (heads[at - 1] & 0x80);
        }
        if (i == 36) { /* what follows is not encrypted */
            while ((len - start + 2) % 16) {
                frame[len++] = 0x2F;
            }
        }
        for (int k = 0; k < size; k++) {
            whole[total++] = frame[len++] = (uint8_t)(v >> 8 * k);
        }
    }
    const uint16_t sums[2] = { checksum(heads, n), checksum(whole, total) };
    for (int i = 0; i < 4; i++) {
        frame[start + (size_t)i] = (uint8_t)(sums[i / 2] >> 8 * (i % 2));
    }
    assert(sums[0] == 0x3947);
    frame[0] = (uint8_t)(len - 1);
    assert(wmbus_parse_key(KEY, secret));
    uint8_t before[16];
    memcpy(before, frame + 2, 8);
    memset(before + 8, 0x2A, 8);
    for (size_t block = start - 2; block < start - 2 + 160; block += 16) {
        for (int i = 0; i < 16; i++) {
            frame[block + (size_t)i] ^= before[i];
        }
        assert(test_aes(secret, false, frame + block));
        memcpy(before, frame + block, 16);
    }
    wmbus_layouts_t none = { 0 };
    wmbus_message_t m;
    assert(wmbus_read(frame, len, secret, test_aes, &none, &m) && m.encrypted);
    assert(shows(&m, WMBUS_ENERGY, 1500) && shows(&m, WMBUS_VOLUME, 2.5) && billed(&m, WMBUS_ENERGY, 20251231, 1200));

    /* Whatever the checksum of the heads is, those that are known must be well formed. */
    for (unsigned signature = 0; signature < 0x10000; signature++) {
        uint8_t *shorter = malloc(150);
        memset(shorter, 0, 150);
        bytes("95 44 C514 78563412 00 04 79", shorter);
        shorter[11] = (uint8_t)signature;
        shorter[12] = (uint8_t)(signature >> 8);
        shorter[13] = 1;
        assert(wmbus_read(shorter, 150, NULL, test_aes, &none, &m) && m.state == WMBUS_WAITING);
        free(shorter);
    }
}

static void test_warnings(void)
{
    enum { BATTERY = 1 << WMBUS_LOW_BATTERY, LEAK = 1 << WMBUS_LEAK, BURST = 1 << WMBUS_BURST, DRY = 1 << WMBUS_DRY,
           REVERSE = 1 << WMBUS_REVERSE, TAMPER = 1 << WMBUS_TAMPER, FAULT = 1 << WMBUS_FAULT };
    /* What the standard has for all: low battery, and errors. "Abnormal" alone is one, too. */
    static const struct {
        const char *status;
        unsigned warnings;
    } STANDARD[] = { { "00", 0 }, { "01", 0 }, { "02", FAULT }, { "03", FAULT }, { "04", BATTERY }, { "08", FAULT }, { "14", BATTERY | FAULT }, { "E0", 0 } };
    for (size_t i = 0; i < sizeof(STANDARD) / sizeof(STANDARD[0]); i++) {
        char hex[100];
        snprintf(hex, sizeof(hex), "44 9315 44332211 01 07 7A 01 %s 0000 0413 E8030000", STANDARD[i].status);
        const wmbus_message_t m = read_hex(hex, NULL, "ELS-11223344-01-07");
        assert(shows(&m, WMBUS_VOLUME, 1) && warns(&m, BATTERY | FAULT, STANDARD[i].warnings));
    }
    /* What makers have added: here the leak is why it is abnormal. */
    const unsigned gwf = BATTERY | LEAK | BURST | REVERSE | FAULT;
    wmbus_message_t m = read_hex("44 E61E 44332211 01 07 7A 01 03 0000 0413 E8030000 01FD17 02", NULL, "GWF-11223344-01-07");
    assert(warns(&m, gwf, LEAK));
    m = read_hex("44 E61E 44332211 01 07 7A 01 00 0000 0413 E8030000 01FD17 68", NULL, "GWF-11223344-01-07");
    assert(warns(&m, gwf, BATTERY | BURST | REVERSE));
    m = read_hex("44 0106 44332211 01 16 7A 01 03 0000 0413 E8030000 03FD17 000100", NULL, "APA-11223344-01-16"); /* last month */
    assert(warns(&m, BATTERY | LEAK | BURST | DRY | REVERSE | TAMPER | FAULT, 0));
    m = read_hex("44 372C 44332211 3C 16 78 0413 E8030000 04FF23 15000000", NULL, "KAW-11223344-3C-16");
    assert(warns(&m, BATTERY | LEAK | BURST | DRY | REVERSE | TAMPER, LEAK | DRY | TAMPER));
    m = read_hex("44 2D2C 44332211 34 04 78 0406 E8030000 04FF22 02100000", NULL, "KAM-11223344-34-04");
    assert(warns(&m, BATTERY | LEAK | REVERSE | FAULT, BATTERY | LEAK));
    m = read_hex("44 AD0C 44332211 01 07 7A 01 20 0000 0413 E8030000", NULL, "CEM-11223344-01-07");
    assert(warns(&m, BATTERY | FAULT, 0));
    /* Older than now, or in another way than for this meter. */
    m = read_hex("44 E61E 44332211 01 07 78 0413 E8030000 41FD17 02", NULL, "GWF-11223344-01-07");
    assert(warns(&m, 0, 0));
    m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 01FD17 FF", NULL, "ELS-11223344-01-07");
    assert(warns(&m, 0, 0));
}

static void test_billing(void)
{
    /* The latest of two older readings, with the date in front, behind, and with a time. */
    wmbus_message_t m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 8C0113 00020000 82016C 1E2B 4C13 00050000 426C 3F3C",
                                 NULL, "ELS-11223344-01-07");
    assert(shows(&m, WMBUS_VOLUME, 1) && billed(&m, WMBUS_VOLUME, 20251231, 0.5));
    m = read_hex("44 9315 44332211 01 04 78 0406 E8030000 8404 6D 0000 41 36 8404 06 F4010000", NULL, "ELS-11223344-01-04");
    assert(billed(&m, WMBUS_ENERGY, 20260601, 500) && !m.billed[WMBUS_VOLUME].known);
    /* One that has not been yet, one without a date, more than now, negative. */
    m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 4413 F4010000 426C FFFF", NULL, "ELS-11223344-01-07");
    assert(!m.billed[WMBUS_VOLUME].known);
    m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 4413 F4010000", NULL, "ELS-11223344-01-07");
    assert(billed(&m, WMBUS_VOLUME, 0, 0.5));
    m = read_hex("44 9315 44332211 01 02 78 0403 E8030000 4403 F4010000", NULL, "ELS-11223344-01-02");
    assert(shows(&m, WMBUS_ENERGY, 1) && !m.billed[WMBUS_ENERGY].known);
    m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 4413 E9030000 426C 3F3C", NULL, "ELS-11223344-01-07");
    assert(!m.billed[WMBUS_VOLUME].known);
    m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 4413 00000080 840113 F4010000", NULL, "ELS-11223344-01-07");
    assert(billed(&m, WMBUS_VOLUME, 0, 0.5));
    /* On a radiator it starts again; and the temperature of the room. */
    m = read_hex("44 496A 44332211 01 08 78 036E 0A0000 436E E80300 426C 3F3C 0265 3408", NULL, "ZRI-11223344-01-08");
    assert(shows(&m, WMBUS_HEAT_UNITS, 10) && billed(&m, WMBUS_HEAT_UNITS, 20251231, 1000) && shows(&m, WMBUS_ROOM_TEMP, 21));
    /* That of a single tariff, a maximum, and one too long ago to be of use. */
    m = read_hex("44 9315 44332211 01 07 78 0413 E8030000 C41013 01000000 5413 02000000 848101 13 03000000", NULL, "ELS-11223344-01-07");
    assert(shows(&m, WMBUS_VOLUME, 1) && !m.billed[WMBUS_VOLUME].known);
}

static void test_records(void)
{
    /* Electricity, with what was fed back, power, tariffs and an older reading. */
    wmbus_message_t m = read_hex("44 E61E 44332211 01 02 7A 01 04 0000 2F2F 0403 15CD5B07 04833C 40E20100 "
                                 "8C1003 78563412 4403 01000000 022B 2C01 03AB3C 0A0000 2F2F", NULL, "GWF-11223344-01-02");
    assert(shows(&m, WMBUS_ENERGY, 123456.789) && shows(&m, WMBUS_ENERGY_BACK, 123.456) && shows(&m, WMBUS_POWER, 300));
    assert(m.warnings == 1 << WMBUS_LOW_BATTERY && !m.encrypted);

    /* Heat: GJ, volume, both temperatures, power and flow. */
    m = read_hex("44 A511 44332211 01 04 72 88776655 A511 02 04 09 00 0000 0C0E 56341200 0C14 21430000 0A5A 5506 0A5E 1204 "
                 "0B2D 341200 0B3B 560000", NULL, "DME-55667788-02-04");
    assert(shows(&m, WMBUS_ENERGY, 123456 / 3.6) && shows(&m, WMBUS_VOLUME, 43.21) &&
           shows(&m, WMBUS_FLOW_TEMP, 65.5) && shows(&m, WMBUS_RETURN_TEMP, 41.2));
    assert(shows(&m, WMBUS_POWER, 123400) && shows(&m, WMBUS_FLOW, 0.056));

    /* Heat cost allocator; gas in both forms; a floating-point number; one with an error. */
    m = read_hex("44 496A 44332211 01 08 78 036E 393000 436E 010000", NULL, "ZRI-11223344-01-08");
    assert(shows(&m, WMBUS_HEAT_UNITS, 12345));
    m = read_hex("44 9315 44332211 01 03 78 0C933E 78563412 0C933A 11111111", NULL, "ELS-11223344-01-03");
    assert(shows(&m, WMBUS_VOLUME, 12345.678));
    m = read_hex("44 9315 44332211 01 07 78 0516 0050F645", NULL, "ELS-11223344-01-07");
    assert(shows(&m, WMBUS_VOLUME, 7882));
    m = read_hex("44 9315 44332211 01 07 78 0C9315 78563412", NULL, "ELS-11223344-01-07");
    assert(m.state == WMBUS_NOTHING);
    /* A negative number, a text, and a number that is no number. */
    m = read_hex("44 9315 44332211 01 07 78 0D7803414243 0A5A 05F1 0C13 FFFFFFFF", NULL, "ELS-11223344-01-07");
    assert(shows(&m, WMBUS_FLOW_TEMP, -10.5) && !(m.known >> WMBUS_VOLUME & 1));
}

static void test_makers(void)
{
    /* Techem: the last period's reading and what was used since. */
    wmbus_message_t m = read_hex("44 6850 44332211 74 62 A2 06 9F25 6400 B029 1700 0000", NULL, "TCH-11223344-74-62");
    assert(shows(&m, WMBUS_VOLUME, 12.3) && wmbus_medium(&m.address) == WMBUS_TYPE_WARM_WATER);
    assert(billed(&m, WMBUS_VOLUME, 20181231, 10));
    m = read_hex("44 6850 44332211 45 43 A1 009F27 E80300 60 7B0000 0000", NULL, "TCH-11223344-45-43");
    assert(shows(&m, WMBUS_ENERGY, 1123) && wmbus_medium(&m.address) == WMBUS_TYPE_HEAT);
    m = read_hex("44 6850 44332211 69 80 A0 11 9F27 0204 8004 8300 C408", NULL, "TCH-11223344-69-80");
    assert(shows(&m, WMBUS_HEAT_UNITS, 131) && wmbus_medium(&m.address) == WMBUS_TYPE_HEAT_COST);
    assert(billed(&m, WMBUS_HEAT_UNITS, 20191231, 1026) && shows(&m, WMBUS_ROOM_TEMP, 22.44));
    m = read_hex("44 6850 44332211 94 80 A2 0F 9F29 2D00 5024 0400 11 3408", NULL, "TCH-11223344-94-80");
    assert(shows(&m, WMBUS_HEAT_UNITS, 4) && billed(&m, WMBUS_HEAT_UNITS, 20201231, 45) && shows(&m, WMBUS_ROOM_TEMP, 21));
    m = read_hex("44 6850 44332211 99 62 A2 06 9F25 6400 B029 1700 0000", NULL, "TCH-11223344-99-62");
    assert(m.state == WMBUS_UNKNOWN_FORMAT);

    /* Diehl's radio for water meters, scrambled; and the same with the number last. */
    uint8_t frame[26];
    for (int swapped = 0; swapped < 2; swapped++) {
        const char *plain = swapped ? "44 A511 78 07 44332211 A2 13 80 08 13 4B 15CD5B00 10CD5B00 3F3C"
                                    : "44 304C 44332211 D4 01 A2 13 00 00 13 4B 15CD5B00 10CD5B00 0000";
        const size_t len = 1 + bytes(plain, frame + 1);
        frame[0] = (uint8_t)(len - 1);
        uint32_t s = 0x39BC8A10u ^ 0xE66D83F8u;
        for (int i = 0; i < 12; i++) {
            s ^= (uint32_t)frame[2 + i] << (24 - 8 * (i % 4));
        }
        for (size_t i = 15; i < len; i++) {
            for (int bit = 0; bit < 8; bit++) {
                s = s << 1 | ((s >> 1 ^ s >> 2 ^ s >> 11 ^ s >> 31) & 1);
            }
            frame[i] ^= (uint8_t)s;
        }
        char id[WMBUS_ID_SIZE];
        assert(wmbus_read(frame, len, NULL, test_aes, &s_layouts, &m) && shows(&m, WMBUS_VOLUME, 6016.277));
        const unsigned can = 1 << WMBUS_LEAK | 1 << WMBUS_REVERSE | 1 << WMBUS_TAMPER | 1 << WMBUS_FAULT;
        assert(warns(&m, can, swapped ? 1 << WMBUS_LEAK | 1 << WMBUS_TAMPER : 0));
        assert(swapped ? billed(&m, WMBUS_VOLUME, 20251231, 6016.272) : !m.billed[WMBUS_VOLUME].known);
        wmbus_id(&m.address, id);
        assert(!strcmp(id, swapped ? "DME-11223344-78-07" : "SAP-11223344-D4-01"));
        assert(wmbus_medium(&m.address) == WMBUS_TYPE_WATER);
    }

    m = read_hex("44 0106 44332211 05 07 7A 9A 00 0000 2F2F 0F 0A734393 CC0000 43 5B01 10 40E20100 A0 01020304",
                 NULL, "APA-11223344-05-07");
    assert(shows(&m, WMBUS_VOLUME, 123.456) && !m.billed[WMBUS_VOLUME].known);
    m = read_hex("44 0106 44332211 05 07 7A 9A 00 0000 2F2F 0F 0A734393 CC0000 43 5B01 10 40E20100 71 01 A0860100 01000000",
                 NULL, "APA-11223344-05-07");
    assert(shows(&m, WMBUS_VOLUME, 123.456) && billed(&m, WMBUS_VOLUME, 0, 100));
    m = read_hex("44 9344 44332211 16 06 78 0DFF5F10 0082DA0000600107 C113FFFF 563412", NULL, "QDS-11223344-16-06");
    assert(m.state == WMBUS_UNKNOWN_FORMAT); /* too short */
    m = read_hex("44 9344 44332211 16 06 78 0DFF5F10 0082DA0000600107 C113FFFF 56341200", NULL, "QDS-11223344-16-06");
    assert(shows(&m, WMBUS_VOLUME, 123.456) && !m.billed[WMBUS_VOLUME].known);
    m = read_hex("44 9344 44332211 16 06 78 0DFF5F16 0082DA0000600107 C113FFFF 56341200 3F3C 00001200", NULL, "QDS-11223344-16-06");
    assert(shows(&m, WMBUS_VOLUME, 123.456) && billed(&m, WMBUS_VOLUME, 20251231, 120));
    m = read_hex("44 496A 44332211 0B 16 7A 01 00 0020 2F2F 0F 00000000 00F40100 00E80300 00", NULL, "ZRI-11223344-0B-16");
    assert(shows(&m, WMBUS_VOLUME, 1) && billed(&m, WMBUS_VOLUME, 0, 0.5));

    char code[5];
    assert(!strcmp(wmbus_maker(0x2C2D, code), "Kamstrup") && !strcmp(code, "KAM"));
    assert(!strcmp(wmbus_type(WMBUS_TYPE_COLD_WATER), "cold water") && !strcmp(wmbus_type(0x1A), "other"));
    assert(wmbus_counts(WMBUS_TYPE_HEAT) && !wmbus_counts(0x1A) && !wmbus_counts(0x1B));
}

static void test_text(void)
{
    static const char *const WRONG[] = {
        "", "KAM", "KAM-12345678-1B", "KAM-12345678-1B-1", "KAM-12345678-1B-166", "kAM-12345678-1B-16", "KAM-1234567G-1B-16",
        "KAMX-12345678-1B-16", "KA-12345678-1B-16", "KAM_12345678-1B-16", "KAM-12345678-1b-16",
    };
    wmbus_address_t a;
    for (size_t i = 0; i < sizeof(WRONG) / sizeof(WRONG[0]); i++) {
        assert(!wmbus_parse_id(WRONG[i], &a));
    }
    assert(wmbus_parse_id("AE0C-12345678-1B-16", &a) && a.maker == 0xAE0C && a.number == 0x12345678 && a.version == 0x1B && a.type == 0x16);
    uint8_t key[16];
    assert(wmbus_parse_key("00112233 44556677 8899aabb CCDDEEFF", key) && key[1] == 0x11 && key[15] == 0xFF);
    assert(!wmbus_parse_key("00112233445566778899AABBCCDDEEF", key) && !wmbus_parse_key("00112233445566778899AABBCCDDEEFF0", key));
    assert(!wmbus_parse_key("00112233445566778899AABBCCDDEEFG", key) && !wmbus_parse_key("", key));
}

/* Whatever comes in, nothing may be read or written outside of the frame. */
/* Messages that end anywhere in or shortly after the header, for each way to encrypt. */
static void test_cut_off(void)
{
    static const uint8_t STARTS[] = { 0x72, 0x73, 0x7A, 0x7B };
    static const uint8_t BLOCKS[] = { 0x00, 0x10, 0xF0 };
    for (int i = 0; i < 4 * 32 * 3 * 20; i++) {
        const uint8_t start = STARTS[i % 4], mode = i / 4 % 32, blocks = BLOCKS[i / 128 % 3];
        const size_t len = 11 + (size_t)(i / 384), at = start < 0x74 ? 21 : 13;
        uint8_t message[32] = { (uint8_t)(len - 1), 0x44, 0x2D, 0x2C, 1, 2, 3, 4, 0x1B, 0x16, start };
        message[at] = blocks;
        message[at + 1] = mode;
        uint8_t *frame = malloc(len), key[16] = { 1 };
        memcpy(frame, message, len);
        wmbus_message_t m;
        assert(wmbus_read(frame, len, key, test_aes, &s_layouts, &m) && !m.known);
        free(frame);
    }
}

static void test_garbage(void)
{
    static const uint8_t STARTS[] = { 0x72, 0x7A, 0x78, 0x79, 0x8C, 0x8D, 0x8E, 0x8F, 0x90, 0xA0, 0xA2 };
    static const uint16_t MAKERS[] = { 0x5068, 0x4C30, 0x11A5, 0x0601, 0x4493, 0x6A49, 0x2C2D };
    uint8_t secret[16] = { 1 };
    unsigned read = 0;
    srand(1);
    for (int round = 0; round < 400000; round++) {
        const size_t len = (size_t)(rand() % 256) + 1;
        uint8_t *frame = malloc(len); /* exactly as long, so that the sanitizer sees more */
        for (size_t i = 0; i < len; i++) {
            frame[i] = (uint8_t)(rand() >> 7);
        }
        if (len > 24) {
            frame[1] = 0x44;
            frame[2] = (uint8_t)MAKERS[round % 7];
            frame[3] = (uint8_t)(MAKERS[round % 7] >> 8);
            frame[10] = STARTS[round % 11];
            if (round % 3) { /* not encrypted */
                frame[13] = frame[14] = 0;
            }
        }
        wmbus_message_t m;
        wmbus_address_t a;
        const bool ok = wmbus_read(frame, len, round & 1 ? secret : NULL, test_aes, &s_layouts, &m);
        assert(ok == wmbus_address(frame, len, &a));
        if (ok) {
            for (int v = 0; v < WMBUS_VALUES; v++) {
                assert(!(m.known >> v & 1) || isfinite(m.value[v]));
            }
            for (int v = 0; v < WMBUS_COUNTERS; v++) {
                assert(!m.billed[v].known || (isfinite(m.billed[v].value) && m.billed[v].value >= 0 && m.billed[v].date < 21000000));
            }
            assert(!(m.warnings & ~m.can_warn));
            read += m.state == WMBUS_READ;
        }
        free(frame);
    }
    printf("garbage: %u of 400000 had a number\n", read);
}

int main(void)
{
    test_encryption();
    test_shortened();
    test_always_shortened();
    test_warnings();
    test_billing();
    test_records();
    test_makers();
    test_text();
    test_cut_off();
    test_garbage();
    printf("ok\n");
    return 0;
}

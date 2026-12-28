/* SPDX-License-Identifier: Apache-2.0 */
#include "wmbus.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* From the public list of the DLMS User Association, only those that make meters. */
static const struct {
    char code[4];
    const char *name;
} MAKERS[] = {
    { "ACW", "Itron" }, { "AMT", "Aquametro" }, { "APA", "Apator" }, { "APT", "Apator" }, { "BMT", "BMeters" },
    { "DME", "Diehl" }, { "EBZ", "eBZ" }, { "EFE", "Engelmann" }, { "ELS", "Elster" }, { "ELV", "Elvaco" },
    { "EMH", "EMH" }, { "ESY", "EasyMeter" }, { "GWF", "GWF" }, { "HAG", "Hager" }, { "HYD", "Diehl" },
    { "INE", "Innotas" }, { "ISK", "Iskraemeco" }, { "IST", "ista" }, { "ITW", "Itron" }, { "KAM", "Kamstrup" }, { "KAW", "Kamstrup" },
    { "LGB", "Landis+Gyr" }, { "LSE", "Siemens" }, { "LUG", "Landis+Gyr" }, { "MAD", "Maddalena" },
    { "QDS", "Qundis" }, { "SAP", "Diehl" }, { "SEN", "Sensus" }, { "SON", "Sontex" }, { "TCH", "Techem" },
    { "WEP", "Weptech" }, { "ZRI", "Zenner" },
};

/* Three letters, or the number in hex if it does not stand for letters. */
static void maker_code(uint16_t maker, char out[5])
{
    bool letters = !(maker & 0x8000);
    for (int i = 0; i < 3; i++) {
        const unsigned letter = maker >> (10 - 5 * i) & 31;
        out[i] = (char)('A' - 1 + letter);
        letters = letters && letter >= 1 && letter <= 26;
    }
    out[3] = 0;
    if (!letters) {
        snprintf(out, 5, "%04X", maker);
    }
}

const char *wmbus_maker(uint16_t maker, char out[5])
{
    maker_code(maker & 0x7FFF, out); /* a few set the unused bit */
    for (size_t i = 0; i < sizeof(MAKERS) / sizeof(MAKERS[0]); i++) {
        if (!strcmp(MAKERS[i].code, out)) {
            return MAKERS[i].name;
        }
    }
    return out;
}

uint8_t wmbus_medium(const wmbus_address_t *a)
{
    char code[5];
    const char *maker = wmbus_maker(a->maker, code);
    if (!strcmp(maker, "Techem")) {
        switch (a->type) {
        case 0x43: case 0xC3: return WMBUS_TYPE_HEAT;
        case 0x62: return WMBUS_TYPE_WARM_WATER;
        case 0x72: return WMBUS_TYPE_COLD_WATER;
        case 0x80: return WMBUS_TYPE_HEAT_COST;
        default: break;
        }
    }
    /* Its radios for water meters tell a part of their serial number here. */
    if (!strcmp(code, "SAP") && !(a->type >= WMBUS_TYPE_HOT_WATER && a->type <= WMBUS_TYPE_DUAL_WATER)) {
        return WMBUS_TYPE_WATER;
    }
    return a->type;
}

const char *wmbus_type(uint8_t medium)
{
    switch (medium) {
    case WMBUS_TYPE_ELECTRICITY: return "electricity";
    case WMBUS_TYPE_GAS: return "gas";
    case WMBUS_TYPE_HEAT: case WMBUS_TYPE_HEAT_INLET: return "heat";
    case WMBUS_TYPE_COOLING: case WMBUS_TYPE_COOLING_INLET: return "cooling";
    case WMBUS_TYPE_HEAT_COOLING: return "heat and cooling";
    case WMBUS_TYPE_WARM_WATER: case WMBUS_TYPE_HOT_WATER: return "hot water";
    case WMBUS_TYPE_WATER: case WMBUS_TYPE_DUAL_WATER: return "water";
    case WMBUS_TYPE_COLD_WATER: return "cold water";
    case WMBUS_TYPE_WASTE_WATER: return "waste water";
    case WMBUS_TYPE_HEAT_COST: return "heat cost allocator";
    default: return "other";
    }
}

bool wmbus_counts(uint8_t medium)
{
    return medium == WMBUS_TYPE_OTHER || medium == WMBUS_TYPE_RADIO || medium == 0x0E /* "bus" */ || medium == 0x0F /* unknown */ ||
           strcmp(wmbus_type(medium), "other") != 0;
}

void wmbus_id(const wmbus_address_t *a, char out[WMBUS_ID_SIZE])
{
    char maker[5];
    maker_code(a->maker, maker);
    snprintf(out, WMBUS_ID_SIZE, "%s-%08X-%02X-%02X", maker, (unsigned)a->number, a->version, a->type);
}

/* Upper-case hex digits. Returns false unless there are exactly `digits`. */
static bool parse_hex(const char *text, int digits, uint32_t *out)
{
    *out = 0;
    while (digits--) {
        const char c = *text++;
        if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'F')) {
            return false;
        }
        *out = *out << 4 | (uint32_t)(c <= '9' ? c - '0' : c - 'A' + 10);
    }
    return true;
}

bool wmbus_parse_id(const char *text, wmbus_address_t *out)
{
    const char *dash = strchr(text, '-');
    uint32_t maker = 0, number, version, type;
    if (!dash || strlen(dash) != 15 || dash[9] != '-' || dash[12] != '-' || !parse_hex(dash + 1, 8, &number) ||
            !parse_hex(dash + 10, 2, &version) || !parse_hex(dash + 13, 2, &type)) {
        return false;
    }
    if (dash - text == 3) {
        for (int i = 0; i < 3; i++) {
            if (text[i] < 'A' || text[i] > 'Z') {
                return false;
            }
            maker = maker << 5 | (uint32_t)(text[i] - 'A' + 1);
        }
    } else if (dash - text != 4 || !parse_hex(text, 4, &maker)) {
        return false;
    }
    *out = (wmbus_address_t) { number, (uint16_t)maker, (uint8_t)version, (uint8_t)type };
    return true;
}

bool wmbus_same(const wmbus_address_t *a, const wmbus_address_t *b)
{
    return a->number == b->number && a->maker == b->maker && a->version == b->version && a->type == b->type;
}

bool wmbus_parse_key(const char *text, uint8_t out[WMBUS_KEY_SIZE])
{
    int digits = 0;
    for (; *text; text++) {
        if (*text == ' ') {
            continue;
        }
        const char c = (char)toupper((unsigned char)*text);
        if (digits == 2 * WMBUS_KEY_SIZE || !isxdigit((unsigned char)c)) {
            return false;
        }
        const uint8_t value = (uint8_t)(c <= '9' ? c - '0' : c - 'A' + 10);
        out[digits / 2] = (uint8_t)(digits % 2 ? out[digits / 2] | value : value << 4);
        digits++;
    }
    return digits == 2 * WMBUS_KEY_SIZE;
}

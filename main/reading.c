/* SPDX-License-Identifier: Apache-2.0 */
#include "reading.h"

#include <math.h>
#include <string.h>

static const char *const NAMES[PROTO_COUNT - PROTO_ORION] = { "ORION", "ORION Endpoint", "M-Bus" };
static const char *const PACKET_NAMES[PACKET_TYPES - PACKET_ORION] = { "ORION", "ORION Endpoint", "T1", "C1" };

/* For each kind of meter: its units, and how many of them one of `raw` is. */
#define MOST_UNITS 5
static const struct {
    const char *unit;
    double scale;
} UNITS[METER_KIND_COUNT][MOST_UNITS] = {
    [METER_ELECTRIC] = { { "kWh", 1e-3 }, { "Wh", 1 }, { "MWh", 1e-6 } },
    [METER_GAS] = { { "ft³", 0.0353146667 }, { "CCF", 0.000353146667 }, { "m³", 1e-3 } },
    [METER_WATER] = { { "gal", 0.264172052 }, { "ft³", 0.0353146667 }, { "CCF", 0.000353146667 }, { "m³", 1e-3 }, { "L", 1 } },
    [METER_HEAT] = { { "kWh", 1e-2 }, { "MWh", 1e-5 }, { "GJ", 3.6e-5 } },
    [METER_ALLOCATOR] = { { "units", 1 } },
};

void reading_from_amr(const amr_message_t *m, reading_t *out)
{
    *out = (reading_t) {
        .protocol = (uint8_t)m->protocol, .packet = m->protocol < AMR_PROTO_COUNT ? (uint8_t)m->protocol : PACKET_SAME,
        .type = m->type, .leak = m->leak, .leak_now = m->leak_now, .backflow = m->backflow, .no_use = m->no_use,
        .tamper = m->tamper, .id = m->id, .snr_db = m->snr_db, .readable = true, .raw = m->consumption,
    };
}

void reading_from_orion(const orion_message_t *m, reading_t *out)
{
    *out = (reading_t) {
        .protocol = m->endpoint ? PROTO_ORION_ENDPOINT : PROTO_ORION, .packet = m->endpoint ? PACKET_ORION_ENDPOINT : PACKET_ORION,
        .type = m->flags, .leak_now = m->leak, .id = m->id, .snr_db = m->snr_db, .readable = true, .raw = m->reading,
    };
}

uint32_t mbus_origin(const wmbus_address_t *a)
{
    return a->maker | (uint32_t)a->version << 16 | (uint32_t)a->type << 24;
}

wmbus_address_t mbus_address(uint32_t id, uint32_t origin)
{
    return (wmbus_address_t) { id, (uint16_t)origin, (uint8_t)(origin >> 16), (uint8_t)(origin >> 24) };
}

wmbus_value_t kind_value(meter_kind_t kind)
{
    return kind == METER_ALLOCATOR ? WMBUS_HEAT_UNITS : kind == METER_ELECTRIC || kind == METER_HEAT ? WMBUS_ENERGY : WMBUS_VOLUME;
}

/* Returns false if it does not fit. */
static bool to_raw(meter_kind_t kind, wmbus_value_t what, double v, uint32_t *out)
{
    v = round(v * (what == WMBUS_HEAT_UNITS ? 1 : what == WMBUS_ENERGY && kind != METER_ELECTRIC ? 100 : 1000));
    if (!(v >= 0 && v < UINT32_MAX)) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

void reading_from_mbus(const wmbus_message_t *m, char mode, float snr_db, reading_t *out)
{
    *out = (reading_t) {
        .protocol = PROTO_MBUS, .packet = mode == 'T' ? PACKET_T1 : PACKET_C1, .type = m->address.type, .id = m->address.number,
        .origin = mbus_origin(&m->address), .snr_db = snr_db, .state = (uint8_t)m->state,
        .can_warn = m->can_warn, .warnings = m->warnings,
    };
    if (m->state != WMBUS_READ) {
        return;
    }
    /* Some radios do not know what they are attached to, but what they send tells enough. */
    const meter_kind_t kind = meter_kind(PROTO_MBUS, 0, out->origin);
    const wmbus_value_t what = kind != METER_UNKNOWN ? kind_value(kind) : m->known >> WMBUS_ENERGY & 1 ? WMBUS_ENERGY : WMBUS_VOLUME;
    if (!(m->known >> what & 1) || !to_raw(kind, what, m->value[what], &out->raw)) {
        out->state = WMBUS_NOTHING;
        return;
    }
    out->readable = true;
    out->what = what;
    out->has_billed = m->billed[what].known && to_raw(kind, what, m->billed[what].value, &out->billed);
    out->billed_on = out->has_billed ? m->billed[what].date : 0;
    for (int i = 0; i < WMBUS_VALUES; i++) {
        if (m->known >> i & 1 && i != (int)what && isfinite((float)m->value[i])) {
            out->known |= (uint16_t)(1u << i);
            out->extra[i] = (float)m->value[i];
        }
    }
}

void reading_complete(reading_t *r, const reading_t *before)
{
    if (!r->readable || !before->readable || r->what != before->what) {
        return;
    }
    const uint16_t more = before->known & (uint16_t)~r->known;
    for (int i = 0; i < WMBUS_VALUES; i++) {
        r->extra[i] = more >> i & 1 ? before->extra[i] : r->extra[i];
    }
    r->known |= more;
    r->warnings |= before->warnings & (uint8_t)~r->can_warn;
    r->can_warn |= before->can_warn;
    if (!r->has_billed && before->has_billed) {
        r->has_billed = true;
        r->billed = before->billed;
        r->billed_on = before->billed_on;
    }
}

uint32_t reading_extras(const reading_t *r)
{
    uint32_t sum = r->known | (uint32_t)r->can_warn << 16 | (uint32_t)r->warnings << 24;
    sum = ((sum * 16777619u ^ r->billed) * 16777619u ^ r->billed_on) * 16777619u ^ r->has_billed;
    for (int i = 0; i < WMBUS_VALUES; i++) {
        uint32_t bits;
        memcpy(&bits, &r->extra[i], sizeof(bits));
        sum = (sum ^ bits) * 16777619u;
    }
    return sum;
}

void date_text(uint32_t date, char out[DATE_SIZE])
{
    for (int i = DATE_SIZE - 2; i >= 0; i--) {
        out[i] = i == 4 || i == 7 ? '-' : (char)('0' + date % 10);
        date /= i == 4 || i == 7 ? 1 : 10;
    }
    out[DATE_SIZE - 1] = 0;
}

const char *warning_name(int warning)
{
    static const char *const WARNINGS[WMBUS_WARNINGS] = {
        [WMBUS_LOW_BATTERY] = "battery", [WMBUS_LEAK] = "leak", [WMBUS_BURST] = "burst", [WMBUS_DRY] = "dry",
        [WMBUS_REVERSE] = "reverse", [WMBUS_TAMPER] = "tamper", [WMBUS_FAULT] = "fault",
    };
    return warning >= 0 && warning < WMBUS_WARNINGS ? WARNINGS[warning] : "?";
}

const char *mbus_state(int state)
{
    static const char *const STATES[] = {
        [WMBUS_READ] = "read", [WMBUS_NEEDS_KEY] = "needs_key", [WMBUS_WRONG_KEY] = "wrong_key",
        [WMBUS_UNKNOWN_CODE] = "unknown_code", [WMBUS_UNKNOWN_FORMAT] = "unknown_format", [WMBUS_NOTHING] = "nothing",
        [WMBUS_WAITING] = "waiting",
    };
    return state >= 0 && state < (int)(sizeof(STATES) / sizeof(STATES[0])) ? STATES[state] : "?";
}

const char *protocol_name(int protocol)
{
    return protocol < PROTO_ORION ? amr_protocol_name((amr_protocol_t)protocol) :
           protocol < PROTO_COUNT ? NAMES[protocol - PROTO_ORION] : "?";
}

const char *packet_name(int packet)
{
    return packet < PACKET_ORION ? amr_protocol_name((amr_protocol_t)packet) :
           packet < PACKET_TYPES ? PACKET_NAMES[packet - PACKET_ORION] : "?";
}

bool protocol_heard(int protocol, region_t region, bool orion)
{
    if (region == REGION_EUROPE || protocol == PROTO_MBUS) {
        return region == REGION_EUROPE && protocol == PROTO_MBUS;
    }
    return orion || protocol < PROTO_ORION;
}

int packet_types(region_t region, bool orion, uint8_t out[PACKET_TYPES])
{
    int from = region == REGION_EUROPE ? PACKET_T1 : 0, n = 0;
    const int to = region == REGION_EUROPE ? PACKET_TYPES : orion ? PACKET_T1 : PACKET_ORION;
    while (from < to) {
        out[n++] = (uint8_t)from++;
    }
    return n;
}

meter_kind_t meter_kind(int protocol, uint8_t type, uint32_t origin)
{
    if (protocol == AMR_PROTO_R900 || protocol == PROTO_ORION || protocol == PROTO_ORION_ENDPOINT) {
        return METER_WATER;
    }
    if (protocol == PROTO_MBUS) {
        const wmbus_address_t a = mbus_address(0, origin);
        switch (wmbus_medium(&a)) {
        case WMBUS_TYPE_ELECTRICITY:
            return METER_ELECTRIC;
        case WMBUS_TYPE_GAS:
            return METER_GAS;
        case WMBUS_TYPE_WARM_WATER: case WMBUS_TYPE_WATER: case WMBUS_TYPE_HOT_WATER: case WMBUS_TYPE_COLD_WATER:
        case WMBUS_TYPE_DUAL_WATER: case WMBUS_TYPE_WASTE_WATER:
            return METER_WATER;
        case WMBUS_TYPE_HEAT: case WMBUS_TYPE_HEAT_INLET: case WMBUS_TYPE_HEAT_COOLING: case WMBUS_TYPE_COOLING:
        case WMBUS_TYPE_COOLING_INLET:
            return METER_HEAT;
        case WMBUS_TYPE_HEAT_COST:
            return METER_ALLOCATOR;
        default:
            return METER_UNKNOWN;
        }
    }
    /* ERT endpoint types, according to the lists collected by the rtlamr project. */
    switch (type & 0xF) {
    case 4: case 5: case 7: case 8:
        return METER_ELECTRIC;
    case 0: case 1: case 2: case 9: case 12:
        return METER_GAS;
    case 3: case 11: case 13:
        return METER_WATER;
    default:
        return METER_UNKNOWN;
    }
}

static double scale_of(meter_kind_t kind, const char *unit)
{
    for (int i = 0; kind < METER_KIND_COUNT && i < MOST_UNITS && UNITS[kind][i].unit; i++) {
        if (!strcmp(UNITS[kind][i].unit, unit)) {
            return UNITS[kind][i].scale;
        }
    }
    return 0;
}

bool unit_fits(meter_kind_t kind, const char *unit)
{
    return scale_of(kind, unit) > 0;
}

double mbus_scale(uint32_t origin, meter_kind_t kind, const char *unit)
{
    const bool tells = meter_kind(PROTO_MBUS, 0, origin) != METER_UNKNOWN;
    return scale_of(kind, unit) * (kind == METER_ELECTRIC && !tells ? 10 : 1);
}

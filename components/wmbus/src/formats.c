/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Formats of single makers. None of them is published by its maker; where the readings are
 * was found out by others, by comparing messages with what the meters show.
 */
#include "formats.h"

#include <string.h>

#define CODE(a, b, c) ((a - 64) << 10 | (b - 64) << 5 | (c - 64))

static uint32_t le(const uint8_t *p, int len)
{
    uint32_t v = 0;
    while (len--) {
        v = v << 8 | p[len];
    }
    return v;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool found(wmbus_message_t *m, wmbus_value_t what, double v)
{
    m->known |= 1u << what;
    m->value[what] = v;
    return true;
}

void wmbus_billed(wmbus_message_t *m, wmbus_value_t what, uint32_t date, double v)
{
    if (!date || date == 0xFFFF) {
        return; /* there has not been such a day yet */
    }
    /* Day 5 bits, 3 of the year, month 4, the other 4 of the year. 127 is every year. */
    const uint32_t day = date & 31, month = date >> 8 & 15, year = (date >> 5 & 7) | (date >> 9 & 0x78);
    m->billed[what] = (wmbus_billed_t) {
        true, day && month && month <= 12 && year < 100 ? (2000 + year) * 10000 + month * 100 + day : 0, v,
    };
}

/* ---------------------------------------------------------------- warnings */

/* Which bits of the number mean what, or 0 if the meter does not tell about that. Those of
 * what happened in the past are left out. A version of -1 stands for all. */
enum { ANY = -1, WATER, HEAT };
static const struct {
    uint16_t maker, where;
    int16_t  version;
    int8_t   measures;
    uint32_t bits[WMBUS_WARNINGS];
} FLAGS[] = {
#define KAMSTRUP_WATER { 0x20, 4, 8, 1, 2, 0x10, 0 }
#define KAMSTRUP_HEAT { 2, 0xC3000, 0, 0, 0x200, 0, 0x301FD }
    { CODE('K', 'A', 'M'), WMBUS_FLAGS_OWN | 0x20, ANY, WATER, { 0, 4, 8, 1, 2, 0, 0 } },
    { CODE('K', 'A', 'W'), WMBUS_FLAGS_OWN | 0x20, ANY, WATER, { 0, 4, 8, 1, 2, 0, 0 } },
    { CODE('K', 'A', 'M'), WMBUS_FLAGS_OWN | 0x23, ANY, WATER, KAMSTRUP_WATER },
    { CODE('K', 'A', 'W'), WMBUS_FLAGS_OWN | 0x23, ANY, WATER, KAMSTRUP_WATER },
    { CODE('K', 'A', 'M'), WMBUS_FLAGS_OWN | 0x24, ANY, WATER, KAMSTRUP_WATER },
    { CODE('K', 'A', 'W'), WMBUS_FLAGS_OWN | 0x24, ANY, WATER, KAMSTRUP_WATER },
    { CODE('K', 'A', 'M'), WMBUS_FLAGS_OWN | 0x22, ANY, HEAT, KAMSTRUP_HEAT },
    { CODE('K', 'A', 'M'), WMBUS_FLAGS_ERROR, ANY, HEAT, { 0, 0x140, 0x200, 0x3000, 0xC002, 0, 0xCBD } },
    { CODE('Z', 'R', 'I'), WMBUS_FLAGS_ERROR, ANY, WATER, { 4, 0x2000, 0x8000, 0, 0x800, 0x4000, 0x18 } },
    { CODE('E', 'F', 'E'), WMBUS_FLAGS_ERROR, 0x00, WATER, { 0, 0x20, 0, 0, 0x80, 0x18, 0x45 } },
    { CODE('E', 'F', 'E'), WMBUS_FLAGS_ERROR, 0x03, WATER, { 0x10, 0, 0, 0, 0x80, 0x20, 0x0F } },
    { CODE('E', 'F', 'E'), WMBUS_FLAGS_ERROR, 0x70, WATER, { 0x10, 0, 0, 0, 0x80, 0x20, 0x0F } },
    { CODE('D', 'W', 'Z'), WMBUS_FLAGS_ERROR, ANY, WATER, { 0x10, 0, 0, 0, 0x80, 0x20, 0x0F } },
    { CODE('G', 'W', 'F'), WMBUS_FLAGS_ERROR, ANY, WATER, { 0x20, 2, 8, 0, 0x40, 0, 0 } },
    { CODE('A', 'P', 'A'), WMBUS_FLAGS_ERROR, 0x01, WATER, { 2, 0x80, 0x20, 4, 0x40, 1, 0 } },
    { CODE('A', 'P', 'A'), WMBUS_FLAGS_ERROR, 0x20, WATER, { 2, 0x80, 0x20, 4, 0x40, 1, 0 } },
    { CODE('A', 'P', 'A'), WMBUS_FLAGS_ERROR, 0x15, WATER, { 0x400, 0x800000, 0, 0, 0x400000, 0x30000, 0x800 } },
    { CODE('I', 'M', 'T'), WMBUS_FLAGS_ERROR, ANY, WATER, { 0x100, 8, 4, 0, 0x200, 1, 0 } },
    { CODE('B', 'M', 'T'), WMBUS_FLAGS_STATUS, 0x18, WATER, { 0, 0, 0, 0, 0, 0x40, 0 } },
    { CODE('E', 'C', 'M'), WMBUS_FLAGS_STATUS, ANY, WATER, { 0, 0x60, 0, 0, 0, 0, 0 } },
    { CODE('K', 'D', 'N'), WMBUS_FLAGS_STATUS, ANY, WATER, { 0, 0x60, 0, 0, 0, 0, 0 } },
    { CODE('V', 'I', 'P'), WMBUS_FLAGS_STATUS, ANY, WATER, { 0, 0x60, 0, 0, 0, 0, 0 } },
    { 0, WMBUS_FLAGS_IZAR, ANY, WATER, { 0, 0x8000, 0, 0, 0x800000, 0xA0000, 0x2000 } },
    { 0, WMBUS_FLAGS_STATUS, ANY, ANY, { 4, 0, 0, 0, 0, 0, 0x18 } }, /* the standard's */
};

void wmbus_flags(wmbus_message_t *m, uint16_t where, uint32_t bits)
{
    const uint8_t medium = wmbus_medium(&m->address);
    const bool heat = medium == WMBUS_TYPE_HEAT || (medium >= WMBUS_TYPE_COOLING && medium <= WMBUS_TYPE_HEAT_COOLING);
    const bool water = medium == WMBUS_TYPE_WARM_WATER || medium == WMBUS_TYPE_WATER ||
                       (medium >= WMBUS_TYPE_HOT_WATER && medium <= WMBUS_TYPE_DUAL_WATER);
    for (size_t i = 0; i < sizeof(FLAGS) / sizeof(FLAGS[0]); i++) {
        if (FLAGS[i].where != where || (FLAGS[i].maker && FLAGS[i].maker != m->address.maker) ||
                (FLAGS[i].version != ANY && FLAGS[i].version != m->address.version) ||
                (FLAGS[i].measures == WATER && !water) || (FLAGS[i].measures == HEAT && !heat)) {
            continue;
        }
        for (int k = 0; k < WMBUS_WARNINGS; k++) {
            m->can_warn |= (uint8_t)((FLAGS[i].bits[k] != 0) << k);
            m->warnings |= (uint8_t)(((FLAGS[i].bits[k] & bits) != 0) << k);
        }
    }
}

/* ------------------------------------------------------------------ Techem */

/* The reading at the end of the last period, and what was used since then. */
static const struct {
    uint8_t version;
    uint8_t medium;
    uint8_t last, now, size;   /* where, 0: there is none; bytes of each */
    bool    dated;             /* the last day of that period is in front of the reading */
    uint8_t room;              /* where the temperature is, or 0 */
    uint8_t value;
    double  factor;
} TECHEM[] = {
    { 0x74, WMBUS_TYPE_WATER, 3, 7, 2, true, 0, WMBUS_VOLUME, 0.1 },
    { 0x70, WMBUS_TYPE_WATER, 3, 7, 2, false, 0, WMBUS_VOLUME, 0.1 },
    { 0x95, WMBUS_TYPE_WATER, 3, 7, 2, false, 0, WMBUS_VOLUME, 0.1 },
    { 0x52, WMBUS_TYPE_WATER, 0, 7, 2, false, 0, WMBUS_VOLUME, 0.1 },
    { 0x50, WMBUS_TYPE_WATER, 0, 4, 3, false, 0, WMBUS_VOLUME, 0.1 },
    { 0x22, WMBUS_TYPE_HEAT, 3, 7, 3, true, 0, WMBUS_ENERGY, 1 },
    { 0x39, WMBUS_TYPE_HEAT, 3, 7, 3, true, 0, WMBUS_ENERGY, 1 },
    { 0x45, WMBUS_TYPE_HEAT, 3, 7, 3, true, 0, WMBUS_ENERGY, 1 },
    { 0x27, WMBUS_TYPE_HEAT, 3, 7, 2, true, 0, WMBUS_ENERGY, 1 / 3.6 },
    /* Start again at 0 each year, as on the display */
    { 0x69, WMBUS_TYPE_HEAT_COST, 3, 7, 2, true, 9, WMBUS_HEAT_UNITS, 1 },
    { 0x94, WMBUS_TYPE_HEAT_COST, 3, 7, 2, true, 10, WMBUS_HEAT_UNITS, 1 },
};

static bool techem(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    uint8_t medium = wmbus_medium(&m->address);
    if (medium == WMBUS_TYPE_WARM_WATER || medium == WMBUS_TYPE_COLD_WATER) {
        medium = WMBUS_TYPE_WATER;
    }
    for (size_t i = 0; i < sizeof(TECHEM) / sizeof(TECHEM[0]); i++) {
        if (TECHEM[i].version != m->address.version || TECHEM[i].medium != medium ||
                len < (size_t)TECHEM[i].now + TECHEM[i].size) {
            continue;
        }
        const wmbus_value_t what = (wmbus_value_t)TECHEM[i].value;
        const uint32_t now = le(p + TECHEM[i].now, TECHEM[i].size);
        uint32_t last = 0;
        if (TECHEM[i].last) {
            /* Day 5 bits, month 4, year 7. The standard's way has the year in two parts. */
            const uint32_t d = TECHEM[i].dated ? le(p + 1, 2) : 0;
            last = le(p + TECHEM[i].last, TECHEM[i].size);
            wmbus_billed(m, what, TECHEM[i].dated ? (d & 31) | (d >> 4 & 0xE0) | (d << 3 & 0xF00) | (d & 0xF000) : 1,
                         last * TECHEM[i].factor);
        }
        if (TECHEM[i].room && len >= TECHEM[i].room + 2u) {
            found(m, WMBUS_ROOM_TEMP, le(p + TECHEM[i].room, 2) / 100.0);
        }
        return found(m, what, (what == WMBUS_HEAT_UNITS ? now : last + now) * TECHEM[i].factor);
    }
    return false;
}

/* ------------------------------------------------------------------- Diehl */

static bool is_diehl(uint16_t maker)
{
    return maker == CODE('D', 'M', 'E') || maker == CODE('H', 'Y', 'D') || maker == CODE('S', 'A', 'P') ||
           maker == CODE('E', 'W', 'T') || maker == CODE('S', 'P', 'L');
}

/* Content that is not in the standard's way, which is always mixed as below. */
static bool diehl_own(const uint8_t *frame, size_t len)
{
    return len > 15 && is_diehl((uint16_t)le(frame + 2, 2)) &&
           ((frame[10] == 0x7A && frame[14] & 0x10) || (frame[10] & 0xF8) == 0xA0);
}

bool wmbus_own_address(const uint8_t *frame, size_t len)
{
    return diehl_own(frame, len) && le(frame + 2, 2) != CODE('S', 'A', 'P');
}

/* The content is mixed with the output of a shift register that starts from the frame's
 * header and one of two numbers, which are the same in all their meters. */
#define DIEHL_STARTS 2
static void diehl_mix(int which, const uint8_t *frame, uint8_t *data, size_t len)
{
    static const uint32_t STARTS[DIEHL_STARTS] = { 0x39BC8A10 ^ 0xE66D83F8, 0x51728910 ^ 0xE66D83F8 };
    uint32_t s = STARTS[which] ^ be32(frame + 2) ^ be32(frame + 6) ^ be32(frame + 10);
    while (len--) {
        for (int bit = 0; bit < 8; bit++) {
            s = s << 1 | ((s >> 1 ^ s >> 2 ^ s >> 11 ^ s >> 31) & 1);
        }
        *data++ ^= (uint8_t)s;
    }
}

/* Normal records in Diehl's own code. The header has a checksum of them. */
bool wmbus_own_code(uint8_t *frame, size_t len)
{
    if (!diehl_own(frame, len) || frame[10] != 0x7A) {
        return false;
    }
    /* Mixing twice restores what was there. Some meters do not mix at all. */
    for (int which = -1; which < DIEHL_STARTS; which++) {
        uint8_t sum = 0;
        if (which >= 0) {
            diehl_mix(which, frame, frame + 15, len - 15);
        }
        for (size_t i = 15; i < len; i++) {
            sum = (uint8_t)(sum + frame[i]);
        }
        if (((sum ^ frame[14]) & 0xEF) == 0) {
            return true;
        }
        if (which >= 0) {
            diehl_mix(which, frame, frame + 15, len - 15);
        }
    }
    return false;
}

/* IZAR radios on water meters. */
static bool izar(const uint8_t *frame, size_t len, wmbus_message_t *m)
{
    for (int which = 0; which < DIEHL_STARTS && len >= 20; which++) {
        uint8_t clear[11] = { 0 };
        const size_t size = len - 15 < sizeof(clear) ? len - 15 : sizeof(clear);
        memcpy(clear, frame + 15, size);
        diehl_mix(which, frame, clear, size);
        const uint32_t litres = le(clear + 1, 4), last = le(clear + 5, 4);
        /* The first byte is always this one. As it is short, the reading has to make sense as well. */
        if (clear[0] == 0x4B && litres < 100000000) {
            wmbus_flags(m, WMBUS_FLAGS_IZAR, le(frame + 11, 3));
            if (size == sizeof(clear) && last <= litres) {
                wmbus_billed(m, WMBUS_VOLUME, le(clear + 9, 2), last / 1000.0);
            }
            return found(m, WMBUS_VOLUME, litres / 1000.0);
        }
    }
    return false;
}

const uint8_t *wmbus_usual_key(uint16_t maker)
{
    static const uint8_t DIEHL[WMBUS_KEY_SIZE] = {
        0x51, 0x72, 0x89, 0x10, 0xE6, 0x6D, 0x83, 0xF8, 0x51, 0x72, 0x89, 0x10, 0xE6, 0x6D, 0x83, 0xF8,
    };
    static const uint8_t ZEROS[WMBUS_KEY_SIZE];
    return is_diehl(maker) ? DIEHL : ZEROS;
}

/* ------------------------------------------------------------------ Apator */

/* 0F, date and time, 3 bytes, then parts that each start with what they are. */
static bool apator(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    static const struct {
        uint8_t from, to, size;
    } PARTS[] = {
        { 0x00, 0x00, 4 }, { 0x01, 0x01, 3 }, { 0x10, 0x10, 4 }, { 0x11, 0x11, 2 }, { 0x40, 0x40, 6 },
        { 0x41, 0x41, 2 }, { 0x42, 0x42, 4 }, { 0x43, 0x43, 2 }, { 0x44, 0x44, 3 }, { 0x80, 0x84, 10 },
        { 0x85, 0x85, 11 }, { 0x86, 0x87, 10 }, { 0x88, 0x88, 11 }, { 0x8A, 0x8A, 9 }, { 0x8B, 0x8C, 6 },
        { 0x8E, 0x8E, 7 }, { 0x8F, 0x8F, 11 }, { 0xA0, 0xA1, 4 }, { 0xA2, 0xA2, 1 }, { 0xA3, 0xA3, 7 },
        { 0xA4, 0xA4, 4 }, { 0xA5, 0xA5, 1 }, { 0xA6, 0xA6, 3 }, { 0xA7, 0xA8, 2 }, { 0xA9, 0xA9, 1 },
        { 0xAA, 0xAD, 2 }, { 0xAF, 0xAF, 1 }, { 0xB0, 0xB0, 5 }, { 0xB1, 0xB1, 8 }, { 0xB2, 0xB2, 16 },
        { 0xB3, 0xB3, 8 }, { 0xB4, 0xB4, 2 }, { 0xB5, 0xB5, 16 }, { 0xB6, 0xBF, 3 }, { 0xC0, 0xC7, 3 },
        { 0xD0, 0xD0, 3 }, { 0xD3, 0xD3, 3 }, { 0xF0, 0xF0, 4 },
    };
    if (len < 8 || p[0] != 0x0F) {
        return false;
    }
    for (size_t at = 8; at + 5 <= len;) {
        const uint8_t part = p[at++];
        size_t size = 0;
        if (part == 0x10) {
            found(m, WMBUS_VOLUME, le(p + at, 4) / 1000.0);
        }
        if (part >= 0x70 && part <= 0x7C) {
            size = 5u + 4u * (part & 15); /* readings of the last months, the latest first */
            if (at + 5 <= len) {
                wmbus_billed(m, WMBUS_VOLUME, 1, le(p + at + 1, 4) / 1000.0);
            }
        }
        for (size_t i = 0; i < sizeof(PARTS) / sizeof(PARTS[0]); i++) {
            size = part >= PARTS[i].from && part <= PARTS[i].to ? PARTS[i].size : size;
        }
        if (!size) {
            break;
        }
        at += size;
    }
    m->billed[WMBUS_VOLUME].known &= m->billed[WMBUS_VOLUME].value <= m->value[WMBUS_VOLUME];
    return m->known;
}

/* ------------------------------------------------------------------ Zenner */

/* 0F, status, the reading at the end of the last period, and the one now; in 1/256 l. */
static bool zenner(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    if (len < 13 || p[0] != 0x0F || m->address.version != 0x0B) {
        return false;
    }
    wmbus_billed(m, WMBUS_VOLUME, 1, le(p + 5, 4) / 256000.0);
    return found(m, WMBUS_VOLUME, le(p + 9, 4) / 256000.0);
}

/* ------------------------------------------------------------------ Qundis */

static bool eight_digits(const uint8_t *p, uint32_t *out)
{
    *out = 0;
    for (int i = 3; i >= 0; i--) {
        if (p[i] >> 4 > 9 || (p[i] & 15) > 9) {
            return false;
        }
        *out = *out * 100 + (p[i] >> 4) * 10u + (p[i] & 15);
    }
    return true;
}

/* A record that has others in it: C0 or C1, what it is, FF FF, 8 digits, and then the date and
 * the reading of the last billing. Other messages of the same meters are scrambled; those do
 * not have the FF FF there. */
static bool qundis(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    if (len < 3 || p[0] != 0x0D || p[1] != 0xFF || p[2] != 0x5F) {
        return false;
    }
    for (size_t at = 12; at <= 13 && at + 8 <= len; at++) {
        if ((p[at] & 0xFE) != 0xC0 || p[at + 2] != 0xFF || p[at + 3] != 0xFF) {
            continue;
        }
        const uint8_t vif = p[at + 1];
        const wmbus_value_t what = vif == 0x13 ? WMBUS_VOLUME : WMBUS_ENERGY;
        const double factor = vif == 0x13 ? 1e-3 : vif == 0x06 ? 1 : 1 / 36.0;
        uint32_t now, last;
        if ((vif != 0x13 && vif != 0x06 && vif != 0x0D) || !eight_digits(p + at + 4, &now)) {
            return false;
        }
        if (at + 14 <= len && eight_digits(p + at + 10, &last) && last <= now) {
            wmbus_billed(m, what, le(p + at + 8, 2), last * factor);
        }
        return found(m, what, now * factor);
    }
    return false;
}

bool wmbus_own_format(uint8_t ci, const uint8_t *p, size_t len, const uint8_t *frame, wmbus_message_t *m)
{
    const size_t whole = (size_t)(p - frame) + len;
    if (is_diehl(m->address.maker)) {
        return (ci & 0xF8) == 0xA0 && izar(frame, whole, m);
    }
    switch (m->address.maker) {
    case CODE('T', 'C', 'H'):
        return ci >= 0xA0 && ci <= 0xA2 && techem(p, len, m);
    case CODE('A', 'P', 'A'):
        return ci == 0x7A && apator(p, len, m);
    case CODE('Z', 'R', 'I'):
        return ci == 0x7A && zenner(p, len, m);
    case CODE('Q', 'D', 'S'):
        return ci == 0x78 && qundis(p, len, m);
    default:
        return false;
    }
}

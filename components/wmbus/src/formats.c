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

/* ------------------------------------------------------------------ Techem */

/* The reading at the end of the last period, and what was used since then. */
static const struct {
    uint8_t version;
    uint8_t medium;
    uint8_t last, now, size;   /* where, 0: there is none; bytes of each */
    uint8_t value;
    double  factor;
} TECHEM[] = {
    { 0x74, WMBUS_TYPE_WATER, 3, 7, 2, WMBUS_VOLUME, 0.1 },
    { 0x70, WMBUS_TYPE_WATER, 3, 7, 2, WMBUS_VOLUME, 0.1 },
    { 0x95, WMBUS_TYPE_WATER, 3, 7, 2, WMBUS_VOLUME, 0.1 },
    { 0x52, WMBUS_TYPE_WATER, 0, 7, 2, WMBUS_VOLUME, 0.1 },
    { 0x50, WMBUS_TYPE_WATER, 0, 4, 3, WMBUS_VOLUME, 0.1 },
    { 0x22, WMBUS_TYPE_HEAT, 3, 7, 3, WMBUS_ENERGY, 1 },
    { 0x39, WMBUS_TYPE_HEAT, 3, 7, 3, WMBUS_ENERGY, 1 },
    { 0x45, WMBUS_TYPE_HEAT, 3, 7, 3, WMBUS_ENERGY, 1 },
    { 0x27, WMBUS_TYPE_HEAT, 3, 7, 2, WMBUS_ENERGY, 1 / 3.6 },
    /* Start again at 0 each year, as on the display */
    { 0x69, WMBUS_TYPE_HEAT_COST, 0, 7, 2, WMBUS_HEAT_UNITS, 1 },
    { 0x94, WMBUS_TYPE_HEAT_COST, 0, 7, 2, WMBUS_HEAT_UNITS, 1 },
};

static bool techem(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    uint8_t medium = wmbus_medium(&m->address);
    if (medium == WMBUS_TYPE_WARM_WATER || medium == WMBUS_TYPE_COLD_WATER) {
        medium = WMBUS_TYPE_WATER;
    }
    for (size_t i = 0; i < sizeof(TECHEM) / sizeof(TECHEM[0]); i++) {
        if (TECHEM[i].version == m->address.version && TECHEM[i].medium == medium &&
                len >= (size_t)TECHEM[i].now + TECHEM[i].size) {
            const uint32_t last = TECHEM[i].last ? le(p + TECHEM[i].last, TECHEM[i].size) : 0;
            return found(m, TECHEM[i].value, (last + le(p + TECHEM[i].now, TECHEM[i].size)) * TECHEM[i].factor);
        }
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
        uint8_t clear[5];
        memcpy(clear, frame + 15, sizeof(clear));
        diehl_mix(which, frame, clear, sizeof(clear));
        const uint32_t litres = le(clear + 1, 4);
        /* The first byte is always this one. As it is short, the reading has to make sense as well. */
        if (clear[0] == 0x4B && litres < 100000000) {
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
            return found(m, WMBUS_VOLUME, le(p + at, 4) / 1000.0);
        }
        if (part >= 0x70 && part <= 0x7C) {
            size = 5u + 4u * (part & 15); /* readings of the last months */
        }
        for (size_t i = 0; i < sizeof(PARTS) / sizeof(PARTS[0]); i++) {
            size = part >= PARTS[i].from && part <= PARTS[i].to ? PARTS[i].size : size;
        }
        if (!size) {
            return false;
        }
        at += size;
    }
    return false;
}

/* ------------------------------------------------------------------ Zenner */

/* 0F, status, the reading at the end of the last period, and the one now; in 1/256 l. */
static bool zenner(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    return len >= 13 && p[0] == 0x0F && m->address.version == 0x0B && found(m, WMBUS_VOLUME, le(p + 9, 4) / 256000.0);
}

/* ------------------------------------------------------------------ Qundis */

/* A record that has others in it: C0 or C1, what it is, FF FF, 8 digits. Other messages of
 * the same meters are scrambled; those do not have the FF FF there. */
static bool qundis(const uint8_t *p, size_t len, wmbus_message_t *m)
{
    if (len < 3 || p[0] != 0x0D || p[1] != 0xFF || p[2] != 0x5F) {
        return false;
    }
    for (size_t at = 12; at <= 13 && at + 8 <= len; at++) {
        if ((p[at] & 0xFE) != 0xC0 || p[at + 2] != 0xFF || p[at + 3] != 0xFF) {
            continue;
        }
        uint32_t v = 0;
        for (int i = 3; i >= 0; i--) {
            const uint8_t digits = p[at + 4 + (size_t)i];
            if (digits >> 4 > 9 || (digits & 15) > 9) {
                return false;
            }
            v = v * 100 + (digits >> 4) * 10u + (digits & 15);
        }
        switch (p[at + 1]) {
        case 0x13: return found(m, WMBUS_VOLUME, v / 1000.0);
        case 0x06: return found(m, WMBUS_ENERGY, v);
        case 0x0D: return found(m, WMBUS_ENERGY, v / 36.0);
        default: return false;
        }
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

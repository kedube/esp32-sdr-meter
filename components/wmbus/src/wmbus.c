/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Written from the Open Metering System specification (Volume 2 and its annexes) and
 * the facts it quotes of EN 13757-3, -4 and -7.
 *
 *   L C M M A A A A V T        link layer: length, kind, maker, number, version, type
 *   [8C .. | 8E .. | 8D ..]    extended link layer; with 8D (and 8F) the rest is encrypted
 *   [90 ..]                    message counter and authentication code
 *   7A | 72 | 78               transport layer: short, long, no header
 *   7B | 73 | 79               the same with the records shortened to their numbers
 *   records                    each: size and purpose (DIF), quantity (VIF), number
 */
#include "formats.h"

#include <math.h>
#include <string.h>

#define MAX_FRAME 256
#define ADDRESS 2        /* where maker, number, version and type are in the frame */
#define ADDRESS_LEN 8
#define FIRST_LAYER 10

static uint32_t le(const uint8_t *p, int len)
{
    uint32_t v = 0;
    while (len--) {
        v = v << 8 | p[len];
    }
    return v;
}

static uint16_t crc(const uint8_t *data, size_t len)
{
    uint16_t c = 0;
    while (len--) {
        c ^= (uint16_t)(*data++ << 8);
        for (int i = 0; i < 8; i++) {
            c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x3D65 : c << 1);
        }
    }
    return (uint16_t)~c;
}

/* `p` in the order of the link layer. */
static wmbus_address_t address_at(const uint8_t *p)
{
    return (wmbus_address_t) { le(p + 2, 4), (uint16_t)le(p, 2), p[6], p[7] };
}

/* The address of the sender. In their own formats some makers have it in another order. */
static wmbus_address_t sender(const uint8_t *f, size_t len)
{
    wmbus_address_t a = address_at(f + ADDRESS);
    if (wmbus_own_address(f, len)) {
        a = (wmbus_address_t) { le(f + 6, 4), a.maker, f[4], f[5] };
    }
    return a;
}

/* -------------------------------------------------------------- encryption */

static bool decrypt_cbc(wmbus_aes_t aes, const uint8_t *key, const uint8_t *iv, uint8_t *data, size_t len)
{
    uint8_t before[16], next[16];
    memcpy(before, iv, 16);
    for (size_t at = 0; at + 16 <= len; at += 16) {
        memcpy(next, data + at, 16);
        if (!aes(key, true, data + at)) {
            return false;
        }
        for (int i = 0; i < 16; i++) {
            data[at + (size_t)i] ^= before[i];
        }
        memcpy(before, next, 16);
    }
    return true;
}

static bool decrypt_ctr(wmbus_aes_t aes, const uint8_t *key, uint8_t *counter, uint8_t *data, size_t len)
{
    for (size_t at = 0; at < len; at += 16, counter[15]++) {
        uint8_t mask[16];
        memcpy(mask, counter, 16);
        if (!aes(key, false, mask)) {
            return false;
        }
        for (size_t i = 0; i < 16 && at + i < len; i++) {
            data[at + i] ^= mask[i];
        }
    }
    return true;
}

/* RFC 4493 */
static bool cmac(wmbus_aes_t aes, const uint8_t *key, const uint8_t *data, size_t len, uint8_t out[16])
{
    uint8_t sub[16] = { 0 }, last[16] = { 0 };
    if (!aes(key, false, sub)) {
        return false;
    }
    const bool whole = len && len % 16 == 0;
    for (int round = 0; round < (whole ? 1 : 2); round++) {
        const uint8_t carry = sub[0] >> 7;
        for (int i = 0; i < 16; i++) {
            sub[i] = (uint8_t)(sub[i] << 1 | (i < 15 ? sub[i + 1] >> 7 : 0));
        }
        sub[15] ^= carry ? 0x87 : 0;
    }
    const size_t tail = len ? (len - 1) / 16 * 16 : 0;
    memcpy(last, data + tail, len - tail);
    if (!whole) {
        last[len - tail] = 0x80;
    }
    memset(out, 0, 16);
    for (size_t at = 0; at <= tail; at += 16) {
        for (int i = 0; i < 16; i++) {
            out[i] ^= at < tail ? data[at + (size_t)i] : last[i] ^ sub[i];
        }
        if (!aes(key, false, out)) {
            return false;
        }
    }
    return true;
}

/* The key for one message. `purpose` is 0 for reading it, 1 for checking who sent it. */
static bool derive_key(wmbus_aes_t aes, const uint8_t *key, uint8_t purpose, const uint8_t *counter,
                       const uint8_t *number, uint8_t out[16])
{
    uint8_t input[16];
    input[0] = purpose;
    memcpy(input + 1, counter, 4);
    memcpy(input + 5, number, 4);
    memset(input + 9, 7, 7);
    return cmac(aes, key, input, sizeof(input), out);
}

/* Goes on with a checksum: `count` bytes from `at`, which is where in the text they are. */
static bool ccm_add(wmbus_aes_t aes, const uint8_t *key, uint8_t tag[16], size_t at, const uint8_t *text, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        tag[(at + i) % 16] ^= text[i];
        if ((at + i) % 16 == 15 && !aes(key, false, tag)) {
            return false;
        }
    }
    return true;
}

/* RFC 3610 with a nonce of 13 bytes and a tag of 8, which follows the data. `more` is what
 * is not secret but may not be changed, either. */
static bool decrypt_ccm(wmbus_aes_t aes, const uint8_t *key, const uint8_t *nonce, const uint8_t *more, size_t more_len,
                        uint8_t *data, size_t len)
{
    uint8_t counter[16] = { 1 }, first[16], tag[16] = { 0x59 };
    const uint8_t more_size[2] = { (uint8_t)(more_len >> 8), (uint8_t)more_len };
    memcpy(counter + 1, nonce, 13);
    memcpy(first, counter, 16);
    counter[15] = 1;
    memcpy(tag + 1, nonce, 13);
    tag[14] = (uint8_t)(len >> 8);
    tag[15] = (uint8_t)len;
    /* Unfinished blocks are filled up with zeros, which changes nothing. */
    if (!aes(key, false, first) || !decrypt_ctr(aes, key, counter, data, len) || !aes(key, false, tag) ||
            !ccm_add(aes, key, tag, 0, more_size, 2) || !ccm_add(aes, key, tag, 2, more, more_len) ||
            ((more_len + 2) % 16 && !aes(key, false, tag)) ||
            !ccm_add(aes, key, tag, 0, data, len) || (len % 16 && !aes(key, false, tag))) {
        return false;
    }
    uint8_t wrong = 0;
    for (size_t i = 0; i < 8; i++) {
        wrong |= (uint8_t)(tag[i] ^ first[i] ^ data[len + i]);
    }
    return !wrong;
}

/* ----------------------------------------------------------------- records */

#define OLDER 16 /* so many older readings are looked at */
typedef struct {
    const uint8_t *at, *end;
    const uint8_t *own; /* the first record that only its maker understands */
    /* Older readings of what counts: the latest of each, and the dates of all. */
    uint32_t dates[OLDER];
    double older[WMBUS_COUNTERS];
    uint8_t which[WMBUS_COUNTERS]; /* 0: none */
} reader_t;

static bool next_head(reader_t *r, uint8_t *out)
{
    if (r->at >= r->end) {
        return false;
    }
    *out = *r->at++;
    return true;
}

static bool take_data(reader_t *r, size_t len, const uint8_t **out)
{
    if ((size_t)(r->end - r->at) < len) {
        return false;
    }
    *out = r->at;
    r->at += len;
    return true;
}

/* Digits, two in each byte. An F in front means minus. */
static bool bcd(const uint8_t *p, int len, double *out)
{
    double v = 0;
    const bool minus = p[len - 1] >> 4 == 0xF;
    for (int i = len - 1; i >= 0; i--) {
        const int high = i == len - 1 && minus ? 0 : p[i] >> 4, low = p[i] & 15;
        if (high > 9 || low > 9) {
            return false;
        }
        v = v * 100 + high * 10 + low;
    }
    *out = minus ? -v : v;
    return true;
}

static bool number(uint8_t dif, const uint8_t *p, int len, double *out)
{
    if (dif & 8) {
        return bcd(p, len, out);
    }
    if ((dif & 15) == 5) {
        float f;
        const uint32_t bits = le(p, 4);
        memcpy(&f, &bits, sizeof(f));
        *out = (double)f;
        return isfinite(f);
    }
    int64_t v = (int8_t)p[len - 1];
    for (int i = len - 2; i >= 0; i--) {
        v = v * 256 + p[i];
    }
    *out = (double)v;
    return true;
}

/* Quantities whose lowest bits are a power of ten: `factor` times 10^n. */
#define FB 0x100
static const struct {
    uint16_t vif;
    uint8_t  count;
    uint8_t  value;
    double   factor;
} QUANTITIES[] = {
    { 0x00, 8, WMBUS_ENERGY, 1e-6 },           /* mWh and up */
    { 0x08, 8, WMBUS_ENERGY, 1 / 3.6e6 },      /* J */
    { 0x10, 8, WMBUS_VOLUME, 1e-6 },
    { 0x28, 8, WMBUS_POWER, 1e-3 },
    { 0x30, 8, WMBUS_POWER, 1 / 3600.0 },      /* J/h */
    { 0x38, 8, WMBUS_FLOW, 1e-6 },
    { 0x40, 8, WMBUS_FLOW, 60e-7 },            /* per minute */
    { 0x48, 8, WMBUS_FLOW, 3600e-9 },          /* per second */
    { 0x58, 4, WMBUS_FLOW_TEMP, 1e-3 },
    { 0x5C, 4, WMBUS_RETURN_TEMP, 1e-3 },
    { 0x64, 4, WMBUS_ROOM_TEMP, 1e-3 },
    { 0x6E, 1, WMBUS_HEAT_UNITS, 1 },
    { FB | 0x00, 2, WMBUS_ENERGY, 100 },       /* 0.1 MWh */
    { FB | 0x08, 2, WMBUS_ENERGY, 100 / 3.6 }, /* 0.1 GJ */
    { FB | 0x10, 2, WMBUS_VOLUME, 100 },
    { FB | 0x28, 2, WMBUS_POWER, 1e5 },        /* 0.1 MW */
};

/* `older` is 0 for the reading now, and counts back from the latest one before that. */
static void keep(wmbus_message_t *m, reader_t *r, uint16_t vif, uint32_t older, bool back, double factor, double v)
{
    for (size_t i = 0; i < sizeof(QUANTITIES) / sizeof(QUANTITIES[0]); i++) {
        const int power = vif - QUANTITIES[i].vif;
        if (power < 0 || power >= QUANTITIES[i].count) {
            continue;
        }
        int value = QUANTITIES[i].value;
        if (back) {
            if (value != WMBUS_ENERGY) {
                return;
            }
            value = WMBUS_ENERGY_BACK;
        }
        v *= QUANTITIES[i].factor * factor * pow(10, power);
        if (older) {
            if (value < WMBUS_COUNTERS && value != WMBUS_ENERGY_BACK && v >= 0 && (!r->which[value] || older < r->which[value])) {
                r->which[value] = (uint8_t)older;
                r->older[value] = v;
            }
        } else if (!(m->known >> value & 1)) { /* the first one is the main one */
            m->known |= 1u << value;
            m->value[value] = v;
        }
        return;
    }
}

/* Quantities that are no numbers to calculate with. */
enum { DATE = 0x6C, DATE_AND_TIME = 0x6D, OWN = 0x7F };

/* Bytes of a number whose length is in front of it. */
static int variable_length(uint8_t code)
{
    return code < 0xC0 ? code : code < 0xF0 ? code & 15 : -1;
}

/* Bytes of the number, by the lower half of DIF. */
enum { VARIABLE = -1, SPECIAL = -2 };
static const int8_t LENGTHS[16] = { 0, 1, 2, 3, 4, 4, 6, 8, 0, 1, 2, 3, 4, VARIABLE, 6, SPECIAL };

/* Returns false if the content does not add up. */
static bool read_records(reader_t *r, wmbus_message_t *m)
{
    uint8_t dif, next, vif;
    while (next_head(r, &dif)) {
        if (dif == 0x2F) {
            continue; /* filler */
        }
        int len = LENGTHS[dif & 15];
        const uint8_t *start = r->at - 1;
        if (len == SPECIAL) {
            r->own = r->own ? r->own : start;
            return true; /* the maker's own from here on */
        }
        /* Not single tariffs or extremes. */
        bool wanted = len > 0 && !(dif & 0x30), known = true, back = false;
        uint32_t older = dif >> 6 & 1;
        int shift = 1;
        for (next = dif; next & 0x80; shift += 4) {
            if (!next_head(r, &next)) {
                return false;
            }
            wanted = wanted && !(next & 0x70) && (shift < 28 || !(next & 15));
            older |= shift < 28 ? (next & 15u) << shift : 0;
        }
        wanted = wanted && older < OLDER;
        if (!next_head(r, &vif)) {
            return false;
        }
        const bool text = (vif & 0x7F) == 0x7C; /* the quantity is written out */
        uint16_t quantity = vif & 0x7F;
        next = vif;
        if (quantity == OWN || text) {
            known = false;
            r->own = r->own || text ? r->own : start;
        }
        if (vif == 0xFB || vif == 0xFD || vif == 0xFF) {
            if (!next_head(r, &next)) {
                return false;
            }
            quantity = (uint16_t)((vif == 0xFB ? FB : vif == 0xFD ? 0x200 : WMBUS_FLAGS_OWN) | (next & 0x7F));
        }
        double factor = 1;
        while (next & 0x80) {
            if (!next_head(r, &next)) {
                return false;
            }
            const uint8_t vife = next & 0x7F;
            if (vife == 0x3C) {
                back = true;
            } else if (vife >= 0x70 && vife < 0x78) {
                factor *= pow(10, vife - 0x76);
            } else if (vife == 0x7D) {
                factor *= 1000;
            } else if (vife && vife != 0x3B && vife != 0x3A && vife != 0x3E) {
                /* Those are: no error, only what was used, and gas before or after conversion
                 * to normal conditions. Anything else is not the plain reading. */
                known = false;
            }
        }
        const uint8_t *data;
        if (text && (!take_data(r, 1, &data) || !take_data(r, data[0], &data))) {
            return false;
        }
        if (len == VARIABLE) {
            if (!take_data(r, 1, &data) || (len = variable_length(data[0])) < 0) {
                return false;
            }
        }
        if (!take_data(r, (size_t)len, &data)) {
            return false;
        }
        double v;
        if (!wanted) {
            continue;
        }
        if ((quantity == DATE && len == 2) || (quantity == DATE_AND_TIME && (len == 4 || len == 6))) {
            /* Without the time, all have the same form. */
            r->dates[older] = le(data + (len == 2 ? 0 : len == 4 ? 2 : 3), 2) | 0x10000;
        } else if (quantity == WMBUS_FLAGS_ERROR || quantity >= WMBUS_FLAGS_OWN) {
            if (!older && (dif & 15) <= 4) {
                wmbus_flags(m, quantity, le(data, len));
            }
        } else if (known && number(dif, data, len, &v)) {
            keep(m, r, quantity, older, back, factor, v);
        }
    }
    return true;
}

static void read_all(const uint8_t *p, size_t len, wmbus_message_t *m, const uint8_t **own)
{
    reader_t r = { .at = p, .end = p + len };
    read_records(&r, m);
    *own = r.own;
    for (int i = 0; i < WMBUS_COUNTERS; i++) {
        /* A counter that showed more before was not read right, or never had such a reading.
         * Those on radiators start again each year. */
        if (!r.which[i] || (i != WMBUS_HEAT_UNITS && !(m->known >> i & 1 && r.older[i] <= m->value[i]))) {
            continue;
        }
        const uint32_t date = r.dates[r.which[i]];
        /* Without a date, that of an electricity meter can be from a quarter of an hour ago. */
        if (date || m->address.type != WMBUS_TYPE_ELECTRICITY) {
            wmbus_billed(m, (wmbus_value_t)i, date ? date & 0xFFFF : 1, r.older[i]);
        }
    }
}

/* ---------------------------------------------------------------- shortened */

/* The heads of all records without the numbers. Returns how many bytes, or 0. */
static size_t heads_of(const uint8_t *p, size_t len, uint8_t *out)
{
    size_t n = 0, at = 0;
    while (at < len) {
        const uint8_t dif = p[at];
        const int size = LENGTHS[dif & 15];
        if (dif == 0x2F) {
            at++;
            continue;
        }
        if (size < 0) {
            return 0;
        }
        for (int part = 0; part < 2; part++) { /* DIF and VIF, each with extensions */
            bool more = true;
            while (more) {
                if (at >= len || n >= WMBUS_LAYOUT_MAX) {
                    return 0;
                }
                more = p[at] & 0x80;
                out[n++] = p[at++];
            }
        }
        at += (size_t)size;
    }
    return at == len ? n : 0;
}

/* Heads that need not be learned, as some meters never send them and others rarely do. A
 * checksum in the message tells which ones it needs. */
static const char *const KNOWN[] = {
    /* Engelmann: heat, water */
    ("046D 0406 0413 01FD17 426C 4406 840106 C40106 840206 C40206 840306 C40306 840406 C40406 840506 C40506 840606 C40606 "
     "840706 C40706 840806 C40806 840906 C40906 840A06 C40A06 840B06 C40B06 840C06 C40C06 840D06 C40D06 840E06 C40E06 "
     "840F06 C40F06 03FD0C 02FD0B"),
    ("426C 4413 01FD17 840113 C40113 840213 C40213 840313 C40313 840413 C40413 840513 C40513 840613 C40613 840713 C40713 "
     "840813 046D 0413"),
    /* Kamstrup: water */
    "02FF20 0413 4413",
    "02FF20 0413 523B",
    "02FF20 0413 4413 615B 5167",
    "02FF20 0413 4413 615B 6167",
    "02FF20 0413 4413 A1015B 8101E7FF0F",
    "02FF20 0413 92013B A1015B 8101E7FF0F",
    "02FF20 0413 4413 426C 523B 615B 6167 5167 8101E7FF0F 06FF1B",
    "04FF23 4413 523B 06FF1B 426C 6167 5167 023B 0413 8101E7FF0F",
    "04FF23 0413 4413 426C 023B 92013B A2013B 06FF1B A1015B 91015B A10167",
    /* Kamstrup: heat, electricity */
    "0306 4306 0314 426C 022D 01FF21",
    "030E 430E 0313 426C 022D 01FF21",
    "0406 04FF07 04FF08 0414 043B 0259 025D 04FF22 026C 4406 4414 426C",
    "0406 0414 04FF07 04FF08 0259 025D 023B 02FF22 026C 4406 4414 426C",
    "040F 04FF07 04FF08 0414 844014 84804014 043B 0259 025D 142D 84100F 84200F 04FF22 026C 440F 4414 C44014 C4804014 426C",
    "02F9FF15 0406 04EEFF07 04EEFF08 0414 844014 84804014 02FD17 026C 426C 4406 4414 C44014 C4804014 043B 0259 025D",
    "0404 04843C 042B 04AB3C",
};

/* Returns how many bytes. */
static size_t from_hex(const char *text, uint8_t out[WMBUS_LAYOUT_MAX])
{
    size_t digits = 0;
    for (; *text && digits < 2 * WMBUS_LAYOUT_MAX; text++) {
        if (*text != ' ') {
            const uint8_t digit = (uint8_t)(*text <= '9' ? *text - '0' : *text - 'A' + 10);
            out[digits / 2] = (uint8_t)(digits % 2 ? out[digits / 2] | digit : digit << 4);
            digits++;
        }
    }
    return digits / 2;
}

static void learn(wmbus_layouts_t *l, const uint8_t *p, size_t len)
{
    uint8_t heads[WMBUS_LAYOUT_MAX];
    const size_t n = heads_of(p, len, heads);
    if (!n) {
        return;
    }
    const uint16_t signature = crc(heads, n);
    for (int i = 0; i < WMBUS_LAYOUTS; i++) {
        if (l->layout[i].len == n && l->layout[i].signature == signature) {
            return;
        }
    }
    wmbus_layout_t *place = &l->layout[l->next++ % WMBUS_LAYOUTS];
    place->signature = signature;
    place->len = (uint8_t)n;
    memcpy(place->heads, heads, n);
}

/* Puts the heads back in front of their numbers. Returns how many bytes, or 0. */
static size_t complete(const uint8_t *heads, size_t n, const uint8_t *data, size_t len, uint8_t *out)
{
    size_t at = 0, total = 0;
    while (at < n) {
        const size_t size = (size_t)LENGTHS[heads[at] & 15];
        for (int part = 0; part < 2; part++) {
            do {
                out[total++] = heads[at++];
            } while (at < n && heads[at - 1] & 0x80);
        }
        if (len < size) {
            return 0;
        }
        memcpy(out + total, data, size);
        total += size;
        data += size;
        len -= size;
    }
    return total;
}

/* `sealed` is where the encrypted part ends. If more numbers follow, fillers in front of that
 * are in the middle of them, and only the checksum tells them from numbers. */
static bool read_with(const uint8_t *heads, size_t n, const uint8_t *data, size_t len, size_t sealed, uint16_t sum,
                      wmbus_message_t *m)
{
    uint8_t rest[MAX_FRAME], whole[WMBUS_LAYOUT_MAX + MAX_FRAME];
    memcpy(rest, data, len);
    while (true) {
        const size_t total = complete(heads, n, rest, len, whole);
        const uint8_t *own;
        if (total && crc(whole, total) == sum) {
            read_all(whole, total, m, &own);
            return true;
        }
        if (!sealed || sealed >= len || rest[sealed - 1] != 0x2F) {
            return false;
        }
        memmove(rest + sealed - 1, rest + sealed, len - sealed);
        sealed--;
        len--;
    }
}

static bool read_shortened(const wmbus_layouts_t *l, const uint8_t *p, size_t len, size_t sealed, wmbus_message_t *m)
{
    if (len < 4) { /* checksums of the heads and of the complete message */
        return false;
    }
    const uint16_t signature = (uint16_t)le(p, 2), sum = (uint16_t)le(p + 2, 2);
    p += 4;
    len -= 4;
    sealed = sealed > 4 ? sealed - 4 : 0;
    for (int i = 0; i < WMBUS_LAYOUTS; i++) {
        const wmbus_layout_t *k = &l->layout[i];
        if (k->len && k->signature == signature && read_with(k->heads, k->len, p, len, sealed, sum, m)) {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(KNOWN) / sizeof(KNOWN[0]); i++) {
        uint8_t heads[WMBUS_LAYOUT_MAX];
        const size_t n = from_hex(KNOWN[i], heads);
        if (crc(heads, n) == signature && read_with(heads, n, p, len, sealed, sum, m)) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ layers */

typedef struct {
    uint8_t  frame[MAX_FRAME]; /* a copy, decrypted along the way */
    size_t   len, at;
    size_t   sealed;           /* where the encrypted part ends */
    uint8_t  program;          /* what the meter says about itself: 2 an error, 3 "abnormal" */
    const uint8_t *key;
    wmbus_aes_t aes;
    /* Authentication */
    const uint8_t *counter, *code;
    uint8_t  authenticated[7];  /* what comes before the message itself */
    size_t   authenticated_len, code_len;
} layers_t;

static bool have(const layers_t *l, size_t bytes)
{
    return l->len - l->at >= bytes;
}

/* Extended link layer. Returns false if the message ends here. */
static bool open_link(layers_t *l, wmbus_message_t *m)
{
    const uint8_t ci = l->frame[l->at];
    if (ci == 0x8C || ci == 0x8E) {
        const size_t size = ci == 0x8C ? 3 : 11;
        l->at += size;
        return l->at < l->len;
    }
    if (ci != 0x8D && ci != 0x8F) {
        return true;
    }
    const size_t head = ci == 0x8D ? 3 : 11; /* CI, control, access number, and the receiver's address */
    if (!have(l, head + 4 + 2 + 1)) {
        return false;
    }
    const uint8_t *session = l->frame + l->at + head;
    uint8_t *rest = l->frame + l->at + head + 4, counter[16] = { 0 };
    const size_t len = l->len - (size_t)(rest - l->frame);
    memcpy(counter, l->frame + ADDRESS, ADDRESS_LEN);
    counter[8] = l->frame[l->at + 1];
    memcpy(counter + 9, session, 4);
    if (le(rest, 2) != crc(rest + 2, len - 2)) {
        m->encrypted = true;
        if (!l->key) {
            m->state = WMBUS_NEEDS_KEY;
            return false;
        }
        if (!decrypt_ctr(l->aes, l->key, counter, rest, len) || le(rest, 2) != crc(rest + 2, len - 2)) {
            m->state = WMBUS_WRONG_KEY;
            return false;
        }
    }
    l->at = (size_t)(rest + 2 - l->frame);
    return true;
}

/* Authentication and fragmentation layer: only where its parts are. */
static bool open_authentication(layers_t *l)
{
    if (l->frame[l->at] != 0x90) {
        return true;
    }
    if (!have(l, 4)) {
        return false;
    }
    const uint8_t *p = l->frame + l->at + 2, *end = p + l->frame[l->at + 1];
    if (end >= l->frame + l->len || end - p < 2) {
        return false;
    }
    const uint32_t control = le(p, 2);
    p += 2;
    if (control & 0x4000) {
        return false; /* more parts follow, which no known meter does */
    }
    static const uint8_t CODE_LENGTHS[8] = { 0, 0, 0, 2, 4, 8, 12, 16 };
    const uint8_t *kind = NULL, *length = NULL;
    if (control & 0x2000) {
        kind = p++;
    }
    p += control & 0x0200 ? 2 : 0;
    if (control & 0x0800) {
        l->counter = p;
        p += 4;
    }
    if ((control & 0x0400) && kind && p <= end) {
        l->code = p;
        l->code_len = CODE_LENGTHS[*kind & 7];
        p += l->code_len;
    }
    if (control & 0x1000) {
        length = p;
        p += 2;
    }
    if (p > end) {
        return false;
    }
    if (kind && l->counter) {
        l->authenticated[0] = *kind;
        memcpy(l->authenticated + 1, l->counter, 4);
        l->authenticated_len = 5;
        if (length) {
            memcpy(l->authenticated + 5, length, 2);
            l->authenticated_len = 7;
        }
    }
    l->at = (size_t)(end - l->frame);
    return true;
}

/* Whether the message is from the owner of the key and was not changed. */
static bool authentic(const layers_t *l, const uint8_t *owner, const uint8_t *number)
{
    uint8_t key[16], code[16], text[sizeof(l->authenticated) + MAX_FRAME];
    if (!l->code_len) {
        return true;
    }
    if (!l->counter || !derive_key(l->aes, owner, 1, l->counter, number, key)) {
        return false;
    }
    const size_t rest = l->len - l->at;
    memcpy(text, l->authenticated, l->authenticated_len);
    memcpy(text + l->authenticated_len, l->frame + l->at, rest);
    return cmac(l->aes, key, text, l->authenticated_len + rest, code) && !memcmp(code, l->code, l->code_len);
}

/* Decrypts what follows the transport layer's header, which is `head` bytes long and
 * ends with the two bytes that tell how. `address` in the order of the link layer. */
static bool open_transport(layers_t *l, size_t head, const uint8_t *address, wmbus_message_t *m)
{
    const uint8_t *h = l->frame + l->at;
    const uint32_t how = le(h + head - 2, 2);
    const uint8_t access = h[head - 4], mode = how >> 8 & 31;
    wmbus_flags(m, WMBUS_FLAGS_STATUS, h[head - 3]);
    l->program = h[head - 3] & 3;
    if (mode & 16 && wmbus_own_code(l->frame, l->len)) {
        l->at += head;
        return true;
    }
    size_t blocks = how >> 4 & 15;
    if (mode == 0 || ((mode == 5 || mode == 7) && !blocks)) {
        head += mode == 7;
        if (!have(l, head)) {
            return false;
        }
        l->at += head;
        return true;
    }
    m->encrypted = true;
    if (mode != 5 && mode != 7 && mode != 10) {
        m->state = WMBUS_UNKNOWN_CODE;
        return false;
    }
    uint8_t iv[16] = { 0 }, once[16];
    const uint8_t *key = l->key ? l->key : wmbus_usual_key(m->address.maker);
    m->state = l->key ? WMBUS_WRONG_KEY : WMBUS_NEEDS_KEY;
    if (mode == 10) {
        /* Two more bytes tell how, there may be a version of the key, and there is a counter. */
        const size_t counter = head + 2 + (have(l, head + 1) && h[head] & 0x40), tag = 8;
        if (!have(l, counter + 4 + tag)) {
            return false;
        }
        const size_t len = l->len - l->at - counter - 4 - tag;
        memcpy(iv, address, ADDRESS_LEN);
        for (size_t i = 0; i < 4; i++) {
            iv[12 - i] = h[counter + i];
        }
        if ((how & 0xFF) != 0xFF && (how & 0xFF) != len) {
            return false;
        }
        if (!derive_key(l->aes, key, 0, h + counter, address + 2, once) ||
                !decrypt_ccm(l->aes, once, iv, h, counter, l->frame + l->at + counter + 4, len)) {
            return false;
        }
        l->at += counter + 4;
        l->len -= tag;
        m->state = WMBUS_READ;
        return true;
    }
    if (mode == 5) {
        memcpy(iv, address, ADDRESS_LEN);
        memset(iv + ADDRESS_LEN, access, 8);
    } else {
        if (!l->counter || !authentic(l, key, address + 2) || !derive_key(l->aes, key, 0, l->counter, address + 2, once)) {
            return false;
        }
        key = once;
        head++; /* one more byte says how the key is made; there is only one way so far */
    }
    if (!have(l, head + 16)) {
        return false;
    }
    l->at += head;
    const size_t most = (l->len - l->at) / 16;
    blocks = blocks == 15 || blocks > most ? most : blocks;
    uint8_t *data = l->frame + l->at;
    if (!decrypt_cbc(l->aes, key, iv, data, blocks * 16) || data[0] != 0x2F || data[1] != 0x2F) {
        return false;
    }
    l->sealed = l->at + blocks * 16;
    l->at += 2; /* these just prove the key */
    m->state = WMBUS_READ;
    return true;
}

/* Skips lower layers. Returns where the transport layer is, or 0. */
static size_t find_transport(const uint8_t *f, size_t len)
{
    size_t at = FIRST_LAYER;
    if (at < len && f[at] == 0x8C) {
        at += 3;
    } else if (at < len && f[at] == 0x8E) {
        at += 11;
    }
    if (at + 1 < len && f[at] == 0x90) {
        at += 2u + f[at + 1];
    }
    return at < len ? at : 0;
}

bool wmbus_address(const uint8_t *f, size_t len, wmbus_address_t *out)
{
    /* 44: sends its readings; 46: wants to be installed; 08 and the like: answers. */
    if (len <= FIRST_LAYER || len > MAX_FRAME || (f[1] & 0x40 && f[1] != 0x44 && f[1] != 0x46)) {
        return false;
    }
    *out = sender(f, len);
    /* A radio that is attached to a meter tells the address of that further inside. */
    const size_t at = find_transport(f, len);
    if (at && (f[at] == 0x72 || f[at] == 0x73) && at + 13 <= len) {
        const uint8_t *p = f + at + 1;
        *out = (wmbus_address_t) { le(p, 4), (uint16_t)le(p + 4, 2), p[6], p[7] };
    }
    return true;
}

bool wmbus_read(const uint8_t *frame, size_t len, const uint8_t *key, wmbus_aes_t aes, wmbus_layouts_t *layouts,
                wmbus_message_t *m)
{
    *m = (wmbus_message_t) { .state = WMBUS_UNKNOWN_FORMAT };
    if (!wmbus_address(frame, len, &m->address)) {
        return false;
    }
    layers_t l = { .len = len, .at = FIRST_LAYER, .key = key, .aes = aes };
    memcpy(l.frame, frame, len);
    if (!open_link(&l, m) || !open_authentication(&l)) {
        return true;
    }

    const uint8_t ci = l.frame[l.at];
    const bool header = ci == 0x72 || ci == 0x73, short_header = ci == 0x7A || ci == 0x7B;
    const bool shortened = ci == 0x73 || ci == 0x79 || ci == 0x7B;
    uint8_t address[ADDRESS_LEN];
    memcpy(address, l.frame + ADDRESS, ADDRESS_LEN);
    size_t head = 1;
    if (header || short_header) {
        head = header ? 13 : 5;
        if (!have(&l, head)) {
            return true;
        }
        if (header) { /* number, maker, version, type: another order */
            const uint8_t *p = l.frame + l.at + 1;
            memcpy(address, p + 4, 2);
            memcpy(address + 2, p, 4);
            memcpy(address + 6, p + 6, 2);
            m->address = address_at(address);
        }
        if (!open_transport(&l, head, address, m)) {
            return true;
        }
    } else {
        l.at += head;
    }

    const uint8_t *data = l.frame + l.at, *end = l.frame + l.len, *own = data;
    m->state = WMBUS_NOTHING;
    if (shortened) {
        if (!read_shortened(layouts, data, (size_t)(end - data), l.sealed > l.at ? l.sealed - l.at : 0, m)) {
            m->state = WMBUS_WAITING;
        }
    } else if (header || short_header || ci == 0x78) {
        if (ci == 0x78 || m->encrypted) {
            learn(layouts, data, (size_t)(end - data));
        }
        read_all(data, (size_t)(end - data), m, &own);
    }
    if (!m->known && own && !shortened) {
        m->state = WMBUS_UNKNOWN_FORMAT;
        wmbus_own_format(ci, own, (size_t)(end - own), l.frame, m);
    }
    if (m->known) {
        m->state = WMBUS_READ;
    }
    /* "Abnormal" is anything from a leak to one of last month, so what a meter tells in
     * detail counts more. */
    const bool detailed = m->can_warn & ~(1 << WMBUS_LOW_BATTERY | 1 << WMBUS_FAULT);
    if (l.program == 2 || (l.program == 3 && !detailed)) {
        m->warnings |= 1 << WMBUS_FAULT;
    }
    return true;
}

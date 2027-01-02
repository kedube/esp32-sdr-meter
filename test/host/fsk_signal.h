/* SPDX-License-Identifier: Apache-2.0
 *
 * Makes the raw ADC stream of an Airspy, or the I and Q of an RTL-SDR, that hears made-up
 * frequency-keyed meters. */
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SIGNAL_TURN 6.283185307179586

typedef struct {
    double   rate;       /* of the ADC */
    int16_t *out;        /* signed samples */
    bool     iq;         /* I and Q in turn, with the middle of the band at 0 instead of a quarter of the rate */
    size_t   count, max;
    double   phase;      /* turns */
    double   noise;
    uint64_t random;
    double   spare;
    bool     have_spare;
} signal_t;

static double signal_uniform(signal_t *s)
{
    s->random ^= s->random << 13;
    s->random ^= s->random >> 7;
    s->random ^= s->random << 17;
    return (double)(s->random >> 11) / 9007199254740992.0;
}

static double signal_gauss(signal_t *s)
{
    if (s->have_spare) {
        s->have_spare = false;
        return s->spare;
    }
    const double r = sqrt(-2 * log(signal_uniform(s) + 1e-300)), a = SIGNAL_TURN * signal_uniform(s);
    s->spare = r * sin(a);
    s->have_spare = true;
    return r * cos(a);
}

static void signal_sample(signal_t *s, double amplitude)
{
    for (int part = 0; part < (s->iq ? 2 : 1); part++) {
        const long x = lrint(amplitude * cos(SIGNAL_TURN * (s->phase - 0.25 * part)) + s->noise * signal_gauss(s));
        if (s->count < s->max) {
            s->out[s->count++] = (int16_t)(x < -2048 ? -2048 : x > 2047 ? 2047 : x);
        }
    }
}

static void signal_quiet(signal_t *s, double seconds)
{
    for (size_t n = (size_t)(seconds * s->rate); n; n--) {
        signal_sample(s, 0);
    }
}

typedef struct {
    double amplitude, freq, deviation, chip_rate;
    double left; /* part of the last chip that is still to be sent */
} signal_key_t;

static void signal_chip(signal_t *s, signal_key_t *k, bool one)
{
    for (k->left += s->rate / k->chip_rate; k->left > 0; k->left -= 1) {
        s->phase += (k->freq + (one ? k->deviation : -k->deviation)) / s->rate;
        s->phase -= floor(s->phase);
        signal_sample(s, k->amplitude);
    }
}

/* The highest bit first. */
static void signal_bits(signal_t *s, signal_key_t *k, uint32_t bits, int count)
{
    while (count--) {
        signal_chip(s, k, bits >> count & 1);
    }
}

static void signal_3of6(signal_t *s, signal_key_t *k, const uint8_t *data, size_t len)
{
    static const uint8_t code[16] = {
        026, 015, 016, 013, 034, 031, 032, 023, 054, 045, 046, 043, 064, 061, 062, 051,
    };
    for (size_t i = 0; i < len; i++) {
        signal_bits(s, k, code[data[i] >> 4], 6);
        signal_bits(s, k, code[data[i] & 15], 6);
    }
}

static uint16_t signal_crc(const uint8_t *data, size_t len, uint16_t poly, uint16_t crc)
{
    while (len--) {
        crc ^= (uint16_t)(*data++ << 8);
        for (int i = 0; i < 8; i++) {
            crc = (uint16_t)(crc & 0x8000 ? (crc << 1) ^ poly : crc << 1);
        }
    }
    return crc;
}

/* Adds the checksums of a wireless M-Bus frame. Returns the new length. */
static size_t signal_wmbus_blocks(const uint8_t *frame, size_t len, char format, uint8_t *out)
{
    size_t n = 0;
    for (size_t pos = 0, size; pos < len; pos += size) {
        const size_t longest = format == 'B' ? 126 : pos ? 16 : 10;
        size = len - pos < longest ? len - pos : longest;
        memcpy(out + n, frame + pos, size);
        if (!pos && format == 'B') {
            out[0] = (uint8_t)(len + 2 * ((len + 125) / 126) - 1); /* counts the checksums, too */
        }
        const uint16_t crc = (uint16_t)~signal_crc(out + n, size, 0x3D65, 0);
        out[n + size] = (uint8_t)(crc >> 8);
        out[n + size + 1] = (uint8_t)crc;
        n += size + 2;
    }
    return n;
}

/* `mode` is 'T' or 'C'. */
static void signal_wmbus(signal_t *s, signal_key_t k, char mode, char format, const uint8_t *frame, size_t len)
{
    uint8_t raw[300];
    const size_t n = signal_wmbus_blocks(frame, len, format, raw);
    s->phase = signal_uniform(s);
    signal_bits(s, &k, 0x55555555, 32);
    signal_bits(s, &k, 0x543D, 16);
    if (mode == 'T') {
        signal_3of6(s, &k, raw, n);
    } else {
        signal_bits(s, &k, format == 'A' ? 0x54CD : 0x543D, 16);
        for (size_t i = 0; i < n; i++) {
            signal_bits(s, &k, raw[i], 8);
        }
    }
    signal_bits(s, &k, 5, 4);
}

/* Badger. */
static void signal_orion(signal_t *s, signal_key_t k, uint32_t id, uint32_t reading)
{
    uint8_t raw[10] = {
        (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(id >> 16), 0,
        (uint8_t)reading, (uint8_t)(reading >> 8), (uint8_t)(reading >> 16), 0,
    };
    const uint16_t crc = (uint16_t)~signal_crc(raw, 8, 0x3D65, 0);
    raw[8] = (uint8_t)(crc >> 8);
    raw[9] = (uint8_t)crc;
    s->phase = signal_uniform(s);
    signal_bits(s, &k, 0x55555555, 32);
    signal_bits(s, &k, 0x543D, 16);
    signal_3of6(s, &k, raw, sizeof(raw));
    signal_bits(s, &k, 5, 4);
}

static void signal_orion_endpoint(signal_t *s, signal_key_t k, uint32_t id, uint32_t reading, bool leak)
{
    /* Added to the data so that it changes often. */
    static const uint8_t white[23] = {
        0xFF, 0xE1, 0x1D, 0x9A, 0xED, 0x85, 0x33, 0x24, 0xEA, 0x7A, 0xD2, 0x39, 0x70, 0x97, 0x57, 0x0A,
        0x54, 0x7D, 0x2D, 0xD8, 0x6D, 0x0D, 0xBA,
    };
    uint8_t raw[23] = { 20, 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        raw[5 + i] = (uint8_t)(id >> 8 * i);
        raw[12 + i] = (uint8_t)(reading >> 8 * i);
        raw[16 + i] = (uint8_t)((reading - 100) >> 8 * i);
    }
    raw[10] = leak ? 0x20 : 0;
    const uint16_t crc = signal_crc(raw, 21, 0x8005, 0xFFFF);
    raw[21] = (uint8_t)(crc >> 8);
    raw[22] = (uint8_t)crc;
    s->phase = signal_uniform(s);
    signal_bits(s, &k, 0xAAAAAAAA, 32);
    signal_bits(s, &k, 0xEC62EC62, 32);
    for (int i = 0; i < 23; i++) {
        signal_bits(s, &k, raw[i] ^ white[i], 8);
    }
    signal_bits(s, &k, 5, 4);
}

/* As the Airspy sends it: 8 samples in three words, or one in each half of a word.
 * Returns the bytes. */
static size_t signal_pack(const int16_t *in, size_t count, bool packed, uint32_t *w)
{
    size_t n = 0;
    for (size_t i = 0; i + 8 <= count; i += 8) {
        uint32_t e[8];
        for (int k = 0; k < 8; k++) {
            e[k] = (uint32_t)(in[i + (size_t)k] + 2048);
        }
        if (packed) {
            w[n++] = e[0] << 20 | e[1] << 8 | e[2] >> 4;
            w[n++] = (e[2] & 15) << 28 | e[3] << 16 | e[4] << 4 | e[5] >> 8;
            w[n++] = (e[5] & 255) << 24 | e[6] << 12 | e[7];
        } else {
            for (int k = 0; k < 8; k += 2) {
                w[n++] = e[k] | e[k + 1] << 16;
            }
        }
    }
    return n * 4;
}

/* As the RTL-SDR sends it. */
static size_t signal_pack_iq8(const int16_t *in, size_t count, uint8_t *out)
{
    for (size_t i = 0; i < count; i++) {
        const long v = lrint(127.5 + in[i] * (127.5 / 2048));
        out[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    return count;
}

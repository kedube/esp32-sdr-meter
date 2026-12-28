/* SPDX-License-Identifier: Apache-2.0
 *
 * Written from EN 13757-4 facts as published in TI AN067 (SWRA234), TI SWRA522
 * and the OMS specification. */
#include "fsk.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI_F 3.14159265f
#define SYNC_CHIPS 16
#define SYNC_LEN FSK_SYNC_LEN

/* Relative to the chip rate. Radios may be off by some 25 kHz each. */
#define PER_CHIP(cycles) ((cycles) * 65536.0f / FSK_SPC)
#define OFFSET_MAX PER_CHIP(0.9f)
#define QUALITY_MIN 0.7f
#define QUALITY_WORTH 0.55f /* a closer look */

void fsk_init(fsk_t *d, uint16_t sync, float least, float scale)
{
    d->sync = sync;
    d->least = least;
    d->scale = scale / 4096;
    memset(&d->front, 0, sizeof(d->front));
    d->in_count = 0;
    d->head = d->searched = 0;
    d->ring[0] = 0;
    d->best = 0;
    d->best_wait = 0;
    d->noise = 0;
    memset(d->rx, 0, sizeof(d->rx));

    /* Hamming-windowed sinc, half gain at 1.4 times the chip rate. The sum is 4096. */
    float h[FSK_TAPS], sum = 0;
    const float cutoff = 1.4f / (FSK_SPC * FSK_DECIM);
    for (int i = 0; i < FSK_TAPS; i++) {
        float x = (float)i - (FSK_TAPS - 1) / 2.0f;
        float sinc = x == 0 ? 2 * cutoff : sinf(2 * PI_F * cutoff * x) / (PI_F * x);
        h[i] = sinc * (0.54f - 0.46f * cosf(2 * PI_F * (float)i / (FSK_TAPS - 1)));
        sum += h[i];
    }
    for (int i = 0; i <= FSK_TAPS / 2; i++) {
        d->taps[i] = (int32_t)lroundf(h[i] / sum * 4096);
    }
}

uint16_t fsk_crc(const uint8_t *data, size_t len)
{
    uint16_t crc = 0;
    while (len--) {
        crc ^= (uint16_t)(*data++ << 8);
        for (int i = 0; i < 8; i++) {
            crc = (uint16_t)(crc & 0x8000 ? (crc << 1) ^ 0x3D65 : crc << 1);
        }
    }
    return (uint16_t)~crc;
}

/* -------------------------------------------------------------------- chips */

static inline float turned(const fsk_t *d, uint64_t from, uint64_t to)
{
    return (float)(int32_t)((uint32_t)d->ring[to & FSK_MASK] - (uint32_t)d->ring[from & FSK_MASK]);
}

static float sum_at(const fsk_t *d, uint64_t base, float t)
{
    uint32_t whole = (uint32_t)t;
    return turned(d, base, base + whole) + (t - (float)whole) * turned(d, base + whole, base + whole + 1);
}

static void go_on(fsk_t *d, int index)
{
    fsk_rx_t *r = &d->rx[index];
    while (r->on && d->head > r->base + (uint32_t)(r->t + 1.6f * r->length) + 2) {
        const float dc = 0.5f * (r->one + r->zero), swing = r->one - r->zero;
        float c = (sum_at(d, r->base, r->t + r->length) - sum_at(d, r->base, r->t)) / r->length - dc;
        /* Where the frequency changes, the time from half a chip before to half a chip
         * after it is divided evenly, unless the clock is off. */
        if ((c > 0) != (r->prev > 0)) {
            const float half = 0.5f * r->length;
            float late = (sum_at(d, r->base, r->t + half) - sum_at(d, r->base, r->t - half) - dc * r->length) / swing;
            if (c < 0) {
                late = -late;
            }
            late = late > 1 ? 1 : late < -1 ? -1 : late;
            r->t -= 0.12f * late;
            r->length -= 0.004f * late;
            r->length = r->length > 1.14f * FSK_SPC ? 1.14f * FSK_SPC : r->length < 0.88f * FSK_SPC ? 0.88f * FSK_SPC : r->length;
        }
        float *level = c > 0 ? &r->one : &r->zero;
        *level += (c + dc - *level) / 32;
        r->prev = c;
        r->t += r->length;
        if (r->t > 1024) { /* small numbers keep floats exact */
            r->base += 512;
            r->t -= 512;
        }
        r->on = d->chip(d->ctx, index, r->sign > 0 ? c : -c);
    }
}

/* The 16 symbols of "3 of 6" code: three ones among six chips. */
static const uint8_t SYMBOLS[16] = {
    0x16, 0x0D, 0x0E, 0x0B, 0x1C, 0x19, 0x1A, 0x13, 0x2C, 0x25, 0x26, 0x23, 0x34, 0x31, 0x32, 0x29,
};

static unsigned nibble(const float *chips, int *damaged)
{
    unsigned best = 0, seen = 0;
    float most = -INFINITY;
    for (int i = 0; i < 6; i++) {
        seen = seen << 1 | (chips[i] > 0);
    }
    for (unsigned v = 0; v < 16; v++) {
        float sum = 0;
        for (int i = 0; i < 6; i++) {
            sum += SYMBOLS[v] >> (5 - i) & 1 ? chips[i] : 0;
        }
        if (sum > most) {
            most = sum;
            best = v;
        }
    }
    *damaged += SYMBOLS[best] != seen;
    return best;
}

uint8_t fsk_byte_3of6(const float chips[12], int *damaged)
{
    unsigned high = nibble(chips, damaged);
    return (uint8_t)(high << 4 | nibble(chips + 6, damaged));
}

/* ------------------------------------------------------------------- search */

/* The clock of a meter may be off by up to 10 %. So the search looks for chips of three
 * lengths, and the closer look then goes on in these steps. */
#define LENGTH(l) (FSK_SPC * (1 + 0.025f * (float)(l)))
#define LENGTHS_APART 3
/* Where chip `k` of the sync word starts if the middle of the word is at MIDDLE. */
#define MIDDLE (FSK_SEARCH / 2)
#define CHIP_AT(k, l) (MIDDLE + (((k) - SYNC_CHIPS / 2) * FSK_SPC * (40 + (l)) + (40 * FSK_SEARCH + 20)) / 40 - FSK_SEARCH)

/* How far the chips of the sync word and before it deviate on average if a chip is `length`
 * outputs long, `middle` being the middle of the word. The chips before it change every time. */
#define BEFORE 16
static float fit(const fsk_t *d, uint64_t base, float middle, float length)
{
    float t = middle - (SYNC_CHIPS / 2 + BEFORE) * length, last = sum_at(d, base, t), sum = 0;
    for (int k = -BEFORE; k < SYNC_CHIPS; k++) {
        const bool one = k < 0 ? ((d->sync >> (SYNC_CHIPS - 1)) ^ (unsigned)k) & 1 : d->sync >> (SYNC_CHIPS - 1 - k) & 1;
        const float now = sum_at(d, base, t += length);
        sum += one ? now - last : last - now;
        last = now;
    }
    return sum / length;
}

/* 1 if all chips of the sync word deviate about as much, as in a signal. In noise they do not. */
static float quality_of(const fsk_t *d, uint64_t base, float from, float length, float dc, float *corr)
{
    float spread = 0, last = sum_at(d, base, from);
    *corr = 0;
    for (int k = 0; k < SYNC_CHIPS; k++) {
        const float now = sum_at(d, base, from += length), c = now - last - dc * length;
        *corr += d->sync >> (SYNC_CHIPS - 1 - k) & 1 ? c : -c;
        spread += c * c;
        last = now;
    }
    return *corr * *corr / (SYNC_CHIPS * spread);
}

/* The same in whole outputs, which is less work. */
static float quick_quality(const int32_t *ring, int l, float corr, float dc)
{
    float spread = 0;
    for (int k = 0; k < SYNC_CHIPS; k++) {
        const int from = CHIP_AT(k, l), to = CHIP_AT(k + 1, l);
        const float c = (float)(int32_t)((uint32_t)ring[to] - (uint32_t)ring[from]) - dc * (float)(to - from);
        spread += c * c;
    }
    return corr * corr / (SYNC_CHIPS * spread);
}

/* The search found `corr` at output `at` with chips of LENGTH(l). Noise gets here thousands
 * of times per second. */
static void start(fsk_t *d, uint64_t at, int l, float corr)
{
    const uint32_t early = SYNC_LEN * 3 / 2;
    if (at < early) {
        return;
    }
    const int32_t *ring = d->ring + (at & FSK_MASK);
    const int first = CHIP_AT(0, l), after = CHIP_AT(SYNC_CHIPS, l);
    float dc = (float)(int32_t)((uint32_t)ring[after] - (uint32_t)ring[first]) / (float)(after - first);
    if (fabsf(dc) > OFFSET_MAX || quick_quality(ring, l, corr, dc) < QUALITY_WORTH) {
        return;
    }
    /* Step by step to the length of a chip and the place that fit best. */
    const uint64_t base = at - early;
    const float sign = corr > 0 ? 1 : -1;
    const float middle = (float)(early + MIDDLE);
    int m = 0;
    float most = sign * fit(d, base, middle, LENGTH(l));
    for (int round = 0; round < 4; round++) {
        const int from_l = l, from_m = m;
        for (int step = -1; step <= 1; step += 2) {
            const int try_l = from_l + (round & 1 ? 0 : step), try_m = from_m + (round & 1 ? step : 0);
            const float now = sign * fit(d, base, middle + 0.5f * (float)try_m, LENGTH(try_l));
            if (now > most) {
                most = now;
                l = try_l;
                m = try_m;
            }
        }
    }
    const float length = LENGTH(l), from = middle + 0.5f * (float)m - SYNC_CHIPS / 2 * length;
    const float end = from + SYNC_CHIPS * length;
    dc = (sum_at(d, base, end) - sum_at(d, base, from)) / (end - from);
    const float quality = quality_of(d, base, from, length, dc, &corr);
    if (quality < QUALITY_MIN) {
        return;
    }
    int index = 0;
    for (int i = 0; i < FSK_RECEIVERS; i++) {
        if (!d->rx[i].on) {
            index = i;
            break;
        }
        if (d->rx[i].quality < d->rx[index].quality) {
            index = i;
        }
    }
    fsk_rx_t *r = &d->rx[index];
    if (r->on && (r->sure || r->quality >= quality)) {
        return;
    }
    const float deviation = fabsf(corr) / (end - from), last = (d->sync & 1) ? corr : -corr;
    *r = (fsk_rx_t) {
        .on = true, .sign = corr > 0 ? 1 : -1, .base = base, .t = end, .length = length,
        .one = dc + deviation, .zero = dc - deviation, .prev = last,
        .quality = quality, .offset = dc, .power = d->front.power,
    };
    d->begin(d->ctx, index);
}

/* `sync` and `l` are constants wherever this is used, so the compiler leaves nothing but a few
 * additions of the loop. Both words have as many ones as zeros, which cancels an offset. */
static inline __attribute__((always_inline)) int32_t correlate(const int32_t *ring, const uint32_t sync, const int l)
{
    uint32_t sum = 0;
    int before = 0;
#pragma GCC unroll 17
    for (int k = 0; k <= SYNC_CHIPS; k++) {
        int now = k == SYNC_CHIPS ? 0 : (sync >> (SYNC_CHIPS - 1 - k) & 1) ? 1 : -1;
        if (now != before) {
            sum += (uint32_t)(before - now) * (uint32_t)ring[CHIP_AT(k, l)];
        }
        before = now;
    }
    return (int32_t)sum;
}

/* Looks at every second output, which is enough: a chip has five. */
#define SEARCH_STEP 2u
#define SEARCH_WAIT 3u /* steps in which a better match may follow */
static inline __attribute__((always_inline)) void search(fsk_t *d, const uint32_t sync)
{
    const int32_t limit = (int32_t)(PER_CHIP(d->least) * SYNC_LEN);
    memcpy(d->ring + FSK_RING, d->ring, FSK_SEARCH * sizeof(d->ring[0]));
    while (d->searched + FSK_SEARCH < d->head) {
        const uint32_t at = (uint32_t)d->searched & FSK_MASK;
        const uint64_t ready = d->head - d->searched - FSK_SEARCH;
        const uint32_t count = ready < FSK_RING - at ? (uint32_t)ready : FSK_RING - at;
        const int32_t *ring = d->ring + at;
        int32_t best = d->best, most = best ? abs(best) : limit;
        uint32_t wait = d->best_wait, n;
        for (n = 0; n < count; n += SEARCH_STEP) {
            const int32_t c[3] = {
                correlate(ring + n, sync, -LENGTHS_APART), correlate(ring + n, sync, 0), correlate(ring + n, sync, LENGTHS_APART),
            };
#pragma GCC unroll 3
            for (int i = 0; i < 3; i++) {
                const int32_t size = c[i] < 0 ? -c[i] : c[i];
                if (size > most) {
                    most = size;
                    best = c[i];
                    d->best_length = (i - 1) * LENGTHS_APART;
                    wait = SEARCH_WAIT;
                }
            }
            if (wait && !--wait) {
                start(d, d->searched + n - (SEARCH_WAIT - 1) * SEARCH_STEP, d->best_length, (float)best);
                best = 0;
                most = limit;
            }
        }
        d->searched += n;
        d->best = best;
        d->best_wait = wait;
    }
}

void fsk_look(fsk_t *d)
{
    d->sync == FSK_SYNC_ORION ? search(d, FSK_SYNC_ORION) : search(d, FSK_SYNC_WMBUS);
    /* Falls fast and rises slowly, so signals hardly raise it. */
    const float power = d->front.power;
    d->noise += (power - d->noise) * (d->noise <= 0 ? 1 : power < d->noise ? 1.0f / 16 : 1.0f / 1024);
    for (int i = 0; i < FSK_RECEIVERS; i++) {
        go_on(d, i);
    }
}

float fsk_snr_db(const fsk_t *d, const fsk_rx_t *rx)
{
    float ratio = d->noise > 0 ? rx->power / d->noise - 1 : 1e6f;
    return ratio > 1e-3f ? 10 * log10f(ratio) : -30;
}

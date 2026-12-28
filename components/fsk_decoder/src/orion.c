/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Written from the descriptions of the two formats that the rtl_433 project has published.
 *
 * Classic ORION: 100 kchips/s, sync word 0x543D and "3 of 6" code like wireless M-Bus,
 *   serial number (3 bytes), flags, reading (3), flags, checksum (2).
 * ORION Endpoint: 100 or 200 kbit/s, sync word 0xEC62 twice, whitened,
 *   length (20), 4 zeros, serial number (4), 3 bytes of flags with one for a leak,
 *   reading (4), daily reading (4), 1 byte, checksum (2). Lowest byte first.
 */
#include "orion.h"

#include <math.h>
#include <string.h>
#include "fsk.h"

#define FFT 1024u
#define TURN 1024u          /* entries of a full circle */
#define CHUNK 512u
#define SPAN_HZ 160000.0f   /* that a transmission takes up */
#define EDGE_HZ 250000.0f   /* the Airspy hears nothing useful at the ends of its band */
#define STEP 256u           /* outputs of fsk.c between two looks */
#define CLASSIC_LEN 10
#define ENDPOINT_LEN 23
/* Bursts are measured in bins of 4 us. */
#define SHORTEST (900 / 4)
#define LONGEST (4000 / 4)
#define BEFORE (1200 / 4)   /* for getting to know the noise */
#define AFTER (200 / 4)
#define LONGEST_CHIPS 300u  /* a message with its preamble */
#define TAIL (FSK_DECIM * 80u) /* I and Q after the end, so that the last byte is complete */

typedef struct {
    float    soft[12];
    uint32_t bits;
    int      waiting;       /* chips that are not in `raw` yet */
    int      count, damaged;
    uint8_t  raw[ORION_RAW_MAX];
} packet_t;

typedef struct {
    fsk_t   fsk;
    packet_t rx[FSK_RECEIVERS];
    bool    endpoint;
    orion_message_t *out;
    bool    found;

    int16_t circle[TURN];   /* a cosine, up to 32767 */
    float   re[FFT], im[FFT];
    float   noise[FFT / 2], signal[FFT / 2];
    int16_t chunk[CHUNK];
} work_t;

bool orion_find_piece(uint64_t start, uint32_t bins, uint32_t length, uint32_t bin, orion_piece_t *out)
{
    if (length < SHORTEST || length > LONGEST) {
        return false;
    }
    const uint32_t before = start > BEFORE ? BEFORE : (uint32_t)start;
    *out = (orion_piece_t) { (start - before) * bin, before * bin, (before + bins + AFTER) * bin };
    return before > 0;
}

size_t orion_size(void)
{
    return sizeof(work_t);
}

static inline int32_t cosine(const work_t *w, uint32_t at)
{
    return w->circle[at % TURN];
}

/* ------------------------------------------------------------------ frames */

/* What the TI radio chip mixes into the data, so that it changes often enough. */
static void unwhiten(uint8_t *data, int len)
{
    uint16_t state = 0x1FF;
    for (int i = 0; i < len; i++) {
        data[i] ^= (uint8_t)state;
        for (int k = 0; k < 8; k++) {
            state = (uint16_t)(state >> 1 | ((state ^ state >> 5) & 1) << 8);
        }
    }
}

static uint16_t crc_8005(const uint8_t *data, int len)
{
    uint16_t crc = 0xFFFF;
    while (len--) {
        crc ^= (uint16_t)(*data++ << 8);
        for (int i = 0; i < 8; i++) {
            crc = (uint16_t)(crc & 0x8000 ? (crc << 1) ^ 0x8005 : crc << 1);
        }
    }
    return crc;
}

static uint32_t le(const uint8_t *data, int len)
{
    uint32_t v = 0;
    while (len--) {
        v = v << 8 | data[len];
    }
    return v;
}

static bool read_classic(const uint8_t *raw, orion_message_t *m)
{
    const uint16_t crc = fsk_crc(raw, 8);
    if (raw[8] != crc >> 8 || raw[9] != (crc & 0xFF)) {
        return false;
    }
    m->id = le(raw, 3);
    m->flags = raw[3];
    m->reading = le(raw + 4, 3);
    return m->id != 0;
}

static bool read_endpoint(uint8_t *raw, orion_message_t *m)
{
    unwhiten(raw, ENDPOINT_LEN);
    if (raw[0] != ENDPOINT_LEN - 3 || crc_8005(raw, ENDPOINT_LEN)) {
        return false;
    }
    m->id = le(raw + 5, 4);
    m->flags = raw[10];
    m->leak = raw[10] & 0x20;
    m->reading = le(raw + 12, 4);
    m->daily = le(raw + 16, 4);
    return m->id != 0;
}

static void on_begin(void *ctx, int index)
{
    work_t *w = ctx;
    memset(&w->rx[index], 0, sizeof(w->rx[index]));
}

static bool on_chip(void *ctx, int index, float chip)
{
    work_t *w = ctx;
    packet_t *r = &w->rx[index];
    if (w->found) {
        return false;
    }
    if (w->endpoint) {
        r->bits = r->bits << 1 | (chip > 0);
        if (++r->waiting < 16) { /* always one byte behind, because of the next lines */
            return true;
        }
        if (!r->count && __builtin_popcount((r->bits ^ FSK_SYNC_ORION) & 0xFFFF) <= 2) {
            r->waiting = 0; /* so this has started at the first of the two sync words */
            return true;
        }
        r->raw[r->count++] = (uint8_t)(r->bits >> 8);
        r->waiting = 8;
    } else {
        r->soft[r->waiting++] = chip;
        if (r->waiting < 12) {
            return true;
        }
        r->waiting = 0;
        r->raw[r->count++] = fsk_byte_3of6(r->soft, &r->damaged);
    }
    const int len = w->endpoint ? ENDPOINT_LEN : CLASSIC_LEN;
    if (r->count < len) {
        return r->damaged <= 3;
    }
    orion_message_t m = { .endpoint = w->endpoint, .raw_len = (uint8_t)len };
    if (w->endpoint ? read_endpoint(r->raw, &m) : read_classic(r->raw, &m)) {
        memcpy(m.raw, r->raw, (size_t)len);
        m.offset_hz = (int32_t)lroundf(w->fsk.rx[index].offset); /* for now, see try_channel() */
        *w->out = m;
        w->found = true;
    }
    return false;
}

/* ----------------------------------------------------------------- channel */

static void fft(float *re, float *im, const work_t *w)
{
    for (uint32_t i = 1, j = 0; i < FFT; i++) {
        uint32_t bit = FFT >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (uint32_t len = 2; len <= FFT; len <<= 1) {
        for (uint32_t k = 0; k < len / 2; k++) {
            const float c = (float)cosine(w, k * (TURN / len)) / 32767, s = (float)cosine(w, k * (TURN / len) + TURN / 4) / 32767;
            for (uint32_t i = k; i < FFT; i += len) {
                const uint32_t o = i + len / 2;
                const float x = re[o] * c - im[o] * s, y = re[o] * s + im[o] * c;
                re[o] = re[i] - x; im[o] = im[i] - y;
                re[i] += x; im[i] += y;
            }
        }
    }
}

/* Mean power in each bin of up to 8 stretches between `from` and `to`. */
static void spectrum(work_t *w, orion_read_t read, void *ctx, uint32_t from, uint32_t to, float *power)
{
    memset(power, 0, FFT / 2 * sizeof(*power));
    uint32_t pairs = (to - from) / (2 * FFT);
    pairs = pairs > 4 ? 4 : pairs;
    const uint32_t step = pairs ? (to - from) / pairs : 0;
    for (uint32_t p = 0; p < pairs; p++) {
        /* Two stretches of real numbers in one go: their sum of powers is easy to tell. */
        for (int half = 0; half < 2; half++) {
            float *part = half ? w->im : w->re;
            for (uint32_t i = 0; i < FFT; i += CHUNK) {
                read(ctx, from + p * step + (uint32_t)half * FFT + i, w->chunk, CHUNK);
                for (uint32_t k = 0; k < CHUNK; k++) {
                    part[i + k] = (float)w->chunk[k] * (float)(32767 - cosine(w, (i + k) * (TURN / FFT))); /* Hann */
                }
            }
        }
        fft(w->re, w->im, w);
        for (uint32_t k = 1; k < FFT / 2; k++) {
            const uint32_t m = FFT - k;
            power[k] += (w->re[k] * w->re[k] + w->im[k] * w->im[k] + w->re[m] * w->re[m] + w->im[m] * w->im[m]) / (float)pairs;
        }
    }
}

typedef struct {
    float freq;  /* in cycles per sample */
    float more;  /* power that was not there before the signal */
    float snr_db;
} channel_t;

/* The channel that gained the most power, leaving out what is near `other`. */
static channel_t find_channel(const work_t *w, uint32_t adc_rate, const channel_t *other)
{
    const float bin = (float)adc_rate / FFT;
    const uint32_t span = (uint32_t)(SPAN_HZ / bin), edge = (uint32_t)(EDGE_HZ / bin);
    channel_t best = { 0 };
    for (uint32_t from = edge; from + span + edge < FFT / 2; from++) {
        float more = 0, weighted = 0, noise = 0;
        for (uint32_t k = from; k < from + span; k++) {
            const float gain = w->signal[k] > w->noise[k] ? w->signal[k] - w->noise[k] : 0;
            more += gain;
            weighted += gain * (float)k;
            noise += w->noise[k];
        }
        const float freq = more > 0 ? weighted / more / FFT : 0;
        if (more > best.more && !(other && fabsf(freq - other->freq) * (float)adc_rate < SPAN_HZ)) {
            best = (channel_t) { freq, more, 10 * log10f(more / (noise + 1e-3f) + 1e-6f) };
        }
    }
    return best;
}

/* Moves the channel to zero and brings the rate down to 15 times that of the chips. */
static void load(work_t *w, uint32_t adc_rate, orion_read_t read, void *ctx, uint32_t from, uint32_t to, float freq, uint32_t chip_rate)
{
    const uint32_t sums = adc_rate / (chip_rate * FSK_SPC * FSK_DECIM);
    const uint32_t step = (uint32_t)(freq * 4294967296.0f);
    uint32_t turn = 0, n = 0;
    int32_t i = 0, q = 0;
    for (uint32_t at = from; at < to; at += CHUNK) {
        const uint32_t count = to - at < CHUNK ? to - at : CHUNK;
        read(ctx, at, w->chunk, count);
        for (uint32_t k = 0; k < count; k++, turn += step) {
            const uint32_t angle = turn >> 22; /* TURN entries */
            i += w->chunk[k] * cosine(w, angle) >> 13; /* 13, not 15: two more bits */
            q += w->chunk[k] * cosine(w, angle + TURN / 4) >> 13;
            if (++n == sums) {
                fsk_push(&w->fsk, i / (int32_t)sums, q / (int32_t)sums);
                i = q = 0;
                n = 0;
            }
        }
    }
    for (uint32_t k = 0; k < TAIL; k++) {
        fsk_push(&w->fsk, 0, 0);
    }
}

/* Looks for one kind of message in what load() has left in the ring. */
static bool try_sync(work_t *w, uint16_t sync)
{
    w->fsk.sync = sync;
    w->fsk.searched = 0;
    w->endpoint = sync == FSK_SYNC_ORION;
    memset(w->fsk.rx, 0, sizeof(w->fsk.rx));
    w->fsk.best = 0;
    w->fsk.best_wait = 0;
    /* Step by step, so that the few receivers are not all taken by wrong starts. */
    const uint64_t end = w->fsk.head;
    for (uint64_t head = STEP; !w->found && head < end + STEP; head += STEP) {
        w->fsk.head = head < end ? head : end;
        fsk_look(&w->fsk);
    }
    w->fsk.head = end;
    return w->found;
}

static bool try_channel(work_t *w, uint32_t adc_rate, orion_read_t read, void *ctx, uint32_t from, uint32_t to, const channel_t *channel)
{
    for (uint32_t rate = 100000; rate <= 200000; rate += 100000) {
        /* What fits the ring of fsk.c at a time, with the longest message in the overlap. */
        const uint32_t output = adc_rate / (rate * FSK_SPC);
        const uint32_t window = (FSK_RING - 64) * output, overlap = LONGEST_CHIPS * FSK_SPC * output;
        for (uint32_t at = from; at == from || at + overlap < to; at += window - overlap) {
            fsk_init(&w->fsk, FSK_SYNC_ORION, 22000.0f / (float)rate, 1.0f / 8192);
            load(w, adc_rate, read, ctx, at, to - at > window ? at + window : to, channel->freq, rate);
            if (try_sync(w, FSK_SYNC_ORION) || (rate == 100000 && try_sync(w, FSK_SYNC_WMBUS))) {
                const float hz = (float)rate * FSK_SPC / 65536;
                w->out->snr_db = channel->snr_db;
                w->out->offset_hz = (int32_t)((channel->freq - 0.25f) * (float)adc_rate + (float)w->out->offset_hz * hz);
                return true;
            }
        }
    }
    return false;
}

bool orion_decode(void *mem, uint32_t adc_rate, orion_read_t read, void *ctx, uint32_t quiet, uint32_t count, orion_message_t *out)
{
    if (!mem || (adc_rate != 6000000 && adc_rate != 12000000) || quiet >= count) {
        return false;
    }
    work_t *w = mem;
    w->found = false;
    w->out = out;
    w->fsk.begin = on_begin;
    w->fsk.chip = on_chip;
    w->fsk.ctx = w;
    for (uint32_t i = 0; i < TURN; i++) {
        w->circle[i] = (int16_t)lroundf(32767 * cosf(2 * 3.14159265f * (float)i / TURN));
    }

    spectrum(w, read, ctx, 0, quiet, w->noise);
    spectrum(w, read, ctx, quiet, count, w->signal);
    /* A little earlier: the burst is only noticed once it is loud. */
    const uint32_t early = adc_rate / 4000, from = quiet > early ? quiet - early : 0;
    const channel_t first = find_channel(w, adc_rate, NULL);
    if (first.more <= 0 || try_channel(w, adc_rate, read, ctx, from, count, &first)) {
        return w->found;
    }
    const channel_t second = find_channel(w, adc_rate, &first);
    return second.more > 0.3f * first.more && try_channel(w, adc_rate, read, ctx, from, count, &second);
}

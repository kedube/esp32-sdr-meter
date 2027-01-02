/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Written from EN 13757-4 facts as published in TI AN067 (SWRA234), TI SWRA522
 * and the OMS specification.
 *
 * The channel is in the middle of what the Airspy sends, a quarter of the sample rate.
 * Multiplying by 1, -j, -1, j moves it to zero without any multiplication, and sums of
 * 8 (or 4) samples bring the rate down to 1.5 MS/s. fsk.c does the rest.
 *
 * An RTL-SDR sends I and Q with the channel at zero already, at 2.4 MS/s. That is 24 pairs
 * for 5 outputs of the low-pass, so there is one set of taps for each of the 5. (It could
 * send 1.5 MS/s, but then hears what is sent 1.5 MHz away almost as well.)
 *
 * Mode T sends "3 of 6" code. Mode C sends plain bits after 16 more chips that also tell
 * how the checksums are arranged: format A has one after the first 10 bytes and after
 * every 16 more, format B has one after up to 126 bytes and one at the end.
 */
#include "wmbus_radio.h"

#include <math.h>
#include <string.h>
#include "fsk.h"

#define LEAST_DEVIATION 0.22f /* of the chip rate; the standard asks for 0.5 */
#define RAW_MAX 290      /* a frame in format A with its checksums */
#define HEADER 10        /* bytes up to and with the address */
#define MODE_C_A 0x54CDu
#define MODE_C_B 0x543Du
#define BATCH 512u       /* outputs of fsk.c between two looks */
#define BLOCK_WORDS 12   /* 24 samples, if each has 16 bits */
#define IQ_PAIRS 24      /* in a group, and also the length of the low-pass: one chip */
#define IQ_OUTPUTS 5

typedef struct {
    char     mode, format;  /* 0: not known yet */
    float    soft[16];
    int      soft_count;
    uint32_t head;
    int      damaged;       /* symbols that are not in the code */
    int      count, need;   /* bytes so far, and in the whole frame */
    uint8_t  raw[RAW_MAX];
} frame_t;

struct wmbus_radio {
    fsk_t fsk;
    frame_t rx[FSK_RECEIVERS];
    wmbus_frame_cb_t cb;
    void *ctx;
    wmbus_frame_t out;
    unsigned words;         /* in a group of 8 samples */
    bool fast;              /* 12 MS/s */
    uint32_t rest[BLOCK_WORDS], rest_words; /* the start of a block */

    bool iq;                /* from an RTL-SDR: uses these instead */
    int16_t taps[IQ_OUTPUTS][IQ_PAIRS];
    int32_t zero[IQ_OUTPUTS]; /* what an output is without a signal */
    uint8_t edge[2 * WMBUS_RADIO_IQ8_GROUP]; /* the group before, and room for the next one */

    wmbus_radio_stats_t stats;
    uint64_t square_sum, sum;
    uint32_t seen, clipped;
};

size_t wmbus_radio_size(void)
{
    return sizeof(wmbus_radio_t);
}

/* ------------------------------------------------------------------ frames */

static bool crc_ok(const uint8_t *data, int len)
{
    uint16_t crc = fsk_crc(data, (size_t)len);
    return data[len] == crc >> 8 && data[len + 1] == (crc & 0xFF);
}

/* Bytes in the whole frame, or 0 if there is no such frame. */
static int whole_frame(char format, uint8_t length)
{
    if (format == 'A') {
        return length < HEADER - 1 ? 0 : length + 1 + 2 * (1 + (length + 1 - HEADER + 15) / 16);
    }
    return length < HEADER + 1 ? 0 : length + 1; /* counts its checksums */
}

/* Copies the bytes of `raw` that are proven right, without checksums. */
static int without_checksums(const frame_t *f, int proven, uint8_t *out)
{
    int len = 0;
    for (int pos = 0, block; pos < proven; pos += block) {
        const int longest = f->format == 'B' ? 128 : pos ? 18 : HEADER + 2;
        block = proven - pos < longest ? proven - pos : longest;
        memcpy(out + len, f->raw + pos, (size_t)(block - 2));
        len += block - 2;
    }
    return len;
}

static void report(wmbus_radio_t *d, int index, bool ok, int proven)
{
    const frame_t *f = &d->rx[index];
    const fsk_rx_t *rx = &d->fsk.rx[index];
    wmbus_frame_t *out = &d->out;
    out->mode = f->mode;
    out->format = f->format;
    out->ok = ok;
    out->len = (uint16_t)without_checksums(f, proven, out->data);
    if (ok) {
        out->data[0] = (uint8_t)(out->len - 1); /* the same for both formats */
        d->stats.frames_t += f->mode == 'T';
        d->stats.frames_c += f->mode == 'C';
    }
    out->snr_db = fsk_snr_db(&d->fsk, rx);
    out->offset_khz = rx->offset * (100.0f * FSK_SPC / 65536);
    d->cb(out, d->ctx);
}

/* Returns false when the frame is over. */
static bool take_byte(wmbus_radio_t *d, int index, uint8_t byte)
{
    frame_t *f = &d->rx[index];
    f->raw[f->count++] = byte;
    if (f->count == 1) {
        f->need = whole_frame(f->format, byte);
        return f->need != 0;
    }
    const bool last = f->count == f->need;
    int block = 0; /* length of the one that ends here, with its checksum */
    if (f->format == 'A') {
        const int more = f->count - (HEADER + 2);
        block = more == 0 ? f->count : more > 0 && (last || more % 18 == 0) ? (more - 1) % 18 + 1 : 0;
    } else if (last || f->count == 128) {
        block = (f->count - 1) % 128 + 1;
    }
    if (!block) {
        return true;
    }
    const int before = f->count - block;
    if (block < 3 || !crc_ok(f->raw + before, block - 2)) {
        if (before) { /* the address is right, so it is worth a mention */
            report(d, index, false, before);
        }
        return false;
    }
    d->fsk.rx[index].sure = true;
    if (last) {
        report(d, index, true, f->count);
    }
    return !last;
}

static void on_begin(void *ctx, int index)
{
    wmbus_radio_t *d = ctx;
    frame_t *f = &d->rx[index];
    f->mode = f->format = 0;
    f->soft_count = f->damaged = f->count = f->need = 0;
    f->head = 0;
    d->stats.candidates++;
}

static bool on_chip(void *ctx, int index, float chip)
{
    wmbus_radio_t *d = ctx;
    frame_t *f = &d->rx[index];
    f->soft[f->soft_count++] = chip;
    if (!f->mode) {
        f->head = f->head << 1 | (chip > 0);
        if (f->soft_count < 16) {
            return true;
        }
        const bool a = __builtin_popcount((f->head ^ MODE_C_A) & 0xFFFF) <= 1;
        if (a || __builtin_popcount((f->head ^ MODE_C_B) & 0xFFFF) <= 1) {
            f->mode = 'C';
            f->format = a ? 'A' : 'B';
            f->soft_count = 0;
            return true;
        }
        f->mode = 'T';
        f->format = 'A';
        const uint8_t byte = fsk_byte_3of6(f->soft, &f->damaged);
        memmove(f->soft, f->soft + 12, 4 * sizeof(f->soft[0]));
        f->soft_count = 4;
        return take_byte(d, index, byte);
    }
    if (f->mode == 'T' && f->soft_count == 12) {
        f->soft_count = 0;
        const uint8_t byte = fsk_byte_3of6(f->soft, &f->damaged);
        /* Noise does not follow the code: give up early. */
        return !(f->count < HEADER && f->damaged > 6) && take_byte(d, index, byte);
    }
    if (f->mode == 'C' && f->soft_count == 8) {
        uint8_t byte = 0;
        for (int i = 0; i < 8; i++) {
            byte = (uint8_t)(byte << 1 | (f->soft[i] > 0));
        }
        f->soft_count = 0;
        return take_byte(d, index, byte);
    }
    return true;
}

/* ----------------------------------------------------------------- samples */

static inline __attribute__((always_inline)) void unpack8(const uint32_t *w, bool packed, int32_t s[8])
{
    if (packed) {
        const uint32_t a = w[0], b = w[1], c = w[2];
        s[0] = (int32_t)(a >> 20);
        s[1] = (int32_t)(a >> 8 & 0xFFF);
        s[2] = (int32_t)((a & 0xFF) << 4 | b >> 28);
        s[3] = (int32_t)(b >> 16 & 0xFFF);
        s[4] = (int32_t)(b >> 4 & 0xFFF);
        s[5] = (int32_t)((b & 0xF) << 8 | c >> 24);
        s[6] = (int32_t)(c >> 12 & 0xFFF);
        s[7] = (int32_t)(c & 0xFFF);
    } else {
        for (int i = 0; i < 4; i++) {
            s[2 * i] = (int32_t)(w[i] & 0xFFF);
            s[2 * i + 1] = (int32_t)(w[i] >> 16 & 0xFFF);
        }
    }
}

/* Blocks of 24 samples: one output of fsk.c at 12 MS/s, two at 6 MS/s. This runs for every
 * sample, so it works on copies that the compiler keeps in registers. The ADC's offset
 * cancels out: as many samples are added as subtracted. */
static inline __attribute__((always_inline)) void take_blocks(wmbus_radio_t *d, const uint32_t *w, size_t blocks, bool packed, bool fast)
{
    fsk_front_t front = d->fsk.front;
    int32_t taps[FSK_TAPS / 2 + 1];
    memcpy(taps, d->fsk.taps, sizeof(taps));
    const float scale = d->fsk.scale;
    uint64_t head = d->fsk.head;
    for (; blocks; blocks--) {
        int32_t i[6], q[6];
        for (int g = 0; g < 3; g++, w += packed ? 3 : 4) {
            int32_t s[8];
            unpack8(w, packed, s);
            if (fast) {
                i[g] = s[0] + s[4] - s[2] - s[6];
                q[g] = s[3] + s[7] - s[1] - s[5];
            } else {
                i[2 * g] = s[0] - s[2];
                q[2 * g] = s[3] - s[1];
                i[2 * g + 1] = s[4] - s[6];
                q[2 * g + 1] = s[7] - s[5];
            }
        }
        d->fsk.ring[++head & FSK_MASK] = fsk_front(&front, taps, scale, i, q);
        if (!fast) {
            d->fsk.ring[++head & FSK_MASK] = fsk_front(&front, taps, scale, i + 3, q + 3);
        }
    }
    d->fsk.head = head;
    d->fsk.front = front;
}

static void take(wmbus_radio_t *d, const uint32_t *w, size_t blocks)
{
    d->words == 3 ? d->fast ? take_blocks(d, w, blocks, true, true) : take_blocks(d, w, blocks, true, false)
                  : d->fast ? take_blocks(d, w, blocks, false, true) : take_blocks(d, w, blocks, false, false);
}

/* Level and clipping, from a few of the samples. */
static void inspect(wmbus_radio_t *d, const uint32_t *w, size_t groups)
{
    for (size_t g = 0; g < groups; g += 5) {
        const uint32_t *p = w + g * d->words;
        /* A quarter of a period apart in the middle of the band. */
        const uint32_t s[2] = {
            d->words == 3 ? p[0] >> 20 : p[0] & 0xFFF, d->words == 3 ? p[0] >> 8 & 0xFFF : p[0] >> 16 & 0xFFF,
        };
        for (int i = 0; i < 2; i++) {
            d->sum += s[i];
            d->square_sum += s[i] * s[i];
            d->clipped += s[i] - 2u >= 4092u;
        }
        d->seen += 2;
    }
}

/* `p` is the group before the first one of `groups`. */
static void take_iq8(wmbus_radio_t *d, const uint8_t *p, size_t groups)
{
    for (; groups; groups--, p += WMBUS_RADIO_IQ8_GROUP) {
        for (int o = 0; o < IQ_OUTPUTS; o++) {
            const int16_t *h = d->taps[o];
            const uint8_t *x = p + 2 * ((o + 1) * IQ_PAIRS / IQ_OUTPUTS);
            int32_t i = -d->zero[o], q = i;
            for (int k = 0; k < IQ_PAIRS; k++) {
                i += h[k] * x[2 * k];
                q += h[k] * x[2 * k + 1];
            }
            d->fsk.ring[++d->fsk.head & FSK_MASK] = fsk_step(&d->fsk.front, (float)i * d->fsk.scale, (float)q * d->fsk.scale);
        }
    }
}

static void process_iq8(wmbus_radio_t *d, const uint8_t *p, size_t bytes)
{
    size_t groups = bytes / WMBUS_RADIO_IQ8_GROUP;
    if (!groups) {
        return;
    }
    for (size_t g = 0; g < groups; g++) { /* level and clipping, from a few of the pairs */
        const int32_t i = p[g * WMBUS_RADIO_IQ8_GROUP], q = p[g * WMBUS_RADIO_IQ8_GROUP + 1];
        d->square_sum += (uint32_t)((2 * i - 255) * (2 * i - 255) + (2 * q - 255) * (2 * q - 255));
        d->clipped += (i == 0 || i == 255) + (q == 0 || q == 255);
    }
    d->seen += 2 * (uint32_t)groups;
    d->stats.samples += (uint64_t)groups * IQ_PAIRS;

    memcpy(d->edge + WMBUS_RADIO_IQ8_GROUP, p, WMBUS_RADIO_IQ8_GROUP);
    take_iq8(d, d->edge, 1);
    groups--;
    for (size_t n; groups; groups -= n, p += n * WMBUS_RADIO_IQ8_GROUP) {
        n = groups < BATCH / IQ_OUTPUTS ? groups : BATCH / IQ_OUTPUTS;
        take_iq8(d, p, n);
        fsk_look(&d->fsk);
    }
    memcpy(d->edge, p, WMBUS_RADIO_IQ8_GROUP);
    fsk_look(&d->fsk);
}

void wmbus_radio_process(wmbus_radio_t *d, const void *data, size_t bytes)
{
    if (d->iq) {
        process_iq8(d, data, bytes);
        return;
    }
    const uint32_t *w = data;
    const size_t groups = bytes / (d->words * 4);
    const uint32_t block = d->words * 3;
    size_t words = groups * d->words;
    inspect(d, w, groups);
    if (d->rest_words) {
        const size_t more = words < block - d->rest_words ? words : block - d->rest_words;
        memcpy(d->rest + d->rest_words, w, more * 4);
        d->rest_words += (uint32_t)more;
        w += more;
        words -= more;
        if (d->rest_words == block) {
            d->rest_words = 0;
            take(d, d->rest, 1);
            if (words < block) {
                fsk_look(&d->fsk);
            }
        }
    }
    const size_t batch = d->fast ? BATCH : BATCH / 2;
    for (size_t left = words / block, n; left; left -= n, w += n * block) {
        n = left < batch ? left : batch;
        take(d, w, n);
        fsk_look(&d->fsk);
    }
    if (words % block) {
        d->rest_words = (uint32_t)(words % block);
        memcpy(d->rest, w, d->rest_words * 4);
    }
    d->stats.samples += (uint64_t)groups * 8;
}

void wmbus_radio_get_stats(wmbus_radio_t *d, wmbus_radio_stats_t *out)
{
    if (d->seen) {
        const double mean = (double)d->sum / d->seen; /* I and Q: 0 */
        const double power = (double)d->square_sum / d->seen - mean * mean;
        /* Full-scale sine: 2048^2 / 2, or (I^2 + Q^2) / 2 = 255^2 / 2 */
        d->stats.level_dbfs = (float)(10 * log10(power / (d->iq ? 32512.5 : 2097152.0) + 1e-12));
        d->stats.clip_percent = 100.0f * (float)d->clipped / (float)d->seen;
    }
    d->sum = d->square_sum = 0;
    d->seen = d->clipped = 0;
    *out = d->stats;
}

static wmbus_radio_t *init(void *mem, wmbus_frame_cb_t cb, void *ctx)
{
    wmbus_radio_t *d = mem;
    memset(d, 0, sizeof(*d));
    d->cb = cb;
    d->ctx = ctx;
    d->fsk.begin = on_begin;
    d->fsk.chip = on_chip;
    d->fsk.ctx = d;
    return d;
}

wmbus_radio_t *wmbus_radio_init(void *mem, uint32_t adc_rate, bool packed, wmbus_frame_cb_t cb, void *ctx)
{
    if (!mem || (adc_rate != 6000000 && adc_rate != 12000000)) {
        return NULL;
    }
    wmbus_radio_t *d = init(mem, cb, ctx);
    d->words = packed ? 3 : 4;
    d->fast = adc_rate == 12000000;
    /* In a full-scale sine, half of the samples of a sum go to I, up to 2048 each. */
    fsk_init(&d->fsk, FSK_SYNC_WMBUS, LEAST_DEVIATION, 1.0f / (d->fast ? 8192 : 4096));
    return d;
}

wmbus_radio_t *wmbus_radio_init_iq8(void *mem, wmbus_frame_cb_t cb, void *ctx)
{
    if (!mem) {
        return NULL;
    }
    wmbus_radio_t *d = init(mem, cb, ctx);
    d->iq = true;
    memset(d->edge, 128, sizeof(d->edge));
    /* The same filter as in fsk_init(), with more and finer taps. Output `o` is in the middle
     * of its stretch, which starts at pair 4.8 * (o + 1), of which take_iq8() skips the whole ones. */
    for (int o = 0; o < IQ_OUTPUTS; o++) {
        const float skipped = (float)((o + 1) * IQ_PAIRS % IQ_OUTPUTS) / IQ_OUTPUTS;
        float h[IQ_PAIRS], sum = 0;
        for (int k = 0; k < IQ_PAIRS; k++) {
            const float x = ((float)k + 0.5f - skipped) / IQ_PAIRS - 0.5f; /* in chips */
            const float turn = 3.14159265f * x;
            h[k] = (x == 0 ? 2.8f : sinf(2.8f * turn) / turn) * (0.54f + 0.46f * cosf(2 * turn));
            sum += h[k];
        }
        for (int k = 0; k < IQ_PAIRS; k++) {
            d->taps[o][k] = (int16_t)lroundf(h[k] / sum * 4096);
            d->zero[o] += d->taps[o][k] * 255;
        }
        d->zero[o] /= 2; /* 127.5 times all taps */
    }
    fsk_init(&d->fsk, FSK_SYNC_WMBUS, LEAST_DEVIATION, 1.0f / 127.5f);
    return d;
}

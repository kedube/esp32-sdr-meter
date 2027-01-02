/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * What the receivers for frequency-keyed meters share.
 *
 *   I and Q at 15 samples per chip
 *   -> 15-tap low-pass, every third output : 5 samples per chip
 *   -> phase step per output, running sum  : the mean frequency of any stretch is
 *                                            the difference of two entries
 *   -> correlation with the sync word      : start, frequency offset and deviation
 *   -> chips, with timing and level tracking
 */
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FSK_DECIM 3
#define FSK_SPC 5         /* outputs per chip */
#define FSK_TAPS 15
#define FSK_LATER (FSK_TAPS / FSK_DECIM - 1)
#define FSK_RING 4096u    /* outputs, power of two: 8 ms at 100 kchips/s */
#define FSK_MASK (FSK_RING - 1u)
#define FSK_SYNC_LEN (16 * FSK_SPC)
#define FSK_SEARCH (FSK_SYNC_LEN + 10) /* with room for longer chips */
#define FSK_RECEIVERS 4   /* several candidates at a time, as noise looks like a start, too */

#define FSK_SYNC_WMBUS 0x543Du
#define FSK_SYNC_ORION 0xEC62u

/* A transmission being received. */
typedef struct {
    bool     on;
    bool     sure;        /* set by the user of this: not to be dropped for another one */
    int8_t   sign;        /* -1: the spectrum is mirrored */
    float    t, length;   /* start of the next chip relative to `base`, and its length */
    uint64_t base;
    float    one, zero;   /* levels */
    float    prev;        /* chip before */
    float    quality;     /* 1: all chips of the sync word deviate the same */
    float    offset;      /* from the middle of the channel, phase units per output */
    float    power;
} fsk_rx_t;

/* The low-pass and what follows it. Each input goes straight into the sums of all outputs
 * that it is a part of, so none has to be kept and loaded again. */
typedef struct {
    int32_t  i[FSK_LATER], q[FSK_LATER]; /* sums of the next outputs */
    float    last_i, last_q;
    float    power;
    int32_t  sum;            /* of the phase steps */
} fsk_front_t;

typedef struct {
    void (*begin)(void *ctx, int rx);
    /** One more chip; positive means 1. Returns false when it is over. */
    bool (*chip)(void *ctx, int rx, float chip);
    void *ctx;
    uint16_t sync;        /* one of FSK_SYNC_* */
    float    least;       /* deviation of a transmission, in parts of the chip rate */
    float    scale;       /* what makes 1.0 of a full-scale sine */

    fsk_front_t front;
    int32_t  taps[FSK_TAPS / 2 + 1]; /* the others are the same again */
    int32_t  in_i[FSK_DECIM], in_q[FSK_DECIM];
    uint32_t in_count;
    /* ring[n] = sum of the phase steps before output n. The start is there again after the
     * end while searching, so that a sync word is contiguous. */
    int32_t  ring[FSK_RING + FSK_SEARCH];
    uint64_t head;           /* outputs so far */
    uint64_t searched;
    int32_t  best;           /* the best match so far, 0: none */
    int      best_length;    /* see LENGTH() in fsk.c */
    uint32_t best_wait;
    float    noise;
    fsk_rx_t rx[FSK_RECEIVERS];
} fsk_t;

/** `cb` and what it stands for has to be set before. */
void fsk_init(fsk_t *d, uint16_t sync, float least, float scale);

/** Look for new transmissions and go on with those that were found. Call at least once in 1024 outputs. */
void fsk_look(fsk_t *d);

/** Power of a transmission compared to that of the noise. */
float fsk_snr_db(const fsk_t *d, const fsk_rx_t *rx);

/** The most likely byte for 12 chips in "3 of 6" code. Adds the number of damaged symbols. */
uint8_t fsk_byte_3of6(const float chips[12], int *damaged);

/** The checksum of EN 13757, which Badger uses, too. */
uint16_t fsk_crc(const uint8_t *data, size_t len);

/* Phase of (re, im), 65536 units per turn; at most 0.3 degrees wrong. */
static inline int32_t fsk_phase(float re, float im)
{
    const float ar = fabsf(re), ai = fabsf(im);
    const float big = ar > ai ? ar : ai, small = ar > ai ? ai : ar;
    if (big <= 0) {
        return 0;
    }
    const float q = small / big;
    float a = q * (0.97239411f + q * q * -0.19194795f) * 10430.378f;
    if (ai > ar) {
        a = 16384.0f - a;
    }
    if (re < 0) {
        a = 32768.0f - a;
    }
    return (int32_t)(im < 0 ? -a : a);
}

/* Adds three inputs to one of I and Q. Returns the output that is complete now. */
static inline __attribute__((always_inline)) int32_t fsk_low_pass(int32_t later[FSK_LATER], const int32_t *h, int32_t a, int32_t b, int32_t c)
{
    _Static_assert(FSK_TAPS == 15 && FSK_DECIM == 3, "written out for these");
    const int32_t b1 = h[1] * b, b4 = h[4] * b;
    const int32_t out = later[0] + h[2] * a + b1 + h[0] * c;
    later[0] = later[1] + h[5] * a + b4 + h[3] * c;
    later[1] = later[2] + h[6] * (a + c) + h[7] * b;
    later[2] = later[3] + h[3] * a + b4 + h[5] * c;
    later[3] = h[0] * a + b1 + h[2] * c;
    return out;
}

/** One output of the low-pass: returns the sum of the phase steps up to it. */
static inline __attribute__((always_inline)) int32_t fsk_step(fsk_front_t *f, float re, float im)
{
    f->sum = (int32_t)((uint32_t)f->sum + (uint32_t)fsk_phase(re * f->last_i + im * f->last_q, im * f->last_i - re * f->last_q));
    f->last_i = re;
    f->last_q = im;
    f->power += (re * re + im * im - f->power) * (1.0f / 64);
    return f->sum;
}

/** Three inputs, one output: returns the sum of the phase steps up to it. */
static inline __attribute__((always_inline)) int32_t fsk_front(fsk_front_t *f, const int32_t *taps, float scale, const int32_t i[3], const int32_t q[3])
{
    const float re = (float)fsk_low_pass(f->i, taps, i[0], i[1], i[2]) * scale;
    const float im = (float)fsk_low_pass(f->q, taps, q[0], q[1], q[2]) * scale;
    return fsk_step(f, re, im);
}

static inline void fsk_push(fsk_t *d, int32_t i, int32_t q)
{
    d->in_i[d->in_count] = i;
    d->in_q[d->in_count] = q;
    if (++d->in_count == FSK_DECIM) {
        d->in_count = 0;
        d->ring[++d->head & FSK_MASK] = fsk_front(&d->front, d->taps, d->scale, d->in_i, d->in_q);
    }
}

/* SPDX-License-Identifier: Apache-2.0
 *
 * Which frequencies and gains the automatic tuning tries, and which one is best.
 * No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TUNE_METERS 16
#define TUNE_TRIES 32
#define TUNE_VISITS 40

typedef struct {
    uint32_t freq_hz;
    uint8_t gain;
    bool too_strong;             /* distorted; never the best */
    float seconds;               /* how long it was listened to */
    uint32_t heard[TUNE_METERS]; /* messages of each meter in that time */
} tune_try_t;

typedef struct {
    uint32_t iq_rate;
    bool fixed;                   /* only try other gains */
    int meters;
    int phase;
    tune_try_t tries[TUNE_TRIES]; /* the first one is what was set before */
    int count;
    uint8_t visits[TUNE_VISITS];  /* tries to listen to, in this order; some more than once */
    int planned, done;
} tune_plan_t;

/** `meters` is 1 to TUNE_METERS. `fixed`: all of them use one known frequency. */
void tune_plan_init(tune_plan_t *p, uint32_t freq_hz, uint8_t gain, uint32_t iq_rate, int meters, bool fixed);

/** What to listen to next, or NULL at the end. Add the result to it before the next call. */
tune_try_t *tune_plan_next(tune_plan_t *p);

/** How many more there will be, at most. */
int tune_plan_left(const tune_plan_t *p);

/** Messages per minute of all meters together. */
float tune_per_minute(const tune_plan_t *p, const tune_try_t *t);

/** The best so far. Stays with the old settings unless something else is clearly better. */
const tune_try_t *tune_plan_best(const tune_plan_t *p);

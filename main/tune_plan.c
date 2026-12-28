/* SPDX-License-Identifier: Apache-2.0 */
#include "tune_plan.h"

#include <math.h>
#include <string.h>

/* American meters hop around in this band. */
#define BAND_LOW 902000000u
#define BAND_HIGH 928000000u
#define GAIN_MAX 21
/* Chance alone makes some tries look a little better than others. */
#define CLEARLY_BETTER 1.05f

enum { PHASE_BAND, PHASE_GAIN, PHASE_NEARBY, PHASE_CONFIRM, PHASE_COUNT };
/* The most listens each phase after the first one can take. */
static const int LISTENS[PHASE_COUNT] = { 0, 5, 4, 3 };

/* Several meters heard sometimes are worth more than one heard often. */
static float score(const tune_plan_t *p, const tune_try_t *t)
{
    float sum = 0;
    for (int i = 0; i < p->meters && t->seconds > 0; i++) {
        sum += sqrtf((float)t->heard[i] / t->seconds);
    }
    return sum;
}

float tune_per_minute(const tune_plan_t *p, const tune_try_t *t)
{
    float sum = 0;
    for (int i = 0; i < p->meters; i++) {
        sum += (float)t->heard[i];
    }
    return t->seconds > 0 ? 60 * sum / t->seconds : 0;
}

/* The best one, leaving out `other` (-1: none). */
static int leader(const tune_plan_t *p, int other)
{
    int best = -1;
    for (int i = 0; i < p->count; i++) {
        const tune_try_t *t = &p->tries[i];
        if (i != other && t->seconds > 0 && !t->too_strong &&
                (best < 0 || score(p, t) > score(p, &p->tries[best]))) {
            best = i;
        }
    }
    return best;
}

static void visit(tune_plan_t *p, int index)
{
    if (index >= 0 && p->planned < TUNE_VISITS) {
        p->visits[p->planned++] = (uint8_t)index;
    }
}

/* Adds a new combination, unless something this close was tried already. */
static void add(tune_plan_t *p, uint32_t freq_hz, int gain, uint32_t closest_hz)
{
    if (p->fixed ? freq_hz != p->tries[0].freq_hz : freq_hz < BAND_LOW || freq_hz > BAND_HIGH) {
        return;
    }
    if (gain < 0 || gain > GAIN_MAX || p->count == TUNE_TRIES) {
        return;
    }
    for (int i = 0; i < p->count; i++) {
        const tune_try_t *t = &p->tries[i];
        uint32_t apart = t->freq_hz > freq_hz ? t->freq_hz - freq_hz : freq_hz - t->freq_hz;
        if (t->gain == gain && apart < closest_hz) {
            return;
        }
    }
    p->tries[p->count] = (tune_try_t) { .freq_hz = freq_hz, .gain = (uint8_t)gain };
    visit(p, p->count++);
}

void tune_plan_init(tune_plan_t *p, uint32_t freq_hz, uint8_t gain, uint32_t iq_rate, int meters, bool fixed)
{
    memset(p, 0, sizeof(*p));
    p->iq_rate = iq_rate;
    p->meters = meters;
    p->fixed = fixed;
    p->tries[0] = (tune_try_t) { .freq_hz = freq_hz, .gain = gain };
    p->count = 1;
    visit(p, 0);
    /* Neighbouring windows overlap by half. */
    for (uint32_t f = BAND_LOW + iq_rate / 2; f <= BAND_HIGH - iq_rate / 2; f += iq_rate / 2) {
        add(p, f, gain, iq_rate / 6);
    }
}

static void plan_phase(tune_plan_t *p)
{
    int best = leader(p, -1);
    if (best < 0) { /* everything was distorted */
        best = 0;
    }
    const uint32_t freq = p->tries[best].freq_hz;
    const int gain = p->tries[best].gain;
    switch (p->phase) {
    case PHASE_GAIN:
        for (int g = 5; g <= GAIN_MAX; g += 4) {
            if (g <= gain - 2 || g >= gain + 2) {
                add(p, freq, g, 1);
            }
        }
        break;
    case PHASE_NEARBY:
        add(p, freq - p->iq_rate / 4, gain, p->iq_rate / 12);
        add(p, freq + p->iq_rate / 4, gain, p->iq_rate / 12);
        visit(p, best);
        visit(p, leader(p, best));
        break;
    case PHASE_CONFIRM:
        visit(p, best);
        visit(p, leader(p, best));
        if (best != 0) {
            visit(p, 0);
        }
        break;
    }
}

tune_try_t *tune_plan_next(tune_plan_t *p)
{
    while (p->done == p->planned) {
        if (p->phase + 1 >= PHASE_COUNT) {
            return NULL;
        }
        p->phase++;
        plan_phase(p);
    }
    return &p->tries[p->visits[p->done++]];
}

int tune_plan_left(const tune_plan_t *p)
{
    int left = p->planned - p->done;
    for (int phase = p->phase + 1; phase < PHASE_COUNT; phase++) {
        left += LISTENS[phase];
    }
    return left;
}

const tune_try_t *tune_plan_best(const tune_plan_t *p)
{
    const tune_try_t *old = &p->tries[0];
    int best = leader(p, -1);
    if (best < 0 || (!old->too_strong && score(p, &p->tries[best]) <= CLEARLY_BETTER * score(p, old))) {
        return old;
    }
    return &p->tries[best];
}

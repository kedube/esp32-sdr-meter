/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * From 2.4 to 12 MS/s by adding zeros, a low-pass that removes the copies of the spectrum
 * this makes, every second sample of that, and a shift up by a quarter of the new rate:
 *
 *   out[n] = Re(z[n] * j^n) = I, -Q, -I, Q, I, ...
 *
 * So each output needs only I or only Q, and only those taps that do not meet a zero. That is
 * still too much work for all that a radio sends, but not for the few pieces with a signal.
 */
#include <math.h>
#include "orion.h"

#define UP 5
#define DOWN 2
#define TAPS (ORION_IQ8_BEFORE + 1)
#define LENGTH (UP * TAPS)
#define SHIFT 11

static int16_t s_taps[UP][TAPS]; /* for each of the UP outputs until the pairs fit again */
static int32_t s_zero[UP];       /* what each is without a signal */

/* Kaiser window: about 50 dB less outside. */
static double bessel(double x)
{
    double sum = 1, term = 1;
    for (int k = 1; k < 30; k++) {
        term *= (x / 2 / k) * (x / 2 / k);
        sum += term;
    }
    return sum;
}

void orion_iq8_init(void)
{
    const double middle = (LENGTH - 1) / 2.0;
    double h[LENGTH], sum = 0;
    for (unsigned n = 0; n < LENGTH; n++) {
        const double t = (n - middle) / middle, x = 3.14159265358979 * (n - middle) / UP; /* never 0 */
        h[n] = sin(x) / x * bessel(4.5 * sqrt(1 - t * t));
        sum += h[n];
    }
    /* The input goes from -255 to 255 (half steps) and the output from -2047 to 2047. */
    const double scale = 2047.0 / 255 * (1 << SHIFT) * UP / sum;
    for (unsigned phase = 0; phase < UP; phase++) {
        s_zero[phase] = 0;
        for (unsigned k = 0; k < TAPS; k++) { /* the newest pair is the last one */
            s_taps[phase][TAPS - 1 - k] = (int16_t)lround(scale * h[phase + k * UP]);
        }
        for (unsigned k = 0; k < TAPS; k++) {
            s_zero[phase] += 255 * s_taps[phase][k];
        }
    }
}

void orion_from_iq8(const uint8_t *iq, uint64_t n, int16_t *out, uint32_t count)
{
    /* Everything repeats after 20 samples, so small numbers will do. */
    uint32_t at = (uint32_t)(n % 20);
    const uint32_t first = ORION_IQ8_PAIR(at);
    for (; count; count--, at++) {
        const unsigned phase = at * DOWN % UP, turn = at & 3;
        const uint8_t *x = iq + 2 * (ORION_IQ8_PAIR(at) - first) + (turn & 1);
        const int16_t *h = s_taps[phase];
        int32_t sum = -s_zero[phase];
        for (unsigned k = 0; k < TAPS; k++) {
            sum += 2 * h[k] * x[2 * k];
        }
        sum = (sum + (1 << (SHIFT - 1))) >> SHIFT;
        sum = turn == 1 || turn == 2 ? -sum : sum;
        *out++ = (int16_t)(sum < -2048 ? -2048 : sum > 2047 ? 2047 : sum);
    }
}

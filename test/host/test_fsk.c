/* SPDX-License-Identifier: Apache-2.0
 *
 * Tests of the receivers for frequency-keyed meters: wireless M-Bus and Badger ORION.
 * All meters are made up. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "amr_decoder.h"
#include "fsk_signal.h"
#include "orion.h"
#include "wmbus_radio.h"

#define MAX_SAMPLES 8000000

typedef enum { PACKED, U16, IQ8 } format_t;

static int16_t *s_samples;
static uint32_t *s_words;

static signal_t new_signal(double rate, double noise)
{
    return (signal_t) { .rate = rate, .out = s_samples, .max = MAX_SAMPLES, .noise = noise, .random = 0x9E3779B97F4A7C15u };
}

/* The same as above for an RTL-SDR. */
static signal_t new_iq_signal(double noise)
{
    signal_t s = new_signal(2400000, noise);
    s.iq = true;
    return s;
}

/* ----------------------------------------------------------- wireless M-Bus */

static uint8_t s_sent[256];
static size_t s_sent_len;
static int s_right, s_damaged, s_wrong;
static wmbus_frame_t s_last;

static void on_frame(const wmbus_frame_t *f, void *ctx)
{
    assert(ctx == s_samples);
    s_last = *f;
    if (!f->ok) {
        s_damaged++;
        assert(f->len < s_sent_len && !memcmp(f->data + 1, s_sent + 1, f->len - 1u));
    } else if (f->len == s_sent_len && !memcmp(f->data, s_sent, f->len)) {
        s_right++;
    } else {
        s_wrong++;
    }
}

static void feed(wmbus_radio_t *d, const signal_t *s, format_t format)
{
    const size_t bytes = format == IQ8 ? signal_pack_iq8(s->out, s->count, (uint8_t *)s_words)
                                       : signal_pack(s->out, s->count, format == PACKED, s_words);
    const size_t step = format == U16 ? 16384 : 18432;
    for (size_t at = 0; at < bytes; at += step) {
        wmbus_radio_process(d, (const uint8_t *)s_words + at, bytes - at < step ? bytes - at : step);
    }
}

static void make_frame(signal_t *s, size_t len)
{
    s_sent_len = len;
    for (size_t i = 0; i < len; i++) {
        s_sent[i] = (uint8_t)(signal_uniform(s) * 256);
    }
    s_sent[0] = (uint8_t)(len - 1);
    s_sent[1] = 0x44;
}

static void test_wmbus(double rate, format_t format)
{
    const bool iq = format == IQ8;
    const double middle = iq ? 0 : rate / 4;
    static const struct {
        char mode, format;
        size_t len;
        double offset, deviation, chip_rate;
    } CASES[] = {
        { 'T', 'A', 11, 0, 50e3, 100e3 }, { 'T', 'A', 42, 20e3, 50e3, 100e3 }, { 'T', 'A', 256, -20e3, 50e3, 100e3 },
        { 'T', 'A', 58, 0, 40e3, 95e3 }, { 'T', 'A', 58, 0, 80e3, 106e3 }, { 'C', 'A', 26, 10e3, 45e3, 100e3 },
        { 'C', 'A', 27, 0, 45e3, 100.1e3 }, { 'C', 'B', 60, -10e3, 45e3, 100e3 }, { 'C', 'B', 126, 0, 45e3, 100e3 },
        { 'C', 'B', 140, 0, 45e3, 100e3 }, { 'C', 'A', 200, 15e3, 45e3, 99.9e3 },
        /* The standard allows a clock that is 10 % off. */
        { 'T', 'A', 44, 20e3, 50e3, 110e3 }, { 'T', 'A', 44, -20e3, 50e3, 90e3 },
    };
    void *mem = malloc(wmbus_radio_size());
    wmbus_radio_t *d = iq ? wmbus_radio_init_iq8(mem, on_frame, s_samples)
                          : wmbus_radio_init(mem, (uint32_t)rate, format == PACKED, on_frame, s_samples);
    assert(d);
    int count = 0, count_t = 0;
    s_right = s_damaged = s_wrong = 0;
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        signal_t s = iq ? new_iq_signal(40) : new_signal(rate, 40);
        s.random += i;
        make_frame(&s, CASES[i].len);
        signal_quiet(&s, 0.002);
        signal_wmbus(&s, (signal_key_t) { 120, middle + CASES[i].offset, CASES[i].deviation, CASES[i].chip_rate, 0 },
                     CASES[i].mode, CASES[i].format, s_sent, s_sent_len);
        signal_quiet(&s, 0.003);
        feed(d, &s, format);
        count++;
        count_t += CASES[i].mode == 'T';
        if (s_right != count) {
            printf("case %zu was not read\n", i);
            assert(0);
        }
        assert(s_last.mode == CASES[i].mode && s_last.format == CASES[i].format);
        assert(fabs(s_last.offset_khz - CASES[i].offset / 1000) < 12 && s_last.snr_db > 10 && s_last.snr_db < 40);
    }
    wmbus_radio_stats_t stats;
    wmbus_radio_get_stats(d, &stats);
    assert((int)stats.frames_t == count_t && (int)stats.frames_c == count - count_t && !s_wrong && !s_damaged);
    assert(stats.candidates >= (uint32_t)count && stats.level_dbfs < -20 && stats.level_dbfs > -40 && stats.clip_percent < 0.01f);

    /* A part is lost: what was right is still told, but as damaged. */
    signal_t s = iq ? new_iq_signal(40) : new_signal(rate, 40);
    make_frame(&s, 60);
    signal_quiet(&s, 0.002);
    const size_t from = s.count;
    signal_wmbus(&s, (signal_key_t) { 120, middle, 50e3, 100e3, 0 }, 'T', 'A', s_sent, s_sent_len);
    for (size_t i = from + (s.count - from) * 7 / 10; i < from + (s.count - from) * 8 / 10; i++) {
        s.out[i] = (int16_t)(200 * (signal_uniform(&s) - 0.5));
    }
    signal_quiet(&s, 0.003);
    feed(d, &s, format);
    assert(s_damaged == 1 && s_right == count && !s_wrong && s_last.len == 42);

    /* Noise is never a frame. */
    s = iq ? new_iq_signal(300) : new_signal(rate, 300);
    signal_quiet(&s, 0.4);
    feed(d, &s, format);
    assert(s_right == count && s_damaged == 1 && !s_wrong);
    free(mem);
    printf("wireless M-Bus at %.1f MS/s%s: %d frames\n", rate / 1e6, iq ? ", I and Q" : format == PACKED ? ", packed" : "", count);
}

/* How weak a meter can be, and what others next to the channel do. Returns the frames of 60 that were read. */
static int count_wmbus(format_t format, double amplitude, double neighbor_hz)
{
    const bool iq = format == IQ8;
    void *mem = malloc(wmbus_radio_size());
    wmbus_radio_t *d = iq ? wmbus_radio_init_iq8(mem, on_frame, s_samples) : wmbus_radio_init(mem, 6000000, true, on_frame, s_samples);
    /* The same noise in each part of the spectrum: real samples have theirs in 3 MHz, pairs twice in 2.4. */
    const double noise = iq ? 300 * sqrt(2.4 / 3) : 300;
    s_right = s_damaged = s_wrong = 0;
    for (uint64_t i = 0; i < 60; i++) {
        signal_t s = iq ? new_iq_signal(noise) : new_signal(6e6, noise);
        s.random += i * 77;
        make_frame(&s, 30);
        signal_quiet(&s, 0.002);
        signal_wmbus(&s, (signal_key_t) { amplitude, iq ? 0 : 1.5e6, 50e3, 100e3, 0 }, 'T', 'A', s_sent, s_sent_len);
        signal_quiet(&s, 0.002);
        for (size_t n = 0; neighbor_hz && n < s.count; n++) { /* ten times as strong */
            const double turns = iq ? neighbor_hz / 2.4e6 * (double)(n / 2) - (n & 1 ? 0.25 : 0) : (0.25 + neighbor_hz / 6e6) * (double)n;
            const double v = s.out[n] + 3.2 * amplitude * cos(SIGNAL_TURN * turns);
            s.out[n] = (int16_t)(v < -2048 ? -2048 : v > 2047 ? 2047 : v);
        }
        feed(d, &s, format);
    }
    free(mem);
    assert(!s_wrong);
    return s_right;
}

static void test_weak_wmbus(void)
{
    for (int a = 230; a <= 390; a += 40) {
        const int airspy = count_wmbus(PACKED, a, 0), rtlsdr = count_wmbus(IQ8, a, 0);
        printf("weak M-Bus, amplitude %d: %d of 60 from an Airspy, %d from an RTL-SDR\n", a, airspy, rtlsdr);
        assert(rtlsdr >= airspy - 10 && (a < 350 || rtlsdr >= 57));
    }
    for (int khz = -1100; khz <= 1100; khz += 400) {
        assert(count_wmbus(IQ8, 430, khz * 1e3) >= 58 || khz == 100 || khz == -100); /* +-100 kHz is inside the channel */
    }
}

/* ------------------------------------------------------------------- ORION */

static void read_samples(void *ctx, uint32_t at, int16_t *out, uint32_t count)
{
    const signal_t *s = ctx;
    assert(at + count <= s->count);
    memcpy(out, s->out + at, count * sizeof(*out));
}

static void read_iq8(void *ctx, uint32_t at, int16_t *out, uint32_t count)
{
    const uint64_t n = *(const uint64_t *)ctx + at;
    assert(ORION_IQ8_PAIR(n) >= ORION_IQ8_BEFORE);
    orion_from_iq8((const uint8_t *)s_words + 2 * (ORION_IQ8_PAIR(n) - ORION_IQ8_BEFORE), n, out, count);
}

/* Amplitude of `samples` at a frequency, in parts of a full-scale sine. */
static double amplitude_at(const int16_t *samples, size_t count, double hz)
{
    double re = 0, im = 0, sum = 0;
    for (size_t n = 0; n < count; n++) {
        const double window = 1 - cos(SIGNAL_TURN * (double)n / (double)count), turns = hz / ORION_IQ8_ADC_RATE * (double)n;
        re += window * samples[n] * cos(SIGNAL_TURN * turns);
        im += window * samples[n] * sin(SIGNAL_TURN * turns);
        sum += window;
    }
    return 2 * hypot(re, im) / sum / 2048;
}

/* I and Q become what an Airspy would send: each frequency is where it belongs, and nowhere else. */
static void test_conversion(void)
{
    enum { COUNT = 24000 };
    static int16_t whole[COUNT], parts[COUNT];
    uint64_t from = 101;
    for (double khz = -1000; khz <= 1000; khz += 125) {
        const double hz = khz * 1e3 + 130, middle = ORION_IQ8_ADC_RATE / 4.0;
        uint8_t *iq = (uint8_t *)s_words;
        for (int n = 0; n < COUNT; n++) {
            iq[2 * n] = (uint8_t)lrint(127.5 + 100 * cos(SIGNAL_TURN * hz / ORION_IQ8_RATE * n));
            iq[2 * n + 1] = (uint8_t)lrint(127.5 + 100 * sin(SIGNAL_TURN * hz / ORION_IQ8_RATE * n));
        }
        read_iq8(&from, 0, whole, COUNT);
        /* It must not matter how the samples are divided up. */
        for (uint32_t at = 0, step = 1; at < COUNT; at += step, step = step * 7 % 61 + 1) {
            step = step < COUNT - at ? step : COUNT - at;
            read_iq8(&from, at, parts + at, step);
        }
        assert(!memcmp(whole, parts, sizeof(whole)));
        const double there = 20 * log10(amplitude_at(whole, COUNT, middle + hz) / (100 / 127.5));
        double worst = amplitude_at(whole, COUNT, middle - hz) * (fabs(khz) > 10);
        for (int k = -1; k <= 1; k += 2) {
            const double copy = fabs(middle + hz + k * (double)ORION_IQ8_RATE);
            worst = fmax(worst, copy < 2 * middle ? amplitude_at(whole, COUNT, copy) : 0);
        }
        assert(fabs(there) < (fabs(khz) > 900 ? 1.0 : 0.3) && 20 * log10(worst + 1e-9) < -35);
    }
}

static void test_orion(double rate, bool iq)
{
    static const struct {
        bool endpoint;
        double chip_rate, deviation, channel;
        uint32_t id, reading;
    } CASES[] = {
        { false, 100e3, 50e3, 0.95e6, 1234567, 98765 }, { false, 100e3, 50e3, -2.1e6, 16000001, 16777215 },
        { true, 100e3, 50e3, 0, 123456789, 1234567 },   { true, 100e3, 45e3, 1.4e6, 234567890, 7 + 100 },
        { true, 200e3, 60e3, -1.2e6, 200000001, 4000000 }, { true, 200e3, 60e3, 0.4e6, 100000002, 123456 },
    };
    void *mem = malloc(orion_size());
    orion_message_t m;
    int count = 0;
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        const double channel = CASES[i].channel * rate / 12e6 * (iq ? 0.8 : 1);
        for (int leak = 0; leak < 2; leak++) {
            signal_t s = iq ? new_iq_signal(40) : new_signal(rate, 40);
            s.random += i * 2 + (uint64_t)leak;
            signal_quiet(&s, 0.001);
            const uint32_t quiet = (uint32_t)(iq ? s.count * 5 / 4 : s.count);
            const signal_key_t k = { 160, (iq ? 0 : rate / 4) + channel, CASES[i].deviation, CASES[i].chip_rate, 0 };
            CASES[i].endpoint ? signal_orion_endpoint(&s, k, CASES[i].id, CASES[i].reading, leak)
                              : signal_orion(&s, k, CASES[i].id, CASES[i].reading);
            /* Another transmitter that was there all the time does not matter. */
            double phase = 0;
            const uint32_t end = (uint32_t)(iq ? s.count * 5 / 4 : s.count);
            signal_quiet(&s, 0.0002);
            for (size_t n = 0; n < s.count; n++) {
                phase += iq ? (n & 1 ? SIGNAL_TURN * -0.1 : 0) : SIGNAL_TURN * (0.25 - 0.6e6 / 12e6);
                s.out[n] = (int16_t)(s.out[n] + 100 * (iq && n & 1 ? sin(phase + SIGNAL_TURN * 0.1) : cos(phase)));
            }
            uint64_t start = 50;
            if (iq) {
                signal_pack_iq8(s.out, s.count, (uint8_t *)s_words);
            }
            /* The start is only known roughly. */
            const uint32_t late = (uint32_t)(rate * 50e-6);
            if (!(iq ? orion_decode(mem, (uint32_t)rate, read_iq8, &start, quiet + late - 50, end + late - 50, &m)
                     : orion_decode(mem, (uint32_t)rate, read_samples, &s, quiet + late, end + late, &m))) {
                printf("ORION case %zu was not read\n", i);
                assert(0);
            }
            assert(m.id == CASES[i].id && m.reading == CASES[i].reading && m.endpoint == CASES[i].endpoint);
            assert(m.leak == (leak && m.endpoint) && m.raw_len == (m.endpoint ? 23 : 10));
            assert(!m.endpoint || m.daily == m.reading - 100);
            assert(abs(m.offset_hz - (int32_t)channel) < 30000 && m.snr_db > 5);
            count++;
        }
    }
    /* Bursts of something else. */
    for (int i = 0; !iq && i < 20; i++) {
        signal_t s = new_signal(rate, 40);
        s.random += 1000u + (uint64_t)i;
        signal_quiet(&s, 0.001);
        const uint32_t quiet = (uint32_t)s.count;
        signal_key_t k = { 160, rate / 4 + 0.5e6 * rate / 12e6, 50e3, 100e3, 0 };
        for (int bit = 0; bit < 200; bit++) {
            signal_chip(&s, &k, signal_uniform(&s) < 0.5);
        }
        assert(!orion_decode(mem, (uint32_t)rate, read_samples, &s, quiet, (uint32_t)s.count, &m));
    }
    assert(!orion_decode(mem, 5000000, read_samples, NULL, 0, 1000, &m));
    free(mem);
    printf("ORION at %.0f MS/s%s: %d messages\n", rate / 1e6, iq ? " from I and Q" : "", count);
}

/* As on the board: the other decoder notices the bursts, whatever else is on the air. */
typedef struct {
    uint32_t bin;
    int count;
    orion_piece_t piece[64];
} bursts_t;

static void on_burst(const amr_burst_t *burst, void *ctx)
{
    bursts_t *b = ctx;
    if (b->count < 64 && orion_find_piece(burst->start, burst->bins, burst->length, b->bin, &b->piece[b->count])) {
        b->count++;
    }
}

static void read_piece(void *ctx, uint32_t at, int16_t *out, uint32_t count)
{
    const size_t from = *(const uint64_t *)ctx + at;
    memset(out, 0, count * sizeof(*out)); /* what is not there yet */
    if (from < MAX_SAMPLES) {
        memcpy(out, s_samples + from, (count < MAX_SAMPLES - from ? count : MAX_SAMPLES - from) * sizeof(*out));
    }
}

static void test_orion_bursts(double rate, double amplitude, int least, bool iq)
{
    enum { MESSAGES = 30 };
    signal_t s = iq ? new_iq_signal(40) : new_signal(rate, 40);
    signal_quiet(&s, 0.02);
    for (uint32_t i = 0; i < MESSAGES; i++) {
        const double channel = (signal_uniform(&s) - 0.5) * (iq ? 2e6 : 0.36 * rate);
        const signal_key_t k = { amplitude, (iq ? 0 : rate / 4) + channel, 50e3, i % 3 == 2 ? 200e3 : 100e3, 0 };
        i % 3 ? signal_orion_endpoint(&s, k, 1000 + i, 5000 + i, false) : signal_orion(&s, k, 1000 + i, 5000 + i);
        signal_quiet(&s, 0.012 + 0.006 * signal_uniform(&s));
    }
    bursts_t bursts = { .bin = (uint32_t)rate / AMR_ENVELOPE_RATE };
    void *mem = malloc(amr_decoder_size()), *work = malloc(orion_size());
    amr_decoder_t *d = iq ? amr_decoder_init(mem, AMR_IQ8_RATE, AMR_FORMAT_IQ8, NULL, NULL)
                          : amr_decoder_init(mem, (uint32_t)rate, AMR_FORMAT_PACKED12, NULL, NULL);
    amr_decoder_watch(d, on_burst, &bursts);
    const size_t bytes = iq ? signal_pack_iq8(s.out, s.count, (uint8_t *)s_words) : signal_pack(s.out, s.count, true, s_words);
    for (size_t at = 0; at < bytes; at += 18432) {
        amr_decoder_process(d, (const uint8_t *)s_words + at, bytes - at < 18432 ? bytes - at : 18432);
    }
    int read = 0;
    for (int i = 0; i < bursts.count; i++) {
        orion_message_t m;
        if (orion_decode(work, (uint32_t)rate, iq ? read_iq8 : read_piece, &bursts.piece[i].from, bursts.piece[i].quiet, bursts.piece[i].count, &m)) {
            assert(m.id >= 1000 && m.id < 1000 + MESSAGES && m.reading == m.id + 4000);
            read++;
        }
    }
    free(mem);
    free(work);
    printf("ORION at %.0f MS/s%s, amplitude %.0f: %d bursts, %d of %d messages\n", rate / 1e6, iq ? " from I and Q" : "", amplitude,
           bursts.count, read, MESSAGES);
    assert(read >= least);
}

int main(void)
{
    s_samples = malloc(MAX_SAMPLES * sizeof(*s_samples));
    s_words = malloc(MAX_SAMPLES * 2 + 64);
    assert(s_samples && s_words);
    assert(!wmbus_radio_init(s_samples, 5000000, true, on_frame, NULL));
    assert(!wmbus_radio_init_iq8(NULL, on_frame, NULL));
    test_wmbus(6e6, PACKED);
    test_wmbus(6e6, U16);
    test_wmbus(12e6, PACKED);
    test_wmbus(12e6, U16);
    test_wmbus(2.4e6, IQ8);
    test_weak_wmbus();
    orion_iq8_init();
    test_conversion();
    test_orion(6e6, false);
    test_orion(12e6, false);
    test_orion(6e6, true);
    test_orion_bursts(6e6, 200, 30, false);
    test_orion_bursts(12e6, 200, 30, false);
    test_orion_bursts(12e6, 80, 30, false);
    test_orion_bursts(12e6, 50, 25, false);
    test_orion_bursts(6e6, 200, 30, true);
    test_orion_bursts(6e6, 80, 28, true);
    free(s_samples);
    free(s_words);
    printf("ok\n");
    return 0;
}

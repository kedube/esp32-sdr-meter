/* SPDX-License-Identifier: Apache-2.0
 * Synthesises Airspy-style ADC streams containing known packets and checks
 * what the decoder makes of them. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "amr_decoder.h"

/* ------------------------------------------------------------ small tools */
static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static double uniform(void) { return (rnd() + 0.5) / 4294967296.0; }
static double gauss(void) { return sqrt(-2 * log(uniform())) * cos(2 * M_PI * uniform()); }

static uint16_t crc16(const uint8_t *p, size_t n, uint16_t crc, uint16_t poly)
{
    for (size_t i = 0; i < n * 8; i++) {
        int bit = (p[i / 8] >> (7 - i % 8)) & 1;
        int msb = crc >> 15;
        crc = (uint16_t)(crc << 1);
        if (msb ^ bit) crc ^= poly;
    }
    return crc;
}
static void put(uint8_t *b, unsigned bit, unsigned len, uint64_t v)
{
    for (unsigned i = 0; i < len; i++, bit++) {
        uint8_t m = (uint8_t)(0x80 >> (bit % 8));
        if ((v >> (len - 1 - i)) & 1) b[bit / 8] |= m; else b[bit / 8] &= (uint8_t)~m;
    }
}

/* --------------------------------------------------------------- encoders */
static size_t manchester(const uint8_t *b, size_t bytes, uint8_t *chips)
{
    for (size_t i = 0; i < bytes * 8; i++) {
        int bit = (b[i / 8] >> (7 - i % 8)) & 1;
        chips[2 * i] = (uint8_t)bit;
        chips[2 * i + 1] = (uint8_t)!bit;
    }
    return bytes * 16;
}

static size_t encode(const amr_message_t *m, uint8_t *chips)
{
    uint8_t b[92] = {0};
    uint16_t c;
    switch (m->protocol) {
    case AMR_PROTO_SCM:
        put(b, 0, 21, 0x1F2A60);
        put(b, 21, 2, m->id >> 24);
        put(b, 23, 1, 1);
        put(b, 24, 2, m->tamper >> 8);
        put(b, 26, 4, m->type);
        put(b, 30, 2, m->tamper & 3);
        put(b, 32, 24, m->consumption);
        put(b, 56, 24, m->id & 0xFFFFFF);
        put(b, 80, 16, crc16(b + 2, 8, 0, 0x6F63));
        return manchester(b, 12, chips);
    case AMR_PROTO_SCM_PLUS:
        put(b, 0, 24, 0x16A31E);
        put(b, 24, 8, m->type);
        put(b, 32, 32, m->id);
        put(b, 64, 32, m->consumption);
        put(b, 96, 16, m->tamper);
        put(b, 112, 16, (uint16_t)~crc16(b + 2, 12, 0xFFFF, 0x1021));
        return manchester(b, 16, chips);
    case AMR_PROTO_IDM:
        for (int i = 0; i < 92; i++) b[i] = (uint8_t)rnd();
        put(b, 0, 32, 0x555516A3);
        put(b, 32, 32, 0x1C5CC604);
        put(b, 64, 8, 0x10 | m->type);
        put(b, 72, 32, m->id);
        put(b, 232, 32, m->consumption);
        c = (uint16_t)~crc16(b + 9, 4, 0xFFFF, 0x1021);
        put(b, 704, 16, c);
        put(b, 720, 16, (uint16_t)~crc16(b + 4, 86, 0xFFFF, 0x1021));
        return manchester(b, 92, chips);
    default: { /* R900 */
        static const char *PAT[6] = { "0011", "0101", "0110", "1100", "1010", "1001" };
        uint8_t code[31] = {0}, data[10] = {0}, gen[6] = {1};
        /* GF(32) helpers, deliberately table-free */
        #define XT(v) (uint8_t)(((v) << 1) ^ (((v) & 16) ? 37 : 0))
        uint8_t alpha[31]; alpha[0] = 1;
        for (int i = 1; i < 31; i++) alpha[i] = XT(alpha[i - 1]);
        #undef XT
        for (int r = 29; r < 34; r++)            /* multiply gen by (x + a^r) */
            for (int j = r - 28; j > 0; j--) {
                uint8_t x = gen[j - 1], y = alpha[r % 31], p = 0;
                for (; y; y >>= 1) { if (y & 1) p ^= x; x = (uint8_t)((x << 1) ^ ((x & 16) ? 37 : 0)); }
                gen[j] ^= p;
            }
        put(data, 0, 32, m->id);
        put(data, 32, 8, m->type);
        put(data, 40, 3, rnd() & 7);             /* bits that mean something else */
        put(data, 43, 3, m->no_use);
        put(data, 46, 2, m->backflow);
        put(data, 48, 24, m->consumption);
        put(data, 74, 1, rnd() & 1);
        put(data, 75, 3, m->leak);
        put(data, 78, 2, m->leak_now);
        uint8_t sym[21];
        for (int i = 0; i < 16; i++) {
            uint8_t v = 0;
            for (int k = 0; k < 5; k++) v = (uint8_t)((v << 1) | ((data[(i * 5 + k) / 8] >> (7 - (i * 5 + k) % 8)) & 1));
            sym[i] = code[i] = v;
        }
        for (int i = 0; i < 26; i++) {
            uint8_t lead = code[i];
            for (int j = 0; j < 6 && lead; j++) {
                uint8_t x = gen[j], y = lead, p = 0;
                for (; y; y >>= 1) { if (y & 1) p ^= x; x = (uint8_t)((x << 1) ^ ((x & 16) ? 37 : 0)); }
                code[i + j] ^= p;
            }
        }
        memcpy(sym + 16, code + 26, 5);
        put(b, 0, 32, 0x0000E564);
        size_t n = manchester(b, 4, chips);
        for (int i = 0; i < 42; i++) {
            int digit = (i & 1) ? sym[i / 2] % 6 : sym[i / 2] / 6;
            for (int k = 0; k < 4; k++) chips[n++] = (uint8_t)(PAT[digit][k] == '1');
        }
        return n;
    }
    }
}

/* ------------------------------------------------------------ transmission */
typedef struct {
    uint32_t rate;
    amr_format_t format;
    double amplitude, noise, dc, offset_hz, chip_ppm;
} channel_t;

static size_t transmit(const channel_t *ch, const uint8_t *chips, size_t n, uint32_t *out,
                       double lead_s, double tail_s)
{
    double start = lead_s * ch->rate + uniform() * 200;
    double per_chip = ch->rate / (32768.0 * (1 + ch->chip_ppm * 1e-6));
    size_t total = (size_t)(start + (double)n * per_chip + tail_s * ch->rate);
    total -= total % 4096;
    double w = 2 * M_PI * (0.25 + ch->offset_hz / ch->rate), ph = uniform() * 6.28;
    uint32_t s[8];
    size_t words = 0;
    for (size_t i = 0; i < total; i++) {
        double pos = ((double)i - start) / per_chip;
        int on = pos >= 0 && pos < (double)n && chips[(size_t)pos];
        double v = 2048 + ch->dc + ch->noise * gauss() + (on ? ch->amplitude * cos(w * (double)i + ph) : 0);
        s[i % 8] = v < 0 ? 0 : v > 4095 ? 4095 : (uint32_t)lround(v);
        if (i % 8 != 7) continue;
        if (ch->format == AMR_FORMAT_PACKED12) {
            out[words++] = s[0] << 20 | s[1] << 8 | s[2] >> 4;
            out[words++] = s[2] << 28 | s[3] << 16 | s[4] << 4 | s[5] >> 8;
            out[words++] = s[5] << 24 | s[6] << 12 | s[7];
        } else {
            for (int k = 0; k < 8; k += 2) out[words++] = s[k] | s[k + 1] << 16;
        }
    }
    return words * 4;
}

/* ------------------------------------------------------------------- tests */
static int failures;
static amr_message_t got[64];
static int ngot;
static void on_message(const amr_message_t *m, void *ctx)
{
    (void)ctx;
    if (ngot < 64) got[ngot++] = *m;
}
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static amr_message_t random_message(amr_protocol_t p)
{
    amr_message_t m = { .protocol = p, .id = rnd() | 1, .consumption = rnd(), .type = (uint8_t)(rnd() & 15) };
    if (p == AMR_PROTO_SCM) {
        m.id &= 0x3FFFFFF; m.consumption &= 0xFFFFFF; m.tamper = (uint16_t)(rnd() & 0x303);
    } else if (p == AMR_PROTO_SCM_PLUS) {
        m.tamper = (uint16_t)rnd();
    } else if (p == AMR_PROTO_R900) {
        m.type = (uint8_t)rnd(); m.consumption &= 0xFFFFFF;
        m.leak = rnd() & 7; m.leak_now = rnd() & 3; m.backflow = rnd() & 3; m.no_use = rnd() & 7;
    }
    return m;
}
static int same(const amr_message_t *a, const amr_message_t *b)
{
    return a->protocol == b->protocol && a->id == b->id && a->type == b->type &&
           a->consumption == b->consumption && a->tamper == b->tamper && a->leak == b->leak &&
           a->leak_now == b->leak_now && a->backflow == b->backflow && a->no_use == b->no_use;
}

static uint32_t *stream;
static void *mem;

static int run(const channel_t *ch, amr_protocol_t p, int trials, int *extra)
{
    uint8_t chips[1472];
    int ok = 0;
    amr_decoder_t *d = amr_decoder_init(mem, ch->rate, ch->format, on_message, NULL);
    for (int t = 0; t < trials; t++) {
        amr_message_t m = random_message(p);
        size_t bytes = transmit(ch, chips, encode(&m, chips), stream, 0.002, 0.048);
        ngot = 0;
        for (size_t off = 0; off < bytes; off += 18432)
            amr_decoder_process(d, stream + off / 4, bytes - off < 18432 ? bytes - off : 18432);
        int hit = 0;
        for (int i = 0; i < ngot; i++) same(&got[i], &m) ? hit++ : (*extra)++;
        if (hit > 1) *extra += hit - 1;
        ok += hit > 0;
    }
    return ok;
}

int main(void)
{
    stream = malloc(4 * 1024 * 1024);
    mem = malloc(amr_decoder_size());
    printf("decoder state: %zu bytes\n", amr_decoder_size());

    const channel_t clean = { 6000000, AMR_FORMAT_PACKED12, 300, 30, 17, 0, 0 };

    /* Every protocol, both formats and rates, off-centre, with clock error. */
    for (int p = 0; p < AMR_PROTO_COUNT; p++)
        for (int v = 0; v < 6; v++) {
            channel_t ch = clean;
            if (v == 1) ch.format = AMR_FORMAT_U16;
            if (v == 2) ch.rate = 12000000;
            if (v == 3) ch.offset_hz = 1.1e6;
            if (v == 4) { ch.offset_hz = -1.1e6; ch.chip_ppm = 150; }
            if (v == 5) { ch.amplitude = 2600; ch.chip_ppm = -150; } /* overloaded ADC */
            int extra = 0, ok = run(&ch, (amr_protocol_t)p, 10, &extra);
            CHECK(ok == 10 && !extra, "%s variant %d: %d/10 decoded, %d unexpected", amr_protocol_name(p), v, ok, extra);
        }

    /* Weak signals: report the curve, require a sensible floor. */
    puts("decode rate vs. SNR in the full 3 MHz band (on-power / noise power):");
    for (int p = 0; p < AMR_PROTO_COUNT; p++) {
        printf("  %-5s", amr_protocol_name(p));
        for (int snr = -4; snr <= 6; snr += 2) {
            channel_t ch = clean;
            ch.noise = 100;
            ch.amplitude = 100 * sqrt(2 * pow(10, snr / 10.0));
            int extra = 0, ok = run(&ch, (amr_protocol_t)p, 40, &extra);
            printf("  %+ddB:%3d%%", snr, ok * 100 / 40);
            CHECK(!extra, "%s at %d dB: %d wrong messages", amr_protocol_name(p), snr, extra);
            if (snr >= 4) CHECK(ok >= 38, "%s at %d dB: only %d/40", amr_protocol_name(p), snr, ok);
        }
        puts("");
    }

    /* Noise only: nothing may come out, and the level reading must be right. */
    {
        amr_decoder_t *d = amr_decoder_init(mem, 6000000, AMR_FORMAT_PACKED12, on_message, NULL);
        channel_t ch = { 6000000, AMR_FORMAT_PACKED12, 0, 145, -40, 0, 0 };
        size_t bytes = transmit(&ch, NULL, 0, stream, 0.2, 0.2);
        ngot = 0;
        for (int i = 0; i < 100; i++) amr_decoder_process(d, stream, bytes); /* 40 s */
        amr_stats_t s;
        amr_decoder_get_stats(d, &s);
        printf("noise: %.0f s, %u candidates, %d messages, %.1f dBFS\n", (double)s.samples / 6e6, s.candidates, ngot, s.level_dbfs);
        CHECK(ngot == 0, "%d messages from noise", ngot);
        CHECK(fabs(s.level_dbfs + 20.0) < 0.3, "level %.2f, expected -20", s.level_dbfs);
        CHECK(s.clip_percent == 0, "clipping reported without clipping");
        channel_t loud = { 6000000, AMR_FORMAT_PACKED12, 0, 1800, 0, 0, 0 };
        bytes = transmit(&loud, NULL, 0, stream, 0.1, 0.1);
        amr_decoder_process(d, stream, bytes);
        amr_decoder_get_stats(d, &s);
        CHECK(s.clip_percent > 10 && s.level_dbfs > -3, "overload not reported: %.1f%% %.1f dBFS", s.clip_percent, s.level_dbfs);
    }

    /* Argument checking and helpers. */
    CHECK(!amr_decoder_init(mem, 5000000, AMR_FORMAT_PACKED12, NULL, NULL), "5 MSPS should be refused");
    uint32_t v = 0;
    CHECK(amr_bcd_to_u32(0x00123456, &v) && v == 123456, "bcd");
    CHECK(!amr_bcd_to_u32(0x0012A456, &v), "bad bcd accepted");

    puts(failures ? "FAILED" : "all tests passed");
    return failures != 0;
}

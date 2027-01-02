/* SPDX-License-Identifier: Apache-2.0
 * Synthesises what an Airspy or an RTL-SDR sends, containing known packets, and checks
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

static bool two_way; /* put these into the IDM packet, too */
static uint32_t used, returned;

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
        if (two_way) {
            put(b, 200, 24, used);
            put(b, 224, 24, returned);
        }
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
    if (ch->format == AMR_FORMAT_IQ8) { /* the same levels, in parts of full scale */
        uint8_t *iq = (uint8_t *)out;
        w = 2 * M_PI * ch->offset_hz / ch->rate;
        total -= total % 48;
        for (size_t i = 0; i < total; i++) {
            double pos = ((double)i - start) / per_chip;
            int on = pos >= 0 && pos < (double)n && chips[(size_t)pos];
            for (int part = 0; part < 2; part++) {
                double v = ch->noise * gauss() + (on ? ch->amplitude * cos(w * (double)i + ph - part * M_PI / 2) : 0);
                v = 127.5 + v / 2048 * 127.5;
                *iq++ = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)lround(v);
            }
        }
        return total * 2;
    }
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
    } else if (p == AMR_PROTO_IDM) {
        m.type &= 7; /* see test_two_way() */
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

/* Two-way meters: one packet, but the grid's and the user's energy as messages of their own. */
static void test_two_way(void)
{
    const channel_t ch = { 6000000, AMR_FORMAT_PACKED12, 300, 30, 17, 0, 0 };
    uint8_t chips[1472];
    amr_decoder_t *d = amr_decoder_init(mem, ch.rate, ch.format, on_message, NULL);
    for (int trial = 0; trial < 40; trial++) {
        amr_message_t m = random_message(AMR_PROTO_IDM);
        m.type = trial % 4 ? 8 : 7;
        used = rnd() & 0xFFFFFF;
        returned = rnd() & 0xFFFFFF;
        two_way = true;
        size_t n = encode(&m, chips);
        two_way = false;
        size_t bytes = transmit(&ch, chips, n, stream, 0.002, 0.048);
        ngot = 0;
        for (size_t off = 0; off < bytes; off += 18432)
            amr_decoder_process(d, stream + off / 4, bytes - off < 18432 ? bytes - off : 18432);
        if (m.type == 7) {
            CHECK(ngot == 1 && got[0].protocol == AMR_PROTO_IDM, "ordinary IDM: %d messages", ngot);
            continue;
        }
        CHECK(ngot == 3, "two-way meter: %d messages", ngot);
        CHECK(got[0].protocol == AMR_PROTO_IDM && got[0].id == m.id, "the packet itself");
        CHECK(got[1].protocol == AMR_PROTO_NETIDM_USED && got[1].id == m.id && got[1].consumption == used, "used: %u instead of %u", got[1].consumption, used);
        CHECK(got[2].protocol == AMR_PROTO_NETIDM_RETURNED && got[2].id == m.id && got[2].consumption == returned, "returned: %u instead of %u", got[2].consumption, returned);
    }
    amr_stats_t s;
    amr_decoder_get_stats(d, &s);
    CHECK(s.messages[AMR_PROTO_IDM] == 40, "%u packets counted instead of 40", s.messages[AMR_PROTO_IDM]);
    CHECK(!strcmp(amr_protocol_name(AMR_PROTO_NETIDM_USED), "NetIDM used") && !strcmp(amr_protocol_name(AMR_READING_COUNT), "?"), "names");
}

/* -------------------------------------------------------------- monitoring */
static struct { amr_packet_t p; amr_message_t m; uint8_t raw[92]; } seen[64];
static amr_burst_t bursts[64];
static int nseen, nbursts, busy_bins, total_bins;
static void on_packet(const amr_packet_t *p, void *ctx)
{
    (void)ctx;
    if (nseen < 64) {
        seen[nseen].p = *p;
        seen[nseen].m = *p->msg;
        memcpy(seen[nseen++].raw, p->raw, p->raw_len);
    }
}
static void on_burst(amr_decoder_t *d, const amr_burst_t *b, void *ctx)
{
    static uint8_t envelope[AMR_BURST_MAX];
    (void)ctx;
    if (nbursts < 64) bursts[nbursts++] = *b;
    amr_decoder_envelope(d, b, envelope);
    int most = 0;
    busy_bins = 0;
    for (uint32_t i = 0; i < b->bins; i++) { most = envelope[i] > most ? envelope[i] : most; busy_bins += envelope[i] > 90; }
    total_bins = (int)b->bins;
    CHECK(most == 255, "envelope peaks at %d", most);
}

/* Sends chips with the monitor on. */
static void watch(const channel_t *ch, const uint8_t *chips, size_t n)
{
    static const amr_monitor_t monitor = { on_packet, on_burst, NULL };
    amr_decoder_t *d = amr_decoder_init(mem, ch->rate, ch->format, on_message, NULL);
    amr_decoder_monitor(d, &monitor);
    size_t bytes = transmit(ch, chips, n, stream, 0.05, 0.08);
    ngot = nseen = nbursts = 0;
    for (size_t off = 0; off < bytes; off += 18432)
        amr_decoder_process(d, stream + off / 4, bytes - off < 18432 ? bytes - off : 18432);
}

static void test_monitor(void)
{
    static uint8_t chips[4000];
    int damaged_seen = 0, damaged = 0;
    for (int snr = 0; snr <= 12; snr += 4)
        for (int p = 0; p < AMR_PROTO_COUNT; p++)
            for (int trial = 0; trial < 8; trial++) {
                channel_t ch = { trial & 1 ? 12000000 : 6000000, AMR_FORMAT_PACKED12, 100 * sqrt(2 * pow(10, snr / 10.0)), 100, 0, 3e5, 0 };
                amr_message_t m = random_message((amr_protocol_t)p);
                size_t n = encode(&m, chips);
                const char *name = amr_protocol_name((amr_protocol_t)p);

                /* A good one: read once, and its burst covers it. */
                watch(&ch, chips, n);
                int good = 0;
                for (int i = 0; i < nseen; i++) good += seen[i].p.ok;
                CHECK(ngot == 1 && good == 1 && nseen == 1, "%s at %d dB: %d messages, %d of %d packets good", name, snr, ngot, good, nseen);
                if (snr) CHECK(nbursts == 1 && bursts[0].keyed, "%s at %d dB: %d bursts, keyed %d", name, snr, nbursts, nbursts && bursts[0].keyed);
                if (nseen == 1 && nbursts == 1) {
                    CHECK(same(&seen[0].m, &m), "%s: another message", name);
                    CHECK(bursts[0].start < seen[0].p.start && bursts[0].start + bursts[0].bins + 100 > seen[0].p.end, "%s at %d dB: burst does not cover the packet", name, snr);
                    double length = (double)n / 32768 * AMR_ENVELOPE_RATE;
                    CHECK(fabs(bursts[0].length - length) < 0.12 * length, "%s at %d dB: %u bins long instead of %.0f", name, snr, bursts[0].length, length);
                    CHECK(fabs(bursts[0].snr_db - snr) < 2.5, "%s: burst has %.1f dB instead of %d", name, bursts[0].snr_db, snr);
                }

                /* One wrong bit after the preamble: reported once, as damaged. */
                size_t bit = p == AMR_PROTO_R900 ? 64 + 4 * (rnd() % 42) : 2 * (32 + rnd() % (n / 2 - 32));
                uint8_t c0 = chips[bit];
                if (p == AMR_PROTO_R900) {
                    for (int k = 0; k < 4; k++) chips[bit + (size_t)k] ^= 1; /* another digit */
                } else {
                    chips[bit] = chips[bit + 1]; chips[bit + 1] = c0;
                }
                uint8_t before[92];
                memcpy(before, seen[0].raw, sizeof(before));
                watch(&ch, chips, n);
                damaged++;
                CHECK(ngot == 0, "%s: a damaged packet was accepted", name);
                CHECK(nseen <= 1 && (!nseen || !seen[0].p.ok), "%s at %d dB: %d reports of a damaged packet", name, snr, nseen);
                damaged_seen += nseen;
                if (nseen && snr >= 4) {
                    int bits = 0;
                    for (int i = 0; i < seen[0].p.raw_len; i++) bits += p == AMR_PROTO_R900 ? before[i] != seen[0].raw[i] : __builtin_popcount(before[i] ^ seen[0].raw[i]);
                    CHECK(bits == 1, "%s at %d dB: %d differences instead of 1", name, snr, bits);
                }
            }
    CHECK(damaged_seen >= damaged * 97 / 100, "only %d of %d damaged packets reported", damaged_seen, damaged);

    /* A meter of an unknown kind: other preamble, other speeds. */
    int unknown = 0, keyed = 0;
    for (int k = 0; k < 24; k++) {
        static const double SPEED[] = { 9600, 16384, 32768, 50000 };
        channel_t ch = { 12000000, AMR_FORMAT_PACKED12, 100 * sqrt(2 * pow(10, 0.2 + (k % 3) * 0.3)), 100, 0, -4e5, (SPEED[k % 4] / 32768 - 1) * 1e6 };
        size_t n = (size_t)(SPEED[k % 4] * 0.008) & ~1u;
        for (size_t i = 0; i < n; i += 2) { chips[i] = i < 32 ? 1 : rnd() & 1; chips[i + 1] = !chips[i]; }
        watch(&ch, chips, n);
        unknown += nbursts == 1 && !ngot;
        keyed += nbursts == 1 && bursts[0].keyed;
        if (nbursts == 1) CHECK(bursts[0].length > 1700 && bursts[0].length < 2250, "8 ms lasted %u bins", bursts[0].length);
        if (nbursts == 1 && k % 4 == 0 && k % 3 == 2) CHECK(busy_bins > total_bins / 4 && busy_bins < total_bins * 3 / 4, "%d of %d bins on", busy_bins, total_bins);
    }
    CHECK(unknown == 24 && keyed == 24, "unknown meter: %d of 24 noticed, %d keyed", unknown, keyed);

    /* A steady envelope is noticed, but not taken for a meter. Very long ones are cut. */
    int steady = 0;
    memset(chips, 1, sizeof(chips));
    for (int k = 0; k < 24; k++) { /* 2 to 24 dB */
        channel_t ch = { k & 1 ? 6000000 : 12000000, AMR_FORMAT_PACKED12, 100 * sqrt(2 * pow(10, 0.2 + (k % 6) * 0.44)), 100, 0, 1e5, 0 };
        size_t n = k < 12 ? 300 : 3277; /* 9 or 100 ms */
        watch(&ch, chips, n);
        CHECK(nbursts == 1 && bursts[0].bins <= AMR_BURST_MAX, "%zu chips: %d bursts, %u bins", n, nbursts, nbursts ? bursts[0].bins : 0);
        steady += nbursts == 1 && !bursts[0].keyed;
        CHECK(nseen == 0, "a steady signal looks like a packet");
    }
    CHECK(steady == 24, "%d of 24 steady signals recognized", steady);

    /* Neither are short blocks on changing channels. */
    int hopping = 0;
    for (int k = 0; k < 24; k++) {
        channel_t ch = { 12000000, AMR_FORMAT_PACKED12, 100 * sqrt(2 * pow(10, 0.2 + (k % 6) * 0.3)), 100, 0, 1e5, 0 };
        size_t n = 0;
        for (int block = 0; block < 2 + k % 4; block++) {
            size_t on = 29 + rnd() % 25, off = 9 + rnd() % 70; /* 0.9 to 1.6 ms, 0.3 to 2.4 ms */
            memset(chips + n, 1, on); n += on;
            memset(chips + n, 0, off); n += off;
        }
        watch(&ch, chips, n);
        for (int i = 0; i < nbursts; i++) hopping += bursts[i].keyed;
    }
    CHECK(hopping == 0, "%d hopping signals taken for a meter", hopping);

    /* Noise alone, and switching off. */
    static const amr_monitor_t monitor = { on_packet, on_burst, NULL };
    channel_t ch = { 6000000, AMR_FORMAT_PACKED12, 0, 145, -40, 0, 0 };
    amr_decoder_t *d = amr_decoder_init(mem, ch.rate, ch.format, on_message, NULL);
    amr_decoder_monitor(d, &monitor);
    size_t bytes = transmit(&ch, NULL, 0, stream, 0.2, 0.2);
    ngot = nseen = nbursts = 0;
    for (int i = 0; i < 100; i++) amr_decoder_process(d, stream, bytes);
    CHECK(!nseen && !nbursts, "40 s of noise: %d packets, %d bursts", nseen, nbursts);
    amr_decoder_monitor(d, NULL);
    amr_message_t m = random_message(AMR_PROTO_SCM);
    ch.amplitude = 1000;
    bytes = transmit(&ch, chips, encode(&m, chips), stream, 0.05, 0.08);
    amr_decoder_process(d, stream, bytes);
    CHECK(ngot == 1 && !nseen && !nbursts, "still reporting after switching off");
    printf("monitor: %d of %d damaged packets, %d of 24 unknown and %d of 24 steady signals recognized\n", damaged_seen, damaged, keyed, steady);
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

    /* The same from an RTL-SDR. */
    for (int p = 0; p < AMR_PROTO_COUNT; p++)
        for (int v = 0; v < 5; v++) {
            channel_t ch = { AMR_IQ8_RATE, AMR_FORMAT_IQ8, 300, 30, 0, 0, 0 };
            if (v == 1) ch.offset_hz = 0.9e6;
            if (v == 2) { ch.offset_hz = -0.9e6; ch.chip_ppm = 150; }
            if (v == 3) { ch.amplitude = 2600; ch.chip_ppm = -150; }
            if (v == 4) { ch.amplitude = 60; ch.noise = 12; } /* only a few steps of the converter */
            int extra = 0, ok = run(&ch, (amr_protocol_t)p, 10, &extra);
            CHECK(ok == 10 && !extra, "I and Q: %s variant %d: %d/10 decoded, %d unexpected", amr_protocol_name(p), v, ok, extra);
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

    puts("the same with I and Q, 2.4 MHz wide:");
    for (int p = 0; p < AMR_PROTO_COUNT; p++) {
        printf("  %-5s", amr_protocol_name(p));
        for (int snr = -4; snr <= 6; snr += 2) { /* half of the power is in I, half in Q */
            channel_t ch = { AMR_IQ8_RATE, AMR_FORMAT_IQ8, 100 * sqrt(2 * pow(10, snr / 10.0)), 100, 0, 2e5, 0 };
            int extra = 0, ok = run(&ch, (amr_protocol_t)p, 40, &extra);
            printf("  %+ddB:%3d%%", snr, ok * 100 / 40);
            CHECK(!extra, "I and Q: %s at %d dB: %d wrong messages", amr_protocol_name(p), snr, extra);
            if (snr >= 4) CHECK(ok >= 38, "I and Q: %s at %d dB: only %d/40", amr_protocol_name(p), snr, ok);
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

    { /* I and Q: level, clipping, rate, and the whole range without an overflow */
        amr_decoder_t *d = amr_decoder_init(mem, AMR_IQ8_RATE, AMR_FORMAT_IQ8, on_message, NULL);
        channel_t ch = { AMR_IQ8_RATE, AMR_FORMAT_IQ8, 0, 145 * 1.41421356, 0, 0, 0 };
        size_t bytes = transmit(&ch, NULL, 0, stream, 0.2, 0.2);
        ngot = 0;
        for (int i = 0; i < 100; i++) amr_decoder_process(d, stream, bytes); /* 40 s */
        amr_stats_t s;
        amr_decoder_get_stats(d, &s);
        CHECK(ngot == 0 && s.samples == bytes / 2 * 100, "I and Q: %d messages from noise, %llu samples", ngot, (unsigned long long)s.samples);
        CHECK(fabs(s.level_dbfs + 17.0) < 0.3 && s.clip_percent == 0, "I and Q: level %.2f, expected -17, %.1f%% clipping", s.level_dbfs, s.clip_percent);
        memset(stream, 0xFF, 96 * 1000);
        amr_decoder_process(d, stream, 96 * 1000);
        amr_decoder_get_stats(d, &s);
        CHECK(s.clip_percent == 100 && fabs(s.level_dbfs - 3.01) < 0.01, "I and Q: %.1f%% clipping, %.2f dBFS", s.clip_percent, s.level_dbfs);
        CHECK(!amr_decoder_init(mem, 2000000, AMR_FORMAT_IQ8, NULL, NULL), "I and Q at 2 MS/s should be refused");
    }

    test_two_way();
    test_monitor();

    /* Argument checking and helpers. */
    CHECK(!amr_decoder_init(mem, 5000000, AMR_FORMAT_PACKED12, NULL, NULL), "5 MSPS should be refused");
    uint32_t v = 0;
    CHECK(amr_bcd_to_u32(0x00123456, &v) && v == 123456, "bcd");
    CHECK(!amr_bcd_to_u32(0x0012A456, &v), "bad bcd accepted");

    puts(failures ? "FAILED" : "all tests passed");
    return failures != 0;
}

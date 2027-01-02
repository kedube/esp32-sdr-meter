/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Signal path
 * -----------
 * The meters use on-off keying, so all that matters is how much energy arrives
 * during each chip. The Airspy delivers real samples of an intermediate
 * frequency. Summing x^2 over a chip (about 180 samples) gives that energy
 * directly: the double-frequency term averages out, so no IQ conversion or
 * filtering is needed. This keeps the per-sample work to a few instructions.
 *
 *   ADC samples -> sum of x^2 per bin (250 kHz) -> running sum -> chip energies
 *
 * An RTL-SDR sends I and Q instead, where I^2 + Q^2 is the energy right away.
 *
 * All protocols send 32768 chips/s and start with a Manchester-coded preamble.
 * A cheap hard-decision search finds preambles; the packet is then sliced with
 * exact fractional chip timing and accepted only if its checksum is right.
 */
#include "amr_decoder.h"

#include <math.h>
#include <string.h>

#define CHIP_LEN ((float)AMR_ENVELOPE_RATE / (float)AMR_CHIP_RATE) /* 7.629 bins */
#define SEARCH_CHIP 7  /* bins summed per half symbol in the search */
#define SEARCH_STEP 8  /* offset of the second half symbol */

#define RING_LEN 16384u /* envelope history in bins, power of two */
#define RING_MASK (RING_LEN - 1u)

#define MAX_PACKET_BYTES 92
#define MAX_PREAMBLE_BITS 32
#define MAX_PACKET_CHIPS (MAX_PACKET_BYTES * 8 * 2)

#define R900_PREAMBLE_CHIPS 64
#define R900_DIGITS 42
#define R900_SYMBOLS 21
#define R900_DATA_SYMBOLS 16

/* Bursts are looked for in blocks of about 0.25 ms. */
#define BLOCK 64u
#define BURST_LEAD (6 * BLOCK) /* the smoothing notices a burst this late */
#define BURST_GAP 1000u        /* of silence that ends a burst: 4 ms */
#define BURST_MIN_DB 0.0f      /* weaker ones could not be read anyway */
#define BURST_MIN 625u         /* 2.5 ms, half of the shortest supported packet */
#define STEADY_MIN 200u        /* 0.8 ms */
#define WEAK_DB (-5.0f)        /* preambles found in noise are about -10 dB */

typedef struct {
    bool     set;
    float    snr_db;
    uint64_t start;
    amr_message_t msg;
    uint8_t  raw[MAX_PACKET_BYTES];
} failure_t;

typedef struct {
    uint32_t preamble;      /* right-aligned */
    uint8_t  preamble_bits;
    uint16_t packet_chips;
} proto_spec_t;

/* SCM+ is matched on frame sync plus its fixed protocol id 0x1E. */
static const proto_spec_t SPECS[AMR_PROTO_COUNT] = {
    [AMR_PROTO_SCM]      = { 0x1F2A60u, 21, 12 * 16 },
    [AMR_PROTO_SCM_PLUS] = { 0x16A31Eu, 24, 16 * 16 },
    [AMR_PROTO_IDM]      = { 0x555516A3u, 32, 92 * 16 },
    [AMR_PROTO_R900]     = { 0x0000E564u, 32, R900_PREAMBLE_CHIPS + R900_DIGITS * 4 },
};

struct amr_decoder {
    amr_format_t     format;
    uint32_t         bin_samples; /* IQ8: how much a bin counts, see process_iq8() */
    amr_message_cb_t cb;
    void            *ctx;

    /* Envelope */
    uint32_t bin_acc;
    uint32_t bin_fill;
    int32_t  dc;            /* ADC mid-scale estimate */
    float    dc_f;
    uint32_t cum;           /* running sum, wraps; only differences are used */
    uint32_t ring[RING_LEN];/* ring[n] = sum of all bins before n */
    uint64_t head;          /* bins written since reset */

    /* Search */
    uint64_t search_pos;
    uint64_t skip_until[AMR_PROTO_COUNT];
    uint16_t bit_offset[MAX_PREAMBLE_BITS];
    uint32_t span;          /* bins required after a start position */

    /* Reed-Solomon tables, GF(32) */
    uint8_t gf_exp[62];
    uint8_t gf_log[32];

    /* Monitoring */
    amr_monitor_t monitor;
    bool      monitoring;
    amr_burst_cb_t watch;
    void     *watch_ctx;
    failure_t failures[AMR_PROTO_COUNT]; /* the best one until its time is over */
    uint64_t  watch_pos;
    float     floor, loudness;           /* energy per bin: without signals, and lately */
    uint64_t  burst_start, burst_end;    /* burst_end: last seen above the floor */
    enum { QUIET, BURST, TOO_LONG } burst;

    /* Statistics */
    amr_stats_t stats;
    uint64_t level_sum;
    uint32_t level_bins;
    uint32_t clip_hits;
    uint32_t clip_seen;

    float chips[MAX_PACKET_CHIPS];
};

size_t amr_decoder_size(void)
{
    return sizeof(amr_decoder_t);
}

const char *amr_protocol_name(amr_protocol_t p)
{
    static const char *const names[AMR_READING_COUNT] = { "SCM", "SCM+", "IDM", "R900", "NetIDM used", "NetIDM returned" };
    return ((unsigned)p < AMR_READING_COUNT) ? names[p] : "?";
}

bool amr_bcd_to_u32(uint32_t bcd, uint32_t *out)
{
    uint32_t value = 0;
    for (int shift = 28; shift >= 0; shift -= 4) {
        uint32_t digit = (bcd >> shift) & 0xF;
        if (digit > 9) {
            return false;
        }
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

/* ---------------------------------------------------------------- checksums */

static uint16_t crc16(const uint8_t *data, size_t len, uint16_t crc, uint16_t poly)
{
    while (len--) {
        crc ^= (uint16_t)(*data++ << 8);
        for (int i = 0; i < 8; i++) {
            crc = (uint16_t)((crc & 0x8000) ? (crc << 1) ^ poly : crc << 1);
        }
    }
    return crc;
}

#define BCH_POLY 0x6F63
#define CCITT_POLY 0x1021
#define CCITT_RESIDUE 0x1D0F

static bool ccitt_ok(const uint8_t *data, size_t len)
{
    return crc16(data, len, 0xFFFF, CCITT_POLY) == CCITT_RESIDUE;
}

static void gf_init(amr_decoder_t *d)
{
    unsigned x = 1;
    for (unsigned i = 0; i < 31; i++) {
        d->gf_exp[i] = d->gf_exp[i + 31] = (uint8_t)x;
        d->gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 32) {
            x ^= 37;
        }
    }
}

/* Shortened RS(31,26): 16 data symbols, 10 implied zeros, 5 parity symbols.
 * A valid word evaluates to zero at a^29 .. a^33. */
static bool r900_parity_ok(const amr_decoder_t *d, const uint8_t sym[R900_SYMBOLS])
{
    for (unsigned root = 29; root < 34; root++) {
        unsigned r = root % 31;
        uint8_t acc = 0;
        for (unsigned i = 0; i < 31; i++) {
            if (acc) {
                acc = d->gf_exp[d->gf_log[acc] + r];
            }
            if (i < R900_DATA_SYMBOLS) {
                acc ^= sym[i];
            } else if (i >= 26) {
                acc ^= sym[i - 10];
            }
        }
        if (acc) {
            return false;
        }
    }
    return true;
}

/* ----------------------------------------------------------- packet slicing */

static float cum_at(const amr_decoder_t *d, uint32_t start, float offset)
{
    /* Running sum at a fractional position, relative to `start`. */
    uint32_t whole = (uint32_t)offset;
    float frac = offset - (float)whole;
    uint32_t base = d->ring[start & RING_MASK];
    uint32_t a = d->ring[(start + whole) & RING_MASK];
    uint32_t b = d->ring[(start + whole + 1) & RING_MASK];
    return (float)(a - base) + frac * (float)(b - a);
}

static void slice_chips(amr_decoder_t *d, uint32_t start, unsigned count)
{
    /* Rebase every 8 chips: the relative sum then always fits 32 bits, and the
     * subtraction stays precise in single-precision float. */
    for (unsigned i = 0; i < count; i += 8) {
        float origin = (float)i * CHIP_LEN;
        uint32_t whole = (uint32_t)origin;
        float frac = origin - (float)whole;
        float prev = cum_at(d, start + whole, frac);
        for (unsigned k = 0; k < 8 && i + k < count; k++) {
            float next = cum_at(d, start + whole, frac + (float)(k + 1) * CHIP_LEN);
            d->chips[i + k] = next - prev;
            prev = next;
        }
    }
}

static float packet_snr_db(const amr_decoder_t *d, unsigned chips)
{
    /* Of the two chips in a Manchester bit, one is on and one is off. */
    float hi = 0, lo = 0;
    for (unsigned i = 0; i + 1 < chips; i += 2) {
        float a = d->chips[i], b = d->chips[i + 1];
        hi += (a > b) ? a : b;
        lo += (a > b) ? b : a;
    }
    if (lo <= 0) {
        return 60.0f;
    }
    float ratio = hi / lo - 1.0f;
    return ratio > 1e-6f ? 10.0f * log10f(ratio) : -60.0f;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Both fill in the message even if the checksum is wrong. */
static bool decode_ert(const amr_decoder_t *d, amr_protocol_t proto, amr_message_t *m, uint8_t *b)
{
    unsigned bytes = SPECS[proto].packet_chips / 16;
    const float *c = d->chips;

    for (unsigned i = 0; i < bytes; i++) {
        uint8_t v = 0;
        for (int k = 0; k < 8; k++, c += 2) {
            v = (uint8_t)((v << 1) | (c[0] > c[1]));
        }
        b[i] = v;
    }

    switch (proto) {
    case AMR_PROTO_SCM:
        /* bits: 21 sync, 2 id msb, 1 spare, 2 phy tamper, 4 type,
         * 2 encoder tamper, 24 consumption, 24 id, 16 BCH */
        m->id = ((uint32_t)((b[2] >> 1) & 3) << 24) | ((uint32_t)b[7] << 16) |
                ((uint32_t)b[8] << 8) | b[9];
        m->type = (b[3] >> 2) & 0xF;
        m->tamper = (uint16_t)(((b[3] >> 6) << 8) | (b[3] & 3));
        m->consumption = ((uint32_t)b[4] << 16) | ((uint32_t)b[5] << 8) | b[6];
        return crc16(b + 2, 10, 0, BCH_POLY) == 0 && m->id != 0;

    case AMR_PROTO_SCM_PLUS:
        /* 16 sync, protocol, type, id, consumption, tamper, crc */
        m->type = b[3];
        m->id = be32(b + 4);
        m->consumption = be32(b + 8);
        m->tamper = (uint16_t)((b[12] << 8) | b[13]);
        return b[2] == 0x1E && ccitt_ok(b + 2, 14) && m->id != 0;

    case AMR_PROTO_IDM: {
        /* The meter id has its own CRC in addition to the packet CRC. */
        const uint8_t serial[6] = { b[9], b[10], b[11], b[12], b[88], b[89] };
        m->type = b[8] & 0xF;
        m->id = be32(b + 9);
        m->consumption = be32(b + 29);
        return ccitt_ok(b + 4, 88) && ccitt_ok(serial, 6) && m->id != 0;
    }
    default:
        return false;
    }
}

static bool decode_r900(const amr_decoder_t *d, amr_message_t *m, uint8_t *sym)
{
    bool ok = true;
    const float *c = d->chips + R900_PREAMBLE_CHIPS;

    /* Each group of four chips has two on and two off: six patterns, one
     * base-6 digit. Two digits make a 5-bit symbol. */
    for (unsigned i = 0; i < R900_SYMBOLS; i++) {
        unsigned value = 0;
        for (int half = 0; half < 2; half++, c += 4) {
            const float corr[3] = {
                c[0] + c[1] - c[2] - c[3], /* 1100 = 3, 0011 = 0 */
                c[0] - c[1] + c[2] - c[3], /* 1010 = 4, 0101 = 1 */
                c[0] - c[1] - c[2] + c[3], /* 1001 = 5, 0110 = 2 */
            };
            unsigned best = 0;
            for (unsigned k = 1; k < 3; k++) {
                if (fabsf(corr[k]) > fabsf(corr[best])) {
                    best = k;
                }
            }
            value = value * 6 + best + (corr[best] > 0 ? 3 : 0);
        }
        ok = ok && value <= 31;
        sym[i] = (uint8_t)value;
    }
    ok = ok && r900_parity_ok(d, sym);
    if (!ok && !d->monitoring) {
        return false;
    }

    /* 80 data bits: id 32, unkn1 8, unknown 3, no-use 3, backflow 2,
     * consumption 24, unknown 3, leak 3, leak-now 2 */
    uint64_t hi = 0, lo = 0;
    for (int i = 0; i < 8; i++) {
        hi = (hi << 5) | (sym[i] & 31);
        lo = (lo << 5) | (sym[i + 8] & 31);
    }
    m->id = (uint32_t)(hi >> 8);
    m->type = (uint8_t)hi;
    m->no_use = (uint8_t)((lo >> 34) & 7);
    m->backflow = (uint8_t)((lo >> 32) & 3);
    m->consumption = (uint32_t)((lo >> 8) & 0xFFFFFF);
    m->leak = (uint8_t)((lo >> 2) & 7);
    m->leak_now = (uint8_t)(lo & 3);
    return ok && m->id != 0;
}

/* --------------------------------------------------------- preamble search */

static inline bool bit_at(const amr_decoder_t *d, uint32_t pos)
{
    const uint32_t *r = d->ring;
    uint32_t first = r[(pos + SEARCH_CHIP) & RING_MASK] - r[pos & RING_MASK];
    uint32_t second = r[(pos + SEARCH_STEP + SEARCH_CHIP) & RING_MASK] -
                      r[(pos + SEARCH_STEP) & RING_MASK];
    return first > second;
}

static uint64_t packet_end(amr_protocol_t proto, uint64_t start)
{
    return start + (uint32_t)((float)SPECS[proto].packet_chips * CHIP_LEN);
}

static void report_packet(amr_decoder_t *d, const amr_message_t *m, const uint8_t *raw, uint64_t start, bool ok)
{
    const amr_protocol_t proto = m->protocol;
    const amr_packet_t packet = {
        .ok = ok, .msg = m, .raw = raw, .start = start, .end = packet_end(proto, start),
        .raw_len = (uint8_t)(proto == AMR_PROTO_R900 ? R900_SYMBOLS : SPECS[proto].packet_chips / 16),
    };
    d->monitor.packet(&packet, d->monitor.ctx);
}

/* One transmission often fails at several positions, or looks like two kinds of
 * packets, or succeeds in the end. So wait until it is over, and report the best
 * failure if nothing better came. */
static void report_failures(amr_decoder_t *d)
{
    for (unsigned p = 0; p < AMR_PROTO_COUNT; p++) {
        failure_t *f = &d->failures[p];
        if (f->set && d->search_pos > packet_end((amr_protocol_t)p, f->start)) {
            f->set = false;
            report_packet(d, &f->msg, f->raw, f->start, false);
        }
    }
}

/* Those that something better starting at `start` overlaps. */
static void forget_failures(amr_decoder_t *d, uint64_t start)
{
    for (unsigned p = 0; p < AMR_PROTO_COUNT; p++) {
        failure_t *f = &d->failures[p];
        f->set = f->set && packet_end((amr_protocol_t)p, f->start) < start;
    }
}

static void remember_failure(amr_decoder_t *d, const amr_message_t *m, const uint8_t *raw, uint64_t start)
{
    if (m->snr_db <= WEAK_DB) {
        return;
    }
    report_failures(d);
    bool best = true;
    for (unsigned p = 0; p < AMR_PROTO_COUNT; p++) {
        const failure_t *other = &d->failures[p];
        best = best && start >= d->skip_until[p] && (!other->set || m->snr_db > other->snr_db);
    }
    if (best) {
        forget_failures(d, start);
        failure_t *f = &d->failures[m->protocol];
        f->set = true;
        f->snr_db = m->snr_db;
        f->start = start;
        f->msg = *m;
        memcpy(f->raw, raw, sizeof(f->raw));
    }
}

/* Two-way meters send packets like IDM with other content. Nothing but the endpoint
 * type tells them apart, so the message for plain IDM is sent in any case. */
#define TWO_WAY_TYPE 8

static void try_packet(amr_decoder_t *d, amr_protocol_t proto, uint64_t start)
{
    unsigned chips = SPECS[proto].packet_chips;
    amr_message_t m = { .protocol = proto };
    uint8_t raw[MAX_PACKET_BYTES] = { 0 };

    d->stats.candidates++;
    slice_chips(d, (uint32_t)start, chips);
    bool ok = (proto == AMR_PROTO_R900) ? decode_r900(d, &m, raw) : decode_ert(d, proto, &m, raw);
    if (!ok && !d->monitoring) {
        return;
    }
    /* The R900 payload is not Manchester coded, so use only its preamble. */
    m.snr_db = packet_snr_db(d, proto == AMR_PROTO_R900 ? R900_PREAMBLE_CHIPS : chips);
    if (!ok) {
        remember_failure(d, &m, raw, start);
        return;
    }
    d->stats.messages[proto]++;
    /* Neighbouring positions decode the same packet again. */
    d->skip_until[proto] = packet_end(proto, start);
    if (d->monitoring) {
        forget_failures(d, start);
        report_packet(d, &m, raw, start, true);
    }
    if (d->cb) {
        d->cb(&m, d->ctx);
        if (proto == AMR_PROTO_IDM && m.type == TWO_WAY_TYPE) {
            m.protocol = AMR_PROTO_NETIDM_USED;
            m.consumption = be32(raw + 24) & 0xFFFFFF;
            d->cb(&m, d->ctx);
            m.protocol = AMR_PROTO_NETIDM_RETURNED;
            m.consumption = be32(raw + 27) & 0xFFFFFF;
            d->cb(&m, d->ctx);
        }
    }
}

static void search(amr_decoder_t *d)
{
    while (d->head > d->search_pos + d->span) {
        const uint64_t pos = d->search_pos++;
        for (unsigned p = 0; p < AMR_PROTO_COUNT; p++) {
            if (pos < d->skip_until[p]) {
                continue;
            }
            const proto_spec_t *s = &SPECS[p];
            unsigned k = 0;
            while (k < s->preamble_bits) {
                bool want = (s->preamble >> (s->preamble_bits - 1 - k)) & 1;
                if (bit_at(d, (uint32_t)pos + d->bit_offset[k]) != want) {
                    break;
                }
                k++;
            }
            if (k == s->preamble_bits) {
                try_packet(d, (amr_protocol_t)p, pos);
            }
        }
    }
}

/* ------------------------------------------------------------------ bursts */

static inline uint32_t energy(const amr_decoder_t *d, uint64_t pos, uint32_t bins)
{
    return d->ring[(uint32_t)(pos + bins) & RING_MASK] - d->ring[(uint32_t)pos & RING_MASK];
}

/* On-off keying swings between nothing and twice the mean, and does so all the
 * time. Other radios keep a steady level, which stays near the mean, or send
 * short blocks on changing channels, which are far longer than a bit. */
static bool is_keyed(const amr_decoder_t *d, uint64_t start, uint32_t bins, float mean)
{
    enum { SHORT = 4, SHORT_RUN = 512 / 16 }; /* 16 us; the longest run of the slowest data */
    float sum = 0, swing = 0;
    uint32_t loud_blocks = 0, active = 0, run = 0, in_short_runs = 0;
    for (uint32_t i = 0; i + SHORT <= bins; i += SHORT) {
        float now = (float)energy(d, start + i, SHORT) / (float)SHORT;
        swing += fabsf(now - mean);
        if (now > mean) {
            sum += now - d->floor;
            loud_blocks++;
        }
    }
    if (swing / (float)(bins / SHORT) < 0.6f * (mean - d->floor)) {
        return false;
    }
    const float level = loud_blocks ? sum / (float)loud_blocks : 0;
    bool loud = false;
    for (uint32_t i = 0; i + SHORT <= bins; i += SHORT) {
        float now = (float)energy(d, start + i, SHORT) / (float)SHORT - d->floor;
        run++;
        if (loud ? now < 0.35f * level : now > 0.65f * level) {
            if (active || loud) { /* not the silence before it */
                active += run;
                in_short_runs += run <= SHORT_RUN ? run : 0;
            }
            loud = !loud;
            run = 0;
        }
    }
    active += loud ? run : 0;
    return in_short_runs > active / 2;
}

/* From the first to the last time that two short blocks in a row are loud. */
static uint32_t signal_length(const amr_decoder_t *d, uint64_t start, uint32_t bins, float mean)
{
    enum { SHORT = 16 };
    const float loud = (d->floor + 0.5f * (mean - d->floor)) * (float)SHORT;
    uint32_t first = bins, last = 0;
    bool before = false;
    for (uint32_t i = 0; i + SHORT <= bins; i += SHORT) {
        bool now = (float)energy(d, start + i, SHORT) > loud;
        if (now && before) {
            first = first == bins ? i - SHORT : first;
            last = i + SHORT;
        }
        before = now;
    }
    return last > first ? last - first : bins;
}

static void report_burst(amr_decoder_t *d)
{
    uint64_t end = d->burst_end;
    if (end - d->burst_start > AMR_BURST_MAX) {
        end = d->burst_start + AMR_BURST_MAX;
    }
    uint32_t bins = (uint32_t)(end - d->burst_start), inside = bins - BURST_LEAD;
    const bool monitored = d->monitoring && bins >= BURST_LEAD + BURST_MIN;
    if (bins < BURST_LEAD + STEADY_MIN || (!monitored && !d->watch)) {
        return;
    }
    float sum = 0;
    for (uint32_t i = 0; i + BLOCK <= inside; i += BLOCK) {
        sum += (float)energy(d, d->burst_start + BURST_LEAD + i, BLOCK);
    }
    float mean = sum / (float)(inside / BLOCK * BLOCK);
    amr_burst_t burst = {
        .start = d->burst_start, .bins = bins, .length = signal_length(d, d->burst_start, bins, mean),
        .keyed = is_keyed(d, d->burst_start + BURST_LEAD, inside, mean),
    };
    /* Keyed signals are only on half of the time. */
    float ratio = (burst.keyed ? 2.0f : 1.0f) * (mean / d->floor - 1.0f);
    burst.snr_db = ratio > 1e-3f ? 10.0f * log10f(ratio) : -30.0f;
    if (monitored && burst.snr_db >= BURST_MIN_DB) {
        d->monitor.burst(d, &burst, d->monitor.ctx);
    }
    if (d->watch && !burst.keyed) {
        d->watch(&burst, d->watch_ctx);
    }
}

static void watch_bursts(amr_decoder_t *d)
{
    for (; d->head >= d->watch_pos + BLOCK; d->watch_pos += BLOCK) {
        float now = (float)energy(d, d->watch_pos, BLOCK) / (float)BLOCK;
        if (d->floor <= 0) {
            d->floor = d->loudness = now;
        }
        /* Falls fast and rises slowly, so signals hardly raise it. */
        d->floor += (now - d->floor) * (now < d->floor ? 1.0f / 16 : 1.0f / 2048);
        d->loudness += (now - d->loudness) / 4;

        const uint64_t end = d->watch_pos + BLOCK;
        if (d->loudness > d->floor * (d->burst == QUIET ? 1.25f : 1.12f)) {
            if (d->burst == QUIET) {
                d->burst = BURST;
                d->burst_start = end > BURST_LEAD ? end - BURST_LEAD : 0;
            }
            d->burst_end = end;
        }
        bool full = d->burst == BURST && end - d->burst_start > AMR_BURST_MAX;
        bool over = d->burst != QUIET && end - d->burst_end >= BURST_GAP;
        if (d->burst == BURST && (full || over)) {
            report_burst(d);
        }
        if (over) {
            d->burst = QUIET;
        } else if (full) {
            d->burst = TOO_LONG; /* the rest is not reported */
        }
    }
}

void amr_decoder_envelope(const amr_decoder_t *d, const amr_burst_t *burst, uint8_t *out)
{
    uint32_t most = 1;
    for (uint32_t i = 0; i < burst->bins; i++) {
        uint32_t e = energy(d, burst->start + i, 1);
        most = e > most ? e : most;
    }
    float scale = 255.0f / (float)most;
    for (uint32_t i = 0; i < burst->bins; i++) {
        out[i] = (uint8_t)((float)energy(d, burst->start + i, 1) * scale + 0.5f);
    }
}

void amr_decoder_monitor(amr_decoder_t *d, const amr_monitor_t *monitor)
{
    d->monitoring = monitor != NULL;
    if (monitor) {
        d->monitor = *monitor;
    }
    memset(d->failures, 0, sizeof(d->failures));
    d->watch_pos = d->head;
    d->floor = 0;
    d->burst = QUIET;
}

void amr_decoder_watch(amr_decoder_t *d, amr_burst_cb_t cb, void *ctx)
{
    d->watch = cb;
    d->watch_ctx = ctx;
}

/* ---------------------------------------------------------------- envelope */

static inline void push_bin(amr_decoder_t *d, uint32_t energy)
{
    /* >>2 keeps the sum over 8 chips inside 32 bits even at full scale. */
    energy >>= 2;
    d->level_sum += energy;
    d->level_bins++;
    d->cum += energy;
    d->head++;
    d->ring[d->head & RING_MASK] = d->cum;
}

static inline uint32_t sq(int32_t v)
{
    return (uint32_t)(v * v);
}

static uint32_t energy8_packed(const uint32_t *w, int32_t dc)
{
    uint32_t a = w[0], b = w[1], c = w[2];
    return sq((int32_t)(a >> 20) - dc) +
           sq((int32_t)((a >> 8) & 0xFFF) - dc) +
           sq((int32_t)(((a & 0xFF) << 4) | (b >> 28)) - dc) +
           sq((int32_t)((b >> 16) & 0xFFF) - dc) +
           sq((int32_t)((b >> 4) & 0xFFF) - dc) +
           sq((int32_t)(((b & 0xF) << 8) | (c >> 24)) - dc) +
           sq((int32_t)((c >> 12) & 0xFFF) - dc) +
           sq((int32_t)(c & 0xFFF) - dc);
}

static uint32_t energy8_u16(const uint32_t *w, int32_t dc)
{
    uint32_t e = 0;
    for (int i = 0; i < 4; i++) {
        e += sq((int32_t)(w[i] & 0xFFF) - dc) + sq((int32_t)((w[i] >> 16) & 0xFFF) - dc);
    }
    return e;
}

/* Track the ADC offset and clipping from a sparse subset of samples. */
static void track_input(amr_decoder_t *d, const uint32_t *w, size_t groups, unsigned words)
{
    /* Two samples per inspected group, two apart, so that a tone at a quarter
     * of the sample rate (the middle of the band) does not bias the mean. */
    uint32_t sum = 0, n = 0;
    for (size_t g = 0; g < groups; g += 5) {
        const uint32_t *p = w + g * words;
        uint32_t s0, s1;
        if (d->format == AMR_FORMAT_PACKED12) {
            s0 = p[0] >> 20;
            s1 = ((p[0] & 0xFF) << 4) | (p[1] >> 28);
        } else {
            s0 = p[0] & 0xFFF;
            s1 = p[1] & 0xFFF;
        }
        sum += s0 + s1;
        d->clip_hits += (s0 - 2u >= 4092u) + (s1 - 2u >= 4092u);
        n += 2;
    }
    if (n) {
        d->clip_seen += n;
        d->dc_f += 0.05f * ((float)sum / (float)n - d->dc_f);
        d->dc = (int32_t)lroundf(d->dc_f);
    }
}

static void look(amr_decoder_t *d)
{
    search(d);
    if (d->monitoring) {
        report_failures(d);
    }
    if (d->monitoring || d->watch) {
        watch_bursts(d);
    }
}

/* A bin is 9.6 pairs long. So each pair counts for 5 parts, and those on the border of
 * two bins are divided up: 48 pairs are 5 bins. Times 4, as push_bin() drops two bits. */
#define IQ8_WEIGHT 4u
#define IQ8_BIN_WEIGHT (48u * IQ8_WEIGHT)
#define IQ8_BATCH 256u /* groups between two looks: 1280 bins */

static inline uint32_t pair_energy(const uint8_t *p)
{
    return sq(2 * p[0] - 255) + sq(2 * p[1] - 255);
}

static void process_iq8(amr_decoder_t *d, const uint8_t *p, size_t bytes)
{
    /* Whole pairs in each bin, and parts of the one after them that still belong to it. */
    static const uint8_t WHOLE[5] = { 9, 9, 8, 9, 9 }, PARTS[5] = { 3, 1, 4, 2, 0 };
    const size_t groups = bytes / AMR_IQ8_GROUP;
    for (size_t g = 0; g < groups; g++) {
        for (unsigned k = 0; k < 4; k++) { /* clipping, from a few of the values */
            const uint8_t v = p[k * 25]; /* of I and Q in turn */
            d->clip_hits += v == 0 || v == 255;
        }
        uint32_t rest = 0;
        for (unsigned b = 0; b < 5; b++) {
            uint32_t sum = 0;
            for (unsigned k = 0; k < WHOLE[b]; k++, p += 2) {
                sum += pair_energy(p);
            }
            sum = 5 * sum + rest;
            if (PARTS[b]) {
                const uint32_t border = pair_energy(p);
                p += 2;
                sum += PARTS[b] * border;
                rest = (5u - PARTS[b]) * border;
            }
            push_bin(d, sum * IQ8_WEIGHT);
        }
        if (g % IQ8_BATCH == IQ8_BATCH - 1) {
            look(d);
        }
    }
    look(d);
    d->clip_seen += (uint32_t)groups * 4;
    d->stats.samples += (uint64_t)groups * (AMR_IQ8_GROUP / 2);
}

void amr_decoder_process(amr_decoder_t *d, const void *data, size_t bytes)
{
    if (d->format == AMR_FORMAT_IQ8) {
        process_iq8(d, data, bytes);
        return;
    }
    const uint32_t *w = data;
    const unsigned words = (d->format == AMR_FORMAT_PACKED12) ? 3 : 4;
    const size_t groups = bytes / (words * 4);

    track_input(d, w, groups, words);

    const int32_t dc = d->dc;
    uint32_t acc = d->bin_acc, fill = d->bin_fill;
    const uint32_t full = d->bin_samples;
    /* Search regularly so unread history never exceeds the ring. */
    const uint32_t batch = RING_LEN / 8;
    uint32_t pending = 0;

    for (size_t g = 0; g < groups; g++, w += words) {
        acc += (words == 3) ? energy8_packed(w, dc) : energy8_u16(w, dc);
        fill += 8;
        if (fill == full) {
            push_bin(d, acc);
            acc = 0;
            fill = 0;
            if (++pending == batch) {
                pending = 0;
                look(d);
            }
        }
    }
    d->bin_acc = acc;
    d->bin_fill = fill;
    look(d);

    d->stats.samples += (uint64_t)groups * 8;
}

/* ------------------------------------------------------------------- setup */

static void reset(amr_decoder_t *d)
{
    d->bin_acc = 0;
    d->bin_fill = 0;
    d->cum = 0;
    d->head = 0;
    d->search_pos = 0;
    d->ring[0] = 0;
    memset(d->skip_until, 0, sizeof(d->skip_until));
    memset(d->failures, 0, sizeof(d->failures));
    d->watch_pos = 0;
    d->floor = 0;
    d->burst = QUIET;
}

amr_decoder_t *amr_decoder_init(void *mem, uint32_t adc_rate, amr_format_t format,
                                amr_message_cb_t cb, void *ctx)
{
    uint32_t bin = adc_rate / AMR_ENVELOPE_RATE;
    if (format == AMR_FORMAT_IQ8) {
        if (!mem || adc_rate != AMR_IQ8_RATE) {
            return NULL;
        }
        bin = IQ8_BIN_WEIGHT;
    } else if (!mem || bin == 0 || bin > 64 || bin % 8 || adc_rate % AMR_ENVELOPE_RATE) {
        return NULL; /* 64 full-scale samples still fit a 32-bit accumulator. */
    }

    amr_decoder_t *d = mem;
    memset(d, 0, sizeof(*d));
    d->format = format;
    d->bin_samples = bin;
    d->cb = cb;
    d->ctx = ctx;
    d->dc = 2048;
    d->dc_f = 2048.0f;
    for (unsigned k = 0; k < MAX_PREAMBLE_BITS; k++) {
        d->bit_offset[k] = (uint16_t)lroundf((float)k * 2.0f * CHIP_LEN);
    }
    d->span = (uint32_t)((float)MAX_PACKET_CHIPS * CHIP_LEN) + 4;
    gf_init(d);
    reset(d);
    return d;
}

void amr_decoder_get_stats(amr_decoder_t *d, amr_stats_t *out)
{
    if (d->level_bins) {
        double mean = 4.0 * (double)d->level_sum / ((double)d->level_bins * d->bin_samples);
        /* Full-scale sine: 2048^2 / 2, or I^2 + Q^2 = 255^2 */
        const double full = d->format == AMR_FORMAT_IQ8 ? 65025.0 : 2097152.0;
        d->stats.level_dbfs = (float)(10.0 * log10(mean / full + 1e-12));
    }
    d->stats.clip_percent = d->clip_seen ? 100.0f * (float)d->clip_hits / (float)d->clip_seen : 0;
    d->level_sum = 0;
    d->level_bins = 0;
    d->clip_hits = 0;
    d->clip_seen = 0;
    *out = d->stats;
}

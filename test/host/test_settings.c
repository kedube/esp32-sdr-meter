/* SPDX-License-Identifier: Apache-2.0
 *
 * Tests of the names and addresses on the network, the history of the meters, what the
 * automatic tuning tries, what a capture keeps, the packets a minute, when
 * silence is too long and what all kinds of meters have in common. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "address.h"
#include "history.h"
#include "names.h"
#include "packet_log.h"
#include "packet_rate.h"
#include "quiet.h"
#include "reading.h"
#include "tune_plan.h"

static void check_host(const char *name, const char *want)
{
    char out[33];
    names_host(name, out, sizeof(out));
    if (strcmp(out, want)) {
        printf("\"%s\" became \"%s\", not \"%s\"\n", name, out, want);
        assert(0);
    }
}

static void test_names(void)
{
    check_host("Garage reader", "garage-reader");
    check_host("  Meters -- (Haus 2)! ", "meters-haus-2");
    check_host("Zähler", "z-hler");
    check_host("水表", "");
    check_host("", "");
    check_host("a-very-long-name-that-goes-on-and-on-forever", "a-very-long-name-that-goes-on-an");
    char tiny[4];
    names_host("ab cd", tiny, sizeof(tiny)); /* no dash at the end */
    assert(!strcmp(tiny, "ab"));

    assert(names_server_ok("pool.ntp.org") && names_server_ok("192.168.1.1") && names_server_ok("fe80::1"));
    assert(!names_server_ok("") && !names_server_ok("http://pool.ntp.org") && !names_server_ok("a b"));

    static const char *const OURS[] = {
        "192.168.1.20", "192.168.1.20:80", "[fe80::1]", "[fe80::1]:8080", "esp32-sdr-meter.local", "Garage.LOCAL:80",
        "garage", "garage:80", "localhost:8000", "meter.lan", "meter.home.arpa", "a.b.internal", "",
    };
    static const char *const FOREIGN[] = {
        "evil.example", "evil.example:80", "local.evil.example", "esp32-sdr-meter.local.evil.example", "xlocal.com",
        "192.168.1.20.evil.example", "evil.notlocal", "1.2.3.4.nip.io", ".local", "evil.example:80.local",
    };
    for (size_t i = 0; i < sizeof(OURS) / sizeof(OURS[0]); i++) {
        assert(names_host_is_local(OURS[i]));
    }
    for (size_t i = 0; i < sizeof(FOREIGN) / sizeof(FOREIGN[0]); i++) {
        assert(!names_host_is_local(FOREIGN[i]));
    }
}

static void check_port(const char *host, const char *want)
{
    char out[24] = "?";
    bool ok = names_without_port(host, out, sizeof(out));
    if (ok != (want != NULL) || (ok && strcmp(out, want))) {
        printf("\"%s\" became \"%s\"\n", host, out);
        assert(0);
    }
}

static void test_ports(void)
{
    check_port("meter.local", "meter.local");
    check_port("meter.local:80", "meter.local");
    check_port("192.168.1.20:8080", "192.168.1.20");
    check_port("[fe80::1]:80", "[fe80::1]");
    check_port("[fe80::1]", "[fe80::1]");
    check_port("", NULL);
    check_port(":80", NULL);
    check_port("[", NULL);
    check_port("[]", NULL);
    check_port("[fe80::1", NULL);
    check_port("a/b", NULL);
    check_port("a b", NULL);
    check_port("user@evil.example", NULL);
    check_port("a\"><script>", NULL);
    check_port("23-characters-long.home", "23-characters-long.home");
    check_port("24-characters-longer.lan", NULL);
}

static void test_address(void)
{
    uint32_t ip;
    assert(address_parse("192.168.1.20", &ip) && ip == 0xC0A80114);
    assert(address_parse("0.0.0.0", &ip) && !ip && address_parse("255.255.255.255", &ip) && ip == UINT32_MAX);
    static const char *const BAD[] = {
        "", ".", "1", "1.2.3", "1.2.3.", "1.2.3.4.", "1.2.3.4.5", "1..3.4", ".1.2.3", "256.1.1.1", "1.2.3.999", "1.2.3.0004",
        "01.2.3.4", "1.2.3.00", " 1.2.3.4", "1.2.3.4 ", "1.2.3.4:80", "a.b.c.d", "-1.2.3.4", "1.2.3.4294967297", "fe80::1",
    };
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        if (address_parse(BAD[i], &ip)) {
            printf("\"%s\" is no address\n", BAD[i]);
            assert(0);
        }
    }

    const char *const M = "255.255.255.0", *const G = "192.168.1.1";
    assert(!address_check("192.168.1.20", M, G, "") && !address_check("192.168.1.254", M, G, "1.1.1.1"));
    assert(!address_check("10.0.200.7", "255.255.0.0", "10.0.0.1", "") && !address_check("10.0.0.1", "255.255.255.252", "10.0.0.2", ""));
    assert(!address_check("192.168.4.20", "255.255.252.0", "192.168.4.1", "")); /* a common router uses this one */
    static const char *const WRONG[][4] = {
        { "", "255.255.255.0", "192.168.1.1", "" }, { "192.168.1", "255.255.255.0", "192.168.1.1", "" },
        { "192.168.1.20", "", "192.168.1.1", "" }, { "192.168.1.20", "255.255.255.0", "", "" },
        { "192.168.1.20", "255.255.0.255", "192.168.1.1", "" }, { "192.168.1.20", "0.0.0.0", "192.168.1.1", "" },
        { "192.168.1.20", "255.255.255.255", "192.168.1.20", "" }, { "192.168.1.20", "255.255.255.254", "192.168.1.21", "" },
        { "192.168.1.20", "0.0.0.255", "192.168.1.1", "" }, { "192.168.1.0", "255.255.255.0", "192.168.1.1", "" },
        { "192.168.1.255", "255.255.255.0", "192.168.1.1", "" }, { "192.168.2.20", "255.255.255.0", "192.168.1.1", "" },
        { "192.168.1.1", "255.255.255.0", "192.168.1.1", "" }, { "127.0.0.2", "255.0.0.0", "127.0.0.1", "" },
        { "224.0.0.5", "255.255.255.0", "224.0.0.1", "" }, { "0.0.0.5", "255.255.255.0", "0.0.0.1", "" },
        { "192.168.4.1", "255.255.255.0", "192.168.4.2", "" }, { "192.168.1.20", "255.255.255.0", "192.168.1.1", "dns" },
        { "192.168.1.20", "255.255.255.0", "192.168.1.1", "0.0.0.0" },
    };
    for (size_t i = 0; i < sizeof(WRONG) / sizeof(WRONG[0]); i++) {
        if (!address_check(WRONG[i][0], WRONG[i][1], WRONG[i][2], WRONG[i][3])) {
            printf("line %d should be refused\n", (int)i);
            assert(0);
        }
    }
}

static uint32_t s_random = 1;

static double uniform(void)
{
    s_random = s_random * 1664525u + 1013904223u;
    return (s_random >> 8) / 16777216.0;
}

/* ----------------------------------------------------------------- history */

/* Compares it with a plain list of all readings. */
static void test_history(void)
{
    enum { FIRST = HISTORY_SLOTS, SPAN = 5000 };
    static uint32_t all[FIRST + SPAN];
    for (int run = 0; run < 40; run++) {
        history_t h;
        uint32_t reading = 1000, out[HISTORY_SLOTS + 1];
        double chance = uniform(); /* of being heard in a quarter of an hour */
        memset(all, 0xFF, sizeof(all));
        history_start(&h, FIRST, reading);
        all[FIRST] = reading;
        uint32_t start = FIRST, newest = FIRST;
        for (uint32_t now = FIRST; now < FIRST + SPAN; now++) {
            if (now % 700 == 699) {
                now += 1 + (uint32_t)(150 * uniform()); /* silence, sometimes longer than a day */
            }
            for (int k = 0; now < FIRST + SPAN && k < 3; k++) {
                if (uniform() < chance) {
                    reading += (uint32_t)(20 * uniform());
                    if (now - newest >= HISTORY_SLOTS) {
                        start = now;
                    }
                    history_add(&h, now, reading);
                    all[now] = reading;
                    newest = now;
                }
            }
            if (now >= FIRST + SPAN) {
                break;
            }
            bool known = history_get(&h, now, out);
            assert(known == (now - newest < HISTORY_SLOTS));
            if (!known) {
                continue;
            }
            uint32_t before = HISTORY_NOTHING;
            for (uint32_t slot = start; slot <= now; slot++) {
                if (slot + HISTORY_SLOTS <= now) {
                    before = all[slot] != HISTORY_NOTHING ? all[slot] : before;
                } else {
                    assert(out[slot + HISTORY_SLOTS - now] == all[slot]);
                }
            }
            /* Readings only go up, so the use of a day is the difference. */
            assert(before == HISTORY_NOTHING ? out[0] <= reading : out[0] == before);
        }
    }

    /* A clock that is set back a little must not lose the day. */
    history_t h;
    uint32_t out[HISTORY_SLOTS + 1];
    history_start(&h, 1000, 5);
    history_add(&h, 1001, 6);
    history_add(&h, 1000, 7);
    assert(history_get(&h, 1000, out) && out[HISTORY_SLOTS] == 7 && out[HISTORY_SLOTS - 1] == 5 && out[0] == 5);
    /* The clock is set for the first time. */
    history_add(&h, 1988000, 8);
    assert(!history_get(&h, 1001, out) && history_get(&h, 1988000, out) && out[0] == 8 && out[HISTORY_SLOTS] == 8);
}

/* What was kept in flash goes on after a restart, each meter with its own. */
static void test_kept_history(void)
{
    history_kept_t kept[4] = { { 1, 70, 0, {} }, { 2, 70, 0, {} }, { 1, 71, 0, {} }, { 1, 70, 5, {} } };
    int count = 4;
    uint32_t out[HISTORY_SLOTS + 1];
    for (int i = 0; i < 4; i++) {
        history_start(&kept[i].history, 1988000, 100 * i);
        history_add(&kept[i].history, 1988003, 100 * i + 5);
    }
    history_t h;
    assert(!history_take(kept, &count, 2, 71, 0, &h) && !history_take(kept, &count, 1, 72, 0, &h) && count == 4);
    assert(!history_take(kept, &count, 1, 70, 4, &h) && history_take(kept, &count, 1, 70, 5, &h) && h.before == 300 && count == 3);
    assert(history_take(kept, &count, 1, 70, 0, &h) && count == 2 && !history_take(kept, &count, 1, 70, 0, &h));
    history_add(&h, 1988006, 9); /* off for half an hour */
    assert(history_get(&h, 1988006, out) && out[HISTORY_SLOTS] == 9 && out[HISTORY_SLOTS - 1] == HISTORY_NOTHING);
    assert(out[HISTORY_SLOTS - 3] == 5 && out[HISTORY_SLOTS - 6] == 0);
    assert(history_take(kept, &count, 1, 71, 0, &h) && h.before == 200);
    history_add(&h, 1988003 + HISTORY_SLOTS, 210); /* off for a day: starts over */
    assert(history_get(&h, 1988003 + HISTORY_SLOTS, out) && out[0] == 210);
    assert(history_take(kept, &count, 2, 70, 0, &h) && h.before == 100 && count == 0 && !history_take(kept, &count, 2, 70, 0, &h));
}

/* ------------------------------------------------------------------ tuning */

/* How many messages come in when `mean` are expected. */
static uint32_t arrivals(double mean)
{
    double p = 1, limit = exp(-mean);
    uint32_t n = 0;
    while ((p *= uniform()) > limit) {
        n++;
    }
    return n;
}

typedef struct {
    double best_mhz, best_gain, clips_from;
    double per_minute; /* of each meter at the best setting; 0: nothing is heard anywhere */
} place_t;

static double expected(const place_t *place, const tune_try_t *t)
{
    double off = (t->freq_hz / 1e6 - place->best_mhz) / 6, gain = (t->gain - place->best_gain) / 9;
    return place->per_minute * exp(-off * off - gain * gain);
}

/* Returns what comes out in the end, and how many listens it took. */
static tune_try_t run_plan(const place_t *place, uint32_t freq_hz, uint8_t gain, uint32_t iq_rate, bool fixed, int *listens)
{
    static tune_plan_t p;
    tune_plan_init(&p, freq_hz, gain, iq_rate, 4, fixed);
    tune_try_t *t;
    *listens = 0;
    for (int left = tune_plan_left(&p); (t = tune_plan_next(&p)); left = tune_plan_left(&p)) {
        assert(tune_plan_left(&p) < left); /* the time left only goes down */
        assert(t->freq_hz == freq_hz || (!fixed && t->freq_hz >= 902000000 && t->freq_hz <= 928000000));
        assert(t->gain <= 21);
        t->too_strong |= t->gain >= place->clips_from;
        t->seconds += 120;
        for (int m = 0; m < 4; m++) {
            t->heard[m] += arrivals(2 * expected(place, t));
        }
        ++*listens;
    }
    assert(p.count <= TUNE_TRIES && p.planned <= TUNE_VISITS && tune_plan_left(&p) == 0);
    return *tune_plan_best(&p);
}

static tune_try_t run(const place_t *place, uint32_t freq_hz, uint8_t gain, uint32_t iq_rate, int *listens)
{
    return run_plan(place, freq_hz, gain, iq_rate, false, listens);
}

static void test_tuning(void)
{
    int listens, better = 0, much_worse = 0, moved = 0;
    double reached = 0;
    enum { RUNS = 300 };
    for (int i = 0; i < RUNS; i++) {
        /* Badly set at first. */
        place_t place = { .best_mhz = 906 + 16 * uniform(), .best_gain = 9 + 9 * uniform(), .clips_from = 99, .per_minute = 3 };
        uint32_t start = place.best_mhz > 914 ? 906000000 : 923000000;
        tune_try_t t = run(&place, start, 3, i % 2 ? 6000000 : 3000000, &listens);
        better += expected(&place, &t) > 2 * expected(&place, &(tune_try_t) { .freq_hz = start, .gain = 3 });
        reached += expected(&place, &t) / place.per_minute / RUNS;
        assert(listens <= 29);
        /* Set well already: must not get noticeably worse. */
        t = run(&place, (uint32_t)(place.best_mhz * 1e6), (uint8_t)place.best_gain, 6000000, &listens);
        much_worse += expected(&place, &t) < 0.75 * place.per_minute;
        assert(listens <= 20);
    }
    printf("tuning: at least twice as good in %d of %d, %.0f%% of what is possible, worse in %d\n",
           better, RUNS, 100 * reached, much_worse);
    assert(better > RUNS * 95 / 100 && reached > 0.8 && much_worse < RUNS / 20);

    for (int i = 0; i < 100; i++) {
        /* Never ends on a gain that distorts, unless there is nothing else. */
        place_t loud = { .best_mhz = 912, .best_gain = 18, .clips_from = 14, .per_minute = 5 };
        assert(run(&loud, 912600000, 18, 6000000, &listens).gain < 14);
        /* Nothing heard at all: everything stays as it was. */
        place_t silent = { .best_mhz = 912, .best_gain = 18, .clips_from = 99, .per_minute = 0 };
        tune_try_t t = run(&silent, 912600000, 18, 6000000, &listens);
        moved += t.freq_hz != 912600000 || t.gain != 18;
    }
    assert(!moved);

    /* Everybody uses the same frequency: finds the gain, and that much sooner. */
    reached = 0;
    for (int i = 0; i < RUNS; i++) {
        place_t europe = { .best_mhz = 868.95, .best_gain = 9 + 9 * uniform(), .clips_from = 99, .per_minute = 3 };
        tune_try_t t = run_plan(&europe, 868950000, i % 2 ? 3 : 18, 3000000, true, &listens);
        assert(t.freq_hz == 868950000 && listens <= 16);
        reached += expected(&europe, &t) / europe.per_minute / RUNS;
    }
    printf("tuning in Europe: %.0f%% of what is possible\n", 100 * reached);
    assert(reached > 0.85);

    /* Outside the band, as on a board set up for something else. */
    place_t place = { .best_mhz = 912, .best_gain = 15, .clips_from = 99, .per_minute = 5 };
    tune_try_t t = run(&place, 868000000, 15, 6000000, &listens);
    assert(t.freq_hz >= 905000000 && t.freq_hz <= 920000000);
}

/* ----------------------------------------------------------------- capture */

/* An hour with meters, damaged packets, unknown signals of all strengths and
 * steady ones, in the order in which the decoder reports them. */
static void test_capture(void)
{
    static packet_log_t log;
    enum { SHOTS = 30000 };
    static float strength[SHOTS];
    static uint8_t envelope_like[LOG_RAW + 44];
    memset(envelope_like, 9, sizeof(envelope_like));
    uint8_t raw[LOG_RAW] = { 0 };
    memset(&log, 0xA5, sizeof(log));
    packet_log_clear(&log);
    assert(!packet_log_next(&log, 0) && !packet_log_signal(&log, 0) && !packet_log_signal(&log, 1));

    uint32_t t = 0xFFFF0000u; /* the clock overflows on the way */
    uint32_t good = 0, bad = 0, unknown = 0, steady = 0;
    uint64_t pos = 0;
    for (int i = 0; i < SHOTS; i++) {
        double what = uniform();
        t += 20 + (uint32_t)(uniform() * 200);
        pos += 40000;
        if (i == SHOTS / 2) {
            pos = 0; /* unplugged */
            t += 5000;
        }
        amr_burst_t burst = { .start = pos, .bins = 1500 + (uint32_t)(uniform() * 2000), .keyed = what < 0.9, .snr_db = (float)(uniform() * 30 - 5) };
        amr_message_t m = { .protocol = AMR_PROTO_SCM, .id = (uint32_t)i + 1 };
        raw[0] = (uint8_t)i;
        amr_packet_t packet = { .ok = what < 0.5, .msg = &m, .raw = raw, .raw_len = 12, .start = pos + 300, .end = pos + 1400 };
        bool before = uniform() < 0.1; /* a long packet can be found first */
        if (what < 0.6 && before) {
            packet_log_packet(&log, &packet, t);
        }
        uint8_t *envelope = packet_log_burst(&log, &burst, t);
        assert(burst.keyed && !(what < 0.6 && before) ? envelope != NULL : envelope == NULL);
        if (envelope) {
            memset(envelope, i % 251, burst.bins);
        }
        if (what < 0.6 && !before) {
            packet_log_packet(&log, &packet, t + 45);
        }
        good += what < 0.5;
        bad += what >= 0.5 && what < 0.6;
        steady += what >= 0.9;
        if (what >= 0.6 && what < 0.9) {
            strength[unknown++] = burst.snr_db;
        }
    }
    t += 1000;
    packet_log_settle(&log, t);
    assert(log.packets == good + bad && log.damaged == bad && log.signals == unknown && log.others == steady);

    /* The latest packets, in order. */
    uint32_t after = 0, count = 0, id = 0;
    for (const log_packet_t *p; (p = packet_log_next(&log, after)) != NULL; after = p->n, count++) {
        assert((!count || p->n == after + 1) && p->msg.id > id && p->raw[0] == (uint8_t)(p->msg.id - 1) && p->raw_len == 12);
        id = p->msg.id;
    }
    assert(count == LOG_PACKETS && after == log.packets);

    /* The strongest signals, each with its own envelope. */
    float weakest = 99;
    for (int i = 0; i < LOG_SIGNALS; i++) {
        const log_signal_t *s = &log.signal[i];
        assert(s->n && packet_log_signal(&log, s->n) == s && s->envelope[0] == s->envelope[s->bins - 1]);
        weakest = s->snr_db < weakest ? s->snr_db : weakest;
        for (int k = 0; k < i; k++) {
            assert(log.signal[k].envelope != s->envelope && log.signal[k].n != s->n);
        }
    }
    int stronger = 0;
    for (uint32_t i = 0; i < unknown; i++) {
        stronger += strength[i] > weakest;
    }
    assert(stronger == LOG_SIGNALS - 1);

    /* Packets of other decoders, one with as many bytes as there can be. */
    packet_log_clear(&log);
    const reading_t other = { .protocol = PROTO_MBUS, .packet = PACKET_T1, .id = 5 };
    packet_log_add(&log, &other, true, envelope_like, sizeof(envelope_like), 7);
    const log_packet_t *p = packet_log_next(&log, 0);
    assert(p && p->ok && p->msg.id == 5 && p->raw_len == LOG_RAW && p->raw[LOG_RAW - 1] == 9 && p->t_ms == 7);
    amr_burst_t first = { .start = 0, .bins = 700, .keyed = true, .snr_db = 1 };
    assert(packet_log_burst(&log, &first, 8)); /* it is not known where they were */

    /* Many at once do not wait, and nothing is lost. */
    packet_log_clear(&log);
    for (int i = 0; i < 40; i++) {
        amr_burst_t burst = { .start = (uint64_t)i * 1000, .bins = 700, .keyed = true, .snr_db = (float)i };
        assert(packet_log_burst(&log, &burst, 5));
    }
    assert(log.signals == 40 - LOG_WAITING);
    packet_log_settle(&log, 1000);
    assert(log.signals == 40);
    printf("capture: %u packets, %u damaged, %u unknown signals, %u others\n", (unsigned)good, (unsigned)bad, (unsigned)unknown, (unsigned)steady);
}

/* ------------------------------------------------------- packets a minute */

static uint32_t sum(const uint16_t *counts, int n)
{
    uint32_t all = 0;
    for (int i = 0; i < n; i++) {
        all += counts[i];
    }
    return all;
}

static void test_rate(void)
{
    packet_rate_t r = { 0 };
    uint16_t out[RATE_STEPS];
    assert(packet_rate_get(&r, 0, AMR_PROTO_SCM, out) == 1 && out[0] == 0);
    packet_rate_add(&r, 0, AMR_PROTO_SCM);
    packet_rate_add(&r, 2, AMR_PROTO_SCM);
    packet_rate_add(&r, 2, AMR_PROTO_SCM);
    packet_rate_add(&r, 2, AMR_PROTO_R900);
    assert(packet_rate_get(&r, 3, AMR_PROTO_SCM, out) == 4);
    assert(out[0] == 1 && out[1] == 0 && out[2] == 2 && out[3] == 0);
    assert(packet_rate_get(&r, 3, AMR_PROTO_R900, out) == 4 && out[2] == 1 && sum(out, 4) == 1);
    packet_rate_add(&r, 2, AMR_PROTO_SCM); /* read while this one was waiting: counts as now */
    assert(packet_rate_get(&r, 3, AMR_PROTO_SCM, out) == 4 && out[2] == 2 && out[3] == 1);
    /* The oldest step goes when the next one begins. */
    assert(packet_rate_get(&r, RATE_STEPS - 1, AMR_PROTO_SCM, out) == RATE_STEPS && out[0] == 1 && sum(out, RATE_STEPS) == 4);
    assert(packet_rate_get(&r, RATE_STEPS, AMR_PROTO_SCM, out) == RATE_STEPS && out[1] == 2 && sum(out, RATE_STEPS) == 3);
    /* A long silence leaves nothing, except the total. */
    packet_rate_add(&r, 1000, AMR_PROTO_SCM);
    assert(packet_rate_get(&r, 1000 + RATE_STEPS - 1, AMR_PROTO_SCM, out) == RATE_STEPS && out[0] == 1 && sum(out, RATE_STEPS) == 1);
    assert(packet_rate_get(&r, 1000 + RATE_STEPS, AMR_PROTO_SCM, out) == RATE_STEPS && sum(out, RATE_STEPS) == 0);
    assert(r.total[AMR_PROTO_SCM] == 5 && r.total[AMR_PROTO_R900] == 1 && r.total[AMR_PROTO_IDM] == 0);
    /* Steady traffic: each step shows its own packets. */
    for (uint32_t step = 2000; step < 2100; step++) {
        for (uint32_t k = 0; k < step % 7; k++) {
            packet_rate_add(&r, step, AMR_PROTO_IDM);
        }
    }
    assert(packet_rate_get(&r, 2099, AMR_PROTO_IDM, out) == RATE_STEPS);
    for (uint32_t i = 0; i < RATE_STEPS; i++) {
        assert(out[i] == (2099 - RATE_STEPS + 1 + i) % 7);
    }
}

/* The same numbers on every computer, from 0 to 1. */
static double chance(void)
{
    static uint64_t x = 88172645463325252;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (double)(x >> 32) / 4294967296.0;
}

/* Packets come at random, `a_minute` on average. Returns the number of restarts. */
static int listen(quiet_t *q, double a_minute, int hours, int *told)
{
    int restarts = 0;
    for (int i = 0; i < hours * 360; i++) {
        uint32_t packets = 0;
        for (int k = 0; k < 100; k++) {
            packets += chance() < a_minute / 600;
        }
        restarts += quiet_listened(q, 10, packets);
        *told += quiet_too_long(q);
    }
    return restarts;
}

/* For how many seconds it has to be silent until the next restart. */
static uint32_t until_restart(quiet_t *q)
{
    uint32_t s = 10;
    while (!quiet_listened(q, 10, 0)) {
        s += 10;
        assert(s < 1000000);
    }
    return s;
}

static void test_quiet(void)
{
    assert(quiet_limit(600, 0, 0) == 600 && quiet_limit(600, 0, 5000) == 600);
    assert(quiet_limit(600, 100, 100) == 600);
    assert(quiet_limit(10800, 10, 36000) == 54000); /* once an hour */
    assert(quiet_limit(600, 1, UINT32_MAX) == UINT32_MAX);

    /* Nothing was ever heard, or hardly anything: there is nothing to miss. */
    quiet_t q = { 0 };
    int told = 0;
    assert(listen(&q, 0, 1000, &told) == 0 && !told);
    assert(!quiet_listened(&q, 10, 29));
    assert(listen(&q, 0, 1000, &told) == 0 && !told);

    /* Normal reception, however rare the packets are. 100 days each. A needless
     * restart is harmless, but must be very rare. A false alert must not happen. */
    static const double RATES[] = { 250, 10, 3, 1, 0.3, 0.05 };
    for (size_t i = 0; i < sizeof(RATES) / sizeof(RATES[0]); i++) {
        q = (quiet_t) { 0 };
        assert(listen(&q, RATES[i], 24 * 100, &told) <= (RATES[i] < 3) && !told);
        assert(q.span_s < 100 * 3600 && q.packets < 20000000);
    }

    /* Then it goes silent: restarted after 10 minutes, less and less often after
     * that, and the user is told soon after the first attempt. */
    q = (quiet_t) { 0 };
    listen(&q, 250, 5, &told);
    quiet_listened(&q, 10, 1);
    assert(!told && until_restart(&q) == 600 && !quiet_too_long(&q));
    for (int i = 0; i < 29; i++) {
        assert(!quiet_listened(&q, 10, 0) && !quiet_too_long(&q));
    }
    assert(!quiet_listened(&q, 10, 0) && quiet_too_long(&q)); /* 15 minutes */
    assert(until_restart(&q) == 900);
    assert(until_restart(&q) == 2400 && until_restart(&q) == 3600 && until_restart(&q) == 3600);
    assert(quiet_too_long(&q));

    /* One packet is enough to start over. */
    assert(!quiet_listened(&q, 10, 1) && !quiet_too_long(&q));
    assert(until_restart(&q) >= 600);

    /* Rare packets: it waits longer. One in 5 minutes on average. */
    q = (quiet_t) { 0 };
    listen(&q, 0.2, 48, &told);
    uint32_t s = until_restart(&q);
    assert(s > 1800 && s < 3 * 3600);

    /* Meters that stop at night: what the pause did to the average wears off. */
    q = (quiet_t) { 0 };
    for (int day = 0; day < 20; day++) {
        listen(&q, 30, 14, &told);
        listen(&q, 0, 10, &told);
    }
    listen(&q, 30, 14, &told);
    quiet_listened(&q, 10, 1);
    assert(until_restart(&q) == 600);
}

/* ---------------------------------------------------------------- readings */

static void test_readings(void)
{
    /* The numbers are in flash. */
    assert(PROTO_ORION == 6 && PROTO_ORION_ENDPOINT == 7 && PROTO_MBUS == 8);
    assert(!strcmp(protocol_name(PROTO_MBUS), "M-Bus") && !strcmp(protocol_name(PROTO_ORION), "ORION"));
    assert(!strcmp(protocol_name(0), amr_protocol_name(0)) && !strcmp(packet_name(PACKET_T1), "T1") && !strcmp(protocol_name(PROTO_COUNT), "?"));

    uint8_t types[PACKET_TYPES];
    assert(packet_types(REGION_AMERICA, false, types) == AMR_PROTO_COUNT && types[0] == 0);
    assert(packet_types(REGION_AMERICA, true, types) == AMR_PROTO_COUNT + 2 && types[AMR_PROTO_COUNT + 1] == PACKET_ORION_ENDPOINT);
    assert(packet_types(REGION_EUROPE, true, types) == 2 && types[0] == PACKET_T1 && types[1] == PACKET_C1);
    for (int p = 0; p < PROTO_COUNT; p++) {
        assert(protocol_heard(p, REGION_EUROPE, true) == (p == PROTO_MBUS));
        assert(protocol_heard(p, REGION_AMERICA, true) == (p != PROTO_MBUS));
        assert(protocol_heard(p, REGION_AMERICA, false) == (p < PROTO_ORION));
    }

    reading_t r;
    const amr_message_t scm = { .protocol = AMR_PROTO_SCM, .id = 7, .type = 7, .consumption = 123, .tamper = 3, .snr_db = 9 };
    reading_from_amr(&scm, &r);
    assert(r.readable && r.raw == 123 && r.id == 7 && r.packet == AMR_PROTO_SCM && meter_kind(r.protocol, r.type, 0) == METER_ELECTRIC);
    const orion_message_t orion = { .endpoint = true, .id = 8, .reading = 456, .leak = true };
    reading_from_orion(&orion, &r);
    assert(r.readable && r.raw == 456 && r.leak_now && r.protocol == PROTO_ORION_ENDPOINT && r.packet == PACKET_ORION_ENDPOINT);
    assert(meter_kind(r.protocol, r.type, 0) == METER_WATER);

    wmbus_address_t water, unknown, back;
    assert(wmbus_parse_id("KAM-12345678-1B-16", &water) && wmbus_parse_id("EFE-00000042-00-37", &unknown));
    back = mbus_address(water.number, mbus_origin(&water));
    assert(back.number == water.number && back.maker == water.maker && back.version == 0x1B && back.type == 0x16);
    assert(mbus_origin(&water) != mbus_origin(&unknown));

    wmbus_message_t m = { .address = water, .state = WMBUS_READ, .known = 1u << WMBUS_VOLUME | 1u << WMBUS_FLOW };
    m.value[WMBUS_VOLUME] = 123.4565;
    m.value[WMBUS_FLOW] = 0.25;
    reading_from_mbus(&m, 'T', 20, &r);
    assert(r.readable && r.raw == 123457 && r.what == WMBUS_VOLUME && r.known == 1u << WMBUS_FLOW && r.extra[WMBUS_FLOW] == 0.25f);
    assert(r.packet == PACKET_T1 && r.origin == mbus_origin(&water) && meter_kind(PROTO_MBUS, 0, r.origin) == METER_WATER);
    m.value[WMBUS_FLOW] = NAN; /* A meter can send that. JSON has no way to say it. */
    reading_from_mbus(&m, 'T', 20, &r);
    assert(r.readable && r.known == 0);
    /* Only something else than a water meter should show, or nothing that could be a reading. */
    m.known = 1u << WMBUS_FLOW;
    reading_from_mbus(&m, 'C', 20, &r);
    assert(!r.readable && r.state == WMBUS_NOTHING && r.packet == PACKET_C1);
    m.known = 1u << WMBUS_VOLUME;
    static const double BAD[] = { -1, 5e6, NAN, INFINITY };
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        m.value[WMBUS_VOLUME] = BAD[i];
        reading_from_mbus(&m, 'C', 20, &r);
        assert(!r.readable && r.state == WMBUS_NOTHING);
    }
    m.state = WMBUS_NEEDS_KEY;
    reading_from_mbus(&m, 'C', 20, &r);
    assert(!r.readable && r.state == WMBUS_NEEDS_KEY && r.id == water.number);

    /* A bill, warnings, and what only an earlier message told. */
    m = (wmbus_message_t) {
        .address = water, .state = WMBUS_READ, .known = 1u << WMBUS_VOLUME | 1u << WMBUS_ROOM_TEMP,
        .can_warn = 1 << WMBUS_LEAK | 1 << WMBUS_FAULT, .warnings = 1 << WMBUS_LEAK, .billed[WMBUS_VOLUME] = { true, 20251231, 100.5 },
    };
    m.value[WMBUS_VOLUME] = 123.4;
    m.value[WMBUS_ROOM_TEMP] = 21.5;
    reading_t first, second;
    reading_from_mbus(&m, 'T', 20, &first);
    assert(first.has_billed && first.billed == 100500 && first.billed_on == 20251231 && first.warnings == 1 << WMBUS_LEAK);
    m = (wmbus_message_t) { .address = water, .state = WMBUS_READ, .known = 1u << WMBUS_VOLUME, .can_warn = 1 << WMBUS_FAULT };
    m.value[WMBUS_VOLUME] = 123.5;
    reading_from_mbus(&m, 'T', 20, &second);
    assert(!second.has_billed && reading_extras(&second) != reading_extras(&first));
    reading_complete(&second, &first);
    assert(second.raw == 123500 && second.billed == 100500 && second.billed_on == 20251231 && second.extra[WMBUS_ROOM_TEMP] == 21.5f);
    assert(second.warnings == 1 << WMBUS_LEAK && second.can_warn == first.can_warn && reading_extras(&second) == reading_extras(&first));
    m.can_warn |= 1 << WMBUS_LEAK; /* and now it is over */
    reading_from_mbus(&m, 'T', 20, &r);
    reading_complete(&r, &second);
    assert(!r.warnings && r.has_billed);
    m.state = WMBUS_WRONG_KEY;
    reading_from_mbus(&m, 'T', 20, &r);
    reading_complete(&r, &second);
    assert(!r.readable && !r.known && !r.has_billed);
    char date[DATE_SIZE];
    date_text(20260105, date);
    assert(!strcmp(date, "2026-01-05") && !strcmp(warning_name(WMBUS_LEAK), "leak") && !strcmp(warning_name(WMBUS_WARNINGS), "?"));

    /* What is shown has to be the same in every unit, whether or not the radio knows its meter. */
    m = (wmbus_message_t) { .address = unknown, .state = WMBUS_READ, .known = 1u << WMBUS_ENERGY };
    m.value[WMBUS_ENERGY] = 4321.5;
    reading_from_mbus(&m, 'T', 20, &r);
    assert(r.readable && r.what == WMBUS_ENERGY && meter_kind(PROTO_MBUS, 0, r.origin) == METER_UNKNOWN);
    assert(fabs(r.raw * mbus_scale(r.origin, METER_ELECTRIC, "kWh") - 4321.5) < 1e-6);
    assert(fabs(r.raw * mbus_scale(r.origin, METER_HEAT, "kWh") - 4321.5) < 1e-6);
    assert(fabs(r.raw * mbus_scale(r.origin, METER_HEAT, "GJ") - 15.5574) < 1e-6);
    wmbus_address_t electricity = unknown;
    electricity.type = WMBUS_TYPE_ELECTRICITY;
    m.address = electricity;
    reading_from_mbus(&m, 'T', 20, &r);
    assert(r.raw == 4321500 && fabs(r.raw * mbus_scale(r.origin, METER_ELECTRIC, "MWh") - 4.3215) < 1e-9);
    assert(fabs(100000 * mbus_scale(mbus_origin(&water), METER_WATER, "gal") - 26417.2052) < 1e-3);
    assert(mbus_scale(mbus_origin(&water), METER_WATER, "kWh") == 0);

    assert(unit_fits(METER_ELECTRIC, "kWh") && unit_fits(METER_WATER, "gal") && unit_fits(METER_GAS, "m³") && unit_fits(METER_ALLOCATOR, "units"));
    assert(!unit_fits(METER_GAS, "gal") && !unit_fits(METER_WATER, "") && !unit_fits(METER_UNKNOWN, "kWh") && !unit_fits(METER_ELECTRIC, "GJ"));
}

int main(void)
{
    test_names();
    test_ports();
    test_address();
    test_history();
    test_kept_history();
    test_tuning();
    test_capture();
    test_rate();
    test_quiet();
    test_readings();
    puts("settings tests passed");
    return 0;
}

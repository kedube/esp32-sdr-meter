/* SPDX-License-Identifier: Apache-2.0
 *
 * Tests of the names on the network, the history of the meters and of what the
 * automatic tuning tries. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "history.h"
#include "names.h"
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
static tune_try_t run(const place_t *place, uint32_t freq_hz, uint8_t gain, uint32_t iq_rate, int *listens)
{
    static tune_plan_t p;
    tune_plan_init(&p, freq_hz, gain, iq_rate, 4);
    tune_try_t *t;
    *listens = 0;
    for (int left = tune_plan_left(&p); (t = tune_plan_next(&p)); left = tune_plan_left(&p)) {
        assert(tune_plan_left(&p) < left); /* the time left only goes down */
        assert(t->freq_hz == freq_hz || (t->freq_hz >= 902000000 && t->freq_hz <= 928000000));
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

    /* Outside the band, as on a board set up for something else. */
    place_t place = { .best_mhz = 912, .best_gain = 15, .clips_from = 99, .per_minute = 5 };
    tune_try_t t = run(&place, 868000000, 15, 6000000, &listens);
    assert(t.freq_hz >= 905000000 && t.freq_hz <= 920000000);
}

int main(void)
{
    test_names();
    test_history();
    test_tuning();
    puts("settings tests passed");
    return 0;
}

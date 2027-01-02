/* SPDX-License-Identifier: Apache-2.0
 *
 * Runs the driver against made-up chips, which only remember what is written to them, and
 * checks that this adds up to the right frequency, rate and gain. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "rtlsdr.h"

static struct {
    uint8_t demod[2][256], sys[16], tuner[32];
    uint16_t endpoint, packet; /* USB */
    uint8_t address, fine, code, pointer;
    bool locks;
    int requests, fail_from, fail_to; /* these requests are refused */
    uint32_t waited;
} chip;

static uint8_t mirrored(uint8_t v)
{
    uint8_t out = 0;
    for (int i = 0; i < 8; i++) {
        out |= (uint8_t)((v >> i & 1) << (7 - i));
    }
    return out;
}

static uint8_t tuner_status(int reg)
{
    return mirrored(reg == 0 ? 0x96 : reg == 2 ? chip.locks << 6 : reg == 4 ? chip.fine << 4 | chip.code : 0);
}

int rtlsdr_control(bool in, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    uint8_t *d = data;
    chip.requests++;
    if (chip.requests >= chip.fail_from && chip.requests < chip.fail_to) {
        return -1;
    }
    assert(len >= 1 && len <= 8 && in == !(index & 0x10));
    switch (index & 0xF00) {
    case 0x000:
        if (in) {
            assert(index == 0x0A && value == 0x0120);
            break;
        }
        assert((value & 0xFF) == 0x20 && (index & 0x0F) < 2);
        memcpy(chip.demod[index & 0x0F] + (value >> 8), d, len);
        break;
    case 0x100:
        if (value == 0x2148) {
            chip.endpoint = (uint16_t)(d[0] | d[1] << 8);
        } else if (value == 0x2158) {
            chip.packet = (uint16_t)(d[0] | d[1] << 8);
        }
        break;
    case 0x200:
        assert(value >> 4 == 0x300 && len == 1);
        if (in) {
            d[0] = chip.sys[value & 15];
        } else {
            chip.sys[value & 15] = d[0];
        }
        break;
    case 0x600:
        if (value != chip.address || !(chip.demod[1][1] & 0x08)) { /* nobody there, or not connected */
            return -1;
        }
        for (int i = 0; in && i < len; i++) {
            d[i] = tuner_status(i);
        }
        if (!in) {
            assert(d[0] + len - 1 <= 32 && (len == 1 || d[0] >= 5));
            memcpy(chip.tuner + d[0], d + 1, len - 1u);
        }
        break;
    default:
        assert(0);
    }
    return len;
}

void rtlsdr_wait(uint32_t ms)
{
    chip.waited += ms;
}

static void plug_in(uint8_t address, uint8_t fine)
{
    memset(&chip, 0, sizeof(chip));
    chip.address = address;
    chip.fine = fine;
    chip.code = 5;
    chip.locks = true;
    chip.sys[4] = 0xFF; /* all pins are inputs */
}

/* What the tuner mixes with, in MHz. */
static double oscillator(void)
{
    const uint8_t *r = chip.tuner;
    const double ratio = 13 + 4 * (r[0x14] & 0x3F) + (r[0x14] >> 6) + (r[0x12] & 8 ? 0 : (r[0x15] | r[0x16] << 8) / 65536.0);
    return 28.8 * 2 * ratio / (2 << (r[0x10] >> 5));
}

/* How far the RTL2832U moves the spectrum, in MHz. */
static double shifted(void)
{
    const uint8_t *r = chip.demod[1];
    const int32_t v = (r[0x19] & 0x3F) << 16 | r[0x1A] << 8 | r[0x1B];
    return (v & 0x200000 ? v - 0x400000 : v) * 28.8 / 4194304;
}

static void test_model(const char *maker, const char *model, uint8_t address, uint8_t fine, const char *expected, bool notch, bool converter)
{
    const char *tuner;
    plug_in(address, fine);
    assert(rtlsdr_init(maker, model, &tuner) && tuner && !strcmp(tuner, expected));
    const uint8_t *d = chip.demod[1];
    assert((d[0x9F] << 24 | d[0xA0] << 16 | d[0xA1] << 8 | d[0xA2]) == 28800000 / RTLSDR_RATE * 4194304);
    assert(chip.packet == 512 && chip.demod[0][0x19] == 0x05 && (chip.tuner[0x0A] & 0x0F) == 5);
    /* The converter for short wave is switched off on those that have one. */
    assert(converter == (chip.sys[1] & chip.sys[3] & ~chip.sys[4] & 0x20) >> 5);

    for (uint32_t khz = 860000; khz <= 930000; khz += 777) {
        assert(rtlsdr_tune(khz * 1000, 18, false) && rtlsdr_locked());
        const double hears = oscillator() + shifted();
        if (fabs(hears - khz / 1000.0) > 0.001) {
            printf("%s: %.4f MHz instead of %.4f\n", model, hears, khz / 1000.0);
            assert(0);
        }
        assert(fabs(shifted() + 3.57) < 0.00001 && d[0x15] == 1 && !(d[1] & 0x0C));
        assert((chip.tuner[0x05] & 0x60) == 0 && !(chip.tuner[0x06] & 0x08)); /* the input */
        assert((chip.tuner[0x17] & 0x08) == (notch ? 0x08 : 0) && (chip.tuner[0x1A] & 0xC3) == 0x40 && !chip.tuner[0x1B]);
    }

    /* More with every step, and only by hand. */
    int before = -1;
    for (unsigned gain = 0; gain <= RTLSDR_GAIN_MAX; gain++) {
        assert(rtlsdr_tune(915500000, gain, gain & 1));
        const int first = chip.tuner[0x05] & 15, mixer = chip.tuner[0x07] & 15;
        assert((chip.tuner[0x05] & 0x10) && !(chip.tuner[0x07] & 0x10) && (chip.tuner[0x0C] & 0x9F) == 0x08);
        assert(first + mixer > before && (first == mixer || first == mixer + 1));
        before = first + mixer;
        assert((chip.sys[1] & 1) == (gain & 1) && (chip.sys[3] & 1) && !(chip.sys[4] & 1)); /* bias tee */
    }
    assert(before == 28);
    rtlsdr_tune(915500000, 255, false);
    assert((chip.tuner[0x05] & 15) + (chip.tuner[0x07] & 15) == 28);

    chip.endpoint = 1;
    assert(rtlsdr_start() && chip.endpoint == 0);
    rtlsdr_stop();
    assert(chip.endpoint == 0x0210 && (chip.tuner[0x11] & 0xC0) == 0); /* oscillator off */
    assert(!rtlsdr_tune(915500000, 18, false));
}

static void test_problems(void)
{
    const char *tuner;
    plug_in(0xC6, 0); /* another tuner */
    assert(rtlsdr_init("Realtek", "RTL2838UHIDIR", &tuner) && !tuner);
    assert(!rtlsdr_tune(915500000, 18, false) && !rtlsdr_start());
    rtlsdr_stop();

    plug_in(0x34, 2);
    chip.locks = false; /* goes on, but tells */
    assert(rtlsdr_init("", "", &tuner) && tuner && rtlsdr_tune(915500000, 18, false) && !rtlsdr_locked());

    plug_in(0x34, 2);
    chip.code = 15; /* means 0 */
    assert(rtlsdr_init("", "", &tuner) && !(chip.tuner[0x0A] & 15));

    /* Refused for a moment or for good, at any time. */
    plug_in(0x34, 2);
    assert(rtlsdr_init("", "", &tuner));
    const int all = chip.requests;
    int recovered = 0;
    for (int from = 1; from <= all; from++) {
        plug_in(0x34, 2);
        chip.fail_from = from;
        chip.fail_to = from + 2;
        recovered += rtlsdr_init("", "", &tuner) && tuner;
        plug_in(0x34, 2);
        chip.fail_from = from;
        chip.fail_to = 1000000;
        assert(!rtlsdr_init("", "", &tuner) && chip.requests < from + 10 && chip.waited < 1000);
    }
    assert(recovered >= all - 3); /* not while it looks for the tuner */
}

int main(void)
{
    assert(rtlsdr_known(0x0BDA, 0x2838) && rtlsdr_known(0x0BDA, 0x2832) && !rtlsdr_known(0x1D50, 0x60A1));
    test_model("RTLSDRBlog", "Blog V3", 0x34, 2, "R820T", false, false);
    test_model("Realtek", "RTL2838UHIDIR", 0x34, 2, "R820T", false, false);
    test_model("RTLSDRBlog", "Blog V4L", 0x34, 1, "R828S", false, true);
    test_model("RTLSDRBlog", "Blog V4", 0x74, 1, "R828D", true, true);
    test_problems();
    printf("ok\n");
    return 0;
}

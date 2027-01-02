/*
 * Copyright 2013 Google Inc.
 * Copyright 2024 Jacobo Tarrio Barreiro
 * SPDX-License-Identifier: Apache-2.0
 *
 * A translation to C of the parts of webrtlsdr (https://github.com/jtarrio/webrtlsdr) that
 * meters need, see THIRD_PARTY_NOTICES.md. Changed: fixed sample rate, gain in the steps of
 * this project, no frequencies below 24 MHz, no automatic gain, one setting of the
 * oscillator, and the V4L.
 *
 * The tuner moves the wanted frequency to 3.57 MHz. The RTL2832U digitizes that at 28.8
 * MS/s, moves it to zero and brings the rate down.
 */
#include "rtlsdr.h"

#include <string.h>

#define CRYSTAL 28800000u
#define IF_HZ 3570000u /* where the tuner puts the wanted frequency */

/* wIndex of the requests; the tuner is on an I2C bus */
#define BLOCK_DEMOD 0x000
#define BLOCK_USB 0x100
#define BLOCK_SYS 0x200
#define BLOCK_I2C 0x600
#define WRITE 0x10

#define USB_SYSCTL 0x2000
#define USB_EPA_CTL 0x2148
#define USB_EPA_MAXPKT 0x2158
#define GPIO_OUT 0x3001
#define GPIO_OUT_ENABLE 0x3003
#define GPIO_DIRECTION 0x3004
#define DEMOD_CTL 0x3000
#define DEMOD_CTL1 0x300B

#define GPIO_BIAS_TEE 0
#define GPIO_HF_OFF 5 /* V4 and V4L: takes the converter for short wave out of the way */

#define ADDRESS_R820T 0x34 /* also of the R820T2, R860 and R828S */
#define ADDRESS_R828D 0x74
#define TUNER_ID 0x69

#define FIRST_REG 0x05
#define REGS 27

static bool s_ok;         /* nothing has failed since the start of the current call */
static uint8_t s_tuner;   /* its address, or 0 */
static uint8_t s_vco_ref; /* differs between tuners */
static bool s_notch;      /* has filters against strong broadcasters, which are far from any meter */
static uint8_t s_regs[REGS]; /* what was written to the tuner, which cannot be read back */
static bool s_locked;

/* --------------------------------------------------------------- registers */

static void transfer(bool in, uint16_t value, uint16_t index, uint8_t *data, uint16_t len)
{
    for (uint32_t pause = 5; s_ok; pause += 5) {
        const int got = rtlsdr_control(in, value, index, data, len);
        if (in ? got == len : got >= 0) {
            return;
        }
        s_ok = pause <= 15; /* it is sometimes busy for a moment */
        rtlsdr_wait(pause);
    }
}

static void write_usb(uint16_t reg, uint16_t value, uint16_t len)
{
    uint8_t data[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
    transfer(false, reg, BLOCK_USB | WRITE, data, len);
}

static void write_sys(uint16_t reg, uint8_t value)
{
    transfer(false, reg, BLOCK_SYS | WRITE, &value, 1);
}

static uint8_t read_sys(uint16_t reg)
{
    uint8_t value = 0;
    transfer(true, reg, BLOCK_SYS, &value, 1);
    return value;
}

static void write_demod_bytes(uint8_t page, uint8_t reg, uint8_t *data, uint16_t len)
{
    uint8_t done;
    transfer(false, (uint16_t)(reg << 8 | 0x20), BLOCK_DEMOD | page | WRITE, data, len);
    transfer(true, 0x0120, BLOCK_DEMOD | 0x0A, &done, 1); /* takes effect with this */
}

static void write_demod(uint8_t page, uint8_t reg, uint8_t value)
{
    write_demod_bytes(page, reg, &value, 1);
}

static void set_gpio(int pin, bool on)
{
    const uint8_t bit = (uint8_t)(1 << pin);
    write_sys(GPIO_DIRECTION, read_sys(GPIO_DIRECTION) & (uint8_t)~bit);
    write_sys(GPIO_OUT_ENABLE, read_sys(GPIO_OUT_ENABLE) | bit);
    const uint8_t out = read_sys(GPIO_OUT);
    write_sys(GPIO_OUT, on ? out | bit : out & (uint8_t)~bit);
}

/* The tuner is only on the bus while it is needed, as the traffic there disturbs it. */
static void connect_tuner(bool on)
{
    write_demod(1, 0x01, on ? 0x18 : 0x10);
}

static void write_regs(uint8_t reg, int count)
{
    for (int step; count > 0; count -= step, reg = (uint8_t)(reg + step)) {
        uint8_t data[8] = { reg };
        step = count < 7 ? count : 7;
        memcpy(data + 1, &s_regs[reg - FIRST_REG], (size_t)step);
        transfer(false, s_tuner, BLOCK_I2C | WRITE, data, (uint16_t)(1 + step));
    }
}

/* Only for the next write_regs(). */
static void prepare(uint8_t reg, uint8_t value, uint8_t mask)
{
    uint8_t *r = &s_regs[reg - FIRST_REG];
    *r = (uint8_t)((*r & ~mask) | (value & mask));
}

static void set(uint8_t reg, uint8_t value, uint8_t mask)
{
    prepare(reg, value, mask);
    write_regs(reg, 1);
}

/* The tuner sends the lowest bit first, and always starts with register 0. */
static uint8_t read_tuner(uint8_t reg)
{
    uint8_t data[5] = { 0 };
    transfer(false, s_tuner, BLOCK_I2C | WRITE, data, 1);
    transfer(true, s_tuner, BLOCK_I2C, data, (uint16_t)(reg + 1));
    uint8_t v = data[reg];
    v = (uint8_t)(v >> 4 | v << 4);
    v = (uint8_t)((v & 0xCC) >> 2 | (v & 0x33) << 2);
    return (uint8_t)((v & 0xAA) >> 1 | (v & 0x55) << 1);
}

/* ------------------------------------------------------------------- tuner */

static bool find_tuner(uint8_t address)
{
    /* Nobody answers at the wrong address, which is not an error. */
    uint8_t value = 0;
    return s_ok && rtlsdr_control(false, address, BLOCK_I2C | WRITE, &value, 1) >= 0 &&
           rtlsdr_control(true, address, BLOCK_I2C, &value, 1) == 1 && value == TUNER_ID;
}

static bool wait_for_lock(void)
{
    for (uint32_t pause = 5; s_ok && pause <= 20; pause += 5) {
        if (read_tuner(2) & 0x40) {
            return true;
        }
        rtlsdr_wait(pause);
    }
    return false;
}

static void set_pll(uint32_t hz)
{
    set(0x10, 0x00, 0x10); /* reference not divided */
    set(0x1A, 0x00, 0x0C); /* settles fast */
    set(0x12, 0x80, 0xE0); /* current of the oscillator */

    /* The oscillator runs between 1.77 and 3.54 GHz. */
    int divider = 0;
    while (divider < 6 && (uint64_t)hz << (divider + 1) <= 1770000000u) {
        divider++;
    }
    const uint64_t vco = (uint64_t)hz << (divider + 1);
    const uint8_t fine = read_tuner(4) >> 4 & 3;
    if (fine > s_vco_ref && divider > 0) {
        divider--;
    } else if (fine < s_vco_ref && divider < 6) {
        divider++;
    }
    const uint32_t whole = (uint32_t)(vco / (2 * CRYSTAL)), rest = (uint32_t)(vco % (2 * CRYSTAL));
    const uint32_t part = (uint32_t)(((uint64_t)rest << 15) / CRYSTAL); /* 65536 would be 1 */
    prepare(0x10, (uint8_t)(divider << 5), 0xE0);
    prepare(0x12, rest ? 0x00 : 0x08, 0x08);
    prepare(0x14, (uint8_t)((whole - 13) / 4 | (whole - 13) % 4 << 6), 0xFF);
    prepare(0x15, (uint8_t)part, 0xFF);
    prepare(0x16, (uint8_t)(part >> 8), 0xFF);
    write_regs(0x10, 7);

    s_locked = wait_for_lock();
    if (!s_locked) {
        set(0x12, 0x60, 0xE0); /* more current */
        s_locked = wait_for_lock();
    }
    set(0x1A, 0x08, 0x08); /* stays calm */
}

/* The filters in front of the mixer. */
static void set_filters(uint32_t hz)
{
    static const struct { uint16_t mhz; uint8_t open_drain, filter, corners; } BANDS[] = {
        { 0, 8, 0x02, 0xDF },   { 50, 8, 0x02, 0xBE },  { 55, 8, 0x02, 0x8B },  { 60, 8, 0x02, 0x7B },
        { 65, 8, 0x02, 0x69 },  { 70, 8, 0x02, 0x58 },  { 75, 0, 0x02, 0x44 },  { 90, 0, 0x02, 0x34 },
        { 110, 0, 0x02, 0x24 }, { 140, 0, 0x02, 0x14 }, { 180, 0, 0x02, 0x13 }, { 250, 0, 0x02, 0x11 },
        { 280, 0, 0x02, 0x00 }, { 310, 0, 0x41, 0x00 }, { 588, 0, 0x40, 0x00 },
    };
    unsigned b = sizeof(BANDS) / sizeof(BANDS[0]) - 1;
    while (hz < BANDS[b].mhz * 1000000u) {
        b--;
    }
    set(0x17, s_notch ? 0x08 : BANDS[b].open_drain, 0x08);
    set(0x1A, BANDS[b].filter, 0xC3);
    set(0x1B, BANDS[b].corners, 0xFF);
    set(0x10, 0x00, 0x0B); /* crystal: high swing, no capacitor */
    set(0x08, 0x00, 0x3F); /* mirror frequencies: not calibrated */
    set(0x09, 0x00, 0x3F);
}

/* Returns what makes the filter behind the mixer as wide as it should be. */
static uint8_t calibrate(void)
{
    uint8_t code = 0;
    for (int i = 0; i < 2; i++) {
        set(0x0B, 0x60, 0x60);
        set(0x0F, 0x04, 0x04); /* clock on */
        set(0x10, 0x00, 0x03);
        set_pll(56000000);
        set(0x0B, 0x10, 0x10); /* start */
        set(0x0B, 0x00, 0x10);
        set(0x0F, 0x00, 0x04);
        code = read_tuner(4) & 0x0F;
        if (code == 0 || code == 0x0F) {
            return 0;
        }
    }
    return code;
}

static void init_tuner(void)
{
    /* From register 5 on. */
    static const uint8_t START[REGS] = {
        0x83, 0x32, 0x75, 0xC0, 0x40, 0xD6, 0x6C, 0xF5, 0x63, 0x75, 0x68, 0x64, 0x83, 0x80,
        0x00, 0x0F, 0x00, 0xC0, 0x30, 0x48, 0xCC, 0x60, 0x00, 0x54, 0xAE, 0x4A, 0xC0,
    };
    memcpy(s_regs, START, sizeof(s_regs));
    write_regs(FIRST_REG, REGS);
    rtlsdr_wait(5);
    set(0x0C, 0x00, 0x0F);
    set(0x13, 0x31, 0x3F);
    set(0x1D, 0x00, 0x38);
    const uint8_t code = calibrate();
    /* The filter behind the mixer: 6 MHz wide. */
    set(0x0A, 0x10 | code, 0x1F);
    set(0x0B, 0x6B, 0xEF);
    set(0x07, 0x00, 0x80); /* lower side band */
    set(0x06, 0x10, 0x30);
    set(0x1E, 0x40, 0x60);
    set(0x05, 0x00, 0x80); /* output for a second tuner */
    set(0x1F, 0x00, 0x80);
    set(0x0F, 0x00, 0x80);
    set(0x19, 0x60, 0x60);
    /* How the amplifiers react to strong signals. */
    set(0x1D, 0xE5, 0xC7);
    set(0x1C, 0x24, 0xF8);
    set(0x0D, 0x53, 0xFF);
    set(0x0E, 0x75, 0xFF);
    /* The input: "air", which is the one for these frequencies in all RTL-SDRs. */
    set(0x05, 0x00, 0x60);
    set(0x06, 0x00, 0x08);
    set(0x11, 0x38, 0x38); /* of the oscillator's control loop */
    set(0x17, 0x30, 0x30);
    set(0x0A, 0x40, 0x60);
    set(0x1D, 0x00, 0x38);
    set(0x1C, 0x00, 0x04);
    set(0x06, 0x00, 0x40);
    set(0x1A, 0x30, 0x30);
    set(0x1D, 0x18, 0x38);
    set(0x1C, 0x24, 0x04);
    set(0x1E, 0x0D, 0x1F);
    set(0x1A, 0x20, 0x30);
}

static void set_gain(unsigned gain)
{
    /* One step more of the first amplifier and of the mixer in turn, up to 14 of each. That
     * is 0 to 50 dB. The last amplifier stays at 16 dB. */
    const unsigned steps = (gain * 28 + RTLSDR_GAIN_MAX / 2) / RTLSDR_GAIN_MAX;
    set(0x05, (uint8_t)(0x10 | (steps + 1) / 2), 0x1F);
    set(0x07, (uint8_t)(steps / 2), 0x1F);
    set(0x0C, 0x08, 0x9F);
}

/* ----------------------------------------------------------------- RTL2832U */

static void init_demod(void)
{
    /* Low-pass at 28.8 MS/s: half of 32 taps, the first 8 of them with 8 bits, then 12. */
    static const uint8_t TAPS[20] = {
        0xCA, 0xDC, 0xD7, 0xD8, 0xE0, 0xF2, 0x0E, 0x35, 0x06, 0x50, 0x9C, 0x0D, 0x71, 0x11, 0x14, 0x71, 0x74, 0x19, 0x41, 0xA5,
    };
    write_usb(USB_SYSCTL, 0x09, 1);
    write_usb(USB_EPA_MAXPKT, 512, 2);
    write_usb(USB_EPA_CTL, 0x0210, 2);
    write_sys(DEMOD_CTL1, 0x22);
    write_sys(DEMOD_CTL, 0xE8); /* clock and converters on */
    write_demod(1, 0x01, 0x14); /* reset */
    write_demod(1, 0x01, 0x10);
    write_demod(1, 0x15, 0x00);
    for (uint8_t reg = 0x16; reg <= 0x1B; reg++) {
        write_demod(1, reg, 0x00);
    }
    for (uint8_t i = 0; i < sizeof(TAPS); i++) {
        write_demod(1, 0x1C + i, TAPS[i]);
    }
    write_demod(0, 0x19, 0x05); /* only pass on samples, no digital gain control */
    write_demod(1, 0x93, 0xF0);
    write_demod(1, 0x94, 0x0F);
    write_demod(1, 0x11, 0x00);
    write_demod(1, 0x04, 0x00);
    write_demod(0, 0x61, 0x60);
    write_demod(0, 0x06, 0x80);
    write_demod(1, 0xB1, 0x1B);
    write_demod(0, 0x0D, 0x83);
}

/* What the tuner sends comes from one converter only, at IF_HZ, and mirrored. */
static void set_up_rate(void)
{
    write_demod(1, 0xB1, 0x1A);
    write_demod(0, 0x08, 0x4D);
    write_demod(1, 0x15, 0x01);
    const uint32_t shift = -(uint32_t)(((uint64_t)IF_HZ << 22) / CRYSTAL);
    write_demod(1, 0x19, shift >> 16 & 0x3F);
    write_demod(1, 0x1A, (uint8_t)(shift >> 8));
    write_demod(1, 0x1B, (uint8_t)shift);
    write_demod(1, 0x3E, 0); /* correction of the crystal */
    write_demod(1, 0x3F, 0);
    _Static_assert(CRYSTAL % RTLSDR_RATE == 0, "see the next line");
    const uint32_t ratio = CRYSTAL / RTLSDR_RATE << 22;
    uint8_t bytes[4] = { ratio >> 24, ratio >> 16 & 0xFF, ratio >> 8 & 0xFF, ratio & 0xFF };
    write_demod_bytes(1, 0x9F, bytes, 2);
    write_demod_bytes(1, 0xA1, bytes + 2, 2);
    write_demod(1, 0x01, 0x14);
    write_demod(1, 0x01, 0x10);
}

bool rtlsdr_known(uint16_t vendor, uint16_t product)
{
    return vendor == 0x0BDA && (product == 0x2832 || product == 0x2838);
}

bool rtlsdr_init(const char *maker, const char *model, const char **tuner)
{
    const bool blog = !strcmp(maker, "RTLSDRBlog");
    const bool v4 = blog && !strcmp(model, "Blog V4"), v4l = blog && !strcmp(model, "Blog V4L");
    s_ok = true;
    s_locked = false;
    s_tuner = 0;
    s_notch = v4;
    *tuner = NULL;
    init_demod();
    connect_tuner(true);
    if (find_tuner(ADDRESS_R820T)) {
        s_tuner = ADDRESS_R820T;
        s_vco_ref = v4l ? 1 : 2;
        *tuner = v4l ? "R828S" : "R820T"; /* its successors R820T2 and R860 look the same */
    } else if (find_tuner(ADDRESS_R828D)) {
        s_tuner = ADDRESS_R828D;
        s_vco_ref = 1;
        *tuner = "R828D";
    }
    if (!s_tuner) {
        connect_tuner(false);
        return s_ok;
    }
    init_tuner();
    connect_tuner(false);
    if (v4 || v4l) {
        set_gpio(GPIO_HF_OFF, true);
    }
    set_up_rate();
    return s_ok;
}

bool rtlsdr_tune(uint32_t freq_hz, unsigned gain, bool bias_tee)
{
    s_ok = s_tuner != 0;
    connect_tuner(true);
    set_filters(freq_hz + IF_HZ);
    set_pll(freq_hz + IF_HZ);
    set_gain(gain < RTLSDR_GAIN_MAX ? gain : RTLSDR_GAIN_MAX);
    connect_tuner(false);
    set_gpio(GPIO_BIAS_TEE, bias_tee);
    return s_ok;
}

bool rtlsdr_locked(void)
{
    return s_locked;
}

bool rtlsdr_start(void)
{
    s_ok = s_tuner != 0;
    write_usb(USB_EPA_CTL, 0x0210, 2); /* drop what is there */
    write_usb(USB_EPA_CTL, 0x0000, 2);
    return s_ok;
}

void rtlsdr_stop(void)
{
    static const uint8_t SLEEP[][2] = {
        { 0x06, 0xB1 }, { 0x05, 0xB3 }, { 0x07, 0x3A }, { 0x08, 0x40 }, { 0x09, 0xC0 }, { 0x0A, 0x3A },
        { 0x0C, 0x35 }, { 0x0F, 0x68 }, { 0x11, 0x03 }, { 0x17, 0xF4 }, { 0x19, 0x0C },
    };
    s_ok = s_tuner != 0;
    write_usb(USB_EPA_CTL, 0x0210, 2);
    connect_tuner(true);
    for (unsigned i = 0; i < sizeof(SLEEP) / sizeof(SLEEP[0]); i++) {
        set(SLEEP[i][0], SLEEP[i][1], 0xFF);
    }
    connect_tuner(false);
    s_tuner = 0;
}

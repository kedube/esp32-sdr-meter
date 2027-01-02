/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Reads Badger ORION water meters (North America, 902 to 928 MHz) from a short piece
 * of the raw ADC stream of an Airspy Mini / R2, or of what orion_iq.c makes of the 8-bit
 * I and Q of an RTL-SDR.
 *
 * They key the frequency and change the channel, so there is no fixed place to listen.
 * But each transmission is a burst of a few milliseconds that the energy already gives
 * away: amr_decoder.h reports those. This finds the channel of a burst and reads it.
 *
 * Portable C with no ESP-IDF dependencies, so it can be tested on a PC.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ORION_RAW_MAX 23

/** Where to look for a message. In samples since the start of the stream. */
typedef struct {
    uint64_t from;
    uint32_t quiet, count; /**< See orion_decode() */
} orion_piece_t;

/**
 * Which piece to cut out for a burst that amr_decoder.h reports, all in its bins of `bin`
 * samples. Returns false if the burst is too short or too long for a message.
 */
bool orion_find_piece(uint64_t start, uint32_t bins, uint32_t length, uint32_t bin, orion_piece_t *out);

typedef struct {
    bool     endpoint;  /**< ORION Endpoint (from about 2014). Else the classic ORION. */
    uint32_t id;        /**< Classic: only the last 24 bits of the serial number */
    uint32_t reading;   /**< In the resolution of the meter */
    uint32_t daily;     /**< Endpoint: another, older reading, or 0 */
    uint8_t  flags;     /**< Not known what they mean */
    bool     leak;      /**< Endpoint only */
    uint8_t  raw_len;
    uint8_t  raw[ORION_RAW_MAX]; /**< With checksum, without what makes the radio signal even */
    float    snr_db;    /**< In the channel, compared to the noise before it */
    int32_t  offset_hz; /**< From the middle of the band */
} orion_message_t;

/** Writes `count` samples, counted from the start of the piece, as -2048 to 2047. */
typedef void (*orion_read_t)(void *ctx, uint32_t at, int16_t *out, uint32_t count);

/** Bytes of work space for orion_decode(). Must be at least 8-byte aligned. */
size_t orion_size(void);

/**
 * @param adc_rate  Real ADC sample rate: 6 or 12 MS/s
 * @param quiet     Samples before the signal, for getting to know the noise
 * @param count     All samples, with those
 */
bool orion_decode(void *mem, uint32_t adc_rate, orion_read_t read, void *ctx, uint32_t quiet, uint32_t count,
                  orion_message_t *out);

/* ---------------------------------------------------------------- RTL-SDR */

/** Pairs of I and Q per second, and the real samples that orion_from_iq8() makes of them. */
#define ORION_IQ8_RATE 2400000u
#define ORION_IQ8_ADC_RATE 6000000u

/** Real sample `n` is made of this pair and the ORION_IQ8_BEFORE pairs before it. */
#define ORION_IQ8_PAIR(n) ((n) * 2 / 5)
#define ORION_IQ8_BEFORE 15u

/** Call once before orion_from_iq8(). */
void orion_iq8_init(void);

/**
 * Writes `count` real samples from number `n` on, as -2048 to 2047. The frequency that the
 * RTL-SDR is tuned to is then at a quarter of the rate, as from an Airspy.
 *
 * @param iq  Starts with pair ORION_IQ8_PAIR(n) - ORION_IQ8_BEFORE
 */
void orion_from_iq8(const uint8_t *iq, uint64_t n, int16_t *out, uint32_t count);

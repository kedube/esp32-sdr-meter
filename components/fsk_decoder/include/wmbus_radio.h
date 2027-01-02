/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Receives wireless M-Bus (EN 13757-4), which European utility meters use, from the raw
 * real-valued 12-bit ADC stream of an Airspy Mini / R2, or from the 8-bit I and Q of an
 * RTL-SDR. It has to be tuned to the channel, 868.95 MHz. Modes T1 and C1, both at 100
 * kchips/s.
 *
 * Portable C with no ESP-IDF dependencies, so it can be tested on a PC.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** The longest frame, without checksums: the length byte and what it counts. */
#define WMBUS_FRAME_MAX 256

typedef struct {
    char     mode;    /**< 'T' or 'C' */
    char     format;  /**< 'A' or 'B', how the checksums are arranged */
    bool     ok;      /**< All checksums are right. Else only the first `len` bytes are. */
    uint16_t len;
    uint8_t  data[WMBUS_FRAME_MAX]; /**< Without checksums, starting with the length byte */
    float    snr_db;     /**< In the channel, compared to the noise */
    float    offset_khz; /**< How far off the channel */
} wmbus_frame_t;

typedef void (*wmbus_frame_cb_t)(const wmbus_frame_t *frame, void *ctx);

typedef struct {
    uint64_t samples;      /**< Real ADC samples, or pairs of I and Q, consumed */
    uint32_t candidates;   /**< Starts of a frame tried */
    uint32_t frames_t, frames_c; /**< Without damaged ones */
    float    level_dbfs;   /**< Mean input power, 0 dBFS = full-scale sine */
    float    clip_percent; /**< Share of inspected samples at the ADC rails */
} wmbus_radio_stats_t;

typedef struct wmbus_radio wmbus_radio_t;

/** Bytes needed by wmbus_radio_init(). Must be at least 8-byte aligned. */
size_t wmbus_radio_size(void);

/**
 * @param adc_rate  Real ADC sample rate, twice the Airspy "IQ" rate: 6 or 12 MS/s
 * @param packed    8 samples in three 32-bit words, or one in each 16-bit word
 * @param cb        Gets every frame, and damaged ones whose address could be read
 * @return NULL if adc_rate is unsupported
 */
wmbus_radio_t *wmbus_radio_init(void *mem, uint32_t adc_rate, bool packed, wmbus_frame_cb_t cb, void *ctx);

/** The same for pairs of I and Q, a byte each with zero at 127.5, at this rate. */
#define WMBUS_RADIO_IQ8_RATE 2400000u
#define WMBUS_RADIO_IQ8_GROUP 48u
wmbus_radio_t *wmbus_radio_init_iq8(void *mem, wmbus_frame_cb_t cb, void *ctx);

/**
 * Feed raw USB data: 4-byte aligned, whole groups of 8 samples. I and Q: whole groups of
 * WMBUS_RADIO_IQ8_GROUP bytes; the rest is dropped.
 */
void wmbus_radio_process(wmbus_radio_t *d, const void *data, size_t bytes);

/** Copy statistics. Level and clipping cover the time since the last call. */
void wmbus_radio_get_stats(wmbus_radio_t *d, wmbus_radio_stats_t *out);

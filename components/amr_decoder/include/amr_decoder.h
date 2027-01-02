/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Decoder for North American 900 MHz utility-meter transmissions
 * (Itron ERT SCM / SCM+ / IDM and Neptune R900), fed directly with what the USB
 * dongle sends: the raw real-valued 12-bit ADC stream of an Airspy Mini / R2, or
 * the 8-bit I and Q of an RTL-SDR.
 *
 * Portable C with no ESP-IDF dependencies, so it can be tested on a PC.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Rate of the energy envelope the packet decoder works on. */
#define AMR_ENVELOPE_RATE 250000u
/** All supported protocols use this on-air chip rate. */
#define AMR_CHIP_RATE 32768u
/** The only rate for AMR_FORMAT_IQ8, in pairs per second. */
#define AMR_IQ8_RATE 2400000u
/** Whole groups of it: this many bytes are exactly 5 bins. */
#define AMR_IQ8_GROUP 96u

typedef enum {
    AMR_PROTO_SCM = 0,
    AMR_PROTO_SCM_PLUS,
    AMR_PROTO_IDM,
    AMR_PROTO_R900,
    AMR_PROTO_COUNT,
    /* What an IDM packet of a two-way meter (NetIDM) also contains: the energy taken
     * from the grid and the energy fed back. Both come as messages of their own,
     * after the one for the packet. */
    AMR_PROTO_NETIDM_USED = AMR_PROTO_COUNT,
    AMR_PROTO_NETIDM_RETURNED,
    AMR_READING_COUNT,
} amr_protocol_t;

typedef struct {
    amr_protocol_t protocol;
    uint32_t id;
    uint8_t  type;        /**< ERT endpoint type, or the R900 "unkn1" byte */
    uint32_t consumption; /**< Raw register value, in units chosen by the utility */
    uint16_t tamper;      /**< SCM: (physical << 8) | encoder. SCM+: tamper word */
    uint8_t  leak;        /**< R900: days with a leak in the last 35 (coded 0-6) */
    uint8_t  leak_now;    /**< R900: 0 none, 1 intermittent, 2 continuous */
    uint8_t  backflow;    /**< R900: 0 none, 1 low, 2 high */
    uint8_t  no_use;      /**< R900: days without use in the last 35 (coded 0-6) */
    float    snr_db;      /**< Rough on/off energy ratio of the packet */
} amr_message_t;

typedef void (*amr_message_cb_t)(const amr_message_t *msg, void *ctx);

typedef enum {
    AMR_FORMAT_PACKED12 = 0, /**< 8 samples in three 32-bit words */
    AMR_FORMAT_U16,          /**< One 12-bit sample per 16-bit word */
    AMR_FORMAT_IQ8,          /**< Pairs of I and Q, a byte each, with zero at 127.5 */
} amr_format_t;

typedef struct {
    uint64_t samples;                 /**< Real ADC samples, or pairs, consumed */
    uint32_t candidates;              /**< Preamble matches tried */
    uint32_t messages[AMR_PROTO_COUNT];
    float    level_dbfs;              /**< Mean input power, 0 dBFS = full-scale sine */
    float    clip_percent;            /**< Share of inspected samples at the ADC rails */
} amr_stats_t;

typedef struct amr_decoder amr_decoder_t;

/** Bytes needed by amr_decoder_init(). Must be at least 4-byte aligned. */
size_t amr_decoder_size(void);

/**
 * @param mem              Memory of amr_decoder_size() bytes
 * @param adc_rate         Real ADC sample rate: twice the Airspy "IQ" rate.
 *                         Must be a multiple of 8 * AMR_ENVELOPE_RATE.
 *                         With AMR_FORMAT_IQ8: AMR_IQ8_RATE.
 * @return NULL if adc_rate is unsupported
 */
amr_decoder_t *amr_decoder_init(void *mem, uint32_t adc_rate, amr_format_t format,
                                amr_message_cb_t cb, void *ctx);

/**
 * Feed raw USB data. `data` must be 4-byte aligned and start on a sample-group
 * boundary (12 bytes packed, 16 bytes unpacked, AMR_IQ8_GROUP for I and Q). A
 * trailing partial group is dropped.
 */
void amr_decoder_process(amr_decoder_t *d, const void *data, size_t bytes);

/* ------------------------------------------------------------- monitoring
 * For finding out why a meter is not read. Costs next to nothing while off. */

/** The longest burst that is reported in full, in bins (50 ms). */
#define AMR_BURST_MAX 12500u

/** What starts like a packet of one of the supported meters. */
typedef struct {
    bool ok;                  /**< The checksum is right */
    const amr_message_t *msg; /**< Not to be trusted unless `ok` */
    /** The packet with its preamble. R900: the 21 symbols after the preamble,
     *  0 to 31, or up to 35 if a symbol is damaged. */
    const uint8_t *raw;
    uint8_t  raw_len;
    uint64_t start, end;      /**< Bins since the decoder was set up */
} amr_packet_t;

/** A while with clearly more energy than usual (0 dB), whoever sent it. */
typedef struct {
    uint64_t start;           /**< A little before the signal */
    uint32_t bins;
    uint32_t length;          /**< Of the signal itself, in bins */
    float    snr_db;          /**< Comparable to that of a message */
    bool     keyed;           /**< Switched on and off, as the supported meters do */
} amr_burst_t;

typedef struct {
    void (*packet)(const amr_packet_t *packet, void *ctx);
    void (*burst)(amr_decoder_t *d, const amr_burst_t *burst, void *ctx);
    void *ctx;
} amr_monitor_t;

/** Start reporting, or stop with NULL. Call from where the data is processed. */
void amr_decoder_monitor(amr_decoder_t *d, const amr_monitor_t *monitor);

/**
 * Report steady bursts from 0.8 ms on, also while nobody monitors: other decoders may be
 * able to read them. NULL stops that. Stays after amr_decoder_monitor().
 */
typedef void (*amr_burst_cb_t)(const amr_burst_t *burst, void *ctx);
void amr_decoder_watch(amr_decoder_t *d, amr_burst_cb_t cb, void *ctx);

/** Energy of each bin of a burst, 255 for the strongest one. Only within `burst`. */
void amr_decoder_envelope(const amr_decoder_t *d, const amr_burst_t *burst, uint8_t *out);

/** Copy statistics. Level and clipping cover the time since the last call. */
void amr_decoder_get_stats(amr_decoder_t *d, amr_stats_t *out);

const char *amr_protocol_name(amr_protocol_t p);

/** R900 "BCD" registers carry decimal digits in hex nibbles. Returns false if not BCD. */
bool amr_bcd_to_u32(uint32_t bcd, uint32_t *out);

#ifdef __cplusplus
}
#endif

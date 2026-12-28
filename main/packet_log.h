/* SPDX-License-Identifier: Apache-2.0
 *
 * What a capture keeps: the latest packets, and the strongest signals that are
 * none of them. No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "amr_decoder.h"
#include "reading.h"

#define LOG_PACKETS 4000
#define LOG_SIGNALS 64
#define LOG_WAITING 16
#define LOG_RAW 256

typedef struct {
    uint32_t n;    /* 1 for the first one of a capture */
    uint32_t t_ms; /* uptime at its end */
    reading_t msg;
    bool ok;       /* else do not trust `msg` */
    uint16_t raw_len;
    uint8_t raw[LOG_RAW];
} log_packet_t;

typedef struct {
    uint32_t n; /* 0 = free place */
    uint32_t t_ms;
    uint64_t start;
    uint32_t bins;
    uint32_t length; /* without what is before and after it */
    float snr_db;
    uint8_t *envelope;
} log_signal_t;

typedef struct {
    uint32_t packets; /* all, also those that are gone */
    uint32_t damaged;
    uint32_t signals; /* keyed, but not a packet */
    uint32_t others;  /* steady ones */
    struct { uint64_t start, end; uint32_t t_ms; } latest[16]; /* packets, damaged ones, too */
    log_packet_t packet[LOG_PACKETS];
    log_signal_t signal[LOG_SIGNALS];
    log_signal_t waiting[LOG_WAITING]; /* may still turn out to be packets */
    uint8_t envelope[LOG_SIGNALS + LOG_WAITING][AMR_BURST_MAX];
} packet_log_t;

/** Also has to be called first. */
void packet_log_clear(packet_log_t *log);
void packet_log_packet(packet_log_t *log, const amr_packet_t *packet, uint32_t t_ms);
/** The same for packets of other decoders. */
void packet_log_add(packet_log_t *log, const reading_t *msg, bool ok, const uint8_t *raw, size_t len, uint32_t t_ms);
/** Returns where to store the envelope, or NULL if the burst is a packet or not keyed. */
uint8_t *packet_log_burst(packet_log_t *log, const amr_burst_t *burst, uint32_t t_ms);

/** Moves signals that are no packet to `signal`. Call before reading that. */
void packet_log_settle(packet_log_t *log, uint32_t t_ms);

/** The first packet after number `after` that is still there, or NULL. */
const log_packet_t *packet_log_next(const packet_log_t *log, uint32_t after);
const log_signal_t *packet_log_signal(const packet_log_t *log, uint32_t n);

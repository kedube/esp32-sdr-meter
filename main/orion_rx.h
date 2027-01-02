/* SPDX-License-Identifier: Apache-2.0
 *
 * Reads Badger ORION meters next to the others. The signal-processing task only keeps the
 * latest samples and says where a burst was; the work is done on the other core. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "amr_decoder.h"
#include "esp_err.h"
#include "reading.h"

/** `raw` is the packet with its checksum. Called in a task of its own. */
typedef void (*orion_rx_cb_t)(const reading_t *reading, const uint8_t *raw, size_t len);

esp_err_t orion_rx_start(orion_rx_cb_t cb);

/** The next samples are the first ones, of this kind: the same as for amr_decoder_init(). */
void orion_rx_begin(uint32_t adc_rate, amr_format_t format);
/** Call with everything that amr_decoder_process() gets, before that. */
void orion_rx_samples(const void *data, size_t bytes);
/** For amr_decoder_watch(). */
void orion_rx_burst(const amr_burst_t *burst, void *ctx);

/** Messages so far, by orion_message_t.endpoint. */
void orion_rx_count(uint32_t out[2]);

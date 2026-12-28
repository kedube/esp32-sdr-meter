/* SPDX-License-Identifier: Apache-2.0
 *
 * Records what the radio hears, for finding out why a meter is not read. */
#pragma once
#include <stdbool.h>
#include "esp_http_server.h"
#include "reading.h"

/** Starts over. Returns what is wrong, or NULL. */
const char *capture_start(void);
/** What was recorded stays until the next start or restart. */
void capture_stop(void);
bool capture_is_on(void);

/** A packet that another decoder than amr_decoder.h has read. `raw` may be left out with `len` 0. */
void capture_add(const reading_t *reading, bool ok, const uint8_t *raw, size_t len);

/** For the web page: counts, the strongest unknown signals, and the packets after ?after=N. */
esp_err_t capture_get(httpd_req_t *req);
/** The envelope of signal ?n=N, one byte per bin of 4 µs. */
esp_err_t capture_get_signal(httpd_req_t *req);

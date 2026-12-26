/* SPDX-License-Identifier: Apache-2.0
 *
 * Automatic tuning: listens on several frequencies and gains, and keeps the one
 * where the user's meters are heard best. Takes about 40 minutes. */
#pragma once
#include "app_config.h"
#include "cJSON.h"

/** Returns NULL, or why it cannot start. */
const char *tune_start(app_config_t *cfg);

/** Returns once the radio is back on its own settings. No-op if it is not running. */
void tune_stop(void);

/** Progress and result for the web page. */
cJSON *tune_json(void);

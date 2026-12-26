/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdint.h>
#include "amr_decoder.h"
#include "app_config.h"
#include "cJSON.h"
#include "esp_err.h"

/** Create the message queue and task. `cfg` must stay valid. */
esp_err_t meters_start(const app_config_t *cfg);

/** Call after the list of meters in the settings changed. */
void meters_config_changed(void);

/** Decoder callback: queue a message for processing. Never blocks. */
void meters_on_message(const amr_message_t *msg, void *ctx);

/** Every meter heard since power-up, as a JSON array. */
cJSON *meters_heard_json(void);

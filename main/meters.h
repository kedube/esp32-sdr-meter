/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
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

/** What the user's meters showed during the last 24 hours, also before a restart. */
cJSON *meters_history_json(void);

/** How many packets of each type came in since the start, and in each step of the last minutes. */
cJSON *meters_packets_json(void);

typedef struct {
    char name[32];
    uint32_t for_s;
    bool heard; /* since the start */
} meter_silence_t;

/** Which of the user's meters should have been heard again by now. Returns how many. */
int meters_silent(meter_silence_t out[MAX_METERS]);

/**
 * How many messages came in so far from each of the user's meters. Returns the
 * number of meters. If there are none yet, it is 1 and all messages count.
 */
int meters_count(uint32_t out[MAX_METERS]);

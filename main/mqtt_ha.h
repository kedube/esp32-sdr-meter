/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include "amr_decoder.h"
#include "app_config.h"
#include "esp_err.h"

/** Connect to the configured broker (no-op if none is set). `cfg` must stay valid. */
esp_err_t mqtt_ha_start(const app_config_t *cfg);
bool mqtt_ha_connected(void);

/** Why there is no connection, for the user. Empty if not known (yet). */
const char *mqtt_ha_problem(void);

/** Try to log in to a broker. Takes up to 15 s. Returns NULL on success, or what went wrong. */
const char *mqtt_ha_test(const char *uri, const char *user, const char *pass);

/** Call after the list of meters in the settings changed. */
void mqtt_ha_meters_changed(void);

/** Publish a retained reading. Returns false if it could not be sent. */
bool mqtt_ha_publish_reading(const meter_config_t *meter, const amr_message_t *msg, uint32_t raw, double value);

/** Remove Home Assistant entities of meters that are not in `next`. */
void mqtt_ha_forget_removed(const app_config_t *next);

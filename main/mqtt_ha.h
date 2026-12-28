/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include "app_config.h"
#include "cJSON.h"
#include "esp_err.h"

/** Connect to the configured broker (no-op if none is set). `cfg` must stay valid. */
esp_err_t mqtt_ha_start(const app_config_t *cfg);
bool mqtt_ha_connected(void);

/** Why there is no connection, for the user. Empty if not known (yet). */
const char *mqtt_ha_problem(void);

/** How long the connection has been there and how it is encrypted, or null without one. */
cJSON *mqtt_ha_json(void);

/**
 * Try to log in to a broker. Takes up to 15 s. `certificate` is the one the broker
 * has to be signed with; if NULL or empty, the publicly trusted ones count.
 * Returns NULL on success, or what went wrong.
 */
const char *mqtt_ha_test(const char *uri, const char *user, const char *pass, const char *certificate);

/** Whether `pem` is a certificate. Returns NULL, or what is wrong. */
const char *mqtt_ha_check_certificate(const char *pem);

/** Call after the list of meters in the settings changed. */
void mqtt_ha_meters_changed(void);

/** Counts the connections so far, so another number means that there is a new one. */
uint32_t mqtt_ha_connections(void);

/**
 * Publish a retained reading that was heard `age_s` seconds ago. Returns false if it
 * could not be sent.
 */
bool mqtt_ha_publish_reading(const meter_config_t *meter, const reading_t *msg, uint32_t raw, double value,
                             uint32_t age_s);

/** M-Bus: send a frame as it was received, without checksums, for other programs. */
void mqtt_ha_publish_raw(const meter_config_t *meter, const uint8_t *data, size_t len);

/** Remove Home Assistant entities of meters that are not in `next`. */
void mqtt_ha_forget_removed(const app_config_t *next);

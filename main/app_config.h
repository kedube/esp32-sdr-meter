/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "amr_decoder.h"
#include "cJSON.h"
#include "esp_err.h"

#define MAX_METERS 8

typedef enum { METER_ELECTRIC = 0, METER_GAS, METER_WATER, METER_KIND_COUNT } meter_kind_t;

typedef struct {
    amr_protocol_t protocol;
    uint32_t id;
    char name[32];
    meter_kind_t kind;
    char unit[8];
    double scale; /* reading = raw register * scale */
    bool bcd;     /* Neptune R900 registers sent as decimal digits */
} meter_config_t;

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char mqtt_uri[128];
    char mqtt_user[64];
    char mqtt_pass[128];
    char ha_prefix[32];
    char base_topic[48];
    uint32_t freq_hz;
    uint32_t iq_rate;
    uint8_t gain;
    bool bias_tee;
    char page_hash[97]; /* see auth.h; empty if the web page has no password */
    int meter_count;
    meter_config_t meters[MAX_METERS];
} app_config_t;

extern const char *const METER_KIND_NAMES[METER_KIND_COUNT];

/** Load settings from flash, or defaults if there are none. */
void app_config_load(app_config_t *cfg);
esp_err_t app_config_save(const app_config_t *cfg);

/**
 * The settings can change while the firmware runs. Hold this lock while reading
 * the meters or anything else longer than a word, and only for a moment: never
 * while calling the MQTT client.
 */
void app_config_lock(void);
void app_config_unlock(void);

/** Only one task at a time may change the settings. Held from reading to applying. */
void app_config_edit_begin(void);
void app_config_edit_end(void);

/** Whether going from `a` to `b` takes a restart. */
bool app_config_needs_restart(const app_config_t *a, const app_config_t *b);

/** Passwords are only included when `secrets` is true; otherwise just whether they are set. */
cJSON *app_config_to_json(const app_config_t *cfg, bool secrets);

/**
 * Apply `json` on top of `cfg`. Fields that are absent keep their value.
 * On error `cfg` is unchanged and `err` explains the problem to the user.
 */
bool app_config_from_json(app_config_t *cfg, const cJSON *json, const char **err);

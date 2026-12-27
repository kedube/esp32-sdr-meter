/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "amr_decoder.h"
#include "cJSON.h"
#include "esp_err.h"

#define MAX_METERS 8
#define HOST_NAME_SIZE 33
#define MAX_CERTIFICATE 4096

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
    char page_user[64]; /* of the web page; empty if the password is enough */
    char page_hash[97]; /* see auth.h; empty if the web page has no password */
    char board_name[32]; /* empty for the usual one */
    char time_server[64];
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

/** The name of the board in Home Assistant. */
const char *app_config_board_name(const app_config_t *cfg);
/** Its address without ".local", which follows from the name. */
void app_config_host_name(const app_config_t *cfg, char out[HOST_NAME_SIZE]);

/**
 * The certificate that MQTT brokers have to be signed with, as PEM text. Kept
 * apart from the rest because of its size. NULL if there is none, which means
 * that the publicly trusted ones count. The caller frees it.
 */
char *app_config_load_certificate(void);
/** An empty one removes it. */
esp_err_t app_config_save_certificate(const char *pem);

/** Whether going from `a` to `b` takes a restart. */
bool app_config_needs_restart(const app_config_t *a, const app_config_t *b);

/** Passwords are only included when `secrets` is true; otherwise just whether they are set. */
cJSON *app_config_to_json(const app_config_t *cfg, bool secrets);

/**
 * Apply `json` on top of `cfg`. Fields that are absent keep their value.
 * On error `cfg` is unchanged and `err` explains the problem to the user.
 */
bool app_config_from_json(app_config_t *cfg, const cJSON *json, const char **err);

/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"
#include "reading.h"

#define MAX_METERS 16
#define HOST_NAME_SIZE 33
#define MAX_CERTIFICATE 4096
#define MAX_PAGE_CERTIFICATE 8192 /* with those between it and the authority */
#define ADDRESS_SIZE 16

typedef enum { HTTPS_OFF = 0, HTTPS_BOARD, HTTPS_OWN, HTTPS_COUNT } https_mode_t;

typedef struct {
    uint8_t protocol; /* see reading.h */
    uint32_t id;
    uint32_t origin;
    char name[32];
    meter_kind_t kind;
    char unit[8];
    double scale; /* reading = raw register * scale */
    bool bcd;     /* Neptune R900 registers sent as decimal digits */
    bool has_key; /* M-Bus: for reading encrypted messages */
    uint8_t key[WMBUS_KEY_SIZE];
} meter_config_t;

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char mqtt_uri[128];
    char mqtt_user[64];
    char mqtt_pass[128];
    char ha_prefix[32];
    char base_topic[48];
    bool mqtt_raw;      /* M-Bus: also send the messages of the user's meters as they are */
    region_t region;    /* whose meters to listen to */
    bool orion;         /* also to Badger ORION ones */
    uint32_t freq_hz;
    uint32_t iq_rate;   /* bandwidth of an Airspy; an RTL-SDR has only one */
    uint8_t gain;
    bool bias_tee;
    char page_user[64]; /* of the web page; empty if the password is enough */
    char page_hash[97]; /* see auth.h; empty if the web page has no password */
    char board_name[32]; /* empty for the usual one */
    char time_server[64];
    char ip_address[ADDRESS_SIZE]; /* empty: the router gives the board its address */
    char ip_mask[ADDRESS_SIZE];
    char ip_gateway[ADDRESS_SIZE];
    char ip_dns[ADDRESS_SIZE];     /* empty: the router's */
    bool ip_wired;                 /* for the Ethernet port instead of Wi-Fi */
    bool ip_trial;                 /* nobody has opened the page under this address yet */
    https_mode_t https;            /* whose certificate the web page uses, if any */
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
 * Certificates and keys, as PEM text. Kept apart from the rest because of their size.
 * Without the one for MQTT, the broker needs a publicly trusted one.
 */
typedef enum {
    PEM_MQTT_CA = 0, /* what the certificate of the MQTT broker has to be signed with */
    PEM_PAGE,        /* the user's own certificate for the web page */
    PEM_PAGE_KEY,
    PEM_BOARD,       /* the one that the board has made for itself */
    PEM_BOARD_KEY,
    PEM_COUNT,
} pem_t;

/** NULL if there is none. The caller frees it. */
char *app_config_load_pem(pem_t which);
/** An empty text removes it. */
esp_err_t app_config_save_pem(pem_t which, const char *text);

/** Whether going from `a` to `b` takes a restart. */
bool app_config_needs_restart(const app_config_t *a, const app_config_t *b);
/** Whether the fixed address changes. */
bool app_config_new_address(const app_config_t *a, const app_config_t *b);
/** Go back to an address from the router. */
void app_config_automatic_address(app_config_t *cfg);

/** Passwords and keys are only included when `secrets` is true; otherwise just whether they are set. */
cJSON *app_config_to_json(const app_config_t *cfg, bool secrets);

/** The ID of a meter: a number, or a text like KAM-12345678-1B-16 for M-Bus. */
void app_config_add_id(cJSON *o, const char *key, int protocol, uint32_t id, uint32_t origin);

/**
 * Apply `json` on top of `cfg`. Fields that are absent keep their value, and so do keys of
 * meters. Another region without a frequency gets the usual one.
 * On error `cfg` is unchanged and `err` explains the problem to the user.
 */
bool app_config_from_json(app_config_t *cfg, const cJSON *json, const char **err);

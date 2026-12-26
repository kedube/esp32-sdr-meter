/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include "app_config.h"
#include "esp_err.h"

typedef struct {
    char eth_ip[16];   /* empty when not connected */
    char wifi_ip[16];
    int  wifi_rssi;
    const char *wifi_problem; /* why Wi-Fi could not be joined, for the user; or empty */
    bool setup_ap;     /* set-up access point is on */
    char setup_ssid[33];
    const char *setup_pass;
} network_status_t;

#define SETUP_AP_IP "192.168.4.1"

/**
 * Bring up Ethernet, plus Wi-Fi if configured. If neither gets an address,
 * open a password-protected access point for set-up.
 */
esp_err_t network_start(const app_config_t *cfg);
void network_get_status(network_status_t *out);

/**
 * Look for Wi-Fi networks. Takes a few seconds. Returns an array of
 * { ssid, rssi, security: "open" | "password" | "unsupported" }, strongest
 * first, or NULL on failure.
 */
cJSON *network_scan(void);

/**
 * Join another Wi-Fi network now. Takes up to 25 s. Returns NULL on success; the
 * caller then has to store the network in the settings. Otherwise returns what
 * went wrong and goes back to the network in the settings.
 */
const char *network_join(const char *ssid, const char *pass);

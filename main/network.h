/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include "app_config.h"
#include "esp_err.h"

typedef struct {
    char eth_ip[16];   /* empty when not connected */
    char wifi_ip[16];
    int  wifi_rssi;
    char mask[16], gateway[16], dns[16]; /* of the connection in use */
    const char *address_problem; /* why the fixed address was given up, for the user; or empty */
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
esp_err_t network_start(app_config_t *cfg);
void network_get_status(network_status_t *out);

/**
 * Whether the fixed address in `next` is free and its router answers, as far as the
 * board can tell from the network it is on now. Takes up to 3 s. Returns what is wrong
 * for the user, or NULL.
 */
const char *network_check_address(const app_config_t *next);

/**
 * Somebody opened the web page under this address (in network byte order). A new fixed
 * address is given up after some minutes unless this happens.
 */
void network_page_opened(uint32_t ip);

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

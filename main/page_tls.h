/* SPDX-License-Identifier: Apache-2.0
 *
 * The certificate and key that encrypt the web page (HTTPS). */
#pragma once
#include "app_config.h"
#include "cJSON.h"

/**
 * Load the user's certificate, or the one that the board has made for itself. Makes a
 * new one if there is none for the board's name and address, or if it runs out soon.
 * Must run while the radio is off.
 */
void page_tls_prepare(const app_config_t *cfg);

/** PEM text, or NULL if the page is not encrypted. */
const char *page_tls_certificate(void);
const char *page_tls_key(void);

/** The web server could not start with it: the page is not encrypted after all. */
void page_tls_failed(void);

/** { on, own, until, problem } for the web page. */
cJSON *page_tls_json(void);

/** Whether the two can be used together. Returns what is wrong for the user, or NULL. */
const char *page_tls_check(const char *certificate, const char *key);

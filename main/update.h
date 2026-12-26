/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "esp_err.h"
#include "esp_http_server.h"

/** Install the application image in the request body, then restart. */
esp_err_t update_post(httpd_req_t *req);

/**
 * Keep the running version. Until this is called after an update, any restart
 * goes back to the previous one.
 */
void update_confirm(void);

/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "app_config.h"
#include "esp_err.h"

/** Listen on both USB-C ports: Wi-Fi set-up from the installer page, and a few typed commands. */
esp_err_t console_start(app_config_t *cfg);

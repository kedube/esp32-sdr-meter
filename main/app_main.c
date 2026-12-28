/* SPDX-License-Identifier: Apache-2.0 */
#include "airspy.h"
#include "app_config.h"
#include "cJSON.h"
#include "console.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "health.h"
#include "mbedtls/platform.h"
#include "meters.h"
#include "mqtt_ha.h"
#include "network.h"
#include "nvs_flash.h"
#include "orion_rx.h"
#include "page_tls.h"
#include "web.h"
#include <stdlib.h>

static app_config_t s_config;

/* The list of heard meters turns into thousands of small JSON objects. They must
 * not use up the internal RAM that USB and Wi-Fi need. */
static void *json_malloc(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

/* The same for encryption: each connection needs about 30 KB. */
static void *tls_calloc(size_t n, size_t size)
{
    return heap_caps_calloc_prefer(n, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

void app_main(void)
{
    cJSON_InitHooks(&(cJSON_Hooks) { .malloc_fn = json_malloc, .free_fn = free });
    mbedtls_platform_set_calloc_free(tls_calloc, free);
    ESP_LOGI("main", "esp32-sdr-meter %s", esp_app_get_description()->version);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    app_config_load(&s_config);

    /* The receiver goes first so it gets contiguous internal RAM. */
    ESP_ERROR_CHECK(meters_start(&s_config));
    if (s_config.orion && s_config.region == REGION_AMERICA) {
        ESP_ERROR_CHECK(orion_rx_start(meters_on_orion));
    }
    ESP_ERROR_CHECK(airspy_start(&s_config, meters_on_message, meters_on_frame));

    page_tls_prepare(&s_config);
    ESP_ERROR_CHECK(health_start());
    ESP_ERROR_CHECK(network_start(&s_config));
    ESP_ERROR_CHECK(web_start(&s_config));
    ESP_ERROR_CHECK(console_start(&s_config));
    /* Restarting would not help here, but the web page might. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(mqtt_ha_start(&s_config));
}

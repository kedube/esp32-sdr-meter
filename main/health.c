/* SPDX-License-Identifier: Apache-2.0
 *
 * How the board itself is doing, for the web page and Home Assistant. */
#include "health.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "driver/temperature_sensor.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "health";

#define PERIOD_US 5000000
#define HOT_C 85
#define DAY_US (24 * 3600 * 1000000LL)

static volatile float s_load[HEALTH_CORES];
static volatile float s_celsius = NAN;
static temperature_sensor_handle_t s_sensor;
static health_space_t s_program;

static void measure(void *arg)
{
    /* A core is busy whenever its idle task is not running. */
    static int64_t last_time, last_idle[HEALTH_CORES];
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < HEALTH_CORES; i++) {
        int64_t idle = ulTaskGetIdleRunTimeCounterForCore(i);
        if (last_time) {
            float load = 100.0f - 100.0f * (idle - last_idle[i]) / (now - last_time);
            s_load[i] = load < 0 ? 0 : load > 100 ? 100 : load;
        }
        last_idle[i] = idle;
    }
    last_time = now;

    float celsius;
    s_celsius = s_sensor && temperature_sensor_get_celsius(s_sensor, &celsius) == ESP_OK ? celsius : NAN;
}

esp_err_t health_start(void)
{
    const esp_partition_t *app = esp_ota_get_running_partition();
    esp_image_metadata_t image;
    const esp_partition_pos_t pos = { .offset = app->address, .size = app->size };
    s_program.total = app->size;
    if (esp_image_get_metadata(&pos, &image) == ESP_OK) {
        s_program.used = image.image_len;
    }

    /* Everything else works without the temperature. */
    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&tc, &s_sensor) != ESP_OK || temperature_sensor_enable(s_sensor) != ESP_OK) {
        s_sensor = NULL;
    }

    const esp_timer_create_args_t args = { .callback = measure, .name = "health" };
    esp_timer_handle_t timer;
    ESP_RETURN_ON_ERROR(esp_timer_create(&args, &timer), TAG, "timer");
    measure(NULL);
    return esp_timer_start_periodic(timer, PERIOD_US);
}

static bool low_voltage(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    return r == ESP_RST_BROWNOUT || r == ESP_RST_PWR_GLITCH;
}

static bool fault(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_PANIC:
    case ESP_RST_CPU_LOCKUP:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return true;
    default:
        return false;
    }
}

static const char *last_restart(void)
{
    if (low_voltage()) {
        return "The power supply was too weak";
    }
    if (fault()) {
        return "A software fault";
    }
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
        return "The power was switched on";
    case ESP_RST_SW:
        return "Planned, for example after saving settings or an update";
    case ESP_RST_USB:
    case ESP_RST_JTAG:
        return "By the computer on the USB port";
    default:
        return "Unknown";
    }
}

static health_space_t memory(uint32_t caps)
{
    size_t total = heap_caps_get_total_size(caps);
    return (health_space_t) { .total = total, .used = total ? total - heap_caps_get_free_size(caps) : 0 };
}

static void __attribute__((format(printf, 2, 3))) add_problem(health_t *h, const char *format, ...)
{
    size_t n = strlen(h->problem);
    if (n && n < sizeof(h->problem) - 1) {
        h->problem[n++] = '\n';
        h->problem[n] = 0;
    }
    va_list ap;
    va_start(ap, format);
    vsnprintf(h->problem + n, sizeof(h->problem) - n, format, ap);
    va_end(ap);
}

void health_get(health_t *h)
{
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    *h = (health_t) {
        .memory = memory(internal),
        .psram = memory(MALLOC_CAP_SPIRAM),
        .program = s_program,
        .temperature_c = s_celsius,
        .last_restart = last_restart(),
    };
    h->memory_most_used = h->memory.total - heap_caps_get_minimum_free_size(internal);
    for (int i = 0; i < HEALTH_CORES; i++) {
        h->cpu_percent[i] = lroundf(s_load[i]);
    }
    nvs_stats_t nvs;
    if (nvs_get_stats(NULL, &nvs) == ESP_OK) {
        h->settings = (health_space_t) { .used = nvs.used_entries, .total = nvs.total_entries };
    }

    if (h->temperature_c >= HOT_C) {
        add_problem(h, "The board is very hot (%.0f °C). Give it more air.", h->temperature_c);
    }
    if (h->memory.used >= h->memory.total / 100 * 96) {
        add_problem(h, "The board is almost out of memory. Unplug it and plug it in again.");
    }
    if (esp_timer_get_time() < DAY_US) {
        if (low_voltage()) {
            add_problem(h, "The board restarted because its power supply is too weak. Use one with 2 A or more.");
        } else if (fault()) {
            add_problem(h, "The board restarted by itself because of a software fault.");
        }
    }
}

static void add_space(cJSON *o, const char *name, health_space_t space)
{
    if (space.total) {
        cJSON *s = cJSON_AddObjectToObject(o, name);
        cJSON_AddNumberToObject(s, "used", space.used);
        cJSON_AddNumberToObject(s, "total", space.total);
    }
}

cJSON *health_json(void)
{
    health_t h;
    health_get(&h);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "cpu_percent", cJSON_CreateIntArray(h.cpu_percent, HEALTH_CORES));
    add_space(o, "memory", h.memory);
    cJSON_AddNumberToObject(o, "memory_most_used", h.memory_most_used);
    add_space(o, "psram", h.psram);
    add_space(o, "program", h.program);
    add_space(o, "settings", h.settings);
    if (!isnan(h.temperature_c)) {
        cJSON_AddNumberToObject(o, "temperature_c", lroundf(h.temperature_c));
    }
    cJSON_AddStringToObject(o, "last_restart", h.last_restart);
    cJSON_AddStringToObject(o, "problem", h.problem);
    return o;
}

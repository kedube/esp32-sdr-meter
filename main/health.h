/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stddef.h>
#include "cJSON.h"
#include "esp_err.h"
#include "sdkconfig.h"

#define HEALTH_CORES CONFIG_FREERTOS_NUMBER_OF_CORES

typedef struct {
    size_t used, total; /* total is 0 if there is none */
} health_space_t;

typedef struct {
    int cpu_percent[HEALTH_CORES];
    health_space_t memory, psram, program, settings;
    size_t memory_most_used;
    float temperature_c;       /* NAN if not known */
    const char *last_restart;  /* why, for the user */
    char problem[256];         /* what the user should know, one per line, or empty */
} health_t;

/** Start measuring. */
esp_err_t health_start(void);

void health_get(health_t *out);

/**
 * What is not heard although it should be: the radio's meters or some of the user's.
 * One per line, or empty. The caller has to free it. NULL if out of memory.
 */
char *health_silence(void);

/** The same for the web page. */
cJSON *health_json(void);

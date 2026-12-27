/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "amr_decoder.h"
#include "app_config.h"
#include "esp_err.h"

typedef struct {
    const char *state;       /* human-readable receiver state */
    bool     streaming;
    char     firmware[64];   /* Airspy firmware version */
    float    rate_msps;      /* measured ADC sample rate */
    float    rate_percent;   /* measured rate vs. what the Airspy should deliver */
    float    dsp_load;       /* percent of one CPU core */
    uint32_t restarts;       /* times streaming had to be restarted */
    uint32_t idle_s;         /* since it last received for a while */
    bool     silent;         /* it receives, but the meters it used to hear are gone */
    amr_stats_t decoder;
} airspy_status_t;

/**
 * Start the USB host and receive for as long as the firmware runs, handling
 * unplugging and errors. `cb` runs in the signal-processing task and must
 * return quickly.
 */
esp_err_t airspy_start(const app_config_t *cfg, amr_message_cb_t cb, void *ctx);

void airspy_get_status(airspy_status_t *out);

/** Use the frequency, gain and bias tee of `cfg` from now on. The bandwidth needs a restart. */
void airspy_retune(const app_config_t *cfg);

/** Report everything that is heard to `monitor`, in the signal-processing task. NULL stops that. */
void airspy_monitor(const amr_monitor_t *monitor);

/** Stop receiving for good. Returns once the Airspy is idle; only a restart brings it back. */
void airspy_stop(void);

#define AIRSPY_VID 0x1D50
#define AIRSPY_PID 0x60A1

/**
 * Internal, see airspy_attach.c. Call before the USB host library is installed.
 * `on_reboot` runs in the USB library task each time the Airspy was told to reboot.
 */
esp_err_t airspy_attach_init(void (*on_reboot)(void));

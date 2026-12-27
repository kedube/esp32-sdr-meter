/* SPDX-License-Identifier: Apache-2.0
 *
 * When silence means that something is wrong.
 * No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/**
 * How many seconds of silence are too long for something that was heard `count`
 * times within `span_s` seconds: at least `least_s`, and more if it is rarely heard.
 */
uint32_t quiet_limit(uint32_t least_s, uint32_t count, uint32_t span_s);

/* The radio as a whole. All zeros is a valid start, also after other settings. */
typedef struct {
    uint32_t packets, span_s; /* until the latest packet; older ones count less */
    uint32_t silent_s;        /* since then */
    uint32_t restart_s;       /* the silence at which to restart it, or 0 */
    uint32_t pause_s;         /* until the restart after that */
} quiet_t;

/**
 * After `seconds` more of listening with `packets` more packets. Returns true if
 * the radio should be restarted: after 10 minutes, then more and more rarely.
 * Never if hardly anything was heard before, because then silence means nothing.
 */
bool quiet_listened(quiet_t *q, uint32_t seconds, uint32_t packets);

/** Whether to tell the user: the first restart had some time to help, but did not. */
bool quiet_too_long(const quiet_t *q);

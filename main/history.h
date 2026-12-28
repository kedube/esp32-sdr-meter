/* SPDX-License-Identifier: Apache-2.0
 *
 * What a meter showed at the end of each quarter of an hour, for 24 hours.
 * No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define HISTORY_SLOT_S 900
#define HISTORY_SLOTS 96
#define HISTORY_NOTHING UINT32_MAX /* not heard in that time */

/* Slots are numbered quarters of an hour. The first one must be HISTORY_SLOTS or later. */
typedef struct {
    uint32_t slot;                  /* of the newest reading */
    uint32_t before;                /* reading before the oldest one kept */
    uint32_t values[HISTORY_SLOTS]; /* the place is slot % HISTORY_SLOTS */
} history_t;

/* From here on, slots count from 1970. Lower ones count from the start of the
 * board, before it knew the time, and mean nothing after a restart. */
#define HISTORY_FIRST_SLOT (1700000000 / HISTORY_SLOT_S)

/* The history of one meter as it is kept in flash during a restart. */
typedef struct {
    uint32_t protocol;
    uint32_t id;
    uint32_t origin; /* see reading_t */
    history_t history;
} history_kept_t;

/* The same before version 0.13. */
typedef struct {
    uint32_t protocol;
    uint32_t id;
    history_t history;
} history_old_t;

/** Forget everything and begin with this reading. */
void history_start(history_t *h, uint32_t slot, uint32_t reading);

void history_add(history_t *h, uint32_t slot, uint32_t reading);

/**
 * The 24 hours up to and including slot `now`, oldest first. out[0] is the last
 * reading before that. Returns false if there is nothing from that time.
 */
bool history_get(const history_t *h, uint32_t now, uint32_t out[HISTORY_SLOTS + 1]);

/** Moves the history of a meter out of the list, or returns false if it is not in there. */
bool history_take(history_kept_t *kept, int *count, uint32_t protocol, uint32_t id, uint32_t origin, history_t *out);

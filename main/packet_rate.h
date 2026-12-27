/* SPDX-License-Identifier: Apache-2.0
 *
 * How many packets of each type came in during the last five minutes.
 * No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdint.h>
#include "amr_decoder.h"

#define RATE_STEP_S 5
#define RATE_STEPS 60

/* All zeros is a valid start. Steps are numbered from the start of the board. */
typedef struct {
    uint32_t step;                                /* the running one */
    uint32_t total[AMR_PROTO_COUNT];              /* since the start */
    uint16_t counts[RATE_STEPS][AMR_PROTO_COUNT]; /* the place is step % RATE_STEPS */
} packet_rate_t;

void packet_rate_add(packet_rate_t *r, uint32_t step, amr_protocol_t protocol);

/**
 * The packets of one type in each step up to and including `now`, oldest first.
 * Returns how many steps there are: fewer than RATE_STEPS right after the start.
 */
int packet_rate_get(packet_rate_t *r, uint32_t now, amr_protocol_t protocol, uint16_t out[RATE_STEPS]);

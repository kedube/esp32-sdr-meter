/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/**
 * Answer every name lookup on the set-up network with the board's own address,
 * so that phones open the set-up page by themselves. Runs while `*on` is true.
 */
void captive_start(const volatile bool *on);

/** Turn the DNS query in `msg` into its answer. Returns the new length, or 0 to ignore it. */
int captive_answer(uint8_t *msg, int len, int size, const uint8_t ip[4]);

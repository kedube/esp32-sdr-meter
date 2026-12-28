/* SPDX-License-Identifier: Apache-2.0
 *
 * A fixed IP address. No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/** Reads "192.168.1.20" into a number, the first part in the highest byte. */
bool address_parse(const char *text, uint32_t *out);

/** Returns what is wrong for the user, or NULL. `dns` may be empty. */
const char *address_check(const char *ip, const char *mask, const char *gateway, const char *dns);

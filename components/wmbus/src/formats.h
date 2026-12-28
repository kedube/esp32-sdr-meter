/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "wmbus.h"

/** Whether version and type come before the number in this frame, not after it. */
bool wmbus_own_address(const uint8_t *frame, size_t len);

/** Takes off a maker's own code. Returns false if the frame does not have one that is known. */
bool wmbus_own_code(uint8_t *frame, size_t len);

/** The key that is in meters of this maker unless somebody asked for another one. */
const uint8_t *wmbus_usual_key(uint16_t maker);

/**
 * Reads the parts that makers fill in their own way.
 *
 * @param ci     What the link layer says about the content
 * @param p      Where these parts start, decrypted
 * @param frame  The whole frame
 */
bool wmbus_own_format(uint8_t ci, const uint8_t *p, size_t len, const uint8_t *frame, wmbus_message_t *m);

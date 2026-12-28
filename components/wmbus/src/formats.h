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

/** Where warnings are: in a record that has FF and this number in front, or in one of these. */
enum {
    WMBUS_FLAGS_OWN = 0x300,      /* FF 00 and up */
    WMBUS_FLAGS_ERROR = 0x217,    /* FD 17, the standard's record for errors */
    WMBUS_FLAGS_STATUS = 0x400,   /* the status byte in the header */
    WMBUS_FLAGS_IZAR,             /* the three bytes in the header of Diehl's radios */
};

/** Notes what a meter warns of. Ignores numbers whose meaning is not known for this meter. */
void wmbus_flags(wmbus_message_t *m, uint16_t where, uint32_t bits);

/** Notes an older reading. Without a `date`, 16 bits in the way of the standard, pass 1. */
void wmbus_billed(wmbus_message_t *m, wmbus_value_t what, uint32_t date, double v);

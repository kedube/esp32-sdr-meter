/* SPDX-License-Identifier: Apache-2.0
 *
 * The packets of "Improv Wi-Fi" over a serial port, which web pages use to put
 * a device on a network: https://www.improv-wifi.com/serial/ */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IMPROV_MAX_PACKET (9 + 255 + 1)

enum { IMPROV_STATE = 1, IMPROV_ERROR = 2, IMPROV_COMMAND = 3, IMPROV_RESULT = 4 };                      /* packets */
enum { IMPROV_READY = 2, IMPROV_JOINING = 3, IMPROV_ONLINE = 4 };                                        /* states */
enum { IMPROV_BAD_PACKET = 1, IMPROV_UNKNOWN_COMMAND = 2, IMPROV_NOT_JOINED = 3, IMPROV_FAILED = 0xFF }; /* errors */
enum { IMPROV_SET_WIFI = 1, IMPROV_GET_STATE = 2, IMPROV_GET_INFO = 3, IMPROV_SCAN = 4, IMPROV_GET_NETWORK = 7 };

typedef struct {
    uint8_t buf[IMPROV_MAX_PACKET + 1];
    int len;
} improv_reader_t;

typedef enum { IMPROV_NOTHING, IMPROV_PACKET, IMPROV_BROKEN, IMPROV_LINE } improv_event_t;

/**
 * Feed one received byte. After IMPROV_PACKET, `r->buf` holds a checked packet:
 * type in [7], length in [8], data from [9]. After IMPROV_LINE it holds a line
 * of text. Both stay valid until the next call.
 */
improv_event_t improv_feed(improv_reader_t *r, uint8_t byte);

/** Build a packet, with a line break on both sides. Returns its length. */
int improv_build(uint8_t out[IMPROV_MAX_PACKET + 2], uint8_t type, const uint8_t *data, int len);

/** Data of a result: the command, then `count` strings. Returns the length, or 0 if too long. */
int improv_result(uint8_t out[255], uint8_t command, const char *const *strings, int count);

/** Take the network name and password out of an IMPROV_SET_WIFI command. */
bool improv_parse_wifi(const uint8_t *data, int len, char ssid[33], char pass[65]);

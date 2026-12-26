/* SPDX-License-Identifier: Apache-2.0 */
#include "captive.h"

#include <string.h>

#define HEADER 12
#define TYPE_A 1
#define TYPE_ANY 255
#define CLASS_IN 1

int captive_answer(uint8_t *msg, int len, int size, const uint8_t ip[4])
{
    /* Only standard queries, and only their first question. */
    if (len < HEADER || (msg[2] & 0xF8) || !(msg[4] | msg[5])) {
        return 0;
    }
    int end = HEADER;
    while (end < len && msg[end]) {
        if (msg[end] > 63) {
            return 0;
        }
        end += msg[end] + 1;
    }
    end += 5; /* end of the name, type, class */
    if (end > len) {
        return 0;
    }
    int type = msg[end - 4] << 8 | msg[end - 3], class = msg[end - 2] << 8 | msg[end - 1];
    bool found = (type == TYPE_A || type == TYPE_ANY) && class == CLASS_IN;

    msg[2] = 0x84 | (msg[2] & 0x01); /* authoritative answer; keep "recursion desired" */
    msg[3] = 0x80;                   /* recursion available, no error */
    memcpy(msg + 4, (const uint8_t[]) { 0, 1, 0, found, 0, 0, 0, 0 }, 8);
    if (found) {
        const uint8_t answer[] = {
            0xC0, HEADER, 0, TYPE_A, 0, CLASS_IN,
            0, 0, 0, 5, /* seconds; phones must not remember this on other networks */
            0, 4, ip[0], ip[1], ip[2], ip[3],
        };
        if (end + (int)sizeof(answer) > size) {
            return 0;
        }
        memcpy(msg + end, answer, sizeof(answer));
        end += sizeof(answer);
    }
    return end;
}

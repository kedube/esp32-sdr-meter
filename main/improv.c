/* SPDX-License-Identifier: Apache-2.0 */
#include "improv.h"

#include <string.h>

static const char MAGIC[] = "IMPROV\x01"; /* with the protocol version */
#define MAGIC_LEN 7
#define HEADER 9

static uint8_t checksum(const uint8_t *p, int n)
{
    uint8_t sum = 0;
    while (n--) {
        sum += *p++;
    }
    return sum;
}

improv_event_t improv_feed(improv_reader_t *r, uint8_t byte)
{
    if (r->len < 0) { /* the previous call completed something */
        r->len = 0;
    }
    bool packet = r->len >= MAGIC_LEN && !memcmp(r->buf, MAGIC, MAGIC_LEN);
    if (!packet && (byte == '\n' || byte == '\r')) {
        r->buf[r->len] = 0;
        bool empty = !r->len;
        r->len = -1;
        return empty ? IMPROV_NOTHING : IMPROV_LINE;
    }
    if (r->len == IMPROV_MAX_PACKET) {
        r->len = 0;
    }
    r->buf[r->len++] = byte;
    if (!packet) {
        /* A packet may follow noise that did not end with a line break. */
        if (r->len > MAGIC_LEN && !memcmp(r->buf + r->len - MAGIC_LEN, MAGIC, MAGIC_LEN)) {
            memcpy(r->buf, MAGIC, MAGIC_LEN);
            r->len = MAGIC_LEN;
        }
        return IMPROV_NOTHING;
    }
    if (r->len < HEADER || r->len < HEADER + r->buf[8] + 1) {
        return IMPROV_NOTHING;
    }
    bool ok = checksum(r->buf, r->len - 1) == r->buf[r->len - 1];
    r->len = -1;
    return ok ? IMPROV_PACKET : IMPROV_BROKEN;
}

int improv_build(uint8_t out[IMPROV_MAX_PACKET + 2], uint8_t type, const uint8_t *data, int len)
{
    uint8_t *p = out + 1;
    out[0] = '\n';
    memcpy(p, MAGIC, MAGIC_LEN);
    p[7] = type;
    p[8] = (uint8_t)len;
    memcpy(p + HEADER, data, len);
    p[HEADER + len] = checksum(p, HEADER + len);
    p[HEADER + len + 1] = '\n';
    return HEADER + len + 3;
}

int improv_result(uint8_t out[255], uint8_t command, const char *const *strings, int count)
{
    int n = 2;
    for (int i = 0; i < count; i++) {
        size_t len = strlen(strings[i]);
        if (n + 1 + len > 255) {
            return 0;
        }
        out[n++] = (uint8_t)len;
        memcpy(out + n, strings[i], len);
        n += len;
    }
    out[0] = command;
    out[1] = (uint8_t)(n - 2);
    return n;
}

static bool take_string(const uint8_t **p, const uint8_t *end, char *out, size_t size)
{
    if (*p >= end || **p >= size || **p > end - *p - 1) {
        return false;
    }
    size_t n = *(*p)++;
    memcpy(out, *p, n);
    out[n] = 0;
    *p += n;
    return strlen(out) == n;
}

bool improv_parse_wifi(const uint8_t *data, int len, char ssid[33], char pass[65])
{
    const uint8_t *end = data + len;
    return take_string(&data, end, ssid, 33) && take_string(&data, end, pass, 65) && ssid[0];
}

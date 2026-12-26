/* SPDX-License-Identifier: Apache-2.0 */
#include "names.h"

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool is_lower(char c)
{
    return c >= 'a' && c <= 'z';
}

void names_host(const char *name, char *out, size_t size)
{
    size_t n = 0;
    bool gap = false;
    for (; *name; name++) {
        char c = *name >= 'A' && *name <= 'Z' ? (char)(*name - 'A' + 'a') : *name;
        if (!is_digit(c) && !is_lower(c)) {
            gap = n > 0; /* one dash for everything between two words */
            continue;
        }
        if (n + gap + 1 >= size) {
            break;
        }
        if (gap) {
            out[n++] = '-';
            gap = false;
        }
        out[n++] = c;
    }
    out[n] = 0;
}

bool names_server_ok(const char *name)
{
    if (!name[0]) {
        return false;
    }
    for (; *name; name++) {
        char c = *name;
        if (!is_digit(c) && !is_lower(c) && !(c >= 'A' && c <= 'Z') && c != '.' && c != '-' && c != ':') {
            return false;
        }
    }
    return true;
}

/* SPDX-License-Identifier: Apache-2.0 */
#include "names.h"

#include <string.h>
#include <strings.h>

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

bool names_host_is_local(const char *host)
{
    static const char *const LOCAL[] = { ".local", ".lan", ".home", ".home.arpa", ".internal", ".localdomain" };
    if (host[0] == '[') {
        return true; /* an IPv6 address */
    }
    size_t n = strcspn(host, ":"); /* the port */
    bool number = true, dot = false;
    for (size_t i = 0; i < n; i++) {
        number = number && (is_digit(host[i]) || host[i] == '.');
        dot = dot || host[i] == '.';
    }
    if (number || !dot) {
        return true; /* no name on the internet ends in a number, or has just one part */
    }
    for (size_t i = 0; i < sizeof(LOCAL) / sizeof(LOCAL[0]); i++) {
        size_t len = strlen(LOCAL[i]);
        if (n > len && !strncasecmp(host + n - len, LOCAL[i], len)) {
            return true;
        }
    }
    return false;
}

bool names_without_port(const char *host, char *out, size_t size)
{
    bool number = host[0] == '['; /* an IPv6 address, which has colons itself */
    size_t n = number ? strcspn(host, "]") + 1 : strcspn(host, ":");
    if (!n || n >= size || (number && n > strlen(host))) {
        return false;
    }
    memcpy(out, host, n);
    out[n] = 0;
    if (number) {
        out[n - 1] = 0;
        bool ok = names_server_ok(out + 1);
        out[n - 1] = ']';
        return ok;
    }
    return names_server_ok(out);
}

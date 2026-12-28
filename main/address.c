/* SPDX-License-Identifier: Apache-2.0 */
#include "address.h"

#include <stddef.h>

#define SETUP_AP 0xC0A80401u /* SETUP_AP_IP in network.h */

bool address_parse(const char *text, uint32_t *out)
{
    uint32_t value = 0;
    for (int part = 0; part < 4; part++) {
        unsigned n = 0;
        int digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 4) {
            n = 10 * n + (unsigned)(*text++ - '0');
            digits++;
        }
        /* A leading zero can mean an octal number. */
        if (!digits || digits > 3 || n > 255 || (digits > 1 && text[-digits] == '0') || *text != (part < 3 ? '.' : 0)) {
            return false;
        }
        value = value << 8 | n;
        text += part < 3;
    }
    *out = value;
    return true;
}

/* An address that a device can have. */
static bool is_host(uint32_t ip)
{
    uint32_t first = ip >> 24;
    return first && first != 127 && first < 224;
}

const char *address_check(const char *ip, const char *mask, const char *gateway, const char *dns)
{
    uint32_t i, m, g, d;
    if (!address_parse(ip, &i) || !is_host(i)) {
        return "The IP address must look like 192.168.1.50";
    }
    if (i == SETUP_AP) {
        return "The board needs 192.168.4.1 for its set-up network. Choose another IP address.";
    }
    if (!address_parse(mask, &m) || !m || (~m & (~m + 1)) || ~m < 3) {
        return "The network mask must look like 255.255.255.0";
    }
    if (!(i & ~m) || (i & ~m) == ~m) {
        return "The first and the last address of a network cannot be used. Choose another IP address.";
    }
    if (!address_parse(gateway, &g) || !is_host(g)) {
        return "The router's address must look like 192.168.1.1";
    }
    if ((g ^ i) & m) {
        return "The IP address is not in the router's network. With the mask 255.255.255.0, the first three numbers must be the same.";
    }
    if (g == i) {
        return "This is the router's address. The board needs one of its own.";
    }
    return dns[0] && (!address_parse(dns, &d) || !is_host(d)) ? "The DNS server must be an IP address, or empty to use the router" : NULL;
}

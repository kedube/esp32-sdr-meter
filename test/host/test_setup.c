/* SPDX-License-Identifier: Apache-2.0
 *
 * Tests of the parsers used during set-up: Wi-Fi over USB and the name lookups
 * of phones. Both take whatever the other side sends. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "captive.h"
#include "improv.h"

static improv_event_t feed_all(improv_reader_t *r, const uint8_t *p, int n)
{
    improv_event_t last = IMPROV_NOTHING;
    for (int i = 0; i < n; i++) {
        improv_event_t e = improv_feed(r, p[i]);
        if (e != IMPROV_NOTHING) {
            last = e;
            if (e == IMPROV_PACKET) {
                return e;
            }
        }
    }
    return last;
}

static void test_improv(void)
{
    /* Example from the specification: "MyWirelessAP", "mysecurepassword". */
    static const uint8_t wifi[] = "\x0CMyWirelessAP\x10mysecurepassword";
    uint8_t data[2 + sizeof(wifi) - 1] = { IMPROV_SET_WIFI, sizeof(wifi) - 1 };
    memcpy(data + 2, wifi, sizeof(wifi) - 1);
    uint8_t packet[IMPROV_MAX_PACKET + 2];
    int n = improv_build(packet, IMPROV_COMMAND, data, sizeof(data));

    improv_reader_t r = { 0 };
    char ssid[33], pass[65];
    for (int round = 0; round < 3; round++) { /* 1: after unfinished text, 2: again */
        if (round == 1) {
            feed_all(&r, (const uint8_t *)"noise IMPR", 10);
        }
        assert(feed_all(&r, packet + (round == 1), n - (round == 1)) == IMPROV_PACKET);
        assert(r.buf[7] == IMPROV_COMMAND && r.buf[8] == sizeof(data) && r.buf[9] == IMPROV_SET_WIFI);
        assert(improv_parse_wifi(r.buf + 11, r.buf[8] - 2, ssid, pass));
        assert(!strcmp(ssid, "MyWirelessAP") && !strcmp(pass, "mysecurepassword"));
    }
    packet[20] ^= 1;
    assert(feed_all(&r, packet, n) == IMPROV_BROKEN);

    /* Line breaks are ordinary bytes inside a packet. */
    static const uint8_t breaks[] = "\n\r\n\n";
    n = improv_build(packet, IMPROV_RESULT, breaks, 4);
    assert(feed_all(&r, packet, n) == IMPROV_PACKET && !memcmp(r.buf + 9, breaks, 4));

    assert(feed_all(&r, (const uint8_t *)"\r\nreset-password\r", 17) == IMPROV_LINE);
    assert(!strcmp((const char *)r.buf, "reset-password"));

    /* Longest name and password, an open network, and lengths that lie. */
    uint8_t w[2 + 33 + 65];
    memset(w, 'x', sizeof(w));
    w[0] = 32, w[33] = 64;
    assert(improv_parse_wifi(w, 98, ssid, pass) && strlen(ssid) == 32 && strlen(pass) == 64);
    assert(!improv_parse_wifi(w, 97, ssid, pass));
    w[0] = 33;
    assert(!improv_parse_wifi(w, 98, ssid, pass));
    assert(improv_parse_wifi((const uint8_t *)"\x03" "abc\x00", 5, ssid, pass) && !pass[0]);
    assert(!improv_parse_wifi((const uint8_t *)"\x03" "abc", 4, ssid, pass));
    assert(!improv_parse_wifi((const uint8_t *)"\x00\x00", 2, ssid, pass));
    assert(!improv_parse_wifi((const uint8_t *)"\x03" "a\x00" "c\x00", 5, ssid, pass));
    assert(!improv_parse_wifi(NULL, 0, ssid, pass));

    uint8_t result[255];
    n = improv_result(result, IMPROV_SCAN, (const char *[]) { "Home", "-50", "YES" }, 3);
    assert(n == 15 && !memcmp(result, "\x04\x0D\x04Home\x03-50\x03YES", 15));
    assert(improv_result(result, IMPROV_SCAN, NULL, 0) == 2 && result[1] == 0);
    char big[254];
    memset(big, 'y', 253);
    big[253] = 0;
    assert(!improv_result(result, 1, (const char *[]) { big }, 1));
    big[252] = 0;
    assert(improv_result(result, 1, (const char *[]) { big }, 1) == 255);
    assert(improv_build(packet, IMPROV_RESULT, result, 255) == IMPROV_MAX_PACKET + 2);
}

static void test_captive(void)
{
    static const uint8_t ip[4] = { 192, 168, 4, 1 };
    static const uint8_t query[] = "\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x01"
                                   "\x07" "captive\x05" "apple\x03" "com\x00\x00\x01\x00\x01"
                                   "\x00\x00\x29\x04\xd0\x00\x00\x00\x00\x00\x00"; /* EDNS, dropped */
    const int question = 12 + 19 + 4;
    uint8_t m[512];
    memcpy(m, query, sizeof(query) - 1);
    int n = captive_answer(m, sizeof(query) - 1, sizeof(m), ip);
    assert(n == question + 16);
    assert(!memcmp(m, "\x12\x34\x85\x80\x00\x01\x00\x01\x00\x00\x00\x00", 12));
    assert(!memcmp(m + 12, query + 12, question - 12) && !memcmp(m + n - 6, "\x00\x04\xc0\xa8\x04\x01", 6));

    /* IPv6 address: no error, but no answer either. */
    memcpy(m, query, sizeof(query) - 1);
    m[question - 3] = 28;
    assert(captive_answer(m, sizeof(query) - 1, sizeof(m), ip) == question && m[7] == 0);

    memcpy(m, query, sizeof(query) - 1);
    assert(!captive_answer(m, question - 1, sizeof(m), ip)); /* cut off */
    assert(!captive_answer(m, 11, sizeof(m), ip));
    assert(!captive_answer(m, question, question + 15, ip)); /* no room */
    m[2] = 0x81;
    assert(!captive_answer(m, question, sizeof(m), ip)); /* an answer, not a question */
}

static void test_garbage(void)
{
    static const uint8_t ip[4] = { 1, 2, 3, 4 };
    improv_reader_t r = { 0 };
    srand(1);
    for (int i = 0; i < 300000; i++) {
        /* Exact allocations, so the sanitizer sees every byte too many. */
        int n = rand() % 80, size = n + rand() % 20;
        uint8_t *m = malloc(size + 1);
        for (int k = 0; k < n; k++) {
            m[k] = rand() % 4 ? rand() % 8 : rand();
        }
        int out = captive_answer(m, n, size, ip);
        assert(out >= 0 && out <= size);
        free(m);

        char ssid[33], pass[65];
        uint8_t *w = malloc(n + 1);
        for (int k = 0; k < n; k++) {
            w[k] = rand() % 3 ? 'a' : rand() % 70;
        }
        improv_parse_wifi(w, n, ssid, pass);
        free(w);
        for (int k = 0; k < 40; k++) {
            static const char some[] = "IMPROV\x01\x03\n\r";
            improv_feed(&r, rand() % 2 ? some[k % 10] : rand());
        }
    }
}

int main(void)
{
    test_improv();
    test_captive();
    test_garbage();
    puts("set-up: all tests passed");
}

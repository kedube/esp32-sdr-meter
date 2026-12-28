/* SPDX-License-Identifier: Apache-2.0
 * Straight from FIPS 197, short instead of fast. */
#include "aes.h"
#include <string.h>

static uint8_t twice(uint8_t x) { return (uint8_t)(x << 1 ^ (x >> 7) * 0x1B); }
static uint8_t times(uint8_t x, uint8_t y)
{
    uint8_t p = 0;
    for (; y; y >>= 1, x = twice(x)) p ^= y & 1 ? x : 0;
    return p;
}

static uint8_t sbox[256], inverse[256];
static void make_boxes(void)
{
    for (int i = 0; i < 256; i++) {
        uint8_t inv = 0;
        for (int k = 1; k < 256 && i; k++) if (times((uint8_t)i, (uint8_t)k) == 1) inv = (uint8_t)k;
        uint8_t s = inv, r = inv;
        for (int k = 0; k < 4; k++) { r = (uint8_t)(r << 1 | r >> 7); s ^= r; }
        sbox[i] = s ^ 0x63;
        inverse[sbox[i]] = (uint8_t)i;
    }
}

bool test_aes(const uint8_t key[16], bool decrypt, uint8_t s[16])
{
    if (!sbox[0]) make_boxes();
    uint8_t w[176], t[16], rcon = 1;
    memcpy(w, key, 16);
    for (int i = 16; i < 176; i += 4) {
        uint8_t k[4];
        memcpy(k, w + i - 4, 4);
        if (i % 16 == 0) {
            const uint8_t first = k[0];
            k[0] = sbox[k[1]] ^ rcon; k[1] = sbox[k[2]]; k[2] = sbox[k[3]]; k[3] = sbox[first];
            rcon = twice(rcon);
        }
        for (int n = 0; n < 4; n++) w[i + n] = w[i - 16 + n] ^ k[n];
    }
    for (int n = 0; n < 16; n++) s[n] ^= w[(decrypt ? 160 : 0) + n];
    for (int round = 1; round <= 10; round++) {
        const uint8_t *k = w + 16 * (decrypt ? 10 - round : round);
        for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) {
            if (decrypt) t[(c + r) % 4 * 4 + r] = inverse[s[c * 4 + r]];
            else t[c * 4 + r] = sbox[s[(c + r) % 4 * 4 + r]];
        }
        if (decrypt) for (int n = 0; n < 16; n++) t[n] ^= k[n];
        for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) {
            const uint8_t *a = t + 4 * c;
            const uint8_t m0 = decrypt ? 14 : 2, m1 = decrypt ? 11 : 3, m2 = decrypt ? 13 : 1, m3 = decrypt ? 9 : 1;
            s[4 * c + r] = round == 10 ? a[r]
                : times(a[r], m0) ^ times(a[(r + 1) % 4], m1) ^ times(a[(r + 2) % 4], m2) ^ times(a[(r + 3) % 4], m3);
        }
        if (!decrypt) for (int n = 0; n < 16; n++) s[n] ^= k[n];
    }
    return true;
}

/* SPDX-License-Identifier: Apache-2.0 */
#include "auth.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_random.h"
#include "psa/crypto.h"

#define SALT 16
#define KEY 32
#define ROUNDS 10000

static void to_hex(const uint8_t *in, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) {
        sprintf(out + 2 * i, "%02x", in[i]);
    }
}

/* PBKDF2, so that a copy of the flash does not reveal the password. */
static bool derive(const char *password, const char *salt_hex, char *key_hex)
{
    uint8_t key[KEY];
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    bool ok = psa_crypto_init() == PSA_SUCCESS &&
              psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256)) == PSA_SUCCESS &&
              psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, ROUNDS) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT,
                                             (const uint8_t *)salt_hex, 2 * SALT) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD,
                                             (const uint8_t *)password, strlen(password)) == PSA_SUCCESS &&
              psa_key_derivation_output_bytes(&op, key, sizeof(key)) == PSA_SUCCESS;
    psa_key_derivation_abort(&op);
    if (ok) {
        to_hex(key, KEY, key_hex);
    }
    return ok;
}

bool auth_hash(const char *password, char out[AUTH_HASH_SIZE])
{
    uint8_t salt[SALT];
    esp_fill_random(salt, sizeof(salt));
    to_hex(salt, SALT, out);
    return derive(password, out, out + 2 * SALT);
}

bool auth_check(const char *password, const char *hash)
{
    char key[2 * KEY + 1];
    return strlen(hash) == AUTH_HASH_SIZE - 1 && derive(password, hash, key) && auth_equal(key, hash + 2 * SALT);
}

bool auth_token(const char *user, const char *hash, bool secure, char out[AUTH_TOKEN_SIZE])
{
    char text[AUTH_HASH_SIZE + AUTH_USER_SIZE + 16];
    uint8_t digest[32];
    size_t len;
    /* Without a user name the same as in older versions, so that browsers stay logged in. */
    int n = snprintf(text, sizeof(text), "%s:%s%s%s", secure ? "https" : "session", hash, user[0] ? ":" : "", user);
    if (n >= (int)sizeof(text) || psa_crypto_init() != PSA_SUCCESS ||
            psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)text, n, digest, sizeof(digest), &len) != PSA_SUCCESS) {
        return false;
    }
    to_hex(digest, sizeof(digest), out);
    return true;
}

bool auth_equal(const char *a, const char *b)
{
    size_t n = strlen(a);
    if (n != strlen(b)) {
        return false;
    }
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return !diff;
}

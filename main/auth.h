/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stddef.h>

/* The password of the web page is stored as "<salt><key>" in hexadecimal. */
#define AUTH_HASH_SIZE 97
#define AUTH_TOKEN_SIZE 65
#define AUTH_USER_SIZE 64

bool auth_hash(const char *password, char out[AUTH_HASH_SIZE]);
bool auth_check(const char *password, const char *hash);

/** What a browser keeps after logging in. Changes with the user name (may be
 *  empty) and the password, survives restarts. Another one with HTTPS (`secure`), because
 *  the one without could have been read by others. */
bool auth_token(const char *user, const char *hash, bool secure, char out[AUTH_TOKEN_SIZE]);

/** Compare without giving away how much of it is right. */
bool auth_equal(const char *a, const char *b);

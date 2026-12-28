/* SPDX-License-Identifier: Apache-2.0
 * AES-128 for the tests only. On the board, its crypto hardware does this. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
bool test_aes(const uint8_t key[16], bool decrypt, uint8_t block[16]);

/* SPDX-License-Identifier: Apache-2.0
 *
 * Names on the network. No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

/** What an address can hold of `name`: "Garage reader" becomes "garage-reader". May be empty. */
void names_host(const char *name, char *out, size_t size);

/** Whether `name` can be the name or IP address of a server. */
bool names_server_ok(const char *name);

/**
 * Whether the Host of a request is an IP address, or a name that only exists in home
 * networks. Others may belong to a web site that lets its name point to the board.
 */
bool names_host_is_local(const char *host);

/**
 * Copies the Host of a request without the port. Returns false if it is empty, too long
 * or has characters that no address has.
 */
bool names_without_port(const char *host, char *out, size_t size);

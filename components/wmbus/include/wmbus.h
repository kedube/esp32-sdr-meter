/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Reads what is in a wireless M-Bus frame: which meter sent it, and its readings if they
 * are not encrypted or if the key is known.
 *
 * Portable C with no ESP-IDF dependencies, so it can be tested on a PC.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WMBUS_KEY_SIZE 16

/** Who a meter is. The number alone may exist several times. */
typedef struct {
    uint32_t number;  /**< Its 8 digits as hex digits: 0x12345678 */
    uint16_t maker;   /**< Three letters, 5 bits each */
    uint8_t  version;
    uint8_t  type;    /**< What it measures, see WMBUS_TYPE_* */
} wmbus_address_t;

enum {
    WMBUS_TYPE_OTHER = 0x00,
    WMBUS_TYPE_ELECTRICITY = 0x02,
    WMBUS_TYPE_GAS = 0x03,
    WMBUS_TYPE_HEAT = 0x04,
    WMBUS_TYPE_WARM_WATER = 0x06,
    WMBUS_TYPE_WATER = 0x07,
    WMBUS_TYPE_HEAT_COST = 0x08,
    WMBUS_TYPE_COOLING = 0x0A,
    WMBUS_TYPE_COOLING_INLET = 0x0B,
    WMBUS_TYPE_HEAT_INLET = 0x0C,
    WMBUS_TYPE_HEAT_COOLING = 0x0D,
    WMBUS_TYPE_HOT_WATER = 0x15,
    WMBUS_TYPE_COLD_WATER = 0x16,
    WMBUS_TYPE_DUAL_WATER = 0x17,
    WMBUS_TYPE_WASTE_WATER = 0x28,
    WMBUS_TYPE_RADIO = 0x37, /**< Added to a meter that it does not know more about */
};

typedef enum {
    WMBUS_READ = 0,      /**< The readings are there */
    WMBUS_NEEDS_KEY,
    WMBUS_WRONG_KEY,
    WMBUS_UNKNOWN_CODE,  /**< Encrypted in a way that is not supported */
    WMBUS_UNKNOWN_FORMAT,/**< The maker's own */
    WMBUS_NOTHING,       /**< Understood, but without a reading */
    WMBUS_WAITING,       /**< Shortened; it can be read once a complete one was heard */
} wmbus_state_t;

/** What a meter shows now. */
typedef enum {
    WMBUS_ENERGY = 0,    /**< kWh */
    WMBUS_ENERGY_BACK,   /**< kWh fed back into the grid */
    WMBUS_VOLUME,        /**< m³ */
    WMBUS_HEAT_UNITS,    /**< of a heat cost allocator, without a unit */
    WMBUS_POWER,         /**< W */
    WMBUS_FLOW,          /**< m³/h */
    WMBUS_FLOW_TEMP,     /**< °C, to the user */
    WMBUS_RETURN_TEMP,   /**< °C, back from the user */
    WMBUS_ROOM_TEMP,     /**< °C, around the meter */
    WMBUS_VALUES,
} wmbus_value_t;

/** Those that count, for which there may be an older reading as well. They come first above. */
#define WMBUS_COUNTERS (WMBUS_HEAT_UNITS + 1)

/** What a meter warns of now, not what it did in the past. */
typedef enum {
    WMBUS_LOW_BATTERY = 0,
    WMBUS_LEAK,          /**< Water never stops running */
    WMBUS_BURST,         /**< Much water runs for a long time */
    WMBUS_DRY,           /**< No water in the meter, or air */
    WMBUS_REVERSE,       /**< It flows backwards */
    WMBUS_TAMPER,        /**< Taken off, or a magnet */
    WMBUS_FAULT,         /**< Anything else that it calls an error */
    WMBUS_WARNINGS,
} wmbus_warning_t;

/** The reading on the last day of a billing period, or of a month if the meter keeps that. */
typedef struct {
    bool     known;
    uint32_t date;       /**< 20261231, or 0 if the meter does not tell */
    double   value;
} wmbus_billed_t;

typedef struct {
    wmbus_address_t address;
    wmbus_state_t   state;
    bool            encrypted;
    uint8_t         can_warn;           /**< Bit n: the message tells about wmbus_warning_t n */
    uint8_t         warnings;           /**< Bit n: it warns of that */
    uint32_t        known;              /**< Bit n: value[n] is there */
    double          value[WMBUS_VALUES];
    wmbus_billed_t  billed[WMBUS_COUNTERS];
} wmbus_message_t;

/** AES with one block of 16 bytes, in place. Returns false if that did not work. */
typedef bool (*wmbus_aes_t)(const uint8_t key[WMBUS_KEY_SIZE], bool decrypt, uint8_t block[16]);

/** What the shortened messages of some makers leave out, as learned from complete ones. */
#define WMBUS_LAYOUTS 8
#define WMBUS_LAYOUT_MAX 128
typedef struct {
    uint16_t signature;
    uint8_t  len;     /* 0: free */
    uint8_t  heads[WMBUS_LAYOUT_MAX];
} wmbus_layout_t;

typedef struct {
    wmbus_layout_t layout[WMBUS_LAYOUTS];
    unsigned next;
} wmbus_layouts_t;

/** Only the address, for finding the key. Returns false if the frame is not from a meter. */
bool wmbus_address(const uint8_t *frame, size_t len, wmbus_address_t *out);

/**
 * @param frame    Without checksums, starting with the length byte
 * @param key      Or NULL
 * @param layouts  Kept between calls. All zeros is a valid start.
 */
bool wmbus_read(const uint8_t *frame, size_t len, const uint8_t *key, wmbus_aes_t aes, wmbus_layouts_t *layouts,
                wmbus_message_t *out);

/** "KAM-12345678-1B-16": maker, number, version and type. */
#define WMBUS_ID_SIZE 20
void wmbus_id(const wmbus_address_t *a, char out[WMBUS_ID_SIZE]);
bool wmbus_parse_id(const char *text, wmbus_address_t *out);
bool wmbus_same(const wmbus_address_t *a, const wmbus_address_t *b);

/** The maker's name, or its three letters if that is not known. `out` holds these. */
const char *wmbus_maker(uint16_t maker, char out[5]);

/** What a meter measures, WMBUS_TYPE_*. Some makers have their own numbers for it. */
uint8_t wmbus_medium(const wmbus_address_t *a);

/** "cold water" */
const char *wmbus_type(uint8_t medium);

/** Whether such devices may have a reading that goes up with use. Smoke detectors do not. */
bool wmbus_counts(uint8_t medium);

/** 32 hex digits, with or without spaces. */
bool wmbus_parse_key(const char *text, uint8_t out[WMBUS_KEY_SIZE]);

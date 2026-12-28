/* SPDX-License-Identifier: Apache-2.0
 *
 * What all kinds of meters have in common, whatever radio protocol they use.
 * No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "amr_decoder.h"
#include "orion.h"
#include "wmbus.h"

/* How the settings and Home Assistant know a meter: those of amr_protocol_t, and these.
 * The numbers are in flash, so they must stay. */
enum {
    PROTO_ORION = AMR_READING_COUNT,
    PROTO_ORION_ENDPOINT,
    PROTO_MBUS,
    PROTO_COUNT,
};

/* What is counted on the page: those up to AMR_PROTO_COUNT, and these. */
enum {
    PACKET_ORION = AMR_PROTO_COUNT,
    PACKET_ORION_ENDPOINT,
    PACKET_T1,
    PACKET_C1,
    PACKET_TYPES,
    PACKET_SAME = PACKET_TYPES, /* another reading of the packet before */
};

typedef enum { REGION_AMERICA = 0, REGION_EUROPE, REGION_COUNT } region_t;

typedef enum {
    METER_ELECTRIC = 0,
    METER_GAS,
    METER_WATER,
    METER_HEAT,      /* or cooling */
    METER_ALLOCATOR, /* of heating costs, on a radiator */
    METER_KIND_COUNT,
    METER_UNKNOWN = METER_KIND_COUNT,
} meter_kind_t;

typedef struct {
    uint8_t  protocol;
    uint8_t  packet;
    uint8_t  type;        /* amr_message_t */
    uint8_t  leak, leak_now, backflow, no_use;
    uint16_t tamper;
    uint32_t id;
    uint32_t origin;      /* M-Bus: maker, version and type, as numbers exist several times. Else 0 */
    float    snr_db;
    bool     readable;    /* else there is no `raw` */
    uint32_t raw;         /* M-Bus: l; Wh of electricity, else 10 Wh; units of an allocator */
    /* M-Bus */
    uint8_t  what;        /* wmbus_value_t of `raw` */
    uint8_t  state;       /* wmbus_state_t */
    uint8_t  can_warn, warnings; /* bit n: wmbus_warning_t n */
    bool     has_billed;
    uint32_t billed;      /* the reading on the last billing day, like `raw` */
    uint32_t billed_on;   /* 20261231, or 0 if the meter does not tell */
    uint16_t known;       /* bit n: extra[n] is there */
    float    extra[WMBUS_VALUES]; /* what comes with the reading, in the units of wmbus_value_t */
} reading_t;

/* For anything that has these three. */
#define SAME_METER(a, b) ((a)->id == (b)->id && (a)->protocol == (b)->protocol && (a)->origin == (b)->origin)

void reading_from_amr(const amr_message_t *m, reading_t *out);
void reading_from_orion(const orion_message_t *m, reading_t *out);
/** `m` may be from a frame that could not be read. */
void reading_from_mbus(const wmbus_message_t *m, char mode, float snr_db, reading_t *out);

/** Some meters spread what they have over several messages. Adds what is only in the one
 * before, if both could be read. */
void reading_complete(reading_t *r, const reading_t *before);

/** Tells whether the rest of the readings is still the same. 0 without any. */
uint32_t reading_extras(const reading_t *r);

/** "2026-12-31" from 20261231. */
#define DATE_SIZE 11
void date_text(uint32_t date, char out[DATE_SIZE]);

/** "leak", "burst", ... */
const char *warning_name(int warning);

/** For the page: "read", "needs_key", ... */
const char *mbus_state(int state);

uint32_t mbus_origin(const wmbus_address_t *a);
wmbus_address_t mbus_address(uint32_t id, uint32_t origin);

/** "SCM", "M-Bus" */
const char *protocol_name(int protocol);
/** "SCM", "T1" */
const char *packet_name(int packet);

/** Whether the board listens to meters of this protocol. `orion` is a setting. */
bool protocol_heard(int protocol, region_t region, bool orion);
/** The types of packets it listens to. Returns how many. */
int packet_types(region_t region, bool orion, uint8_t out[PACKET_TYPES]);

/** What a meter measures, as far as it tells. `type` counts for America, `origin` for M-Bus. */
meter_kind_t meter_kind(int protocol, uint8_t type, uint32_t origin);
/** What the reading of an M-Bus meter of this kind is. */
wmbus_value_t kind_value(meter_kind_t kind);

/** The units that Home Assistant accepts for a kind. */
bool unit_fits(meter_kind_t kind, const char *unit);
/** What `raw` of an M-Bus meter has to be multiplied with. 0 if the unit does not fit. */
double mbus_scale(uint32_t origin, meter_kind_t kind, const char *unit);

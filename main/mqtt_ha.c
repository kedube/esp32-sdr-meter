/* SPDX-License-Identifier: Apache-2.0
 *
 * MQTT with Home Assistant discovery.
 *
 *   <base>/status                online / offline (last will)
 *   <base>/receiver              receiver diagnostics, JSON, every minute
 *   <base>/system                health of the board, JSON, every minute
 *   <base>/meter/<proto>_<id>    latest reading, JSON, retained
 *   <base>/raw/<proto>_<id>      M-Bus messages as received, in hex, if that is turned on
 *   <prefix>/<component>/<node>/<object>/config   discovery, retained
 */
#include "mqtt_ha.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "airspy.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "health.h"
#include "mbedtls/x509_crt.h"
#include "mqtt_client.h"
#include "network.h"
#include "wmbus_radio.h"

static const char *TAG = "mqtt";

static const app_config_t *s_cfg;
static esp_mqtt_client_handle_t s_client;
static volatile bool s_connected;
static volatile uint32_t s_connected_at; /* uptime in seconds */
static volatile uint32_t s_connections;
static bool s_tls;
static const char *volatile s_problem = "";
static char s_node[24];
static char s_status_topic[64];
static char *s_certificate; /* NULL: the publicly trusted ones */

/* What M-Bus meters send besides the reading. Home Assistant only gets to know what a
 * meter really has, when that is heard. */
static const struct {
    const char *key, *name, *device_class, *unit, *state_class;
} EXTRAS[WMBUS_VALUES] = {
    [WMBUS_ENERGY] = { "energy_kwh", "Energy", "energy", "kWh", "total_increasing" },
    [WMBUS_ENERGY_BACK] = { "energy_back_kwh", "Energy returned", "energy", "kWh", "total_increasing" },
    [WMBUS_VOLUME] = { "volume_m3", "Volume", "volume", "m³", "total_increasing" },
    [WMBUS_HEAT_UNITS] = { "heat_units", "Units", NULL, "units", "total_increasing" },
    [WMBUS_POWER] = { "power_w", "Power", "power", "W", "measurement" },
    [WMBUS_FLOW] = { "flow_m3h", "Flow", "volume_flow_rate", "m³/h", "measurement" },
    [WMBUS_FLOW_TEMP] = { "flow_temperature_c", "Flow temperature", "temperature", "°C", "measurement" },
    [WMBUS_RETURN_TEMP] = { "return_temperature_c", "Return temperature", "temperature", "°C", "measurement" },
    [WMBUS_ROOM_TEMP] = { "room_temperature_c", "Room temperature", "temperature", "°C", "measurement" },
};
/* Each is on or off. The object is the key, except for the leak, which has the name that it has
 * for other meters. */
static const struct {
    const char *key, *object, *name, *device_class;
} WARNINGS[WMBUS_WARNINGS] = {
    [WMBUS_LOW_BATTERY] = { "battery_low", "battery_low", "Battery", "battery" },
    [WMBUS_LEAK] = { "leak_now", "leak_warning", "Leak warning", "problem" },
    [WMBUS_BURST] = { "burst", "burst", "Burst warning", "problem" },
    [WMBUS_DRY] = { "dry", "dry", "No water in the meter", "problem" },
    [WMBUS_REVERSE] = { "reverse_flow", "reverse_flow", "Reverse flow", "problem" },
    [WMBUS_TAMPER] = { "tampered", "tampered", "Tampering", "tamper" },
    [WMBUS_FAULT] = { "fault", "fault", "Meter fault", "problem" },
};
enum { TELLS_WARNING = WMBUS_VALUES, TELLS_BILLED = TELLS_WARNING + WMBUS_WARNINGS, TELLS_BILLED_ON, TELLS_COUNT };
static struct {
    uint32_t id, origin;
    uint32_t told; /* bit n: EXTRAS[n], and those above */
} s_extras[MAX_METERS]; /* only used by the task that publishes */
static volatile bool s_tell_again;

bool mqtt_ha_connected(void)
{
    return s_connected;
}

uint32_t mqtt_ha_connections(void)
{
    return s_connections;
}

const char *mqtt_ha_problem(void)
{
    return s_connected ? "" : s_problem;
}

/* The library does not tell which version was agreed on, so only name it if there
 * is just one. */
#if CONFIG_MBEDTLS_SSL_PROTO_TLS1_3
#define TLS_NAME "TLS"
#else
#define TLS_NAME "TLS 1.2"
#endif

cJSON *mqtt_ha_json(void)
{
    if (!s_connected) {
        return cJSON_CreateNull();
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "connected_s", (uint32_t)(esp_timer_get_time() / 1000000) - s_connected_at);
    cJSON_AddStringToObject(o, "tls", s_tls ? TLS_NAME : "");
    cJSON_AddBoolToObject(o, "own_certificate", s_tls && s_certificate);
    return o;
}

static const char NO_ANSWER[] = "The broker does not answer. Check its address.";

/* `own`: the user has added a certificate. */
static const char *explain(const esp_mqtt_error_codes_t *e, bool own)
{
    if (e->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        bool login = e->connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME ||
                     e->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED;
        return login ? "The broker does not accept this user name and password." : "The broker refused the connection.";
    }
    if (e->esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) {
        return "No device with this name was found. Try the broker's IP address.";
    }
    /* The TLS library does not pass on which of the two it is. */
    if (e->esp_tls_cert_verify_flags || e->esp_tls_stack_err == -MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ||
            e->esp_tls_stack_err == -MBEDTLS_ERR_X509_FATAL_ERROR) {
        return own ? "The broker's certificate was not signed by the one under Advanced, or it was made for another address."
                   : "The broker's certificate is not from a public authority, or it was made for another address. "
                     "If it is your own, add the certificate that signed it under Advanced.";
    }
    if (e->esp_tls_stack_err) {
        return "No secure connection. If the broker does not use TLS, start the address with mqtt://.";
    }
    switch (e->esp_transport_sock_errno) {
    case ECONNREFUSED:
    case ECONNRESET:
    case ENOTCONN:
        return "There is a device at this address, but no MQTT broker on this port.";
    default:
        return NO_ANSWER;
    }
}

#define SLUG_SIZE 40
#define OBJECT_SIZE (SLUG_SIZE + 24)

static void meter_slug(const meter_config_t *m, char *out, size_t size)
{
    static const char *const SLUGS[PROTO_COUNT] = {
        "scm", "scmplus", "idm", "r900", "netidm_used", "netidm_returned", "orion", "orion_endpoint",
    };
    if (m->protocol != PROTO_MBUS) {
        snprintf(out, size, "%s_%lu", SLUGS[m->protocol], m->id);
        return;
    }
    /* KAM-12345678-1B-16 becomes mbus_kam_12345678_1b_16 */
    const wmbus_address_t a = mbus_address(m->id, m->origin);
    char id[WMBUS_ID_SIZE];
    wmbus_id(&a, id);
    for (char *c = id; *c; c++) {
        *c = isalnum((unsigned char)*c) ? (char)tolower((unsigned char)*c) : '_';
    }
    snprintf(out, size, "mbus_%s", id);
}

/* As it is printed on the meter. */
static void meter_number(const meter_config_t *m, char *out, size_t size)
{
    snprintf(out, size, m->protocol == PROTO_MBUS ? "%08lX" : "%lu", m->id);
}

static const char *meter_maker(const meter_config_t *m, char letters[5])
{
    return wmbus_maker(mbus_address(m->id, m->origin).maker, letters);
}

static bool publish_json(const char *topic, cJSON *json, bool retain)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    bool ok = text && esp_mqtt_client_enqueue(s_client, topic, text, 0, 1, retain, true) >= 0;
    free(text);
    return ok;
}

/* The time `age_s` seconds ago as Home Assistant reads it, or null until the clock is set. */
static void add_time(cJSON *o, const char *key, uint32_t age_s)
{
    time_t then = time(NULL) - age_s;
    char text[32];
    struct tm tm;
    strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S+00:00", gmtime_r(&then, &tm));
    cJSON_AddItemToObject(o, key, tm.tm_year >= 126 ? cJSON_CreateString(text) : cJSON_CreateNull());
}

/* --------------------------------------------------------------- discovery */

static void clear_discovery(const char *component, const char *object)
{
    char topic[160];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config", s_cfg->ha_prefix, component, s_node, object);
    esp_mqtt_client_publish(s_client, topic, "", 0, 1, true);
}

static cJSON *board_device(void)
{
    cJSON *dev = cJSON_CreateObject();
    cJSON_AddStringToObject(dev, "identifiers", s_node);
    cJSON_AddStringToObject(dev, "name", app_config_board_name(s_cfg));
    cJSON_AddStringToObject(dev, "model", "ESP32-S31 + Airspy Mini");
    cJSON_AddStringToObject(dev, "sw_version", esp_app_get_description()->version);
    return dev;
}

/* Each meter is a device of its own, so that its sensors are not mixed up with
 * those of another one. */
static cJSON *meter_device(const meter_config_t *m, const char *slug)
{
    static const char *const KINDS[METER_KIND_COUNT] = { "Electric meter", "Gas meter", "Water meter", "Heat meter", "Heat cost allocator" };
    char text[80], letters[5];
    cJSON *dev = cJSON_CreateObject();
    snprintf(text, sizeof(text), "%s_%s", s_node, slug);
    cJSON_AddStringToObject(dev, "identifiers", text);
    cJSON_AddStringToObject(dev, "name", m->name);
    cJSON_AddStringToObject(dev, "manufacturer", m->protocol == PROTO_MBUS ? meter_maker(m, letters) : "ESP32 SDR Meter");
    snprintf(text, sizeof(text), "%s (%s)", KINDS[m->kind], protocol_name(m->protocol));
    cJSON_AddStringToObject(dev, "model", text);
    meter_number(m, text, sizeof(text));
    cJSON_AddStringToObject(dev, "serial_number", text);
    cJSON_AddStringToObject(dev, "via_device", s_node);
    return dev;
}

/* Fields shared by all entities. Takes ownership of `o` and `device`. */
static void announce(const char *component, const char *object, const char *state_topic, cJSON *o, cJSON *device)
{
    char text[128];
    snprintf(text, sizeof(text), "%s_%s", s_node, object);
    cJSON_AddStringToObject(o, "unique_id", text);
    cJSON_AddStringToObject(o, "state_topic", state_topic);
    cJSON_AddStringToObject(o, "availability_topic", s_status_topic);
    cJSON_AddItemToObject(o, "device", device);
    snprintf(text, sizeof(text), "%s/%s/%s/%s/config", s_cfg->ha_prefix, component, s_node, object);
    publish_json(text, o, true);
}

/* What there is of a meter: "energy" and such, or NULL. */
static const char *meter_class(const meter_config_t *m)
{
    static const char *const CLASSES[METER_KIND_COUNT] = { "energy", "gas", "water", "energy", NULL };
    return CLASSES[m->kind];
}

static bool warns_of_leaks(const meter_config_t *m)
{
    return m->protocol == AMR_PROTO_R900 || m->protocol == PROTO_ORION_ENDPOINT;
}

static void announce_meter(const meter_config_t *m)
{
    char slug[SLUG_SIZE], object[OBJECT_SIZE], topic[128];
    meter_slug(m, slug, sizeof(slug));
    snprintf(topic, sizeof(topic), "%s/meter/%s", s_cfg->base_topic, slug);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNullToObject(o, "name"); /* goes by the name of the meter */
    if (meter_class(m)) {
        cJSON_AddStringToObject(o, "device_class", meter_class(m));
    }
    cJSON_AddStringToObject(o, "state_class", "total_increasing");
    cJSON_AddStringToObject(o, "unit_of_measurement", m->unit);
    cJSON_AddStringToObject(o, "value_template", "{{ value_json.value }}");
    cJSON_AddStringToObject(o, "json_attributes_topic", topic);
    announce("sensor", slug, topic, o, meter_device(m, slug));

    snprintf(object, sizeof(object), "%s_id", slug);
    o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", "ID");
    cJSON_AddStringToObject(o, "value_template", "{{ value_json.meter_id }}");
    cJSON_AddStringToObject(o, "entity_category", "diagnostic");
    cJSON_AddStringToObject(o, "icon", "mdi:identifier");
    announce("sensor", object, topic, o, meter_device(m, slug));

    snprintf(object, sizeof(object), "%s_last_seen", slug);
    o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", "Last seen");
    cJSON_AddStringToObject(o, "device_class", "timestamp");
    cJSON_AddStringToObject(o, "value_template", "{{ value_json.last_seen }}");
    cJSON_AddStringToObject(o, "entity_category", "diagnostic");
    announce("sensor", object, topic, o, meter_device(m, slug));

    if (warns_of_leaks(m)) {
        /* Not just "leak": that is the radio's name for the number of days with one. */
        snprintf(object, sizeof(object), "%s_leak_warning", slug);
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", "Leak warning");
        cJSON_AddStringToObject(o, "device_class", "problem");
        cJSON_AddStringToObject(o, "value_template", "{{ 'ON' if value_json.leak_now else 'OFF' }}");
        announce("binary_sensor", object, topic, o, meter_device(m, slug));
    }
    if (m->protocol == AMR_PROTO_R900) {
        /* What versions before 0.4.0 called it. */
        snprintf(object, sizeof(object), "%s_leak", slug);
        clear_discovery("binary_sensor", object);
    }
}

/* ----------------------------------------------------------------- readings */

/* M-Bus: tells Home Assistant about values that this meter has not sent before. */
static void announce_extras(const meter_config_t *m, const reading_t *msg, const char *slug, const char *topic)
{
    if (s_tell_again) {
        s_tell_again = false;
        memset(s_extras, 0, sizeof(s_extras));
    }
    int at = 0;
    while (at < MAX_METERS && s_extras[at].id && !(s_extras[at].id == m->id && s_extras[at].origin == m->origin)) {
        at++;
    }
    if (at == MAX_METERS) { /* cannot happen: a change of the meters empties the list */
        return;
    }
    s_extras[at].id = m->id;
    s_extras[at].origin = m->origin;
    const uint32_t all = msg->known | (uint32_t)msg->can_warn << TELLS_WARNING | (uint32_t)msg->has_billed << TELLS_BILLED |
                         (uint32_t)(msg->billed_on != 0) << TELLS_BILLED_ON;
    const uint32_t news = all & ~s_extras[at].told;
    s_extras[at].told |= all;
    for (int i = 0; i < TELLS_COUNT; i++) {
        if (!(news >> i & 1)) {
            continue;
        }
        const bool warning = i >= TELLS_WARNING && i < TELLS_BILLED;
        const char *key, *name, *class, *unit = NULL, *state_class = NULL;
        if (warning) {
            key = WARNINGS[i - TELLS_WARNING].object;
            name = WARNINGS[i - TELLS_WARNING].name;
            class = WARNINGS[i - TELLS_WARNING].device_class;
        } else if (i < WMBUS_VALUES) {
            key = EXTRAS[i].key;
            name = EXTRAS[i].name;
            class = EXTRAS[i].device_class;
            unit = EXTRAS[i].unit;
            state_class = EXTRAS[i].state_class;
        } else {
            const bool date = i == TELLS_BILLED_ON;
            key = date ? "billing_date" : "billing_reading";
            name = date ? "Billing date" : "Billing reading";
            class = date ? "date" : meter_class(m);
            unit = date ? NULL : m->unit;
        }
        char object[OBJECT_SIZE], value[80];
        cJSON *o = cJSON_CreateObject();
        snprintf(object, sizeof(object), "%s_%s", slug, key);
        if (warning) {
            snprintf(value, sizeof(value), "{{ 'ON' if value_json.%s else 'OFF' }}", WARNINGS[i - TELLS_WARNING].key);
        } else {
            snprintf(value, sizeof(value), "{{ value_json.%s }}", key);
        }
        cJSON_AddStringToObject(o, "name", name);
        if (class) {
            cJSON_AddStringToObject(o, "device_class", class);
        }
        if (state_class) {
            cJSON_AddStringToObject(o, "state_class", state_class);
        }
        if (unit) {
            cJSON_AddStringToObject(o, "unit_of_measurement", unit);
        }
        if (i == TELLS_WARNING + WMBUS_LOW_BATTERY) {
            cJSON_AddStringToObject(o, "entity_category", "diagnostic");
        }
        cJSON_AddStringToObject(o, "value_template", value);
        announce(warning ? "binary_sensor" : "sensor", object, topic, o, meter_device(m, slug));
    }
}

/* Rounding hides binary noise such as 1234.5600000000001. */
static double tidy(double v)
{
    return round(v * 1e6) / 1e6;
}

bool mqtt_ha_publish_reading(const meter_config_t *meter, const reading_t *msg, uint32_t raw, double value,
                             uint32_t age_s)
{
    if (!s_connected) {
        return false;
    }
    char slug[SLUG_SIZE], topic[128];
    meter_slug(meter, slug, sizeof(slug));
    snprintf(topic, sizeof(topic), "%s/meter/%s", s_cfg->base_topic, slug);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "value", tidy(value));
    cJSON_AddNumberToObject(o, "raw", raw);
    cJSON_AddStringToObject(o, "protocol", protocol_name(msg->protocol));
    if (msg->protocol == PROTO_MBUS) {
        char number[16], letters[5];
        meter_number(meter, number, sizeof(number));
        cJSON_AddStringToObject(o, "meter_id", number); /* may start with zeros */
        cJSON_AddStringToObject(o, "maker", meter_maker(meter, letters));
        for (int i = 0; i < WMBUS_WARNINGS; i++) {
            if (msg->can_warn >> i & 1) {
                cJSON_AddBoolToObject(o, WARNINGS[i].key, msg->warnings >> i & 1);
            }
        }
        for (int i = 0; i < WMBUS_VALUES; i++) {
            if (msg->known >> i & 1) {
                cJSON_AddNumberToObject(o, EXTRAS[i].key, round(msg->extra[i] * 1e3) / 1e3);
            }
        }
        if (msg->has_billed) {
            cJSON_AddNumberToObject(o, "billing_reading", tidy(msg->billed * meter->scale));
        }
        if (msg->billed_on) {
            char date[DATE_SIZE];
            date_text(msg->billed_on, date);
            cJSON_AddStringToObject(o, "billing_date", date);
        }
        announce_extras(meter, msg, slug, topic);
    } else {
        cJSON_AddNumberToObject(o, "meter_id", msg->id);
        cJSON_AddNumberToObject(o, "endpoint_type", msg->type);
    }
    if (msg->protocol == AMR_PROTO_R900) {
        cJSON_AddNumberToObject(o, "leak_now", msg->leak_now);
        cJSON_AddNumberToObject(o, "leak", msg->leak);
        cJSON_AddNumberToObject(o, "backflow", msg->backflow);
        cJSON_AddNumberToObject(o, "no_use", msg->no_use);
    } else if (msg->protocol == PROTO_ORION_ENDPOINT) {
        cJSON_AddNumberToObject(o, "leak_now", msg->leak_now);
    } else if (msg->protocol == AMR_PROTO_SCM || msg->protocol == AMR_PROTO_SCM_PLUS) {
        cJSON_AddNumberToObject(o, "tamper", msg->tamper);
    }
    cJSON_AddNumberToObject(o, "snr_db", round(msg->snr_db * 10) / 10);
    add_time(o, "last_seen", age_s);
    return publish_json(topic, o, true);
}

void mqtt_ha_publish_raw(const meter_config_t *meter, const uint8_t *data, size_t len)
{
    char slug[SLUG_SIZE], topic[128], hex[2 * WMBUS_FRAME_MAX + 1] = "";
    if (!s_connected || len > WMBUS_FRAME_MAX) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        sprintf(hex + 2 * i, "%02X", data[i]);
    }
    meter_slug(meter, slug, sizeof(slug));
    snprintf(topic, sizeof(topic), "%s/raw/%s", s_cfg->base_topic, slug);
    esp_mqtt_client_enqueue(s_client, topic, hex, 0, 0, false, true);
}

/* -------------------------------------------------------------------- board */

static void announce_board(void)
{
    static const struct {
        const char *component, *topic, *object, *name, *key, *device_class, *unit, *state_class;
    } ITEMS[] = {
        { "binary_sensor", "receiver", "receiving", "Receiver", "receiving", "running", NULL, NULL },
        { "sensor", "receiver", "messages", "Messages decoded", "messages", NULL, NULL, "total_increasing" },
        { "sensor", "receiver", "level", "Input level", "level_dbfs", NULL, "dBFS", "measurement" },
        { "sensor", "receiver", "sample_rate", "Samples received", "rate_percent", NULL, "%", "measurement" },
        { "binary_sensor", "system", "problem", "Health problem", "problem", "problem", NULL, NULL },
        { "sensor", "system", "cpu_network", "Processor load, network", "cpu_network_percent", NULL, "%", "measurement" },
        { "sensor", "system", "cpu_radio", "Processor load, radio", "cpu_radio_percent", NULL, "%", "measurement" },
        { "sensor", "system", "memory", "Memory used", "memory_percent", NULL, "%", "measurement" },
        { "sensor", "system", "psram", "Extra memory used", "extra_memory_percent", NULL, "%", "measurement" },
        { "sensor", "system", "program", "Program storage used", "program_storage_percent", NULL, "%", "measurement" },
        { "sensor", "system", "settings", "Settings storage used", "settings_storage_percent", NULL, "%", "measurement" },
        { "sensor", "system", "temperature", "Chip temperature", "temperature_c", "temperature", "°C", "measurement" },
        { "sensor", "system", "wifi_signal", "Wi-Fi signal", "wifi_rssi", "signal_strength", "dBm", "measurement" },
        { "sensor", "system", "uptime", "Uptime", "uptime_h", "duration", "h", "measurement" },
        { "sensor", "system", "last_restart", "Last restart", "last_restart", NULL, NULL, NULL },
    };
    for (size_t i = 0; i < sizeof(ITEMS) / sizeof(ITEMS[0]); i++) {
        char topic[96], value[64];
        snprintf(topic, sizeof(topic), "%s/%s", s_cfg->base_topic, ITEMS[i].topic);
        snprintf(value, sizeof(value), "{{ value_json.%s }}", ITEMS[i].key);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", ITEMS[i].name);
        cJSON_AddStringToObject(o, "value_template", value);
        cJSON_AddStringToObject(o, "entity_category", "diagnostic");
        if (ITEMS[i].device_class) {
            cJSON_AddStringToObject(o, "device_class", ITEMS[i].device_class);
        }
        if (ITEMS[i].unit) {
            cJSON_AddStringToObject(o, "unit_of_measurement", ITEMS[i].unit);
        }
        if (ITEMS[i].state_class) {
            cJSON_AddStringToObject(o, "state_class", ITEMS[i].state_class);
        }
        if (!strcmp(ITEMS[i].object, "problem")) { /* so that an alert can say what is wrong */
            cJSON_AddStringToObject(o, "json_attributes_topic", topic);
            cJSON_AddStringToObject(o, "json_attributes_template", "{{ {'details': value_json.details} | tojson }}");
        }
        announce(ITEMS[i].component, ITEMS[i].object, topic, o, board_device());
    }
}

static void publish_receiver(void)
{
    airspy_status_t st;
    airspy_get_status(&st);
    uint32_t total = 0;
    for (int i = 0; i < PACKET_TYPES; i++) {
        total += st.decoder.messages[i];
    }
    char topic[96];
    snprintf(topic, sizeof(topic), "%s/receiver", s_cfg->base_topic);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "receiving", st.streaming ? "ON" : "OFF");
    cJSON_AddStringToObject(o, "state", st.state);
    cJSON_AddNumberToObject(o, "messages", total);
    cJSON_AddNumberToObject(o, "level_dbfs", round(st.decoder.level_dbfs * 10.0) / 10);
    cJSON_AddNumberToObject(o, "clip_percent", round(st.decoder.clip_percent * 100.0) / 100);
    cJSON_AddNumberToObject(o, "rate_percent", round(st.rate_percent * 10.0) / 10);
    cJSON_AddNumberToObject(o, "dsp_load_percent", roundf(st.dsp_load));
    publish_json(topic, o, false);
}

static double percent(health_space_t s)
{
    return round(1000.0 * s.used / s.total) / 10;
}

/* Home Assistant shows "unknown" for null. */
static void add_number(cJSON *o, const char *key, bool known, double value)
{
    cJSON_AddItemToObject(o, key, known ? cJSON_CreateNumber(value) : cJSON_CreateNull());
}

static void publish_system(void)
{
    health_t h;
    network_status_t net;
    health_get(&h);
    network_get_status(&net);
    char topic[96];
    snprintf(topic, sizeof(topic), "%s/system", s_cfg->base_topic);
    char *silence = health_silence(), *details = NULL;
    if (!silence || asprintf(&details, "%s%s%s", h.problem, h.problem[0] && silence[0] ? "\n" : "", silence) < 0) {
        free(silence);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "problem", details[0] ? "ON" : "OFF");
    cJSON_AddStringToObject(o, "details", details);
    free(silence);
    free(details);
    cJSON_AddNumberToObject(o, "cpu_network_percent", h.cpu_percent[0]);
    cJSON_AddNumberToObject(o, "cpu_radio_percent", h.cpu_percent[1]);
    add_number(o, "memory_percent", h.memory.total, percent(h.memory));
    add_number(o, "extra_memory_percent", h.psram.total, percent(h.psram));
    add_number(o, "program_storage_percent", h.program.total, percent(h.program));
    add_number(o, "settings_storage_percent", h.settings.total, percent(h.settings));
    add_number(o, "temperature_c", !isnan(h.temperature_c), roundf(h.temperature_c));
    add_number(o, "wifi_rssi", net.wifi_ip[0], net.wifi_rssi);
    cJSON_AddNumberToObject(o, "uptime_h", round(esp_timer_get_time() / 360e6) / 10);
    cJSON_AddStringToObject(o, "last_restart", h.last_restart);
    publish_json(topic, o, false);
}

void mqtt_ha_forget_removed(const app_config_t *next)
{
    if (!s_connected) {
        return;
    }
    for (int i = 0; i < s_cfg->meter_count; i++) {
        const meter_config_t *m = &s_cfg->meters[i];
        bool kept = !strcmp(next->ha_prefix, s_cfg->ha_prefix);
        bool found = false;
        for (int k = 0; k < next->meter_count; k++) {
            found |= SAME_METER(&next->meters[k], m);
        }
        if (kept && found) {
            continue;
        }
        char slug[SLUG_SIZE], object[OBJECT_SIZE], topic[128];
        meter_slug(m, slug, sizeof(slug));
        clear_discovery("sensor", slug);
        snprintf(object, sizeof(object), "%s_id", slug);
        clear_discovery("sensor", object);
        snprintf(object, sizeof(object), "%s_last_seen", slug);
        clear_discovery("sensor", object);
        if (warns_of_leaks(m)) {
            snprintf(object, sizeof(object), "%s_leak_warning", slug);
            clear_discovery("binary_sensor", object);
        }
        if (m->protocol == PROTO_MBUS) {
            for (int k = 0; k < WMBUS_VALUES; k++) {
                snprintf(object, sizeof(object), "%s_%s", slug, EXTRAS[k].key);
                clear_discovery("sensor", object);
            }
            for (int k = 0; k < WMBUS_WARNINGS; k++) {
                snprintf(object, sizeof(object), "%s_%s", slug, WARNINGS[k].object);
                clear_discovery("binary_sensor", object);
            }
            static const char *const BILLING[] = { "billing_reading", "billing_date" };
            for (int k = 0; k < 2; k++) {
                snprintf(object, sizeof(object), "%s_%s", slug, BILLING[k]);
                clear_discovery("sensor", object);
            }
        }
        snprintf(topic, sizeof(topic), "%s/meter/%s", s_cfg->base_topic, slug);
        esp_mqtt_client_publish(s_client, topic, "", 0, 1, true);
    }
}

void mqtt_ha_meters_changed(void)
{
    s_tell_again = true;
    /* The MQTT client must not be called with the settings locked: its own task
     * takes both locks the other way round. */
    for (int i = 0; s_connected && i < MAX_METERS; i++) {
        app_config_lock();
        meter_config_t m = s_cfg->meters[i];
        bool used = i < s_cfg->meter_count;
        app_config_unlock();
        if (used) {
            announce_meter(&m);
        }
    }
}

/* -------------------------------------------------------------- connection */

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t ev = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "connected");
        esp_mqtt_client_enqueue(s_client, s_status_topic, "online", 0, 1, true, true);
        announce_board();
        s_connected_at = (uint32_t)(esp_timer_get_time() / 1000000);
        s_connected = true;
        mqtt_ha_meters_changed();
        s_connections = s_connections + 1; /* the readings follow */
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_connected) {
            ESP_LOGW(TAG, "disconnected");
        }
        s_connected = false;
        break;
    case MQTT_EVENT_ERROR: {
        const char *problem = explain(ev->error_handle, s_certificate != NULL);
        if (s_problem != problem) {
            ESP_LOGE(TAG, "%s", problem);
        }
        s_problem = problem;
        break;
    }
    default:
        break;
    }
}

static void board_task(void *arg)
{
    while (true) {
        if (s_connected) {
            publish_receiver();
            publish_system();
        }
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}

/* -------------------------------------------------------------------- test */

typedef struct {
    SemaphoreHandle_t done;
    bool finished, own_certificate;
    const char *problem;
} test_t;

static void on_test_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    test_t *t = arg;
    esp_mqtt_event_handle_t ev = data;
    if (t->finished) {
        return;
    }
    if (id == MQTT_EVENT_CONNECTED) {
        t->problem = NULL;
    } else if (id == MQTT_EVENT_ERROR) {
        t->problem = explain(ev->error_handle, t->own_certificate);
    } else if (id != MQTT_EVENT_DISCONNECTED) {
        return;
    }
    t->finished = true;
    xSemaphoreGive(t->done);
}

/* The MQTT client refuses to start with a certificate and an address without TLS. */
static bool use_certificate(esp_mqtt_client_config_t *mc, const char *pem)
{
    if (!pem || !pem[0] || strncmp(mc->broker.address.uri, "mqtts://", 8)) {
        mc->broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
        return false;
    }
    mc->broker.verification.certificate = pem;
    return true;
}

const char *mqtt_ha_check_certificate(const char *pem)
{
    if (strstr(pem, "PRIVATE KEY")) {
        return "This is a private key, which must stay secret. The board needs the certificate.";
    }
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    int err = mbedtls_x509_crt_parse(&crt, (const unsigned char *)pem, strlen(pem) + 1);
    mbedtls_x509_crt_free(&crt);
    return err ? "This is not a certificate. It starts with -----BEGIN CERTIFICATE-----." : NULL;
}

const char *mqtt_ha_test(const char *uri, const char *user, const char *pass, const char *certificate)
{
    test_t t = { .done = xSemaphoreCreateBinary(), .problem = "The device at this address is not an MQTT broker." };
    char id[40];
    snprintf(id, sizeof(id), "%s_test%04x", s_node, (unsigned)(esp_log_timestamp() & 0xFFFF));
    esp_mqtt_client_config_t mc = {
        .broker.address.uri = uri,
        .credentials.username = user[0] ? user : NULL,
        .credentials.authentication.password = pass[0] ? pass : NULL,
        .credentials.client_id = id, /* brokers disconnect others with the same one */
        .network.timeout_ms = 5000,
        .network.disable_auto_reconnect = true,
        .task.stack_size = 5120,
    };
    t.own_certificate = use_certificate(&mc, certificate);
    esp_mqtt_client_handle_t client = t.done ? esp_mqtt_client_init(&mc) : NULL;
    if (!client) {
        t.problem = t.done ? "This is not a valid address." : "Out of memory";
    } else {
        if (esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_test_event, &t) != ESP_OK ||
                esp_mqtt_client_start(client) != ESP_OK) {
            t.problem = "Out of memory";
        } else if (!xSemaphoreTake(t.done, pdMS_TO_TICKS(15000))) {
            t.problem = NO_ANSWER;
        }
        esp_mqtt_client_destroy(client); /* waits for its task */
    }
    if (t.done) {
        vSemaphoreDelete(t.done);
    }
    return t.problem;
}

/* ------------------------------------------------------------------- start */

esp_err_t mqtt_ha_start(const app_config_t *cfg)
{
    s_cfg = cfg;
    uint8_t mac[6];
    /* Not esp_efuse_mac_get_default(): that writes 8 bytes on this chip. */
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_STA), TAG, "MAC");
    snprintf(s_node, sizeof(s_node), "sdrmeter_%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_status_topic, sizeof(s_status_topic), "%s/status", cfg->base_topic);
    if (!cfg->mqtt_uri[0]) {
        ESP_LOGW(TAG, "no broker configured yet");
        return ESP_OK;
    }

    esp_mqtt_client_config_t mc = {
        .broker.address.uri = cfg->mqtt_uri,
        .credentials.username = cfg->mqtt_user[0] ? cfg->mqtt_user : NULL,
        .credentials.authentication.password = cfg->mqtt_pass[0] ? cfg->mqtt_pass : NULL,
        .credentials.client_id = s_node,
        .session.last_will = { .topic = s_status_topic, .msg = "offline", .qos = 1, .retain = 1 },
        .session.keepalive = 30,
        .buffer.out_size = 1536,
        .outbox.limit = 64 * 1024,
    };
    s_certificate = app_config_load_pem(PEM_MQTT_CA); /* stays: the client does not copy it */
    use_certificate(&mc, s_certificate);
    s_tls = !strncmp(cfg->mqtt_uri, "mqtts://", 8);
    s_client = esp_mqtt_client_init(&mc);
    if (!s_client) {
        s_problem = "The broker's address is not valid.";
        return ESP_FAIL;
    }
    ESP_RETURN_ON_ERROR(esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL), TAG, "events");
    /* Keeps retrying by itself until the network is up. */
    ESP_RETURN_ON_ERROR(esp_mqtt_client_start(s_client), TAG, "start");
    return xTaskCreatePinnedToCore(board_task, "board", 4096, NULL, 4, NULL, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

/* SPDX-License-Identifier: Apache-2.0
 *
 * Keeps a list of every meter heard, and passes readings of the configured
 * ones on to MQTT. */
#include "meters.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "capture.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "history.h"
#include "mqtt_ha.h"
#include "nvs.h"
#include "packet_rate.h"
#include "psa/crypto.h"
#include "quiet.h"

static const char *TAG = "meters";

#define MAX_HEARD 256
#define REPUBLISH_S 300
#define EXTRAS_S 30 /* for power, temperature and such, which change all the time */
#define QUEUE 32
#define SILENT_S (3 * 3600)
#define NVS_NAMESPACE "sdrmeter"
#define NVS_HISTORY "history2" /* an array of history_kept_t; another name if that changes */
#define NVS_HISTORY_OLD "history" /* of history_old_t */

typedef struct {
    bool is_frame;
    union {
        reading_t reading;
        wmbus_frame_t frame;
    };
} event_t;

typedef struct {
    reading_t msg;     /* most recent; if it could not be read, the one before if there is one */
    uint32_t count;    /* 0 = free slot */
    uint32_t last_s;   /* uptime */
    float snr_db;      /* smoothed */
} heard_t;

typedef struct {
    uint32_t last_value;
    uint32_t last_extras;
    uint8_t last_warnings;
    uint32_t last_publish_s;
    bool published;
} meter_state_t;

static const app_config_t *s_cfg;
static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static heard_t *s_heard;
static history_t *s_history; /* one for each of s_heard, or NULL without PSRAM. slot 0: none yet */
static region_t s_region;    /* what the radio was started with */
static bool s_orion;
/* M-Bus, only used by the task below */
static wmbus_frame_t *s_frame; /* the latest of each of s_heard, for trying a new key right away */
static wmbus_layouts_t *s_layouts;
static uint32_t s_total;     /* messages of all meters */
static packet_rate_t *s_rate;
/* From before the restart, until the clock is set and the meter is heard again. */
static history_kept_t *s_kept;
static int s_kept_count;
/* Protected by the settings lock, like the meters themselves. */
static meter_state_t s_state[MAX_METERS];
static unsigned s_generation; /* counts changes of the meters */

static uint32_t uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

void meters_on_message(const amr_message_t *msg, void *ctx)
{
    event_t e = { .is_frame = false };
    reading_from_amr(msg, &e.reading);
    xQueueSend(s_queue, &e, 0);
}

void meters_on_orion(const reading_t *reading, const uint8_t *raw, size_t len)
{
    capture_add(reading, true, raw, len);
    const event_t e = { .is_frame = false, .reading = *reading };
    xQueueSend(s_queue, &e, 0);
}

void meters_on_frame(const wmbus_frame_t *frame, void *ctx)
{
    const event_t e = { .is_frame = true, .frame = *frame };
    xQueueSend(s_queue, &e, 0);
}

static int find(const meter_config_t *m);

/* Quarters of an hour since 1970, or since the start until the clock is set.
 * Hours on the clock then begin with a new one in every time zone. */
static uint32_t slot_now(void)
{
    uint32_t slot = (uint32_t)(time(NULL) / HISTORY_SLOT_S);
    return slot >= HISTORY_FIRST_SLOT ? slot : HISTORY_SLOTS + uptime_s() / HISTORY_SLOT_S;
}

static void add_to_history(history_t *h, const reading_t *msg)
{
    uint32_t now = slot_now();
    const bool taken = now >= HISTORY_FIRST_SLOT && history_take(s_kept, &s_kept_count, msg->protocol, msg->id, msg->origin, h);
    (taken || h->slot ? history_add : history_start)(h, now, msg->raw);
}

/* The place of a meter in s_heard, or the one to use for it: that of the meter heard
 * least, then longest ago. Call with s_lock held. */
static int place_for(const reading_t *msg)
{
    int slot = 0;
    for (int i = 0; i < MAX_HEARD; i++) {
        const heard_t *h = &s_heard[i];
        if (h->count && SAME_METER(&h->msg, msg)) {
            return i;
        }
        if (h->count < s_heard[slot].count || (h->count == s_heard[slot].count && h->last_s < s_heard[slot].last_s)) {
            slot = i;
        }
    }
    s_heard[slot] = (heard_t) { 0 };
    if (s_history) {
        s_history[slot].slot = 0;
    }
    return slot;
}

/* Some meters send several kinds of messages, and only one of them has the reading, or some of
 * what comes with it. */
static void take_over(reading_t *kept, reading_t *msg)
{
    reading_complete(msg, kept);
    if (msg->readable || !kept->readable) {
        *kept = *msg;
    } else {
        kept->snr_db = msg->snr_db;
        kept->packet = msg->packet;
    }
}

/* Returns true the first time a meter is heard. `mine`: it is one of the user's. */
static bool remember(reading_t *msg, uint32_t now, bool mine, const wmbus_frame_t *frame)
{
    const int i = place_for(msg);
    heard_t *slot = &s_heard[i];
    const bool first = !slot->count;
    take_over(&slot->msg, msg);
    slot->count++;
    slot->last_s = now;
    slot->snr_db = first ? msg->snr_db : slot->snr_db + (msg->snr_db - slot->snr_db) / 8;
    if (frame && s_frame) {
        s_frame[i] = *frame;
    }
    /* Meters in America have to be found by what they show, so there the history begins
     * at once. In Europe it would only be a record of the neighbours. */
    if (s_history && msg->readable && (mine || msg->protocol != PROTO_MBUS)) {
        add_to_history(&s_history[i], msg);
    }
    return first;
}

void meters_config_changed(void)
{
    /* Forget what was published, so new units and scales go out with the next message. */
    app_config_lock();
    memset(s_state, 0, sizeof(s_state));
    s_generation++;
    app_config_unlock();
}

typedef struct {
    int index;
    meter_config_t meter;
    meter_state_t state;
    unsigned generation;
} mine_t;

/* A copy of the i-th of the user's meters. Returns false if there are not that many. */
static bool get_mine(int i, mine_t *out)
{
    app_config_lock();
    bool used = i < s_cfg->meter_count;
    if (used) {
        *out = (mine_t) { i, s_cfg->meters[i], s_state[i], s_generation };
    }
    app_config_unlock();
    return used;
}

static void publish(const mine_t *mine, const reading_t *msg, uint32_t heard_s)
{
    const meter_config_t *m = &mine->meter;
    const meter_state_t *st = &mine->state;
    uint32_t raw = msg->raw;
    if (!msg->readable || (msg->protocol == PROTO_MBUS && msg->what != kind_value(m->kind))) {
        return;
    }
    if (m->bcd && !amr_bcd_to_u32(raw, &raw)) {
        ESP_LOGW(TAG, "%s: register 0x%lx is not decimal; turn off BCD for this meter", m->name, raw);
        return;
    }
    const uint32_t now = uptime_s(), extras = reading_extras(msg);
    if (st->published && st->last_value == raw && st->last_warnings == msg->warnings &&
            now - st->last_publish_s < (st->last_extras == extras ? REPUBLISH_S : EXTRAS_S)) {
        return;
    }
    if (mqtt_ha_publish_reading(m, msg, raw, raw * m->scale, now - heard_s)) {
        app_config_lock();
        if (mine->generation == s_generation) { /* else the meters have changed meanwhile */
            s_state[mine->index] = (meter_state_t) { raw, extras, msg->warnings, now, true };
        }
        app_config_unlock();
    }
}

static void save_history(void);

/* Once an hour is gentle to the flash. It loses nothing that the page shows in
 * bars of an hour: after a power cut, the use since then follows from the next
 * reading. */
static void save_history_hourly(void)
{
    static uint32_t saved;
    uint32_t slot = slot_now(), hour = slot * HISTORY_SLOT_S / 3600;
    if (slot < HISTORY_FIRST_SLOT || hour == saved) {
        return;
    }
    if (saved) {
        save_history();
    }
    saved = hour;
}

static bool find_mine(uint32_t protocol, uint32_t id, uint32_t origin, mine_t *out)
{
    for (int i = 0; get_mine(i, out); i++) {
        if (out->meter.id == id && out->meter.protocol == protocol && out->meter.origin == origin) {
            return true;
        }
    }
    return false;
}

/* `mine` is NULL for the meters of others. `msg` gets what only earlier messages told. */
static void handle(reading_t *msg, const mine_t *mine, const wmbus_frame_t *frame)
{
    uint32_t now = uptime_s();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool first = remember(msg, now, mine != NULL, frame);
    if (msg->packet < PACKET_TYPES) { /* others come from the same packet */
        s_total++;
        packet_rate_add(s_rate, now / RATE_STEP_S, msg->packet);
    }
    xSemaphoreGive(s_lock);
    if (first) {
        const meter_kind_t kind = meter_kind(msg->protocol, msg->type, msg->origin);
        const char *name = kind == METER_UNKNOWN ? "unknown kind" : METER_KIND_NAMES[kind];
        if (msg->protocol == PROTO_MBUS) {
            ESP_LOGI(TAG, "new meter: M-Bus %08lX, %s, SNR %.0f dB", msg->id, name, msg->snr_db);
        } else {
            ESP_LOGI(TAG, "new meter: %s %lu, %s, register %lu, SNR %.0f dB", protocol_name(msg->protocol), msg->id, name,
                     msg->raw, msg->snr_db);
        }
    }
    if (mine) {
        if (msg->readable) {
            ESP_LOGI(TAG, "%s: register %lu", mine->meter.name, msg->raw);
        } else {
            ESP_LOGI(TAG, "%s: %s", mine->meter.name, mbus_state(msg->state));
        }
        publish(mine, msg, now);
    }
}

/* ------------------------------------------------------------------- M-Bus */

/* The key stays loaded, as a message has several blocks. Only used by the task below. */
static bool aes_block(const uint8_t key[WMBUS_KEY_SIZE], bool decrypt, uint8_t block[16])
{
    static psa_key_id_t loaded = PSA_KEY_ID_NULL;
    static uint8_t loaded_key[WMBUS_KEY_SIZE];
    if (loaded == PSA_KEY_ID_NULL || memcmp(loaded_key, key, WMBUS_KEY_SIZE)) {
        psa_destroy_key(loaded);
        loaded = PSA_KEY_ID_NULL;
        psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&a, PSA_KEY_TYPE_AES);
        psa_set_key_bits(&a, 8 * WMBUS_KEY_SIZE);
        psa_set_key_algorithm(&a, PSA_ALG_ECB_NO_PADDING);
        psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
        if (psa_import_key(&a, key, WMBUS_KEY_SIZE, &loaded) != PSA_SUCCESS) {
            loaded = PSA_KEY_ID_NULL;
            return false;
        }
        memcpy(loaded_key, key, WMBUS_KEY_SIZE);
    }
    uint8_t out[16];
    size_t len = 0;
    const psa_status_t status = (decrypt ? psa_cipher_decrypt : psa_cipher_encrypt)(loaded, PSA_ALG_ECB_NO_PADDING, block, 16,
                                                                                   out, sizeof(out), &len);
    memcpy(block, out, sizeof(out));
    return status == PSA_SUCCESS && len == sizeof(out);
}

/* Returns false if the frame is not from a meter. `mine` is NULL for those of others. */
static bool read_frame(const wmbus_frame_t *f, const mine_t *mine, reading_t *out)
{
    wmbus_message_t m;
    if (!wmbus_read(f->data, f->len, mine && mine->meter.has_key ? mine->meter.key : NULL, aes_block, s_layouts, &m)) {
        return false;
    }
    reading_from_mbus(&m, f->mode, f->snr_db, out);
    return true;
}

static void handle_frame(const wmbus_frame_t *f)
{
    wmbus_address_t a;
    if (!wmbus_address(f->data, f->len, &a)) {
        return;
    }
    mine_t mine;
    const bool is_mine = find_mine(PROTO_MBUS, a.number, mbus_origin(&a), &mine);
    reading_t r;
    if (!f->ok) {
        const wmbus_message_t damaged = { .address = a, .state = WMBUS_NOTHING };
        reading_from_mbus(&damaged, f->mode, f->snr_db, &r);
        capture_add(&r, false, f->data, is_mine ? f->len : 0);
        return;
    }
    if (!read_frame(f, is_mine ? &mine : NULL, &r)) {
        return;
    }
    if (is_mine) {
        capture_add(&r, true, f->data, f->len);
        if (s_cfg->mqtt_raw) {
            mqtt_ha_publish_raw(&mine.meter, f->data, f->len);
        }
    } else {
        /* What others use is their business. Their meters are only listed so that the user can
         * find the right one, for which the number is enough. */
        reading_t without = r;
        without.readable = false;
        capture_add(&without, true, NULL, 0);
    }
    if (wmbus_counts(wmbus_medium(&a)) || is_mine) {
        handle(&r, is_mine ? &mine : NULL, f);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_total++;
    packet_rate_add(s_rate, uptime_s() / RATE_STEP_S, r.packet);
    xSemaphoreGive(s_lock);
}

/* The meters in the settings have changed. A new key is tried with the latest message, as
 * the next one can take minutes. */
static void read_again(void)
{
    mine_t mine;
    for (int i = 0; s_frame && get_mine(i, &mine); i++) {
        if (mine.meter.protocol != PROTO_MBUS) {
            continue;
        }
        static wmbus_frame_t f;
        reading_t r;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        const int at = find(&mine.meter);
        if (at >= 0) {
            f = s_frame[at];
        }
        xSemaphoreGive(s_lock);
        if (at < 0 || !read_frame(&f, &mine, &r)) {
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (find(&mine.meter) == at) {
            if (r.state == WMBUS_NEEDS_KEY || r.state == WMBUS_WRONG_KEY) {
                s_heard[at].msg.readable = false;
            }
            take_over(&s_heard[at].msg, &r);
        }
        const uint32_t heard_s = s_heard[at].last_s;
        xSemaphoreGive(s_lock);
        publish(&mine, &r, heard_s);
    }
}

/* A new connection: what was sent shortly before the old one broke may be lost,
 * and some meters are only heard again much later. */
static void publish_latest(void)
{
    mine_t mine;
    for (int i = 0; get_mine(i, &mine); i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int at = find(&mine.meter);
        heard_t h = s_heard[at < 0 ? 0 : at];
        xSemaphoreGive(s_lock);
        if (at >= 0) {
            mine.state.published = false; /* so that it goes out in any case */
            publish(&mine, &h.msg, h.last_s);
        }
    }
}

static void meters_task(void *arg)
{
    static event_t e;
    uint32_t connection = 0;
    unsigned generation = 0;
    while (true) {
        if (xQueueReceive(s_queue, &e, pdMS_TO_TICKS(1000))) {
            mine_t mine;
            if (e.is_frame) {
                handle_frame(&e.frame);
            } else {
                reading_t *r = &e.reading;
                handle(r, find_mine(r->protocol, r->id, r->origin, &mine) ? &mine : NULL, NULL);
            }
        }
        if (generation != s_generation) {
            generation = s_generation;
            read_again();
        }
        if (connection != mqtt_ha_connections()) {
            connection = mqtt_ha_connections();
            publish_latest();
        }
        save_history_hourly();
    }
}

static void add_mbus(cJSON *o, const reading_t *m, bool mine)
{
    const wmbus_address_t a = mbus_address(m->id, m->origin);
    char letters[5], number[9];
    snprintf(number, sizeof(number), "%08lX", m->id);
    cJSON_AddStringToObject(o, "number", number);
    cJSON_AddStringToObject(o, "maker", wmbus_maker(a.maker, letters));
    cJSON_AddStringToObject(o, "medium", wmbus_type(wmbus_medium(&a)));
    cJSON_AddStringToObject(o, "state", mbus_state(m->readable ? WMBUS_READ : m->state));
    if (m->readable) {
        cJSON_AddStringToObject(o, "measures", m->what == WMBUS_ENERGY ? "energy" : m->what == WMBUS_VOLUME ? "volume" : "units");
    }
    if (m->readable && mine) {
        cJSON_AddNumberToObject(o, "raw", m->raw);
        cJSON *warnings = cJSON_AddArrayToObject(o, "warnings");
        for (int i = 0; i < WMBUS_WARNINGS; i++) {
            if (m->warnings >> i & 1) {
                cJSON_AddItemToArray(warnings, cJSON_CreateString(warning_name(i)));
            }
        }
        cJSON_AddBoolToObject(o, "tells_leaks", m->can_warn >> WMBUS_LEAK & 1);
        if (m->has_billed) {
            cJSON_AddNumberToObject(o, "billed", m->billed);
            if (m->billed_on) {
                char date[DATE_SIZE];
                date_text(m->billed_on, date);
                cJSON_AddStringToObject(o, "billed_on", date);
            }
        }
        if (m->known >> WMBUS_ROOM_TEMP & 1) {
            cJSON_AddNumberToObject(o, "room_c", round(m->extra[WMBUS_ROOM_TEMP] * 10) / 10);
        }
    }
}

cJSON *meters_heard_json(void)
{
    cJSON *list = cJSON_CreateArray();
    uint32_t now = uptime_s();
    for (int i = 0; i < MAX_HEARD; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        const heard_t h = s_heard[i];
        xSemaphoreGive(s_lock);
        if (!h.count) {
            continue;
        }
        const reading_t *m = &h.msg;
        const meter_kind_t kind = meter_kind(m->protocol, m->type, m->origin);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "protocol", protocol_name(m->protocol));
        app_config_add_id(o, "id", m->protocol, m->id, m->origin);
        cJSON_AddStringToObject(o, "kind", kind == METER_UNKNOWN ? "" : METER_KIND_NAMES[kind]);
        if (m->protocol == PROTO_MBUS) {
            mine_t mine;
            add_mbus(o, m, find_mine(m->protocol, m->id, m->origin, &mine));
        } else {
            cJSON_AddNumberToObject(o, "type", m->type);
            cJSON_AddNumberToObject(o, "raw", m->raw);
        }
        uint32_t bcd;
        if (m->protocol == AMR_PROTO_R900 && amr_bcd_to_u32(m->raw, &bcd)) {
            cJSON_AddNumberToObject(o, "bcd", bcd);
        }
        cJSON_AddNumberToObject(o, "count", h.count);
        cJSON_AddNumberToObject(o, "age_s", now >= h.last_s ? now - h.last_s : 0);
        cJSON_AddNumberToObject(o, "snr_db", round(m->snr_db * 10) / 10);
        cJSON_AddNumberToObject(o, "signal_db", round(h.snr_db * 10) / 10);
        if (m->protocol == AMR_PROTO_R900 || m->protocol == PROTO_ORION_ENDPOINT) {
            cJSON_AddNumberToObject(o, "leak_now", m->leak_now);
        }
        if (m->protocol == AMR_PROTO_R900) {
            cJSON_AddNumberToObject(o, "backflow", m->backflow);
        }
        cJSON_AddItemToArray(list, o);
    }
    return list;
}

/* Where a meter is in s_heard, or -1. Call with s_lock held. */
static int find(const meter_config_t *m)
{
    for (int i = 0; i < MAX_HEARD; i++) {
        if (s_heard[i].count && SAME_METER(&s_heard[i].msg, m)) {
            return i;
        }
    }
    return -1;
}

/* `heard`: only those that the board listens to. */
static int my_meters(meter_config_t out[MAX_METERS], bool heard)
{
    int count = 0;
    app_config_lock();
    for (int i = 0; i < s_cfg->meter_count; i++) {
        if (!heard || protocol_heard(s_cfg->meters[i].protocol, s_region, s_orion)) {
            out[count++] = s_cfg->meters[i];
        }
    }
    app_config_unlock();
    return count;
}

/* Also runs right before a restart. */
static void save_history(void)
{
    meter_config_t *mine = malloc(MAX_METERS * sizeof(*mine));
    history_kept_t *kept = heap_caps_malloc(MAX_METERS * sizeof(*kept), MALLOC_CAP_SPIRAM);
    int count = mine && kept && s_history ? my_meters(mine, false) : 0, n = 0;
    if (count && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000))) {
        for (int i = 0; i < count; i++) {
            int at = find(&mine[i]);
            if (at >= 0 && s_history[at].slot >= HISTORY_FIRST_SLOT) {
                kept[n++] = (history_kept_t) { mine[i].protocol, mine[i].id, mine[i].origin, s_history[at] };
                continue;
            }
            for (int k = 0; k < s_kept_count; k++) { /* not heard since the last restart */
                if (SAME_METER(&s_kept[k], &mine[i])) {
                    kept[n++] = s_kept[k];
                }
            }
        }
        xSemaphoreGive(s_lock);
    }
    nvs_handle_t nvs;
    if (n && nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        esp_err_t err = nvs_set_blob(nvs, NVS_HISTORY, kept, n * sizeof(*kept));
        if (err == ESP_OK) {
            nvs_erase_key(nvs, NVS_HISTORY_OLD);
            err = nvs_commit(nvs);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "history not saved: %s", esp_err_to_name(err));
        }
        nvs_close(nvs);
    }
    free(mine);
    free(kept);
}

static void load_history(void)
{
    nvs_handle_t nvs;
    size_t size = MAX_METERS * sizeof(*s_kept);
    s_kept = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!s_kept || nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    if (nvs_get_blob(nvs, NVS_HISTORY, s_kept, &size) == ESP_OK && size % sizeof(*s_kept) == 0) {
        s_kept_count = size / sizeof(*s_kept);
    } else { /* before 0.13 */
        history_old_t *old = NULL;
        if (nvs_get_blob(nvs, NVS_HISTORY_OLD, NULL, &size) == ESP_OK && size <= MAX_METERS * sizeof(*old) &&
                size % sizeof(*old) == 0 && (old = heap_caps_malloc(size, MALLOC_CAP_SPIRAM)) &&
                nvs_get_blob(nvs, NVS_HISTORY_OLD, old, &size) == ESP_OK) {
            for (size_t i = 0; i < size / sizeof(*old); i++) {
                s_kept[s_kept_count++] = (history_kept_t) { old[i].protocol, old[i].id, 0, old[i].history };
            }
        }
        free(old);
    }
    nvs_close(nvs);
}

static void add_register(cJSON *list, uint32_t reading, bool bcd)
{
    if (reading == HISTORY_NOTHING || (bcd && !amr_bcd_to_u32(reading, &reading))) {
        cJSON_AddItemToArray(list, cJSON_CreateNull());
    } else {
        cJSON_AddItemToArray(list, cJSON_CreateNumber(reading));
    }
}

cJSON *meters_history_json(void)
{
    meter_config_t *mine = malloc(MAX_METERS * sizeof(*mine));
    uint32_t *values = malloc((HISTORY_SLOTS + 1) * sizeof(*values));
    cJSON *o = cJSON_CreateObject(), *list = cJSON_AddArrayToObject(o, "meters");
    cJSON_AddNumberToObject(o, "slot_s", HISTORY_SLOT_S);
    int count = mine && values && s_history ? my_meters(mine, false) : 0;
    for (int i = 0; i < count; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int at = find(&mine[i]);
        bool known = at >= 0 && s_history[at].slot && history_get(&s_history[at], slot_now(), values);
        xSemaphoreGive(s_lock);
        if (!known) {
            continue;
        }
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "protocol", protocol_name(mine[i].protocol));
        app_config_add_id(m, "id", mine[i].protocol, mine[i].id, mine[i].origin);
        cJSON *registers = cJSON_AddArrayToObject(m, "values"); /* see history_get() */
        for (int k = 0; k <= HISTORY_SLOTS; k++) {
            add_register(registers, values[k], mine[i].bcd);
        }
        cJSON_AddItemToArray(list, m);
    }
    free(mine);
    free(values);
    return o;
}

cJSON *meters_packets_json(void)
{
    uint16_t counts[PACKET_TYPES][RATE_STEPS];
    uint32_t total[PACKET_TYPES];
    uint8_t types[PACKET_TYPES];
    const int count = packet_types(s_region, s_orion, types);
    int steps = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t now_ms = esp_timer_get_time() / 1000;
    for (int i = 0; i < count; i++) {
        steps = packet_rate_get(s_rate, now_ms / 1000 / RATE_STEP_S, types[i], counts[i]);
    }
    memcpy(total, s_rate->total, sizeof(total));
    xSemaphoreGive(s_lock);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "now_ms", (double)now_ms);
    cJSON_AddNumberToObject(o, "step_ms", RATE_STEP_S * 1000);
    cJSON_AddNumberToObject(o, "steps", RATE_STEPS);
    cJSON *all = cJSON_AddArrayToObject(o, "types");
    for (int i = 0; i < count; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "protocol", packet_name(types[i]));
        cJSON_AddNumberToObject(t, "total", total[types[i]]);
        cJSON *list = cJSON_AddArrayToObject(t, "counts"); /* the last one is still running */
        for (int k = 0; k < steps; k++) {
            cJSON_AddItemToArray(list, cJSON_CreateNumber(counts[i][k]));
        }
        cJSON_AddItemToArray(all, t);
    }
    return o;
}

int meters_silent(meter_silence_t out[MAX_METERS])
{
    meter_config_t *mine = malloc(MAX_METERS * sizeof(*mine));
    int count = mine ? my_meters(mine, true) : 0, n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t now = uptime_s();
    for (int i = 0; i < count; i++) {
        int at = find(&mine[i]);
        uint32_t last = at < 0 ? 0 : s_heard[at].last_s;
        if (now - last > quiet_limit(SILENT_S, at < 0 ? 0 : s_heard[at].count, last)) {
            out[n] = (meter_silence_t) { .for_s = now - last, .heard = at >= 0 };
            strlcpy(out[n++].name, mine[i].name, sizeof(out->name));
        }
    }
    xSemaphoreGive(s_lock);
    free(mine);
    return n;
}

int meters_count(uint32_t out[MAX_METERS])
{
    meter_config_t *mine = malloc(MAX_METERS * sizeof(*mine));
    int count = mine ? my_meters(mine, true) : 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < count; i++) {
        int at = find(&mine[i]);
        out[i] = at < 0 ? 0 : s_heard[at].count;
    }
    if (!count) {
        out[0] = s_total;
    }
    xSemaphoreGive(s_lock);
    free(mine);
    return count ? count : 1;
}

esp_err_t meters_start(const app_config_t *cfg)
{
    s_cfg = cfg;
    s_region = cfg->region;
    s_orion = cfg->orion;
    static StaticQueue_t queue;
    uint8_t *events = heap_caps_malloc_prefer(QUEUE * sizeof(event_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    s_queue = events ? xQueueCreateStatic(QUEUE, sizeof(event_t), events, &queue) : NULL;
    s_lock = xSemaphoreCreateMutex();
    s_heard = heap_caps_calloc_prefer(MAX_HEARD, sizeof(heard_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    s_rate = heap_caps_calloc_prefer(1, sizeof(*s_rate), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    ESP_RETURN_ON_FALSE(s_queue && s_lock && s_heard && s_rate, ESP_ERR_NO_MEM, TAG, "out of memory");
    s_history = heap_caps_calloc(MAX_HEARD, sizeof(history_t), MALLOC_CAP_SPIRAM);
    if (s_region == REGION_EUROPE) {
        s_layouts = heap_caps_calloc_prefer(1, sizeof(*s_layouts), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
        s_frame = heap_caps_calloc(MAX_HEARD, sizeof(*s_frame), MALLOC_CAP_SPIRAM);
        ESP_RETURN_ON_FALSE(s_layouts && psa_crypto_init() == PSA_SUCCESS, ESP_ERR_NO_MEM, TAG, "M-Bus");
    }
    if (s_history) {
        load_history();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_register_shutdown_handler(save_history));
    }
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(meters_task, "meters", 6144, NULL, 6, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "out of memory");
    return ESP_OK;
}

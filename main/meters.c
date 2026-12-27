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
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "history.h"
#include "mqtt_ha.h"
#include "nvs.h"
#include "packet_rate.h"
#include "quiet.h"

static const char *TAG = "meters";

#define MAX_HEARD 256
#define REPUBLISH_S 300
#define SILENT_S (3 * 3600)
#define NVS_NAMESPACE "sdrmeter"
#define NVS_HISTORY "history" /* an array of history_kept_t; another name if that changes */

typedef struct {
    amr_message_t msg; /* most recent */
    uint32_t count;    /* 0 = free slot */
    uint32_t last_s;   /* uptime */
    float snr_db;      /* smoothed */
} heard_t;

typedef struct {
    uint32_t last_value;
    uint32_t last_publish_s;
    bool published;
} meter_state_t;

static const app_config_t *s_cfg;
static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static heard_t *s_heard;
static history_t *s_history; /* one for each of s_heard, or NULL without PSRAM */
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
    xQueueSend(s_queue, msg, 0);
}

static const char *guess_kind(const amr_message_t *m);
static int find(const meter_config_t *m);

/* Quarters of an hour since 1970, or since the start until the clock is set.
 * Hours on the clock then begin with a new one in every time zone. */
static uint32_t slot_now(void)
{
    uint32_t slot = (uint32_t)(time(NULL) / HISTORY_SLOT_S);
    return slot >= HISTORY_FIRST_SLOT ? slot : HISTORY_SLOTS + uptime_s() / HISTORY_SLOT_S;
}

static void add_to_history(history_t *h, const amr_message_t *msg, bool first)
{
    uint32_t now = slot_now();
    if (now >= HISTORY_FIRST_SLOT && history_take(s_kept, &s_kept_count, msg->protocol, msg->id, h)) {
        first = false;
    }
    (first ? history_start : history_add)(h, now, msg->consumption);
}

/* Returns true the first time a meter is heard. */
static bool remember(const amr_message_t *msg, uint32_t now)
{
    /* Reuse the slot of this meter; otherwise the one heard least, then longest ago. */
    heard_t *slot = &s_heard[0];
    for (int i = 0; i < MAX_HEARD; i++) {
        heard_t *h = &s_heard[i];
        if (h->count && h->msg.id == msg->id && h->msg.protocol == msg->protocol) {
            slot = h;
            break;
        }
        if (h->count < slot->count || (h->count == slot->count && h->last_s < slot->last_s)) {
            slot = h;
        }
    }
    if (slot->count && (slot->msg.id != msg->id || slot->msg.protocol != msg->protocol)) {
        slot->count = 0;
    }
    slot->msg = *msg;
    slot->count++;
    slot->last_s = now;
    bool first = slot->count == 1;
    slot->snr_db = first ? msg->snr_db : slot->snr_db + (msg->snr_db - slot->snr_db) / 8;
    if (s_history) {
        add_to_history(&s_history[slot - s_heard], msg, first);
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

static void publish(const meter_config_t *m, meter_state_t *st, const amr_message_t *msg, uint32_t heard_s)
{
    uint32_t raw = msg->consumption;
    if (m->bcd && !amr_bcd_to_u32(raw, &raw)) {
        ESP_LOGW(TAG, "%s: register 0x%lx is not decimal; turn off BCD for this meter", m->name, raw);
        return;
    }
    uint32_t now = uptime_s();
    if (st->published && st->last_value == raw && now - st->last_publish_s < REPUBLISH_S) {
        return;
    }
    if (mqtt_ha_publish_reading(m, msg, raw, raw * m->scale, now - heard_s)) {
        st->last_value = raw;
        st->last_publish_s = now;
        st->published = true;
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

static void handle(const amr_message_t *msg)
{
    uint32_t now = uptime_s();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool first = remember(msg, now);
    if (msg->protocol < AMR_PROTO_COUNT) { /* others come from the same packet */
        s_total++;
        packet_rate_add(s_rate, now / RATE_STEP_S, msg->protocol);
    }
    xSemaphoreGive(s_lock);
    if (first) {
        const char *kind = guess_kind(msg);
        ESP_LOGI(TAG, "new meter: %s %lu, %s, register %lu, SNR %.0f dB",
                 amr_protocol_name(msg->protocol), msg->id, *kind ? kind : "unknown kind",
                 msg->consumption, msg->snr_db);
    }
    for (int i = 0; i < MAX_METERS; i++) {
        app_config_lock();
        meter_config_t m = s_cfg->meters[i];
        meter_state_t st = s_state[i];
        unsigned generation = s_generation;
        bool wanted = i < s_cfg->meter_count && m.id == msg->id && m.protocol == msg->protocol;
        app_config_unlock();
        if (!wanted) {
            continue;
        }
        ESP_LOGI(TAG, "%s: register %lu", m.name, msg->consumption);
        publish(&m, &st, msg, now);
        app_config_lock();
        if (generation == s_generation) {
            s_state[i] = st;
        }
        app_config_unlock();
    }
}

/* A new connection: what was sent shortly before the old one broke may be lost,
 * and some meters are only heard again much later. */
static void publish_latest(void)
{
    for (int i = 0; i < MAX_METERS; i++) {
        app_config_lock();
        meter_config_t m = s_cfg->meters[i];
        unsigned generation = s_generation;
        bool used = i < s_cfg->meter_count;
        app_config_unlock();
        if (!used) {
            return;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int at = find(&m);
        heard_t h = s_heard[at < 0 ? 0 : at];
        xSemaphoreGive(s_lock);
        if (at < 0) {
            continue;
        }
        meter_state_t st = { 0 };
        publish(&m, &st, &h.msg, h.last_s);
        app_config_lock();
        if (generation == s_generation) {
            s_state[i] = st;
        }
        app_config_unlock();
    }
}

static void meters_task(void *arg)
{
    uint32_t connection = 0;
    while (true) {
        amr_message_t msg;
        if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(1000))) {
            handle(&msg);
        }
        if (connection != mqtt_ha_connections()) {
            connection = mqtt_ha_connections();
            publish_latest();
        }
        save_history_hourly();
    }
}

/* ERT endpoint types, according to the lists collected by the rtlamr project. */
static const char *guess_kind(const amr_message_t *m)
{
    if (m->protocol == AMR_PROTO_R900) {
        return "water";
    }
    switch (m->type & 0xF) {
    case 4: case 5: case 7: case 8:
        return "electric";
    case 0: case 1: case 2: case 9: case 12:
        return "gas";
    case 3: case 11: case 13:
        return "water";
    default:
        return "";
    }
}

cJSON *meters_heard_json(void)
{
    cJSON *list = cJSON_CreateArray();
    uint32_t now = uptime_s();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_HEARD; i++) {
        const heard_t *h = &s_heard[i];
        if (!h->count) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "protocol", amr_protocol_name(h->msg.protocol));
        cJSON_AddNumberToObject(o, "id", h->msg.id);
        cJSON_AddNumberToObject(o, "type", h->msg.type);
        cJSON_AddStringToObject(o, "kind", guess_kind(&h->msg));
        cJSON_AddNumberToObject(o, "raw", h->msg.consumption);
        uint32_t bcd;
        if (h->msg.protocol == AMR_PROTO_R900 && amr_bcd_to_u32(h->msg.consumption, &bcd)) {
            cJSON_AddNumberToObject(o, "bcd", bcd);
        }
        cJSON_AddNumberToObject(o, "count", h->count);
        cJSON_AddNumberToObject(o, "age_s", now >= h->last_s ? now - h->last_s : 0);
        cJSON_AddNumberToObject(o, "snr_db", round(h->msg.snr_db * 10) / 10);
        cJSON_AddNumberToObject(o, "signal_db", round(h->snr_db * 10) / 10);
        if (h->msg.protocol == AMR_PROTO_R900) {
            cJSON_AddNumberToObject(o, "leak_now", h->msg.leak_now);
            cJSON_AddNumberToObject(o, "backflow", h->msg.backflow);
        }
        cJSON_AddItemToArray(list, o);
    }
    xSemaphoreGive(s_lock);
    return list;
}

/* Where a meter is in s_heard, or -1. Call with s_lock held. */
static int find(const meter_config_t *m)
{
    for (int i = 0; i < MAX_HEARD; i++) {
        if (s_heard[i].count && s_heard[i].msg.id == m->id && s_heard[i].msg.protocol == m->protocol) {
            return i;
        }
    }
    return -1;
}

static int my_meters(meter_config_t out[MAX_METERS])
{
    app_config_lock();
    int count = s_cfg->meter_count;
    memcpy(out, s_cfg->meters, count * sizeof(*out));
    app_config_unlock();
    return count;
}

/* Also runs right before a restart. */
static void save_history(void)
{
    meter_config_t *mine = malloc(MAX_METERS * sizeof(*mine));
    history_kept_t *kept = heap_caps_malloc(MAX_METERS * sizeof(*kept), MALLOC_CAP_SPIRAM);
    int count = mine && kept && s_history ? my_meters(mine) : 0, n = 0;
    if (count && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000))) {
        for (int i = 0; i < count; i++) {
            int at = find(&mine[i]);
            if (at >= 0 && s_history[at].slot >= HISTORY_FIRST_SLOT) {
                kept[n++] = (history_kept_t) { mine[i].protocol, mine[i].id, s_history[at] };
                continue;
            }
            for (int k = 0; k < s_kept_count; k++) { /* not heard since the last restart */
                if (s_kept[k].id == mine[i].id && s_kept[k].protocol == mine[i].protocol) {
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
    int count = mine && values && s_history ? my_meters(mine) : 0;
    for (int i = 0; i < count; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int at = find(&mine[i]);
        bool known = at >= 0 && history_get(&s_history[at], slot_now(), values);
        xSemaphoreGive(s_lock);
        if (!known) {
            continue;
        }
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "protocol", amr_protocol_name(mine[i].protocol));
        cJSON_AddNumberToObject(m, "id", mine[i].id);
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
    uint16_t counts[AMR_PROTO_COUNT][RATE_STEPS];
    uint32_t total[AMR_PROTO_COUNT];
    int steps = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t now_ms = esp_timer_get_time() / 1000;
    for (int i = 0; i < AMR_PROTO_COUNT; i++) {
        steps = packet_rate_get(s_rate, now_ms / 1000 / RATE_STEP_S, i, counts[i]);
    }
    memcpy(total, s_rate->total, sizeof(total));
    xSemaphoreGive(s_lock);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "now_ms", (double)now_ms);
    cJSON_AddNumberToObject(o, "step_ms", RATE_STEP_S * 1000);
    cJSON_AddNumberToObject(o, "steps", RATE_STEPS);
    cJSON *types = cJSON_AddArrayToObject(o, "types");
    for (int i = 0; i < AMR_PROTO_COUNT; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "protocol", amr_protocol_name(i));
        cJSON_AddNumberToObject(t, "total", total[i]);
        cJSON *list = cJSON_AddArrayToObject(t, "counts"); /* the last one is still running */
        for (int k = 0; k < steps; k++) {
            cJSON_AddItemToArray(list, cJSON_CreateNumber(counts[i][k]));
        }
        cJSON_AddItemToArray(types, t);
    }
    return o;
}

int meters_silent(meter_silence_t out[MAX_METERS])
{
    meter_config_t *mine = malloc(MAX_METERS * sizeof(*mine));
    int count = mine ? my_meters(mine) : 0, n = 0;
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
    int count = mine ? my_meters(mine) : 0;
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
    s_queue = xQueueCreate(32, sizeof(amr_message_t));
    s_lock = xSemaphoreCreateMutex();
    s_heard = heap_caps_calloc_prefer(MAX_HEARD, sizeof(heard_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    s_rate = heap_caps_calloc_prefer(1, sizeof(*s_rate), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    ESP_RETURN_ON_FALSE(s_queue && s_lock && s_heard && s_rate, ESP_ERR_NO_MEM, TAG, "out of memory");
    s_history = heap_caps_calloc(MAX_HEARD, sizeof(history_t), MALLOC_CAP_SPIRAM);
    if (s_history) {
        load_history();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_register_shutdown_handler(save_history));
    }
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(meters_task, "meters", 6144, NULL, 6, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "out of memory");
    return ESP_OK;
}

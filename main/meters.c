/* SPDX-License-Identifier: Apache-2.0
 *
 * Keeps a list of every meter heard, and passes readings of the configured
 * ones on to MQTT. */
#include "meters.h"

#include <math.h>
#include <string.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_ha.h"

static const char *TAG = "meters";

#define MAX_HEARD 256
#define REPUBLISH_S 300

typedef struct {
    amr_message_t msg; /* most recent */
    uint32_t count;    /* 0 = free slot */
    uint32_t last_s;   /* uptime */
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
    return slot->count == 1;
}

void meters_config_changed(void)
{
    /* Forget what was published, so new units and scales go out with the next message. */
    app_config_lock();
    memset(s_state, 0, sizeof(s_state));
    s_generation++;
    app_config_unlock();
}

static void publish(const meter_config_t *m, meter_state_t *st, const amr_message_t *msg, uint32_t now)
{
    uint32_t raw = msg->consumption;
    if (m->bcd && !amr_bcd_to_u32(raw, &raw)) {
        ESP_LOGW(TAG, "%s: register 0x%lx is not decimal; turn off BCD for this meter", m->name, raw);
        return;
    }
    if (st->published && st->last_value == raw && now - st->last_publish_s < REPUBLISH_S) {
        return;
    }
    if (mqtt_ha_publish_reading(m, msg, raw, raw * m->scale)) {
        st->last_value = raw;
        st->last_publish_s = now;
        st->published = true;
    }
}

static void meters_task(void *arg)
{
    amr_message_t msg;
    while (true) {
        xQueueReceive(s_queue, &msg, portMAX_DELAY);
        uint32_t now = uptime_s();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool first = remember(&msg, now);
        xSemaphoreGive(s_lock);
        if (first) {
            const char *kind = guess_kind(&msg);
            ESP_LOGI(TAG, "new meter: %s %lu, %s, register %lu, SNR %.0f dB",
                     amr_protocol_name(msg.protocol), msg.id, *kind ? kind : "unknown kind",
                     msg.consumption, msg.snr_db);
        }
        for (int i = 0; i < MAX_METERS; i++) {
            app_config_lock();
            meter_config_t m = s_cfg->meters[i];
            meter_state_t st = s_state[i];
            unsigned generation = s_generation;
            bool wanted = i < s_cfg->meter_count && m.id == msg.id && m.protocol == msg.protocol;
            app_config_unlock();
            if (!wanted) {
                continue;
            }
            ESP_LOGI(TAG, "%s: register %lu", m.name, msg.consumption);
            publish(&m, &st, &msg, now);
            app_config_lock();
            if (generation == s_generation) {
                s_state[i] = st;
            }
            app_config_unlock();
        }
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
        cJSON_AddItemToArray(list, o);
    }
    xSemaphoreGive(s_lock);
    return list;
}

esp_err_t meters_start(const app_config_t *cfg)
{
    s_cfg = cfg;
    s_queue = xQueueCreate(32, sizeof(amr_message_t));
    s_lock = xSemaphoreCreateMutex();
    s_heard = heap_caps_calloc_prefer(MAX_HEARD, sizeof(heard_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    ESP_RETURN_ON_FALSE(s_queue && s_lock && s_heard, ESP_ERR_NO_MEM, TAG, "out of memory");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(meters_task, "meters", 6144, NULL, 6, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "out of memory");
    return ESP_OK;
}

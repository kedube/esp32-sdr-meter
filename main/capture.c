/* SPDX-License-Identifier: Apache-2.0 */
#include "capture.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "airspy.h"
#include "app_config.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "packet_log.h"
#include "web.h"

static const char *TAG = "capture";

#define MAX_MS (60 * 60 * 1000) /* in case nobody stops it */
#define REPLY_PACKETS 250

static packet_log_t *s_log; /* 2.4 MB of PSRAM, from the first start on */
static SemaphoreHandle_t s_lock;
static volatile bool s_on;
static uint32_t s_from_ms, s_to_ms;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ------------------------------------------- in the signal-processing task */

/* It must not wait for long: the USB buffers hold 6 ms. */
static bool lock(void)
{
    if (!s_on || !xSemaphoreTake(s_lock, pdMS_TO_TICKS(3))) {
        return false;
    }
    if (now_ms() - s_from_ms < MAX_MS) {
        return true;
    }
    xSemaphoreGive(s_lock);
    capture_stop();
    return false;
}

static void on_packet(const amr_packet_t *packet, void *ctx)
{
    if (lock()) {
        packet_log_packet(s_log, packet, now_ms());
        xSemaphoreGive(s_lock);
    }
}

static void on_burst(amr_decoder_t *d, const amr_burst_t *burst, void *ctx)
{
    if (lock()) {
        uint8_t *envelope = packet_log_burst(s_log, burst, now_ms());
        if (envelope) {
            amr_decoder_envelope(d, burst, envelope);
        }
        xSemaphoreGive(s_lock);
    }
}

void capture_add(const reading_t *reading, bool ok, const uint8_t *raw, size_t len)
{
    if (lock()) {
        packet_log_add(s_log, reading, ok, raw, len, now_ms());
        xSemaphoreGive(s_lock);
    }
}

/* ----------------------------------------------------------- start and stop */

const char *capture_start(void)
{
    static const amr_monitor_t monitor = { on_packet, on_burst, NULL };
    if (!s_lock) { /* only the web server's task gets here */
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_log) {
        s_log = heap_caps_malloc(sizeof(*s_log), MALLOC_CAP_SPIRAM);
    }
    if (!s_lock || !s_log) {
        return "Out of memory";
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    packet_log_clear(s_log);
    s_from_ms = now_ms();
    s_on = true;
    xSemaphoreGive(s_lock);
    airspy_monitor(&monitor);
    ESP_LOGI(TAG, "started");
    return NULL;
}

void capture_stop(void)
{
    if (s_on) {
        s_to_ms = now_ms();
        s_on = false;
        airspy_monitor(NULL);
        ESP_LOGI(TAG, "stopped");
    }
}

bool capture_is_on(void)
{
    return s_on;
}

/* ------------------------------------------------------------- for the page */

static uint32_t query_number(httpd_req_t *req, const char *key)
{
    char query[32], value[12];
    return httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
           httpd_query_key_value(query, key, value, sizeof(value)) == ESP_OK ? strtoul(value, NULL, 10) : 0;
}

static double tenths(float v)
{
    return round(v * 10) / 10;
}

static cJSON *packet_json(const log_packet_t *p)
{
    const reading_t *m = &p->msg;
    char raw[2 * LOG_RAW + 1] = "";
    for (int i = 0; i < p->raw_len; i++) {
        sprintf(raw + 2 * i, "%02x", p->raw[i]);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "t", p->t_ms);
    cJSON_AddStringToObject(o, "protocol", packet_name(m->packet));
    cJSON_AddBoolToObject(o, "ok", p->ok);
    app_config_add_id(o, "id", m->protocol, m->id, m->origin);
    if (m->protocol == PROTO_MBUS) {
        cJSON_AddStringToObject(o, "state", mbus_state(m->state));
    } else {
        cJSON_AddNumberToObject(o, "type", m->type);
    }
    if (m->readable) {
        cJSON_AddNumberToObject(o, "raw_reading", m->raw);
    }
    if (m->protocol == AMR_PROTO_SCM || m->protocol == AMR_PROTO_SCM_PLUS) {
        cJSON_AddNumberToObject(o, "tamper", m->tamper);
    } else if (m->protocol == AMR_PROTO_R900) {
        cJSON_AddNumberToObject(o, "leak", m->leak);
        cJSON_AddNumberToObject(o, "leak_now", m->leak_now);
        cJSON_AddNumberToObject(o, "backflow", m->backflow);
        cJSON_AddNumberToObject(o, "no_use", m->no_use);
    } else if (m->protocol == PROTO_ORION_ENDPOINT) {
        cJSON_AddNumberToObject(o, "leak_now", m->leak_now);
    }
    cJSON_AddNumberToObject(o, "snr_db", tenths(m->snr_db));
    cJSON_AddStringToObject(o, "raw", raw);
    return o;
}

esp_err_t capture_get(httpd_req_t *req)
{
    uint32_t after = query_number(req, "after");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "on", s_on);
    cJSON_AddNumberToObject(o, "now", now_ms());
    if (!s_log) {
        return web_send_json(req, o);
    }

    /* One entry at a time, so that the signal processing never waits for long. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    packet_log_settle(s_log, now_ms());
    cJSON_AddNumberToObject(o, "from", s_from_ms);
    cJSON_AddNumberToObject(o, "to", s_on ? now_ms() : s_to_ms);
    cJSON_AddNumberToObject(o, "read", s_log->packets - s_log->damaged);
    cJSON_AddNumberToObject(o, "damaged", s_log->damaged);
    cJSON_AddNumberToObject(o, "unknown", s_log->signals);
    cJSON_AddNumberToObject(o, "others", s_log->others);
    uint32_t last = s_log->packets;
    xSemaphoreGive(s_lock);

    cJSON *list = cJSON_AddArrayToObject(o, "signals");
    for (int i = 0; i < LOG_SIGNALS; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        log_signal_t s = s_log->signal[i];
        xSemaphoreGive(s_lock);
        if (s.n) {
            cJSON *j = cJSON_CreateObject();
            cJSON_AddNumberToObject(j, "n", s.n);
            cJSON_AddNumberToObject(j, "t", s.t_ms);
            cJSON_AddNumberToObject(j, "ms", tenths(s.length * 1000.0f / AMR_ENVELOPE_RATE));
            cJSON_AddNumberToObject(j, "snr_db", tenths(s.snr_db));
            cJSON_AddItemToArray(list, j);
        }
    }

    list = cJSON_AddArrayToObject(o, "packets");
    for (int i = 0; i < REPLY_PACKETS; i++) {
        log_packet_t p;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        const log_packet_t *next = packet_log_next(s_log, after);
        if (next) {
            p = *next;
        }
        xSemaphoreGive(s_lock);
        if (!next) {
            break;
        }
        after = p.n;
        cJSON_AddItemToArray(list, packet_json(&p));
    }
    cJSON_AddNumberToObject(o, "after", after); /* to ask for the next ones */
    cJSON_AddBoolToObject(o, "more", after < last);
    return web_send_json(req, o);
}

esp_err_t capture_get_signal(httpd_req_t *req)
{
    uint8_t *copy = heap_caps_malloc_prefer(AMR_BURST_MAX, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    size_t size = 0;
    if (copy && s_log) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        const log_signal_t *s = packet_log_signal(s_log, query_number(req, "n"));
        if (s) {
            size = s->bins;
            memcpy(copy, s->envelope, size);
        }
        xSemaphoreGive(s_lock);
    }
    if (!size) {
        free(copy);
        return web_fail(req, "This signal is no longer stored. Stronger ones took its place.");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)copy, size);
    free(copy);
    return err;
}

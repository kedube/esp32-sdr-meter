/* SPDX-License-Identifier: Apache-2.0 */
#include "tune.h"

#include <math.h>
#include <string.h>
#include "airspy.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "meters.h"
#include "tune_plan.h"

static const char *TAG = "tune";

#define LISTEN_S 120
#define SETTLE_S 3        /* until messages from before the change are through */
#define SILENT_S 120      /* without a signal from the radio: give up */
#define CLIP_PERCENT 0.5f /* as on the web page */

_Static_assert(TUNE_METERS == MAX_METERS, "one place for each meter");

typedef struct {
    tune_plan_t plan;
    app_config_t radio; /* what the radio is set to for now */
    const tune_try_t *now;
    int seconds;        /* listened to `now` so far */
    const char *result; /* for the page; NULL while running */
    tune_try_t before, after;
} tune_t;

static app_config_t *s_cfg;
static tune_t *s_tune;                /* stays after the end, for the result */
static SemaphoreHandle_t s_lock;      /* protects s_tune */
static SemaphoreHandle_t s_idle;      /* taken while the task runs */
static volatile bool s_stop;

static bool too_strong(const airspy_status_t *st)
{
    return st->decoder.clip_percent > CLIP_PERCENT;
}

/* Listens for LISTEN_S and adds what was heard to `t`. Returns NULL, or how it ended. */
static const char *listen(tune_try_t *t)
{
    s_tune->radio.freq_hz = t->freq_hz;
    s_tune->radio.gain = t->gain;
    airspy_retune(&s_tune->radio);

    uint32_t before[MAX_METERS] = { 0 }, after[MAX_METERS] = { 0 };
    airspy_status_t st;
    int silent = 0, loud = 0;
    for (int s = -SETTLE_S; s < LISTEN_S;) {
        if (s == 0) {
            meters_count(before);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (s_stop) {
            return "stopped";
        }
        airspy_get_status(&st);
        if (!st.streaming) {
            if (++silent > SILENT_S) {
                return "no radio";
            }
            continue; /* this second does not count */
        }
        silent = 0;
        s++;
        /* The first 10 to 20 seconds may still tell about the gain before. */
        loud += s > 20 && too_strong(&st);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_tune->seconds = s > 0 ? s : 0;
        xSemaphoreGive(s_lock);
    }
    int meters = meters_count(after);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < meters && i < s_tune->plan.meters; i++) {
        /* The count of a meter starts over if its place was needed for another one. */
        t->heard[i] += after[i] >= before[i] ? after[i] - before[i] : after[i];
    }
    t->seconds += LISTEN_S;
    t->too_strong = loud > LISTEN_S / 4;
    s_tune->seconds = 0;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "%.3f MHz, gain %u: %.1f messages a minute%s", t->freq_hz / 1e6, t->gain,
             tune_per_minute(&s_tune->plan, t), t->too_strong ? ", too strong" : "");
    return NULL;
}

/* Returns what to tell the page. */
static const char *keep(const tune_try_t *best)
{
    if (best == &s_tune->plan.tries[0]) {
        return "same";
    }
    app_config_edit_begin();
    app_config_lock();
    s_cfg->freq_hz = best->freq_hz;
    s_cfg->gain = best->gain;
    app_config_unlock();
    bool saved = app_config_save(s_cfg) == ESP_OK;
    app_config_edit_end();
    return saved ? "changed" : "not saved";
}

static void tune_task(void *arg)
{
    const char *result = NULL;
    tune_try_t *t;
    while (!result) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_tune->now = t = tune_plan_next(&s_tune->plan);
        xSemaphoreGive(s_lock);
        if (!t) {
            result = keep(tune_plan_best(&s_tune->plan));
            break;
        }
        result = listen(t);
    }
    airspy_retune(s_cfg);
    ESP_LOGI(TAG, "finished: %s", result);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tune->before = s_tune->plan.tries[0];
    s_tune->after = *tune_plan_best(&s_tune->plan);
    s_tune->now = NULL;
    s_tune->result = result;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_idle);
    vTaskDelete(NULL);
}

const char *tune_start(app_config_t *cfg)
{
    if (!s_lock) { /* only the web server's task gets here */
        s_lock = xSemaphoreCreateMutex();
        s_idle = xSemaphoreCreateBinary();
        s_tune = heap_caps_calloc_prefer(1, sizeof(*s_tune), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
        if (!s_lock || !s_idle || !s_tune) {
            return "Out of memory";
        }
        xSemaphoreGive(s_idle);
    }
    airspy_status_t st;
    airspy_get_status(&st);
    if (!st.streaming) {
        return "The radio is not receiving.";
    }
    if (!xSemaphoreTake(s_idle, 0)) {
        return "It is running already.";
    }
    s_cfg = cfg;
    s_stop = false;
    uint32_t count[MAX_METERS];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_tune, 0, sizeof(*s_tune));
    app_config_lock();
    s_tune->radio = *cfg;
    app_config_unlock();
    tune_plan_init(&s_tune->plan, s_tune->radio.freq_hz, s_tune->radio.gain, airspy_tuning_bandwidth(), meters_count(count),
                   s_tune->radio.region == REGION_EUROPE);
    xSemaphoreGive(s_lock);
    if (xTaskCreatePinnedToCore(tune_task, "tune", 5120, NULL, 4, NULL, 0) != pdPASS) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_tune->result = "stopped";
        xSemaphoreGive(s_lock);
        xSemaphoreGive(s_idle);
        return "Out of memory";
    }
    return NULL;
}

void tune_stop(void)
{
    if (s_idle) {
        s_stop = true;
        xSemaphoreTake(s_idle, portMAX_DELAY);
        xSemaphoreGive(s_idle);
    }
}

static cJSON *try_json(const tune_try_t *t)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "freq_hz", t->freq_hz);
    cJSON_AddNumberToObject(o, "gain", t->gain);
    cJSON_AddNumberToObject(o, "seconds", t->seconds);
    cJSON_AddNumberToObject(o, "per_minute", round(tune_per_minute(&s_tune->plan, t) * 10) / 10);
    cJSON_AddBoolToObject(o, "too_strong", t->too_strong);
    return o;
}

cJSON *tune_json(void)
{
    if (!s_tune || !s_lock) {
        return cJSON_CreateNull();
    }
    cJSON *o = cJSON_CreateObject();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const tune_plan_t *p = &s_tune->plan;
    if (s_tune->result) {
        cJSON_AddStringToObject(o, "result", s_tune->result);
        cJSON_AddItemToObject(o, "before", try_json(&s_tune->before));
        cJSON_AddItemToObject(o, "after", try_json(&s_tune->after));
    } else {
        int left = (tune_plan_left(p) + (s_tune->now != NULL)) * (LISTEN_S + SETTLE_S) - s_tune->seconds;
        cJSON_AddNumberToObject(o, "done_s", (p->done - (s_tune->now != NULL)) * (LISTEN_S + SETTLE_S) + s_tune->seconds);
        cJSON_AddNumberToObject(o, "left_s", left);
        if (s_tune->now) {
            cJSON_AddItemToObject(o, "now", try_json(s_tune->now));
        }
    }
    cJSON *tries = cJSON_AddArrayToObject(o, "tries");
    for (int i = 0; i < p->count; i++) {
        if (p->tries[i].seconds > 0) {
            cJSON_AddItemToArray(tries, try_json(&p->tries[i]));
        }
    }
    xSemaphoreGive(s_lock);
    return o;
}

/* SPDX-License-Identifier: Apache-2.0 */
#include "orion_rx.h"

#include <stdatomic.h>
#include <string.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "orion.h"

static const char *TAG = "orion";

/* 85 ms at the higher rate. Divisible by the 12 and 16 bytes of 8 samples.
 * From an RTL-SDR: 327 ms. */
#define RING_BYTES (3u * 512 * 1024)
#define QUEUE 4         /* the others would be overwritten before their turn anyway */

typedef struct {
    uint32_t generation;
    orion_piece_t piece;
} job_t;

static uint8_t *s_ring;
static _Atomic uint64_t s_bytes;       /* written since orion_rx_begin() */
static _Atomic uint32_t s_generation;  /* counts calls of that */
static uint32_t s_adc_rate;            /* I and Q: what read_samples() makes of them */
static amr_format_t s_format;
static QueueHandle_t s_jobs;
static orion_rx_cb_t s_cb;
static void *s_mem;
static _Atomic uint32_t s_count[2];

/* ------------------------------------------- in the signal-processing task */

void orion_rx_begin(uint32_t adc_rate, amr_format_t format)
{
    s_generation++; /* first, so that a job from before notices it */
    s_adc_rate = format == AMR_FORMAT_IQ8 ? ORION_IQ8_ADC_RATE : adc_rate;
    s_format = format;
    s_bytes = 0;
    s_count[0] = s_count[1] = 0; /* like the other decoders */
}

void orion_rx_samples(const void *data, size_t bytes)
{
    const uint32_t at = (uint32_t)(s_bytes % RING_BYTES);
    const size_t first = bytes < RING_BYTES - at ? bytes : RING_BYTES - at;
    memcpy(s_ring + at, data, first);
    memcpy(s_ring, (const uint8_t *)data + first, bytes - first);
    s_bytes += bytes;
}

void orion_rx_burst(const amr_burst_t *burst, void *ctx)
{
    job_t job = { .generation = s_generation };
    if (orion_find_piece(burst->start, burst->bins, burst->length, s_adc_rate / AMR_ENVELOPE_RATE, &job.piece)) {
        xQueueSend(s_jobs, &job, 0);
    }
}

/* -------------------------------------------------------- in the other task */

/* What has to be there for everything up to sample `n`. */
static uint64_t bytes_for(uint64_t n)
{
    return s_format == AMR_FORMAT_IQ8 ? 2 * (ORION_IQ8_PAIR(n) + 1) : (n / 8 + 1) * (s_format == AMR_FORMAT_PACKED12 ? 12 : 16);
}

static void read_iq8(uint64_t n, int16_t *out, uint32_t count)
{
    enum { MOST = 500 }; /* samples at once */
    uint8_t iq[2 * (ORION_IQ8_BEFORE + ORION_IQ8_PAIR(MOST) + 2)];
    for (uint32_t step; count; count -= step, n += step, out += step) {
        step = count < MOST ? count : MOST;
        const uint64_t pair = ORION_IQ8_PAIR(n);
        if (pair < ORION_IQ8_BEFORE) { /* right after the start */
            memset(out, 0, step * sizeof(*out));
            continue;
        }
        const size_t bytes = 2 * (size_t)(ORION_IQ8_BEFORE + ORION_IQ8_PAIR(n + step - 1) - pair + 1);
        const uint32_t place = (uint32_t)(2 * (pair - ORION_IQ8_BEFORE) % RING_BYTES);
        const size_t first = bytes < RING_BYTES - place ? bytes : RING_BYTES - place;
        memcpy(iq, s_ring + place, first);
        memcpy(iq + first, s_ring, bytes - first);
        orion_from_iq8(iq, n, out, step);
    }
}

/* Samples that were overwritten in the meantime make the checksum wrong, nothing worse. */
static void read_samples(void *ctx, uint32_t at, int16_t *out, uint32_t count)
{
    const job_t *job = ctx;
    const uint64_t n = job->piece.from + at;
    if (s_format == AMR_FORMAT_IQ8) {
        read_iq8(n, out, count);
        return;
    }
    const bool packed = s_format == AMR_FORMAT_PACKED12;
    const uint32_t group_bytes = packed ? 12 : 16;
    uint32_t place = (uint32_t)(n / 8 * group_bytes % RING_BYTES), k = n % 8;
    for (; count; place = place + group_bytes == RING_BYTES ? 0 : place + group_bytes, k = 0) {
        const uint32_t *w = (const uint32_t *)(s_ring + place);
        uint32_t s[8];
        if (packed) {
            const uint32_t a = w[0], b = w[1], c = w[2];
            s[0] = a >> 20;
            s[1] = a >> 8 & 0xFFF;
            s[2] = (a & 0xFF) << 4 | b >> 28;
            s[3] = b >> 16 & 0xFFF;
            s[4] = b >> 4 & 0xFFF;
            s[5] = (b & 0xF) << 8 | c >> 24;
            s[6] = c >> 12 & 0xFFF;
            s[7] = c & 0xFFF;
        } else {
            for (int i = 0; i < 4; i++) {
                s[2 * i] = w[i] & 0xFFF;
                s[2 * i + 1] = w[i] >> 16 & 0xFFF;
            }
        }
        for (; k < 8 && count; k++, count--) {
            *out++ = (int16_t)((int32_t)s[k] - 2048);
        }
    }
}

static void orion_task(void *arg)
{
    while (true) {
        job_t job;
        orion_message_t m;
        xQueueReceive(s_jobs, &job, portMAX_DELAY);
        const uint32_t rate = s_adc_rate;
        /* The end of the burst may still be on its way. */
        const uint64_t end = bytes_for(job.piece.from + job.piece.count);
        for (int i = 0; i < 10 && job.generation == s_generation && s_bytes < end; i++) {
            vTaskDelay(1);
        }
        if (job.generation != s_generation || s_bytes < end || s_bytes - end > RING_BYTES / 2) {
            continue;
        }
        if (orion_decode(s_mem, rate, read_samples, &job, job.piece.quiet, job.piece.count, &m)) {
            reading_t r;
            reading_from_orion(&m, &r);
            s_count[m.endpoint]++;
            s_cb(&r, m.raw, m.raw_len);
        }
    }
}

void orion_rx_count(uint32_t out[2])
{
    out[0] = s_count[0];
    out[1] = s_count[1];
}

esp_err_t orion_rx_start(orion_rx_cb_t cb)
{
    s_cb = cb;
    orion_iq8_init();
    s_ring = heap_caps_aligned_alloc(64, RING_BYTES, MALLOC_CAP_SPIRAM);
    s_mem = heap_caps_malloc_prefer(orion_size(), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    s_jobs = xQueueCreate(QUEUE, sizeof(job_t));
    ESP_RETURN_ON_FALSE(s_ring && s_mem && s_jobs, ESP_ERR_NO_MEM, TAG, "out of memory");
    /* Below everything else, so that the network and the page never wait for it. */
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(orion_task, "orion", 4096, NULL, 2, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "out of memory");
    return ESP_OK;
}

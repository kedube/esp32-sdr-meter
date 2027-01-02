/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The radio on the board's USB 2.0 High-Speed Type-A port: an Airspy Mini / R2, or an
 * RTL-SDR, whose chips rtlsdr.c takes care of. Which one is known once it is plugged in.
 *
 * USB buffers are handed straight to the decoder and then queued again, so
 * samples are never copied. Everything here runs on core 1; networking has
 * core 0 to itself.
 *
 * Vendor request numbers and the gain table follow libairspy (BSD-3-Clause,
 * see THIRD_PARTY_NOTICES.md).
 */
#include "airspy.h"

#include <math.h>
#include <string.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "orion_rx.h"
#include "quiet.h"
#include "rtlsdr.h"
#include "usb/usb_host.h"

static const char *TAG = "radio";

#define EP_IN 0x81 /* the same for both */
#define GPIO_BIAS_TEE ((1 << 5) | 13) /* port 1, pin 13 */

enum {
    REQ_RECEIVER_MODE = 1,
    REQ_VERSION_STRING = 10,
    REQ_SET_SAMPLERATE = 12,
    REQ_SET_FREQ = 13,
    REQ_SET_LNA_GAIN = 14,
    REQ_SET_MIXER_GAIN = 15,
    REQ_SET_VGA_GAIN = 16,
    REQ_SET_LNA_AGC = 17,
    REQ_SET_MIXER_AGC = 18,
    REQ_GPIO_WRITE = 21,
    REQ_GET_SAMPLERATES = 25,
    REQ_SET_PACKING = 26,
};

/* "Linearity" presets: raise gain where it causes the least intermodulation. */
static const uint8_t GAINS[22][3] = { /* LNA, mixer, VGA */
    { 0, 0, 4 },  { 0, 0, 5 },  { 0, 1, 6 },  { 0, 1, 7 },   { 0, 1, 8 },   { 0, 1, 9 },
    { 0, 2, 10 }, { 1, 2, 10 }, { 3, 0, 10 }, { 5, 0, 10 },  { 6, 1, 10 },  { 8, 0, 10 },
    { 9, 0, 10 }, { 8, 5, 10 }, { 9, 6, 10 }, { 9, 6, 11 },  { 10, 7, 11 }, { 12, 8, 11 },
    { 13, 9, 11 }, { 14, 11, 11 }, { 14, 12, 12 }, { 14, 12, 13 },
};

/* A multiple of the 512-byte USB packet, of the 12-byte packed sample group
 * and of the Airspy's own 6144-byte blocks. 6 buffers hold about 6 ms at
 * 6 MHz, or 23 ms from an RTL-SDR. Ethernet, Wi-Fi and the USB stack need the rest of the DMA RAM. */
#define XFER_BYTES 18432
#define XFER_MAX 6
#define XFER_MIN 4
#define DMA_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)
#define DMA_RAM_RESERVE (120 * 1024)
_Static_assert(XFER_BYTES % AMR_IQ8_GROUP == 0 && XFER_BYTES % WMBUS_RADIO_IQ8_GROUP == 0, "whole groups of I and Q");
#define CTRL_DATA_MAX 128
#define STATS_PERIOD_US 10000000
#define REDETECT_MS 10000
#define REBOOT_MS 3000
#define STOP_TIMEOUT_MS 3000

typedef enum { EV_NEW_DEVICE, EV_DEVICE_GONE, EV_REBOOTING } event_type_t;
typedef struct {
    event_type_t type;
    uint8_t address;
} event_t;

static app_config_t s_cfg;
static usb_host_client_handle_t s_client;
static usb_device_handle_t s_dev;
static QueueHandle_t s_events;     /* event_t */
static QueueHandle_t s_done;       /* usb_transfer_t * */
static SemaphoreHandle_t s_ctrl_done;
static usb_transfer_t *s_ctrl;
static usb_transfer_t *s_xfer[XFER_MAX];
static int s_xfer_count;
static int s_in_flight;
static volatile bool s_gone;       /* unplugged, or port switched off */
static bool s_port_off;
static bool s_is_rtlsdr;           /* what is plugged in, or was last */
static uint32_t s_rate;            /* what it should send: ADC samples a second, or pairs of I and Q */

static TaskHandle_t s_sdr_task;
static volatile bool s_stop;       /* the board is about to restart */
static volatile bool s_retune;     /* the settings changed */
static SemaphoreHandle_t s_stopped;

static void *s_decoder_mem;
static amr_decoder_t *s_decoder;      /* one of these two, depending on the region */
static wmbus_radio_t *s_mbus;
static amr_message_cb_t s_on_message;
static wmbus_frame_cb_t s_on_frame;
static const amr_monitor_t *volatile s_monitor; /* what is wanted */
static const amr_monitor_t *s_monitoring;       /* what the decoder has */

static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static airspy_status_t s_status = { .state = "Waiting for a radio", .device = "" };
static int64_t s_received_at;     /* uptime; protected by the same lock */
static quiet_t s_quiet;           /* kept while the radio restarts */

static void set_state(const char *state, bool streaming)
{
    taskENTER_CRITICAL(&s_status_lock);
    s_status.state = state;
    s_status.streaming = streaming;
    if (!streaming) {
        s_status.rate_msps = s_status.rate_percent = s_status.dsp_load = 0;
    }
    taskEXIT_CRITICAL(&s_status_lock);
    ESP_LOGI(TAG, "%s", state);
}

/* For set_state(). `text` has to be a literal. */
#define NAMED(text) (s_is_rtlsdr ? "RTL-SDR " text : "Airspy " text)

static void set_device(const char *details, uint32_t bandwidth)
{
    ESP_LOGI(TAG, "%s", details);
    taskENTER_CRITICAL(&s_status_lock);
    s_status.device = s_is_rtlsdr ? "RTL-SDR" : "Airspy";
    s_status.bandwidth = bandwidth;
    strlcpy(s_status.firmware, details, sizeof(s_status.firmware));
    taskEXIT_CRITICAL(&s_status_lock);
}

int airspy_packet_types(uint8_t out[PACKET_TYPES])
{
    return packet_types(s_cfg.region, s_cfg.orion, out);
}

void airspy_get_status(airspy_status_t *out)
{
    taskENTER_CRITICAL(&s_status_lock);
    *out = s_status;
    out->idle_s = (esp_timer_get_time() - s_received_at) / 1000000;
    taskEXIT_CRITICAL(&s_status_lock);
}

uint32_t airspy_tuning_bandwidth(void)
{
    /* Tries for 3 MHz are 1.5 MHz apart. That also suits an RTL-SDR, which hears 2.4 MHz. */
    taskENTER_CRITICAL(&s_status_lock);
    const uint32_t bandwidth = s_status.bandwidth;
    taskEXIT_CRITICAL(&s_status_lock);
    return bandwidth > 3000000 ? bandwidth : 3000000;
}

/* --------------------------------------------------------------- callbacks */

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    event_t ev;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        ev = (event_t) { EV_NEW_DEVICE, msg->new_dev.address };
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        s_gone = true;
        ev = (event_t) { EV_DEVICE_GONE, 0 };
    } else {
        return;
    }
    xQueueSend(s_events, &ev, 0);
}

static void on_reboot(void)
{
    const event_t ev = { EV_REBOOTING, 0 };
    xQueueSend(s_events, &ev, 0);
}

static void ctrl_cb(usb_transfer_t *t)
{
    xSemaphoreGive(s_ctrl_done);
}

static void bulk_cb(usb_transfer_t *t)
{
    xQueueSend(s_done, &t, 0); /* the queue has room for every transfer */
}

static void usb_lib_task(void *arg)
{
    /* Installed from this task because the interrupt stays on the calling core. */
    const usb_host_config_t host = { .intr_flags = ESP_INTR_FLAG_LOWMED };
    ESP_ERROR_CHECK(usb_host_install(&host));
    xTaskNotifyGive((TaskHandle_t)arg);

    while (true) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void usb_client_task(void *arg)
{
    while (true) {
        usb_host_client_handle_events(s_client, portMAX_DELAY);
    }
}

/* Switch the port off, which makes the USB stack return all transfers and
 * forget the device. After an unplug the stack recovers the port by itself and
 * must be left alone. */
static void drop_port(void)
{
    if (!s_gone && !s_port_off) {
        s_port_off = true;
        usb_host_lib_set_root_port_power(false);
    }
}

/* ---------------------------------------------------------- control requests */

/* Returns the number of data bytes transferred, or -1. */
static int control(bool in, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   void *data, uint16_t len)
{
    if (s_gone || len > CTRL_DATA_MAX) {
        return -1;
    }
    usb_setup_packet_t *setup = (usb_setup_packet_t *)s_ctrl->data_buffer;
    setup->bmRequestType = (in ? 0x80 : 0) | type;
    setup->bRequest = request;
    setup->wValue = value;
    setup->wIndex = index;
    setup->wLength = len;
    if (!in && len) {
        memcpy(s_ctrl->data_buffer + sizeof(*setup), data, len);
    }
    s_ctrl->num_bytes = sizeof(*setup) + len;
    s_ctrl->device_handle = s_dev;
    s_ctrl->bEndpointAddress = 0;
    s_ctrl->callback = ctrl_cb;
    s_ctrl->timeout_ms = 1000;
    if (usb_host_transfer_submit_control(s_client, s_ctrl) != ESP_OK) {
        return -1;
    }
    if (!xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(1500))) {
        /* The transfer still belongs to the USB stack until the port is dropped. */
        ESP_LOGE(TAG, "request %u timed out", request);
        drop_port();
        if (!xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(5000))) {
            esp_restart();
        }
        return -1;
    }
    if (s_ctrl->status != USB_TRANSFER_STATUS_COMPLETED) {
        return -1;
    }
    int got = s_ctrl->actual_num_bytes - (int)sizeof(*setup);
    if (in && got > 0) {
        memcpy(data, s_ctrl->data_buffer + sizeof(*setup), got < len ? got : len);
    }
    return got;
}

static int vendor_in(uint8_t request, uint16_t index, void *data, uint16_t len)
{
    return control(true, 0x40, request, 0, index, data, len);
}

static bool vendor_out(uint8_t request, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    return control(false, 0x40, request, value, index, data, len) >= 0;
}

/* Several settings are sent as IN requests that return one status byte. */
static bool vendor_set(uint8_t request, uint16_t value)
{
    uint8_t reply;
    return vendor_in(request, value, &reply, 1) == 1;
}

int rtlsdr_control(bool in, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    return control(in, 0x40, 0, value, index, data, len);
}

void rtlsdr_wait(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

/* ------------------------------------------------------------ device set-up */

static esp_err_t open_device(uint8_t address)
{
    ESP_RETURN_ON_ERROR(usb_host_device_open(s_client, address, &s_dev), TAG, "open failed");
    s_gone = false;

    const usb_device_desc_t *desc;
    usb_device_info_t info;
    ESP_RETURN_ON_ERROR(usb_host_get_device_descriptor(s_dev, &desc), TAG, "no descriptor");
    ESP_RETURN_ON_ERROR(usb_host_device_info(s_dev, &info), TAG, "no device info");
    s_is_rtlsdr = rtlsdr_known(desc->idVendor, desc->idProduct);
    if (!s_is_rtlsdr && (desc->idVendor != AIRSPY_VID || desc->idProduct != AIRSPY_PID)) {
        ESP_LOGE(TAG, "unknown USB device %04x:%04x", desc->idVendor, desc->idProduct);
        set_state("The connected USB device is neither an Airspy nor an RTL-SDR", false);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (info.speed != USB_SPEED_HIGH) {
        set_state(NAMED("did not connect at USB high speed; try without cable or adapter"), false);
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

/* Works while receiving, too. */
static bool tune(void)
{
    s_retune = false;
    uint32_t freq = s_cfg.freq_hz;
    unsigned gain = s_cfg.gain < 22 ? s_cfg.gain : 21;
    if (s_is_rtlsdr) {
        ESP_LOGI(TAG, "%.3f MHz, gain %u", freq / 1e6, gain);
        const bool ok = rtlsdr_tune(freq, gain, s_cfg.bias_tee);
        if (ok && !rtlsdr_locked()) {
            ESP_LOGW(TAG, "the tuner does not settle on this frequency");
        }
        return ok;
    }
    const uint8_t *g = GAINS[gain];
    ESP_LOGI(TAG, "%.3f MHz, gain %u (LNA %u, mixer %u, VGA %u)", freq / 1e6, gain, g[0], g[1], g[2]);
    return vendor_out(REQ_SET_FREQ, 0, 0, &freq, 4) &&
           vendor_set(REQ_SET_LNA_AGC, 0) && vendor_set(REQ_SET_MIXER_AGC, 0) &&
           vendor_set(REQ_SET_LNA_GAIN, g[0]) && vendor_set(REQ_SET_MIXER_GAIN, g[1]) &&
           vendor_set(REQ_SET_VGA_GAIN, g[2]) &&
           vendor_out(REQ_GPIO_WRITE, s_cfg.bias_tee, GPIO_BIAS_TEE, NULL, 0);
}

void airspy_retune(const app_config_t *cfg)
{
    if (cfg->freq_hz != s_cfg.freq_hz || cfg->gain != s_cfg.gain || cfg->bias_tee != s_cfg.bias_tee) {
        s_cfg.freq_hz = cfg->freq_hz;
        s_cfg.gain = cfg->gain;
        s_cfg.bias_tee = cfg->bias_tee;
        s_retune = true;
    }
}

void airspy_monitor(const amr_monitor_t *monitor)
{
    s_monitor = monitor;
}

/* All decoders start over with what was just plugged in. */
static esp_err_t start_decoder(uint32_t rate, amr_format_t format)
{
    s_rate = rate;
    if (s_cfg.region == REGION_EUROPE) {
        s_mbus = format == AMR_FORMAT_IQ8 ? wmbus_radio_init_iq8(s_decoder_mem, s_on_frame, NULL)
                 : wmbus_radio_init(s_decoder_mem, rate, format == AMR_FORMAT_PACKED12, s_on_frame, NULL);
        return s_mbus ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    s_decoder = amr_decoder_init(s_decoder_mem, rate, format, s_on_message, NULL);
    ESP_RETURN_ON_FALSE(s_decoder, ESP_ERR_INVALID_ARG, TAG, "decoder");
    s_monitoring = NULL;
    if (s_cfg.orion) {
        orion_rx_begin(rate, format);
        amr_decoder_watch(s_decoder, orion_rx_burst, NULL);
    }
    return ESP_OK;
}

static void copy_text(const usb_str_desc_t *from, char *out, size_t size)
{
    const int count = from && from->bLength > 2 ? (from->bLength - 2) / 2 : 0;
    size_t n = 0;
    for (; (int)n < count && n < size - 1; n++) {
        const uint16_t c = from->wData[n];
        out[n] = c >= ' ' && c < 127 ? (char)c : '?';
    }
    out[n] = 0;
}

static esp_err_t configure_rtlsdr(void)
{
    _Static_assert(RTLSDR_RATE == AMR_IQ8_RATE && RTLSDR_RATE == WMBUS_RADIO_IQ8_RATE, "what the decoders take");
    usb_device_info_t info;
    char maker[24], model[24], details[64];
    const char *tuner;
    ESP_RETURN_ON_ERROR(usb_host_device_info(s_dev, &info), TAG, "no device info");
    copy_text(info.str_desc_manufacturer, maker, sizeof(maker));
    copy_text(info.str_desc_product, model, sizeof(model));
    if (!rtlsdr_init(maker, model, &tuner)) {
        set_state("RTL-SDR did not accept its settings", false);
        return ESP_FAIL;
    }
    snprintf(details, sizeof(details), "%s %s, %s", maker, model, tuner ? tuner : "unknown tuner");
    set_device(details, RTLSDR_RATE);
    if (!tuner) { /* not ESP_ERR_NOT_SUPPORTED, because it may only have failed to answer */
        set_state("RTL-SDR with a tuner that is not supported", false);
        return ESP_FAIL;
    }
    if (!tune()) {
        set_state("RTL-SDR did not accept its settings", false);
        return ESP_FAIL;
    }
    return start_decoder(RTLSDR_RATE, AMR_FORMAT_IQ8);
}

static esp_err_t configure_airspy(void)
{
    char version[64] = "";
    vendor_in(REQ_VERSION_STRING, 0, version, sizeof(version) - 1);
    set_device(version, s_cfg.iq_rate);

    /* The device lists its sample rates; they are selected by position. */
    uint32_t rates[16] = { 0 }, count = 0;
    int index = -1;
    if (vendor_in(REQ_GET_SAMPLERATES, 0, &count, 4) == 4 && count >= 1 && count <= 16 &&
            vendor_in(REQ_GET_SAMPLERATES, count, rates, count * 4) == (int)count * 4) {
        for (uint32_t i = 0; i < count; i++) {
            ESP_LOGI(TAG, "supported bandwidth: %.1f MHz", rates[i] / 1e6);
            if (rates[i] == s_cfg.iq_rate) {
                index = (int)i;
            }
        }
    }
    if (index < 0) {
        set_state("This Airspy does not offer the selected bandwidth", false);
        return ESP_ERR_NOT_SUPPORTED;
    }

    bool ok = vendor_out(REQ_RECEIVER_MODE, 0, 0, NULL, 0);
    /* Firmware without 12-bit packing refuses this request. */
    bool packed = ok && vendor_set(REQ_SET_PACKING, 1);
    ok = ok && vendor_set(REQ_SET_SAMPLERATE, index) && tune();
    if (!ok) {
        set_state("Airspy did not accept its settings", false);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "%.0f MHz wide, %s samples", s_cfg.iq_rate / 1e6, packed ? "packed" : "16-bit");

    return start_decoder(s_cfg.iq_rate * 2, packed ? AMR_FORMAT_PACKED12 : AMR_FORMAT_U16);
}

static void decode(const void *data, size_t bytes)
{
    if (s_mbus) {
        wmbus_radio_process(s_mbus, data, bytes);
        return;
    }
    const amr_monitor_t *monitor = s_monitor;
    if (monitor != s_monitoring) {
        amr_decoder_monitor(s_decoder, monitor);
        s_monitoring = monitor;
    }
    if (s_cfg.orion) {
        orion_rx_samples(data, bytes);
    }
    amr_decoder_process(s_decoder, data, bytes);
}

/* Returns the number of samples so far. */
static uint64_t get_stats(radio_stats_t *out)
{
    *out = (radio_stats_t) { 0 };
    if (s_mbus) {
        wmbus_radio_stats_t st;
        wmbus_radio_get_stats(s_mbus, &st);
        out->candidates = st.candidates;
        out->messages[PACKET_T1] = st.frames_t;
        out->messages[PACKET_C1] = st.frames_c;
        out->level_dbfs = st.level_dbfs;
        out->clip_percent = st.clip_percent;
        return st.samples;
    }
    amr_stats_t st;
    uint32_t orion[2];
    amr_decoder_get_stats(s_decoder, &st);
    orion_rx_count(orion);
    out->candidates = st.candidates;
    memcpy(out->messages, st.messages, sizeof(st.messages));
    out->messages[PACKET_ORION] = orion[0];
    out->messages[PACKET_ORION_ENDPOINT] = orion[1];
    out->level_dbfs = st.level_dbfs;
    out->clip_percent = st.clip_percent;
    return st.samples;
}

static void log_stats(const radio_stats_t *stats, float msps, float load)
{
    uint8_t types[PACKET_TYPES];
    char text[96] = "";
    const int count = airspy_packet_types(types);
    for (int i = 0, n = 0; i < count && n < (int)sizeof(text); i++) {
        n += snprintf(text + n, sizeof(text) - n, "%s%s %lu", i ? ", " : "", packet_name(types[i]), stats->messages[types[i]]);
    }
    ESP_LOGI(TAG, "%.2f MS/s, level %.1f dBFS, clipping %.2f%%, DSP %.0f%%, messages: %s", msps, stats->level_dbfs,
             stats->clip_percent, load, text);
}

static bool submit(usb_transfer_t *t)
{
    t->device_handle = s_dev;
    t->bEndpointAddress = EP_IN;
    t->callback = bulk_cb;
    t->num_bytes = XFER_BYTES;
    if (usb_host_transfer_submit(t) != ESP_OK) {
        return false;
    }
    s_in_flight++;
    return true;
}

/* USB needs DMA-capable internal RAM to detect a device again. */
static void log_memory(void)
{
    ESP_LOGI(TAG, "DMA RAM: %u KB free, largest block %u KB",
             (unsigned)(heap_caps_get_free_size(DMA_CAPS) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(DMA_CAPS) / 1024));
}

/* --------------------------------------------------------------- streaming */

static bool start_receiving(void)
{
    if (s_is_rtlsdr) {
        return rtlsdr_start();
    }
    /* Resets the Airspy's data toggle. The host side is fresh: the device is
     * enumerated anew before every start. */
    control(false, 0x02, 0x01 /* CLEAR_FEATURE */, 0 /* ENDPOINT_HALT */, EP_IN, NULL, 0);

    /* The Airspy's data endpoint only answers while the receiver is on. Reads
     * queued earlier fail and halt the endpoint. */
    return vendor_out(REQ_RECEIVER_MODE, 1, 0, NULL, 0);
}

static void stream(void)
{
    if (!start_receiving()) {
        set_state(NAMED("did not start receiving"), false);
        return;
    }
    for (int i = 0; i < s_xfer_count; i++) {
        if (!submit(s_xfer[i])) {
            set_state("Could not start USB transfers", false);
            return;
        }
    }
    set_state("Receiving", true);

    int64_t period_start = esp_timer_get_time();
    int64_t busy = 0;
    uint64_t samples_before = 0;
    uint32_t packets_before = 0;
    bool first_period = true;

    while (!s_gone && !s_stop) {
        usb_transfer_t *t;
        if (!xQueueReceive(s_done, &t, pdMS_TO_TICKS(1000))) {
            set_state(NAMED("stopped sending; restarting"), false);
            return;
        }
        s_in_flight--;
        if (t->status != USB_TRANSFER_STATUS_COMPLETED) {
            if (!s_gone) {
                ESP_LOGE(TAG, "USB transfer status %d", t->status);
                set_state("USB error; restarting", false);
            }
            return;
        }
        int64_t t0 = esp_timer_get_time();
        decode(t->data_buffer, t->actual_num_bytes);
        int64_t now = esp_timer_get_time();
        busy += now - t0;
        if (!submit(t)) {
            return;
        }
        if (s_retune) {
            s_quiet = (quiet_t) { 0 }; /* other meters may be heard now */
            if (!tune()) {
                set_state(NAMED("did not accept its settings"), false);
                return;
            }
        }

        if (now - period_start >= STATS_PERIOD_US) {
            radio_stats_t stats;
            const uint64_t samples = get_stats(&stats);
            float seconds = (now - period_start) / 1e6f;
            float rate = (samples - samples_before) / seconds;
            uint32_t packets = 0;
            for (int i = 0; i < PACKET_TYPES; i++) {
                packets += stats.messages[i];
            }
            bool restart = quiet_listened(&s_quiet, lroundf(seconds), packets - packets_before);
            packets_before = packets;
            taskENTER_CRITICAL(&s_status_lock);
            s_received_at = now;
            s_status.silent = quiet_too_long(&s_quiet);
            s_status.decoder = stats;
            s_status.rate_msps = rate / 1e6f;
            s_status.rate_percent = 100.0f * rate / s_rate;
            s_status.dsp_load = busy / seconds / 1e4f;
            taskEXIT_CRITICAL(&s_status_lock);
            if (!first_period && rate < 0.98f * s_rate) {
                ESP_LOGW(TAG, "losing samples: %.1f%% received", 100.0f * rate / s_rate);
            }
            log_stats(&stats, rate / 1e6f, busy / seconds / 1e4f);
            log_memory();
            samples_before = samples;
            period_start = now;
            busy = 0;
            first_period = false;
            if (restart) {
                ESP_LOGW(TAG, "no meter heard for %lu s", s_quiet.silent_s);
                set_state("No meters heard any more; restarting", false);
                return;
            }
        }
    }
}

static void close_device(bool claimed)
{
    if (claimed) {
        if (!s_gone) {
            s_is_rtlsdr ? rtlsdr_stop() : (void)vendor_out(REQ_RECEIVER_MODE, 0, 0, NULL, 0);
        }
        usb_host_endpoint_halt(s_dev, EP_IN);
        usb_host_endpoint_flush(s_dev, EP_IN);
        while (s_in_flight > 0) {
            usb_transfer_t *t;
            if (!xQueueReceive(s_done, &t, pdMS_TO_TICKS(3000))) {
                /* The USB stack lost track of a buffer: only a reboot helps. */
                ESP_LOGE(TAG, "%d transfers never returned", s_in_flight);
                esp_restart();
            }
            s_in_flight--;
        }
        usb_host_endpoint_clear(s_dev, EP_IN);
        usb_host_interface_release(s_client, s_dev, 0);
    }
    usb_host_device_close(s_client, s_dev);
    s_dev = NULL;
}

/* Reset whatever is plugged in and have it detected again. */
static void cycle_port(void)
{
    s_port_off = true;
    usb_host_lib_set_root_port_power(false);
    vTaskDelay(pdMS_TO_TICKS(2000));
    xQueueReset(s_events);
    s_port_off = false;
    usb_host_lib_set_root_port_power(true);
}

/* No usable device for a while. The USB stack does not retry by itself when
 * detecting a device fails. */
static void redetect(void)
{
    usb_host_lib_info_t info = { 0 };
    usb_host_lib_info(&info);
    /* Resetting the bus does not revive an Airspy that has locked up, and the
     * board cannot switch off the power of its USB-A port. */
    const char *state = info.num_devices ? "The radio is not responding; unplug it and plug it in again"
                                         : "Waiting for a radio";
    if (strcmp(s_status.state, state)) {
        set_state(state, false);
    }
    cycle_port();
}

/* Also runs before every restart: an Airspy that is still sending when the
 * board restarts may lock up. */
void airspy_stop(void)
{
    if (!s_stop && xTaskGetCurrentTaskHandle() != s_sdr_task) {
        s_stop = true;
        xSemaphoreTake(s_stopped, pdMS_TO_TICKS(STOP_TIMEOUT_MS));
    }
}

static void sdr_task(void *arg)
{
    bool rejected = false;  /* what is plugged in is not a usable radio */
    bool rebooting = false; /* the Airspy should be back in a moment */
    while (true) {
        event_t ev;
        bool received = xQueueReceive(s_events, &ev, pdMS_TO_TICKS(rebooting ? REBOOT_MS : REDETECT_MS));
        if (s_stop) {
            break;
        }
        if (!received) {
            if (rebooting) {
                cycle_port();
            } else if (!rejected) {
                redetect();
            }
            rebooting = false;
            continue;
        }
        if (ev.type == EV_REBOOTING) {
            ESP_LOGI(TAG, "rebooting the Airspy");
            rebooting = true;
        }
        if (ev.type != EV_NEW_DEVICE) {
            continue;
        }
        rejected = rebooting = false;
        s_dev = NULL;
        esp_err_t err = open_device(ev.address);
        bool claimed = false;
        if (err == ESP_OK) {
            claimed = usb_host_interface_claim(s_client, s_dev, 0, 0) == ESP_OK;
            if (!claimed) {
                set_state("Could not open the radio's USB interface; retrying", false);
                err = ESP_FAIL;
            }
        }
        if (err == ESP_OK) {
            err = s_is_rtlsdr ? configure_rtlsdr() : configure_airspy();
        }
        if (err == ESP_OK) {
            stream();
        }
        if (s_dev) {
            close_device(claimed);
        }
        if (s_stop) {
            break;
        }
        if (err == ESP_ERR_NOT_SUPPORTED && !s_gone) {
            rejected = true; /* Retrying cannot help; wait for another device. */
            continue;
        }

        if (s_gone) {
            set_state("Waiting for a radio", false);
        }
        taskENTER_CRITICAL(&s_status_lock);
        s_status.restarts++;
        taskEXIT_CRITICAL(&s_status_lock);

        log_memory();
        if (!s_gone || s_port_off) {
            cycle_port(); /* still plugged in */
        }
    }
    set_state("Stopped", false);
    xSemaphoreGive(s_stopped);
    vTaskSuspend(NULL);
}

/* ------------------------------------------------------------------- start */

esp_err_t airspy_start(const app_config_t *cfg, amr_message_cb_t on_message, wmbus_frame_cb_t on_frame)
{
    s_cfg = *cfg;
    s_cfg.orion = cfg->orion && cfg->region == REGION_AMERICA;
    s_on_message = on_message;
    s_on_frame = on_frame;
    s_events = xQueueCreate(8, sizeof(event_t));
    s_done = xQueueCreate(XFER_MAX, sizeof(usb_transfer_t *));
    s_ctrl_done = xSemaphoreCreateBinary();
    s_stopped = xSemaphoreCreateBinary();
    s_decoder_mem = heap_caps_malloc(cfg->region == REGION_EUROPE ? wmbus_radio_size() : amr_decoder_size(),
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_events && s_done && s_ctrl_done && s_stopped && s_decoder_mem, ESP_ERR_NO_MEM, TAG,
                        "out of memory");
    ESP_RETURN_ON_ERROR(usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + CTRL_DATA_MAX, 0, &s_ctrl),
                        TAG, "control buffer");

    ESP_RETURN_ON_ERROR(airspy_attach_init(on_reboot), TAG, "attach buffer");

    /* Allocated once and kept, so reconnecting can never fail for lack of memory. */
    while (s_xfer_count < XFER_MAX &&
            (s_xfer_count < XFER_MIN ||
             heap_caps_get_free_size(DMA_CAPS) > DMA_RAM_RESERVE + XFER_BYTES) &&
            usb_host_transfer_alloc(XFER_BYTES, 0, &s_xfer[s_xfer_count]) == ESP_OK) {
        s_xfer_count++;
    }
    ESP_LOGI(TAG, "%d USB buffers, %u KB DMA RAM left", s_xfer_count,
             (unsigned)(heap_caps_get_free_size(DMA_CAPS) / 1024));
    ESP_RETURN_ON_FALSE(s_xfer_count >= XFER_MIN, ESP_ERR_NO_MEM, TAG, "not enough USB buffers");

    BaseType_t ok = xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096,
                                            xTaskGetCurrentTaskHandle(), 17, NULL, 1);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "out of memory");
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    const usb_host_client_config_t client = {
        .max_num_event_msg = 8,
        .async = { .client_event_callback = client_event_cb },
    };
    ESP_RETURN_ON_ERROR(usb_host_client_register(&client, &s_client), TAG, "USB client");

    ok = xTaskCreatePinnedToCore(usb_client_task, "usb_client", 4096, NULL, 18, NULL, 1);
    ok &= xTaskCreatePinnedToCore(sdr_task, "sdr", 6144, NULL, 15, &s_sdr_task, 1);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "out of memory");
    return esp_register_shutdown_handler(airspy_stop);
}

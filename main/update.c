/* SPDX-License-Identifier: Apache-2.0
 *
 * Updates over the network. The new version goes into the slot that is not in
 * use, so an interrupted or broken update leaves the running one alone. */
#include "update.h"

#include <stdlib.h>
#include <string.h>
#include "airspy.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "web.h"

static const char *TAG = "update";

#define CHUNK 4096
#define MIN_IMAGE (256 * 1024)
#define MAX_TIMEOUTS 6 /* of 5 s each */

/* Reads exactly `len` bytes. */
static bool receive(httpd_req_t *req, char *buf, size_t len)
{
    int timeouts = 0;
    while (len) {
        int n = httpd_req_recv(req, buf, len);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < MAX_TIMEOUTS) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        timeouts = 0;
        buf += n;
        len -= n;
    }
    return true;
}

static const char *check(const char *start, esp_app_desc_t *desc)
{
    esp_image_header_t image;
    memcpy(&image, start, sizeof(image));
    memcpy(desc, start + sizeof(image) + sizeof(esp_image_segment_header_t), sizeof(*desc));
    if (image.magic != ESP_IMAGE_HEADER_MAGIC || desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return "This is not an update file. Choose esp32-sdr-meter-app.bin.";
    }
    if (image.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
            strncmp(desc->project_name, esp_app_get_description()->project_name, sizeof(desc->project_name))) {
        return "This file is for another device.";
    }
    return NULL;
}

/* The receiver is off by now. */
static const char *install(httpd_req_t *req, const esp_partition_t *slot, char *buf, size_t have)
{
    esp_ota_handle_t ota;
    if (esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
        return "The update could not be started.";
    }
    for (size_t left = req->content_len;;) {
        if (esp_ota_write(ota, buf, have) != ESP_OK) {
            esp_ota_abort(ota);
            return "The update could not be written.";
        }
        left -= have;
        if (!left) {
            break;
        }
        have = left < CHUNK ? left : CHUNK;
        if (!receive(req, buf, have)) {
            esp_ota_abort(ota);
            return "The connection was lost during the update.";
        }
    }
    if (esp_ota_end(ota) != ESP_OK) {
        return "The file is damaged. Download it again.";
    }
    return esp_ota_set_boot_partition(slot) == ESP_OK ? NULL : "The update could not be activated.";
}

esp_err_t update_post(httpd_req_t *req)
{
    char type[40] = "";
    httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type));
    if (strcmp(type, "application/octet-stream")) { /* see web.c, is_json() */
        return web_fail(req, "Expected application/octet-stream");
    }
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot) {
        return web_fail(req, "Install this version once over USB. After that, updates work here.");
    }
    if (req->content_len < MIN_IMAGE || req->content_len > slot->size) {
        return web_fail(req, "This is not an update file. Choose esp32-sdr-meter-app.bin.");
    }
    char *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) {
        return web_fail(req, "Out of memory");
    }
    esp_app_desc_t desc;
    if (!receive(req, buf, CHUNK)) {
        free(buf);
        return ESP_FAIL;
    }
    const char *problem = check(buf, &desc);
    if (problem) {
        free(buf);
        return web_fail(req, problem);
    }

    ESP_LOGI(TAG, "installing %.32s, %u bytes", desc.version, (unsigned)req->content_len);
    /* Writing to flash holds up both cores, so nothing could be received anyway. */
    airspy_stop();
    problem = install(req, slot, buf, CHUNK);
    free(buf);
    esp_err_t err;
    if (problem) {
        ESP_LOGE(TAG, "%s", problem);
        err = web_fail(req, problem);
    } else {
        ESP_LOGI(TAG, "installed, restarting");
        cJSON *o = cJSON_CreateObject();
        char build[17] = "";
        for (int i = 0; i < 4; i++) {
            sprintf(build + 2 * i, "%02x", desc.app_elf_sha256[i]);
        }
        cJSON_AddStringToObject(o, "build", build);
        err = web_send_json(req, o);
    }
    web_restart(); /* also after a failure, to start receiving again */
    return err;
}

void update_confirm(void)
{
    static bool done;
    esp_ota_img_states_t state;
    if (!done && esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "this version works; keeping it");
        esp_ota_mark_app_valid_cancel_rollback();
    }
    done = true;
}

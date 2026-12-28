/* SPDX-License-Identifier: Apache-2.0 */
#include "app_config.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "address.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "names.h"
#include "nvs.h"

static const char *TAG = "config";
#define NVS_NAMESPACE "sdrmeter"
#define NVS_KEY "config"

static const struct {
    const char *key;
    size_t max;
} PEMS[PEM_COUNT] = {
    [PEM_MQTT_CA] = { "mqtt_ca", MAX_CERTIFICATE },
    [PEM_PAGE] = { "page_cert", MAX_PAGE_CERTIFICATE },
    [PEM_PAGE_KEY] = { "page_key", MAX_CERTIFICATE },
    [PEM_BOARD] = { "board_cert", MAX_CERTIFICATE },
    [PEM_BOARD_KEY] = { "board_key", MAX_CERTIFICATE },
};

const char *const METER_KIND_NAMES[METER_KIND_COUNT] = { "electric", "gas", "water" };
static const char *const HTTPS_NAMES[HTTPS_COUNT] = { "off", "board", "own" };

static const app_config_t DEFAULTS = {
    .ha_prefix = "homeassistant",
    .base_topic = "esp32-sdr-meter",
    .freq_hz = 912600000,
    /* Heard about four times as many messages as 3 MHz with gain 14 on the board. */
    .iq_rate = 6000000,
    .gain = 18,
    .time_server = "pool.ntp.org",
};

static SemaphoreHandle_t s_lock, s_edit;

void app_config_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

void app_config_unlock(void)
{
    xSemaphoreGive(s_lock);
}

void app_config_edit_begin(void)
{
    xSemaphoreTake(s_edit, portMAX_DELAY);
}

void app_config_edit_end(void)
{
    xSemaphoreGive(s_edit);
}

bool app_config_needs_restart(const app_config_t *a, const app_config_t *b)
{
    return strcmp(a->wifi_ssid, b->wifi_ssid) || strcmp(a->wifi_pass, b->wifi_pass) ||
           strcmp(a->mqtt_uri, b->mqtt_uri) || strcmp(a->mqtt_user, b->mqtt_user) ||
           strcmp(a->mqtt_pass, b->mqtt_pass) || strcmp(a->ha_prefix, b->ha_prefix) ||
           strcmp(a->base_topic, b->base_topic) || strcmp(a->board_name, b->board_name) ||
           strcmp(a->time_server, b->time_server) || a->iq_rate != b->iq_rate ||
           app_config_new_address(a, b) || a->https != b->https;
}

bool app_config_new_address(const app_config_t *a, const app_config_t *b)
{
    return strcmp(a->ip_address, b->ip_address) || strcmp(a->ip_mask, b->ip_mask) ||
           strcmp(a->ip_gateway, b->ip_gateway) || strcmp(a->ip_dns, b->ip_dns) || a->ip_wired != b->ip_wired;
}

void app_config_automatic_address(app_config_t *cfg)
{
    cfg->ip_address[0] = cfg->ip_mask[0] = cfg->ip_gateway[0] = cfg->ip_dns[0] = 0;
    cfg->ip_wired = cfg->ip_trial = false;
}

const char *app_config_board_name(const app_config_t *cfg)
{
    return cfg->board_name[0] ? cfg->board_name : "SDR Meter Reader";
}

void app_config_host_name(const app_config_t *cfg, char out[HOST_NAME_SIZE])
{
    names_host(cfg->board_name, out, HOST_NAME_SIZE);
    if (!out[0]) {
        strcpy(out, CONFIG_LWIP_LOCAL_HOSTNAME);
    }
}

static bool copy_string(const cJSON *json, const char *key, char *dst, size_t size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!item) {
        return true;
    }
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= size) {
        return false;
    }
    strcpy(dst, item->valuestring);
    return true;
}

static bool read_number(const cJSON *json, const char *key, double min, double max, double *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!item) {
        return true;
    }
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= min && item->valuedouble <= max)) {
        return false;
    }
    *out = item->valuedouble;
    return true;
}

/* Units Home Assistant accepts for each device class. */
static bool unit_ok(meter_kind_t kind, const char *unit)
{
    static const char *const units[METER_KIND_COUNT][6] = {
        [METER_ELECTRIC] = { "kWh", "Wh", "MWh" },
        [METER_GAS] = { "ft³", "CCF", "m³" },
        [METER_WATER] = { "gal", "ft³", "CCF", "m³", "L" },
    };
    for (int i = 0; i < 6 && units[kind][i]; i++) {
        if (!strcmp(units[kind][i], unit)) {
            return true;
        }
    }
    return false;
}

static const char *parse_meter(const cJSON *json, meter_config_t *m)
{
    *m = (meter_config_t){ .scale = 1.0 };

    const cJSON *proto = cJSON_GetObjectItemCaseSensitive(json, "protocol");
    int p = 0;
    while (p < AMR_READING_COUNT &&
            !(cJSON_IsString(proto) && !strcmp(proto->valuestring, amr_protocol_name(p)))) {
        p++;
    }
    if (p == AMR_READING_COUNT) {
        return "Unknown meter protocol";
    }
    m->protocol = (amr_protocol_t)p;

    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(json, "kind");
    int k = 0;
    while (k < METER_KIND_COUNT &&
            !(cJSON_IsString(kind) && !strcmp(kind->valuestring, METER_KIND_NAMES[k]))) {
        k++;
    }
    if (k == METER_KIND_COUNT) {
        return "Meter kind must be electric, gas or water";
    }
    m->kind = (meter_kind_t)k;

    double id = 0;
    if (!read_number(json, "id", 1, UINT32_MAX, &id) || id < 1 || id != floor(id)) {
        return "Meter ID must be a whole number";
    }
    m->id = (uint32_t)id;
    if (!read_number(json, "scale", 1e-6, 1e6, &m->scale)) {
        return "Meter scale must be between 0.000001 and 1000000";
    }
    if (!copy_string(json, "name", m->name, sizeof(m->name)) || !m->name[0]) {
        return "Meter name must have 1 to 31 characters";
    }
    if (!copy_string(json, "unit", m->unit, sizeof(m->unit)) || !unit_ok(m->kind, m->unit)) {
        return "Unit does not fit the kind of meter";
    }
    m->bcd = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "bcd"));
    return NULL;
}

static bool topic_ok(const char *t)
{
    size_t n = strlen(t);
    return n && t[0] != '/' && t[n - 1] != '/' && !strpbrk(t, "+#$ \"\\");
}

static const char *parse_address(const cJSON *json, app_config_t *c)
{
    if (!copy_string(json, "ip_address", c->ip_address, sizeof(c->ip_address)) ||
            !copy_string(json, "ip_mask", c->ip_mask, sizeof(c->ip_mask)) ||
            !copy_string(json, "ip_gateway", c->ip_gateway, sizeof(c->ip_gateway)) ||
            !copy_string(json, "ip_dns", c->ip_dns, sizeof(c->ip_dns))) {
        return "IP addresses must look like 192.168.1.50";
    }
    const cJSON *wired = cJSON_GetObjectItemCaseSensitive(json, "ip_wired");
    if (wired) {
        c->ip_wired = cJSON_IsTrue(wired);
    }
    if (!c->ip_address[0]) {
        app_config_automatic_address(c);
        return NULL;
    }
    return address_check(c->ip_address, c->ip_mask, c->ip_gateway, c->ip_dns);
}

static const char *parse_https(const cJSON *json, app_config_t *c)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, "https");
    for (int i = 0; item && i < HTTPS_COUNT; i++) {
        if (cJSON_IsString(item) && !strcmp(item->valuestring, HTTPS_NAMES[i])) {
            c->https = (https_mode_t)i;
            return NULL;
        }
    }
    return item ? "HTTPS must be off, board or own" : NULL;
}

bool app_config_from_json(app_config_t *cfg, const cJSON *json, const char **err)
{
    if (!cJSON_IsObject(json)) {
        *err = "Expected a JSON object";
        return false;
    }
    app_config_t *c = malloc(sizeof(*c));
    if (!c) {
        *err = "Out of memory";
        return false;
    }
    *c = *cfg;
    *err = NULL;

    if (!copy_string(json, "wifi_ssid", c->wifi_ssid, sizeof(c->wifi_ssid)) ||
            !copy_string(json, "wifi_pass", c->wifi_pass, sizeof(c->wifi_pass))) {
        *err = "Wi-Fi name or password is too long";
    } else if (c->wifi_pass[0] && strlen(c->wifi_pass) < 8) {
        *err = "Wi-Fi password must have at least 8 characters";
    } else if (!copy_string(json, "mqtt_uri", c->mqtt_uri, sizeof(c->mqtt_uri)) ||
               !copy_string(json, "mqtt_user", c->mqtt_user, sizeof(c->mqtt_user)) ||
               !copy_string(json, "mqtt_pass", c->mqtt_pass, sizeof(c->mqtt_pass))) {
        *err = "MQTT settings are too long";
    } else if (c->mqtt_uri[0] && strncmp(c->mqtt_uri, "mqtt://", 7) && strncmp(c->mqtt_uri, "mqtts://", 8)) {
        *err = "MQTT broker must start with mqtt:// or mqtts://";
    } else if (!copy_string(json, "ha_prefix", c->ha_prefix, sizeof(c->ha_prefix)) || !topic_ok(c->ha_prefix) ||
               !copy_string(json, "base_topic", c->base_topic, sizeof(c->base_topic)) || !topic_ok(c->base_topic)) {
        *err = "MQTT topics must not be empty or contain spaces, +, # or $";
    } else if (!copy_string(json, "board_name", c->board_name, sizeof(c->board_name))) {
        *err = "The board's name is too long";
    } else if (!copy_string(json, "time_server", c->time_server, sizeof(c->time_server)) ||
               !names_server_ok(c->time_server)) {
        *err = "The time server must be a name or IP address, without http://";
    } else if (!copy_string(json, "page_user", c->page_user, sizeof(c->page_user))) {
        *err = "The user name of the page is too long";
    } else {
        *err = parse_address(json, c);
    }
    if (!*err) {
        *err = parse_https(json, c);
    }

    double freq = c->freq_hz, rate = c->iq_rate, gain = c->gain;
    if (!*err && !read_number(json, "freq_hz", 24e6, 1750e6, &freq)) {
        *err = "Frequency must be between 24 and 1750 MHz";
    }
    if (!*err && (!read_number(json, "iq_rate", 3e6, 6e6, &rate) || (rate != 3e6 && rate != 6e6))) {
        *err = "Bandwidth must be 3 or 6 MHz";
    }
    if (!*err && !read_number(json, "gain", 0, 21, &gain)) {
        *err = "Gain must be between 0 and 21";
    }
    c->freq_hz = (uint32_t)freq;
    c->iq_rate = (uint32_t)rate;
    c->gain = (uint8_t)gain;

    const cJSON *bias = cJSON_GetObjectItemCaseSensitive(json, "bias_tee");
    if (bias) {
        c->bias_tee = cJSON_IsTrue(bias);
    }

    const cJSON *meters = cJSON_GetObjectItemCaseSensitive(json, "meters");
    if (!*err && meters) {
        if (!cJSON_IsArray(meters) || cJSON_GetArraySize(meters) > MAX_METERS) {
            *err = "At most 8 meters are supported";
        } else {
            c->meter_count = 0;
            const cJSON *item;
            cJSON_ArrayForEach(item, meters) {
                meter_config_t *m = &c->meters[c->meter_count];
                if ((*err = parse_meter(item, m)) != NULL) {
                    break;
                }
                for (int i = 0; i < c->meter_count; i++) {
                    if (c->meters[i].id == m->id && c->meters[i].protocol == m->protocol) {
                        *err = "The same meter is listed twice";
                    }
                }
                if (*err) {
                    break;
                }
                c->meter_count++;
            }
        }
    }

    if (!*err) {
        *cfg = *c;
    }
    free(c);
    return *err == NULL;
}

cJSON *app_config_to_json(const app_config_t *cfg, bool secrets)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "wifi_ssid", cfg->wifi_ssid);
    cJSON_AddStringToObject(o, "mqtt_uri", cfg->mqtt_uri);
    cJSON_AddStringToObject(o, "mqtt_user", cfg->mqtt_user);
    if (secrets) {
        cJSON_AddStringToObject(o, "wifi_pass", cfg->wifi_pass);
        cJSON_AddStringToObject(o, "mqtt_pass", cfg->mqtt_pass);
        cJSON_AddStringToObject(o, "page_hash", cfg->page_hash);
        cJSON_AddBoolToObject(o, "ip_trial", cfg->ip_trial);
    } else {
        cJSON_AddBoolToObject(o, "wifi_pass_set", cfg->wifi_pass[0] != 0);
        cJSON_AddBoolToObject(o, "mqtt_pass_set", cfg->mqtt_pass[0] != 0);
        cJSON_AddBoolToObject(o, "page_pass_set", cfg->page_hash[0] != 0);
    }
    cJSON_AddStringToObject(o, "ha_prefix", cfg->ha_prefix);
    cJSON_AddStringToObject(o, "base_topic", cfg->base_topic);
    cJSON_AddNumberToObject(o, "freq_hz", cfg->freq_hz);
    cJSON_AddNumberToObject(o, "iq_rate", cfg->iq_rate);
    cJSON_AddNumberToObject(o, "gain", cfg->gain);
    cJSON_AddBoolToObject(o, "bias_tee", cfg->bias_tee);
    cJSON_AddStringToObject(o, "board_name", cfg->board_name);
    cJSON_AddStringToObject(o, "time_server", cfg->time_server);
    cJSON_AddStringToObject(o, "page_user", cfg->page_user);
    cJSON_AddStringToObject(o, "ip_address", cfg->ip_address);
    cJSON_AddStringToObject(o, "ip_mask", cfg->ip_mask);
    cJSON_AddStringToObject(o, "ip_gateway", cfg->ip_gateway);
    cJSON_AddStringToObject(o, "ip_dns", cfg->ip_dns);
    cJSON_AddBoolToObject(o, "ip_wired", cfg->ip_wired);
    cJSON_AddStringToObject(o, "https", HTTPS_NAMES[cfg->https]);
    cJSON *list = cJSON_AddArrayToObject(o, "meters");
    for (int i = 0; i < cfg->meter_count; i++) {
        const meter_config_t *m = &cfg->meters[i];
        cJSON *j = cJSON_CreateObject();
        cJSON_AddStringToObject(j, "protocol", amr_protocol_name(m->protocol));
        cJSON_AddNumberToObject(j, "id", m->id);
        cJSON_AddStringToObject(j, "name", m->name);
        cJSON_AddStringToObject(j, "kind", METER_KIND_NAMES[m->kind]);
        cJSON_AddStringToObject(j, "unit", m->unit);
        cJSON_AddNumberToObject(j, "scale", m->scale);
        cJSON_AddBoolToObject(j, "bcd", m->bcd);
        cJSON_AddItemToArray(list, j);
    }
    return o;
}

void app_config_load(app_config_t *cfg)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        s_edit = xSemaphoreCreateMutex();
        assert(s_lock && s_edit);
    }
    *cfg = DEFAULTS;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        ESP_LOGI(TAG, "no saved settings, using defaults");
        return;
    }
    size_t len = 0;
    char *text = NULL;
    if (nvs_get_blob(nvs, NVS_KEY, NULL, &len) == ESP_OK && (text = malloc(len + 1)) &&
            nvs_get_blob(nvs, NVS_KEY, text, &len) == ESP_OK) {
        text[len] = 0;
        cJSON *json = cJSON_Parse(text);
        const char *err = "not valid JSON";
        if (!json || !app_config_from_json(cfg, json, &err)) {
            ESP_LOGE(TAG, "saved settings ignored: %s", err);
        }
        /* Not in app_config_from_json(), which also reads what the web page sends. The
         * login stays even if the other settings cannot be used, e.g. after going back
         * to an older version: otherwise the page would be open to everybody. */
        copy_string(json, "page_user", cfg->page_user, sizeof(cfg->page_user));
        copy_string(json, "page_hash", cfg->page_hash, sizeof(cfg->page_hash));
        cfg->ip_trial = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "ip_trial"));
        cJSON_Delete(json);
    }
    free(text);
    nvs_close(nvs);
}

esp_err_t app_config_save(const app_config_t *cfg)
{
    cJSON *json = app_config_to_json(cfg, true);
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    ESP_RETURN_ON_FALSE(text, ESP_ERR_NO_MEM, TAG, "out of memory");

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, NVS_KEY, text, strlen(text));
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    free(text);
    return err;
}

char *app_config_load_pem(pem_t which)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return NULL;
    }
    size_t len = 0;
    char *text = NULL;
    if (nvs_get_blob(nvs, PEMS[which].key, NULL, &len) == ESP_OK && len && len <= PEMS[which].max) {
        text = heap_caps_malloc_prefer(len + 1, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
        if (text && nvs_get_blob(nvs, PEMS[which].key, text, &len) == ESP_OK) {
            text[len] = 0;
        } else {
            free(text);
            text = NULL;
        }
    }
    nvs_close(nvs);
    return text;
}

esp_err_t app_config_save_pem(pem_t which, const char *text)
{
    size_t len = strlen(text);
    ESP_RETURN_ON_FALSE(len <= PEMS[which].max, ESP_ERR_INVALID_SIZE, TAG, "%s is too long", PEMS[which].key);
    nvs_handle_t nvs;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs), TAG, "NVS");
    esp_err_t err = len ? nvs_set_blob(nvs, PEMS[which].key, text, len) : nvs_erase_key(nvs, PEMS[which].key);
    if (err == ESP_ERR_NVS_NOT_FOUND) { /* there was none */
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

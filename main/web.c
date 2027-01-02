/* SPDX-License-Identifier: Apache-2.0 */
#include "web.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "airspy.h"
#include "auth.h"
#include "capture.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "health.h"
#include "lwip/sockets.h"
#include "meters.h"
#include "mqtt_ha.h"
#include "names.h"
#include "network.h"
#include "page_tls.h"
#include "tune.h"
#include "update.h"
#include "web_page.h" /* made by tools/web_page.py */

static const char *TAG = "web";
/* All settings, two certificates and a key. In JSON, a line break takes two characters. */
#define MAX_BODY (8192 + 2 * (MAX_CERTIFICATE + MAX_PAGE_CERTIFICATE + MAX_CERTIFICATE))
#define BODY_S 10
#define REST_S 3
#define STACK 8192
#define TLS_STACK 10240
#define TLS_SOCKETS 5 /* each takes memory for its encryption */
#define TLS_WAIT_S 3  /* a connection that stays silent holds up all others */
/* The JSON library takes about 100 bytes of it for each level. */
_Static_assert(CONFIG_CJSON_NESTING_LIMIT <= 20, "delete sdkconfig, so that sdkconfig.defaults is used");
/* Where the page looks for new versions. It is also named in index.html. */
#define INSTALLER_HOST "https://kedube.github.io"

extern const char page_start[] asm("_binary_index_html_gz_start");
extern const char page_end[] asm("_binary_index_html_gz_end");

static app_config_t *s_cfg;
static httpd_handle_t s_https; /* NULL if the page is not encrypted */

esp_err_t web_send_json(httpd_req_t *req, cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text);
    free(text);
    return err;
}

static void add_pem(cJSON *o, const char *name, pem_t which)
{
    char *text = app_config_load_pem(which);
    cJSON_AddStringToObject(o, name, text ? text : "");
    free(text);
}

static esp_err_t get_config(httpd_req_t *req)
{
    network_status_t net;
    network_get_status(&net);
    app_config_lock();
    cJSON *o = app_config_to_json(s_cfg, false);
    char host_name[HOST_NAME_SIZE];
    app_config_host_name(s_cfg, host_name);
    app_config_unlock();
    cJSON_AddStringToObject(o, "host_name", host_name);
    add_pem(o, "mqtt_ca", PEM_MQTT_CA); /* certificates are not secret */
    add_pem(o, "https_cert", PEM_PAGE);
    char *key = app_config_load_pem(PEM_PAGE_KEY);
    cJSON_AddBoolToObject(o, "https_key_set", key != NULL);
    free(key);
    cJSON_AddStringToObject(o, "setup_ssid", net.setup_ssid);
    cJSON_AddStringToObject(o, "setup_pass", net.setup_pass);
    return web_send_json(req, o);
}

static double round_to(double v, double step)
{
    return round(v / step) * step;
}

static esp_err_t get_status(httpd_req_t *req)
{
    airspy_status_t st;
    network_status_t net;
    airspy_get_status(&st);
    network_get_status(&net);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "version", esp_app_get_description()->version);
    char build[9];
    esp_app_get_elf_sha256(build, sizeof(build));
    cJSON_AddStringToObject(o, "build", build);
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    time_t now = time(NULL);
    cJSON_AddNumberToObject(o, "time", now > 1700000000 ? (double)now : 0); /* 0: not known yet */

    cJSON *n = cJSON_AddObjectToObject(o, "network");
    cJSON_AddStringToObject(n, "eth_ip", net.eth_ip);
    cJSON_AddStringToObject(n, "wifi_ip", net.wifi_ip);
    cJSON_AddNumberToObject(n, "wifi_rssi", net.wifi_rssi);
    cJSON_AddStringToObject(n, "wifi_problem", net.wifi_problem);
    cJSON_AddStringToObject(n, "mask", net.mask);
    cJSON_AddStringToObject(n, "gateway", net.gateway);
    cJSON_AddStringToObject(n, "dns", net.dns);
    cJSON_AddStringToObject(n, "address_problem", net.address_problem);
    cJSON_AddBoolToObject(n, "setup_ap", net.setup_ap);
    cJSON_AddItemToObject(o, "https", page_tls_json());
    cJSON_AddBoolToObject(o, "mqtt_connected", mqtt_ha_connected());
    cJSON_AddStringToObject(o, "mqtt_problem", mqtt_ha_problem());
    cJSON_AddItemToObject(o, "mqtt", mqtt_ha_json());

    cJSON *r = cJSON_AddObjectToObject(o, "receiver");
    cJSON_AddStringToObject(r, "state", st.state);
    cJSON_AddBoolToObject(r, "streaming", st.streaming);
    cJSON_AddStringToObject(r, "device", st.device);
    cJSON_AddStringToObject(r, "firmware", st.firmware);
    cJSON_AddNumberToObject(r, "bandwidth", st.bandwidth);
    cJSON_AddNumberToObject(r, "rate_msps", round_to(st.rate_msps, 0.001));
    cJSON_AddNumberToObject(r, "rate_percent", round_to(st.rate_percent, 0.1));
    cJSON_AddNumberToObject(r, "dsp_load", round_to(st.dsp_load, 0.1));
    cJSON_AddNumberToObject(r, "level_dbfs", round_to(st.decoder.level_dbfs, 0.1));
    cJSON_AddNumberToObject(r, "clip_percent", round_to(st.decoder.clip_percent, 0.01));
    cJSON_AddNumberToObject(r, "candidates", st.decoder.candidates);
    cJSON_AddNumberToObject(r, "restarts", st.restarts);
    cJSON *m = cJSON_AddObjectToObject(r, "messages");
    uint8_t types[PACKET_TYPES];
    const int count = airspy_packet_types(types);
    for (int i = 0; i < count; i++) {
        cJSON_AddNumberToObject(m, packet_name(types[i]), st.decoder.messages[types[i]]);
    }
    cJSON_AddItemToObject(o, "system", health_json());
    cJSON_AddItemToObject(o, "heard", meters_heard_json());
    cJSON_AddItemToObject(o, "tuning", tune_json());
    cJSON_AddBoolToObject(o, "capturing", capture_is_on());
    return web_send_json(req, o);
}

static esp_err_t get_history(httpd_req_t *req)
{
    return web_send_json(req, meters_history_json());
}

static esp_err_t get_packets(httpd_req_t *req)
{
    return web_send_json(req, meters_packets_json());
}

esp_err_t web_fail(httpd_req_t *req, const char *message)
{
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, message);
}

static void restart_later(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500)); /* let the reply and MQTT messages out */
    esp_restart();
}

void web_restart(void)
{
    if (xTaskCreate(restart_later, "restart", 4096, NULL, 5, NULL) != pdPASS) {
        esp_restart();
    }
}

/* Browsers refuse to send this content type across origins without a preflight,
 * which is never answered: other web pages cannot get in. */
static bool is_json(httpd_req_t *req)
{
    char type[40] = "";
    httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type));
    return !strncmp(type, "application/json", 16);
}

bool web_receive(httpd_req_t *req, char *buf, size_t len, int seconds)
{
    const int64_t deadline = esp_timer_get_time() + seconds * 1000000LL;
    while (len) {
        int n = httpd_req_recv(req, buf, len);
        if ((n <= 0 && n != HTTPD_SOCK_ERR_TIMEOUT) || esp_timer_get_time() > deadline) {
            return false;
        }
        if (n > 0) {
            buf += n;
            len -= n;
        }
    }
    return true;
}

/* Reads and parses the request body. Replies and returns NULL if it is not usable. */
static cJSON *read_json(httpd_req_t *req)
{
    if (!is_json(req)) {
        web_fail(req, "Expected application/json");
        return NULL;
    }
    if (req->content_len == 0 || req->content_len > MAX_BODY) {
        web_fail(req, "The request is empty or too large");
        return NULL;
    }
    char *body = malloc(req->content_len + 1);
    if (!body) {
        web_fail(req, "Out of memory");
        return NULL;
    }
    if (!web_receive(req, body, req->content_len, BODY_S)) {
        free(body);
        httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
        return NULL;
    }
    body[req->content_len] = 0;
    cJSON *json = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        web_fail(req, "Not valid JSON");
        return NULL;
    }
    return json;
}

static const char *text_of(const cJSON *json, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

/* `problem`: what went wrong, or NULL. */
static esp_err_t answer(httpd_req_t *req, const char *problem)
{
    return problem ? web_fail(req, problem) : httpd_resp_sendstr(req, "OK");
}

/* For what can be started and stopped: the request is {} or { "stop": true }. */
static esp_err_t start_or_stop(httpd_req_t *req, const char *(*start)(void), void (*stop)(void))
{
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    const char *problem = NULL;
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "stop"))) {
        stop();
    } else {
        problem = start();
    }
    cJSON_Delete(json);
    return answer(req, problem);
}

/* ------------------------------------------------------------- page login */

/* Browsers never let a page without encryption replace a cookie that needs it, so each
 * way in has its own. They accept the prefix only over HTTPS and from the board itself. */
#define COOKIE "sdrmeter"
#define SECURE_COOKIE "__Host-sdrmeter"
#define PASS_MIN 8
#define PASS_MAX 64

static bool is_secure(httpd_req_t *req)
{
    return s_https && req->handle == s_https;
}

static void get_page_login(char user[AUTH_USER_SIZE], char hash[AUTH_HASH_SIZE])
{
    app_config_lock();
    strcpy(user, s_cfg->page_user);
    strcpy(hash, s_cfg->page_hash);
    app_config_unlock();
}

static bool logged_in(httpd_req_t *req)
{
    char user[AUTH_USER_SIZE], hash[AUTH_HASH_SIZE], want[AUTH_TOKEN_SIZE], have[AUTH_TOKEN_SIZE] = "";
    size_t size = sizeof(have);
    get_page_login(user, hash);
    return !hash[0] || (httpd_req_get_cookie_val(req, is_secure(req) ? SECURE_COOKIE : COOKIE, have, &size) == ESP_OK &&
                        auth_token(user, hash, is_secure(req), want) && auth_equal(have, want));
}

/* `cookie` has to stay valid until the reply is sent. */
static void set_cookie(httpd_req_t *req, const char *user, const char *hash, char cookie[160])
{
    char token[AUTH_TOKEN_SIZE] = "";
    if (hash[0]) {
        auth_token(user, hash, is_secure(req), token);
    }
    snprintf(cookie, 160, "%s=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict%s", is_secure(req) ? SECURE_COOKIE : COOKIE,
             token, hash[0] ? 31536000 : 0, is_secure(req) ? "; Secure" : "");
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
}

/* Tells the page what to ask for. */
static esp_err_t get_login(httpd_req_t *req)
{
    char user[AUTH_USER_SIZE], hash[AUTH_HASH_SIZE];
    get_page_login(user, hash);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "user", user[0] != 0);
    return web_send_json(req, o);
}

static esp_err_t post_login(httpd_req_t *req)
{
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    const char *name = text_of(json, "user"), *password = text_of(json, "password");
    char user[AUTH_USER_SIZE], hash[AUTH_HASH_SIZE], cookie[160];
    get_page_login(user, hash);
    /* The password is always checked, so that the time taken does not tell whether the name is right. */
    bool ok = password && strlen(password) <= PASS_MAX && auth_check(password, hash);
    ok = (!user[0] || (name && auth_equal(name, user))) && ok;
    cJSON_Delete(json);
    if (!ok) {
        ESP_LOGW(TAG, "wrong login to the page");
        vTaskDelay(pdMS_TO_TICKS(1000)); /* slows down guessing */
        return web_fail(req, user[0] ? "Wrong user name or password" : "Wrong password");
    }
    set_cookie(req, user, hash, cookie);
    return answer(req, NULL);
}

/* --------------------------------------------------------------- settings */

static esp_err_t post_scan(httpd_req_t *req)
{
    if (!is_json(req)) {
        return web_fail(req, "Expected application/json");
    }
    cJSON *list = network_scan();
    return list ? web_send_json(req, list) : web_fail(req, "Could not search for networks. Try again.");
}

static esp_err_t post_restart(httpd_req_t *req)
{
    if (!is_json(req)) {
        return web_fail(req, "Expected application/json");
    }
    ESP_LOGI(TAG, "restarting, asked for on the page");
    esp_err_t err = answer(req, NULL);
    web_restart();
    return err;
}

static const char *check_certificate(const char *pem)
{
    if (strlen(pem) > MAX_CERTIFICATE) {
        return "The certificate is too long. Only the one that signed the broker's certificate is needed.";
    }
    return pem[0] ? mqtt_ha_check_certificate(pem) : NULL;
}

static const char *tune(void)
{
    return tune_start(s_cfg);
}

static esp_err_t post_tune(httpd_req_t *req)
{
    return start_or_stop(req, tune, tune_stop);
}

static esp_err_t post_capture(httpd_req_t *req)
{
    return start_or_stop(req, capture_start, capture_stop);
}

/* The saved MQTT password counts as "unchanged" only for the broker and user it was
 * entered for. Otherwise, whoever can open the page could have it sent to a broker of
 * their own. Returns what is wrong, or NULL. */
static const char *check_mqtt_password(const app_config_t *saved, const char *uri, const char *user)
{
    return user[0] && saved->mqtt_pass[0] && (strcmp(uri, saved->mqtt_uri) || strcmp(user, saved->mqtt_user))
           ? "Enter the MQTT password again, because the address or user name changed." : NULL;
}

static esp_err_t post_mqtt_test(httpd_req_t *req)
{
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    network_status_t net;
    network_get_status(&net);
    const char *uri = text_of(json, "mqtt_uri"), *user = text_of(json, "mqtt_user"), *pass = text_of(json, "mqtt_pass");
    char saved[sizeof(s_cfg->mqtt_pass)] = "";
    const char *problem = NULL;
    app_config_lock();
    if (!pass && uri && user) {
        problem = check_mqtt_password(s_cfg, uri, user);
        if (!problem && user[0]) {
            strcpy(saved, s_cfg->mqtt_pass);
        }
        pass = saved;
    }
    app_config_unlock();
    if (!uri || !user || (strncmp(uri, "mqtt://", 7) && strncmp(uri, "mqtts://", 8))) {
        problem = "Enter the broker's address first.";
    } else if (!net.eth_ip[0] && !net.wifi_ip[0]) {
        problem = "The board is not on your network yet. Set up Wi-Fi first.";
    }
    const char *certificate = text_of(json, "mqtt_ca");
    char *saved_certificate = certificate ? NULL : app_config_load_pem(PEM_MQTT_CA);
    if (!problem && certificate) {
        problem = check_certificate(certificate);
    }
    if (!problem) {
        problem = mqtt_ha_test(uri, user, pass, certificate ? certificate : saved_certificate);
    }
    free(saved_certificate);
    cJSON_Delete(json);
    return answer(req, problem);
}

/* `next` already has what is in `json`. Returns what is wrong, or NULL. */
static const char *check_passwords(const cJSON *json, app_config_t *next)
{
    if (!text_of(json, "wifi_pass") && next->wifi_pass[0] && next->wifi_ssid[0] &&
            strcmp(next->wifi_ssid, s_cfg->wifi_ssid)) {
        return "Enter the password of the Wi-Fi network again, because its name changed.";
    }
    if (text_of(json, "mqtt_pass")) {
        return NULL;
    }
    if (!next->mqtt_user[0]) {
        next->mqtt_pass[0] = 0; /* it belonged to a user name */
    }
    return check_mqtt_password(s_cfg, next->mqtt_uri, next->mqtt_user);
}

/* The user name is in `next` already. Returns what is wrong, or NULL. */
static const char *change_page_login(const cJSON *json, app_config_t *next)
{
    const char *password = text_of(json, "page_pass");
    if (!password) {
        return next->page_user[0] && !next->page_hash[0] ? "The user name of the page needs a password, too" : NULL;
    }
    size_t n = strlen(password);
    if (n && (n < PASS_MIN || n > PASS_MAX)) {
        return "The page password must have 8 to 64 characters";
    }
    if (!n) {
        next->page_user[0] = next->page_hash[0] = 0;
        return NULL;
    }
    return auth_hash(password, next->page_hash) ? NULL : "Could not store the page password";
}

/* Stores the certificate if it is another one. Returns what is wrong, or NULL. */
static const char *change_certificate(const cJSON *json, bool *changed)
{
    const char *pem = text_of(json, "mqtt_ca");
    if (!pem) {
        return NULL;
    }
    char *old = app_config_load_pem(PEM_MQTT_CA);
    *changed = strcmp(pem, old ? old : "") != 0;
    free(old);
    const char *problem = *changed ? check_certificate(pem) : NULL;
    if (*changed && !problem && app_config_save_pem(PEM_MQTT_CA, pem) != ESP_OK) {
        problem = "Could not write to flash";
    }
    return problem;
}

/* Checks the user's own certificate for the page with its key. Either may be left out if
 * the board has it. Returns what is wrong, or NULL. */
static const char *check_page_certificate(const cJSON *json, const app_config_t *next)
{
    const char *pem = text_of(json, "https_cert"), *key = text_of(json, "https_key");
    if (next->https != HTTPS_OWN || (!pem && !key && s_cfg->https == HTTPS_OWN)) {
        return NULL;
    }
    char *saved_pem = pem ? NULL : app_config_load_pem(PEM_PAGE), *saved_key = key ? NULL : app_config_load_pem(PEM_PAGE_KEY);
    pem = pem ? pem : saved_pem;
    key = key ? key : saved_key;
    const char *problem;
    if (!pem || !pem[0]) {
        problem = "Paste the certificate for the page, too.";
    } else if (!key || !key[0]) {
        problem = "Paste the private key of the page's certificate, too.";
    } else if (strlen(pem) > MAX_PAGE_CERTIFICATE || strlen(key) > MAX_CERTIFICATE) {
        problem = "The certificate or the private key for the page is too long.";
    } else {
        problem = page_tls_check(pem, key);
    }
    free(saved_pem);
    free(saved_key);
    return problem;
}

/* The board does not keep a key that it does not need. Returns what is wrong, or NULL. */
static const char *change_page_certificate(const cJSON *json, const app_config_t *next, bool *changed)
{
    const bool own = next->https == HTTPS_OWN;
    const char *pem = own ? text_of(json, "https_cert") : "", *key = own ? text_of(json, "https_key") : "";
    if (own ? !pem && !key : s_cfg->https != HTTPS_OWN) {
        return NULL;
    }
    *changed = true;
    return (pem && app_config_save_pem(PEM_PAGE, pem) != ESP_OK) || (key && app_config_save_pem(PEM_PAGE_KEY, key) != ESP_OK)
           ? "Could not write to flash" : NULL;
}

static const char *check_address(app_config_t *next)
{
    if (!app_config_new_address(s_cfg, next) && (next->ip_wired || !strcmp(s_cfg->wifi_ssid, next->wifi_ssid))) {
        return NULL;
    }
    next->ip_trial = next->ip_address[0] != 0;
    return network_check_address(next);
}

static esp_err_t post_config(httpd_req_t *req)
{
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    tune_stop(); /* it changes the settings, too, and counts on the meters staying the same */
    app_config_t *next = malloc(sizeof(*next));
    const char *problem = "Out of memory";
    bool restart = false, new_certificate = false;
    char cookie[160];

    app_config_edit_begin();
    if (next) {
        *next = *s_cfg;
        if (app_config_from_json(next, json, &problem) && !(problem = check_passwords(json, next)) &&
                !(problem = change_page_login(json, next)) && !(problem = check_page_certificate(json, next)) &&
                !(problem = check_address(next)) && !(problem = change_certificate(json, &new_certificate)) &&
                !(problem = change_page_certificate(json, next, &new_certificate))) {
            problem = app_config_save(next) == ESP_OK ? NULL : "Could not write to flash";
        }
    }
    if (!problem) {
        restart = new_certificate || app_config_needs_restart(s_cfg, next);
        if (strcmp(s_cfg->page_hash, next->page_hash) || strcmp(s_cfg->page_user, next->page_user)) {
            set_cookie(req, next->page_user, next->page_hash, cookie);
        }
        mqtt_ha_forget_removed(next);
        if (!restart) {
            app_config_lock();
            *s_cfg = *next;
            app_config_unlock();
            meters_config_changed();
            mqtt_ha_meters_changed();
            airspy_retune(next);
        }
    }
    if (!restart) { /* otherwise nothing else may be saved anymore */
        app_config_edit_end();
    }
    free(next);
    cJSON_Delete(json);
    if (problem) {
        return web_fail(req, problem);
    }
    ESP_LOGI(TAG, "settings saved%s", restart ? ", restarting" : "");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "restart", restart);
    esp_err_t err = web_send_json(req, o);
    if (restart) {
        web_restart();
    }
    return err;
}

/* ----------------------------------------------------------------- server */

/* The address of the board that the request came to, in network byte order. */
static uint32_t local_address(httpd_req_t *req)
{
    struct sockaddr_storage a;
    socklen_t len = sizeof(a);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&a, &len)) {
        return 0;
    }
    return a.ss_family == AF_INET ? ((struct sockaddr_in *)&a)->sin_addr.s_addr
                                  : ((struct sockaddr_in6 *)&a)->sin6_addr.un.u32_addr[3];
}

static bool on_setup_network(httpd_req_t *req)
{
    return local_address(req) == inet_addr(SETUP_AP_IP);
}

static esp_err_t send_to_setup(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" SETUP_AP_IP "/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "Set up the meter reader");
}

/* A web site can let its own name point to the board. A browser then takes the board for
 * a part of that site, and lets it do everything the user could ("DNS rebinding"). With a
 * password this is harmless, because the site is not logged in. */
static bool foreign_name(httpd_req_t *req)
{
    char user[AUTH_USER_SIZE], hash[AUTH_HASH_SIZE], host[96] = "";
    get_page_login(user, hash);
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    return !hash[0] && err != ESP_ERR_NOT_FOUND && (err != ESP_OK || !names_host_is_local(host));
}

static esp_err_t refuse_name(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "For your safety, the meter reader only opens under its IP address or its name "
                              "ending in .local. To use another name, open it there and set a password under "
                              "Settings, Login.");
}

/* For requests that came without encryption although the page has it. */
static esp_err_t send_to_https(httpd_req_t *req)
{
    char host[96], name[sizeof(host)], url[sizeof(host) + 16];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK ||
            !names_without_port(host, name, sizeof(name))) {
        app_config_lock();
        app_config_host_name(s_cfg, name);
        app_config_unlock();
        strcat(name, ".local");
    }
    snprintf(url, sizeof(url), "https://%s/", name);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store"); /* it can be turned off again */
    if (req->method == HTTP_GET && !strcmp(req->uri, "/")) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", url);
    } else { /* a page that was opened before then goes there */
        httpd_resp_set_status(req, "426 Upgrade Required");
        httpd_resp_set_hdr(req, "Upgrade", "TLS/1.2");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
    }
    return httpd_resp_sendstr(req, "This page is encrypted now. Open it with https://.");
}

static esp_err_t get_index(httpd_req_t *req)
{
    if (foreign_name(req)) {
        return on_setup_network(req) ? send_to_setup(req) : refuse_name(req);
    }
    /* The browser keeps the page, but asks each time whether an update has changed it. */
    char tag[19] = "\"", known[sizeof(tag)] = "";
    esp_app_get_elf_sha256(tag + 1, sizeof(tag) - 2);
    strcat(tag, "\"");
    httpd_resp_set_hdr(req, "ETag", tag);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", known, sizeof(known)) == ESP_OK && !strcmp(known, tag)) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
                       "default-src 'none'; style-src 'unsafe-inline'; script-src " PAGE_SCRIPTS "; "
                       "img-src data:; connect-src 'self' " INSTALLER_HOST "; "
                       "base-uri 'none'; form-action 'none'; frame-ancestors 'none'");
    return httpd_resp_send(req, page_start, page_end - page_start);
}

/* The server would read what is left of the body, however long or slow it is. */
static esp_err_t finish(httpd_req_t *req, esp_err_t err)
{
    char rest[128];
    const int64_t deadline = esp_timer_get_time() + REST_S * 1000000LL;
    for (int n; err == ESP_OK && (n = httpd_req_recv(req, rest, sizeof(rest))) != 0;) {
        if (n < 0 || esp_timer_get_time() > deadline) {
            err = ESP_FAIL; /* closes the connection */
        }
    }
    return err;
}

typedef struct {
    const char *uri;
    httpd_method_t method;
    enum { OPEN, LOGIN } access; /* LOGIN: only for those who are logged in, if there is a password */
    esp_err_t (*handler)(httpd_req_t *req);
} route_t;

static const route_t ROUTES[] = {
    { "/", HTTP_GET, OPEN, get_index },
    { "/api/login", HTTP_GET, OPEN, get_login },
    { "/api/login", HTTP_POST, OPEN, post_login },
    { "/api/status", HTTP_GET, LOGIN, get_status },
    { "/api/history", HTTP_GET, LOGIN, get_history },
    { "/api/packets", HTTP_GET, LOGIN, get_packets },
    { "/api/config", HTTP_GET, LOGIN, get_config },
    { "/api/config", HTTP_POST, LOGIN, post_config },
    { "/api/wifi/scan", HTTP_POST, LOGIN, post_scan },
    { "/api/mqtt/test", HTTP_POST, LOGIN, post_mqtt_test },
    { "/api/tune", HTTP_POST, LOGIN, post_tune },
    { "/api/capture", HTTP_GET, LOGIN, capture_get },
    { "/api/capture", HTTP_POST, LOGIN, post_capture },
    { "/api/capture/signal", HTTP_GET, LOGIN, capture_get_signal },
    { "/api/restart", HTTP_POST, LOGIN, post_restart },
    { "/api/update", HTTP_POST, LOGIN, update_post },
};
#define ROUTE_COUNT (sizeof(ROUTES) / sizeof(ROUTES[0]))

static esp_err_t serve(httpd_req_t *req)
{
    const route_t *route = req->user_ctx;
    esp_err_t err;
    if (s_https && !is_secure(req) && !on_setup_network(req)) {
        err = foreign_name(req) ? refuse_name(req) : send_to_https(req);
    } else if (route->access == LOGIN && foreign_name(req)) {
        err = refuse_name(req);
    } else if (route->access == LOGIN && !logged_in(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        err = httpd_resp_sendstr(req, "Log in first");
    } else {
        network_page_opened(local_address(req));
        err = route->handler(req);
    }
    return finish(req, err);
}

/* Phones ask for a known address to see if a network has a log-in page. Being
 * sent somewhere else makes them open it. */
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code)
{
    if (on_setup_network(req)) {
        return finish(req, send_to_setup(req));
    }
    httpd_resp_set_status(req, "404 Not Found");
    return finish(req, httpd_resp_sendstr(req, "Not found"));
}

static esp_err_t add_routes(httpd_handle_t server)
{
    for (size_t i = 0; i < ROUTE_COUNT; i++) {
        const route_t *r = &ROUTES[i];
        const httpd_uri_t uri = { .uri = r->uri, .method = r->method, .handler = serve, .user_ctx = (void *)r };
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &uri), TAG, "%s", r->uri);
    }
    return httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found);
}

static esp_err_t start_https(void)
{
    /* It reports each connection, and each browser that does not know the certificate yet. */
    esp_log_level_set("esp_https_server", ESP_LOG_NONE);
    esp_log_level_set("esp-tls-mbedtls", ESP_LOG_NONE);
    httpd_ssl_config_t sc = HTTPD_SSL_CONFIG_DEFAULT();
    sc.httpd.stack_size = TLS_STACK;
    sc.httpd.core_id = 0;
    sc.httpd.max_uri_handlers = ROUTE_COUNT;
    sc.httpd.max_open_sockets = TLS_SOCKETS;
    sc.httpd.recv_wait_timeout = TLS_WAIT_S;
    sc.tls_handshake_timeout_ms = 1000 * TLS_WAIT_S - 500; /* over after the first wait, not the second */
    sc.servercert = (const uint8_t *)page_tls_certificate();
    sc.servercert_len = strlen(page_tls_certificate()) + 1;
    sc.prvtkey_pem = (const uint8_t *)page_tls_key();
    sc.prvtkey_len = strlen(page_tls_key()) + 1;
    httpd_handle_t server;
    ESP_RETURN_ON_ERROR(httpd_ssl_start(&server, &sc), TAG, "HTTPS server");
    s_https = server;
    return add_routes(server);
}

esp_err_t web_start(app_config_t *cfg)
{
    s_cfg = cfg;
    if (page_tls_certificate() && start_https() != ESP_OK) {
        if (s_https) {
            httpd_ssl_stop(s_https);
            s_https = NULL;
        }
        page_tls_failed();
    }
    /* Also with HTTPS: it leads there, and phones only open a set-up page without. */
    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.stack_size = STACK;
    hc.core_id = 0;
    hc.max_uri_handlers = ROUTE_COUNT;
    hc.lru_purge_enable = true;
    httpd_handle_t server;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &hc), TAG, "server");
    return add_routes(server);
}

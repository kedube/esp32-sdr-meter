/* SPDX-License-Identifier: Apache-2.0 */
#include "network.h"

#include <stdlib.h>
#include <string.h>
#include "bootloader_random.h"
#include "captive.h"
#include "esp_check.h"
#include "esp_eth.h"
#include "esp_eth_phy_yt8531.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/etharp.h"
#include "mdns.h"
#include "nvs.h"
#include "page_tls.h"
#include "update.h"

static const char *TAG = "network";

#define ETH_PHY_ADDR 0       /* strapped on the board */
#define ETH_PHY_RESET_GPIO 7
#define AP_DELAY_NEW_S 25    /* no Wi-Fi configured: offer set-up quickly */
#define AP_DELAY_KNOWN_S 180 /* Wi-Fi configured: probably just an outage */
#define AP_LINGER_S 60
#define SCAN_MAX 40
#define JOIN_TIMEOUT_MS 25000
#define JOIN_ATTEMPTS 3
#define TRIAL_S 300          /* for opening the web page under a new fixed address */
#define ASK_ATTEMPTS 3
#define ASK_WAIT_MS 500

static app_config_t *s_cfg;
static esp_netif_t *s_eth, *s_sta, *s_ap;
static volatile bool s_eth_up, s_sta_up, s_ap_on;
static SemaphoreHandle_t s_radio; /* held while changing the Wi-Fi mode, joining or scanning */
static volatile bool s_joining;   /* network_join() is in charge */
static const char *volatile s_wifi_problem = "";
static const char *volatile s_address_problem = "";
static char s_ap_ssid[33], s_ap_pass[13];
static char s_host_name[HOST_NAME_SIZE];

static bool wifi_configured(void)
{
    return s_cfg->wifi_ssid[0] != 0;
}

/* What routers list the board as. */
static void set_host_name(esp_netif_t *netif)
{
    if (esp_netif_set_hostname(netif, s_host_name) != ESP_OK) {
        ESP_LOGW(TAG, "could not set the host name");
    }
}

/* ----------------------------------------------------------- fixed address */

/* The connection that has a fixed address, or NULL. */
static esp_netif_t *fixed_netif(void)
{
    return !s_cfg->ip_address[0] ? NULL : s_cfg->ip_wired ? s_eth : s_sta;
}

static void use_dns(esp_netif_t *netif)
{
    esp_netif_dns_info_t dns = { .ip.type = ESP_IPADDR_TYPE_V4 };
    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton(s_cfg->ip_dns[0] ? s_cfg->ip_dns : s_cfg->ip_gateway);
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
}

/* Takes effect when `netif` connects. Does nothing if it is not the one with the fixed address. */
static void use_fixed_address(esp_netif_t *netif)
{
    if (netif != fixed_netif()) {
        return;
    }
    const esp_netif_ip_info_t ip = {
        .ip.addr = esp_ip4addr_aton(s_cfg->ip_address),
        .netmask.addr = esp_ip4addr_aton(s_cfg->ip_mask),
        .gw.addr = esp_ip4addr_aton(s_cfg->ip_gateway),
    };
    esp_err_t err = esp_netif_dhcpc_stop(netif);
    if ((err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) || esp_netif_set_ip_info(netif, &ip) != ESP_OK) {
        ESP_LOGE(TAG, "could not set the fixed address");
    }
}

typedef struct {
    esp_netif_t *netif;
    ip4_addr_t ip;
    bool found;
} ask_t;

static esp_err_t send_question(void *arg)
{
    ask_t *a = arg;
    return etharp_request(esp_netif_get_netif_impl(a->netif), &a->ip) == ERR_OK ? ESP_OK : ESP_FAIL;
}

static esp_err_t look_for_answer(void *arg)
{
    ask_t *a = arg;
    struct eth_addr *mac;
    const ip4_addr_t *ip;
    a->found = etharp_find_addr(esp_netif_get_netif_impl(a->netif), &a->ip, &mac, &ip) >= 0;
    return ESP_OK;
}

/* Whether a device has this address. All of them answer this, even if they ignore a ping. */
static bool is_used(esp_netif_t *netif, uint32_t ip)
{
    ask_t a = { .netif = netif, .ip.addr = ip };
    for (int i = 0; i < ASK_ATTEMPTS && !a.found; i++) {
        esp_netif_tcpip_exec(send_question, &a);
        vTaskDelay(pdMS_TO_TICKS(ASK_WAIT_MS));
        esp_netif_tcpip_exec(look_for_answer, &a);
    }
    return a.found;
}

const char *network_check_address(const app_config_t *next)
{
    if (!next->ip_address[0]) {
        return NULL;
    }
    if (!next->ip_wired && !next->wifi_ssid[0]) {
        return "Choose a Wi-Fi network first, or use the fixed IP address for the Ethernet cable.";
    }
    esp_netif_t *netif = next->ip_wired ? s_eth : s_sta;
    esp_netif_ip_info_t now;
    if (!(next->ip_wired ? s_eth_up : s_sta_up) || (!next->ip_wired && strcmp(next->wifi_ssid, s_cfg->wifi_ssid)) ||
            esp_netif_get_ip_info(netif, &now) != ESP_OK) {
        return NULL; /* that network cannot be asked yet */
    }
    uint32_t ip = esp_ip4addr_aton(next->ip_address), router = esp_ip4addr_aton(next->ip_gateway);
    if (((ip ^ now.ip.addr) | (router ^ now.ip.addr)) & now.netmask.addr) {
        return NULL; /* it may move to another network */
    }
    if (ip != now.ip.addr && is_used(netif, ip)) {
        return "Another device already uses this IP address. Choose a free one.";
    }
    return is_used(netif, router) ? NULL : "No router answers at the address you entered for it.";
}

void network_page_opened(uint32_t ip)
{
    if (!s_cfg->ip_trial || ip != esp_ip4addr_aton(s_cfg->ip_address)) {
        return;
    }
    app_config_edit_begin();
    if (s_cfg->ip_trial) {
        s_cfg->ip_trial = false;
        ESP_LOGI(TAG, "the page opens under %s; keeping this address", s_cfg->ip_address);
        if (app_config_save(s_cfg) != ESP_OK) {
            ESP_LOGE(TAG, "could not write the settings to flash");
        }
    }
    app_config_edit_end();
}

/* A task of its own, because writing the settings takes a larger stack. */
static void give_up_address(void *arg)
{
    app_config_edit_begin();
    if (s_cfg->ip_trial) {
        esp_netif_t *netif = fixed_netif();
        static char problem[120];
        snprintf(problem, sizeof(problem), "Nobody opened this page at %s within %d minutes, so the board got an "
                 "address from the router again.", s_cfg->ip_address, TRIAL_S / 60);
        ESP_LOGW(TAG, "%s", problem);
        s_address_problem = problem;
        app_config_lock();
        app_config_automatic_address(s_cfg);
        app_config_unlock();
        if (app_config_save(s_cfg) != ESP_OK) {
            ESP_LOGE(TAG, "could not write the settings to flash");
        }
        esp_netif_dhcpc_start(netif);
    }
    app_config_edit_end();
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------- Ethernet */

static esp_err_t start_ethernet(void)
{
    /* The default pins for the ESP32-S31 are those of this board. */
    eth_esp32_emac_config_t emac = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num = ETH_PHY_RESET_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac, &mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_yt8531(&phy_cfg);
    ESP_RETURN_ON_FALSE(mac && phy, ESP_FAIL, TAG, "Ethernet MAC/PHY");
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth;
    ESP_RETURN_ON_ERROR(esp_eth_driver_install(&cfg, &eth), TAG, "Ethernet driver");

    /* RGMII needs about 2 ns between clock and data in both directions, and
     * neither the board nor the MAC adds it. Values from Espressif's example
     * for this board. */
    yt8531_rgmii_clk_delay_config_t delay = {
        .rxc_dly_en = true, .rx_delay_sel = 0, .tx_delay_sel = 13, .tx_delay_sel_fe = 13,
    };
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth, YT8531_ETH_CMD_S_RGMII_CLK_DELAY, &delay), TAG, "RGMII delay");

    esp_netif_config_t nc = ESP_NETIF_DEFAULT_ETH();
    s_eth = esp_netif_new(&nc);
    ESP_RETURN_ON_FALSE(s_eth, ESP_ERR_NO_MEM, TAG, "Ethernet interface");
    ESP_RETURN_ON_ERROR(esp_netif_attach(s_eth, esp_eth_new_netif_glue(eth)), TAG, "Ethernet attach");
    set_host_name(s_eth);
    use_fixed_address(s_eth);
    return esp_eth_start(eth);
}

/* ------------------------------------------------------------------- Wi-Fi */

static esp_err_t set_network(const char *ssid, const char *pass)
{
    wifi_config_t wc = { 0 };
    /* These fields need no terminator when full. */
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, pass, strnlen(pass, sizeof(wc.sta.password)));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    return esp_wifi_set_config(WIFI_IF_STA, &wc);
}

static esp_err_t start_wifi(void)
{
    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_STA), TAG, "MAC");
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "SDR-Meter-%02X%02X", mac[4], mac[5]);
    s_sta = esp_netif_create_default_wifi_sta();
    s_ap = esp_netif_create_default_wifi_ap();
    set_host_name(s_sta);
    use_fixed_address(s_sta);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Wi-Fi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Wi-Fi storage");
    if (!wifi_configured()) {
        return ESP_OK; /* the radio stays off unless set-up needs it */
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Wi-Fi mode");
    ESP_RETURN_ON_ERROR(set_network(s_cfg->wifi_ssid, s_cfg->wifi_pass), TAG, "Wi-Fi config");
    return esp_wifi_start();
}

/* A random password per device, created on first start. Must run while the
 * radio is off. */
static esp_err_t load_ap_password(void)
{
    static const char ALPHABET[] = "abcdefghjkmnpqrstuvwxyz23456789";
    nvs_handle_t nvs;
    ESP_RETURN_ON_ERROR(nvs_open("sdrmeter", NVS_READWRITE, &nvs), TAG, "NVS");
    size_t len = sizeof(s_ap_pass);
    esp_err_t err = nvs_get_str(nvs, "ap_pass", s_ap_pass, &len);
    if (err != ESP_OK || strlen(s_ap_pass) != sizeof(s_ap_pass) - 1) {
        /* Without the radio, esp_random() needs another entropy source. */
        bootloader_random_enable();
        for (size_t i = 0; i < sizeof(s_ap_pass) - 1; i++) {
            s_ap_pass[i] = ALPHABET[esp_random() % (sizeof(ALPHABET) - 1)];
        }
        bootloader_random_disable();
        s_ap_pass[sizeof(s_ap_pass) - 1] = 0;
        err = nvs_set_str(nvs, "ap_pass", s_ap_pass);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
    }
    nvs_close(nvs);
    return err;
}

static void start_ap(void)
{
    wifi_config_t wc = { .ap = { .authmode = WIFI_AUTH_WPA2_PSK, .max_connection = 2, .channel = 6 } };
    wc.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    memcpy(wc.ap.ssid, s_ap_ssid, wc.ap.ssid_len);
    strcpy((char *)wc.ap.password, s_ap_pass);
    /* Always with the station side, because scanning needs it. */
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
            esp_wifi_set_config(WIFI_IF_AP, &wc) != ESP_OK ||
            (!wifi_configured() && esp_wifi_start() != ESP_OK)) {
        ESP_LOGE(TAG, "could not start the set-up access point");
        return;
    }
    s_ap_on = true;
    captive_start(&s_ap_on);
    ESP_LOGW(TAG, "==========================================================");
    ESP_LOGW(TAG, "  No network. To set up, join Wi-Fi \"%s\"", s_ap_ssid);
    ESP_LOGW(TAG, "  password: %s   then open http://" SETUP_AP_IP, s_ap_pass);
    ESP_LOGW(TAG, "==========================================================");
}

static void stop_ap(void)
{
    if (wifi_configured()) {
        esp_wifi_set_mode(WIFI_MODE_STA);
    } else {
        esp_wifi_stop();
    }
    s_ap_on = false;
    ESP_LOGI(TAG, "set-up access point off");
}

/* -------------------------------------------------------------------- scan */

/* What start_wifi() can join. */
static const char *security_name(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN:
        return "open";
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return "password";
    default:
        return "unsupported";
    }
}

/* Network names can be any bytes, but JSON has to be UTF-8. */
static bool is_utf8(const char *text)
{
    for (const uint8_t *s = (const uint8_t *)text; *s;) {
        int more = *s < 0x80 ? 0 : (*s >= 0xC2 && *s < 0xE0) ? 1 : (*s & 0xF0) == 0xE0 ? 2 : (*s >= 0xF0 && *s < 0xF5) ? 3 : -1;
        if (more < 0 || (*s == 0xE0 && s[1] < 0xA0) || (*s == 0xED && s[1] > 0x9F) ||
                (*s == 0xF0 && s[1] < 0x90) || (*s == 0xF4 && s[1] > 0x8F)) {
            return false;
        }
        for (s++; more; more--, s++) {
            if ((*s & 0xC0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

static void add_network(cJSON *list, const wifi_ap_record_t *ap)
{
    char ssid[33] = "";
    memcpy(ssid, ap->ssid, sizeof(ssid) - 1);
    if (!ssid[0] || !is_utf8(ssid)) {
        return; /* hidden, or a name the settings cannot hold */
    }
    const char *security = security_name(ap->authmode);
    cJSON *known;
    cJSON_ArrayForEach(known, list) {
        if (!strcmp(cJSON_GetObjectItem(known, "ssid")->valuestring, ssid)) {
            /* Another access point of the same network; the strongest came
             * first. An open copy must not hide that a password is needed. */
            if (!strcmp(security, "password")) {
                cJSON_ReplaceItemInObject(known, "security", cJSON_CreateString(security));
            }
            return;
        }
    }
    cJSON *o = cJSON_CreateObject();
    if (cJSON_AddStringToObject(o, "ssid", ssid) && cJSON_AddNumberToObject(o, "rssi", ap->rssi) &&
            cJSON_AddStringToObject(o, "security", security)) {
        cJSON_AddItemToArray(list, o);
    } else {
        cJSON_Delete(o);
    }
}

cJSON *network_scan(void)
{
    /* Returning to the current channel after each other one keeps the
     * connection of whoever is using the web page alive. */
    const wifi_scan_config_t cfg = {
        .scan_time = { .active = { .min = 60, .max = 100 }, .passive = 120 },
        .home_chan_dwell_time = 100,
        .max_scan_ap_num = SCAN_MAX,
    };
    cJSON *list = NULL;
    wifi_ap_record_t *found = calloc(SCAN_MAX, sizeof(*found));
    if (!found) {
        return NULL;
    }
    xSemaphoreTake(s_radio, portMAX_DELAY);
    bool radio_off = !wifi_configured() && !s_ap_on;
    esp_err_t err = ESP_OK;
    if (radio_off) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err == ESP_OK) {
            err = esp_wifi_start();
        }
    }
    if (err == ESP_OK) {
        err = esp_wifi_scan_start(&cfg, true);
        if (err == ESP_ERR_WIFI_STATE && !s_sta_up) {
            /* Busy trying to join the saved network; network_task tries again. */
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(300));
            err = esp_wifi_scan_start(&cfg, true);
        }
    }
    uint16_t count = SCAN_MAX;
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_records(&count, found);
    }
    if (radio_off) {
        esp_wifi_stop();
    }
    xSemaphoreGive(s_radio);

    if (err == ESP_OK) {
        list = cJSON_CreateArray();
        for (int i = 0; list && i < count; i++) {
            add_network(list, &found[i]);
        }
        ESP_LOGI(TAG, "scan: %u access points, %d networks", count, cJSON_GetArraySize(list));
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    }
    free(found);
    return list;
}

/* -------------------------------------------------------------------- join */

static const char WRONG_PASSWORD[] = "The Wi-Fi password is probably wrong.";

static const char *wifi_problem(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_ASSOC_LEAVE:
        return ""; /* our own doing */
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "The Wi-Fi network was not found.";
    case WIFI_REASON_AUTH_EXPIRE: /* what some access points answer */
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return WRONG_PASSWORD;
    default:
        return "The Wi-Fi network did not let the board in.";
    }
}

const char *network_join(const char *ssid, const char *pass)
{
    xSemaphoreTake(s_radio, portMAX_DELAY);
    s_joining = true;
    bool radio_off = !wifi_configured() && !s_ap_on;
    esp_err_t err = ESP_OK;
    if (radio_off) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    } else {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    s_sta_up = false;
    bool automatic = s_sta == fixed_netif() && strcmp(ssid, s_cfg->wifi_ssid);
    if (automatic) { /* the fixed address belongs to the other network */
        esp_netif_dhcpc_start(s_sta);
    }
    if (err == ESP_OK) {
        err = set_network(ssid, pass);
    }
    if (err == ESP_OK && radio_off) {
        err = esp_wifi_start();
    }
    const char *problem = "The Wi-Fi network did not answer in time.";
    int64_t deadline = esp_timer_get_time() + JOIN_TIMEOUT_MS * 1000LL;
    /* The radio already tries every access point of the network by itself, so
     * asking again does not help against a wrong password. */
    for (int i = 0; err == ESP_OK && i < JOIN_ATTEMPTS && !s_sta_up && problem != WRONG_PASSWORD; i++) {
        s_wifi_problem = "";
        err = esp_wifi_connect();
        while (err == ESP_OK && !s_sta_up && !s_wifi_problem[0] && esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (s_wifi_problem[0]) {
            problem = s_wifi_problem;
        }
    }
    if (s_sta_up) {
        problem = NULL;
    } else {
        ESP_LOGW(TAG, "%s", problem);
        if (automatic) {
            use_fixed_address(s_sta);
        }
        if (radio_off) {
            esp_wifi_stop();
        } else {
            esp_wifi_disconnect();
            if (wifi_configured()) {
                set_network(s_cfg->wifi_ssid, s_cfg->wifi_pass);
                esp_wifi_connect();
            }
        }
    }
    s_joining = false;
    xSemaphoreGive(s_radio);
    return problem;
}

/* ------------------------------------------------------------------ events */

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && (id == IP_EVENT_ETH_GOT_IP || id == IP_EVENT_STA_GOT_IP)) {
        const ip_event_got_ip_t *e = data;
        bool eth = id == IP_EVENT_ETH_GOT_IP;
        *(eth ? &s_eth_up : &s_sta_up) = true;
        if (!eth) {
            s_wifi_problem = "";
        }
        ESP_LOGI(TAG, "%s connected: open http://" IPSTR " or http://%s.local", eth ? "Ethernet" : "Wi-Fi",
                 IP2STR(&e->ip_info.ip), s_host_name);
        if (e->esp_netif == fixed_netif()) {
            use_dns(e->esp_netif); /* the other connection may have changed it */
        }
        esp_netif_sntp_start(); /* ask for the time now, not at the next retry */
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_LOST_IP) {
        s_eth_up = false;
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        s_eth_up = false;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (wifi_configured() && !s_joining) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_sta_up = false; /* network_task reconnects */
        s_wifi_problem = wifi_problem(((const wifi_event_sta_disconnected_t *)data)->reason);
    }
}

static void network_task(void *arg)
{
    int offline_s = 0, online_s = 0, trial_s = 0;
    for (int tick = 1;; tick++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        bool online = s_eth_up || s_sta_up;
        online_s = online ? online_s + 1 : 0;
        offline_s = online ? 0 : offline_s + 1;
        if (online_s == 10 || s_ap_on) {
            update_confirm(); /* whatever happens now, another update can be installed */
        }
        if (s_cfg->ip_trial && (s_cfg->ip_wired ? s_eth_up : s_sta_up) && ++trial_s == TRIAL_S &&
                xTaskCreatePinnedToCore(give_up_address, "address", 6144, NULL, 5, NULL, 0) != pdPASS) {
            trial_s -= 10; /* out of memory: later */
        }

        xSemaphoreTake(s_radio, portMAX_DELAY);
        if (wifi_configured() && !s_sta_up && tick % 10 == 0) {
            /* Scanning would disturb someone using the set-up page. */
            wifi_sta_list_t clients = { 0 };
            if (!s_ap_on || (esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num == 0)) {
                esp_wifi_connect();
            }
        }
        if (!s_ap_on && offline_s >= (wifi_configured() ? AP_DELAY_KNOWN_S : AP_DELAY_NEW_S)) {
            start_ap();
            offline_s = 0;
        } else if (s_ap_on && online_s >= AP_LINGER_S) {
            stop_ap();
        }
        xSemaphoreGive(s_radio);
    }
}

static void describe(esp_netif_t *netif, const esp_netif_ip_info_t *ip, network_status_t *out)
{
    esp_netif_dns_info_t dns;
    esp_ip4addr_ntoa(&ip->netmask, out->mask, sizeof(out->mask));
    esp_ip4addr_ntoa(&ip->gw, out->gateway, sizeof(out->gateway));
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK && dns.ip.type == ESP_IPADDR_TYPE_V4) {
        esp_ip4addr_ntoa(&dns.ip.u_addr.ip4, out->dns, sizeof(out->dns));
    }
}

void network_get_status(network_status_t *out)
{
    memset(out, 0, sizeof(*out));
    esp_netif_ip_info_t ip;
    if (s_eth_up && esp_netif_get_ip_info(s_eth, &ip) == ESP_OK) {
        esp_ip4addr_ntoa(&ip.ip, out->eth_ip, sizeof(out->eth_ip));
        describe(s_eth, &ip, out);
    }
    if (s_sta_up && esp_netif_get_ip_info(s_sta, &ip) == ESP_OK) {
        esp_ip4addr_ntoa(&ip.ip, out->wifi_ip, sizeof(out->wifi_ip));
        describe(s_sta, &ip, out);
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->wifi_rssi = ap.rssi;
        }
    }
    out->wifi_problem = s_wifi_problem;
    out->address_problem = s_address_problem;
    out->setup_ap = s_ap_on;
    strcpy(out->setup_ssid, s_ap_ssid);
    out->setup_pass = s_ap_pass;
}

esp_err_t network_start(app_config_t *cfg)
{
    s_cfg = cfg;
    app_config_host_name(cfg, s_host_name);
    s_radio = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_radio, ESP_ERR_NO_MEM, TAG, "lock");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "events");

    ESP_RETURN_ON_ERROR(load_ap_password(), TAG, "set-up password");

    /* The clock is only needed to tell when a meter was last heard. A change of
     * the server's name takes a restart, so it can stay where it is. */
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG(cfg->time_server);
    sntp.start = false;
    sntp.wait_for_sync = false;
    ESP_RETURN_ON_ERROR(esp_netif_sntp_init(&sntp), TAG, "clock");

    /* Either interface alone is enough, so carry on if one fails. */
    if (start_ethernet() != ESP_OK) {
        ESP_LOGE(TAG, "Ethernet is not available");
    }
    if (start_wifi() != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi is not available");
    }
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(s_host_name);
        mdns_instance_name_set(app_config_board_name(cfg));
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        if (page_tls_certificate()) {
            mdns_service_add(NULL, "_https", "_tcp", 443, NULL, 0);
        }
    }
    return xTaskCreatePinnedToCore(network_task, "network", 4096, NULL, 5, NULL, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

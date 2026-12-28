/* SPDX-License-Identifier: Apache-2.0 */
#include "console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "driver/uart_vfs.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/uart_ll.h"
#include "hal/usb_serial_jtag_ll.h"
#include "improv.h"
#include "network.h"
#include "web.h"

static const char *TAG = "console";

#define POLL_MS 5        /* the UART buffers 11 ms */
#define PACKET_GAP_MS 500 /* a packet that stops for longer is lost */

static app_config_t *s_cfg;

/* ----------------------------------------------------------------- output */

static void send_packet(uint8_t type, const uint8_t *data, int len)
{
    uint8_t packet[IMPROV_MAX_PACKET + 2];
    int n = improv_build(packet, type, data, len);
    /* The log normally gets a carriage return before each line feed. That would
     * damage packets, which can contain any byte. */
    fflush(stdout);
    uart_vfs_dev_port_set_tx_line_endings(CONFIG_ESP_CONSOLE_UART_NUM, ESP_LINE_ENDINGS_LF);
    usb_serial_jtag_vfs_set_tx_line_endings(ESP_LINE_ENDINGS_LF);
    write(STDOUT_FILENO, packet, n);
    fsync(STDOUT_FILENO);
    uart_vfs_dev_port_set_tx_line_endings(CONFIG_ESP_CONSOLE_UART_NUM, ESP_LINE_ENDINGS_CRLF);
    usb_serial_jtag_vfs_set_tx_line_endings(ESP_LINE_ENDINGS_CRLF);
}

static void send_byte(uint8_t type, uint8_t value)
{
    send_packet(type, &value, 1);
}

static void send_result(uint8_t command, const char *const *strings, int count)
{
    uint8_t data[255];
    int n = improv_result(data, command, strings, count);
    if (n) {
        send_packet(IMPROV_RESULT, data, n);
    }
}

/* --------------------------------------------------------------- commands */

/* Address of the web page, or false if the board is not on a network. */
static bool page_url(char url[32])
{
    network_status_t net;
    network_get_status(&net);
    const char *ip = net.wifi_ip[0] ? net.wifi_ip : net.eth_ip;
    snprintf(url, 32, "http://%s/", ip);
    return ip[0] != 0;
}

static void send_state(void)
{
    char url[32];
    bool online = page_url(url);
    send_byte(IMPROV_STATE, online ? IMPROV_ONLINE : IMPROV_READY);
    if (online) {
        send_result(IMPROV_GET_STATE, (const char *[]) { url }, 1);
    }
}

static void set_wifi(const uint8_t *data, int len)
{
    char ssid[33], pass[65], url[32];
    if (!improv_parse_wifi(data, len, ssid, pass)) {
        send_byte(IMPROV_ERROR, IMPROV_BAD_PACKET);
        return;
    }
    ESP_LOGI(TAG, "joining the Wi-Fi network chosen over USB");
    send_byte(IMPROV_STATE, IMPROV_JOINING);
    app_config_edit_begin();
    const char *problem = network_join(ssid, pass);
    if (!problem) {
        app_config_lock();
        if (!s_cfg->ip_wired && strcmp(s_cfg->wifi_ssid, ssid)) {
            app_config_automatic_address(s_cfg); /* the fixed one belonged to the other network */
        }
        strcpy(s_cfg->wifi_ssid, ssid);
        strcpy(s_cfg->wifi_pass, pass);
        app_config_unlock();
        if (app_config_save(s_cfg) != ESP_OK) {
            ESP_LOGE(TAG, "could not write the settings to flash");
        }
    }
    app_config_edit_end();
    if (problem) {
        send_byte(IMPROV_STATE, IMPROV_READY);
        send_byte(IMPROV_ERROR, IMPROV_NOT_JOINED);
        return;
    }
    page_url(url);
    send_byte(IMPROV_STATE, IMPROV_ONLINE);
    send_result(IMPROV_SET_WIFI, (const char *[]) { url }, 1);
}

static void scan(void)
{
    cJSON *list = network_scan(), *net;
    if (!list) {
        send_byte(IMPROV_ERROR, IMPROV_FAILED);
        return;
    }
    cJSON_ArrayForEach(net, list) {
        const char *security = cJSON_GetObjectItem(net, "security")->valuestring;
        if (strcmp(security, "unsupported")) {
            char rssi[8];
            snprintf(rssi, sizeof(rssi), "%d", cJSON_GetObjectItem(net, "rssi")->valueint);
            send_result(IMPROV_SCAN, (const char *[]) {
                cJSON_GetObjectItem(net, "ssid")->valuestring, rssi, strcmp(security, "open") ? "YES" : "NO"
            }, 3);
        }
    }
    cJSON_Delete(list);
    send_result(IMPROV_SCAN, NULL, 0);
}

static void on_command(const uint8_t *data, int len)
{
    if (len < 2 || data[1] != len - 2) {
        send_byte(IMPROV_ERROR, IMPROV_BAD_PACKET);
        return;
    }
    char url[32];
    switch (data[0]) {
    case IMPROV_SET_WIFI:
        set_wifi(data + 2, len - 2);
        break;
    case IMPROV_GET_STATE:
        send_state();
        break;
    case IMPROV_GET_INFO:
        /* The first two must match the installer's manifest.json. */
        send_result(IMPROV_GET_INFO, (const char *[]) {
            "SDR Meter Reader", esp_app_get_description()->version, "ESP32-S31", app_config_board_name(s_cfg)
        }, 4);
        break;
    case IMPROV_SCAN:
        scan();
        break;
    case IMPROV_GET_NETWORK: {
        bool online = page_url(url); /* 2: has Wi-Fi, 4: has Ethernet */
        send_result(IMPROV_GET_NETWORK, (const char *[]) { online ? "7" : "6", url }, online ? 2 : 1);
        break;
    }
    default:
        send_byte(IMPROV_ERROR, IMPROV_UNKNOWN_COMMAND);
    }
}

/* For those who cannot open the web page anymore. */
static void remove_login(app_config_t *cfg)
{
    cfg->page_user[0] = cfg->page_hash[0] = 0;
}

static void turn_off_https(app_config_t *cfg)
{
    cfg->https = HTTPS_OFF;
    app_config_save_pem(PEM_PAGE, ""); /* as when it is turned off on the page */
    app_config_save_pem(PEM_PAGE_KEY, "");
}

static const struct {
    const char *name, *help, *done;
    void (*change)(app_config_t *cfg);
    bool restart;
} COMMANDS[] = {
    { "reset-password", "remove the user name and password of the web page",
      "The web page opens without a login again.", remove_login, false },
    { "reset-address", "get the IP address from the router instead of using a fixed one",
      "The router gives the board its address again. Restarting.", app_config_automatic_address, true },
    { "reset-https", "open the web page without HTTPS",
      "The web page opens with http:// again. Restarting.", turn_off_https, true },
};
#define COMMAND_COUNT (sizeof(COMMANDS) / sizeof(COMMANDS[0]))

static void on_line(const char *line)
{
    for (size_t i = 0; i < COMMAND_COUNT; i++) {
        if (!strcmp(line, COMMANDS[i].name)) {
            app_config_edit_begin();
            app_config_lock();
            COMMANDS[i].change(s_cfg);
            app_config_unlock();
            bool ok = app_config_save(s_cfg) == ESP_OK;
            app_config_edit_end();
            printf("%s\n", ok ? COMMANDS[i].done : "Could not write to flash.");
            if (ok && COMMANDS[i].restart) {
                web_restart();
            }
            return;
        }
    }
    if (!strcmp(line, "help")) {
        printf("Commands:\n");
        for (size_t i = 0; i < COMMAND_COUNT; i++) {
            printf("  %-16s %s\n", COMMANDS[i].name, COMMANDS[i].help);
        }
    }
}

/* ------------------------------------------------------------------- task */

typedef struct {
    improv_reader_t reader;
    TickType_t last;
} port_t;

static void feed(port_t *port, const uint8_t *data, int n)
{
    TickType_t now = xTaskGetTickCount();
    if (n && port->reader.len >= 7 && now - port->last > pdMS_TO_TICKS(PACKET_GAP_MS) &&
            !memcmp(port->reader.buf, "IMPROV", 6)) {
        port->reader.len = 0;
    }
    if (n) {
        port->last = now;
    }
    for (int i = 0; i < n; i++) {
        const uint8_t *buf = port->reader.buf;
        switch (improv_feed(&port->reader, data[i])) {
        case IMPROV_PACKET:
            if (buf[7] == IMPROV_COMMAND) {
                on_command(buf + 9, buf[8]);
            }
            break;
        case IMPROV_BROKEN:
            send_byte(IMPROV_ERROR, IMPROV_BAD_PACKET);
            break;
        case IMPROV_LINE:
            on_line((const char *)buf);
            break;
        default:
            break;
        }
    }
}

static void console_task(void *arg)
{
    port_t *ports = arg;
    uart_dev_t *uart = UART_LL_GET_HW(CONFIG_ESP_CONSOLE_UART_NUM);
    while (true) {
        /* Read straight from the hardware: the console drivers only take input
         * from one of the two ports. */
        uint8_t data[128];
        int n = uart_ll_get_rxfifo_len(uart);
        n = n < (int)sizeof(data) ? n : (int)sizeof(data);
        uart_ll_read_rxfifo(uart, data, n);
        feed(&ports[0], data, n);
        feed(&ports[1], data, usb_serial_jtag_ll_read_rxfifo(data, 64));
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t console_start(app_config_t *cfg)
{
    s_cfg = cfg;
    port_t *ports = calloc(2, sizeof(*ports));
    return ports && xTaskCreatePinnedToCore(console_task, "console", 5120, ports, 3, NULL, 0) == pdPASS
           ? ESP_OK : ESP_ERR_NO_MEM;
}

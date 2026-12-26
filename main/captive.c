/* SPDX-License-Identifier: Apache-2.0 */
#include "captive.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network.h"

static const char *TAG = "captive";

static void dns_task(void *arg)
{
    const volatile bool *on = arg;
    /* Bound to the set-up network only: the home network has its own DNS. */
    struct sockaddr_in here = { .sin_family = AF_INET, .sin_port = htons(53) };
    here.sin_addr.s_addr = inet_addr(SETUP_AP_IP);
    const struct timeval timeout = { .tv_sec = 1 };
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    /* Fails if the previous task has not noticed yet that it was switched off
     * and on again. It then simply goes on. */
    if (s >= 0 && !bind(s, (struct sockaddr *)&here, sizeof(here)) &&
            !setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
        while (*on) {
            uint8_t msg[512];
            struct sockaddr_in from;
            socklen_t from_len = sizeof(from);
            int n = recvfrom(s, msg, sizeof(msg), 0, (struct sockaddr *)&from, &from_len);
            if (n > 0 && (n = captive_answer(msg, n, sizeof(msg), (const uint8_t *)&here.sin_addr)) > 0) {
                sendto(s, msg, n, 0, (struct sockaddr *)&from, from_len);
            }
        }
    }
    if (s >= 0) {
        close(s);
    }
    vTaskDelete(NULL);
}

void captive_start(const volatile bool *on)
{
    if (xTaskCreatePinnedToCore(dns_task, "dns", 3072, (void *)on, 4, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "out of memory; the set-up page will not open by itself");
    }
}

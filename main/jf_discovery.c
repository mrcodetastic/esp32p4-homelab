#include "jf_discovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jf_catalog.h"
#include "jf_config.h"
#include "lwip/sockets.h"
#include "net_manager.h"
#include "wifi_manager.h"

static const char *TAG = "jf_disc";

static void discovery_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(7359),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind UDP/7359 failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Jellyfin UDP/7359 auto-discovery listening");

    char rx[256];
    struct sockaddr_in cli;
    socklen_t cli_len;

    while (1) {
        cli_len = sizeof(cli);
        int len = recvfrom(sock, rx, sizeof(rx) - 1, 0, (struct sockaddr *)&cli, &cli_len);
        if (len <= 0) continue;
        rx[len] = '\0';

        if (strcasestr(rx, "who is jellyfinserver") == NULL) continue;

        net_status_t eth;
        net_manager_get_status(&eth);
        wifi_status_t wifi;
        wifi_manager_get_status(&wifi);

        const char *ip = eth.ip_str[0] ? eth.ip_str :
                         (wifi.sta_ip[0] ? wifi.sta_ip :
                          (wifi.ap_active ? wifi.ap_ip : "192.168.4.1"));

        jf_config_t *cfg = malloc(sizeof(jf_config_t));
        if (!cfg) continue;
        jf_catalog_get_config(cfg);
        uint16_t port = cfg->port ? cfg->port : CONFIG_COPYPARTY_JELLYFIN_PORT;
        const char *name = cfg->server_name[0] ? cfg->server_name : CONFIG_COPYPARTY_JELLYFIN_SERVER_NAME;

        char tx[256];
        snprintf(tx, sizeof(tx),
                 "{\"Address\":\"http://%s:%u\",\"Id\":\"%s\",\"Name\":\"%s\"}",
                 ip, (unsigned)port, cfg->server_id, name);
        free(cfg);

        sendto(sock, tx, strlen(tx), 0, (struct sockaddr *)&cli, cli_len);
    }
}

esp_err_t jf_discovery_start(void)
{
    if (xTaskCreate(discovery_task, "jf_disc", 4096, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

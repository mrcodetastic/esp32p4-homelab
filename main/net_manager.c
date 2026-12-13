#include "net_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "mdns.h"

static const char *TAG = "net_mgr";

static SemaphoreHandle_t s_lock = NULL;
static net_status_t s_status = {0};
static bool s_mdns_started = false;
static bool s_sntp_started = false;

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char buf[40];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm_now);
    ESP_LOGI(TAG, "SNTP time synchronized: %s", buf);

    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_status.sntp_synced = true;
        xSemaphoreGive(s_lock);
    }
}

static void start_mdns_once(void)
{
    if (s_mdns_started) {
        return;
    }

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return;
    }

    mdns_hostname_set(CONFIG_COPYPARTY_MDNS_HOSTNAME);
    mdns_instance_name_set(CONFIG_COPYPARTY_MDNS_INSTANCE);

    mdns_txt_item_t txt[] = {
        {"board", "esp32-p4"},
        {"path", "/"},
        {"app", "copyparty"},
    };
    err = mdns_service_add(CONFIG_COPYPARTY_MDNS_INSTANCE, "_http", "_tcp",
                           CONFIG_COPYPARTY_HTTP_PORT, txt, sizeof(txt) / sizeof(txt[0]));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_service_add failed: %s", esp_err_to_name(err));
    }

    s_mdns_started = true;
    ESP_LOGI(TAG, "mDNS active: http://%s.local:%d",
             CONFIG_COPYPARTY_MDNS_HOSTNAME, CONFIG_COPYPARTY_HTTP_PORT);
}

static void start_sntp_once(void)
{
    if (s_sntp_started) {
        return;
    }

    setenv("TZ", CONFIG_COPYPARTY_TIMEZONE, 1);
    tzset();

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_COPYPARTY_SNTP_SERVER);
    config.sync_cb = sntp_sync_cb;

    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_netif_sntp_init failed: %s", esp_err_to_name(err));
        return;
    }

    s_sntp_started = true;
    ESP_LOGI(TAG, "SNTP started (server=%s, TZ=%s)",
             CONFIG_COPYPARTY_SNTP_SERVER, CONFIG_COPYPARTY_TIMEZONE);
}

static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;
    uint8_t mac[6] = {0};

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
        esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, mac);
        ESP_LOGI(TAG, "Ethernet Link Up (%02x:%02x:%02x:%02x:%02x:%02x)",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_status.link_up = true;
            snprintf(s_status.mac_str, sizeof(s_status.mac_str),
                     "%02x:%02x:%02x:%02x:%02x:%02x",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            xSemaphoreGive(s_lock);
        }
        break;
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Ethernet Link Down");
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_status.link_up = false;
            s_status.has_ip = false;
            s_status.ip_str[0] = '\0';
            xSemaphoreGive(s_lock);
        }
        break;
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Ethernet Started");
        break;
    case ETHERNET_EVENT_STOP:
        ESP_LOGI(TAG, "Ethernet Stopped");
        break;
    default:
        break;
    }
}

static void got_ip_event_handler(void *arg, esp_event_base_t event_base,
                                 int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    (void)event_id;
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    const esp_netif_ip_info_t *ip = &event->ip_info;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_status.has_ip = true;
        snprintf(s_status.ip_str, sizeof(s_status.ip_str), IPSTR, IP2STR(&ip->ip));
        snprintf(s_status.netmask_str, sizeof(s_status.netmask_str), IPSTR, IP2STR(&ip->netmask));
        snprintf(s_status.gw_str, sizeof(s_status.gw_str), IPSTR, IP2STR(&ip->gw));
        xSemaphoreGive(s_lock);
    }

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "Ethernet IP: " IPSTR, IP2STR(&ip->ip));
    ESP_LOGI(TAG, "Netmask:     " IPSTR, IP2STR(&ip->netmask));
    ESP_LOGI(TAG, "Gateway:     " IPSTR, IP2STR(&ip->gw));
    ESP_LOGI(TAG, "Web UI:      http://" IPSTR ":%d/", IP2STR(&ip->ip), CONFIG_COPYPARTY_HTTP_PORT);
    ESP_LOGI(TAG, "mDNS:        http://%s.local:%d/",
             CONFIG_COPYPARTY_MDNS_HOSTNAME, CONFIG_COPYPARTY_HTTP_PORT);
    ESP_LOGI(TAG, "========================================");

    start_mdns_once();
    start_sntp_once();
}

esp_err_t net_manager_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    strlcpy(s_status.hostname, CONFIG_COPYPARTY_MDNS_HOSTNAME, sizeof(s_status.hostname));

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop failed");

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = CONFIG_COPYPARTY_ETH_PHY_ADDR;
    phy_config.reset_gpio_num = CONFIG_COPYPARTY_ETH_PHY_RST_GPIO;

    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_config.smi_gpio.mdc_num = CONFIG_COPYPARTY_ETH_MDC_GPIO;
    emac_config.smi_gpio.mdio_num = CONFIG_COPYPARTY_ETH_MDIO_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    ESP_RETURN_ON_FALSE(mac != NULL, ESP_FAIL, TAG, "esp_eth_mac_new_esp32 failed");

#if CONFIG_COPYPARTY_ETH_PHY_IP101
    esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_config);
#elif CONFIG_COPYPARTY_ETH_PHY_RTL8201
    esp_eth_phy_t *phy = esp_eth_phy_new_rtl8201(&phy_config);
#elif CONFIG_COPYPARTY_ETH_PHY_LAN87XX
    esp_eth_phy_t *phy = esp_eth_phy_new_lan87xx(&phy_config);
#elif CONFIG_COPYPARTY_ETH_PHY_DP83848
    esp_eth_phy_t *phy = esp_eth_phy_new_dp83848(&phy_config);
#elif CONFIG_COPYPARTY_ETH_PHY_KSZ80XX
    esp_eth_phy_t *phy = esp_eth_phy_new_ksz80xx(&phy_config);
#else
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
#endif
    ESP_RETURN_ON_FALSE(phy != NULL, ESP_FAIL, TAG, "eth phy init failed");

    esp_eth_handle_t eth_handle = NULL;
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_RETURN_ON_ERROR(esp_eth_driver_install(&eth_cfg, &eth_handle), TAG, "eth driver install failed");

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_FALSE(eth_netif != NULL, ESP_FAIL, TAG, "esp_netif_new failed");

    esp_netif_set_hostname(eth_netif, CONFIG_COPYPARTY_MDNS_HOSTNAME);

    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handle);
    ESP_RETURN_ON_ERROR(esp_netif_attach(eth_netif, glue), TAG, "esp_netif_attach failed");

    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &eth_event_handler, NULL),
                        TAG, "register ETH_EVENT failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &got_ip_event_handler, NULL),
                        TAG, "register IP_EVENT failed");

    ESP_RETURN_ON_ERROR(esp_eth_start(eth_handle), TAG, "esp_eth_start failed");
    return ESP_OK;
}

void net_manager_start_mdns(void)
{
    start_mdns_once();
}

void net_manager_start_sntp(void)
{
    start_sntp_once();
}

void net_manager_get_status(net_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_status;
        xSemaphoreGive(s_lock);
    }
}

#include <stdio.h>

#include "sdkconfig.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "adblock_dns.h"
#include "adblock_store.h"
#include "cp_config.h"
#include "http_server.h"
#include "jf_catalog.h"
#include "jf_discovery.h"
#include "jf_scraper.h"
#include "jf_server.h"
#include "net_manager.h"
#include "usb_storage.h"
#include "wifi_manager.h"

static const char *TAG = "copyparty";

static void on_usb_mount_change(bool mounted)
{
    cp_config_reload();
    if (mounted) {
        jf_catalog_trigger_scan();
#if CONFIG_COPYPARTY_ADBLOCK_ENABLE
        adblock_store_on_usb_mount();
#endif
    } else {
        jf_catalog_clear();
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    ESP_LOGI(TAG, "==========================================");
    ESP_LOGI(TAG, "  ESP32-P4-NANO Copyparty File Server");
    ESP_LOGI(TAG, "  Cores: %d | PSRAM: %.1f MB | Internal: %.0f KB",
             chip.cores,
             (double)heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / (1024.0 * 1024.0),
             (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024.0);
    ESP_LOGI(TAG, "  Wi-Fi Admin URL: %s", CONFIG_COPYPARTY_WIFI_ADMIN_URL);
    ESP_LOGI(TAG, "==========================================");

    usb_storage_register_mount_cb(on_usb_mount_change);
    ESP_ERROR_CHECK(cp_config_init());
    ESP_ERROR_CHECK(jf_catalog_init());
    ESP_ERROR_CHECK(jf_scraper_init());
#if CONFIG_COPYPARTY_ADBLOCK_ENABLE
    ESP_ERROR_CHECK(adblock_store_init());
#endif
    ESP_ERROR_CHECK(usb_storage_init());
    ESP_ERROR_CHECK(sd_storage_init());
    ESP_ERROR_CHECK(net_manager_init());

    esp_err_t wifi_err = wifi_manager_init();
    if (wifi_err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi (esp-hosted ESP32-C6) init failed (%s); continuing with Ethernet only",
                 esp_err_to_name(wifi_err));
    }

#if CONFIG_COPYPARTY_ADBLOCK_ENABLE
    ESP_ERROR_CHECK(adblock_dns_start());
#endif
    ESP_ERROR_CHECK(copyparty_httpd_start());
#if CONFIG_COPYPARTY_JELLYFIN_ENABLE
    ESP_ERROR_CHECK(jf_discovery_start());
    ESP_ERROR_CHECK(jf_server_start());
#endif
}

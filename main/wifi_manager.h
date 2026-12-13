#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi_types.h"
#include "wifi_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool initialized;
    bool configured;
    cp_wifi_mode_t mode;
    bool fallback_ap_active;
    bool sta_connected;
    bool sta_has_ip;
    int8_t sta_rssi;
    char sta_ssid[33];
    char sta_ip[20];
    bool ap_active;
    bool captive_portal_active;
    char ap_ssid[33];
    char ap_ip[20];
    uint8_t ap_clients;
} wifi_status_t;

/**
 * @brief Initialize ESP32-C6 Wi-Fi via esp-hosted SDIO, apply saved NVS config
 *        (or start first-boot Setup AP), and start optional factory-reset button monitor.
 */
esp_err_t wifi_manager_init(void);

/**
 * @brief Get live Wi-Fi runtime status (thread-safe).
 */
void wifi_manager_get_status(wifi_status_t *out);

/**
 * @brief Get current saved Wi-Fi configuration (thread-safe).
 */
void wifi_manager_get_config(cp_wifi_config_t *out);

/**
 * @brief Save new Wi-Fi configuration to NVS and apply it live.
 */
esp_err_t wifi_manager_apply_config(const cp_wifi_config_t *new_cfg);

/**
 * @brief Update admin password in NVS and memory without restarting Wi-Fi.
 */
esp_err_t wifi_manager_set_admin_password(const char *new_pass);

/**
 * @brief Reset Wi-Fi & admin password to factory defaults and launch Setup AP.
 */
esp_err_t wifi_manager_factory_reset(void);

/**
 * @brief Scan nearby Wi-Fi networks (up to max_aps).
 */
esp_err_t wifi_manager_scan(wifi_ap_record_t *out, uint16_t max_aps, uint16_t *out_count);

/**
 * @brief Check if an incoming request should be redirected by the captive portal,
 *        and if so, returns the redirect target URL (e.g. "http://192.168.4.1/wifi-admin" or "http://192.168.4.1/").
 *        Returns NULL if no captive redirect applies.
 */
const char *wifi_manager_captive_redirect_url(void);

#ifdef __cplusplus
}
#endif

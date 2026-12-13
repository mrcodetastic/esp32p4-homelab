#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CP_WIFI_MODE_SETUP_AP = 0, // Unconfigured first-boot setup AP with captive portal -> /wifi-admin
    CP_WIFI_MODE_STA      = 1, // Connect to existing Wi-Fi router (with optional fallback to Setup AP)
    CP_WIFI_MODE_AP       = 2, // Permanent Wi-Fi AP (clients connect to 192.168.4.1 / copyparty.local)
    CP_WIFI_MODE_APSTA    = 3, // Simultaneous STA + Permanent AP
    CP_WIFI_MODE_OFF      = 4, // Wi-Fi disabled (Ethernet only)
} cp_wifi_mode_t;

typedef struct {
    bool configured;
    cp_wifi_mode_t mode;
    char sta_ssid[33];
    char sta_pass[65];
    char ap_ssid[33];
    char ap_pass[65];
    uint8_t ap_channel;
    bool ap_captive;
    char admin_pass[65];
} cp_wifi_config_t;

/**
 * @brief Load Wi-Fi & admin config from NVS (fills defaults if first boot).
 */
esp_err_t wifi_config_load(cp_wifi_config_t *out);

/**
 * @brief Persist Wi-Fi & admin config to NVS.
 */
esp_err_t wifi_config_save(const cp_wifi_config_t *cfg);

/**
 * @brief Erase NVS Wi-Fi & admin config back to factory defaults.
 */
esp_err_t wifi_config_reset_defaults(cp_wifi_config_t *out);

/**
 * @brief Convert mode enum to short string ("setup_ap", "sta", "ap", "apsta", "off").
 */
const char *wifi_config_mode_to_str(cp_wifi_mode_t mode);

/**
 * @brief Parse mode string to enum. Returns false if invalid.
 */
bool wifi_config_mode_from_str(const char *s, cp_wifi_mode_t *out);

#ifdef __cplusplus
}
#endif

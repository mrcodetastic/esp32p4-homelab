#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool link_up;
    bool has_ip;
    bool sntp_synced;
    char ip_str[20];
    char netmask_str[20];
    char gw_str[20];
    char mac_str[20];
    char hostname[64];
} net_status_t;

/**
 * @brief Initialize ESP32-P4 Ethernet (EMAC + PHY), mDNS, and SNTP clock sync.
 */
esp_err_t net_manager_init(void);

/**
 * @brief Get current network, mDNS, and SNTP status (thread-safe).
 */
void net_manager_get_status(net_status_t *out);

/**
 * @brief Ensure mDNS is started (safe to call from Wi-Fi AP/STA or Ethernet).
 */
void net_manager_start_mdns(void);

/**
 * @brief Ensure SNTP clock sync is started (safe to call when Ethernet or Wi-Fi STA gets an IP).
 */
void net_manager_start_sntp(void);

#ifdef __cplusplus
}
#endif

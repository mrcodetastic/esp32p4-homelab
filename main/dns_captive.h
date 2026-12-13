#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start wildcard DNS captive portal server (UDP port 53) resolving all A queries to redirect_ip (network byte order or ipv4_addr).
 */
esp_err_t dns_captive_start(uint32_t ap_ip_nbo);

/**
 * @brief Stop DNS captive portal server if running.
 */
void dns_captive_stop(void);

/**
 * @brief Returns true if the DNS captive portal server is active.
 */
bool dns_captive_is_running(void);

#ifdef __cplusplus
}
#endif

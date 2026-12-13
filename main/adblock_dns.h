#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ADBLOCK_LOG_CAP 100

typedef struct {
    uint32_t ts_sec;
    char client_ip[16];
    char domain[96];
    char action[16]; // "BLOCKED", "CUSTOM_BLK", "ALLOWED", "CACHED", "CAPTIVE"
} adblock_log_entry_t;

typedef struct {
    uint64_t total_queries;
    uint64_t blocked_queries;
    uint64_t cached_queries;
} adblock_stats_t;

esp_err_t adblock_dns_start(void);
void adblock_dns_set_captive(bool active, uint32_t ap_ip_nbo);
bool adblock_dns_is_captive(void);

void adblock_dns_clear_cache(void);
void adblock_dns_get_stats(adblock_stats_t *out);
int adblock_dns_get_log(adblock_log_entry_t *out, int max_items);

#ifdef __cplusplus
}
#endif

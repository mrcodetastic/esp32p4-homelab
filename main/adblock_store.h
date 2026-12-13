#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ADBLOCK_MAX_LISTS   3
#define ADBLOCK_MAX_CUSTOM  128

typedef enum {
    ADBLOCK_ALLOW = 0,
    ADBLOCK_WHITELISTED,
    ADBLOCK_BLOCKED_CUSTOM,
    ADBLOCK_BLOCKED_LIST,
} adblock_verdict_t;

typedef struct {
    bool enabled;
    char dns1[20];
    char dns2[20];
    char list_urls[ADBLOCK_MAX_LISTS][256];
} adblock_config_t;

esp_err_t adblock_store_init(void);
void adblock_store_on_usb_mount(void);
void adblock_trigger_reload(void);

adblock_verdict_t adblock_check_domain(const char *domain, char *matched_rule, size_t rule_len);

void adblock_pause(uint32_t seconds);
void adblock_resume(void);
uint32_t adblock_pause_remaining_sec(void);
bool adblock_is_blocking_active(void);

void adblock_get_config(adblock_config_t *out);
esp_err_t adblock_set_config(const adblock_config_t *cfg);
esp_err_t adblock_set_enabled(bool en);

int adblock_get_custom_list(bool is_allow, char out_domains[][128], int max_items);
esp_err_t adblock_add_custom(bool is_allow, const char *domain);
esp_err_t adblock_del_custom(bool is_allow, const char *domain);

uint32_t adblock_get_domain_count(void);
bool adblock_is_downloading(void);
const char *adblock_get_last_error(void);

#ifdef __cplusplus
}
#endif

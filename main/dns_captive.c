#include "dns_captive.h"
#include "adblock_dns.h"

esp_err_t dns_captive_start(uint32_t ap_ip_nbo)
{
    adblock_dns_set_captive(true, ap_ip_nbo);
    return ESP_OK;
}

void dns_captive_stop(void)
{
    adblock_dns_set_captive(false, 0);
}

bool dns_captive_is_running(void)
{
    return adblock_dns_is_captive();
}

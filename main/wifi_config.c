#include "wifi_config.h"

#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_cfg";
static const char *NVS_NS = "cp_wifi";

static void fill_defaults(cp_wifi_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->configured = false;
    cfg->mode = CP_WIFI_MODE_SETUP_AP;
    strlcpy(cfg->ap_ssid, CONFIG_COPYPARTY_WIFI_DEFAULT_AP_SSID, sizeof(cfg->ap_ssid));
    strlcpy(cfg->ap_pass, CONFIG_COPYPARTY_WIFI_DEFAULT_AP_PASS, sizeof(cfg->ap_pass));
    cfg->ap_channel = 6;
    cfg->ap_captive = true;
    strlcpy(cfg->admin_pass, CONFIG_COPYPARTY_WIFI_ADMIN_DEFAULT_PASS, sizeof(cfg->admin_pass));
}

static void read_str(nvs_handle_t h, const char *key, char *dst, size_t dst_len)
{
    size_t len = dst_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        // Keep default already in dst
    }
}

esp_err_t wifi_config_load(cp_wifi_config_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    fill_defaults(out);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No saved Wi-Fi config in NVS; using first-boot Setup AP defaults");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    uint8_t u8 = 0;
    if (nvs_get_u8(h, "configured", &u8) == ESP_OK) {
        out->configured = (u8 != 0);
    }
    if (nvs_get_u8(h, "mode", &u8) == ESP_OK && u8 <= CP_WIFI_MODE_OFF) {
        out->mode = (cp_wifi_mode_t)u8;
    }
    if (nvs_get_u8(h, "ap_ch", &u8) == ESP_OK && u8 >= 1 && u8 <= 13) {
        out->ap_channel = u8;
    }
    if (nvs_get_u8(h, "ap_cap", &u8) == ESP_OK) {
        out->ap_captive = (u8 != 0);
    }

    read_str(h, "sta_ssid", out->sta_ssid, sizeof(out->sta_ssid));
    read_str(h, "sta_pass", out->sta_pass, sizeof(out->sta_pass));
    read_str(h, "ap_ssid",  out->ap_ssid,  sizeof(out->ap_ssid));
    read_str(h, "ap_pass",  out->ap_pass,  sizeof(out->ap_pass));
    read_str(h, "adm_pass", out->admin_pass, sizeof(out->admin_pass));

    nvs_close(h);

    if (out->ap_ssid[0] == '\0') {
        strlcpy(out->ap_ssid, CONFIG_COPYPARTY_WIFI_DEFAULT_AP_SSID, sizeof(out->ap_ssid));
    }
    if (out->admin_pass[0] == '\0') {
        strlcpy(out->admin_pass, CONFIG_COPYPARTY_WIFI_ADMIN_DEFAULT_PASS, sizeof(out->admin_pass));
    }

    return ESP_OK;
}

esp_err_t wifi_config_save(const cp_wifi_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    nvs_set_u8(h, "configured", cfg->configured ? 1 : 0);
    nvs_set_u8(h, "mode", (uint8_t)cfg->mode);
    nvs_set_u8(h, "ap_ch", (cfg->ap_channel >= 1 && cfg->ap_channel <= 13) ? cfg->ap_channel : 6);
    nvs_set_u8(h, "ap_cap", cfg->ap_captive ? 1 : 0);
    nvs_set_str(h, "sta_ssid", cfg->sta_ssid);
    nvs_set_str(h, "sta_pass", cfg->sta_pass);
    nvs_set_str(h, "ap_ssid",  cfg->ap_ssid);
    nvs_set_str(h, "ap_pass",  cfg->ap_pass);
    nvs_set_str(h, "adm_pass", cfg->admin_pass);

    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "Saved Wi-Fi config (mode=%s, configured=%d)",
             wifi_config_mode_to_str(cfg->mode), cfg->configured);
    return err;
}

esp_err_t wifi_config_reset_defaults(cp_wifi_config_t *out)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    cp_wifi_config_t def;
    fill_defaults(&def);
    if (out) {
        *out = def;
    }
    ESP_LOGW(TAG, "Wi-Fi & admin password reset to factory defaults");
    return ESP_OK;
}

const char *wifi_config_mode_to_str(cp_wifi_mode_t mode)
{
    switch (mode) {
    case CP_WIFI_MODE_SETUP_AP: return "setup_ap";
    case CP_WIFI_MODE_STA:      return "sta";
    case CP_WIFI_MODE_AP:       return "ap";
    case CP_WIFI_MODE_APSTA:    return "apsta";
    case CP_WIFI_MODE_OFF:      return "off";
    default:                    return "setup_ap";
    }
}

bool wifi_config_mode_from_str(const char *s, cp_wifi_mode_t *out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "setup_ap") == 0) { *out = CP_WIFI_MODE_SETUP_AP; return true; }
    if (strcmp(s, "sta") == 0)      { *out = CP_WIFI_MODE_STA;      return true; }
    if (strcmp(s, "ap") == 0)       { *out = CP_WIFI_MODE_AP;       return true; }
    if (strcmp(s, "apsta") == 0)    { *out = CP_WIFI_MODE_APSTA;    return true; }
    if (strcmp(s, "off") == 0)      { *out = CP_WIFI_MODE_OFF;      return true; }
    return false;
}

#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "dns_captive.h"
#include "net_manager.h"

static const char *TAG = "wifi_mgr";

static SemaphoreHandle_t s_lock = NULL;
static esp_netif_t *s_netif_sta = NULL;
static esp_netif_t *s_netif_ap = NULL;
static esp_timer_handle_t s_fallback_timer = NULL;

static cp_wifi_config_t s_cfg = {0};
static wifi_status_t s_status = {0};
static bool s_wifi_started = false;
static bool s_want_sta_reconnect = false;
static char s_redirect_url[96] = {0};

static esp_err_t apply_mode_internal(const cp_wifi_config_t *cfg, bool fallback_ap);

static void update_ap_ip_locked(void)
{
    strlcpy(s_status.ap_ip, "192.168.4.1", sizeof(s_status.ap_ip));
    if (s_netif_ap) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(s_netif_ap, &info) == ESP_OK && info.ip.addr != 0) {
            snprintf(s_status.ap_ip, sizeof(s_status.ap_ip), IPSTR, IP2STR(&info.ip));
        }
    }
}

static uint32_t get_ap_ip_nbo(void)
{
    if (s_netif_ap) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(s_netif_ap, &info) == ESP_OK && info.ip.addr != 0) {
            return info.ip.addr;
        }
    }
    return esp_ip4addr_aton("192.168.4.1");
}

static void fallback_timer_cb(void *arg)
{
    (void)arg;
    net_status_t eth;
    net_manager_get_status(&eth);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool should_fallback = (s_cfg.mode == CP_WIFI_MODE_STA) &&
                           !s_status.sta_has_ip &&
                           !eth.has_ip &&
                           !s_status.fallback_ap_active;
    cp_wifi_config_t snap = s_cfg;
    xSemaphoreGive(s_lock);

    if (should_fallback) {
        ESP_LOGW(TAG, "STA did not connect within %ds and Ethernet has no IP -> starting fallback Setup AP",
                 CONFIG_COPYPARTY_WIFI_STA_FALLBACK_SEC);
        apply_mode_internal(&snap, true);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "Wi-Fi STA started, connecting...");
            if (s_want_sta_reconnect) {
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_CONNECTED: {
            wifi_event_sta_connected_t *ev = (wifi_event_sta_connected_t *)event_data;
            ESP_LOGI(TAG, "Wi-Fi STA connected to '%.*s' (ch %d)", ev->ssid_len, ev->ssid, ev->channel);
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_status.sta_connected = true;
                xSemaphoreGive(s_lock);
            }
            break;
        }
        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)event_data;
            ESP_LOGW(TAG, "Wi-Fi STA disconnected (reason=%d)", ev->reason);
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_status.sta_connected = false;
                s_status.sta_has_ip = false;
                s_status.sta_ip[0] = '\0';
                s_status.sta_rssi = 0;
                xSemaphoreGive(s_lock);
            }
            if (s_want_sta_reconnect) {
                esp_wifi_connect();
            }
            break;
        }
        case WIFI_EVENT_AP_START:
            ESP_LOGI(TAG, "Wi-Fi AP started");
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_status.ap_active = true;
                update_ap_ip_locked();
                xSemaphoreGive(s_lock);
            }
            net_manager_start_mdns();
            break;
        case WIFI_EVENT_AP_STOP:
            ESP_LOGI(TAG, "Wi-Fi AP stopped");
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_status.ap_active = false;
                s_status.ap_clients = 0;
                xSemaphoreGive(s_lock);
            }
            break;
        case WIFI_EVENT_AP_STACONNECTED:
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_status.ap_clients++;
                xSemaphoreGive(s_lock);
            }
            ESP_LOGI(TAG, "AP client connected (total=%u)", s_status.ap_clients);
            break;
        case WIFI_EVENT_AP_STADISCONNECTED:
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (s_status.ap_clients > 0) {
                    s_status.ap_clients--;
                }
                xSemaphoreGive(s_lock);
            }
            ESP_LOGI(TAG, "AP client disconnected (total=%u)", s_status.ap_clients);
            break;
        default:
            break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        if (s_fallback_timer) {
            esp_timer_stop(s_fallback_timer);
        }

        bool was_fallback = false;
        cp_wifi_config_t snap;
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_status.sta_has_ip = true;
            snprintf(s_status.sta_ip, sizeof(s_status.sta_ip), IPSTR, IP2STR(&event->ip_info.ip));
            was_fallback = s_status.fallback_ap_active;
            snap = s_cfg;
            xSemaphoreGive(s_lock);
        }

        ESP_LOGI(TAG, "========================================");
        ESP_LOGI(TAG, "Wi-Fi STA IP: " IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Web UI:       http://" IPSTR ":%d/", IP2STR(&event->ip_info.ip), CONFIG_COPYPARTY_HTTP_PORT);
        ESP_LOGI(TAG, "Wi-Fi Admin:  http://" IPSTR ":%d%s",
                 IP2STR(&event->ip_info.ip), CONFIG_COPYPARTY_HTTP_PORT, CONFIG_COPYPARTY_WIFI_ADMIN_URL);
        ESP_LOGI(TAG, "========================================");

        net_manager_start_mdns();
        net_manager_start_sntp();

        // If we were running a temporary fallback AP in STA-only mode, shut down the fallback AP now
        if (was_fallback && snap.mode == CP_WIFI_MODE_STA) {
            ESP_LOGI(TAG, "STA connected; disabling temporary fallback Setup AP");
            apply_mode_internal(&snap, false);
        }
    }
}

static void configure_ap_params(wifi_config_t *ap_cfg, const cp_wifi_config_t *cfg, bool use_setup_defaults)
{
    memset(ap_cfg, 0, sizeof(*ap_cfg));
    const char *ssid = (use_setup_defaults || cfg->ap_ssid[0] == '\0')
                           ? CONFIG_COPYPARTY_WIFI_DEFAULT_AP_SSID
                           : cfg->ap_ssid;
    const char *pass = use_setup_defaults
                           ? CONFIG_COPYPARTY_WIFI_DEFAULT_AP_PASS
                           : cfg->ap_pass;

    strlcpy((char *)ap_cfg->ap.ssid, ssid, sizeof(ap_cfg->ap.ssid));
    ap_cfg->ap.ssid_len = (uint8_t)strlen((char *)ap_cfg->ap.ssid);
    ap_cfg->ap.channel = (cfg->ap_channel >= 1 && cfg->ap_channel <= 13) ? cfg->ap_channel : 6;
    ap_cfg->ap.max_connection = 8;

    if (strlen(pass) >= 8) {
        strlcpy((char *)ap_cfg->ap.password, pass, sizeof(ap_cfg->ap.password));
        ap_cfg->ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap_cfg->ap.password[0] = '\0';
        ap_cfg->ap.authmode = WIFI_AUTH_OPEN;
    }
}

static void configure_sta_params(wifi_config_t *sta_cfg, const cp_wifi_config_t *cfg)
{
    memset(sta_cfg, 0, sizeof(*sta_cfg));
    strlcpy((char *)sta_cfg->sta.ssid, cfg->sta_ssid, sizeof(sta_cfg->sta.ssid));
    strlcpy((char *)sta_cfg->sta.password, cfg->sta_pass, sizeof(sta_cfg->sta.password));
    sta_cfg->sta.threshold.authmode = strlen(cfg->sta_pass) > 0 ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
}

static esp_err_t apply_mode_internal(const cp_wifi_config_t *cfg, bool fallback_ap)
{
    if (s_fallback_timer) {
        esp_timer_stop(s_fallback_timer);
    }
    dns_captive_stop();
    s_want_sta_reconnect = false;

    if (s_wifi_started) {
        esp_wifi_disconnect();
        esp_wifi_stop();
        s_wifi_started = false;
    }

    cp_wifi_mode_t eff_mode = cfg->configured ? cfg->mode : CP_WIFI_MODE_SETUP_AP;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.configured = cfg->configured;
    s_status.mode = eff_mode;
    s_status.fallback_ap_active = fallback_ap;
    s_status.sta_connected = false;
    s_status.sta_has_ip = false;
    s_status.sta_ip[0] = '\0';
    s_status.ap_active = false;
    s_status.captive_portal_active = false;
    strlcpy(s_status.sta_ssid, cfg->sta_ssid, sizeof(s_status.sta_ssid));
    xSemaphoreGive(s_lock);

    if (eff_mode == CP_WIFI_MODE_OFF && !fallback_ap) {
        esp_wifi_set_mode(WIFI_MODE_NULL);
        ESP_LOGI(TAG, "Wi-Fi disabled (Ethernet-only mode)");
        return ESP_OK;
    }

    wifi_config_t sta_cfg = {0};
    wifi_config_t ap_cfg = {0};
    bool need_ap = false;
    bool need_sta = false;
    bool want_captive = false;
    bool use_setup_ap = false;

    if (eff_mode == CP_WIFI_MODE_SETUP_AP) {
        need_ap = true;
        want_captive = true;
        use_setup_ap = true;
    } else if (eff_mode == CP_WIFI_MODE_AP) {
        need_ap = true;
        want_captive = cfg->ap_captive;
    } else if (eff_mode == CP_WIFI_MODE_APSTA) {
        need_ap = true;
        need_sta = (cfg->sta_ssid[0] != '\0');
        want_captive = cfg->ap_captive;
    } else if (eff_mode == CP_WIFI_MODE_STA) {
        need_sta = (cfg->sta_ssid[0] != '\0');
        if (fallback_ap) {
            need_ap = true;
            want_captive = true;
            use_setup_ap = true;
        }
        if (!need_sta) {
            need_ap = true;
            want_captive = true;
            use_setup_ap = true;
        }
    }

    wifi_mode_t esp_mode = (need_ap && need_sta) ? WIFI_MODE_APSTA :
                           (need_ap ? WIFI_MODE_AP : WIFI_MODE_STA);

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(esp_mode), TAG, "esp_wifi_set_mode failed");

    if (need_ap) {
        configure_ap_params(&ap_cfg, cfg, use_setup_ap);
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg), TAG, "set AP config failed");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_status.ap_ssid, (char *)ap_cfg.ap.ssid, sizeof(s_status.ap_ssid));
        update_ap_ip_locked();
        xSemaphoreGive(s_lock);
    }

    if (need_sta) {
        configure_sta_params(&sta_cfg, cfg);
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg), TAG, "set STA config failed");
        s_want_sta_reconnect = true;
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    s_wifi_started = true;

    if (need_ap && want_captive) {
        if (dns_captive_start(get_ap_ip_nbo()) == ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.captive_portal_active = true;
            xSemaphoreGive(s_lock);
        }
    }

    if (eff_mode == CP_WIFI_MODE_STA && !fallback_ap && CONFIG_COPYPARTY_WIFI_STA_FALLBACK_SEC > 0 && s_fallback_timer) {
        esp_timer_start_once(s_fallback_timer, (uint64_t)CONFIG_COPYPARTY_WIFI_STA_FALLBACK_SEC * 1000000ULL);
    }

    ESP_LOGI(TAG, "Wi-Fi active: mode=%s ap=%s(%s) sta=%s captive=%d",
             wifi_config_mode_to_str(eff_mode),
             need_ap ? (char *)ap_cfg.ap.ssid : "off",
             need_ap ? s_status.ap_ip : "-",
             need_sta ? cfg->sta_ssid : "off",
             want_captive);
    return ESP_OK;
}

#if CONFIG_COPYPARTY_FACTORY_RESET_GPIO >= 0
static void factory_reset_btn_task(void *arg)
{
    (void)arg;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_COPYPARTY_FACTORY_RESET_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    int held_ms = 0;
    while (1) {
        if (gpio_get_level(CONFIG_COPYPARTY_FACTORY_RESET_GPIO) == 0) {
            held_ms += 100;
            if (held_ms >= 5000) {
                ESP_LOGW(TAG, "Factory reset button held 5s -> resetting Wi-Fi & admin password!");
                wifi_manager_factory_reset();
                held_ms = 0;
                vTaskDelay(pdMS_TO_TICKS(3000));
            }
        } else {
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
#endif

esp_err_t wifi_manager_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    wifi_config_load(&s_cfg);

    s_netif_sta = esp_netif_create_default_wifi_sta();
    s_netif_ap = esp_netif_create_default_wifi_ap();
    if (s_netif_sta) {
        esp_netif_set_hostname(s_netif_sta, CONFIG_COPYPARTY_MDNS_HOSTNAME);
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed (%s) — check ESP32-C6 SDIO connection / slave firmware",
                 esp_err_to_name(err));
        return err;
    }

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL),
                        TAG, "register WIFI_EVENT failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL),
                        TAG, "register IP_EVENT_STA_GOT_IP failed");

    const esp_timer_create_args_t targs = {
        .callback = fallback_timer_cb,
        .name = "wifi_fb",
    };
    esp_timer_create(&targs, &s_fallback_timer);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.initialized = true;
    xSemaphoreGive(s_lock);

    err = apply_mode_internal(&s_cfg, false);

#if CONFIG_COPYPARTY_FACTORY_RESET_GPIO >= 0
    xTaskCreate(factory_reset_btn_task, "rst_btn", 3072, NULL, 2, NULL);
#endif

    return err;
}

void wifi_manager_get_status(wifi_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_status.sta_connected) {
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                s_status.sta_rssi = ap.rssi;
            }
        }
        *out = s_status;
        xSemaphoreGive(s_lock);
    }
}

void wifi_manager_get_config(cp_wifi_config_t *out)
{
    if (!out) {
        return;
    }
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_cfg;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t wifi_manager_apply_config(const cp_wifi_config_t *new_cfg)
{
    if (!new_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(wifi_config_save(new_cfg), TAG, "wifi_config_save failed");

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = *new_cfg;
    xSemaphoreGive(s_lock);

    return apply_mode_internal(new_cfg, false);
}

esp_err_t wifi_manager_set_admin_password(const char *new_pass)
{
    if (!new_pass || new_pass[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_cfg.admin_pass, new_pass, sizeof(s_cfg.admin_pass));
    cp_wifi_config_t snap = s_cfg;
    xSemaphoreGive(s_lock);

    return wifi_config_save(&snap);
}

esp_err_t wifi_manager_factory_reset(void)
{
    cp_wifi_config_t def;
    wifi_config_reset_defaults(&def);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = def;
    xSemaphoreGive(s_lock);

    return apply_mode_internal(&def, false);
}

esp_err_t wifi_manager_scan(wifi_ap_record_t *out, uint16_t max_aps, uint16_t *out_count)
{
    if (!out || !out_count || max_aps == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    wifi_mode_t prev_mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&prev_mode);
    bool temp_switched = false;

    if (!s_wifi_started) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_start();
        temp_switched = true;
    } else if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        temp_switched = true;
    }

    wifi_scan_config_t scan_cfg = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err == ESP_OK) {
        uint16_t num = max_aps;
        err = esp_wifi_scan_get_ap_records(&num, out);
        if (err == ESP_OK) {
            *out_count = num;
        }
    }

    if (temp_switched) {
        if (!s_wifi_started) {
            esp_wifi_stop();
            esp_wifi_set_mode(WIFI_MODE_NULL);
        } else {
            esp_wifi_set_mode(prev_mode);
        }
    }
    return err;
}

const char *wifi_manager_captive_redirect_url(void)
{
    if (!dns_captive_is_running()) {
        return NULL;
    }

    bool goto_admin = false;
    char ap_ip[20] = "192.168.4.1";
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        goto_admin = (!s_status.configured || s_status.fallback_ap_active);
        if (s_status.ap_ip[0]) {
            strlcpy(ap_ip, s_status.ap_ip, sizeof(ap_ip));
        }
        xSemaphoreGive(s_lock);
    }

    if (goto_admin) {
        if (CONFIG_COPYPARTY_HTTP_PORT == 80) {
            snprintf(s_redirect_url, sizeof(s_redirect_url), "http://%s%s",
                     ap_ip, CONFIG_COPYPARTY_WIFI_ADMIN_URL);
        } else {
            snprintf(s_redirect_url, sizeof(s_redirect_url), "http://%s:%d%s",
                     ap_ip, CONFIG_COPYPARTY_HTTP_PORT, CONFIG_COPYPARTY_WIFI_ADMIN_URL);
        }
    } else {
        if (CONFIG_COPYPARTY_HTTP_PORT == 80) {
            snprintf(s_redirect_url, sizeof(s_redirect_url), "http://%s/", ap_ip);
        } else {
            snprintf(s_redirect_url, sizeof(s_redirect_url), "http://%s:%d/",
                     ap_ip, CONFIG_COPYPARTY_HTTP_PORT);
        }
    }
    return s_redirect_url;
}

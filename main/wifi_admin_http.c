#include "wifi_admin_http.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mime_types.h"
#include "net_manager.h"
#include "usb_storage.h"
#include "wifi_config.h"
#include "wifi_manager.h"

static const char *TAG = "wifi_adm";

#define MAX_ADMIN_SESSIONS   4
#define SESSION_TTL_US       (3600LL * 1000000LL) // 1 hour
#define LOCKOUT_FAIL_LIMIT   5
#define LOCKOUT_DURATION_US  (5LL * 1000000LL)    // 5 seconds

extern const uint8_t wifi_admin_html_gz_start[] asm("_binary_wifi_admin_html_gz_start");
extern const uint8_t wifi_admin_html_gz_end[]   asm("_binary_wifi_admin_html_gz_end");

typedef struct {
    bool active;
    char token[33];
    int64_t expires_us;
} admin_session_t;

static SemaphoreHandle_t s_auth_lock = NULL;
static admin_session_t s_sessions[MAX_ADMIN_SESSIONS] = {0};
static int s_fail_count = 0;
static int64_t s_lockout_until_us = 0;

static bool const_time_eq(const char *a, const char *b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t max_l = la > lb ? la : lb;
    uint8_t diff = (uint8_t)(la ^ lb);
    for (size_t i = 0; i < max_l; i++) {
        uint8_t ca = (i < la) ? (uint8_t)a[i] : 0;
        uint8_t cb = (i < lb) ? (uint8_t)b[i] : 0;
        diff |= (uint8_t)(ca ^ cb);
    }
    return diff == 0;
}

static esp_err_t send_json_err(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char esc[180], buf[256];
    cp_json_escape(msg, esc, sizeof(esc));
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", esc);
    return httpd_resp_sendstr(req, buf);
}

static char *read_body(httpd_req_t *req, size_t max_len)
{
    if (req->content_len <= 0 || (size_t)req->content_len > max_len) {
        return NULL;
    }
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) {
        return NULL;
    }
    int got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            return NULL;
        }
        got += r;
    }
    buf[got] = '\0';
    return buf;
}

static bool extract_cookie_token(httpd_req_t *req, char *out, size_t out_len)
{
    char cookie[512] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) != ESP_OK) {
        return false;
    }
    const char *p = strstr(cookie, "cp_admin=");
    if (!p) {
        return false;
    }
    p += 9;
    size_t i = 0;
    while (p[i] && p[i] != ';' && p[i] != ' ' && i + 1 < out_len) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return i == 32;
}

static bool is_authenticated(httpd_req_t *req)
{
    char tok[40] = {0};
    if (!extract_cookie_token(req, tok, sizeof(tok))) {
        return false;
    }
    int64_t now = esp_timer_get_time();
    bool ok = false;
    xSemaphoreTake(s_auth_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_ADMIN_SESSIONS; i++) {
        if (s_sessions[i].active && s_sessions[i].expires_us > now &&
            const_time_eq(s_sessions[i].token, tok)) {
            s_sessions[i].expires_us = now + SESSION_TTL_US;
            ok = true;
            break;
        }
    }
    xSemaphoreGive(s_auth_lock);
    return ok;
}

static void invalidate_all_sessions(void)
{
    xSemaphoreTake(s_auth_lock, portMAX_DELAY);
    memset(s_sessions, 0, sizeof(s_sessions));
    xSemaphoreGive(s_auth_lock);
}

static void generate_token(char out[33])
{
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2]     = hex[rnd[i] >> 4];
        out[i * 2 + 1] = hex[rnd[i] & 0x0F];
    }
    out[32] = '\0';
}

/* ---------- Deferred apply task so HTTP response completes before AP/STA restarts ---------- */
static void apply_config_task(void *arg)
{
    cp_wifi_config_t *cfg = (cp_wifi_config_t *)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    wifi_manager_apply_config(cfg);
    free(cfg);
    vTaskDelete(NULL);
}

static void factory_reset_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    invalidate_all_sessions();
    wifi_manager_factory_reset();
    vTaskDelete(NULL);
}

/* ---------- GET /wifi-admin (HTML UI) ---------- */
static esp_err_t wifi_admin_page_handler(httpd_req_t *req)
{
    size_t len = (size_t)(wifi_admin_html_gz_end - wifi_admin_html_gz_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)wifi_admin_html_gz_start, (ssize_t)len);
}

/* ---------- POST /api/wifi/login ---------- */
static esp_err_t wifi_login_handler(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_auth_lock, portMAX_DELAY);
    if (now < s_lockout_until_us) {
        xSemaphoreGive(s_auth_lock);
        return send_json_err(req, "429 Too Many Requests", "Too many failed attempts; wait a few seconds");
    }
    xSemaphoreGive(s_auth_lock);

    char *body = read_body(req, 512);
    if (!body) {
        return send_json_err(req, "400 Bad Request", "Invalid body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_err(req, "400 Bad Request", "Malformed JSON");
    }
    const cJSON *j_pw = cJSON_GetObjectItem(root, "password");
    if (!cJSON_IsString(j_pw)) {
        cJSON_Delete(root);
        return send_json_err(req, "400 Bad Request", "Missing password");
    }

    cp_wifi_config_t cfg;
    wifi_manager_get_config(&cfg);
    bool match = const_time_eq(j_pw->valuestring, cfg.admin_pass);
    cJSON_Delete(root);

    if (!match) {
        xSemaphoreTake(s_auth_lock, portMAX_DELAY);
        s_fail_count++;
        if (s_fail_count >= LOCKOUT_FAIL_LIMIT) {
            s_lockout_until_us = esp_timer_get_time() + LOCKOUT_DURATION_US;
            s_fail_count = 0;
        }
        xSemaphoreGive(s_auth_lock);
        return send_json_err(req, "401 Unauthorized", "Invalid password");
    }

    char token[33];
    generate_token(token);

    xSemaphoreTake(s_auth_lock, portMAX_DELAY);
    s_fail_count = 0;
    int slot = 0;
    int64_t oldest = INT64_MAX;
    for (int i = 0; i < MAX_ADMIN_SESSIONS; i++) {
        if (!s_sessions[i].active || s_sessions[i].expires_us <= now) {
            slot = i;
            break;
        }
        if (s_sessions[i].expires_us < oldest) {
            oldest = s_sessions[i].expires_us;
            slot = i;
        }
    }
    s_sessions[slot].active = true;
    strlcpy(s_sessions[slot].token, token, sizeof(s_sessions[slot].token));
    s_sessions[slot].expires_us = now + SESSION_TTL_US;
    xSemaphoreGive(s_auth_lock);

    char cookie_hdr[128];
    snprintf(cookie_hdr, sizeof(cookie_hdr), "cp_admin=%s; Path=/; HttpOnly; SameSite=Strict", token);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie_hdr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------- POST /api/wifi/logout ---------- */
static esp_err_t wifi_logout_handler(httpd_req_t *req)
{
    char tok[40] = {0};
    if (extract_cookie_token(req, tok, sizeof(tok))) {
        xSemaphoreTake(s_auth_lock, portMAX_DELAY);
        for (int i = 0; i < MAX_ADMIN_SESSIONS; i++) {
            if (s_sessions[i].active && const_time_eq(s_sessions[i].token, tok)) {
                s_sessions[i].active = false;
            }
        }
        xSemaphoreGive(s_auth_lock);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", "cp_admin=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------- GET /api/wifi/config (Authenticated) ---------- */
static esp_err_t wifi_get_config_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }

    cp_wifi_config_t cfg;
    wifi_manager_get_config(&cfg);
    wifi_status_t st;
    wifi_manager_get_status(&st);
    net_status_t eth;
    net_manager_get_status(&eth);

    char esc_sta[80], esc_ap[80], esc_url[80];
    cp_json_escape(cfg.sta_ssid, esc_sta, sizeof(esc_sta));
    cp_json_escape(cfg.ap_ssid, esc_ap, sizeof(esc_ap));
    cp_json_escape(CONFIG_COPYPARTY_WIFI_ADMIN_URL, esc_url, sizeof(esc_url));

    bool is_default_pw = const_time_eq(cfg.admin_pass, CONFIG_COPYPARTY_WIFI_ADMIN_DEFAULT_PASS);

    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{"
             "\"ok\":true,"
             "\"configured\":%s,"
             "\"default_password\":%s,"
             "\"admin_url\":\"%s\","
             "\"config\":{"
               "\"mode\":\"%s\","
               "\"sta_ssid\":\"%s\","
               "\"has_sta_pass\":%s,"
               "\"ap_ssid\":\"%s\","
               "\"has_ap_pass\":%s,"
               "\"ap_channel\":%u,"
               "\"ap_captive\":%s"
             "},"
             "\"status\":{"
               "\"wifi_initialized\":%s,"
               "\"fallback_ap\":%s,"
               "\"sta_connected\":%s,"
               "\"sta_ip\":\"%s\","
               "\"sta_rssi\":%d,"
               "\"ap_active\":%s,"
               "\"ap_ip\":\"%s\","
               "\"ap_clients\":%u,"
               "\"captive_active\":%s,"
               "\"eth_link\":%s,"
               "\"eth_ip\":\"%s\""
             "}"
             "}",
             cfg.configured ? "true" : "false",
             is_default_pw ? "true" : "false",
             esc_url,
             wifi_config_mode_to_str(cfg.mode),
             esc_sta,
             cfg.sta_pass[0] ? "true" : "false",
             esc_ap,
             cfg.ap_pass[0] ? "true" : "false",
             cfg.ap_channel,
             cfg.ap_captive ? "true" : "false",
             st.initialized ? "true" : "false",
             st.fallback_ap_active ? "true" : "false",
             st.sta_connected ? "true" : "false",
             st.sta_ip,
             (int)st.sta_rssi,
             st.ap_active ? "true" : "false",
             st.ap_ip,
             (unsigned)st.ap_clients,
             st.captive_portal_active ? "true" : "false",
             eth.link_up ? "true" : "false",
             eth.ip_str);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

/* ---------- GET /api/wifi/scan (Authenticated) ---------- */
static esp_err_t wifi_scan_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }

    const uint16_t max_aps = 20;
    wifi_ap_record_t *recs = calloc(max_aps, sizeof(wifi_ap_record_t));
    if (!recs) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }

    uint16_t count = 0;
    esp_err_t err = wifi_manager_scan(recs, max_aps, &count);
    if (err != ESP_OK) {
        free(recs);
        return send_json_err(req, "500 Internal Server Error", "Wi-Fi scan failed");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"networks\":[");

    bool first = true;
    for (uint16_t i = 0; i < count; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        char esc[96], item[192];
        cp_json_escape((const char *)recs[i].ssid, esc, sizeof(esc));
        snprintf(item, sizeof(item),
                 "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"open\":%s}",
                 first ? "" : ",",
                 esc,
                 (int)recs[i].rssi,
                 (unsigned)recs[i].primary,
                 (recs[i].authmode == WIFI_AUTH_OPEN) ? "true" : "false");
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }

    free(recs);
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

/* ---------- POST /api/wifi/save (Authenticated) ---------- */
static esp_err_t wifi_save_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }

    char *body = read_body(req, 2048);
    if (!body) {
        return send_json_err(req, "400 Bad Request", "Invalid body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_err(req, "400 Bad Request", "Malformed JSON");
    }

    cp_wifi_config_t cfg;
    wifi_manager_get_config(&cfg);

    const cJSON *j_mode = cJSON_GetObjectItem(root, "mode");
    if (cJSON_IsString(j_mode)) {
        cp_wifi_mode_t m;
        if (!wifi_config_mode_from_str(j_mode->valuestring, &m)) {
            cJSON_Delete(root);
            return send_json_err(req, "400 Bad Request", "Invalid Wi-Fi mode");
        }
        cfg.mode = m;
    }

    const cJSON *j_sta_ssid = cJSON_GetObjectItem(root, "sta_ssid");
    if (cJSON_IsString(j_sta_ssid)) {
        strlcpy(cfg.sta_ssid, j_sta_ssid->valuestring, sizeof(cfg.sta_ssid));
    }
    const cJSON *j_sta_pass = cJSON_GetObjectItem(root, "sta_pass");
    if (cJSON_IsString(j_sta_pass) && j_sta_pass->valuestring[0] != '\0') {
        strlcpy(cfg.sta_pass, j_sta_pass->valuestring, sizeof(cfg.sta_pass));
    }
    const cJSON *j_clr_sta = cJSON_GetObjectItem(root, "clear_sta_pass");
    if (cJSON_IsTrue(j_clr_sta)) {
        cfg.sta_pass[0] = '\0';
    }

    const cJSON *j_ap_ssid = cJSON_GetObjectItem(root, "ap_ssid");
    if (cJSON_IsString(j_ap_ssid) && j_ap_ssid->valuestring[0] != '\0') {
        strlcpy(cfg.ap_ssid, j_ap_ssid->valuestring, sizeof(cfg.ap_ssid));
    }
    const cJSON *j_ap_pass = cJSON_GetObjectItem(root, "ap_pass");
    if (cJSON_IsString(j_ap_pass) && j_ap_pass->valuestring[0] != '\0') {
        if (strlen(j_ap_pass->valuestring) < 8) {
            cJSON_Delete(root);
            return send_json_err(req, "400 Bad Request", "AP password must be at least 8 characters (or clear for Open AP)");
        }
        strlcpy(cfg.ap_pass, j_ap_pass->valuestring, sizeof(cfg.ap_pass));
    }
    const cJSON *j_clr_ap = cJSON_GetObjectItem(root, "clear_ap_pass");
    if (cJSON_IsTrue(j_clr_ap)) {
        cfg.ap_pass[0] = '\0';
    }

    const cJSON *j_ap_ch = cJSON_GetObjectItem(root, "ap_channel");
    if (cJSON_IsNumber(j_ap_ch)) {
        int ch = j_ap_ch->valueint;
        if (ch >= 1 && ch <= 13) {
            cfg.ap_channel = (uint8_t)ch;
        }
    }
    const cJSON *j_ap_cap = cJSON_GetObjectItem(root, "ap_captive");
    if (cJSON_IsBool(j_ap_cap)) {
        cfg.ap_captive = cJSON_IsTrue(j_ap_cap);
    }

    cJSON_Delete(root);

    if ((cfg.mode == CP_WIFI_MODE_STA || cfg.mode == CP_WIFI_MODE_APSTA) && cfg.sta_ssid[0] == '\0') {
        return send_json_err(req, "400 Bad Request", "STA SSID is required for STA / AP+STA mode");
    }

    cfg.configured = (cfg.mode != CP_WIFI_MODE_SETUP_AP);

    cp_wifi_config_t *copy = malloc(sizeof(cp_wifi_config_t));
    if (!copy) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    *copy = cfg;
    xTaskCreate(apply_config_task, "wifi_apply", 4096, copy, 4, NULL);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"applying\":true}");
}

/* ---------- POST /api/wifi/password (Authenticated) ---------- */
static esp_err_t wifi_password_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }

    char *body = read_body(req, 1024);
    if (!body) {
        return send_json_err(req, "400 Bad Request", "Invalid body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_err(req, "400 Bad Request", "Malformed JSON");
    }

    const cJSON *j_cur = cJSON_GetObjectItem(root, "current_password");
    const cJSON *j_new = cJSON_GetObjectItem(root, "new_password");
    if (!cJSON_IsString(j_cur) || !cJSON_IsString(j_new)) {
        cJSON_Delete(root);
        return send_json_err(req, "400 Bad Request", "Missing current_password or new_password");
    }
    if (strlen(j_new->valuestring) < 4) {
        cJSON_Delete(root);
        return send_json_err(req, "400 Bad Request", "New password must be at least 4 characters");
    }

    cp_wifi_config_t cfg;
    wifi_manager_get_config(&cfg);
    if (!const_time_eq(j_cur->valuestring, cfg.admin_pass)) {
        cJSON_Delete(root);
        return send_json_err(req, "403 Forbidden", "Current password is incorrect");
    }

    esp_err_t err = wifi_manager_set_admin_password(j_new->valuestring);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_json_err(req, "500 Internal Server Error", "Failed to save password");
    }
    invalidate_all_sessions();
    httpd_resp_set_hdr(req, "Set-Cookie", "cp_admin=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"relogin\":true}");
}

/* ---------- POST /api/wifi/reset (Authenticated) ---------- */
static esp_err_t wifi_reset_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }
    xTaskCreate(factory_reset_task, "wifi_rst", 4096, NULL, 4, NULL);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"resetting\":true}");
}

/* ---------- GET /api/admin/volumes (Authenticated) ---------- */
static esp_err_t admin_volumes_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }
    storage_vol_info_t vols[6];
    int n = storage_get_all_volumes(vols, 6, true);
    char cfg_vol[16] = {0};
    storage_get_config_vol_name(cfg_vol, sizeof(cfg_vol));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "config_vol", cfg_vol);
    cJSON *arr = cJSON_AddArrayToObject(root, "volumes");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", vols[i].mount_name);
        cJSON_AddBoolToObject(o, "is_sd", vols[i].is_sd);
        cJSON_AddBoolToObject(o, "mounted", vols[i].mounted);
        cJSON_AddBoolToObject(o, "ejected", vols[i].ejected);
        cJSON_AddStringToObject(o, "label", vols[i].label);
        cJSON_AddStringToObject(o, "fs_type", vols[i].fs_type);
        cJSON_AddStringToObject(o, "product", vols[i].product);
        cJSON_AddNumberToObject(o, "total_bytes", (double)vols[i].total_bytes);
        cJSON_AddNumberToObject(o, "free_bytes", (double)vols[i].free_bytes);
        cJSON_AddItemToArray(arr, o);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_sendstr(req, json);
    free(json);
    return r;
}

/* ---------- POST /api/admin/eject (Authenticated) ---------- */
static esp_err_t admin_eject_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }
    char *body = read_body(req, 256);
    if (!body) {
        return send_json_err(req, "400 Bad Request", "Invalid request body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    cJSON *j_vol = root ? cJSON_GetObjectItem(root, "volume") : NULL;
    if (!cJSON_IsString(j_vol) || !j_vol->valuestring[0]) {
        cJSON_Delete(root);
        return send_json_err(req, "400 Bad Request", "Missing volume name");
    }
    char vol[16];
    strlcpy(vol, j_vol->valuestring, sizeof(vol));
    cJSON_Delete(root);

    esp_err_t err = storage_eject_volume(vol);
    if (err != ESP_OK) {
        return send_json_err(req, "400 Bad Request", "Failed to eject volume");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------- POST /api/admin/remount (Authenticated) ---------- */
static esp_err_t admin_remount_handler(httpd_req_t *req)
{
    if (!is_authenticated(req)) {
        return send_json_err(req, "401 Unauthorized", "Authentication required");
    }
    char *body = read_body(req, 256);
    if (!body) {
        return send_json_err(req, "400 Bad Request", "Invalid request body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    cJSON *j_vol = root ? cJSON_GetObjectItem(root, "volume") : NULL;
    if (!cJSON_IsString(j_vol) || !j_vol->valuestring[0]) {
        cJSON_Delete(root);
        return send_json_err(req, "400 Bad Request", "Missing volume name");
    }
    char vol[16];
    strlcpy(vol, j_vol->valuestring, sizeof(vol));
    cJSON_Delete(root);

    esp_err_t err = storage_remount_volume(vol);
    if (err != ESP_OK) {
        return send_json_err(req, "400 Bad Request", "Failed to remount volume (is card/drive inserted?)");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t wifi_admin_register_handlers(httpd_handle_t server)
{
    s_auth_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_auth_lock != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    const httpd_uri_t routes[] = {
        { .uri = CONFIG_COPYPARTY_WIFI_ADMIN_URL, .method = HTTP_GET,  .handler = wifi_admin_page_handler },
        { .uri = "/api/wifi/login",               .method = HTTP_POST, .handler = wifi_login_handler },
        { .uri = "/api/wifi/logout",              .method = HTTP_POST, .handler = wifi_logout_handler },
        { .uri = "/api/wifi/config",              .method = HTTP_GET,  .handler = wifi_get_config_handler },
        { .uri = "/api/wifi/scan",                .method = HTTP_GET,  .handler = wifi_scan_handler },
        { .uri = "/api/wifi/save",                .method = HTTP_POST, .handler = wifi_save_handler },
        { .uri = "/api/wifi/password",            .method = HTTP_POST, .handler = wifi_password_handler },
        { .uri = "/api/wifi/reset",               .method = HTTP_POST, .handler = wifi_reset_handler },
        { .uri = "/api/admin/volumes",            .method = HTTP_GET,  .handler = admin_volumes_handler },
        { .uri = "/api/admin/eject",              .method = HTTP_POST, .handler = admin_eject_handler },
        { .uri = "/api/admin/remount",            .method = HTTP_POST, .handler = admin_remount_handler },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]), TAG,
                            "register %s failed", routes[i].uri);
    }

    ESP_LOGI(TAG, "Secured Wi-Fi Admin UI registered at %s", CONFIG_COPYPARTY_WIFI_ADMIN_URL);
    return ESP_OK;
}

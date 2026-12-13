#include "adblock_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_log.h"
#include "adblock_dns.h"
#include "adblock_store.h"
#include "mime_types.h"

static const char *TAG = "ab_http";

extern const uint8_t adblock_html_gz_start[] asm("_binary_adblock_html_gz_start");
extern const uint8_t adblock_html_gz_end[]   asm("_binary_adblock_html_gz_end");

static esp_err_t send_json(httpd_req_t *req, cJSON *obj)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!txt) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    free(txt);
    return err;
}

static char *read_body(httpd_req_t *req, size_t max_len)
{
    if (req->content_len <= 0 || (size_t)req->content_len > max_len) return NULL;
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) return NULL;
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

static esp_err_t adblock_page_handler(httpd_req_t *req)
{
    size_t len = (size_t)(adblock_html_gz_end - adblock_html_gz_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)adblock_html_gz_start, (ssize_t)len);
}

static esp_err_t adblock_status_handler(httpd_req_t *req)
{
    adblock_config_t cfg;
    adblock_get_config(&cfg);
    adblock_stats_t st;
    adblock_dns_get_stats(&st);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "enabled", cfg.enabled);
    cJSON_AddBoolToObject(o, "blocking_active", adblock_is_blocking_active());
    cJSON_AddNumberToObject(o, "pause_remaining_s", adblock_pause_remaining_sec());
    cJSON_AddNumberToObject(o, "total_queries", (double)st.total_queries);
    cJSON_AddNumberToObject(o, "blocked_queries", (double)st.blocked_queries);
    cJSON_AddNumberToObject(o, "cached_queries", (double)st.cached_queries);
    cJSON_AddNumberToObject(o, "domain_count", adblock_get_domain_count());
    cJSON_AddBoolToObject(o, "downloading", adblock_is_downloading());
    cJSON_AddStringToObject(o, "last_error", adblock_get_last_error());
    cJSON_AddStringToObject(o, "dns1", cfg.dns1);
    cJSON_AddStringToObject(o, "dns2", cfg.dns2);

    cJSON *urls = cJSON_AddArrayToObject(o, "list_urls");
    for (int i = 0; i < ADBLOCK_MAX_LISTS; i++) {
        cJSON_AddItemToArray(urls, cJSON_CreateString(cfg.list_urls[i]));
    }

    char (*tmp)[128] = malloc(ADBLOCK_MAX_CUSTOM * 128);
    if (tmp) {
        cJSON *bl = cJSON_AddArrayToObject(o, "blacklist");
        int n = adblock_get_custom_list(false, tmp, ADBLOCK_MAX_CUSTOM);
        for (int i = 0; i < n; i++) cJSON_AddItemToArray(bl, cJSON_CreateString(tmp[i]));

        cJSON *wl = cJSON_AddArrayToObject(o, "whitelist");
        n = adblock_get_custom_list(true, tmp, ADBLOCK_MAX_CUSTOM);
        for (int i = 0; i < n; i++) cJSON_AddItemToArray(wl, cJSON_CreateString(tmp[i]));
        free(tmp);
    }

    return send_json(req, o);
}

static esp_err_t adblock_log_handler(httpd_req_t *req)
{
    adblock_log_entry_t *entries = malloc(ADBLOCK_LOG_CAP * sizeof(adblock_log_entry_t));
    if (!entries) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    int n = adblock_dns_get_log(entries, ADBLOCK_LOG_CAP);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(o, "entries");
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "ts", entries[i].ts_sec);
        cJSON_AddStringToObject(e, "ip", entries[i].client_ip);
        cJSON_AddStringToObject(e, "domain", entries[i].domain);
        cJSON_AddStringToObject(e, "action", entries[i].action);
        cJSON_AddItemToArray(arr, e);
    }
    free(entries);
    return send_json(req, o);
}

static esp_err_t adblock_check_handler(httpd_req_t *req)
{
    char query[192] = {0}, dom[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        !cp_query_get_param(query, "domain", dom, sizeof(dom))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing domain");
    }

    char matched[128] = {0};
    adblock_verdict_t v = adblock_check_domain(dom, matched, sizeof(matched));
    const char *st_str = (v == ADBLOCK_WHITELISTED) ? "whitelisted" :
                         (v == ADBLOCK_BLOCKED_CUSTOM) ? "blocked_custom" :
                         (v == ADBLOCK_BLOCKED_LIST) ? "blocked_list" : "allowed";

    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddStringToObject(o, "domain", dom);
    cJSON_AddStringToObject(o, "status", st_str);
    cJSON_AddStringToObject(o, "matched", matched);
    return send_json(req, o);
}

static esp_err_t adblock_control_handler(httpd_req_t *req)
{
    char hdr[16] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-AdBlocker", hdr, sizeof(hdr)) != ESP_OK || strcmp(hdr, "1") != 0) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Missing X-AdBlocker: 1 header");
    }

    char *body = read_body(req, 2048);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Malformed JSON");

    const char *act = cJSON_GetStringValue(cJSON_GetObjectItem(root, "action"));
    if (!act) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing action");
    }

    if (strcmp(act, "enable") == 0) {
        adblock_set_enabled(true);
    } else if (strcmp(act, "disable") == 0) {
        adblock_set_enabled(false);
    } else if (strcmp(act, "pause") == 0) {
        const cJSON *jsec = cJSON_GetObjectItem(root, "seconds");
        uint32_t sec = cJSON_IsNumber(jsec) ? (uint32_t)jsec->valueint : 300;
        adblock_pause(sec);
    } else if (strcmp(act, "resume") == 0) {
        adblock_resume();
    } else if (strcmp(act, "reload") == 0) {
        adblock_trigger_reload();
    } else if (strcmp(act, "clear_cache") == 0) {
        adblock_dns_clear_cache();
    } else if (strcmp(act, "add_block") == 0) {
        const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(root, "domain"));
        if (d) adblock_add_custom(false, d);
    } else if (strcmp(act, "del_block") == 0) {
        const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(root, "domain"));
        if (d) adblock_del_custom(false, d);
    } else if (strcmp(act, "add_allow") == 0) {
        const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(root, "domain"));
        if (d) adblock_add_custom(true, d);
    } else if (strcmp(act, "del_allow") == 0) {
        const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(root, "domain"));
        if (d) adblock_del_custom(true, d);
    } else if (strcmp(act, "save_config") == 0) {
        adblock_config_t cfg;
        adblock_get_config(&cfg);
        const char *d1 = cJSON_GetStringValue(cJSON_GetObjectItem(root, "dns1"));
        const char *d2 = cJSON_GetStringValue(cJSON_GetObjectItem(root, "dns2"));
        if (d1 && d1[0]) strlcpy(cfg.dns1, d1, sizeof(cfg.dns1));
        if (d2 && d2[0]) strlcpy(cfg.dns2, d2, sizeof(cfg.dns2));
        const cJSON *jurls = cJSON_GetObjectItem(root, "list_urls");
        if (cJSON_IsArray(jurls)) {
            for (int i = 0; i < ADBLOCK_MAX_LISTS; i++) {
                const cJSON *it = cJSON_GetArrayItem(jurls, i);
                if (cJSON_IsString(it)) strlcpy(cfg.list_urls[i], it->valuestring, sizeof(cfg.list_urls[i]));
            }
        }
        adblock_set_config(&cfg);
    }

    cJSON_Delete(root);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

esp_err_t adblock_http_register_handlers(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = CONFIG_COPYPARTY_ADBLOCK_URL, .method = HTTP_GET,  .handler = adblock_page_handler },
        { .uri = "/api/adblock/status",        .method = HTTP_GET,  .handler = adblock_status_handler },
        { .uri = "/api/adblock/log",           .method = HTTP_GET,  .handler = adblock_log_handler },
        { .uri = "/api/adblock/check",         .method = HTTP_GET,  .handler = adblock_check_handler },
        { .uri = "/api/adblock/control",       .method = HTTP_POST, .handler = adblock_control_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]), TAG, "register %s failed", routes[i].uri);
    }
    ESP_LOGI(TAG, "AdBlocker UI registered at %s", CONFIG_COPYPARTY_ADBLOCK_URL);
    return ESP_OK;
}

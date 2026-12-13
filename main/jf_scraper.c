#include "jf_scraper.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "jf_catalog.h"
#include "jf_config.h"
#include "net_manager.h"
#include "usb_storage.h"
#include "wifi_manager.h"

static const char *TAG = "jf_scrape";

static SemaphoreHandle_t s_wake = NULL;
static volatile bool s_active = false;

static void url_encode(const char *src, char *dst, size_t dst_len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t di = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && di + 4 < dst_len; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.') {
            dst[di++] = (char)*p;
        } else if (*p == ' ') {
            dst[di++] = '+';
        } else {
            dst[di++] = '%';
            dst[di++] = hex[*p >> 4];
            dst[di++] = hex[*p & 0x0F];
        }
    }
    dst[di] = '\0';
}

static char *http_get_json(const char *url)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return NULL;

    if (esp_http_client_open(cli, 0) != ESP_OK) {
        esp_http_client_cleanup(cli);
        return NULL;
    }
    int clen = esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    if (status != 200 || clen > 65536) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return NULL;
    }

    size_t cap = (clen > 0) ? (size_t)clen : 16384;
    char *buf = malloc(cap + 1);
    if (!buf) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return NULL;
    }

    size_t total = 0;
    while (total < cap) {
        int r = esp_http_client_read(cli, buf + total, (int)(cap - total));
        if (r <= 0) break;
        total += (size_t)r;
    }
    buf[total] = '\0';
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return buf;
}

static bool http_download_to_file(const char *url, const char *ff_path)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;

    if (esp_http_client_open(cli, 0) != ESP_OK) {
        esp_http_client_cleanup(cli);
        return false;
    }
    esp_http_client_fetch_headers(cli);
    if (esp_http_client_get_status_code(cli) != 200) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return false;
    }

    FIL *fp = malloc(sizeof(FIL));
    uint8_t *buf = malloc(4096);
    if (!fp || !buf || f_open(fp, ff_path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
        free(fp);
        free(buf);
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return false;
    }

    bool ok = true;
    int total = 0;
    while (1) {
        int r = esp_http_client_read(cli, (char *)buf, 4096);
        if (r < 0) { ok = false; break; }
        if (r == 0) break;
        UINT bw = 0;
        if (f_write(fp, buf, (UINT)r, &bw) != FR_OK || bw != (UINT)r) {
            ok = false;
            break;
        }
        total += r;
    }
    f_close(fp);
    free(fp);
    free(buf);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (!ok || total == 0) {
        f_unlink(ff_path);
        return false;
    }
    return true;
}

static bool has_internet(void)
{
    net_status_t eth;
    net_manager_get_status(&eth);
    if (eth.has_ip) return true;
    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);
    return wifi.sta_has_ip;
}

static void scrape_item_tmdb(const jf_item_t *it, const char *api_key)
{
    char q[256], url[512];
    url_encode(it->name, q, sizeof(q));
    if (it->type == JF_ITEM_SERIES) {
        snprintf(url, sizeof(url), "https://api.themoviedb.org/3/search/tv?api_key=%s&query=%s", api_key, q);
    } else if (it->year > 0) {
        snprintf(url, sizeof(url), "https://api.themoviedb.org/3/search/movie?api_key=%s&query=%s&year=%u",
                 api_key, q, it->year);
    } else {
        snprintf(url, sizeof(url), "https://api.themoviedb.org/3/search/movie?api_key=%s&query=%s", api_key, q);
    }

    char *json = http_get_json(url);
    if (!json) {
        jf_catalog_set_scraped(it->id, NULL, 0, 0.0f, false, false);
        return;
    }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!root) {
        jf_catalog_set_scraped(it->id, NULL, 0, 0.0f, false, false);
        return;
    }

    const cJSON *res = cJSON_GetObjectItem(root, "results");
    const cJSON *first = cJSON_IsArray(res) ? cJSON_GetArrayItem(res, 0) : NULL;
    if (!first) {
        cJSON_Delete(root);
        jf_catalog_set_scraped(it->id, NULL, 0, 0.0f, false, false);
        return;
    }

    const cJSON *j_ov = cJSON_GetObjectItem(first, "overview");
    const cJSON *j_rt = cJSON_GetObjectItem(first, "vote_average");
    const cJSON *j_pp = cJSON_GetObjectItem(first, "poster_path");
    const cJSON *j_bp = cJSON_GetObjectItem(first, "backdrop_path");

    bool got_p = false, got_b = false;
    if (cJSON_IsString(j_pp) && j_pp->valuestring[0]) {
        char img_url[256], dst[128];
        snprintf(img_url, sizeof(img_url), "https://image.tmdb.org/t/p/w342%s", j_pp->valuestring);
        snprintf(dst, sizeof(dst), "%u:/cache/images/%s_primary.jpg", (unsigned)it->vol_pdrv, it->id);
        got_p = http_download_to_file(img_url, dst);
    }
    if (cJSON_IsString(j_bp) && j_bp->valuestring[0]) {
        char img_url[256], dst[128];
        snprintf(img_url, sizeof(img_url), "https://image.tmdb.org/t/p/w780%s", j_bp->valuestring);
        snprintf(dst, sizeof(dst), "%u:/cache/images/%s_backdrop.jpg", (unsigned)it->vol_pdrv, it->id);
        got_b = http_download_to_file(img_url, dst);
    }

    jf_catalog_set_scraped(it->id,
                           cJSON_IsString(j_ov) ? j_ov->valuestring : NULL,
                           0,
                           cJSON_IsNumber(j_rt) ? (float)j_rt->valuedouble : 0.0f,
                           got_p, got_b);
    cJSON_Delete(root);
}

static void scrape_tv_tvmaze(const jf_item_t *it)
{
    char q[256], url[384];
    url_encode(it->name, q, sizeof(q));
    snprintf(url, sizeof(url), "https://api.tvmaze.com/singlesearch/shows?q=%s", q);

    char *json = http_get_json(url);
    if (!json) {
        jf_catalog_set_scraped(it->id, NULL, 0, 0.0f, false, false);
        return;
    }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!root) {
        jf_catalog_set_scraped(it->id, NULL, 0, 0.0f, false, false);
        return;
    }

    const cJSON *j_img = cJSON_GetObjectItem(root, "image");
    const cJSON *j_med = j_img ? cJSON_GetObjectItem(j_img, "medium") : NULL;
    bool got_p = false;
    if (cJSON_IsString(j_med) && j_med->valuestring[0]) {
        char dst[128];
        snprintf(dst, sizeof(dst), "%u:/cache/images/%s_primary.jpg", (unsigned)it->vol_pdrv, it->id);
        got_p = http_download_to_file(j_med->valuestring, dst);
    }

    const cJSON *j_sum = cJSON_GetObjectItem(root, "summary");
    jf_catalog_set_scraped(it->id, cJSON_IsString(j_sum) ? j_sum->valuestring : NULL,
                           0, 0.0f, got_p, false);
    cJSON_Delete(root);
}

static void scraper_task(void *arg)
{
    (void)arg;
    while (1) {
        xSemaphoreTake(s_wake, portMAX_DELAY);

        jf_config_t cfg;
        jf_catalog_get_config(&cfg);
        if (!cfg.scrape_online || !usb_storage_is_mounted() || !has_internet()) {
            continue;
        }

        s_active = true;
        ESP_LOGI(TAG, "Background metadata scraper started");

        while (usb_storage_is_mounted() && has_internet()) {
            jf_item_t target = {0};
            bool found = false;

            int n = 0;
            const jf_item_t *items = jf_catalog_lock_items(&n);
            for (int i = 0; i < n; i++) {
                if ((items[i].type == JF_ITEM_MOVIE || items[i].type == JF_ITEM_SERIES) &&
                    !items[i].scraped && !items[i].has_primary_img) {
                    target = items[i];
                    found = true;
                    break;
                }
            }
            jf_catalog_unlock();

            if (!found) break;

            if (cfg.tmdb_api_key[0]) {
                scrape_item_tmdb(&target, cfg.tmdb_api_key);
            } else if (target.type == JF_ITEM_SERIES) {
                scrape_tv_tvmaze(&target);
            } else {
                jf_catalog_set_scraped(target.id, NULL, 0, 0.0f, false, false);
            }

            vTaskDelay(pdMS_TO_TICKS(1500));
        }

        s_active = false;
        ESP_LOGI(TAG, "Background metadata scraper idle");
    }
}

esp_err_t jf_scraper_init(void)
{
    s_wake = xSemaphoreCreateBinary();
    if (!s_wake) return ESP_ERR_NO_MEM;
    if (xTaskCreate(scraper_task, "jf_scrape", 8192, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void jf_scraper_notify(void)
{
    if (s_wake) xSemaphoreGive(s_wake);
}

bool jf_scraper_is_active(void)
{
    return s_active;
}

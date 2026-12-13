#include "http_server.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ff.h"
#include "adblock_http.h"
#include "cp_config.h"
#include "mime_types.h"
#include "webdav.h"
#include "jf_catalog.h"
#include "jf_scraper.h"
#include "net_manager.h"
#include "upload_up2k.h"
#include "usb_storage.h"
#include "wifi_admin_http.h"
#include "wifi_manager.h"

static const char *TAG = "cp_http";

#define MAX_FF_PATH       512
#define DL_BUF_SIZE       (64 * 1024)
#define SEARCH_MAX_HITS   200
#define SEARCH_MAX_DEPTH  8

extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[]   asm("_binary_index_html_gz_end");

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    char esc[180];
    char buf[256];
    cp_json_escape(msg, esc, sizeof(esc));
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", esc);
    return httpd_resp_sendstr(req, buf);
}

static char *read_json_body(httpd_req_t *req, size_t max_len)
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
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            return NULL;
        }
        got += r;
    }
    buf[got] = '\0';
    return buf;
}

static bool strcasestr_ascii(const char *haystack, const char *needle)
{
    if (!needle || !*needle) {
        return true;
    }
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t i = 0;
        while (i < nlen && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

/* ---------- GET /api/info ---------- */
static esp_err_t api_info_handler(httpd_req_t *req)
{
    net_status_t net;
    net_manager_get_status(&net);

    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);

    usb_storage_info_t disk;
    usb_storage_get_info(&disk, true);
    sd_storage_info_t sd;
    sd_storage_get_info(&sd, true);

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char time_buf[40] = {0};
    strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm_now);

    char esc_vendor[64], esc_prod[64], esc_label[64], esc_host[128];
    cp_json_escape(disk.vendor, esc_vendor, sizeof(esc_vendor));
    cp_json_escape(disk.product, esc_prod, sizeof(esc_prod));
    cp_json_escape(disk.label, esc_label, sizeof(esc_label));
    cp_json_escape(net.hostname, esc_host, sizeof(esc_host));

    uint64_t uptime_s = (uint64_t)(esp_timer_get_time() / 1000000ULL);
    size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    const char *active_ip = net.ip_str[0] ? net.ip_str :
                            (wifi.sta_ip[0] ? wifi.sta_ip : wifi.ap_ip);

    int jf_items = 0;
    bool jf_scanning = false;
    jf_catalog_get_stats(&jf_items, &jf_scanning);

    char esc_sd_label[64];
    cp_json_escape(sd.label, esc_sd_label, sizeof(esc_sd_label));

    char buf[1408];
    snprintf(buf, sizeof(buf),
             "{"
             "\"ok\":true,"
             "\"board\":\"ESP32-P4\","
             "\"uptime\":%" PRIu64 ","
             "\"heap_free\":%u,"
             "\"psram_free\":%u,"
             "\"psram_total\":%u,"
             "\"time\":\"%s\","
             "\"sntp_synced\":%s,"
             "\"jellyfin\":{\"port\":%d,\"items\":%d,\"scanning\":%s,\"scraping\":%s},"
             "\"sd\":{\"mounted\":%s,\"fs_type\":\"%s\",\"label\":\"%s\",\"total_bytes\":%" PRIu64 ",\"free_bytes\":%" PRIu64 "},"
             "\"net\":{"
               "\"ip\":\"%s\","
               "\"eth_ip\":\"%s\","
               "\"wifi_ip\":\"%s\","
               "\"ap_ip\":\"%s\","
               "\"mac\":\"%s\","
               "\"hostname\":\"%s\","
               "\"port\":%d"
             "},"
             "\"disk\":{"
               "\"mounted\":%s,"
               "\"ejected\":%s,"
               "\"fs_type\":\"%s\","
               "\"label\":\"%s\","
               "\"vendor\":\"%s\","
               "\"product\":\"%s\","
               "\"usb_count\":%d,"
               "\"total_bytes\":%" PRIu64 ","
               "\"free_bytes\":%" PRIu64
             "}"
             "}",
             uptime_s,
             (unsigned)heap_free,
             (unsigned)psram_free,
             (unsigned)psram_total,
             time_buf,
             net.sntp_synced ? "true" : "false",
             CONFIG_COPYPARTY_JELLYFIN_PORT,
             jf_items,
             jf_scanning ? "true" : "false",
             jf_scraper_is_active() ? "true" : "false",
             sd.mounted ? "true" : "false",
             sd.fs_type,
             esc_sd_label,
             sd.total_bytes,
             sd.free_bytes,
             active_ip ? active_ip : "",
             net.ip_str,
             wifi.sta_ip,
             wifi.ap_active ? wifi.ap_ip : "",
             net.mac_str,
             esc_host,
             CONFIG_COPYPARTY_HTTP_PORT,
             disk.mounted ? "true" : "false",
             disk.ejected ? "true" : "false",
             disk.fs_type,
             esc_label,
             esc_vendor,
             esc_prod,
             1,
             disk.total_bytes,
             disk.free_bytes);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

/* ---------- GET /api/ls?path=... ---------- */
static esp_err_t api_ls_handler(httpd_req_t *req)
{
    char query[MAX_FF_PATH] = {0};
    char rel_path[MAX_FF_PATH] = "/";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        cp_query_get_param(query, "path", rel_path, sizeof(rel_path));
        if (rel_path[0] == '\0') {
            strlcpy(rel_path, "/", sizeof(rel_path));
        }
    }

    usb_storage_info_t disk;
    usb_storage_get_info(&disk, true);
    sd_storage_info_t sd;
    sd_storage_get_info(&sd, true);

    if (!disk.mounted) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"mounted\":false,\"ejected\":%s,\"path\":\"/\",\"entries\":[]}",
                 disk.ejected ? "true" : "false");
        return httpd_resp_sendstr(req, resp);
    }

    char user[32], ff_path[MAX_FF_PATH];
    cp_auth_get_user(req, user, sizeof(user));
    bool is_vroot = false;
    cp_perm_t perm = cp_config_check_access(user, rel_path, ff_path, sizeof(ff_path), &is_vroot);
    if (perm < CP_PERM_READ) {
        return send_json_error(req, cp_config_has_users() && !user[0] ? "401 Unauthorized" : "403 Forbidden", "Access denied");
    }

    if (is_vroot) {
        char names[12][48];
        int n = cp_config_list_root_entries(user, names, 12);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"mounted\":true,\"path\":\"/\",\"entries\":[");
        for (int i = 0; i < n; i++) {
            char row[160];
            snprintf(row, sizeof(row), "%s{\"name\":\"%s\",\"is_dir\":true,\"size\":0,\"mtime\":0,\"mime\":\"inode/directory\"}",
                     i ? "," : "", names[i]);
            httpd_resp_sendstr_chunk(req, row);
        }
        httpd_resp_sendstr_chunk(req, "]}");
        return httpd_resp_sendstr_chunk(req, NULL);
    }

    FF_DIR *dir = malloc(sizeof(FF_DIR));
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!dir || !fno) {
        free(dir);
        free(fno);
        return send_json_error(req, "500 Internal Server Error", "Out of memory");
    }

    FRESULT fr = f_opendir(dir, ff_path);
    if (fr != FR_OK) {
        free(dir);
        free(fno);
        return send_json_error(req, "404 Not Found", "Directory not found");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char esc_path[MAX_FF_PATH * 2];
    cp_json_escape(rel_path, esc_path, sizeof(esc_path));

    char hdr[1280];
    snprintf(hdr, sizeof(hdr),
             "{\"ok\":true,\"mounted\":true,\"path\":\"%s\","
             "\"disk\":{\"fs_type\":\"%s\",\"total_bytes\":%" PRIu64 ",\"free_bytes\":%" PRIu64 "},"
             "\"entries\":[",
             esc_path, disk.fs_type, disk.total_bytes, disk.free_bytes);
    httpd_resp_sendstr_chunk(req, hdr);

    bool first = true;
    char esc_name[600];
    char item[768];

    while (1) {
        fr = f_readdir(dir, fno);
        if (fr != FR_OK || fno->fname[0] == '\0') {
            break;
        }
        if (strcasecmp(fno->fname, "System Volume Information") == 0) {
            continue;
        }
        bool is_dir = (fno->fattrib & AM_DIR) != 0;
        int64_t mtime = cp_fattime_to_unix(fno->fdate, fno->ftime);
        const char *mime = is_dir ? "inode/directory" : cp_mime_from_filename(fno->fname);

        cp_json_escape(fno->fname, esc_name, sizeof(esc_name));
        snprintf(item, sizeof(item),
                 "%s{\"name\":\"%s\",\"is_dir\":%s,\"size\":%" PRIu64 ",\"mtime\":%" PRId64 ",\"mime\":\"%s\"}",
                 first ? "" : ",",
                 esc_name,
                 is_dir ? "true" : "false",
                 is_dir ? 0ULL : (uint64_t)fno->fsize,
                 mtime,
                 mime);
        if (httpd_resp_sendstr_chunk(req, item) != ESP_OK) {
            break;
        }
        first = false;
    }

    f_closedir(dir);
    free(dir);
    free(fno);

    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

/* ---------- Recursive Search Helper ---------- */
typedef struct {
    httpd_req_t *req;
    const char *needle;
    int hits;
    bool first;
    bool aborted;
} search_ctx_t;

static void search_recursive(search_ctx_t *ctx, const char *ff_dir, const char *web_dir, int depth)
{
    if (ctx->aborted || ctx->hits >= SEARCH_MAX_HITS || depth > SEARCH_MAX_DEPTH) {
        return;
    }

    FF_DIR *dir = malloc(sizeof(FF_DIR));
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!dir || !fno) {
        free(dir);
        free(fno);
        return;
    }

    if (f_opendir(dir, ff_dir) != FR_OK) {
        free(dir);
        free(fno);
        return;
    }

    // Collect subdirectories in a small dynamic list so we close FF_DIR before recursing
    char **subdirs_ff = NULL;
    char **subdirs_web = NULL;
    int sub_count = 0;
    int sub_cap = 0;

    while (!ctx->aborted && ctx->hits < SEARCH_MAX_HITS) {
        FRESULT fr = f_readdir(dir, fno);
        if (fr != FR_OK || fno->fname[0] == '\0') {
            break;
        }
        if (strcasecmp(fno->fname, "System Volume Information") == 0) {
            continue;
        }

        bool is_dir = (fno->fattrib & AM_DIR) != 0;
        size_t wlen = strlen(web_dir);
        char *child_web = malloc(wlen + strlen(fno->fname) + 3);
        if (!child_web) {
            continue;
        }
        if (wlen == 1 && web_dir[0] == '/') {
            sprintf(child_web, "/%s", fno->fname);
        } else {
            sprintf(child_web, "%s/%s", web_dir, fno->fname);
        }

        if (strcasestr_ascii(fno->fname, ctx->needle)) {
            char esc_name[520];
            char esc_path[768];
            char item[1400];
            cp_json_escape(fno->fname, esc_name, sizeof(esc_name));
            cp_json_escape(child_web, esc_path, sizeof(esc_path));
            int64_t mtime = cp_fattime_to_unix(fno->fdate, fno->ftime);
            const char *mime = is_dir ? "inode/directory" : cp_mime_from_filename(fno->fname);

            snprintf(item, sizeof(item),
                     "%s{\"name\":\"%s\",\"path\":\"%s\",\"is_dir\":%s,\"size\":%" PRIu64 ",\"mtime\":%" PRId64 ",\"mime\":\"%s\"}",
                     ctx->first ? "" : ",",
                     esc_name,
                     esc_path,
                     is_dir ? "true" : "false",
                     is_dir ? 0ULL : (uint64_t)fno->fsize,
                     mtime,
                     mime);
            if (httpd_resp_sendstr_chunk(ctx->req, item) != ESP_OK) {
                ctx->aborted = true;
            }
            ctx->first = false;
            ctx->hits++;
        }

        if (is_dir && depth < SEARCH_MAX_DEPTH && strcasecmp(fno->fname, "System Volume Information") != 0) {
            size_t flen = strlen(ff_dir);
            char *child_ff = malloc(flen + strlen(fno->fname) + 3);
            if (child_ff) {
                if (flen > 0 && ff_dir[flen - 1] == '/') {
                    sprintf(child_ff, "%s%s", ff_dir, fno->fname);
                } else {
                    sprintf(child_ff, "%s/%s", ff_dir, fno->fname);
                }
                if (sub_count >= sub_cap) {
                    int ncap = sub_cap ? sub_cap * 2 : 8;
                    char **nf = realloc(subdirs_ff, (size_t)ncap * sizeof(char *));
                    char **nw = realloc(subdirs_web, (size_t)ncap * sizeof(char *));
                    if (nf && nw) {
                        subdirs_ff = nf;
                        subdirs_web = nw;
                        sub_cap = ncap;
                    } else {
                        free(child_ff);
                        free(child_web);
                        continue;
                    }
                }
                subdirs_ff[sub_count] = child_ff;
                subdirs_web[sub_count] = child_web;
                sub_count++;
                continue;
            }
        }
        free(child_web);
    }

    f_closedir(dir);
    free(dir);
    free(fno);

    for (int i = 0; i < sub_count; i++) {
        if (!ctx->aborted && ctx->hits < SEARCH_MAX_HITS) {
            search_recursive(ctx, subdirs_ff[i], subdirs_web[i], depth + 1);
        }
        free(subdirs_ff[i]);
        free(subdirs_web[i]);
    }
    free(subdirs_ff);
    free(subdirs_web);
}

static esp_err_t api_search_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }

    char query[MAX_FF_PATH] = {0};
    char q_term[128] = {0};
    char rel_path[MAX_FF_PATH] = "/";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        cp_query_get_param(query, "q", q_term, sizeof(q_term));
        cp_query_get_param(query, "path", rel_path, sizeof(rel_path));
        if (rel_path[0] == '\0') {
            strlcpy(rel_path, "/", sizeof(rel_path));
        }
    }

    if (q_term[0] == '\0') {
        return send_json_error(req, "400 Bad Request", "Empty search query");
    }

    char user[32], ff_path[MAX_FF_PATH];
    cp_auth_get_user(req, user, sizeof(user));
    bool is_vroot = false;
    cp_perm_t perm = cp_config_check_access(user, rel_path, ff_path, sizeof(ff_path), &is_vroot);
    if (perm < CP_PERM_READ) {
        return send_json_error(req, cp_config_has_users() && !user[0] ? "401 Unauthorized" : "403 Forbidden", "Access denied");
    }

    if (is_vroot) {
        char names[12][48];
        int n = cp_config_list_root_entries(user, names, 12);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"mounted\":true,\"path\":\"/\",\"entries\":[");
        for (int i = 0; i < n; i++) {
            char row[160];
            snprintf(row, sizeof(row), "%s{\"name\":\"%s\",\"is_dir\":true,\"size\":0,\"mtime\":0,\"mime\":\"inode/directory\"}",
                     i ? "," : "", names[i]);
            httpd_resp_sendstr_chunk(req, row);
        }
        httpd_resp_sendstr_chunk(req, "]}");
        return httpd_resp_sendstr_chunk(req, NULL);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"results\":[");

    search_ctx_t ctx = {
        .req = req,
        .needle = q_term,
        .hits = 0,
        .first = true,
        .aborted = false,
    };
    search_recursive(&ctx, ff_path, rel_path, 0);

    char tail[64];
    snprintf(tail, sizeof(tail), "],\"truncated\":%s}", ctx.hits >= SEARCH_MAX_HITS ? "true" : "false");
    httpd_resp_sendstr_chunk(req, tail);
    return httpd_resp_sendstr_chunk(req, NULL);
}

/* ---------- POST /api/mkdir ---------- */
static esp_err_t api_mkdir_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }
    char *body = read_json_body(req, 2048);
    if (!body) {
        return send_json_error(req, "400 Bad Request", "Invalid body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_error(req, "400 Bad Request", "Malformed JSON");
    }
    const cJSON *j_path = cJSON_GetObjectItem(root, "path");
    if (!cJSON_IsString(j_path)) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "Missing path");
    }

    char ff_path[MAX_FF_PATH];
    if (usb_storage_to_ff_path(j_path->valuestring, ff_path, sizeof(ff_path)) != ESP_OK) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "Invalid path");
    }
    cJSON_Delete(root);

    cp_mkdir_parents(ff_path);
    FRESULT fr = f_mkdir(ff_path);
    if (fr != FR_OK && fr != FR_EXIST) {
        return send_json_error(req, "500 Internal Server Error", "Failed to create directory");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------- POST /api/rename ---------- */
static esp_err_t api_rename_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }
    char *body = read_json_body(req, 4096);
    if (!body) {
        return send_json_error(req, "400 Bad Request", "Invalid body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_error(req, "400 Bad Request", "Malformed JSON");
    }
    const cJSON *j_from = cJSON_GetObjectItem(root, "from");
    const cJSON *j_to = cJSON_GetObjectItem(root, "to");
    if (!cJSON_IsString(j_from) || !cJSON_IsString(j_to)) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "Missing from or to");
    }

    char ff_from[MAX_FF_PATH], ff_to[MAX_FF_PATH];
    if (usb_storage_to_ff_path(j_from->valuestring, ff_from, sizeof(ff_from)) != ESP_OK ||
        usb_storage_to_ff_path(j_to->valuestring, ff_to, sizeof(ff_to)) != ESP_OK) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "Invalid path");
    }
    cJSON_Delete(root);

    cp_mkdir_parents(ff_to);
    FRESULT fr = f_rename(ff_from, ff_to);
    if (fr != FR_OK) {
        return send_json_error(req, "500 Internal Server Error", "Rename failed");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------- Recursive Delete Helper ---------- */
static FRESULT delete_recursive(const char *ff_path, int depth)
{
    if (depth > 16) {
        return FR_TOO_MANY_OPEN_FILES;
    }

    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) {
        return FR_NOT_ENOUGH_CORE;
    }
    FRESULT fr = f_stat(ff_path, fno);
    if (fr != FR_OK) {
        free(fno);
        return fr;
    }
    bool is_dir = (fno->fattrib & AM_DIR) != 0;
    free(fno);

    if (!is_dir) {
        return f_unlink(ff_path);
    }

    FF_DIR *dir = malloc(sizeof(FF_DIR));
    fno = malloc(sizeof(FILINFO));
    if (!dir || !fno) {
        free(dir);
        free(fno);
        return FR_NOT_ENOUGH_CORE;
    }

    fr = f_opendir(dir, ff_path);
    if (fr != FR_OK) {
        free(dir);
        free(fno);
        return fr;
    }

    char **children = NULL;
    int count = 0, cap = 0;
    while (1) {
        fr = f_readdir(dir, fno);
        if (fr != FR_OK || fno->fname[0] == '\0') {
            break;
        }
        char *child = malloc(strlen(ff_path) + strlen(fno->fname) + 3);
        if (!child) {
            continue;
        }
        sprintf(child, "%s/%s", ff_path, fno->fname);
        if (count >= cap) {
            int ncap = cap ? cap * 2 : 16;
            char **nc = realloc(children, (size_t)ncap * sizeof(char *));
            if (!nc) {
                free(child);
                break;
            }
            children = nc;
            cap = ncap;
        }
        children[count++] = child;
    }
    f_closedir(dir);
    free(dir);
    free(fno);

    for (int i = 0; i < count; i++) {
        delete_recursive(children[i], depth + 1);
        free(children[i]);
    }
    free(children);

    return f_unlink(ff_path);
}

/* ---------- POST /api/delete ---------- */
static esp_err_t api_delete_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }
    char *body = read_json_body(req, 16384);
    if (!body) {
        return send_json_error(req, "400 Bad Request", "Invalid body");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_error(req, "400 Bad Request", "Malformed JSON");
    }

    int deleted = 0, failed = 0;
    const cJSON *j_paths = cJSON_GetObjectItem(root, "paths");
    const cJSON *j_path = cJSON_GetObjectItem(root, "path");

    if (cJSON_IsArray(j_paths)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, j_paths) {
            if (!cJSON_IsString(item)) continue;
            char ff_path[MAX_FF_PATH];
            if (usb_storage_to_ff_path(item->valuestring, ff_path, sizeof(ff_path)) == ESP_OK &&
                strlen(ff_path) > 3) {
                if (delete_recursive(ff_path, 0) == FR_OK) deleted++;
                else failed++;
            } else {
                failed++;
            }
        }
    } else if (cJSON_IsString(j_path)) {
        char ff_path[MAX_FF_PATH];
        if (usb_storage_to_ff_path(j_path->valuestring, ff_path, sizeof(ff_path)) == ESP_OK &&
            strlen(ff_path) > 3) {
            if (delete_recursive(ff_path, 0) == FR_OK) deleted++;
            else failed++;
        } else {
            failed++;
        }
    } else {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "Missing path or paths");
    }
    cJSON_Delete(root);

    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"deleted\":%d,\"failed\":%d}",
             failed == 0 ? "true" : "false", deleted, failed);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

/* ---------- POST /api/eject ---------- */
static esp_err_t api_eject_handler(httpd_req_t *req)
{
    esp_err_t err = usb_storage_eject();
    if (err != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", "Eject failed");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t api_jf_rescan_handler(httpd_req_t *req)
{
    jf_catalog_trigger_scan();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// ---------- GET /dl/* (Range-capable 64-bit File Download & Streaming) ----------
static esp_err_t download_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "USB drive not mounted");
        return ESP_FAIL;
    }

    const char *sub = req->uri + 3; // skip "/dl"
    const char *q = strchr(sub, '?');
    size_t raw_len = q ? (size_t)(q - sub) : strlen(sub);
    if (raw_len >= MAX_FF_PATH) {
        httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "URI too long");
        return ESP_FAIL;
    }

    char encoded[MAX_FF_PATH];
    memcpy(encoded, sub, raw_len);
    encoded[raw_len] = '\0';

    char decoded[MAX_FF_PATH];
    cp_url_decode(encoded, decoded, sizeof(decoded));

    char user[32], ff_path[MAX_FF_PATH];
    cp_auth_get_user(req, user, sizeof(user));
    bool is_vroot = false;
    if (cp_config_check_access(user, decoded, ff_path, sizeof(ff_path), &is_vroot) < CP_PERM_READ || is_vroot || strlen(ff_path) <= 3) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Access denied");
        return ESP_FAIL;
    }

    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    if (f_stat(ff_path, fno) != FR_OK || (fno->fattrib & AM_DIR)) {
        free(fno);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
        return ESP_FAIL;
    }
    uint64_t file_size = (uint64_t)fno->fsize;
    free(fno);

    FIL *fp = malloc(sizeof(FIL));
    if (!fp) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    if (f_open(fp, ff_path, FA_READ) != FR_OK) {
        free(fp);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot open file");
        return ESP_FAIL;
    }

    // Parse optional Range header: "bytes=start-end" or "bytes=start-" or "bytes=-suffix"
    uint64_t range_start = 0;
    uint64_t range_end = (file_size > 0) ? (file_size - 1) : 0;
    bool is_partial = false;

    char range_hdr[96] = {0};
    if (httpd_req_get_hdr_value_str(req, "Range", range_hdr, sizeof(range_hdr)) == ESP_OK &&
        strncasecmp(range_hdr, "bytes=", 6) == 0 && file_size > 0) {
        const char *spec = range_hdr + 6;
        const char *dash = strchr(spec, '-');
        if (dash) {
            if (dash == spec) {
                // Suffix range: bytes=-N
                uint64_t suffix = strtoull(dash + 1, NULL, 10);
                range_start = (suffix >= file_size) ? 0 : (file_size - suffix);
                range_end = file_size - 1;
            } else {
                range_start = strtoull(spec, NULL, 10);
                if (dash[1] != '\0') {
                    range_end = strtoull(dash + 1, NULL, 10);
                } else {
                    range_end = file_size - 1;
                }
            }
            if (range_start >= file_size || range_start > range_end) {
                f_close(fp);
                free(fp);
                char cr[64];
                snprintf(cr, sizeof(cr), "bytes */%" PRIu64, file_size);
                httpd_resp_set_status(req, "416 Range Not Satisfiable");
                httpd_resp_set_hdr(req, "Content-Range", cr);
                return httpd_resp_send(req, NULL, 0);
            }
            if (range_end >= file_size) {
                range_end = file_size - 1;
            }
            is_partial = true;
        }
    }

    if (range_start > 0) {
        if (f_lseek(fp, (FSIZE_t)range_start) != FR_OK) {
            f_close(fp);
            free(fp);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Seek failed");
            return ESP_FAIL;
        }
    }

    uint64_t send_len = (file_size == 0) ? 0 : (range_end - range_start + 1);

    httpd_resp_set_type(req, cp_mime_from_filename(decoded));
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");

    // Check ?dl=1 to force Content-Disposition: attachment
    char dl_flag[8] = {0};
    char disp_hdr[560] = {0};
    if (q && cp_query_get_param(q + 1, "dl", dl_flag, sizeof(dl_flag)) && strcmp(dl_flag, "1") == 0) {
        const char *fname = strrchr(decoded, '/');
        fname = fname ? (fname + 1) : decoded;
        snprintf(disp_hdr, sizeof(disp_hdr), "attachment; filename=\"%.255s\"", fname);
        httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr);
    }

    char cr_hdr[96] = {0};
    if (is_partial) {
        httpd_resp_set_status(req, "206 Partial Content");
        snprintf(cr_hdr, sizeof(cr_hdr), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64,
                 range_start, range_end, file_size);
        httpd_resp_set_hdr(req, "Content-Range", cr_hdr);
    }

    uint8_t *buf = heap_caps_malloc(DL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t buf_sz = DL_BUF_SIZE;
    if (!buf) {
        buf_sz = 16384;
        buf = malloc(buf_sz);
        if (!buf) {
            f_close(fp);
            free(fp);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
            return ESP_FAIL;
        }
    }

    esp_err_t res = ESP_OK;
    if (send_len == 0) {
        res = httpd_resp_send(req, NULL, 0);
    } else {
        uint64_t left = send_len;
        while (left > 0) {
            UINT to_read = (left < buf_sz) ? (UINT)left : (UINT)buf_sz;
            UINT br = 0;
            FRESULT fr = f_read(fp, buf, to_read, &br);
            if (fr != FR_OK || br == 0) {
                break;
            }
            res = httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)br);
            if (res != ESP_OK) {
                break;
            }
            left -= br;
        }
        if (res == ESP_OK) {
            res = httpd_resp_send_chunk(req, NULL, 0);
        }
    }

    free(buf);
    f_close(fp);
    free(fp);
    return res;
}

/* ---------- GET / & SPA Fallback (with Captive Portal Redirect) ---------- */
static bool is_captive_probe_uri(const char *uri)
{
    static const char *const probes[] = {
        "/generate_204",
        "/gen_204",
        "/hotspot-detect.html",
        "/library/test/success.html",
        "/connecttest.txt",
        "/ncsi.txt",
        "/redirect",
        "/canonical.html",
        "/success.txt",
        "/fwlink",
    };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        if (strcasecmp(uri, probes[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_local_host(const char *host_hdr)
{
    if (!host_hdr || !*host_hdr) {
        return true;
    }
    char host[96];
    strlcpy(host, host_hdr, sizeof(host));
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';
    }

    char mdns_host[80];
    snprintf(mdns_host, sizeof(mdns_host), "%s.local", CONFIG_COPYPARTY_MDNS_HOSTNAME);
    if (strcasecmp(host, mdns_host) == 0 || strcmp(host, "192.168.4.1") == 0) {
        return true;
    }

    net_status_t eth;
    net_manager_get_status(&eth);
    if (eth.ip_str[0] && strcmp(host, eth.ip_str) == 0) {
        return true;
    }

    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);
    if ((wifi.sta_ip[0] && strcmp(host, wifi.sta_ip) == 0) ||
        (wifi.ap_ip[0] && strcmp(host, wifi.ap_ip) == 0)) {
        return true;
    }
    return false;
}

static esp_err_t ui_handler(httpd_req_t *req)
{
    const char *cap_url = wifi_manager_captive_redirect_url();
    if (cap_url != NULL) {
        char host[96] = {0};
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
        if (is_captive_probe_uri(req->uri) || !is_local_host(host)) {
            httpd_resp_set_status(req, "302 Found");
            httpd_resp_set_hdr(req, "Location", cap_url);
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            return httpd_resp_send(req, NULL, 0);
        }
    }

    size_t gz_len = (size_t)(index_html_gz_end - index_html_gz_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)index_html_gz_start, (ssize_t)gz_len);
}

esp_err_t copyparty_httpd_start(void)
{
    ESP_RETURN_ON_ERROR(upload_up2k_init(), TAG, "upload_up2k_init failed");

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_COPYPARTY_HTTP_PORT;
    cfg.max_open_sockets = 8;
    cfg.max_uri_handlers = 54;
    cfg.stack_size = 16384;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &cfg), TAG, "httpd_start failed");

    const httpd_uri_t routes[] = {
        { .uri = "/api/info",          .method = HTTP_GET,    .handler = api_info_handler },
        { .uri = "/api/ls",            .method = HTTP_GET,    .handler = api_ls_handler },
        { .uri = "/api/search",        .method = HTTP_GET,    .handler = api_search_handler },
        { .uri = "/api/mkdir",         .method = HTTP_POST,   .handler = api_mkdir_handler },
        { .uri = "/api/rename",        .method = HTTP_POST,   .handler = api_rename_handler },
        { .uri = "/api/delete",        .method = HTTP_POST,   .handler = api_delete_handler },
        { .uri = "/api/eject",           .method = HTTP_POST,   .handler = api_eject_handler },
        { .uri = "/api/jellyfin/rescan", .method = HTTP_POST,   .handler = api_jf_rescan_handler },
        { .uri = "/api/upload/init",   .method = HTTP_POST,   .handler = upload_handler_init },
        { .uri = "/api/upload/chunk",  .method = HTTP_PUT,    .handler = upload_handler_chunk },
        { .uri = "/api/upload/finish", .method = HTTP_POST,   .handler = upload_handler_finish },
        { .uri = "/api/upload/cancel", .method = HTTP_DELETE, .handler = upload_handler_cancel },
        { .uri = "/raw/*",             .method = HTTP_PUT,    .handler = upload_handler_raw_put },
        { .uri = "/dl/*",              .method = HTTP_GET,    .handler = download_handler },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]), TAG,
                            "register handler %s failed", routes[i].uri);
    }

    ESP_RETURN_ON_ERROR(wifi_admin_register_handlers(server), TAG, "wifi_admin_register_handlers failed");
#if CONFIG_COPYPARTY_ADBLOCK_ENABLE
    ESP_RETURN_ON_ERROR(adblock_http_register_handlers(server), TAG, "adblock_http_register_handlers failed");
#endif
    ESP_RETURN_ON_ERROR(webdav_register_handlers(server), TAG, "webdav_register_handlers failed");
    ESP_RETURN_ON_ERROR(cp_auth_register_handlers(server), TAG, "cp_auth_register_handlers failed");

    // Register wildcard SPA & captive-portal fallback last
    const httpd_uri_t fallback = { .uri = "/*", .method = HTTP_GET, .handler = ui_handler };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &fallback), TAG, "register /* failed");

    ESP_LOGI(TAG, "Copyparty HTTP server listening on port %d", CONFIG_COPYPARTY_HTTP_PORT);
    return ESP_OK;
}

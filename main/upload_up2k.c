#include "upload_up2k.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "cp_config.h"
#include "mime_types.h"
#include "usb_storage.h"

static const char *TAG = "up2k";

#define MAX_UPLOAD_SESSIONS   12
#define UPLOAD_CHUNK_DEFAULT  (512 * 1024)   // 512 KB chunks
#define UPLOAD_IO_BUF_SIZE    (64 * 1024)    // 64 KB PSRAM streaming buffer
#define MAX_FF_PATH           512

typedef struct {
    bool in_use;
    char id[24];
    char final_path[MAX_FF_PATH];
    char part_path[MAX_FF_PATH];
    uint64_t total_size;
    uint64_t received;
    int64_t mtime;
    int64_t last_active_us;
} upload_session_t;

static SemaphoreHandle_t s_lock = NULL;
static upload_session_t *s_sessions = NULL;

esp_err_t upload_up2k_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_sessions = heap_caps_calloc(MAX_UPLOAD_SESSIONS, sizeof(upload_session_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_sessions) {
        s_sessions = calloc(MAX_UPLOAD_SESSIONS, sizeof(upload_session_t));
    }
    if (!s_lock || !s_sessions) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static uint64_t fnv1a_64(const char *s, uint64_t seed)
{
    uint64_t h = seed ? seed : 14695981039346656037ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static void make_upload_id(const char *ff_path, uint64_t size, int64_t mtime, char *out, size_t out_len)
{
    uint64_t h = fnv1a_64(ff_path, 0);
    h ^= size * 1099511628211ULL;
    h ^= (uint64_t)mtime * 0x9e3779b97f4a7c15ULL;
    snprintf(out, out_len, "%016" PRIx64, h);
}

esp_err_t cp_mkdir_parents(const char *ff_path)
{
    char tmp[MAX_FF_PATH];
    strlcpy(tmp, ff_path, sizeof(tmp));

    // Start after "0:/"
    char *p = strchr(tmp, '/');
    if (!p) {
        return ESP_OK;
    }
    p++;
    while ((p = strchr(p, '/')) != NULL) {
        *p = '\0';
        FRESULT fr = f_mkdir(tmp);
        if (fr != FR_OK && fr != FR_EXIST) {
            ESP_LOGW(TAG, "f_mkdir(%s) failed: %d", tmp, fr);
            return ESP_FAIL;
        }
        *p = '/';
        p++;
    }
    return ESP_OK;
}

static upload_session_t *find_session_locked(const char *id)
{
    for (int i = 0; i < MAX_UPLOAD_SESSIONS; i++) {
        if (s_sessions[i].in_use && strcmp(s_sessions[i].id, id) == 0) {
            return &s_sessions[i];
        }
    }
    return NULL;
}

static upload_session_t *alloc_session_locked(void)
{
    int oldest_idx = 0;
    int64_t oldest_ts = INT64_MAX;
    for (int i = 0; i < MAX_UPLOAD_SESSIONS; i++) {
        if (!s_sessions[i].in_use) {
            return &s_sessions[i];
        }
        if (s_sessions[i].last_active_us < oldest_ts) {
            oldest_ts = s_sessions[i].last_active_us;
            oldest_idx = i;
        }
    }
    // Evict stalest session slot (its .part file remains on disk and can still be resumed!)
    memset(&s_sessions[oldest_idx], 0, sizeof(upload_session_t));
    return &s_sessions[oldest_idx];
}

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    char buf[256];
    char esc[180];
    cp_json_escape(msg, esc, sizeof(esc));
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", esc);
    return httpd_resp_sendstr(req, buf);
}

static char *read_small_body(httpd_req_t *req, size_t max_len)
{
    if (req->content_len <= 0 || (size_t)req->content_len > max_len) {
        return NULL;
    }
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) {
        return NULL;
    }
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            return NULL;
        }
        received += r;
    }
    buf[received] = '\0';
    return buf;
}

esp_err_t upload_handler_init(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }

    char *body = read_small_body(req, 4096);
    if (!body) {
        return send_json_error(req, "400 Bad Request", "Invalid JSON body");
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_error(req, "400 Bad Request", "Malformed JSON");
    }

    const cJSON *j_path = cJSON_GetObjectItem(root, "path");
    const cJSON *j_size = cJSON_GetObjectItem(root, "size");
    const cJSON *j_mtime = cJSON_GetObjectItem(root, "mtime");

    if (!cJSON_IsString(j_path) || !cJSON_IsNumber(j_size)) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "Missing path or size");
    }

    char user[32];
    cp_auth_get_user(req, user, sizeof(user));
    char ff_path[MAX_FF_PATH];
    bool is_vroot = false;
    if (cp_config_check_access(user, j_path->valuestring, ff_path, sizeof(ff_path), &is_vroot) < CP_PERM_RW || is_vroot) {
        cJSON_Delete(root);
        return send_json_error(req, "403 Forbidden", "Write permission denied");
    }

    uint64_t total_size = (uint64_t)j_size->valuedouble;
    int64_t mtime = cJSON_IsNumber(j_mtime) ? (int64_t)j_mtime->valuedouble : 0;
    cJSON_Delete(root);

    if (cp_mkdir_parents(ff_path) != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", "Failed to create parent directories");
    }

    char id[24];
    make_upload_id(ff_path, total_size, mtime, id, sizeof(id));

    char part_path[MAX_FF_PATH];
    int pn = snprintf(part_path, sizeof(part_path), "%s.part", ff_path);
    if (pn < 0 || (size_t)pn >= sizeof(part_path)) {
        return send_json_error(req, "400 Bad Request", "Path too long");
    }

    // Check if an existing .part file can be resumed
    bool resumed = false;
    uint64_t existing_offset = 0;
    FILINFO fno;
    if (f_stat(part_path, &fno) == FR_OK && !(fno.fattrib & AM_DIR)) {
        if ((uint64_t)fno.fsize <= total_size) {
            existing_offset = (uint64_t)fno.fsize;
            resumed = (existing_offset > 0);
        } else {
            f_unlink(part_path);
        }
    }

    if (existing_offset == 0) {
        FIL fp;
        FRESULT fr = f_open(&fp, part_path, FA_CREATE_ALWAYS | FA_WRITE);
        if (fr != FR_OK) {
            ESP_LOGE(TAG, "f_open(%s) failed: %d", part_path, fr);
            return send_json_error(req, "500 Internal Server Error", "Cannot create part file on USB drive");
        }
        f_close(&fp);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    upload_session_t *sess = find_session_locked(id);
    if (!sess) {
        sess = alloc_session_locked();
    }
    sess->in_use = true;
    strlcpy(sess->id, id, sizeof(sess->id));
    strlcpy(sess->final_path, ff_path, sizeof(sess->final_path));
    strlcpy(sess->part_path, part_path, sizeof(sess->part_path));
    sess->total_size = total_size;
    sess->received = existing_offset;
    sess->mtime = mtime;
    sess->last_active_us = esp_timer_get_time();
    xSemaphoreGive(s_lock);

    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"id\":\"%s\",\"offset\":%" PRIu64 ",\"chunk_size\":%u,\"resumed\":%s}",
             id, existing_offset, (unsigned)UPLOAD_CHUNK_DEFAULT, resumed ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

esp_err_t upload_handler_chunk(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }

    char query[160] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return send_json_error(req, "400 Bad Request", "Missing query");
    }

    char id[32] = {0};
    char off_str[32] = {0};
    if (!cp_query_get_param(query, "id", id, sizeof(id)) ||
        !cp_query_get_param(query, "offset", off_str, sizeof(off_str))) {
        return send_json_error(req, "400 Bad Request", "Missing id or offset");
    }
    uint64_t offset = strtoull(off_str, NULL, 10);

    char part_path[MAX_FF_PATH];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    upload_session_t *sess = find_session_locked(id);
    if (!sess) {
        xSemaphoreGive(s_lock);
        return send_json_error(req, "404 Not Found", "Upload session not found");
    }
    strlcpy(part_path, sess->part_path, sizeof(part_path));
    sess->last_active_us = esp_timer_get_time();
    xSemaphoreGive(s_lock);

    uint8_t *io_buf = heap_caps_malloc(UPLOAD_IO_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!io_buf) {
        io_buf = malloc(16384);
        if (!io_buf) {
            return send_json_error(req, "500 Internal Server Error", "Out of memory");
        }
    }
    size_t buf_cap = heap_caps_get_allocated_size(io_buf);
    if (buf_cap > UPLOAD_IO_BUF_SIZE) {
        buf_cap = UPLOAD_IO_BUF_SIZE;
    }

    FIL *fp = malloc(sizeof(FIL));
    if (!fp) {
        free(io_buf);
        return send_json_error(req, "500 Internal Server Error", "Out of memory");
    }

    FRESULT fr = f_open(fp, part_path, FA_OPEN_EXISTING | FA_WRITE);
    if (fr != FR_OK) {
        free(fp);
        free(io_buf);
        return send_json_error(req, "500 Internal Server Error", "Cannot open part file");
    }

    fr = f_lseek(fp, (FSIZE_t)offset);
    if (fr != FR_OK) {
        f_close(fp);
        free(fp);
        free(io_buf);
        return send_json_error(req, "500 Internal Server Error", "Seek failed");
    }

    size_t remaining = (size_t)req->content_len;
    uint64_t written_total = 0;
    bool io_err = false;

    while (remaining > 0) {
        size_t to_read = remaining < buf_cap ? remaining : buf_cap;
        int r = httpd_req_recv(req, (char *)io_buf, to_read);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            io_err = true;
            break;
        }
        UINT bw = 0;
        fr = f_write(fp, io_buf, (UINT)r, &bw);
        if (fr != FR_OK || bw != (UINT)r) {
            ESP_LOGE(TAG, "f_write failed: fr=%d bw=%u expected=%d", fr, bw, r);
            io_err = true;
            break;
        }
        written_total += bw;
        remaining -= (size_t)r;
    }

    f_sync(fp);
    f_close(fp);
    free(fp);
    free(io_buf);

    if (io_err) {
        return send_json_error(req, "500 Internal Server Error", "Write failed");
    }

    uint64_t new_pos = offset + written_total;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    sess = find_session_locked(id);
    if (sess) {
        if (new_pos > sess->received) {
            sess->received = new_pos;
        }
        sess->last_active_us = esp_timer_get_time();
    }
    xSemaphoreGive(s_lock);

    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"received\":%" PRIu64 "}", new_pos);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

esp_err_t upload_handler_finish(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }

    char query[128] = {0};
    char id[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        !cp_query_get_param(query, "id", id, sizeof(id))) {
        return send_json_error(req, "400 Bad Request", "Missing id");
    }

    char part_path[MAX_FF_PATH];
    char final_path[MAX_FF_PATH];
    int64_t mtime = 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    upload_session_t *sess = find_session_locked(id);
    if (!sess) {
        xSemaphoreGive(s_lock);
        return send_json_error(req, "404 Not Found", "Upload session not found");
    }
    strlcpy(part_path, sess->part_path, sizeof(part_path));
    strlcpy(final_path, sess->final_path, sizeof(final_path));
    mtime = sess->mtime;
    sess->in_use = false;
    xSemaphoreGive(s_lock);

    // Replace existing target if present
    f_unlink(final_path);
    FRESULT fr = f_rename(part_path, final_path);
    if (fr != FR_OK) {
        ESP_LOGE(TAG, "f_rename(%s -> %s) failed: %d", part_path, final_path, fr);
        return send_json_error(req, "500 Internal Server Error", "Failed to finalize file");
    }

    if (mtime > 0) {
        FILINFO fno = {0};
        cp_unix_to_fattime(mtime, &fno.fdate, &fno.ftime);
        f_utime(final_path, &fno);
    }

    ESP_LOGI(TAG, "Upload complete: %s", final_path);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t upload_handler_cancel(httpd_req_t *req)
{
    char query[128] = {0};
    char id[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        cp_query_get_param(query, "id", id, sizeof(id))) {
        char part_path[MAX_FF_PATH] = {0};
        xSemaphoreTake(s_lock, portMAX_DELAY);
        upload_session_t *sess = find_session_locked(id);
        if (sess) {
            strlcpy(part_path, sess->part_path, sizeof(part_path));
            sess->in_use = false;
        }
        xSemaphoreGive(s_lock);
        if (part_path[0]) {
            f_unlink(part_path);
        }
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t upload_handler_raw_put(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "USB drive not mounted");
    }

    // URI is /raw/<path>
    const char *raw_sub = req->uri + 4; // skip "/raw"
    const char *q = strchr(raw_sub, '?');
    size_t raw_len = q ? (size_t)(q - raw_sub) : strlen(raw_sub);
    char encoded[MAX_FF_PATH];
    if (raw_len >= sizeof(encoded)) {
        return send_json_error(req, "414 URI Too Long", "Path too long");
    }
    memcpy(encoded, raw_sub, raw_len);
    encoded[raw_len] = '\0';

    char user[32];
    cp_auth_get_user(req, user, sizeof(user));
    char decoded[MAX_FF_PATH];
    cp_url_decode(encoded, decoded, sizeof(decoded));

    char ff_path[MAX_FF_PATH];
    bool is_vroot = false;
    if (cp_config_check_access(user, decoded, ff_path, sizeof(ff_path), &is_vroot) < CP_PERM_RW || is_vroot || strlen(ff_path) <= 3) {
        return send_json_error(req, "403 Forbidden", "Write permission denied");
    }

    cp_mkdir_parents(ff_path);

    uint8_t *io_buf = heap_caps_malloc(UPLOAD_IO_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!io_buf) {
        io_buf = malloc(16384);
        if (!io_buf) {
            return send_json_error(req, "500 Internal Server Error", "Out of memory");
        }
    }
    size_t buf_cap = heap_caps_get_allocated_size(io_buf);
    if (buf_cap > UPLOAD_IO_BUF_SIZE) {
        buf_cap = UPLOAD_IO_BUF_SIZE;
    }

    FIL *fp = malloc(sizeof(FIL));
    if (!fp) {
        free(io_buf);
        return send_json_error(req, "500 Internal Server Error", "Out of memory");
    }

    FRESULT fr = f_open(fp, ff_path, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK) {
        free(fp);
        free(io_buf);
        return send_json_error(req, "500 Internal Server Error", "Failed to open file for write");
    }

    size_t remaining = (size_t)req->content_len;
    bool err = false;
    while (remaining > 0) {
        size_t chunk = remaining < buf_cap ? remaining : buf_cap;
        int r = httpd_req_recv(req, (char *)io_buf, chunk);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            err = true;
            break;
        }
        UINT bw = 0;
        if (f_write(fp, io_buf, (UINT)r, &bw) != FR_OK || bw != (UINT)r) {
            err = true;
            break;
        }
        remaining -= (size_t)r;
    }

    f_sync(fp);
    f_close(fp);
    free(fp);
    free(io_buf);

    if (err) {
        return send_json_error(req, "500 Internal Server Error", "Write error");
    }

    httpd_resp_set_status(req, "201 Created");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

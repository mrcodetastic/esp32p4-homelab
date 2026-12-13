#include "cp_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "usb_storage.h"

static const char *TAG = "cp_acl";

#define CP_MAX_USERS   8
#define CP_MAX_SHARES  12
#define CP_MAX_SESS    6
#define CP_SESS_TTL_US (3600LL * 1000000LL)

typedef struct {
    char name[32];
    char password[64];
} cp_user_t;

typedef struct {
    char mount[48]; // e.g. "/movies"
    char path[128]; // e.g. "/usb0/media/movies" or "@MOVIES/media/movies"
    cp_perm_t perm_anon;
    cp_perm_t user_perms[CP_MAX_USERS];
} cp_share_t;

typedef struct {
    bool active;
    char token[33];
    char user[32];
    int64_t expires_us;
} cp_sess_t;

static SemaphoreHandle_t s_lock = NULL;
static bool s_has_acl = false;
static cp_user_t s_users[CP_MAX_USERS] = {0};
static int s_user_cnt = 0;
static cp_share_t s_shares[CP_MAX_SHARES] = {0};
static int s_share_cnt = 0;
static cp_sess_t s_sessions[CP_MAX_SESS] = {0};

static cp_perm_t parse_perm_str(const char *s)
{
    if (!s) return CP_PERM_NONE;
    if (strcasecmp(s, "rw") == 0 || strcasecmp(s, "w") == 0) return CP_PERM_RW;
    if (strcasecmp(s, "r") == 0 || strcasecmp(s, "ro") == 0) return CP_PERM_READ;
    return CP_PERM_NONE;
}

static void write_example_file_if_missing(void)
{
    char ex_path[64];
    if (!storage_config_path("copyparty.example.json", ex_path, sizeof(ex_path))) return;

    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return;
    bool exists = (f_stat(ex_path, fno) == FR_OK);
    free(fno);
    if (exists) return;

    static const char *example_json =
        "{\n"
        "  \"_comment\": \"Rename to copyparty.json to enable accounts & share permissions. Without copyparty.json, all drives are open R/W.\",\n"
        "  \"users\": {\n"
        "    \"admin\": \"changeme\",\n"
        "    \"family\": \"movie123\"\n"
        "  },\n"
        "  \"shares\": [\n"
        "    {\n"
        "      \"mount\": \"/movies\",\n"
        "      \"path\": \"/usb0/media/movies\",\n"
        "      \"perm\": { \"*\": \"r\", \"admin\": \"rw\" }\n"
        "    },\n"
        "    {\n"
        "      \"mount\": \"/sd-media\",\n"
        "      \"path\": \"/sd/media\",\n"
        "      \"perm\": { \"family\": \"rw\", \"admin\": \"rw\" }\n"
        "    },\n"
        "    {\n"
        "      \"mount\": \"/config\",\n"
        "      \"path\": \"/sd/config\",\n"
        "      \"perm\": { \"admin\": \"rw\" }\n"
        "    }\n"
        "  ]\n"
        "}\n";

    FIL *fp = malloc(sizeof(FIL));
    if (fp && f_open(fp, ex_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
        UINT bw = 0;
        f_write(fp, example_json, (UINT)strlen(example_json), &bw);
        f_close(fp);
        ESP_LOGI(TAG, "Created %s", ex_path);
    }
    free(fp);
}

static int find_user_idx_locked(const char *name)
{
    for (int i = 0; i < s_user_cnt; i++) {
        if (strcasecmp(s_users[i].name, name) == 0) return i;
    }
    return -1;
}

esp_err_t cp_config_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

void cp_config_reload(void)
{
    if (!s_lock) return;
    write_example_file_if_missing();

    char cfg_path[64];
    if (!storage_config_path("copyparty.json", cfg_path, sizeof(cfg_path))) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_has_acl = false;
        s_user_cnt = 0;
        s_share_cnt = 0;
        xSemaphoreGive(s_lock);
        return;
    }

    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return;
    FRESULT fr = f_stat(cfg_path, fno);
    uint64_t sz = (uint64_t)fno->fsize;
    free(fno);

    if (fr != FR_OK || sz == 0 || sz > 32768) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_has_acl = false;
        s_user_cnt = 0;
        s_share_cnt = 0;
        xSemaphoreGive(s_lock);
        return;
    }

    FIL *fp = malloc(sizeof(FIL));
    char *buf = malloc((size_t)sz + 1);
    if (!fp || !buf) { free(fp); free(buf); return; }
    if (f_open(fp, cfg_path, FA_READ) != FR_OK) { free(fp); free(buf); return; }
    UINT br = 0;
    f_read(fp, buf, (UINT)sz, &br);
    f_close(fp);
    free(fp);
    buf[br] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        ESP_LOGW(TAG, "Malformed %s; falling back to open access", cfg_path);
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_user_cnt = 0;
    s_share_cnt = 0;
    memset(s_users, 0, sizeof(s_users));
    memset(s_shares, 0, sizeof(s_shares));

    const cJSON *ju = cJSON_GetObjectItem(root, "users");
    if (cJSON_IsObject(ju)) {
        const cJSON *u = NULL;
        cJSON_ArrayForEach(u, ju) {
            if (s_user_cnt >= CP_MAX_USERS) break;
            if (!u->string || !cJSON_IsString(u)) continue;
            strlcpy(s_users[s_user_cnt].name, u->string, sizeof(s_users[s_user_cnt].name));
            strlcpy(s_users[s_user_cnt].password, u->valuestring, sizeof(s_users[s_user_cnt].password));
            s_user_cnt++;
        }
    }

    const cJSON *js = cJSON_GetObjectItem(root, "shares");
    if (cJSON_IsArray(js)) {
        const cJSON *sh = NULL;
        cJSON_ArrayForEach(sh, js) {
            if (s_share_cnt >= CP_MAX_SHARES) break;
            const char *mnt = cJSON_GetStringValue(cJSON_GetObjectItem(sh, "mount"));
            const char *pth = cJSON_GetStringValue(cJSON_GetObjectItem(sh, "path"));
            if (!mnt || !pth) continue;
            cp_share_t *dst = &s_shares[s_share_cnt++];
            snprintf(dst->mount, sizeof(dst->mount), "%s%s", (mnt[0] == '/') ? "" : "/", mnt);
            size_t ml = strlen(dst->mount);
            while (ml > 1 && dst->mount[ml - 1] == '/') dst->mount[--ml] = '\0';
            strlcpy(dst->path, pth, sizeof(dst->path));

            const cJSON *jp = cJSON_GetObjectItem(sh, "perm");
            if (cJSON_IsObject(jp)) {
                const cJSON *p = NULL;
                cJSON_ArrayForEach(p, jp) {
                    if (!p->string || !cJSON_IsString(p)) continue;
                    cp_perm_t pv = parse_perm_str(p->valuestring);
                    if (strcmp(p->string, "*") == 0) {
                        dst->perm_anon = pv;
                    } else {
                        int uidx = find_user_idx_locked(p->string);
                        if (uidx >= 0) dst->user_perms[uidx] = pv;
                    }
                }
            }
        }
    }
    s_has_acl = true;
    xSemaphoreGive(s_lock);
    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded %s (%d users, %d shares)", cfg_path, s_user_cnt, s_share_cnt);
}

bool cp_config_has_acl(void) { return s_has_acl; }
bool cp_config_has_users(void) { return s_has_acl && s_user_cnt > 0; }

void cp_auth_get_user(httpd_req_t *req, char *out_user, size_t out_len)
{
    out_user[0] = '\0';
    if (!s_has_acl || s_user_cnt == 0) return;

    // 1. Check Cookie: cp_user=<32-hex>
    char hdr[512] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", hdr, sizeof(hdr)) == ESP_OK) {
        const char *p = strstr(hdr, "cp_user=");
        if (p) {
            p += 8;
            char tok[36] = {0};
            size_t i = 0;
            while (p[i] && p[i] != ';' && p[i] != ' ' && i < 32) { tok[i] = p[i]; i++; }
            int64_t now = esp_timer_get_time();
            xSemaphoreTake(s_lock, portMAX_DELAY);
            for (int s = 0; s < CP_MAX_SESS; s++) {
                if (s_sessions[s].active && s_sessions[s].expires_us > now && strcmp(s_sessions[s].token, tok) == 0) {
                    s_sessions[s].expires_us = now + CP_SESS_TTL_US;
                    strlcpy(out_user, s_sessions[s].user, out_len);
                    break;
                }
            }
            xSemaphoreGive(s_lock);
            if (out_user[0]) return;
        }
    }

    // 2. Check Authorization: Basic <base64> (WebDAV & curl -u)
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strncasecmp(hdr, "Basic ", 6) == 0) {
        uint8_t dec[128] = {0};
        size_t dlen = 0;
        if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &dlen, (const uint8_t *)(hdr + 6), strlen(hdr + 6)) == 0) {
            dec[dlen] = '\0';
            char *colon = strchr((char *)dec, ':');
            if (colon) {
                *colon = '\0';
                const char *u = (const char *)dec;
                const char *pw = colon + 1;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                int idx = find_user_idx_locked(u);
                if (idx >= 0 && strcmp(s_users[idx].password, pw) == 0) {
                    strlcpy(out_user, s_users[idx].name, out_len);
                }
                xSemaphoreGive(s_lock);
            }
        }
    }
}

cp_perm_t cp_config_check_access(const char *username, const char *web_path,
                                 char *out_ff_path, size_t ff_len,
                                 bool *out_is_virtual_root)
{
    if (out_is_virtual_root) *out_is_virtual_root = false;
    bool is_root = (!web_path || web_path[0] == '\0' || strcmp(web_path, "/") == 0);

    if (!s_has_acl) {
        if (is_root) {
            if (out_is_virtual_root) *out_is_virtual_root = true;
            return CP_PERM_RW;
        }
        if (out_ff_path && storage_resolve_path(web_path, out_ff_path, ff_len, NULL) != ESP_OK) {
            return CP_PERM_NONE;
        }
        return CP_PERM_RW;
    }

    if (is_root) {
        if (out_is_virtual_root) *out_is_virtual_root = true;
        return CP_PERM_READ;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int best_idx = -1;
    size_t best_len = 0;
    for (int i = 0; i < s_share_cnt; i++) {
        size_t ml = strlen(s_shares[i].mount);
        if (strncmp(web_path, s_shares[i].mount, ml) == 0 &&
            (web_path[ml] == '\0' || web_path[ml] == '/')) {
            if (ml > best_len) {
                best_len = ml;
                best_idx = i;
            }
        }
    }
    if (best_idx < 0) {
        xSemaphoreGive(s_lock);
        return CP_PERM_NONE;
    }

    cp_perm_t perm = s_shares[best_idx].perm_anon;
    if (username && username[0]) {
        int uidx = find_user_idx_locked(username);
        if (uidx >= 0 && s_shares[best_idx].user_perms[uidx] > perm) {
            perm = s_shares[best_idx].user_perms[uidx];
        }
    }

    char combined[384];
    const char *sub = web_path + best_len;
    snprintf(combined, sizeof(combined), "%s%s", s_shares[best_idx].path, sub);
    xSemaphoreGive(s_lock);

    if (perm == CP_PERM_NONE) return CP_PERM_NONE;
    if (out_ff_path && storage_resolve_path(combined, out_ff_path, ff_len, NULL) != ESP_OK) {
        return CP_PERM_NONE;
    }
    return perm;
}

int cp_config_list_root_entries(const char *username, char out_names[][48], int max_entries)
{
    int cnt = 0;
    if (!s_has_acl) {
        storage_vol_info_t vols[6];
        int vn = storage_get_volumes(vols, 6, false);
        for (int i = 0; i < vn && cnt < max_entries; i++) {
            strlcpy(out_names[cnt++], vols[i].mount_name, 48);
        }
        return cnt;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int uidx = (username && username[0]) ? find_user_idx_locked(username) : -1;
    for (int i = 0; i < s_share_cnt && cnt < max_entries; i++) {
        cp_perm_t perm = s_shares[i].perm_anon;
        if (uidx >= 0 && s_shares[i].user_perms[uidx] > perm) perm = s_shares[i].user_perms[uidx];
        if (perm >= CP_PERM_READ) {
            const char *n = s_shares[i].mount[0] == '/' ? s_shares[i].mount + 1 : s_shares[i].mount;
            strlcpy(out_names[cnt++], n, 48);
        }
    }
    xSemaphoreGive(s_lock);
    return cnt;
}

static esp_err_t api_cp_login(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 512) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
    }
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    int r = httpd_req_recv(req, buf, req->content_len);
    if (r <= 0) { free(buf); return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Recv err"); }
    buf[r] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    const char *u = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "username")) : NULL;
    const char *p = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "password")) : NULL;

    bool ok = false;
    char uname[32] = {0};
    if (u && p) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int idx = find_user_idx_locked(u);
        if (idx >= 0 && strcmp(s_users[idx].password, p) == 0) {
            strlcpy(uname, s_users[idx].name, sizeof(uname));
            ok = true;
        }
        xSemaphoreGive(s_lock);
    }
    cJSON_Delete(root);

    if (!ok) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid credentials\"}");
    }

    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    char tok[33];
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) { tok[i * 2] = hex[rnd[i] >> 4]; tok[i * 2 + 1] = hex[rnd[i] & 0x0F]; }
    tok[32] = '\0';

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = 0;
    for (int i = 0; i < CP_MAX_SESS; i++) {
        if (!s_sessions[i].active) { slot = i; break; }
    }
    s_sessions[slot].active = true;
    strlcpy(s_sessions[slot].token, tok, sizeof(s_sessions[slot].token));
    strlcpy(s_sessions[slot].user, uname, sizeof(s_sessions[slot].user));
    s_sessions[slot].expires_us = esp_timer_get_time() + CP_SESS_TTL_US;
    xSemaphoreGive(s_lock);

    char cookie[96];
    snprintf(cookie, sizeof(cookie), "cp_user=%s; Path=/; HttpOnly; SameSite=Strict", tok);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t api_cp_logout(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Set-Cookie", "cp_user=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t api_cp_whoami(httpd_req_t *req)
{
    char user[32];
    cp_auth_get_user(req, user, sizeof(user));
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"acl\":%s,\"has_users\":%s,\"user\":\"%s\"}",
             s_has_acl ? "true" : "false", cp_config_has_users() ? "true" : "false", user);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

esp_err_t cp_auth_register_handlers(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = "/api/cp/login",  .method = HTTP_POST, .handler = api_cp_login },
        { .uri = "/api/cp/logout", .method = HTTP_POST, .handler = api_cp_logout },
        { .uri = "/api/cp/whoami", .method = HTTP_GET,  .handler = api_cp_whoami },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]), TAG, "register cp auth failed");
    }
    return ESP_OK;
}

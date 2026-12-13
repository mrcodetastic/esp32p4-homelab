#include "adblock_store.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "net_manager.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "usb_storage.h"
#include "wifi_manager.h"

static const char *TAG = "ab_store";

#define HASH_SLOTS       262144U
#define HASH_MASK        (HASH_SLOTS - 1U)
#define EXC_SLOTS        4096U
#define EXC_MASK         (EXC_SLOTS - 1U)
#define SNAP_MAGIC       0x41424B31U
#define ADBLOCK_CFG_PATH "0:/config/adblock.json"
#define ADBLOCK_SNP_PATH "0:/cache/adblock_hashes.bin"

static SemaphoreHandle_t s_lock = NULL;
static uint64_t *s_hash_table = NULL;
static uint64_t *s_exc_table = NULL;
static uint32_t s_domain_count = 0;

static adblock_config_t s_cfg = {0};
static char (*s_blacklist)[128] = NULL;
static int s_bl_count = 0;
static char (*s_whitelist)[128] = NULL;
static int s_wl_count = 0;

static int64_t s_pause_until_us = 0;
static volatile bool s_downloading = false;
static char s_last_err[96] = {0};

static uint64_t fnv1a_domain(const char *s)
{
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (unsigned char)tolower((unsigned char)*s++);
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static bool hash_insert(uint64_t *tbl, uint32_t mask, uint64_t h, uint32_t *cnt)
{
    uint32_t idx = (uint32_t)(h & mask);
    for (uint32_t step = 0; step < 64; step++) {
        uint32_t pos = (idx + step) & mask;
        if (tbl[pos] == h) return false;
        if (tbl[pos] == 0) {
            tbl[pos] = h;
            if (cnt) (*cnt)++;
            return true;
        }
    }
    return false;
}

static bool hash_contains(const uint64_t *tbl, uint32_t mask, uint64_t h)
{
    if (!tbl || h == 0) return false;
    uint32_t idx = (uint32_t)(h & mask);
    for (uint32_t step = 0; step < 64; step++) {
        uint32_t pos = (idx + step) & mask;
        if (tbl[pos] == 0) return false;
        if (tbl[pos] == h) return true;
    }
    return false;
}

static void normalize_domain(const char *src, char *dst, size_t dst_len)
{
    size_t i = 0;
    while (*src && (*src == ' ' || *src == '\t')) src++;
    while (*src && i + 1 < dst_len) {
        char c = (char)tolower((unsigned char)*src++);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        dst[i++] = c;
    }
    while (i > 0 && dst[i - 1] == '.') i--;
    dst[i] = '\0';
}

static void save_nvs_config_locked(void)
{
    nvs_handle_t h;
    if (nvs_open("cp_adblock", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "en", s_cfg.enabled ? 1 : 0);
        nvs_set_str(h, "dns1", s_cfg.dns1);
        nvs_set_str(h, "dns2", s_cfg.dns2);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void save_usb_config_locked(void)
{
    char cfg_path[64];
    if (!storage_config_path("adblock.json", cfg_path, sizeof(cfg_path))) return;
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddBoolToObject(root, "enabled", s_cfg.enabled);
    cJSON_AddStringToObject(root, "dns1", s_cfg.dns1);
    cJSON_AddStringToObject(root, "dns2", s_cfg.dns2);

    cJSON *urls = cJSON_AddArrayToObject(root, "list_urls");
    for (int i = 0; i < ADBLOCK_MAX_LISTS; i++) {
        cJSON_AddItemToArray(urls, cJSON_CreateString(s_cfg.list_urls[i]));
    }
    cJSON *bl = cJSON_AddArrayToObject(root, "blacklist");
    for (int i = 0; i < s_bl_count; i++) cJSON_AddItemToArray(bl, cJSON_CreateString(s_blacklist[i]));
    cJSON *wl = cJSON_AddArrayToObject(root, "whitelist");
    for (int i = 0; i < s_wl_count; i++) cJSON_AddItemToArray(wl, cJSON_CreateString(s_whitelist[i]));

    char *txt = cJSON_Print(root);
    cJSON_Delete(root);
    if (!txt) return;

    FIL *fp = malloc(sizeof(FIL));
    if (fp && f_open(fp, cfg_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
        UINT bw = 0;
        f_write(fp, txt, (UINT)strlen(txt), &bw);
        f_close(fp);
    }
    free(fp);
    free(txt);
}

static void load_usb_config_locked(void)
{
    char cfg_path[64];
    if (!storage_config_path("adblock.json", cfg_path, sizeof(cfg_path))) return;
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return;
    if (f_stat(cfg_path, fno) != FR_OK || fno->fsize == 0 || fno->fsize > 65536) {
        free(fno);
        save_usb_config_locked();
        return;
    }
    uint32_t sz = (uint32_t)fno->fsize;
    free(fno);

    FIL *fp = malloc(sizeof(FIL));
    char *buf = malloc(sz + 1);
    if (!fp || !buf) { free(fp); free(buf); return; }
    if (f_open(fp, cfg_path, FA_READ) == FR_OK) {
        UINT br = 0;
        f_read(fp, buf, sz, &br);
        f_close(fp);
        buf[br] = '\0';
        cJSON *root = cJSON_Parse(buf);
        if (root) {
            const cJSON *je = cJSON_GetObjectItem(root, "enabled");
            if (cJSON_IsBool(je)) s_cfg.enabled = cJSON_IsTrue(je);
            const cJSON *jd1 = cJSON_GetObjectItem(root, "dns1");
            if (cJSON_IsString(jd1) && jd1->valuestring[0]) strlcpy(s_cfg.dns1, jd1->valuestring, sizeof(s_cfg.dns1));
            const cJSON *jd2 = cJSON_GetObjectItem(root, "dns2");
            if (cJSON_IsString(jd2) && jd2->valuestring[0]) strlcpy(s_cfg.dns2, jd2->valuestring, sizeof(s_cfg.dns2));

            const cJSON *jurls = cJSON_GetObjectItem(root, "list_urls");
            if (cJSON_IsArray(jurls)) {
                for (int i = 0; i < ADBLOCK_MAX_LISTS; i++) {
                    const cJSON *it = cJSON_GetArrayItem(jurls, i);
                    if (cJSON_IsString(it)) strlcpy(s_cfg.list_urls[i], it->valuestring, sizeof(s_cfg.list_urls[i]));
                }
            }
            const cJSON *jbl = cJSON_GetObjectItem(root, "blacklist");
            if (cJSON_IsArray(jbl)) {
                s_bl_count = 0;
                const cJSON *it = NULL;
                cJSON_ArrayForEach(it, jbl) {
                    if (s_bl_count < ADBLOCK_MAX_CUSTOM && cJSON_IsString(it) && it->valuestring[0]) {
                        normalize_domain(it->valuestring, s_blacklist[s_bl_count++], 128);
                    }
                }
            }
            const cJSON *jwl = cJSON_GetObjectItem(root, "whitelist");
            if (cJSON_IsArray(jwl)) {
                s_wl_count = 0;
                const cJSON *it = NULL;
                cJSON_ArrayForEach(it, jwl) {
                    if (s_wl_count < ADBLOCK_MAX_CUSTOM && cJSON_IsString(it) && it->valuestring[0]) {
                        normalize_domain(it->valuestring, s_whitelist[s_wl_count++], 128);
                    }
                }
            }
            cJSON_Delete(root);
        }
    }
    free(fp);
    free(buf);
}

static bool parse_blocklist_line(char *line, char *out_dom, size_t out_len, bool *is_exc)
{
    *is_exc = false;
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0' || *p == '#' || *p == '!' || *p == '[') return false;

    // Strip inline comment
    char *hash = strchr(p, '#');
    if (hash) *hash = '\0';

    // Adblock exception @@||domain^
    if (strncmp(p, "@@||", 4) == 0) {
        *is_exc = true;
        p += 4;
    } else if (strncmp(p, "||", 2) == 0) {
        p += 2;
    } else if (strncmp(p, "*.", 2) == 0) {
        p += 2;
    } else if (strncmp(p, "0.0.0.0", 7) == 0 || strncmp(p, "127.0.0.1", 9) == 0) {
        while (*p && *p != ' ' && *p != '\t') p++;
        while (*p == ' ' || *p == '\t') p++;
    }

    // Skip rules with path/regex/options
    if (strchr(p, '/') || strchr(p, '*') || strchr(p, '?')) return false;
    char *caret = strchr(p, '^');
    if (caret) *caret = '\0';
    char *dollar = strchr(p, '$');
    if (dollar) {
        if (strstr(dollar, "badfilter")) return false;
        *dollar = '\0';
    }

    normalize_domain(p, out_dom, out_len);
    if (out_dom[0] == '\0' || !strchr(out_dom, '.')) return false;
    if (strcmp(out_dom, "localhost") == 0 || strcmp(out_dom, "local") == 0) return false;
    return true;
}

static void save_snapshot(const uint64_t *tbl, const uint64_t *exc, uint32_t cnt)
{
    char snp_path[64];
    if (!storage_config_cache_path("adblock_hashes.bin", snp_path, sizeof(snp_path))) return;
    FIL *fp = malloc(sizeof(FIL));
    if (!fp) return;
    if (f_open(fp, snp_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
        UINT bw = 0;
        uint32_t hdr[2] = { SNAP_MAGIC, cnt };
        f_write(fp, hdr, sizeof(hdr), &bw);
        f_write(fp, tbl, HASH_SLOTS * sizeof(uint64_t), &bw);
        f_write(fp, exc, EXC_SLOTS * sizeof(uint64_t), &bw);
        f_close(fp);
        ESP_LOGI(TAG, "Saved blocklist snapshot (%u domains) to %s", (unsigned)cnt, ADBLOCK_SNP_PATH);
    }
    free(fp);
}

static bool load_snapshot_locked(void)
{
    char snp_path[64];
    if (!storage_config_cache_path("adblock_hashes.bin", snp_path, sizeof(snp_path))) return false;
    FIL *fp = malloc(sizeof(FIL));
    if (!fp) return false;
    if (f_open(fp, snp_path, FA_READ) != FR_OK) {
        free(fp);
        return false;
    }
    UINT br = 0;
    uint32_t hdr[2] = {0};
    bool ok = (f_read(fp, hdr, sizeof(hdr), &br) == FR_OK && br == sizeof(hdr) && hdr[0] == SNAP_MAGIC);
    if (ok) {
        ok = (f_read(fp, s_hash_table, HASH_SLOTS * sizeof(uint64_t), &br) == FR_OK &&
              br == HASH_SLOTS * sizeof(uint64_t));
    }
    if (ok) {
        f_read(fp, s_exc_table, EXC_SLOTS * sizeof(uint64_t), &br);
        s_domain_count = hdr[1];
    }
    f_close(fp);
    free(fp);
    if (ok) {
        ESP_LOGI(TAG, "Restored %u blocked domains from USB snapshot", (unsigned)s_domain_count);
    }
    return ok;
}

static void download_task(void *arg)
{
    (void)arg;
    s_downloading = true;
    s_last_err[0] = '\0';

    uint64_t *stage_tbl = heap_caps_calloc(HASH_SLOTS, sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint64_t *stage_exc = heap_caps_calloc(EXC_SLOTS, sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *rx_buf = malloc(4097);
    if (!stage_tbl || !stage_exc || !rx_buf) {
        free(stage_tbl);
        free(stage_exc);
        free(rx_buf);
        strlcpy(s_last_err, "Out of memory", sizeof(s_last_err));
        s_downloading = false;
        vTaskDelete(NULL);
        return;
    }

    adblock_config_t cfg;
    adblock_get_config(&cfg);
    uint32_t stage_cnt = 0;
    int lists_ok = 0;

    for (int i = 0; i < ADBLOCK_MAX_LISTS; i++) {
        if (cfg.list_urls[i][0] == '\0') continue;

        ESP_LOGI(TAG, "Downloading blocklist %d: %s", i + 1, cfg.list_urls[i]);
        esp_http_client_config_t hcfg = {
            .url = cfg.list_urls[i],
            .timeout_ms = 15000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .max_redirection_count = 4,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
        if (!cli) continue;
        if (esp_http_client_open(cli, 0) != ESP_OK) {
            esp_http_client_cleanup(cli);
            continue;
        }
        esp_http_client_fetch_headers(cli);
        if (esp_http_client_get_status_code(cli) != 200) {
            esp_http_client_close(cli);
            esp_http_client_cleanup(cli);
            continue;
        }

        lists_ok++;
        size_t carry = 0;
        char dom[128];
        while (1) {
            int r = esp_http_client_read(cli, rx_buf + carry, 4096 - (int)carry);
            if (r <= 0) break;
            size_t total = carry + (size_t)r;
            rx_buf[total] = '\0';

            char *line = rx_buf;
            char *nl;
            while ((nl = strchr(line, '\n')) != NULL) {
                *nl = '\0';
                bool is_exc = false;
                if (parse_blocklist_line(line, dom, sizeof(dom), &is_exc)) {
                    uint64_t h = fnv1a_domain(dom);
                    if (is_exc) hash_insert(stage_exc, EXC_MASK, h, NULL);
                    else hash_insert(stage_tbl, HASH_MASK, h, &stage_cnt);
                }
                line = nl + 1;
            }
            carry = strlen(line);
            if (carry > 0 && carry < 512) {
                memmove(rx_buf, line, carry);
            } else {
                carry = 0;
            }
        }
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
    }

    free(rx_buf);

    if (lists_ok > 0 && stage_cnt > 0) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint64_t *old_t = s_hash_table;
        uint64_t *old_e = s_exc_table;
        s_hash_table = stage_tbl;
        s_exc_table = stage_exc;
        s_domain_count = stage_cnt;
        xSemaphoreGive(s_lock);
        free(old_t);
        free(old_e);
        save_snapshot(s_hash_table, s_exc_table, s_domain_count);
        ESP_LOGI(TAG, "Blocklist reload complete: %u unique domains", (unsigned)s_domain_count);
    } else {
        free(stage_tbl);
        free(stage_exc);
        strlcpy(s_last_err, "Download failed or empty list", sizeof(s_last_err));
        ESP_LOGW(TAG, "Blocklist download failed; keeping previous list (%u domains)", (unsigned)s_domain_count);
    }

    s_downloading = false;
    vTaskDelete(NULL);
}

esp_err_t adblock_store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_hash_table = heap_caps_calloc(HASH_SLOTS, sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_exc_table = heap_caps_calloc(EXC_SLOTS, sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_blacklist = heap_caps_calloc(ADBLOCK_MAX_CUSTOM, 128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_whitelist = heap_caps_calloc(ADBLOCK_MAX_CUSTOM, 128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lock || !s_hash_table || !s_exc_table || !s_blacklist || !s_whitelist) {
        return ESP_ERR_NO_MEM;
    }

    s_cfg.enabled = true;
    strlcpy(s_cfg.dns1, CONFIG_COPYPARTY_ADBLOCK_DNS1, sizeof(s_cfg.dns1));
    strlcpy(s_cfg.dns2, CONFIG_COPYPARTY_ADBLOCK_DNS2, sizeof(s_cfg.dns2));
    strlcpy(s_cfg.list_urls[0],
            "https://raw.githubusercontent.com/hagezi/dns-blocklists/main/domains/light.txt",
            sizeof(s_cfg.list_urls[0]));

    nvs_handle_t h;
    if (nvs_open("cp_adblock", NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 1;
        if (nvs_get_u8(h, "en", &en) == ESP_OK) s_cfg.enabled = (en != 0);
        size_t l1 = sizeof(s_cfg.dns1), l2 = sizeof(s_cfg.dns2);
        nvs_get_str(h, "dns1", s_cfg.dns1, &l1);
        nvs_get_str(h, "dns2", s_cfg.dns2, &l2);
        nvs_close(h);
    }
    return ESP_OK;
}

void adblock_store_on_usb_mount(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    load_usb_config_locked();
    bool has_snap = load_snapshot_locked();
    xSemaphoreGive(s_lock);

    if (!has_snap) {
        net_status_t eth;
        net_manager_get_status(&eth);
        wifi_status_t wifi;
        wifi_manager_get_status(&wifi);
        if (eth.has_ip || wifi.sta_has_ip) {
            adblock_trigger_reload();
        }
    }
}

void adblock_trigger_reload(void)
{
    if (s_downloading) return;
    xTaskCreate(download_task, "ab_dl", 8192, NULL, 2, NULL);
}

adblock_verdict_t adblock_check_domain(const char *domain, char *matched_rule, size_t rule_len)
{
    if (!domain || !domain[0]) return ADBLOCK_ALLOW;
    char norm[128];
    normalize_domain(domain, norm, sizeof(norm));

    xSemaphoreTake(s_lock, portMAX_DELAY);

    // 1. Check custom whitelist (exact or parent)
    for (const char *p = norm; p && *p; ) {
        for (int i = 0; i < s_wl_count; i++) {
            if (strcmp(p, s_whitelist[i]) == 0) {
                if (matched_rule) strlcpy(matched_rule, s_whitelist[i], rule_len);
                xSemaphoreGive(s_lock);
                return ADBLOCK_WHITELISTED;
            }
        }
        if (hash_contains(s_exc_table, EXC_MASK, fnv1a_domain(p))) {
            if (matched_rule) strlcpy(matched_rule, p, rule_len);
            xSemaphoreGive(s_lock);
            return ADBLOCK_WHITELISTED;
        }
        const char *dot = strchr(p, '.');
        p = dot ? dot + 1 : NULL;
    }

    // 2. Check custom blacklist (exact or parent)
    for (const char *p = norm; p && *p; ) {
        for (int i = 0; i < s_bl_count; i++) {
            if (strcmp(p, s_blacklist[i]) == 0) {
                if (matched_rule) strlcpy(matched_rule, s_blacklist[i], rule_len);
                xSemaphoreGive(s_lock);
                return ADBLOCK_BLOCKED_CUSTOM;
            }
        }
        const char *dot = strchr(p, '.');
        p = dot ? dot + 1 : NULL;
    }

    // 3. Check PSRAM blocklist hash table (exact or parent)
    for (const char *p = norm; p && *p; ) {
        if (hash_contains(s_hash_table, HASH_MASK, fnv1a_domain(p))) {
            if (matched_rule) strlcpy(matched_rule, p, rule_len);
            xSemaphoreGive(s_lock);
            return ADBLOCK_BLOCKED_LIST;
        }
        const char *dot = strchr(p, '.');
        p = dot ? dot + 1 : NULL;
    }

    xSemaphoreGive(s_lock);
    return ADBLOCK_ALLOW;
}

void adblock_pause(uint32_t seconds)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pause_until_us = esp_timer_get_time() + (int64_t)seconds * 1000000LL;
    xSemaphoreGive(s_lock);
}

void adblock_resume(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pause_until_us = 0;
    xSemaphoreGive(s_lock);
}

uint32_t adblock_pause_remaining_sec(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t rem = s_pause_until_us - esp_timer_get_time();
    xSemaphoreGive(s_lock);
    return (rem > 0) ? (uint32_t)(rem / 1000000LL) : 0;
}

bool adblock_is_blocking_active(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_cfg.enabled && (s_pause_until_us == 0 || esp_timer_get_time() >= s_pause_until_us);
    xSemaphoreGive(s_lock);
    return active;
}

void adblock_get_config(adblock_config_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

esp_err_t adblock_set_config(const adblock_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = *cfg;
    save_nvs_config_locked();
    save_usb_config_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t adblock_set_enabled(bool en)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg.enabled = en;
    if (en) s_pause_until_us = 0;
    save_nvs_config_locked();
    save_usb_config_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int adblock_get_custom_list(bool is_allow, char out_domains[][128], int max_items)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int cnt = is_allow ? s_wl_count : s_bl_count;
    int n = cnt < max_items ? cnt : max_items;
    for (int i = 0; i < n; i++) {
        strlcpy(out_domains[i], is_allow ? s_whitelist[i] : s_blacklist[i], 128);
    }
    xSemaphoreGive(s_lock);
    return n;
}

esp_err_t adblock_add_custom(bool is_allow, const char *domain)
{
    char norm[128];
    normalize_domain(domain, norm, sizeof(norm));
    if (!norm[0]) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    char (*arr)[128] = is_allow ? s_whitelist : s_blacklist;
    int *cnt = is_allow ? &s_wl_count : &s_bl_count;
    for (int i = 0; i < *cnt; i++) {
        if (strcmp(arr[i], norm) == 0) {
            xSemaphoreGive(s_lock);
            return ESP_OK;
        }
    }
    if (*cnt < ADBLOCK_MAX_CUSTOM) {
        strlcpy(arr[(*cnt)++], norm, 128);
        save_usb_config_locked();
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t adblock_del_custom(bool is_allow, const char *domain)
{
    char norm[128];
    normalize_domain(domain, norm, sizeof(norm));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    char (*arr)[128] = is_allow ? s_whitelist : s_blacklist;
    int *cnt = is_allow ? &s_wl_count : &s_bl_count;
    for (int i = 0; i < *cnt; i++) {
        if (strcmp(arr[i], norm) == 0) {
            for (int j = i; j + 1 < *cnt; j++) {
                strlcpy(arr[j], arr[j + 1], 128);
            }
            (*cnt)--;
            save_usb_config_locked();
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

uint32_t adblock_get_domain_count(void) { return s_domain_count; }
bool adblock_is_downloading(void) { return s_downloading; }
const char *adblock_get_last_error(void) { return s_last_err; }

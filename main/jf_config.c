#include "jf_config.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "ff.h"
#include "usb_storage.h"

static const char *TAG = "jf_cfg";

static uint64_t fnv1a_64_seed(const char *s, uint64_t seed)
{
    uint64_t h = seed;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

void jf_make_id(const char *key, char out_id[33])
{
    uint64_t h1 = fnv1a_64_seed(key ? key : "", 14695981039346656037ULL);
    uint64_t h2 = fnv1a_64_seed(key ? key : "", 0x9e3779b97f4a7c15ULL ^ h1);
    snprintf(out_id, 33, "%016" PRIx64 "%016" PRIx64, h1, h2);
}

const char *jf_lib_type_to_str(jf_library_type_t t)
{
    switch (t) {
    case JF_LIB_MOVIES:     return "movies";
    case JF_LIB_TVSHOWS:    return "tvshows";
    case JF_LIB_HOMEVIDEOS: return "homevideos";
    case JF_LIB_MUSIC:      return "music";
    default:                return "movies";
    }
}

static jf_library_type_t parse_lib_type(const char *s)
{
    if (!s) return JF_LIB_MOVIES;
    if (strcasecmp(s, "tvshows") == 0 || strcasecmp(s, "tv") == 0) return JF_LIB_TVSHOWS;
    if (strcasecmp(s, "homevideos") == 0 || strcasecmp(s, "home") == 0) return JF_LIB_HOMEVIDEOS;
    if (strcasecmp(s, "music") == 0) return JF_LIB_MUSIC;
    return JF_LIB_MOVIES;
}

void jf_config_fill_defaults(jf_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
#ifdef CONFIG_COPYPARTY_JELLYFIN_SERVER_NAME
    strlcpy(cfg->server_name, CONFIG_COPYPARTY_JELLYFIN_SERVER_NAME, sizeof(cfg->server_name));
#else
    strlcpy(cfg->server_name, "ESP32-P4 Jellyfin", sizeof(cfg->server_name));
#endif
    strlcpy(cfg->server_version, JF_DEFAULT_SERVER_VERSION, sizeof(cfg->server_version));
#ifdef CONFIG_COPYPARTY_JELLYFIN_PORT
    cfg->port = CONFIG_COPYPARTY_JELLYFIN_PORT;
#else
    cfg->port = 8096;
#endif
    cfg->scrape_online = true;

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_ETH);
    char mac_key[32];
    snprintf(mac_key, sizeof(mac_key), "jf-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    jf_make_id(mac_key, cfg->server_id);

    cfg->user_count = 1;
    strlcpy(cfg->users[0].name, "family", sizeof(cfg->users[0].name));
    cfg->users[0].password[0] = '\0';
    jf_make_id("user:family", cfg->users[0].id);

    char vol_name[12] = "usb0";
    if (usb_storage_is_mounted()) {
        storage_get_config_vol_name(vol_name, sizeof(vol_name));
    }
    cfg->library_count = 3;
    strlcpy(cfg->libraries[0].name, "Movies", sizeof(cfg->libraries[0].name));
    snprintf(cfg->libraries[0].path, sizeof(cfg->libraries[0].path), "/%s/media/movies", vol_name);
    cfg->libraries[0].type = JF_LIB_MOVIES;

    strlcpy(cfg->libraries[1].name, "TV Shows", sizeof(cfg->libraries[1].name));
    snprintf(cfg->libraries[1].path, sizeof(cfg->libraries[1].path), "/%s/media/tv", vol_name);
    cfg->libraries[1].type = JF_LIB_TVSHOWS;

    strlcpy(cfg->libraries[2].name, "Home Videos", sizeof(cfg->libraries[2].name));
    snprintf(cfg->libraries[2].path, sizeof(cfg->libraries[2].path), "/%s/media/home", vol_name);
    cfg->libraries[2].type = JF_LIB_HOMEVIDEOS;
}

static void write_default_json_file(const jf_config_t *cfg)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddStringToObject(root, "server_name", cfg->server_name);
    cJSON_AddNumberToObject(root, "port", cfg->port);
    cJSON_AddStringToObject(root, "tmdb_api_key", cfg->tmdb_api_key);
    cJSON_AddBoolToObject(root, "scrape_online", cfg->scrape_online);

    cJSON *users = cJSON_AddArrayToObject(root, "users");
    for (int i = 0; i < cfg->user_count; i++) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "name", cfg->users[i].name);
        cJSON_AddStringToObject(u, "password", cfg->users[i].password);
        cJSON_AddItemToArray(users, u);
    }

    cJSON *libs = cJSON_AddArrayToObject(root, "libraries");
    for (int i = 0; i < cfg->library_count; i++) {
        cJSON *l = cJSON_CreateObject();
        cJSON_AddStringToObject(l, "name", cfg->libraries[i].name);
        cJSON_AddStringToObject(l, "path", cfg->libraries[i].path);
        cJSON_AddStringToObject(l, "type", jf_lib_type_to_str(cfg->libraries[i].type));
        cJSON_AddItemToArray(libs, l);
    }

    char *txt = cJSON_Print(root);
    cJSON_Delete(root);
    if (!txt) return;

    char cfg_path[64];
    if (!storage_config_path("jellyfin.json", cfg_path, sizeof(cfg_path))) return;

    FIL *fp = malloc(sizeof(FIL));
    if (fp) {
        if (f_open(fp, cfg_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
            UINT bw = 0;
            f_write(fp, txt, (UINT)strlen(txt), &bw);
            f_close(fp);
            ESP_LOGI(TAG, "Created default %s", cfg_path);
        }
        free(fp);
    }
    free(txt);
}

esp_err_t jf_config_load_or_create(jf_config_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    jf_config_fill_defaults(out);

    char cfg_path[64];
    if (!storage_config_path("jellyfin.json", cfg_path, sizeof(cfg_path))) return ESP_OK;

    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return ESP_ERR_NO_MEM;
    FRESULT fr = f_stat(cfg_path, fno);
    uint64_t sz = (uint64_t)fno->fsize;
    free(fno);

    if (fr != FR_OK || sz == 0 || sz > 32768) {
        write_default_json_file(out);
        return ESP_OK;
    }

    FIL *fp = malloc(sizeof(FIL));
    char *buf = malloc((size_t)sz + 1);
    if (!fp || !buf) {
        free(fp);
        free(buf);
        return ESP_ERR_NO_MEM;
    }

    if (f_open(fp, cfg_path, FA_READ) != FR_OK) {
        free(fp);
        free(buf);
        return ESP_OK;
    }
    UINT br = 0;
    f_read(fp, buf, (UINT)sz, &br);
    f_close(fp);
    free(fp);
    buf[br] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        ESP_LOGW(TAG, "Malformed %s; using defaults", cfg_path);
        return ESP_OK;
    }

    const cJSON *j_name = cJSON_GetObjectItem(root, "server_name");
    if (cJSON_IsString(j_name) && j_name->valuestring[0]) {
        strlcpy(out->server_name, j_name->valuestring, sizeof(out->server_name));
    }
    const cJSON *j_ver = cJSON_GetObjectItem(root, "server_version");
    if (cJSON_IsString(j_ver) && j_ver->valuestring[0]) {
        strlcpy(out->server_version, j_ver->valuestring, sizeof(out->server_version));
    }
    const cJSON *j_port = cJSON_GetObjectItem(root, "port");
    if (cJSON_IsNumber(j_port) && j_port->valueint > 0 && j_port->valueint <= 65535) {
        out->port = (uint16_t)j_port->valueint;
    }
    const cJSON *j_tmdb = cJSON_GetObjectItem(root, "tmdb_api_key");
    if (cJSON_IsString(j_tmdb)) {
        strlcpy(out->tmdb_api_key, j_tmdb->valuestring, sizeof(out->tmdb_api_key));
    }
    const cJSON *j_scrape = cJSON_GetObjectItem(root, "scrape_online");
    if (cJSON_IsBool(j_scrape)) {
        out->scrape_online = cJSON_IsTrue(j_scrape);
    }

    const cJSON *j_users = cJSON_GetObjectItem(root, "users");
    if (cJSON_IsArray(j_users) && cJSON_GetArraySize(j_users) > 0) {
        out->user_count = 0;
        const cJSON *u = NULL;
        cJSON_ArrayForEach(u, j_users) {
            if (out->user_count >= JF_MAX_USERS) break;
            const cJSON *un = cJSON_GetObjectItem(u, "name");
            const cJSON *up = cJSON_GetObjectItem(u, "password");
            if (!cJSON_IsString(un) || !un->valuestring[0]) continue;
            jf_user_cfg_t *dst = &out->users[out->user_count++];
            strlcpy(dst->name, un->valuestring, sizeof(dst->name));
            strlcpy(dst->password, cJSON_IsString(up) ? up->valuestring : "", sizeof(dst->password));
            char ukey[48];
            snprintf(ukey, sizeof(ukey), "user:%s", dst->name);
            jf_make_id(ukey, dst->id);
        }
    }

    const cJSON *j_libs = cJSON_GetObjectItem(root, "libraries");
    if (cJSON_IsArray(j_libs) && cJSON_GetArraySize(j_libs) > 0) {
        out->library_count = 0;
        const cJSON *l = NULL;
        cJSON_ArrayForEach(l, j_libs) {
            if (out->library_count >= JF_MAX_LIBRARIES) break;
            const cJSON *ln = cJSON_GetObjectItem(l, "name");
            const cJSON *lp = cJSON_GetObjectItem(l, "path");
            const cJSON *lt = cJSON_GetObjectItem(l, "type");
            if (!cJSON_IsString(ln) || !cJSON_IsString(lp)) continue;
            jf_library_cfg_t *dst = &out->libraries[out->library_count++];
            strlcpy(dst->name, ln->valuestring, sizeof(dst->name));
            strlcpy(dst->path, lp->valuestring, sizeof(dst->path));
            dst->type = parse_lib_type(cJSON_IsString(lt) ? lt->valuestring : "movies");
        }
    }

    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded %s (%d users, %d libraries, scrape=%d)",
             cfg_path, out->user_count, out->library_count, out->scrape_online);
    return ESP_OK;
}

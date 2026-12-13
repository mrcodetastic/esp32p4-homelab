#include "jf_server.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "ff.h"
#include "jf_catalog.h"
#include "jf_config.h"
#include "mime_types.h"

static const char *TAG = "jf_http";

#define JF_STREAM_BUF_SZ (64 * 1024)

static void add_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, DELETE, HEAD, OPTIONS");
}

static esp_err_t send_json(httpd_req_t *req, cJSON *obj)
{
    add_cors(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!txt) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    esp_err_t err = httpd_resp_sendstr(req, txt);
    free(txt);
    return err;
}

static char *read_req_body(httpd_req_t *req, size_t max_len)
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

static void extract_path_no_query(const char *uri, char *out, size_t out_len)
{
    const char *q = strchr(uri, '?');
    size_t len = q ? (size_t)(q - uri) : strlen(uri);
    if (len >= out_len) len = out_len - 1;
    memcpy(out, uri, len);
    out[len] = '\0';
}

/* Build a Jellyfin MediaSource object for Direct Play */
static cJSON *build_media_source(const jf_item_t *it)
{
    cJSON *ms = cJSON_CreateObject();
    cJSON_AddStringToObject(ms, "Id", it->id);
    cJSON_AddStringToObject(ms, "Path", it->path);
    cJSON_AddStringToObject(ms, "Protocol", "File");
    cJSON_AddStringToObject(ms, "Container", it->probe.container);
    cJSON_AddNumberToObject(ms, "Size", (double)it->file_size);
    cJSON_AddStringToObject(ms, "Name", it->name);
    cJSON_AddBoolToObject(ms, "IsRemote", false);
    cJSON_AddBoolToObject(ms, "SupportsTranscoding", false);
    cJSON_AddBoolToObject(ms, "SupportsDirectStream", true);
    cJSON_AddBoolToObject(ms, "SupportsDirectPlay", true);
    cJSON_AddBoolToObject(ms, "IsInfiniteStream", false);
    cJSON_AddBoolToObject(ms, "RequiresOpening", false);
    cJSON_AddBoolToObject(ms, "RequiresClosing", false);
    cJSON_AddNumberToObject(ms, "RunTimeTicks", (double)it->probe.runtime_ticks);
    if (it->probe.bitrate > 0) {
        cJSON_AddNumberToObject(ms, "Bitrate", (double)it->probe.bitrate);
    }

    char stream_url[144];
    snprintf(stream_url, sizeof(stream_url), "/Videos/%s/stream.%s?static=true&MediaSourceId=%s",
             it->id, it->probe.container, it->id);
    cJSON_AddStringToObject(ms, "DirectStreamUrl", stream_url);

    cJSON *streams = cJSON_AddArrayToObject(ms, "MediaStreams");
    cJSON *vs = cJSON_CreateObject();
    cJSON_AddStringToObject(vs, "Type", "Video");
    cJSON_AddNumberToObject(vs, "Index", 0);
    cJSON_AddStringToObject(vs, "Codec", it->probe.video_codec);
    cJSON_AddNumberToObject(vs, "Width", it->probe.width);
    cJSON_AddNumberToObject(vs, "Height", it->probe.height);
    cJSON_AddBoolToObject(vs, "IsDefault", true);
    cJSON_AddItemToArray(streams, vs);

    cJSON *as = cJSON_CreateObject();
    cJSON_AddStringToObject(as, "Type", "Audio");
    cJSON_AddNumberToObject(as, "Index", 1);
    cJSON_AddStringToObject(as, "Codec", it->probe.audio_codec);
    cJSON_AddNumberToObject(as, "Channels", 2);
    cJSON_AddBoolToObject(as, "IsDefault", true);
    cJSON_AddItemToArray(streams, as);

    if (it->sub_path[0]) {
        cJSON *ss = cJSON_CreateObject();
        cJSON_AddStringToObject(ss, "Type", "Subtitle");
        cJSON_AddNumberToObject(ss, "Index", 2);
        cJSON_AddStringToObject(ss, "Codec", it->sub_fmt);
        cJSON_AddStringToObject(ss, "DeliveryMethod", "External");
        char sub_url[128];
        snprintf(sub_url, sizeof(sub_url), "/Videos/%s/%s/Subtitles/2/Stream.%s",
                 it->id, it->id, it->sub_fmt);
        cJSON_AddStringToObject(ss, "DeliveryUrl", sub_url);
        cJSON_AddBoolToObject(ss, "IsExternal", true);
        cJSON_AddItemToArray(streams, ss);
    }
    return ms;
}

static cJSON *build_item_dto(const jf_item_t *it, const char *server_id, bool full)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "Name", it->name);
    cJSON_AddStringToObject(o, "ServerId", server_id);
    cJSON_AddStringToObject(o, "Id", it->id);
    cJSON_AddStringToObject(o, "Type", jf_item_type_to_str(it->type));
    if (it->parent_id[0]) cJSON_AddStringToObject(o, "ParentId", it->parent_id);
    if (it->series_id[0]) cJSON_AddStringToObject(o, "SeriesId", it->series_id);

    bool is_folder = (it->type == JF_ITEM_LIBRARY || it->type == JF_ITEM_SERIES || it->type == JF_ITEM_SEASON);
    cJSON_AddBoolToObject(o, "IsFolder", is_folder);
    if (it->type == JF_ITEM_LIBRARY) {
        cJSON_AddStringToObject(o, "CollectionType", jf_lib_type_to_str(it->lib_type));
    }
    if (!is_folder) {
        cJSON_AddStringToObject(o, "MediaType", "Video");
        cJSON_AddStringToObject(o, "Container", it->probe.container);
        cJSON_AddNumberToObject(o, "RunTimeTicks", (double)it->probe.runtime_ticks);
    }
    if (it->year > 0) cJSON_AddNumberToObject(o, "ProductionYear", it->year);
    if (it->rating > 0.0f) cJSON_AddNumberToObject(o, "CommunityRating", it->rating);
    if (it->type == JF_ITEM_EPISODE) {
        cJSON_AddNumberToObject(o, "ParentIndexNumber", it->season_num);
        cJSON_AddNumberToObject(o, "IndexNumber", it->episode_num);
    } else if (it->type == JF_ITEM_SEASON) {
        cJSON_AddNumberToObject(o, "IndexNumber", it->season_num);
    }
    if (full && it->overview[0]) {
        cJSON_AddStringToObject(o, "Overview", it->overview);
    }

    cJSON *img_tags = cJSON_AddObjectToObject(o, "ImageTags");
    if (it->has_primary_img) {
        cJSON_AddStringToObject(img_tags, "Primary", it->id);
    }
    cJSON *bdrop = cJSON_AddArrayToObject(o, "BackdropImageTags");
    if (it->has_backdrop_img) {
        cJSON_AddItemToArray(bdrop, cJSON_CreateString(it->id));
    }

    cJSON *ud = cJSON_AddObjectToObject(o, "UserData");
    cJSON_AddNumberToObject(ud, "PlaybackPositionTicks", (double)it->playback_ticks);
    cJSON_AddBoolToObject(ud, "Played", it->played);
    cJSON_AddNumberToObject(ud, "PlayCount", it->played ? 1 : 0);
    cJSON_AddBoolToObject(ud, "IsFavorite", false);

    if (full && !is_folder) {
        cJSON *ms_arr = cJSON_AddArrayToObject(o, "MediaSources");
        cJSON_AddItemToArray(ms_arr, build_media_source(it));
    }
    return o;
}

static bool str_ci_contains(const char *hay, const char *needle)
{
    if (!needle || !*needle) return true;
    size_t nlen = strlen(needle);
    for (const char *h = hay; *h; h++) {
        size_t i = 0;
        while (i < nlen && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return true;
    }
    return false;
}

/* ---------- Stream video or subtitle with 64-bit HTTP Range ---------- */
static esp_err_t stream_ff_file(httpd_req_t *req, const char *ff_path, const char *mime, bool is_head)
{
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    if (f_stat(ff_path, fno) != FR_OK || (fno->fattrib & AM_DIR)) {
        free(fno);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    }
    uint64_t fsize = (uint64_t)fno->fsize;
    free(fno);

    uint64_t start = 0;
    uint64_t end = fsize > 0 ? fsize - 1 : 0;
    bool partial = false;

    char rhdr[96] = {0};
    if (httpd_req_get_hdr_value_str(req, "Range", rhdr, sizeof(rhdr)) == ESP_OK &&
        strncasecmp(rhdr, "bytes=", 6) == 0 && fsize > 0) {
        const char *dash = strchr(rhdr + 6, '-');
        if (dash) {
            if (dash == rhdr + 6) {
                uint64_t suf = strtoull(dash + 1, NULL, 10);
                start = (suf >= fsize) ? 0 : (fsize - suf);
            } else {
                start = strtoull(rhdr + 6, NULL, 10);
                if (dash[1] != '\0') end = strtoull(dash + 1, NULL, 10);
            }
            if (start >= fsize || start > end) {
                char cr[64];
                snprintf(cr, sizeof(cr), "bytes */%" PRIu64, fsize);
                httpd_resp_set_status(req, "416 Range Not Satisfiable");
                httpd_resp_set_hdr(req, "Content-Range", cr);
                return httpd_resp_send(req, NULL, 0);
            }
            if (end >= fsize) end = fsize - 1;
            partial = true;
        }
    }

    add_cors(req);
    httpd_resp_set_type(req, mime);
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");

    char cr[96];
    if (partial) {
        httpd_resp_set_status(req, "206 Partial Content");
        snprintf(cr, sizeof(cr), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64, start, end, fsize);
        httpd_resp_set_hdr(req, "Content-Range", cr);
    }

    if (is_head) {
        return httpd_resp_send(req, NULL, 0);
    }

    FIL *fp = malloc(sizeof(FIL));
    uint8_t *buf = heap_caps_malloc(JF_STREAM_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fp || !buf) {
        free(fp);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    if (f_open(fp, ff_path, FA_READ) != FR_OK) {
        free(fp);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Open failed");
    }
    if (start > 0) f_lseek(fp, (FSIZE_t)start);

    uint64_t left = (fsize == 0) ? 0 : (end - start + 1);
    esp_err_t res = ESP_OK;
    while (left > 0) {
        UINT to_read = (left < JF_STREAM_BUF_SZ) ? (UINT)left : (UINT)JF_STREAM_BUF_SZ;
        UINT br = 0;
        if (f_read(fp, buf, to_read, &br) != FR_OK || br == 0) break;
        res = httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)br);
        if (res != ESP_OK) break;
        left -= br;
    }
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, NULL, 0);

    f_close(fp);
    free(fp);
    free(buf);
    return res;
}

/* ---------- Main Wildcard Dispatcher ---------- */
static esp_err_t jf_dispatch(httpd_req_t *req)
{
    if (req->method == HTTP_OPTIONS) {
        add_cors(req);
        return httpd_resp_send(req, NULL, 0);
    }

    char path[256];
    extract_path_no_query(req->uri, path, sizeof(path));

    char query[256] = {0};
    httpd_req_get_url_query_str(req, query, sizeof(query));

    jf_config_t cfg;
    jf_catalog_get_config(&cfg);
    bool is_head = (req->method == HTTP_HEAD);

    /* ---- System & Ping ---- */
    if (strcasecmp(path, "/System/Ping") == 0) {
        add_cors(req);
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "Jellyfin Server");
    }
    if (strcasecmp(path, "/System/Info/Public") == 0 || strcasecmp(path, "/System/Info") == 0) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ServerName", cfg.server_name);
        cJSON_AddStringToObject(o, "Version", "10.9.11");
        cJSON_AddStringToObject(o, "ProductName", "Jellyfin Server");
        cJSON_AddStringToObject(o, "OperatingSystem", "ESP-IDF");
        cJSON_AddStringToObject(o, "Id", cfg.server_id);
        cJSON_AddBoolToObject(o, "StartupWizardCompleted", true);
        return send_json(req, o);
    }
    if (strcasecmp(path, "/Branding/Configuration") == 0) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "LoginDisclaimer", "");
        cJSON_AddStringToObject(o, "CustomCss", "");
        return send_json(req, o);
    }
    if (strcasecmp(path, "/QuickConnect/Enabled") == 0) {
        add_cors(req);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "false");
    }

    /* ---- Users & Auth ---- */
    if (strcasecmp(path, "/Users/Public") == 0) {
        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < cfg.user_count; i++) {
            cJSON *u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "Name", cfg.users[i].name);
            cJSON_AddStringToObject(u, "ServerId", cfg.server_id);
            cJSON_AddStringToObject(u, "Id", cfg.users[i].id);
            cJSON_AddBoolToObject(u, "HasPassword", cfg.users[i].password[0] != '\0');
            cJSON_AddBoolToObject(u, "HasConfiguredPassword", cfg.users[i].password[0] != '\0');
            cJSON_AddItemToArray(arr, u);
        }
        return send_json(req, arr);
    }
    if (strcasecmp(path, "/Users/AuthenticateByName") == 0 && req->method == HTTP_POST) {
        char *body = read_req_body(req, 1024);
        cJSON *root = body ? cJSON_Parse(body) : NULL;
        free(body);
        const char *uname = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "Username")) : NULL;
        const char *upass = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "Pw")) : "";
        if (!upass) upass = "";

        const jf_user_cfg_t *matched = NULL;
        for (int i = 0; i < cfg.user_count; i++) {
            if (uname && strcasecmp(uname, cfg.users[i].name) == 0) {
                if (cfg.users[i].password[0] == '\0' || strcmp(upass, cfg.users[i].password) == 0) {
                    matched = &cfg.users[i];
                }
                break;
            }
        }
        cJSON_Delete(root);
        if (!matched) {
            return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Invalid credentials");
        }

        cJSON *resp = cJSON_CreateObject();
        cJSON *u = cJSON_AddObjectToObject(resp, "User");
        cJSON_AddStringToObject(u, "Name", matched->name);
        cJSON_AddStringToObject(u, "ServerId", cfg.server_id);
        cJSON_AddStringToObject(u, "Id", matched->id);
        cJSON_AddBoolToObject(u, "HasPassword", matched->password[0] != '\0');
        cJSON_AddStringToObject(resp, "AccessToken", matched->id);
        cJSON_AddStringToObject(resp, "ServerId", cfg.server_id);
        return send_json(req, resp);
    }
    if (strncasecmp(path, "/Sessions/Capabilities", 22) == 0 ||
        strcasecmp(path, "/Sessions/Logout") == 0) {
        add_cors(req);
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }
    if (strncasecmp(path, "/DisplayPreferences/", 20) == 0) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddObjectToObject(o, "CustomPrefs");
        return send_json(req, o);
    }

    /* ---- Library Refresh ---- */
    if (strcasecmp(path, "/Library/Refresh") == 0 && req->method == HTTP_POST) {
        jf_catalog_trigger_scan();
        add_cors(req);
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }

    /* ---- Playback Reporting ---- */
    if (strncasecmp(path, "/Sessions/Playing", 17) == 0 && req->method == HTTP_POST) {
        char *body = read_req_body(req, 2048);
        cJSON *root = body ? cJSON_Parse(body) : NULL;
        free(body);
        if (root) {
            const char *iid = cJSON_GetStringValue(cJSON_GetObjectItem(root, "ItemId"));
            const cJSON *jpos = cJSON_GetObjectItem(root, "PositionTicks");
            uint64_t ticks = cJSON_IsNumber(jpos) ? (uint64_t)jpos->valuedouble : 0;
            if (iid) jf_catalog_update_playback(iid, ticks, false, false);
            cJSON_Delete(root);
        }
        add_cors(req);
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }

    /* ---- Video Streaming (/Videos/{id}/stream...) & Subtitles ---- */
    if (strncasecmp(path, "/Videos/", 8) == 0) {
        char id[33] = {0};
        const char *p = path + 8;
        const char *sl = strchr(p, '/');
        if (sl && (size_t)(sl - p) < sizeof(id)) {
            memcpy(id, p, (size_t)(sl - p));
            jf_item_t it;
            if (!jf_catalog_get_item(id, &it)) {
                return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Item not found");
            }
            if (strstr(sl, "/Subtitles/") != NULL && it.sub_path[0]) {
                const char *smime = (strcasecmp(it.sub_fmt, "vtt") == 0) ? "text/vtt; charset=utf-8" : "application/x-subrip; charset=utf-8";
                return stream_ff_file(req, it.sub_path, smime, is_head);
            }
            if (strncasecmp(sl, "/stream", 7) == 0) {
                return stream_ff_file(req, it.path, cp_mime_from_filename(it.path), is_head);
            }
        }
    }

    /* ---- Images (/Items/{id}/Images/Primary or /Backdrop) ---- */
    if (strncasecmp(path, "/Items/", 7) == 0 && strstr(path, "/Images/") != NULL) {
        char id[33] = {0};
        const char *p = path + 7;
        const char *sl = strchr(p, '/');
        if (sl && (size_t)(sl - p) < sizeof(id)) {
            memcpy(id, p, (size_t)(sl - p));
            jf_item_t it;
            if (jf_catalog_get_item(id, &it)) {
                bool is_bdrop = (strcasestr(sl, "Backdrop") != NULL);
                char img_path[280] = {0};
                if (is_bdrop) {
                    if (it.local_backdrop[0]) strlcpy(img_path, it.local_backdrop, sizeof(img_path));
                    else if (it.has_backdrop_img) snprintf(img_path, sizeof(img_path), "%u:/cache/images/%s_backdrop.jpg", (unsigned)it.vol_pdrv, it.id);
                } else {
                    if (it.local_primary[0]) strlcpy(img_path, it.local_primary, sizeof(img_path));
                    else if (it.has_primary_img) snprintf(img_path, sizeof(img_path), "%u:/cache/images/%s_primary.jpg", (unsigned)it.vol_pdrv, it.id);
                }
                if (img_path[0]) {
                    return stream_ff_file(req, img_path, "image/jpeg", is_head);
                }
            }
        }
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No image");
    }

    /* ---- PlaybackInfo ---- */
    if (strncasecmp(path, "/Items/", 7) == 0 && strcasestr(path, "/PlaybackInfo") != NULL) {
        char id[33] = {0};
        const char *p = path + 7;
        const char *sl = strchr(p, '/');
        if (sl && (size_t)(sl - p) < sizeof(id)) {
            memcpy(id, p, (size_t)(sl - p));
            jf_item_t it;
            if (jf_catalog_get_item(id, &it)) {
                cJSON *o = cJSON_CreateObject();
                cJSON *arr = cJSON_AddArrayToObject(o, "MediaSources");
                cJSON_AddItemToArray(arr, build_media_source(&it));
                cJSON_AddStringToObject(o, "PlaySessionId", it.id);
                return send_json(req, o);
            }
        }
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Item not found");
    }

    /* ---- Views (/Users/{uid}/Views) ---- */
    if (strcasestr(path, "/Views") != NULL) {
        cJSON *o = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(o, "Items");
        int n = 0, cnt = 0;
        const jf_item_t *items = jf_catalog_lock_items(&n);
        for (int i = 0; i < n; i++) {
            if (items[i].type == JF_ITEM_LIBRARY) {
                cJSON_AddItemToArray(arr, build_item_dto(&items[i], cfg.server_id, false));
                cnt++;
            }
        }
        jf_catalog_unlock();
        cJSON_AddNumberToObject(o, "TotalRecordCount", cnt);
        cJSON_AddNumberToObject(o, "StartIndex", 0);
        return send_json(req, o);
    }

    /* ---- Single Item (/Users/{uid}/Items/{id} or /Items/{id}) ---- */
    const char *items_seg = strcasestr(path, "/Items/");
    if (items_seg && strcasecmp(items_seg, "/Items/Latest") != 0 &&
        strcasecmp(items_seg, "/Items/Resume") != 0 &&
        strcasecmp(items_seg, "/Items/Filters") != 0 &&
        strcasecmp(items_seg, "/Items/Filters2") != 0) {
        const char *id = items_seg + 7;
        jf_item_t it;
        if (jf_catalog_get_item(id, &it)) {
            return send_json(req, build_item_dto(&it, cfg.server_id, true));
        }
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Item not found");
    }

    /* ---- Items Query (/Users/{uid}/Items, /Items, /Latest, /Resume, /Shows/...) ---- */
    if (strcasestr(path, "/Items") != NULL || strcasestr(path, "/Shows/") != NULL) {
        char parent_id[40] = {0}, search[64] = {0}, types[64] = {0}, filters[32] = {0};
        char start_s[16] = {0}, limit_s[16] = {0}, series_id[40] = {0};
        cp_query_get_param(query, "ParentId", parent_id, sizeof(parent_id));
        cp_query_get_param(query, "SearchTerm", search, sizeof(search));
        cp_query_get_param(query, "IncludeItemTypes", types, sizeof(types));
        cp_query_get_param(query, "Filters", filters, sizeof(filters));
        cp_query_get_param(query, "StartIndex", start_s, sizeof(start_s));
        cp_query_get_param(query, "Limit", limit_s, sizeof(limit_s));

        bool is_latest = (strcasestr(path, "/Latest") != NULL);
        bool is_resume = (strcasestr(path, "/Resume") != NULL) || (strcasestr(filters, "IsResumable") != NULL);
        bool is_seasons = (strcasestr(path, "/Seasons") != NULL);
        bool is_episodes = (strcasestr(path, "/Episodes") != NULL);
        if (is_seasons || is_episodes) {
            const char *sp = strcasestr(path, "/Shows/");
            if (sp) {
                sp += 7;
                const char *sl = strchr(sp, '/');
                if (sl && (size_t)(sl - sp) < sizeof(series_id)) memcpy(series_id, sp, (size_t)(sl - sp));
            }
        }

        int start_idx = start_s[0] ? atoi(start_s) : 0;
        int limit = limit_s[0] ? atoi(limit_s) : 100;
        if (limit <= 0 || limit > 200) limit = 100;

        cJSON *arr = cJSON_CreateArray();
        int total = 0, added = 0, n = 0;
        const jf_item_t *items = jf_catalog_lock_items(&n);
        for (int i = 0; i < n; i++) {
            const jf_item_t *it = &items[i];
            if (it->type == JF_ITEM_LIBRARY) continue;
            if (is_resume && it->playback_ticks == 0) continue;
            if (is_seasons && (it->type != JF_ITEM_SEASON || strcmp(it->series_id, series_id) != 0)) continue;
            if (is_episodes && (it->type != JF_ITEM_EPISODE || strcmp(it->series_id, series_id) != 0)) continue;
            if (parent_id[0] && strcmp(it->parent_id, parent_id) != 0 && strcmp(it->library_id, parent_id) != 0) continue;
            if (types[0] && !str_ci_contains(types, jf_item_type_to_str(it->type))) continue;
            if (search[0] && !str_ci_contains(it->name, search)) continue;

            if (total >= start_idx && added < limit) {
                cJSON_AddItemToArray(arr, build_item_dto(it, cfg.server_id, false));
                added++;
            }
            total++;
        }
        jf_catalog_unlock();

        if (is_latest) {
            return send_json(req, arr);
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "Items", arr);
        cJSON_AddNumberToObject(o, "TotalRecordCount", total);
        cJSON_AddNumberToObject(o, "StartIndex", start_idx);
        return send_json(req, o);
    }

    /* ---- Single User (/Users/{uid}) ---- */
    if (strncasecmp(path, "/Users/", 7) == 0 && cfg.user_count > 0) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "Name", cfg.users[0].name);
        cJSON_AddStringToObject(u, "ServerId", cfg.server_id);
        cJSON_AddStringToObject(u, "Id", cfg.users[0].id);
        return send_json(req, u);
    }

    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not implemented");
}

esp_err_t jf_server_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_COPYPARTY_JELLYFIN_PORT;
    cfg.ctrl_port = 32769; // Distinct from Copyparty's default 32768
    cfg.max_open_sockets = 8;
    cfg.max_uri_handlers = 6;
    cfg.stack_size = 16384;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &cfg), TAG, "httpd_start failed");

    const httpd_method_t methods[] = { HTTP_GET, HTTP_POST, HTTP_DELETE, HTTP_HEAD, HTTP_OPTIONS };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        httpd_uri_t u = { .uri = "/*", .method = methods[i], .handler = jf_dispatch };
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &u), TAG, "register wildcard failed");
    }

    ESP_LOGI(TAG, "Jellyfin Direct Play server listening on port %d", CONFIG_COPYPARTY_JELLYFIN_PORT);
    return ESP_OK;
}

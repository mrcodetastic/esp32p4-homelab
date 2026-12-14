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
#include "net_manager.h"
#include "wifi_manager.h"

static const char *TAG = "jf_http";

#define JF_STREAM_BUF_SZ (64 * 1024)

static void add_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, DELETE, HEAD, OPTIONS");
}

static esp_err_t send_no_content(httpd_req_t *req)
{
    add_cors(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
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
    while (len > 1 && out[len - 1] == '/') {
        out[--len] = '\0';
    }
}

static void get_local_address(httpd_req_t *req, const jf_config_t *cfg, char *out, size_t out_len)
{
    uint16_t port = cfg->port ? cfg->port : CONFIG_COPYPARTY_JELLYFIN_PORT;
    char host[96] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK && host[0]) {
        if (strchr(host, ':') != NULL || port == 80) {
            snprintf(out, out_len, "http://%s", host);
        } else {
            snprintf(out, out_len, "http://%s:%u", host, (unsigned)port);
        }
        return;
    }

    net_status_t eth;
    net_manager_get_status(&eth);
    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);
    const char *ip = eth.ip_str[0] ? eth.ip_str :
                     (wifi.sta_ip[0] ? wifi.sta_ip :
                      (wifi.ap_active ? wifi.ap_ip : "192.168.4.1"));
    snprintf(out, out_len, "http://%s:%u", ip, (unsigned)port);
}

static const char *get_server_version(const jf_config_t *cfg)
{
    return (cfg && cfg->server_version[0]) ? cfg->server_version : JF_DEFAULT_SERVER_VERSION;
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

/* Extract the single path segment immediately after `prefix` (stopping at '/' or NUL).
 * Returns pointer to the remainder of the path ("" or "/...") or NULL if invalid. */
static const char *extract_id_after(const char *path, const char *prefix, char *out_id, size_t out_len)
{
    const char *seg = strcasestr(path, prefix);
    if (!seg) return NULL;
    const char *p = seg + strlen(prefix);
    if (!*p || *p == '/') return NULL;
    const char *sl = strchr(p, '/');
    size_t len = sl ? (size_t)(sl - p) : strlen(p);
    if (len == 0 || len >= out_len) return NULL;
    memcpy(out_id, p, len);
    out_id[len] = '\0';
    return sl ? sl : (p + len);
}

/* ---------- User & Auth DTO Helpers ---------- */
static const jf_user_cfg_t *find_user_for_req(httpd_req_t *req, const jf_config_t *cfg,
                                              const char *query, const char *path_uid)
{
    if (cfg->user_count <= 0) return NULL;

    if (path_uid && path_uid[0]) {
        for (int i = 0; i < cfg->user_count; i++) {
            if (strcasecmp(cfg->users[i].id, path_uid) == 0) return &cfg->users[i];
        }
    }

    char token[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Emby-Token", token, sizeof(token)) != ESP_OK &&
        httpd_req_get_hdr_value_str(req, "X-MediaBrowser-Token", token, sizeof(token)) != ESP_OK) {
        char auth[256] = {0};
        if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) == ESP_OK ||
            httpd_req_get_hdr_value_str(req, "X-Emby-Authorization", auth, sizeof(auth)) == ESP_OK) {
            const char *tk = strcasestr(auth, "Token=\"");
            if (tk) {
                tk += 7;
                const char *end = strchr(tk, '"');
                if (end && (size_t)(end - tk) < sizeof(token)) {
                    memcpy(token, tk, (size_t)(end - tk));
                    token[end - tk] = '\0';
                }
            }
        }
    }
    if (!token[0] && query && query[0]) {
        if (!cp_query_get_param(query, "api_key", token, sizeof(token))) {
            cp_query_get_param(query, "ApiKey", token, sizeof(token));
        }
    }
    if (token[0]) {
        for (int i = 0; i < cfg->user_count; i++) {
            if (strcasecmp(cfg->users[i].id, token) == 0) return &cfg->users[i];
        }
    }
    return &cfg->users[0];
}

static cJSON *build_user_dto(const jf_user_cfg_t *usr, const char *server_id)
{
    bool has_pw = (usr->password[0] != '\0');
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "Name", usr->name);
    cJSON_AddStringToObject(u, "ServerId", server_id);
    cJSON_AddStringToObject(u, "Id", usr->id);
    cJSON_AddBoolToObject(u, "HasPassword", has_pw);
    cJSON_AddBoolToObject(u, "HasConfiguredPassword", has_pw);
    cJSON_AddBoolToObject(u, "HasConfiguredEasyPassword", false);
    cJSON_AddBoolToObject(u, "EnableAutoLogin", !has_pw);

    cJSON *ucfg = cJSON_AddObjectToObject(u, "Configuration");
    cJSON_AddBoolToObject(ucfg, "PlayDefaultAudioTrack", true);
    cJSON_AddStringToObject(ucfg, "SubtitleLanguagePreference", "");
    cJSON_AddBoolToObject(ucfg, "DisplayMissingEpisodes", false);
    cJSON_AddStringToObject(ucfg, "SubtitleMode", "Default");
    cJSON_AddBoolToObject(ucfg, "EnableLocalPassword", false);
    cJSON_AddArrayToObject(ucfg, "OrderedViews");
    cJSON_AddArrayToObject(ucfg, "LatestItemsExcludes");
    cJSON_AddArrayToObject(ucfg, "MyMediaExcludes");
    cJSON_AddBoolToObject(ucfg, "HidePlayedInLatest", false);
    cJSON_AddBoolToObject(ucfg, "RememberAudioSelections", true);
    cJSON_AddBoolToObject(ucfg, "RememberSubtitleSelections", true);
    cJSON_AddBoolToObject(ucfg, "EnableNextEpisodeAutoPlay", true);

    cJSON *pol = cJSON_AddObjectToObject(u, "Policy");
    cJSON_AddBoolToObject(pol, "IsAdministrator", true);
    cJSON_AddBoolToObject(pol, "IsHidden", false);
    cJSON_AddBoolToObject(pol, "IsDisabled", false);
    cJSON_AddBoolToObject(pol, "EnableUserPreferenceAccess", true);
    cJSON_AddBoolToObject(pol, "EnableRemoteControlOfOtherUsers", false);
    cJSON_AddBoolToObject(pol, "EnableSharedDeviceControl", false);
    cJSON_AddBoolToObject(pol, "EnableRemoteAccess", true);
    cJSON_AddBoolToObject(pol, "EnableLiveTvManagement", false);
    cJSON_AddBoolToObject(pol, "EnableLiveTvAccess", false);
    cJSON_AddBoolToObject(pol, "EnableMediaPlayback", true);
    cJSON_AddBoolToObject(pol, "EnableAudioPlaybackTranscoding", false);
    cJSON_AddBoolToObject(pol, "EnableVideoPlaybackTranscoding", false);
    cJSON_AddBoolToObject(pol, "EnablePlaybackRemuxing", false);
    cJSON_AddBoolToObject(pol, "EnableContentDeletion", false);
    cJSON_AddBoolToObject(pol, "EnableContentDownloading", false);
    cJSON_AddBoolToObject(pol, "EnableSyncTranscoding", false);
    cJSON_AddBoolToObject(pol, "EnableAllDevices", true);
    cJSON_AddBoolToObject(pol, "EnableAllChannels", true);
    cJSON_AddBoolToObject(pol, "EnableAllFolders", true);
    cJSON_AddArrayToObject(pol, "EnabledFolders");
    return u;
}

static cJSON *build_user_data_dto(const jf_item_t *it)
{
    cJSON *ud = cJSON_CreateObject();
    cJSON_AddStringToObject(ud, "Key", it->id);
    cJSON_AddNumberToObject(ud, "PlaybackPositionTicks", (double)it->playback_ticks);
    cJSON_AddBoolToObject(ud, "Played", it->played);
    cJSON_AddNumberToObject(ud, "PlayCount", it->played ? 1 : 0);
    cJSON_AddBoolToObject(ud, "IsFavorite", false);
    if (it->probe.runtime_ticks > 0 && it->playback_ticks > 0) {
        double pct = ((double)it->playback_ticks * 100.0) / (double)it->probe.runtime_ticks;
        if (pct > 100.0) pct = 100.0;
        cJSON_AddNumberToObject(ud, "PlayedPercentage", pct);
    }
    return ud;
}

/* ---------- MediaSource & BaseItemDto Helpers ---------- */
static cJSON *build_media_source(const jf_item_t *it)
{
    const char *container = it->probe.container[0] ? it->probe.container : "mp4";
    const char *vcodec = it->probe.video_codec[0] ? it->probe.video_codec : "h264";
    const char *acodec = it->probe.audio_codec[0] ? it->probe.audio_codec : "aac";

    cJSON *ms = cJSON_CreateObject();
    cJSON_AddStringToObject(ms, "Protocol", "File");
    cJSON_AddStringToObject(ms, "Id", it->id);
    cJSON_AddStringToObject(ms, "Path", it->path);
    cJSON_AddStringToObject(ms, "Type", "Default");
    cJSON_AddStringToObject(ms, "Container", container);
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
    cJSON_AddNumberToObject(ms, "DefaultAudioStreamIndex", 1);
    if (it->sub_path[0]) {
        cJSON_AddNumberToObject(ms, "DefaultSubtitleStreamIndex", 2);
    }
    if (it->probe.bitrate > 0) {
        cJSON_AddNumberToObject(ms, "Bitrate", (double)it->probe.bitrate);
    }

    char stream_url[160];
    snprintf(stream_url, sizeof(stream_url), "/Videos/%s/stream.%s?static=true&MediaSourceId=%s",
             it->id, container, it->id);
    cJSON_AddStringToObject(ms, "DirectStreamUrl", stream_url);

    cJSON *streams = cJSON_AddArrayToObject(ms, "MediaStreams");
    cJSON *vs = cJSON_CreateObject();
    cJSON_AddStringToObject(vs, "Type", "Video");
    cJSON_AddNumberToObject(vs, "Index", 0);
    cJSON_AddStringToObject(vs, "Codec", vcodec);
    cJSON_AddNumberToObject(vs, "Width", it->probe.width);
    cJSON_AddNumberToObject(vs, "Height", it->probe.height);
    char vtitle[48];
    snprintf(vtitle, sizeof(vtitle), "%up %s", (unsigned)it->probe.height, vcodec);
    cJSON_AddStringToObject(vs, "DisplayTitle", vtitle);
    cJSON_AddBoolToObject(vs, "IsDefault", true);
    cJSON_AddBoolToObject(vs, "IsExternal", false);
    cJSON_AddItemToArray(streams, vs);

    cJSON *as = cJSON_CreateObject();
    cJSON_AddStringToObject(as, "Type", "Audio");
    cJSON_AddNumberToObject(as, "Index", 1);
    cJSON_AddStringToObject(as, "Codec", acodec);
    cJSON_AddNumberToObject(as, "Channels", 2);
    cJSON_AddStringToObject(as, "ChannelLayout", "stereo");
    char atitle[48];
    snprintf(atitle, sizeof(atitle), "%s Stereo", acodec);
    cJSON_AddStringToObject(as, "DisplayTitle", atitle);
    cJSON_AddBoolToObject(as, "IsDefault", true);
    cJSON_AddBoolToObject(as, "IsExternal", false);
    cJSON_AddItemToArray(streams, as);

    if (it->sub_path[0]) {
        cJSON *ss = cJSON_CreateObject();
        cJSON_AddStringToObject(ss, "Type", "Subtitle");
        cJSON_AddNumberToObject(ss, "Index", 2);
        cJSON_AddStringToObject(ss, "Codec", it->sub_fmt);
        cJSON_AddStringToObject(ss, "DisplayTitle", "External Subtitles");
        cJSON_AddStringToObject(ss, "DeliveryMethod", "External");
        char sub_url[144];
        snprintf(sub_url, sizeof(sub_url), "/Videos/%s/%s/Subtitles/2/Stream.%s",
                 it->id, it->id, it->sub_fmt);
        cJSON_AddStringToObject(ss, "DeliveryUrl", sub_url);
        cJSON_AddBoolToObject(ss, "IsExternal", true);
        cJSON_AddBoolToObject(ss, "IsTextSubtitleStream", true);
        cJSON_AddBoolToObject(ss, "SupportsExternalStream", true);
        cJSON_AddItemToArray(streams, ss);
    }
    return ms;
}

static cJSON *build_item_dto(const jf_item_t *it, const char *server_id,
                             const char *series_name, bool include_media_sources, bool full)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "Name", it->name);
    cJSON_AddStringToObject(o, "ServerId", server_id);
    cJSON_AddStringToObject(o, "Id", it->id);
    cJSON_AddStringToObject(o, "Type", jf_item_type_to_str(it->type));
    cJSON_AddStringToObject(o, "LocationType", "FileSystem");
    cJSON_AddStringToObject(o, "PlayAccess", "Full");
    if (it->parent_id[0]) cJSON_AddStringToObject(o, "ParentId", it->parent_id);
    if (it->series_id[0]) cJSON_AddStringToObject(o, "SeriesId", it->series_id);
    if (series_name && series_name[0]) cJSON_AddStringToObject(o, "SeriesName", series_name);

    bool is_folder = (it->type == JF_ITEM_LIBRARY || it->type == JF_ITEM_SERIES || it->type == JF_ITEM_SEASON);
    cJSON_AddBoolToObject(o, "IsFolder", is_folder);

    if (it->type == JF_ITEM_LIBRARY) {
        cJSON_AddStringToObject(o, "CollectionType", jf_lib_type_to_str(it->lib_type));
    }
    if (!is_folder) {
        cJSON_AddStringToObject(o, "MediaType", "Video");
        cJSON_AddStringToObject(o, "VideoType", "VideoFile");
        cJSON_AddStringToObject(o, "Container", it->probe.container[0] ? it->probe.container : "mp4");
        cJSON_AddNumberToObject(o, "RunTimeTicks", (double)it->probe.runtime_ticks);
        if (it->probe.width > 0) cJSON_AddNumberToObject(o, "Width", it->probe.width);
        if (it->probe.height > 0) cJSON_AddNumberToObject(o, "Height", it->probe.height);
        cJSON_AddBoolToObject(o, "HasSubtitles", it->sub_path[0] != '\0');
    }
    if (it->year > 0) cJSON_AddNumberToObject(o, "ProductionYear", it->year);
    if (it->rating > 0.0f) cJSON_AddNumberToObject(o, "CommunityRating", it->rating);
    if (it->type == JF_ITEM_EPISODE) {
        if (it->parent_id[0]) cJSON_AddStringToObject(o, "SeasonId", it->parent_id);
        cJSON_AddNumberToObject(o, "ParentIndexNumber", it->season_num);
        cJSON_AddNumberToObject(o, "IndexNumber", it->episode_num);
    } else if (it->type == JF_ITEM_SEASON) {
        cJSON_AddNumberToObject(o, "IndexNumber", it->season_num);
    }
    if ((full || it->type == JF_ITEM_MOVIE || it->type == JF_ITEM_SERIES) && it->overview[0]) {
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

    cJSON_AddItemToObject(o, "UserData", build_user_data_dto(it));

    if ((full || include_media_sources) && !is_folder) {
        cJSON *ms_arr = cJSON_AddArrayToObject(o, "MediaSources");
        cJSON_AddItemToArray(ms_arr, build_media_source(it));
    }
    return o;
}

static const char *find_series_name_in_slice(const jf_item_t *items, int n, const char *series_id)
{
    if (!series_id || !series_id[0]) return NULL;
    for (int i = 0; i < n; i++) {
        if (items[i].type == JF_ITEM_SERIES && strcmp(items[i].id, series_id) == 0) {
            return items[i].name;
        }
    }
    return NULL;
}

/* ---------- Exact 64-bit Content-Length Raw Sender for Video / Subtitles / Images ---------- */
static esp_err_t send_all(httpd_req_t *req, const char *buf, size_t len)
{
    size_t sent = 0;
    int timeouts = 0;
    while (sent < len) {
        int r = httpd_send(req, buf + sent, len - sent);
        if (r > 0) {
            sent += (size_t)r;
            timeouts = 0;
        } else if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 3) return ESP_FAIL;
        } else {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

static esp_err_t stream_ff_file(httpd_req_t *req, const char *ff_path, const char *mime,
                                bool is_head, bool cacheable)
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
                add_cors(req);
                httpd_resp_set_status(req, "416 Range Not Satisfiable");
                httpd_resp_set_hdr(req, "Content-Range", cr);
                return httpd_resp_send(req, NULL, 0);
            }
            if (end >= fsize) end = fsize - 1;
            partial = true;
        }
    }

    uint64_t send_len = (fsize == 0) ? 0 : (end - start + 1);

    char hdr[512];
    int hlen = 0;
    if (partial) {
        hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 206 Partial Content\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %" PRIu64 "\r\n"
                        "Content-Range: bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64 "\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Cache-Control: %s\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Connection: keep-alive\r\n"
                        "\r\n",
                        mime, send_len, start, end, fsize,
                        cacheable ? "public, max-age=3600" : "no-cache");
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %" PRIu64 "\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Cache-Control: %s\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Connection: keep-alive\r\n"
                        "\r\n",
                        mime, send_len,
                        cacheable ? "public, max-age=3600" : "no-cache");
    }
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Header overflow");
    }

    if (is_head || send_len == 0) {
        return send_all(req, hdr, (size_t)hlen);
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
    if (start > 0 && f_lseek(fp, (FSIZE_t)start) != FR_OK) {
        f_close(fp);
        free(fp);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Seek failed");
    }

    esp_err_t res = send_all(req, hdr, (size_t)hlen);
    uint64_t left = send_len;
    while (res == ESP_OK && left > 0) {
        UINT to_read = (left < JF_STREAM_BUF_SZ) ? (UINT)left : (UINT)JF_STREAM_BUF_SZ;
        UINT br = 0;
        if (f_read(fp, buf, to_read, &br) != FR_OK || br == 0) {
            res = ESP_FAIL;
            break;
        }
        res = send_all(req, (const char *)buf, (size_t)br);
        left -= br;
    }

    f_close(fp);
    free(fp);
    free(buf);
    return res;
}

/* ---------- Minimal Roku Direct Play Dispatcher ---------- */
static esp_err_t jf_dispatch(httpd_req_t *req)
{
    if (req->method == HTTP_OPTIONS) {
        return send_no_content(req);
    }

    char path[256];
    extract_path_no_query(req->uri, path, sizeof(path));

    char query[384] = {0};
    httpd_req_get_url_query_str(req, query, sizeof(query));

    jf_config_t cfg;
    jf_catalog_get_config(&cfg);
    if (!cfg.server_id[0]) {
        jf_config_fill_defaults(&cfg);
    }

    bool is_head = (req->method == HTTP_HEAD);
    if (strcasestr(path, "/Images/") == NULL) {
        ESP_LOGI(TAG, "%s %s%s%s", http_method_str((enum http_method)req->method), path,
                 query[0] ? "?" : "", query[0] ? query : "");
    }

    /* ---- System, Discovery & Branding ---- */
    if (strcasecmp(path, "/System/Ping") == 0) {
        add_cors(req);
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "\"Jellyfin Server\"");
    }
    if (strcasecmp(path, "/System/Info/Public") == 0 || strcasecmp(path, "/System/Info") == 0) {
        char local_addr[128];
        get_local_address(req, &cfg, local_addr, sizeof(local_addr));

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "LocalAddress", local_addr);
        cJSON_AddStringToObject(o, "ServerName", cfg.server_name);
        cJSON_AddStringToObject(o, "Version", get_server_version(&cfg));
        cJSON_AddStringToObject(o, "ProductName", "Jellyfin Server");
        cJSON_AddStringToObject(o, "OperatingSystem", "Linux");
        cJSON_AddStringToObject(o, "Id", cfg.server_id);
        cJSON_AddBoolToObject(o, "StartupWizardCompleted", true);
        return send_json(req, o);
    }
    if (strcasecmp(path, "/Branding/Configuration") == 0) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "LoginDisclaimer", "");
        cJSON_AddStringToObject(o, "CustomCss", "");
        cJSON_AddBoolToObject(o, "SplashscreenEnabled", false);
        return send_json(req, o);
    }
    if (strcasecmp(path, "/QuickConnect/Enabled") == 0) {
        add_cors(req);
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "false");
    }

    /* ---- Users & Auth ---- */
    if (strcasecmp(path, "/Users/Public") == 0) {
        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < cfg.user_count; i++) {
            cJSON_AddItemToArray(arr, build_user_dto(&cfg.users[i], cfg.server_id));
        }
        return send_json(req, arr);
    }
    if (strcasecmp(path, "/Users/Me") == 0) {
        const jf_user_cfg_t *usr = find_user_for_req(req, &cfg, query, NULL);
        if (!usr) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No user");
        return send_json(req, build_user_dto(usr, cfg.server_id));
    }
    if (strcasecmp(path, "/Users/AuthenticateByName") == 0 && req->method == HTTP_POST) {
        char *body = read_req_body(req, 2048);
        cJSON *root = body ? cJSON_Parse(body) : NULL;
        free(body);
        const char *uname = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "Username")) : NULL;
        const char *upass = root ? cJSON_GetStringValue(cJSON_GetObjectItem(root, "Pw")) : NULL;
        if (!upass && root) upass = cJSON_GetStringValue(cJSON_GetObjectItem(root, "Password"));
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
            ESP_LOGW(TAG, "Auth failed for user '%s'", uname ? uname : "(null)");
            return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Invalid credentials");
        }

        cJSON *resp = cJSON_CreateObject();
        cJSON_AddItemToObject(resp, "User", build_user_dto(matched, cfg.server_id));
        cJSON *sess = cJSON_AddObjectToObject(resp, "SessionInfo");
        cJSON_AddStringToObject(sess, "Id", matched->id);
        cJSON_AddStringToObject(sess, "UserId", matched->id);
        cJSON_AddStringToObject(sess, "UserName", matched->name);
        cJSON_AddStringToObject(sess, "Client", "Jellyfin Roku");
        cJSON_AddStringToObject(sess, "ServerId", cfg.server_id);
        cJSON_AddBoolToObject(sess, "IsActive", true);
        cJSON_AddStringToObject(resp, "AccessToken", matched->id);
        cJSON_AddStringToObject(resp, "ServerId", cfg.server_id);
        ESP_LOGI(TAG, "Authenticated user '%s'", matched->name);
        return send_json(req, resp);
    }

    if (strncasecmp(path, "/Sessions/Capabilities", 22) == 0 ||
        strcasecmp(path, "/Sessions/Logout") == 0) {
        return send_no_content(req);
    }
    if (strncasecmp(path, "/DisplayPreferences/", 20) == 0) {
        if (req->method == HTTP_POST) return send_no_content(req);
        char dpid[48] = {0};
        extract_id_after(path, "/DisplayPreferences/", dpid, sizeof(dpid));
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "Id", dpid[0] ? dpid : "usersettings");
        cJSON_AddStringToObject(o, "SortBy", "SortName");
        cJSON_AddStringToObject(o, "SortOrder", "Ascending");
        cJSON_AddBoolToObject(o, "ShowBackdrop", true);
        cJSON_AddObjectToObject(o, "CustomPrefs");
        return send_json(req, o);
    }

    /* ---- Library Refresh ---- */
    if (strcasecmp(path, "/Library/Refresh") == 0 && req->method == HTTP_POST) {
        jf_catalog_trigger_scan();
        return send_no_content(req);
    }

    /* ---- Playback Reporting (/Sessions/Playing, /PlayingItems) ---- */
    if ((strncasecmp(path, "/Sessions/Playing", 17) == 0 && req->method == HTTP_POST) ||
        (strcasestr(path, "/PlayingItems/") != NULL && (req->method == HTTP_POST || req->method == HTTP_DELETE))) {
        char *body = read_req_body(req, 4096);
        cJSON *root = body ? cJSON_Parse(body) : NULL;
        free(body);
        if (root) {
            const char *iid = cJSON_GetStringValue(cJSON_GetObjectItem(root, "ItemId"));
            const cJSON *jpos = cJSON_GetObjectItem(root, "PositionTicks");
            uint64_t ticks = cJSON_IsNumber(jpos) ? (uint64_t)jpos->valuedouble : 0;
            if (iid) jf_catalog_update_playback(iid, ticks, false, false);
            cJSON_Delete(root);
        }
        return send_no_content(req);
    }

    /* ---- Watched Status Toggle (/PlayedItems/{id}, /UserPlayedItems/{id}) ---- */
    if (strcasestr(path, "/PlayedItems/") != NULL || strcasestr(path, "/UserPlayedItems/") != NULL) {
        char id[33] = {0};
        const char *rem = extract_id_after(path, "/PlayedItems/", id, sizeof(id));
        if (!rem) rem = extract_id_after(path, "/UserPlayedItems/", id, sizeof(id));
        if (rem && id[0]) {
            jf_catalog_update_playback(id, 0, true, req->method == HTTP_POST);
            jf_item_t it;
            if (jf_catalog_get_item(id, &it)) {
                return send_json(req, build_user_data_dto(&it));
            }
        }
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Item not found");
    }

    /* ---- Video Streaming (/Videos/{id}/stream..., /original...) & Subtitles ---- */
    if (strncasecmp(path, "/Videos/", 8) == 0) {
        char id[33] = {0};
        const char *sl = extract_id_after(path, "/Videos/", id, sizeof(id));
        if (sl && sl[0] == '/') {
            jf_item_t it;
            if (!jf_catalog_get_item(id, &it)) {
                return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Item not found");
            }
            if (strcasestr(sl, "/Subtitles/") != NULL && it.sub_path[0]) {
                const char *smime = (strcasecmp(it.sub_fmt, "vtt") == 0)
                                        ? "text/vtt; charset=utf-8"
                                        : "application/x-subrip; charset=utf-8";
                return stream_ff_file(req, it.sub_path, smime, is_head, false);
            }
            if (strncasecmp(sl, "/stream", 7) == 0 || strncasecmp(sl, "/original", 9) == 0) {
                return stream_ff_file(req, it.path, cp_mime_from_filename(it.path), is_head, false);
            }
        }
    }

    /* ---- Images (/Items/{id}/Images/Primary or /Backdrop) ---- */
    if (strcasestr(path, "/Items/") != NULL && strcasestr(path, "/Images/") != NULL) {
        char id[33] = {0};
        const char *sl = extract_id_after(path, "/Items/", id, sizeof(id));
        if (sl && sl[0] == '/') {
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
                    return stream_ff_file(req, img_path, "image/jpeg", is_head, true);
                }
            }
        }
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No image");
    }

    /* ---- PlaybackInfo (/Items/{id}/PlaybackInfo) ---- */
    if (strcasestr(path, "/Items/") != NULL && strcasestr(path, "/PlaybackInfo") != NULL) {
        char id[33] = {0};
        const char *sl = extract_id_after(path, "/Items/", id, sizeof(id));
        if (sl && strcasestr(sl, "/PlaybackInfo") != NULL) {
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

    /* ---- Views (/UserViews or /Users/{uid}/Views) ---- */
    if (strcasecmp(path, "/UserViews") == 0 || strcasestr(path, "/Views") != NULL) {
        cJSON *o = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(o, "Items");
        int n = 0, cnt = 0;
        const jf_item_t *items = jf_catalog_lock_items(&n);
        for (int i = 0; i < n; i++) {
            if (items[i].type == JF_ITEM_LIBRARY) {
                cJSON_AddItemToArray(arr, build_item_dto(&items[i], cfg.server_id, NULL, false, false));
                cnt++;
            }
        }
        jf_catalog_unlock();
        cJSON_AddNumberToObject(o, "TotalRecordCount", cnt);
        cJSON_AddNumberToObject(o, "StartIndex", 0);
        return send_json(req, o);
    }

    /* ---- Next Up (/Shows/NextUp) ---- */
    if (strcasecmp(path, "/Shows/NextUp") == 0) {
        char series_id[40] = {0}, parent_id[40] = {0}, limit_s[16] = {0};
        cp_query_get_param(query, "SeriesId", series_id, sizeof(series_id));
        cp_query_get_param(query, "ParentId", parent_id, sizeof(parent_id));
        cp_query_get_param(query, "Limit", limit_s, sizeof(limit_s));
        int limit = limit_s[0] ? atoi(limit_s) : 24;
        if (limit <= 0 || limit > 100) limit = 24;

        cJSON *arr = cJSON_CreateArray();
        int total = 0, added = 0, n = 0;
        const jf_item_t *items = jf_catalog_lock_items(&n);
        for (int i = 0; i < n; i++) {
            const jf_item_t *it = &items[i];
            if (it->type != JF_ITEM_EPISODE || it->played) continue;
            if (series_id[0] && strcmp(it->series_id, series_id) != 0) continue;
            if (parent_id[0] && strcmp(it->library_id, parent_id) != 0) continue;
            if (added < limit) {
                const char *sname = find_series_name_in_slice(items, n, it->series_id);
                cJSON_AddItemToArray(arr, build_item_dto(it, cfg.server_id, sname, false, false));
                added++;
            }
            total++;
        }
        jf_catalog_unlock();

        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "Items", arr);
        cJSON_AddNumberToObject(o, "TotalRecordCount", total);
        cJSON_AddNumberToObject(o, "StartIndex", 0);
        return send_json(req, o);
    }

    /* ---- Single Item (/Users/{uid}/Items/{id} or /Items/{id}) ---- */
    if (strcasestr(path, "/Items/") != NULL) {
        char id[33] = {0};
        const char *rem = extract_id_after(path, "/Items/", id, sizeof(id));
        if (rem && rem[0] == '\0' &&
            strcasecmp(id, "Latest") != 0 &&
            strcasecmp(id, "Resume") != 0) {
            int n = 0;
            const jf_item_t *items = jf_catalog_lock_items(&n);
            cJSON *dto = NULL;
            for (int i = 0; i < n; i++) {
                if (strcmp(items[i].id, id) == 0) {
                    const char *sname = find_series_name_in_slice(items, n, items[i].series_id);
                    dto = build_item_dto(&items[i], cfg.server_id, sname, true, true);
                    break;
                }
            }
            jf_catalog_unlock();
            if (dto) return send_json(req, dto);
            return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Item not found");
        }
    }

    /* ---- Items Query (/Users/{uid}/Items, /Items, /UserItems/Resume, /Latest, /Shows/...) ---- */
    if (strcasestr(path, "/Items") != NULL ||
        strcasestr(path, "/UserItems/Resume") != NULL ||
        strcasestr(path, "/Shows/") != NULL) {
        char parent_id[40] = {0}, search[64] = {0}, types[96] = {0}, excl_types[96] = {0};
        char filters[48] = {0}, ids_param[192] = {0}, fields[128] = {0};
        char recursive_s[12] = {0}, season_id[40] = {0}, start_s[16] = {0}, limit_s[16] = {0};
        char series_id[40] = {0};

        cp_query_get_param(query, "ParentId", parent_id, sizeof(parent_id));
        cp_query_get_param(query, "SearchTerm", search, sizeof(search));
        cp_query_get_param(query, "IncludeItemTypes", types, sizeof(types));
        cp_query_get_param(query, "ExcludeItemTypes", excl_types, sizeof(excl_types));
        cp_query_get_param(query, "Filters", filters, sizeof(filters));
        cp_query_get_param(query, "Ids", ids_param, sizeof(ids_param));
        cp_query_get_param(query, "Fields", fields, sizeof(fields));
        cp_query_get_param(query, "Recursive", recursive_s, sizeof(recursive_s));
        cp_query_get_param(query, "SeasonId", season_id, sizeof(season_id));
        cp_query_get_param(query, "StartIndex", start_s, sizeof(start_s));
        cp_query_get_param(query, "Limit", limit_s, sizeof(limit_s));

        bool is_latest = (strcasestr(path, "/Latest") != NULL);
        bool is_resume = (strcasestr(path, "/Resume") != NULL) || (strcasestr(filters, "IsResumable") != NULL);
        bool is_seasons = (strcasestr(path, "/Seasons") != NULL);
        bool is_episodes = (strcasestr(path, "/Episodes") != NULL);
        bool recursive = (strcasecmp(recursive_s, "true") == 0);
        bool want_ms = (strcasestr(fields, "MediaSources") != NULL);

        if (is_seasons || is_episodes) {
            extract_id_after(path, "/Shows/", series_id, sizeof(series_id));
        }

        int start_idx = start_s[0] ? atoi(start_s) : 0;
        int default_limit = is_latest ? 16 : 100;
        int limit = limit_s[0] ? atoi(limit_s) : default_limit;
        if (limit <= 0 || limit > 200) limit = default_limit;

        cJSON *arr = cJSON_CreateArray();
        int total = 0, added = 0, n = 0;
        const jf_item_t *items = jf_catalog_lock_items(&n);
        for (int i = 0; i < n; i++) {
            const jf_item_t *it = &items[i];
            const char *tstr = jf_item_type_to_str(it->type);

            if (ids_param[0]) {
                if (!str_ci_contains(ids_param, it->id)) continue;
            } else {
                if (it->type == JF_ITEM_LIBRARY) continue;
                if (is_latest && it->type == JF_ITEM_SEASON) continue;
                if (is_resume && (it->playback_ticks == 0 || it->played)) continue;
                if (is_seasons && (it->type != JF_ITEM_SEASON || strcmp(it->series_id, series_id) != 0)) continue;
                if (is_episodes) {
                    if (it->type != JF_ITEM_EPISODE || strcmp(it->series_id, series_id) != 0) continue;
                    if (season_id[0] && strcmp(it->parent_id, season_id) != 0) continue;
                }
                if (parent_id[0]) {
                    bool match_direct = (strcmp(it->parent_id, parent_id) == 0);
                    bool match_lib = (strcmp(it->library_id, parent_id) == 0);
                    if (recursive || types[0] || search[0] || is_resume || is_latest) {
                        if (!match_direct && !match_lib) continue;
                    } else {
                        if (!match_direct) continue;
                    }
                }
                if (types[0] && !str_ci_contains(types, tstr)) continue;
                if (excl_types[0] && str_ci_contains(excl_types, tstr)) continue;
                if (search[0] && !str_ci_contains(it->name, search)) continue;
            }

            if (total >= start_idx && added < limit) {
                const char *sname = find_series_name_in_slice(items, n, it->series_id);
                cJSON_AddItemToArray(arr, build_item_dto(it, cfg.server_id, sname, want_ms, false));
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
        char uid[33] = {0};
        extract_id_after(path, "/Users/", uid, sizeof(uid));
        const jf_user_cfg_t *usr = find_user_for_req(req, &cfg, query, uid);
        if (usr) return send_json(req, build_user_dto(usr, cfg.server_id));
    }

    ESP_LOGW(TAG, "Unhandled %s %s", http_method_str((enum http_method)req->method), path);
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

    const httpd_method_t methods[] = {
        HTTP_GET, HTTP_POST, HTTP_DELETE, HTTP_HEAD, HTTP_OPTIONS
    };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        httpd_uri_t u = { .uri = "/*", .method = methods[i], .handler = jf_dispatch };
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &u), TAG, "register wildcard failed");
    }

    ESP_LOGI(TAG, "Jellyfin Roku Direct Play server listening on port %d (API %s)",
             CONFIG_COPYPARTY_JELLYFIN_PORT, JF_DEFAULT_SERVER_VERSION);
    return ESP_OK;
}

#include "webdav.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ff.h"
#include "cp_config.h"
#include "mime_types.h"
#include "upload_up2k.h"
#include "usb_storage.h"

static const char *TAG = "webdav";

#define DAV_BUF_SZ    (64 * 1024)
#define MAX_DAV_PATH  512

static esp_err_t dav_deny(httpd_req_t *req, const char *user)
{
    if (cp_config_has_users() && (!user || !user[0])) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Copyparty\"");
        return httpd_resp_send(req, NULL, 0);
    }
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
}

static void xml_escape(const char *src, char *dst, size_t dst_len)
{
    size_t di = 0;
    for (; *src && di + 7 < dst_len; src++) {
        switch (*src) {
        case '&':  memcpy(dst + di, "&amp;",  5); di += 5; break;
        case '<':  memcpy(dst + di, "&lt;",   4); di += 4; break;
        case '>':  memcpy(dst + di, "&gt;",   4); di += 4; break;
        case '"':  memcpy(dst + di, "&quot;", 6); di += 6; break;
        case '\'': memcpy(dst + di, "&apos;", 6); di += 6; break;
        default:   dst[di++] = *src; break;
        }
    }
    dst[di] = '\0';
}

static void url_encode_path(const char *src, char *dst, size_t dst_len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t di = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && di + 4 < dst_len; p++) {
        if (isalnum(*p) || *p == '/' || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            dst[di++] = (char)*p;
        } else {
            dst[di++] = '%';
            dst[di++] = hex[*p >> 4];
            dst[di++] = hex[*p & 0x0F];
        }
    }
    dst[di] = '\0';
}

static void fmt_http_date(int64_t unix_sec, char *out, size_t out_len)
{
    time_t t = (time_t)(unix_sec > 0 ? unix_sec : 1700000000LL);
    struct tm tm_gmt;
    gmtime_r(&t, &tm_gmt);
    strftime(out, out_len, "%a, %d %b %Y %H:%M:%S GMT", &tm_gmt);
}

static bool dav_uri_to_rel(const char *uri, char *rel_out, size_t rel_len)
{
    if (strncasecmp(uri, "/dav", 4) != 0) return false;
    const char *sub = uri + 4;
    const char *q = strchr(sub, '?');
    size_t raw_len = q ? (size_t)(q - sub) : strlen(sub);
    if (raw_len == 0) {
        strlcpy(rel_out, "/", rel_len);
        return true;
    }
    if (raw_len >= rel_len) return false;
    char *enc = malloc(raw_len + 1);
    if (!enc) return false;
    memcpy(enc, sub, raw_len);
    enc[raw_len] = '\0';
    cp_url_decode(enc, rel_out, rel_len);
    free(enc);
    if (rel_out[0] == '\0') strlcpy(rel_out, "/", rel_len);
    return true;
}

static void send_prop_response(httpd_req_t *req, const char *dav_rel, bool is_dir,
                               uint64_t size, int64_t mtime, const char *name)
{
    char href_raw[MAX_DAV_PATH], href_enc[MAX_DAV_PATH * 2], xml_name[256], date_s[48];
    if (strcmp(dav_rel, "/") == 0) {
        strlcpy(href_raw, "/dav/", sizeof(href_raw));
    } else if (is_dir) {
        snprintf(href_raw, sizeof(href_raw), "/dav%s/", dav_rel);
    } else {
        snprintf(href_raw, sizeof(href_raw), "/dav%s", dav_rel);
    }
    url_encode_path(href_raw, href_enc, sizeof(href_enc));
    xml_escape(name, xml_name, sizeof(xml_name));
    fmt_http_date(mtime, date_s, sizeof(date_s));

    char *chunk = malloc(2048);
    if (!chunk) return;
    if (is_dir) {
        snprintf(chunk, 2048,
                 "<D:response>"
                 "<D:href>%s</D:href>"
                 "<D:propstat><D:prop>"
                 "<D:displayname>%s</D:displayname>"
                 "<D:resourcetype><D:collection/></D:resourcetype>"
                 "<D:getlastmodified>%s</D:getlastmodified>"
                 "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
                 "</D:response>",
                 href_enc, xml_name, date_s);
    } else {
        snprintf(chunk, 2048,
                 "<D:response>"
                 "<D:href>%s</D:href>"
                 "<D:propstat><D:prop>"
                 "<D:displayname>%s</D:displayname>"
                 "<D:resourcetype/>"
                 "<D:getcontentlength>%" PRIu64 "</D:getcontentlength>"
                 "<D:getcontenttype>%s</D:getcontenttype>"
                 "<D:getlastmodified>%s</D:getlastmodified>"
                 "<D:getetag>\"%" PRIu64 "-%" PRId64 "\"</D:getetag>"
                 "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
                 "</D:response>",
                 href_enc, xml_name, size, cp_mime_from_filename(name), date_s, size, mtime);
    }
    httpd_resp_sendstr_chunk(req, chunk);
    free(chunk);
}

static esp_err_t dav_options_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "DAV", "1, 2");
    httpd_resp_set_hdr(req, "MS-Author-Via", "DAV");
    httpd_resp_set_hdr(req, "Allow", "OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, PROPPATCH, MKCOL, MOVE, COPY, LOCK, UNLOCK");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_propfind_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No storage mounted");
    }

    char rel[MAX_DAV_PATH], ff_path[MAX_DAV_PATH], user[32];
    cp_auth_get_user(req, user, sizeof(user));
    bool is_vroot = false;
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
    if (cp_config_check_access(user, rel, ff_path, sizeof(ff_path), &is_vroot) < CP_PERM_READ) {
        return dav_deny(req, user);
    }

    // Drain request body if any
    if (req->content_len > 0 && req->content_len <= 4096) {
        char *tmp = malloc((size_t)req->content_len);
        if (tmp) {
            httpd_req_recv(req, tmp, req->content_len);
            free(tmp);
        }
    }

    char depth_hdr[16] = "1";
    httpd_req_get_hdr_value_str(req, "Depth", depth_hdr, sizeof(depth_hdr));
    int depth = (strcmp(depth_hdr, "0") == 0) ? 0 : 1;

    bool is_root = (strcmp(rel, "/") == 0);
    bool is_dir = is_root;
    uint64_t fsize = 0;
    int64_t mtime = 0;

    if (!is_root) {
        FILINFO *fno = malloc(sizeof(FILINFO));
        if (!fno) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        if (f_stat(ff_path, fno) != FR_OK) {
            free(fno);
            return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        }
        is_dir = (fno->fattrib & AM_DIR) != 0;
        fsize = (uint64_t)fno->fsize;
        mtime = cp_fattime_to_unix(fno->fdate, fno->ftime);
        free(fno);
    }

    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_sendstr_chunk(req, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");

    const char *base_name = is_root ? "dav" : (strrchr(rel, '/') ? strrchr(rel, '/') + 1 : rel);
    send_prop_response(req, rel, is_dir, fsize, mtime, base_name);

    if (is_vroot && depth > 0) {
        char names[12][48];
        int n = cp_config_list_root_entries(user, names, 12);
        for (int i = 0; i < n; i++) {
            char vrel[64];
            snprintf(vrel, sizeof(vrel), "/%s", names[i]);
            send_prop_response(req, vrel, true, 0, 0, names[i]);
        }
    } else if (is_dir && depth > 0) {
        FF_DIR *dir = malloc(sizeof(FF_DIR));
        FILINFO *fno = malloc(sizeof(FILINFO));
        if (dir && fno && f_opendir(dir, ff_path) == FR_OK) {
            while (f_readdir(dir, fno) == FR_OK && fno->fname[0] != '\0') {
                if (strcasecmp(fno->fname, "System Volume Information") == 0) continue;
                char child_rel[780];
                if (is_root) snprintf(child_rel, sizeof(child_rel), "/%s", fno->fname);
                else snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, fno->fname);
                send_prop_response(req, child_rel, (fno->fattrib & AM_DIR) != 0,
                                   (uint64_t)fno->fsize,
                                   cp_fattime_to_unix(fno->fdate, fno->ftime),
                                   fno->fname);
            }
            f_closedir(dir);
        }
        free(dir);
        free(fno);
    }

    httpd_resp_sendstr_chunk(req, "</D:multistatus>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t dav_get_head_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No storage");

    char rel[MAX_DAV_PATH], ff_path[MAX_DAV_PATH], user[32];
    cp_auth_get_user(req, user, sizeof(user));
    bool is_vroot = false;
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
    if (cp_config_check_access(user, rel, ff_path, sizeof(ff_path), &is_vroot) < CP_PERM_READ) {
        return dav_deny(req, user);
    }

    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    if (f_stat(ff_path, fno) != FR_OK || (fno->fattrib & AM_DIR)) {
        free(fno);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    }
    uint64_t fsize = (uint64_t)fno->fsize;
    free(fno);

    httpd_resp_set_type(req, cp_mime_from_filename(rel));
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");

    if (req->method == HTTP_HEAD) {
        char cl[32];
        snprintf(cl, sizeof(cl), "%" PRIu64, fsize);
        httpd_resp_set_hdr(req, "Content-Length", cl);
        return httpd_resp_send(req, NULL, 0);
    }

    FIL *fp = malloc(sizeof(FIL));
    uint8_t *buf = heap_caps_malloc(DAV_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fp || !buf || f_open(fp, ff_path, FA_READ) != FR_OK) {
        free(fp);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Open failed");
    }

    esp_err_t res = ESP_OK;
    if (fsize == 0) {
        res = httpd_resp_send(req, NULL, 0);
    } else {
        uint64_t left = fsize;
        while (left > 0) {
            UINT to_r = (left < DAV_BUF_SZ) ? (UINT)left : (UINT)DAV_BUF_SZ;
            UINT br = 0;
            if (f_read(fp, buf, to_r, &br) != FR_OK || br == 0) break;
            res = httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)br);
            if (res != ESP_OK) break;
            left -= br;
        }
        if (res == ESP_OK) res = httpd_resp_send_chunk(req, NULL, 0);
    }

    f_close(fp);
    free(fp);
    free(buf);
    return res;
}

static esp_err_t dav_put_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No storage");

    char rel[MAX_DAV_PATH], ff_path[MAX_DAV_PATH];
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel)) ||
        usb_storage_to_ff_path(rel, ff_path, sizeof(ff_path)) != ESP_OK || strlen(ff_path) <= 3) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }

    cp_mkdir_parents(ff_path);

    FIL *fp = malloc(sizeof(FIL));
    uint8_t *buf = heap_caps_malloc(DAV_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fp || !buf || f_open(fp, ff_path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
        free(fp);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Create failed");
    }

    size_t rem = (size_t)req->content_len;
    bool err = false;
    while (rem > 0) {
        size_t chunk = rem < DAV_BUF_SZ ? rem : DAV_BUF_SZ;
        int r = httpd_req_recv(req, (char *)buf, chunk);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            err = true;
            break;
        }
        UINT bw = 0;
        if (f_write(fp, buf, (UINT)r, &bw) != FR_OK || bw != (UINT)r) {
            err = true;
            break;
        }
        rem -= (size_t)r;
    }

    f_sync(fp);
    f_close(fp);
    free(fp);
    free(buf);

    if (err) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write error");
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_mkcol_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No storage");

    char rel[MAX_DAV_PATH], ff_path[MAX_DAV_PATH];
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel)) ||
        usb_storage_to_ff_path(rel, ff_path, sizeof(ff_path)) != ESP_OK || strlen(ff_path) <= 3) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
    FRESULT fr = f_mkdir(ff_path);
    if (fr == FR_EXIST) return httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "Already exists");
    if (fr != FR_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mkdir failed");
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static FRESULT dav_del_rec(const char *ff_path, int depth)
{
    if (depth > 16) return FR_TOO_MANY_OPEN_FILES;
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return FR_NOT_ENOUGH_CORE;
    FRESULT fr = f_stat(ff_path, fno);
    if (fr != FR_OK) { free(fno); return fr; }
    bool is_dir = (fno->fattrib & AM_DIR) != 0;
    free(fno);
    if (!is_dir) return f_unlink(ff_path);

    FF_DIR *dir = malloc(sizeof(FF_DIR));
    fno = malloc(sizeof(FILINFO));
    if (!dir || !fno || f_opendir(dir, ff_path) != FR_OK) {
        free(dir); free(fno); return FR_DISK_ERR;
    }
    char **kids = NULL;
    int cnt = 0, cap = 0;
    while (f_readdir(dir, fno) == FR_OK && fno->fname[0] != '\0') {
        char *c = malloc(strlen(ff_path) + strlen(fno->fname) + 3);
        if (!c) continue;
        sprintf(c, "%s/%s", ff_path, fno->fname);
        if (cnt >= cap) {
            int nc = cap ? cap * 2 : 16;
            char **nk = realloc(kids, (size_t)nc * sizeof(char *));
            if (!nk) { free(c); break; }
            kids = nk; cap = nc;
        }
        kids[cnt++] = c;
    }
    f_closedir(dir); free(dir); free(fno);
    for (int i = 0; i < cnt; i++) {
        dav_del_rec(kids[i], depth + 1);
        free(kids[i]);
    }
    free(kids);
    return f_unlink(ff_path);
}

static esp_err_t dav_delete_handler(httpd_req_t *req)
{
    if (!usb_storage_is_mounted()) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No storage");

    char rel[MAX_DAV_PATH], ff_path[MAX_DAV_PATH];
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel)) ||
        usb_storage_to_ff_path(rel, ff_path, sizeof(ff_path)) != ESP_OK || strlen(ff_path) <= 3) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
    if (dav_del_rec(ff_path, 0) != FR_OK) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Delete failed");
    }
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static bool parse_destination(httpd_req_t *req, char *ff_dst, size_t dst_len)
{
    char hdr[MAX_DAV_PATH + 64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Destination", hdr, sizeof(hdr)) != ESP_OK) return false;
    const char *p = strstr(hdr, "://");
    p = p ? strchr(p + 3, '/') : hdr;
    if (!p) return false;
    char rel[MAX_DAV_PATH];
    if (!dav_uri_to_rel(p, rel, sizeof(rel))) return false;
    return usb_storage_to_ff_path(rel, ff_dst, dst_len) == ESP_OK && strlen(ff_dst) > 3;
}

static esp_err_t dav_move_handler(httpd_req_t *req)
{
    char rel[MAX_DAV_PATH], ff_src[MAX_DAV_PATH], ff_dst[MAX_DAV_PATH];
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel)) ||
        usb_storage_to_ff_path(rel, ff_src, sizeof(ff_src)) != ESP_OK ||
        !parse_destination(req, ff_dst, sizeof(ff_dst))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid source or Destination");
    }
    cp_mkdir_parents(ff_dst);
    f_unlink(ff_dst);
    if (f_rename(ff_src, ff_dst) != FR_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Move failed");
    }
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_copy_handler(httpd_req_t *req)
{
    char rel[MAX_DAV_PATH], ff_src[MAX_DAV_PATH], ff_dst[MAX_DAV_PATH];
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel)) ||
        usb_storage_to_ff_path(rel, ff_src, sizeof(ff_src)) != ESP_OK ||
        !parse_destination(req, ff_dst, sizeof(ff_dst))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid source or Destination");
    }
    cp_mkdir_parents(ff_dst);

    FIL *in = malloc(sizeof(FIL)), *out = malloc(sizeof(FIL));
    uint8_t *buf = heap_caps_malloc(DAV_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!in || !out || !buf ||
        f_open(in, ff_src, FA_READ) != FR_OK ||
        f_open(out, ff_dst, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
        free(in); free(out); free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Copy failed");
    }
    UINT br = 0, bw = 0;
    while (f_read(in, buf, DAV_BUF_SZ, &br) == FR_OK && br > 0) {
        if (f_write(out, buf, br, &bw) != FR_OK || bw != br) break;
    }
    f_close(in); f_close(out);
    free(in); free(out); free(buf);
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_lock_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_set_hdr(req, "Lock-Token", "<opaquelocktoken:esp32p4-dav-lock>");
    return httpd_resp_sendstr(req,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
        "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>"
        "<D:depth>infinity</D:depth><D:timeout>Second-3600</D:timeout>"
        "<D:locktoken><D:href>opaquelocktoken:esp32p4-dav-lock</D:href></D:locktoken>"
        "</D:activelock></D:lockdiscovery></D:prop>");
}

static esp_err_t dav_unlock_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_proppatch_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    return httpd_resp_sendstr(req,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<D:multistatus xmlns:D=\"DAV:\"><D:response>"
        "<D:propstat><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
        "</D:response></D:multistatus>");
}

esp_err_t webdav_register_handlers(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = "/dav*", .method = HTTP_OPTIONS,   .handler = dav_options_handler },
        { .uri = "/dav*", .method = HTTP_PROPFIND,  .handler = dav_propfind_handler },
        { .uri = "/dav*", .method = HTTP_PROPPATCH, .handler = dav_proppatch_handler },
        { .uri = "/dav*", .method = HTTP_MKCOL,     .handler = dav_mkcol_handler },
        { .uri = "/dav*", .method = HTTP_GET,       .handler = dav_get_head_handler },
        { .uri = "/dav*", .method = HTTP_HEAD,      .handler = dav_get_head_handler },
        { .uri = "/dav*", .method = HTTP_PUT,       .handler = dav_put_handler },
        { .uri = "/dav*", .method = HTTP_DELETE,    .handler = dav_delete_handler },
        { .uri = "/dav*", .method = HTTP_MOVE,      .handler = dav_move_handler },
        { .uri = "/dav*", .method = HTTP_COPY,      .handler = dav_copy_handler },
        { .uri = "/dav*", .method = HTTP_LOCK,      .handler = dav_lock_handler },
        { .uri = "/dav*", .method = HTTP_UNLOCK,    .handler = dav_unlock_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]), TAG, "register /dav* failed");
    }
    ESP_LOGI(TAG, "WebDAV server registered at /dav");
    return ESP_OK;
}

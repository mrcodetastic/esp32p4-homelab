#include "mime_types.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

typedef struct {
    const char *ext;
    const char *mime;
} mime_entry_t;

static const mime_entry_t s_mimes[] = {
    {".html", "text/html; charset=utf-8"},
    {".htm",  "text/html; charset=utf-8"},
    {".css",  "text/css; charset=utf-8"},
    {".js",   "application/javascript; charset=utf-8"},
    {".mjs",  "application/javascript; charset=utf-8"},
    {".json", "application/json; charset=utf-8"},
    {".xml",  "application/xml; charset=utf-8"},
    {".txt",  "text/plain; charset=utf-8"},
    {".md",   "text/markdown; charset=utf-8"},
    {".log",  "text/plain; charset=utf-8"},
    {".csv",  "text/csv; charset=utf-8"},
    {".c",    "text/plain; charset=utf-8"},
    {".h",    "text/plain; charset=utf-8"},
    {".cpp",  "text/plain; charset=utf-8"},
    {".py",   "text/plain; charset=utf-8"},
    {".rs",   "text/plain; charset=utf-8"},
    {".go",   "text/plain; charset=utf-8"},
    {".sh",   "text/plain; charset=utf-8"},
    {".yaml", "text/plain; charset=utf-8"},
    {".yml",  "text/plain; charset=utf-8"},
    {".toml", "text/plain; charset=utf-8"},
    {".ini",  "text/plain; charset=utf-8"},
    {".cfg",  "text/plain; charset=utf-8"},
    // Images
    {".jpg",  "image/jpeg"},
    {".jpeg", "image/jpeg"},
    {".png",  "image/png"},
    {".gif",  "image/gif"},
    {".webp", "image/webp"},
    {".bmp",  "image/bmp"},
    {".svg",  "image/svg+xml"},
    {".ico",  "image/x-icon"},
    {".avif", "image/avif"},
    // Video
    {".mp4",  "video/mp4"},
    {".m4v",  "video/mp4"},
    {".webm", "video/webm"},
    {".mkv",  "video/x-matroska"},
    {".mov",  "video/quicktime"},
    {".avi",  "video/x-msvideo"},
    {".ogv",  "video/ogg"},
    {".ts",   "video/mp2t"},
    // Audio
    {".mp3",  "audio/mpeg"},
    {".flac", "audio/flac"},
    {".wav",  "audio/wav"},
    {".ogg",  "audio/ogg"},
    {".opus", "audio/opus"},
    {".m4a",  "audio/mp4"},
    {".aac",  "audio/aac"},
    // Documents & Archives
    {".pdf",  "application/pdf"},
    {".zip",  "application/zip"},
    {".gz",   "application/gzip"},
    {".tar",  "application/x-tar"},
    {".7z",   "application/x-7z-compressed"},
    {".rar",  "application/vnd.rar"},
    {".wasm", "application/wasm"},
    {".iso",  "application/octet-stream"},
};

const char *cp_mime_from_filename(const char *filename)
{
    if (!filename) {
        return "application/octet-stream";
    }
    const char *dot = strrchr(filename, '.');
    if (!dot) {
        return "application/octet-stream";
    }
    for (size_t i = 0; i < sizeof(s_mimes) / sizeof(s_mimes[0]); i++) {
        if (strcasecmp(dot, s_mimes[i].ext) == 0) {
            return s_mimes[i].mime;
        }
    }
    return "application/octet-stream";
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

size_t cp_url_decode(const char *src, char *dst, size_t dst_len)
{
    if (!src || !dst || dst_len == 0) {
        return 0;
    }
    size_t di = 0;
    while (*src && di + 1 < dst_len) {
        if (*src == '%' && src[1] && src[2]) {
            int hi = hex_val(src[1]);
            int lo = hex_val(src[2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                src += 3;
                continue;
            }
        } else if (*src == '+') {
            dst[di++] = ' ';
            src++;
            continue;
        }
        dst[di++] = *src++;
    }
    dst[di] = '\0';
    return di;
}

size_t cp_json_escape(const char *src, char *dst, size_t dst_len)
{
    if (!src || !dst || dst_len == 0) {
        return 0;
    }
    size_t di = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && di + 7 < dst_len; p++) {
        switch (*p) {
        case '"':  dst[di++] = '\\'; dst[di++] = '"';  break;
        case '\\': dst[di++] = '\\'; dst[di++] = '\\'; break;
        case '\b': dst[di++] = '\\'; dst[di++] = 'b';  break;
        case '\f': dst[di++] = '\\'; dst[di++] = 'f';  break;
        case '\n': dst[di++] = '\\'; dst[di++] = 'n';  break;
        case '\r': dst[di++] = '\\'; dst[di++] = 'r';  break;
        case '\t': dst[di++] = '\\'; dst[di++] = 't';  break;
        default:
            if (*p < 0x20) {
                di += (size_t)snprintf(dst + di, dst_len - di, "\\u%04x", *p);
            } else {
                dst[di++] = (char)*p;
            }
            break;
        }
    }
    dst[di] = '\0';
    return di;
}

int64_t cp_fattime_to_unix(uint16_t fdate, uint16_t ftime)
{
    if (fdate == 0 && ftime == 0) {
        return 0;
    }
    struct tm t = {0};
    t.tm_year = ((fdate >> 9) & 0x7F) + 80; // FAT epoch is 1980
    t.tm_mon  = ((fdate >> 5) & 0x0F) - 1;
    t.tm_mday = (fdate & 0x1F);
    t.tm_hour = (ftime >> 11) & 0x1F;
    t.tm_min  = (ftime >> 5) & 0x3F;
    t.tm_sec  = (ftime & 0x1F) * 2;
    t.tm_isdst = -1;
    time_t res = mktime(&t);
    return (res < 0) ? 0 : (int64_t)res;
}

void cp_unix_to_fattime(int64_t unix_sec, uint16_t *fdate, uint16_t *ftime)
{
    time_t t = (time_t)unix_sec;
    struct tm tm_val;
    localtime_r(&t, &tm_val);
    int year = tm_val.tm_year < 80 ? 0 : tm_val.tm_year - 80;
    if (fdate) {
        *fdate = (uint16_t)(((year & 0x7F) << 9) |
                            (((tm_val.tm_mon + 1) & 0x0F) << 5) |
                            (tm_val.tm_mday & 0x1F));
    }
    if (ftime) {
        *ftime = (uint16_t)(((tm_val.tm_hour & 0x1F) << 11) |
                            ((tm_val.tm_min & 0x3F) << 5) |
                            ((tm_val.tm_sec / 2) & 0x1F));
    }
}

int cp_query_get_param(const char *query, const char *key, char *out, size_t out_len)
{
    if (!query || !key || !out || out_len == 0) {
        return 0;
    }
    size_t key_len = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            size_t val_len = seg_len - key_len - 1;
            char *tmp = (char *)malloc(val_len + 1);
            if (!tmp) {
                return 0;
            }
            memcpy(tmp, p + key_len + 1, val_len);
            tmp[val_len] = '\0';
            cp_url_decode(tmp, out, out_len);
            free(tmp);
            return 1;
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    return 0;
}

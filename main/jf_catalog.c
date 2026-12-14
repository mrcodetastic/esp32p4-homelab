#include "jf_catalog.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "jf_scraper.h"
#include "mime_types.h"
#include "usb_storage.h"

static const char *TAG = "jf_cat";

#define JF_MAX_ITEMS       2500
#define JF_CACHE_LIB_PATH  "0:/cache/library.json"
#define JF_CACHE_USR_PATH  "0:/cache/userdata.json"

static SemaphoreHandle_t s_lock = NULL;
static jf_item_t *s_items = NULL;
static int s_count = 0;
static jf_config_t s_cfg = {0};
static volatile bool s_scanning = false;

const char *jf_item_type_to_str(jf_item_type_t t)
{
    switch (t) {
    case JF_ITEM_LIBRARY: return "CollectionFolder";
    case JF_ITEM_MOVIE:   return "Movie";
    case JF_ITEM_SERIES:  return "Series";
    case JF_ITEM_SEASON:  return "Season";
    case JF_ITEM_EPISODE: return "Episode";
    case JF_ITEM_VIDEO:   return "Video";
    default:              return "Video";
    }
}

static bool is_video_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    static const char *const exts[] = {
        ".mp4", ".mkv", ".m4v", ".webm", ".mov", ".avi", ".ts"
    };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (strcasecmp(dot, exts[i]) == 0) return true;
    }
    return false;
}

static bool file_exists(const char *ff_path)
{
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return false;
    bool ok = (f_stat(ff_path, fno) == FR_OK) && !(fno->fattrib & AM_DIR);
    free(fno);
    return ok;
}

static void dir_of_path(const char *path, char *out, size_t out_len)
{
    strlcpy(out, path, out_len);
    char *slash = strrchr(out, '/');
    if (slash) *slash = '\0';
}

static void stem_of_path(const char *path, char *out, size_t out_len)
{
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    strlcpy(out, base, out_len);
    char *dot = strrchr(out, '.');
    if (dot) *dot = '\0';
}

/* Parse clean title & optional year from a movie filename/folder */
static void parse_movie_name(const char *raw, char *out_name, size_t out_len, uint16_t *out_year)
{
    char tmp[160];
    strlcpy(tmp, raw, sizeof(tmp));
    char *dot = strrchr(tmp, '.');
    if (dot && is_video_ext(tmp)) *dot = '\0';

    for (char *p = tmp; *p; p++) {
        if (*p == '.' || *p == '_') *p = ' ';
    }

    *out_year = 0;
    // Find 4-digit year 1920..2039
    for (char *p = tmp; *p; p++) {
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) &&
            isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3]) &&
            !isdigit((unsigned char)p[4])) {
            int y = atoi(p);
            if (y >= 1920 && y <= 2039) {
                *out_year = (uint16_t)y;
                if (p > tmp && (p[-1] == '(' || p[-1] == '[')) p[-1] = '\0';
                else *p = '\0';
                break;
            }
        }
    }

    // Trim trailing spaces
    size_t len = strlen(tmp);
    while (len > 0 && (tmp[len - 1] == ' ' || tmp[len - 1] == '-')) {
        tmp[--len] = '\0';
    }
    strlcpy(out_name, tmp[0] ? tmp : raw, out_len);
}

/* Parse SxxEyy from TV episode filename */
static bool parse_sxxeyy(const char *name, uint16_t *out_s, uint16_t *out_e)
{
    for (const char *p = name; *p; p++) {
        if ((p[0] == 'S' || p[0] == 's') && isdigit((unsigned char)p[1]) && isdigit((unsigned char)p[2])) {
            int s = (p[1] - '0') * 10 + (p[2] - '0');
            const char *q = p + 3;
            if (*q == 'E' || *q == 'e') {
                q++;
                if (isdigit((unsigned char)q[0]) && isdigit((unsigned char)q[1])) {
                    int e = (q[0] - '0') * 10 + (q[1] - '0');
                    *out_s = (uint16_t)s;
                    *out_e = (uint16_t)e;
                    return true;
                }
            }
        }
    }
    return false;
}

static void find_local_images_and_subs(jf_item_t *it)
{
    char dir[256], stem[128], cand[400];
    dir_of_path(it->path, dir, sizeof(dir));
    stem_of_path(it->path, stem, sizeof(stem));

    // Subtitles
    snprintf(cand, sizeof(cand), "%s/%s.srt", dir, stem);
    if (file_exists(cand)) {
        strlcpy(it->sub_path, cand, sizeof(it->sub_path));
        strlcpy(it->sub_fmt, "srt", sizeof(it->sub_fmt));
    } else {
        snprintf(cand, sizeof(cand), "%s/%s.vtt", dir, stem);
        if (file_exists(cand)) {
            strlcpy(it->sub_path, cand, sizeof(it->sub_path));
            strlcpy(it->sub_fmt, "vtt", sizeof(it->sub_fmt));
        }
    }

    // Local primary poster
    const char *p_names[] = {"poster.jpg", "folder.jpg"};
    snprintf(cand, sizeof(cand), "%s/%s.jpg", dir, stem);
    if (file_exists(cand)) {
        strlcpy(it->local_primary, cand, sizeof(it->local_primary));
        it->has_primary_img = true;
    } else {
        for (size_t i = 0; i < 2; i++) {
            snprintf(cand, sizeof(cand), "%s/%s", dir, p_names[i]);
            if (file_exists(cand)) {
                strlcpy(it->local_primary, cand, sizeof(it->local_primary));
                it->has_primary_img = true;
                break;
            }
        }
    }

    // Local backdrop
    const char *b_names[] = {"backdrop.jpg", "fanart.jpg"};
    for (size_t i = 0; i < 2; i++) {
        snprintf(cand, sizeof(cand), "%s/%s", dir, b_names[i]);
        if (file_exists(cand)) {
            strlcpy(it->local_backdrop, cand, sizeof(it->local_backdrop));
            it->has_backdrop_img = true;
            break;
        }
    }

    // Cached scraped images (per-drive /cache/images)
    if (!it->has_primary_img) {
        snprintf(cand, sizeof(cand), "%u:/cache/images/%s_primary.jpg", (unsigned)it->vol_pdrv, it->id);
        if (file_exists(cand)) it->has_primary_img = true;
    }
    if (!it->has_backdrop_img) {
        snprintf(cand, sizeof(cand), "%u:/cache/images/%s_backdrop.jpg", (unsigned)it->vol_pdrv, it->id);
        if (file_exists(cand)) it->has_backdrop_img = true;
    }
}

static int find_item_idx_locked(const char *id)
{
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_items[i].id, id) == 0) return i;
    }
    return -1;
}

static void load_userdata_locked(void)
{
    char usr_path[64];
    if (!storage_config_cache_path("userdata.json", usr_path, sizeof(usr_path))) return;
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return;
    if (f_stat(usr_path, fno) != FR_OK || fno->fsize == 0 || fno->fsize > 131072) {
        free(fno);
        return;
    }
    uint32_t sz = (uint32_t)fno->fsize;
    free(fno);

    FIL *fp = malloc(sizeof(FIL));
    char *buf = malloc(sz + 1);
    if (!fp || !buf) { free(fp); free(buf); return; }
    if (f_open(fp, usr_path, FA_READ) == FR_OK) {
        UINT br = 0;
        f_read(fp, buf, sz, &br);
        f_close(fp);
        buf[br] = '\0';
        cJSON *root = cJSON_Parse(buf);
        if (root) {
            const cJSON *entry = NULL;
            cJSON_ArrayForEach(entry, root) {
                int idx = find_item_idx_locked(entry->string);
                if (idx >= 0) {
                    const cJSON *jt = cJSON_GetObjectItem(entry, "ticks");
                    const cJSON *jp = cJSON_GetObjectItem(entry, "played");
                    const cJSON *jl = cJSON_GetObjectItem(entry, "last");
                    if (cJSON_IsNumber(jt)) s_items[idx].playback_ticks = (uint64_t)jt->valuedouble;
                    if (cJSON_IsBool(jp)) s_items[idx].played = cJSON_IsTrue(jp);
                    if (cJSON_IsNumber(jl)) s_items[idx].last_played = (int64_t)jl->valuedouble;
                }
            }
            cJSON_Delete(root);
        }
    }
    free(fp);
    free(buf);
}

static void save_userdata_locked(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    for (int i = 0; i < s_count; i++) {
        if (s_items[i].playback_ticks > 0 || s_items[i].played) {
            cJSON *u = cJSON_CreateObject();
            cJSON_AddNumberToObject(u, "ticks", (double)s_items[i].playback_ticks);
            cJSON_AddBoolToObject(u, "played", s_items[i].played);
            cJSON_AddNumberToObject(u, "last", (double)s_items[i].last_played);
            cJSON_AddItemToObject(root, s_items[i].id, u);
        }
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) return;

    char usr_path[64];
    if (!storage_config_cache_path("userdata.json", usr_path, sizeof(usr_path))) { free(txt); return; }
    FIL *fp = malloc(sizeof(FIL));
    if (fp && f_open(fp, usr_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
        UINT bw = 0;
        f_write(fp, txt, (UINT)strlen(txt), &bw);
        f_close(fp);
    }
    free(fp);
    free(txt);
}

static jf_item_t *add_item_locked(void)
{
    if (s_count >= JF_MAX_ITEMS) return NULL;
    jf_item_t *it = &s_items[s_count++];
    memset(it, 0, sizeof(*it));
    return it;
}

static void scan_dir_recursive(const char *ff_dir, uint8_t vol_pdrv, const char *lib_id, jf_library_type_t lib_type,
                               const char *series_id, int depth)
{
    if (depth > 6) return;

    FF_DIR *dir = malloc(sizeof(FF_DIR));
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!dir || !fno) { free(dir); free(fno); return; }
    if (f_opendir(dir, ff_dir) != FR_OK) { free(dir); free(fno); return; }

    while (1) {
        if (f_readdir(dir, fno) != FR_OK || fno->fname[0] == '\0') break;
        if (fno->fname[0] == '.' || strcasecmp(fno->fname, "System Volume Information") == 0) continue;

        char child_path[512];
        snprintf(child_path, sizeof(child_path), "%s/%s", ff_dir, fno->fname);

        if (fno->fattrib & AM_DIR) {
            if (lib_type == JF_LIB_TVSHOWS && series_id == NULL) {
                // Top-level folder in TV library is a Series
                char sid[33];
                jf_make_id(child_path, sid);
                xSemaphoreTake(s_lock, portMAX_DELAY);
                jf_item_t *ser = add_item_locked();
                if (ser) {
                    strlcpy(ser->id, sid, sizeof(ser->id));
                    strlcpy(ser->parent_id, lib_id, sizeof(ser->parent_id));
                    strlcpy(ser->library_id, lib_id, sizeof(ser->library_id));
                    ser->type = JF_ITEM_SERIES;
                    ser->lib_type = lib_type;
                    ser->vol_pdrv = vol_pdrv;
                    strlcpy(ser->name, fno->fname, sizeof(ser->name));
                    strlcpy(ser->path, child_path, sizeof(ser->path));
                    find_local_images_and_subs(ser);
                }
                xSemaphoreGive(s_lock);
                scan_dir_recursive(child_path, vol_pdrv, lib_id, lib_type, sid, depth + 1);
            } else {
                scan_dir_recursive(child_path, vol_pdrv, lib_id, lib_type, series_id, depth + 1);
            }
        } else if (is_video_ext(fno->fname)) {
            jf_media_probe_t probe;
            jf_probe_file(child_path, (uint64_t)fno->fsize, &probe);

            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (lib_type == JF_LIB_TVSHOWS && series_id != NULL) {
                uint16_t snum = 1, enum_num = 1;
                parse_sxxeyy(fno->fname, &snum, &enum_num);

                // Ensure Season item exists
                char season_key[64], season_id[33];
                snprintf(season_key, sizeof(season_key), "%s:S%02u", series_id, snum);
                jf_make_id(season_key, season_id);
                if (find_item_idx_locked(season_id) < 0) {
                    jf_item_t *sea = add_item_locked();
                    if (sea) {
                        strlcpy(sea->id, season_id, sizeof(sea->id));
                        strlcpy(sea->parent_id, series_id, sizeof(sea->parent_id));
                        strlcpy(sea->series_id, series_id, sizeof(sea->series_id));
                        strlcpy(sea->library_id, lib_id, sizeof(sea->library_id));
                        sea->type = JF_ITEM_SEASON;
                        sea->lib_type = lib_type;
                        sea->season_num = snum;
                        snprintf(sea->name, sizeof(sea->name), "Season %u", snum);
                    }
                }

                jf_item_t *ep = add_item_locked();
                if (ep) {
                    jf_make_id(child_path, ep->id);
                    strlcpy(ep->parent_id, season_id, sizeof(ep->parent_id));
                    strlcpy(ep->series_id, series_id, sizeof(ep->series_id));
                    strlcpy(ep->library_id, lib_id, sizeof(ep->library_id));
                    ep->type = JF_ITEM_EPISODE;
                    ep->lib_type = lib_type;
                    ep->season_num = snum;
                    ep->episode_num = enum_num;
                    strlcpy(ep->name, fno->fname, sizeof(ep->name));
                    char *dot = strrchr(ep->name, '.');
                    if (dot) *dot = '\0';
                    strlcpy(ep->path, child_path, sizeof(ep->path));
                    ep->file_size = (uint64_t)fno->fsize;
                    ep->mtime = cp_fattime_to_unix(fno->fdate, fno->ftime);
                    ep->vol_pdrv = vol_pdrv;
                    ep->probe = probe;
                    find_local_images_and_subs(ep);
                }
            } else {
                jf_item_t *mv = add_item_locked();
                if (mv) {
                    jf_make_id(child_path, mv->id);
                    strlcpy(mv->parent_id, lib_id, sizeof(mv->parent_id));
                    strlcpy(mv->library_id, lib_id, sizeof(mv->library_id));
                    mv->type = (lib_type == JF_LIB_HOMEVIDEOS) ? JF_ITEM_VIDEO : JF_ITEM_MOVIE;
                    mv->lib_type = lib_type;
                    parse_movie_name(fno->fname, mv->name, sizeof(mv->name), &mv->year);
                    strlcpy(mv->path, child_path, sizeof(mv->path));
                    mv->file_size = (uint64_t)fno->fsize;
                    mv->mtime = cp_fattime_to_unix(fno->fdate, fno->ftime);
                    mv->vol_pdrv = vol_pdrv;
                    mv->probe = probe;
                    find_local_images_and_subs(mv);
                }
            }
            xSemaphoreGive(s_lock);
        }
    }

    f_closedir(dir);
    free(dir);
    free(fno);
}

static void scan_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Starting Jellyfin library scan...");

    jf_config_t cfg;
    jf_config_load_or_create(&cfg);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = cfg;
    s_count = 0;

    for (int i = 0; i < cfg.library_count; i++) {
        char ff_lib[256];
        if (usb_storage_to_ff_path(cfg.libraries[i].path, ff_lib, sizeof(ff_lib)) != ESP_OK) continue;
        f_mkdir(ff_lib); // Ensure library folder exists

        jf_item_t *lib = add_item_locked();
        if (lib) {
            jf_make_id(ff_lib, lib->id);
            strlcpy(lib->library_id, lib->id, sizeof(lib->library_id));
            lib->type = JF_ITEM_LIBRARY;
            lib->lib_type = cfg.libraries[i].type;
            strlcpy(lib->name, cfg.libraries[i].name, sizeof(lib->name));
            strlcpy(lib->path, ff_lib, sizeof(lib->path));
        }
    }
    xSemaphoreGive(s_lock);

    for (int i = 0; i < cfg.library_count; i++) {
        char ff_lib[256], lib_id[33];
        uint8_t lib_pdrv = 0;
        if (storage_resolve_path(cfg.libraries[i].path, ff_lib, sizeof(ff_lib), &lib_pdrv) != ESP_OK) continue;
        storage_ensure_drive_cache(lib_pdrv);
        jf_make_id(ff_lib, lib_id);
        scan_dir_recursive(ff_lib, lib_pdrv, lib_id, cfg.libraries[i].type, NULL, 0);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    load_userdata_locked();
    int total = s_count;
    xSemaphoreGive(s_lock);

    s_scanning = false;
    ESP_LOGI(TAG, "Jellyfin scan complete: %d catalog items", total);
    jf_scraper_notify();
    vTaskDelete(NULL);
}

esp_err_t jf_catalog_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_items = heap_caps_calloc(JF_MAX_ITEMS, sizeof(jf_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lock || !s_items) {
        return ESP_ERR_NO_MEM;
    }
    jf_config_fill_defaults(&s_cfg);
    return ESP_OK;
}

void jf_catalog_trigger_scan(void)
{
    if (s_scanning || !usb_storage_is_mounted()) return;
    s_scanning = true;
    if (xTaskCreate(scan_task, "jf_scan", 8192, NULL, 3, NULL) != pdPASS) {
        s_scanning = false;
    }
}

void jf_catalog_clear(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count = 0;
    xSemaphoreGive(s_lock);
}

void jf_catalog_get_config(jf_config_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

void jf_catalog_get_stats(int *out_total, bool *out_scanning)
{
    if (out_total) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        *out_total = s_count;
        xSemaphoreGive(s_lock);
    }
    if (out_scanning) *out_scanning = s_scanning;
}

bool jf_catalog_get_item(const char *id, jf_item_t *out)
{
    if (!id || !out || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = find_item_idx_locked(id);
    if (idx >= 0) *out = s_items[idx];
    xSemaphoreGive(s_lock);
    return idx >= 0;
}

const jf_item_t *jf_catalog_lock_items(int *out_count)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (out_count) *out_count = s_count;
    return s_items;
}

void jf_catalog_unlock(void)
{
    xSemaphoreGive(s_lock);
}

void jf_catalog_update_playback(const char *id, uint64_t ticks, bool set_played, bool played_val)
{
    if (!id || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = find_item_idx_locked(id);
    if (idx >= 0) {
        s_items[idx].playback_ticks = ticks;
        if (set_played) {
            s_items[idx].played = played_val;
        } else if (s_items[idx].probe.runtime_ticks > 0 &&
                   ticks >= (s_items[idx].probe.runtime_ticks * 9) / 10) {
            s_items[idx].played = true;
        }
        save_userdata_locked();
    }
    xSemaphoreGive(s_lock);
}

void jf_catalog_set_scraped(const char *id, const char *overview, uint16_t year, float rating,
                            bool has_primary, bool has_backdrop)
{
    if (!id || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = find_item_idx_locked(id);
    if (idx >= 0) {
        if (overview && overview[0]) strlcpy(s_items[idx].overview, overview, sizeof(s_items[idx].overview));
        if (year > 0) s_items[idx].year = year;
        if (rating > 0.0f) s_items[idx].rating = rating;
        if (has_primary) s_items[idx].has_primary_img = true;
        if (has_backdrop) s_items[idx].has_backdrop_img = true;
        s_items[idx].scraped = true;
    }
    xSemaphoreGive(s_lock);
}

void jf_catalog_save_cache(void)
{
    // Userdata is saved on each playback update; library cache can be extended later if needed.
}

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "jf_config.h"
#include "jf_probe.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    JF_ITEM_LIBRARY = 0,
    JF_ITEM_MOVIE,
    JF_ITEM_SERIES,
    JF_ITEM_SEASON,
    JF_ITEM_EPISODE,
    JF_ITEM_VIDEO,
} jf_item_type_t;

typedef struct {
    char id[33];
    char parent_id[33];
    char series_id[33];
    char library_id[33];
    jf_item_type_t type;
    jf_library_type_t lib_type;
    char name[128];
    char path[256];
    char sub_path[256];
    char sub_fmt[8];
    char overview[384];
    uint16_t year;
    float rating;
    uint16_t season_num;
    uint16_t episode_num;
    uint64_t file_size;
    int64_t mtime;
    uint8_t vol_pdrv;
    jf_media_probe_t probe;
    bool has_primary_img;
    bool has_backdrop_img;
    char local_primary[256];
    char local_backdrop[256];
    bool scraped;
    uint64_t playback_ticks;
    bool played;
    int64_t last_played;
} jf_item_t;

/**
 * @brief Initialize PSRAM catalog mutex and state.
 */
esp_err_t jf_catalog_init(void);

/**
 * @brief Trigger an asynchronous background scan of all configured libraries.
 */
void jf_catalog_trigger_scan(void);

/**
 * @brief Clear catalog in RAM (e.g. when USB drive is unplugged).
 */
void jf_catalog_clear(void);

/**
 * @brief Get snapshot of Jellyfin config.
 */
void jf_catalog_get_config(jf_config_t *out);

/**
 * @brief Get catalog counts & status.
 */
void jf_catalog_get_stats(int *out_total, bool *out_scanning);

/**
 * @brief Find an item by ID and copy it to `out`. Returns true if found.
 */
bool jf_catalog_get_item(const char *id, jf_item_t *out);

/**
 * @brief Lock catalog for read-only iteration. Must call jf_catalog_unlock() when done.
 */
const jf_item_t *jf_catalog_lock_items(int *out_count);
void jf_catalog_unlock(void);

/**
 * @brief Update playback progress/played state and persist to /cache/userdata.json.
 */
void jf_catalog_update_playback(const char *id, uint64_t ticks, bool set_played, bool played_val);

/**
 * @brief Update scraped metadata & image flags for an item.
 */
void jf_catalog_set_scraped(const char *id, const char *overview, uint16_t year, float rating,
                            bool has_primary, bool has_backdrop);

/**
 * @brief Persist catalog to 0:/cache/library.json.
 */
void jf_catalog_save_cache(void);

/**
 * @brief Convert jf_item_type_t to Jellyfin API Type string ("Movie", "Series", "Season", "Episode", "Video", "CollectionFolder").
 */
const char *jf_item_type_to_str(jf_item_type_t t);

#ifdef __cplusplus
}
#endif

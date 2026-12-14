#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define JF_MAX_USERS      4
#define JF_MAX_LIBRARIES  8

typedef enum {
    JF_LIB_MOVIES = 0,
    JF_LIB_TVSHOWS,
    JF_LIB_HOMEVIDEOS,
    JF_LIB_MUSIC,
} jf_library_type_t;

typedef struct {
    char name[48];
    char path[128];
    jf_library_type_t type;
} jf_library_cfg_t;

typedef struct {
    char name[32];
    char password[64];
    char id[33];
} jf_user_cfg_t;

#define JF_DEFAULT_SERVER_VERSION "10.11.0"

typedef struct {
    char server_name[64];
    char server_id[33];
    char server_version[16];
    uint16_t port;
    char tmdb_api_key[96];
    bool scrape_online;
    jf_user_cfg_t users[JF_MAX_USERS];
    int user_count;
    jf_library_cfg_t libraries[JF_MAX_LIBRARIES];
    int library_count;
} jf_config_t;

/**
 * @brief Populate a jf_config_t with valid default server identity, user, and libraries.
 *        Safe to call at boot before any USB/SD storage is mounted.
 */
void jf_config_fill_defaults(jf_config_t *cfg);

/**
 * @brief Load 0:/config/jellyfin.json from USB storage, creating a default file if missing.
 */
esp_err_t jf_config_load_or_create(jf_config_t *out);

/**
 * @brief Convert library type enum to Jellyfin CollectionType string ("movies", "tvshows", "homevideos", "music").
 */
const char *jf_lib_type_to_str(jf_library_type_t t);

/**
 * @brief Generate deterministic 32-hex ID from an arbitrary string key.
 */
void jf_make_id(const char *key, char out_id[33]);

#ifdef __cplusplus
}
#endif

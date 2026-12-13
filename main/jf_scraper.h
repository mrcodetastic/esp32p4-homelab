#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the low-priority background TMDB / TVMaze metadata & poster scraper task.
 */
esp_err_t jf_scraper_init(void);

/**
 * @brief Wake up the scraper after a catalog scan finishes.
 */
void jf_scraper_notify(void);

/**
 * @brief Returns true if the scraper is currently fetching metadata/images.
 */
bool jf_scraper_is_active(void);

#ifdef __cplusplus
}
#endif

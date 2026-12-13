#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the Jellyfin-compatible Direct Play HTTP server (default port 8096).
 */
esp_err_t jf_server_start(void);

#ifdef __cplusplus
}
#endif

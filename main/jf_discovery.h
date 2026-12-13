#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start UDP port 7359 Jellyfin server auto-discovery responder.
 */
esp_err_t jf_discovery_start(void);

#ifdef __cplusplus
}
#endif

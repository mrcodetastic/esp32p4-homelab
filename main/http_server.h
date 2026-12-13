#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the Copyparty HTTP server on CONFIG_COPYPARTY_HTTP_PORT.
 */
esp_err_t copyparty_httpd_start(void);

#ifdef __cplusplus
}
#endif

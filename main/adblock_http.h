#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register /adblock UI and /api/adblock endpoints on the Copyparty HTTP server.
 */
esp_err_t adblock_http_register_handlers(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register Copyparty WebDAV handlers (/dav) on the HTTP server.
 */
esp_err_t webdav_register_handlers(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

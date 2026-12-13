#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize up2k-style resumable chunked upload subsystem.
 */
esp_err_t upload_up2k_init(void);

/**
 * @brief Create parent directories recursively for a FatFs path (e.g. "0:/a/b/c.txt").
 */
esp_err_t cp_mkdir_parents(const char *ff_path);

/**
 * @brief HTTP handlers for up2k resumable uploads and raw PUT.
 */
esp_err_t upload_handler_init(httpd_req_t *req);
esp_err_t upload_handler_chunk(httpd_req_t *req);
esp_err_t upload_handler_finish(httpd_req_t *req);
esp_err_t upload_handler_cancel(httpd_req_t *req);
esp_err_t upload_handler_raw_put(httpd_req_t *req);

#ifdef __cplusplus
}
#endif

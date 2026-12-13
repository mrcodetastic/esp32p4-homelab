#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CP_PERM_NONE = 0,
    CP_PERM_READ = 1,
    CP_PERM_RW   = 2,
} cp_perm_t;

esp_err_t cp_config_init(void);
void cp_config_reload(void);

bool cp_config_has_acl(void);
bool cp_config_has_users(void);

/**
 * @brief Extract authenticated username from Cookie (cp_user) or HTTP Basic Auth.
 *        Sets out_user to "" if anonymous.
 */
void cp_auth_get_user(httpd_req_t *req, char *out_user, size_t out_len);

/**
 * @brief Check permission for `username` on `web_path` and resolve to FatFs path.
 */
cp_perm_t cp_config_check_access(const char *username, const char *web_path,
                                 char *out_ff_path, size_t ff_len,
                                 bool *out_is_virtual_root);

/**
 * @brief List visible root entries ("sd", "usb0", ... or configured share names).
 */
int cp_config_list_root_entries(const char *username, char out_names[][48], int max_entries);

/**
 * @brief Register /api/cp/login, /api/cp/logout, /api/cp/whoami on HTTP server.
 */
esp_err_t cp_auth_register_handlers(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

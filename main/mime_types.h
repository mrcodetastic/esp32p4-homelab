#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Return MIME type string for a filename based on its extension.
 */
const char *cp_mime_from_filename(const char *filename);

/**
 * @brief URL-decode src into dst (NUL-terminated). Safe if src == dst.
 */
size_t cp_url_decode(const char *src, char *dst, size_t dst_len);

/**
 * @brief Escape a UTF-8 string for safe JSON output (without surrounding quotes).
 *        Returns number of bytes written (excluding NUL).
 */
size_t cp_json_escape(const char *src, char *dst, size_t dst_len);

/**
 * @brief Convert FatFs fdate/ftime to Unix epoch seconds.
 */
int64_t cp_fattime_to_unix(uint16_t fdate, uint16_t ftime);

/**
 * @brief Convert Unix epoch seconds to FatFs fdate/ftime.
 */
void cp_unix_to_fattime(int64_t unix_sec, uint16_t *fdate, uint16_t *ftime);

/**
 * @brief Extract a query parameter value (URL-decoded) from a query string.
 *        Returns true if found.
 */
int cp_query_get_param(const char *query, const char *key, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif

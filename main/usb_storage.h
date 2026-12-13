#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MOUNT_POINT "/usb0"
#define USB_MAX_DRIVES  4

typedef struct {
    bool mounted;
    bool ejected;
    char fs_type[16];     // "exFAT", "FAT32", "FAT16", "FAT12", "Unknown"
    char label[32];
    char vendor[32];
    char product[32];
    uint32_t sector_size;
    uint64_t total_bytes;
    uint64_t free_bytes;
} usb_storage_info_t;

/**
 * @brief Start USB Host stack and MSC exFAT/FAT auto-mounter.
 */
esp_err_t usb_storage_init(void);

/**
 * @brief Check if a USB mass storage volume is currently mounted.
 */
bool usb_storage_is_mounted(void);

/**
 * @brief Get current USB storage metadata & free space (refreshes free space if refresh_space=true).
 */
void usb_storage_get_info(usb_storage_info_t *out, bool refresh_space);

/**
 * @brief Safely unmount the USB drive so it can be unplugged without corruption.
 */
esp_err_t usb_storage_eject(void);

int usb_storage_get_mounted_count(void);
int usb_storage_get_primary_slot(void);
bool usb_storage_get_slot_info(int slot, usb_storage_info_t *out, bool refresh_space);

typedef struct {
    bool mounted;
    char fs_type[16];
    char label[32];
    char name[32];
    uint64_t total_bytes;
    uint64_t free_bytes;
} sd_storage_info_t;

/**
 * @brief Initialize and mount the onboard MicroSD card (SDMMC Slot 0).
 */
esp_err_t sd_storage_init(void);

/**
 * @brief Check if the MicroSD card is currently mounted.
 */
bool sd_storage_is_mounted(void);

/**
 * @brief Get current MicroSD card metadata & free space.
 */
void sd_storage_get_info(sd_storage_info_t *out, bool refresh_space);

/**
 * @brief Safely unmount the MicroSD card.
 */
esp_err_t sd_storage_eject(void);

/**
 * @brief Returns true when BOTH USB HDD and MicroSD card are mounted simultaneously.
 */
bool storage_has_both_mounted(void);

/**
 * @brief Returns primary FatFs drive digit ('0'..'9') for /config and /cache.
 */
char storage_get_primary_drive_char(void);

typedef void (*usb_storage_mount_cb_t)(bool mounted);

/**
 * @brief Register a callback invoked when USB storage mounts or unmounts.
 */
void usb_storage_register_mount_cb(usb_storage_mount_cb_t cb);

/**
 * @brief Convert a relative web path (e.g. "/movies/demo.mkv") to a FatFs drive path ("0:/movies/demo.mkv").
 *        Rejects path traversal ("..").
 */
esp_err_t usb_storage_to_ff_path(const char *rel_path, char *out_buf, size_t out_len);

#ifdef __cplusplus
}
#endif

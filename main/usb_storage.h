#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MOUNT_POINT       "/usb"
#define STORAGE_MAX_USB_DEVS  4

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

typedef struct {
    bool mounted;
    char fs_type[16];
    char label[32];
    char name[32];
    uint64_t total_bytes;
    uint64_t free_bytes;
} sd_storage_info_t;

typedef struct {
    bool mounted;
    bool is_sd;
    bool ejected;
    uint8_t usb_addr;
    uint8_t pdrv;
    char mount_name[8];   // "sd", "usb0", "usb1", "usb2", "usb3"
    char fs_type[16];
    char label[32];
    char product[32];
    uint32_t sector_size;
    uint64_t total_bytes;
    uint64_t free_bytes;
} storage_vol_info_t;

typedef void (*usb_storage_mount_cb_t)(bool mounted);

esp_err_t usb_storage_init(void);
bool usb_storage_is_mounted(void);
void usb_storage_get_info(usb_storage_info_t *out, bool refresh_space);
esp_err_t usb_storage_eject(void);

esp_err_t sd_storage_init(void);
bool sd_storage_is_mounted(void);
void sd_storage_get_info(sd_storage_info_t *out, bool refresh_space);
esp_err_t sd_storage_eject(void);
esp_err_t sd_storage_remount(void);

bool storage_has_both_mounted(void);
char storage_get_primary_drive_char(void);
void usb_storage_register_mount_cb(usb_storage_mount_cb_t cb);

/**
 * @brief Get all currently mounted volumes (SD + USB0..3). Returns count.
 */
int storage_get_volumes(storage_vol_info_t *out, int max_vols, bool refresh_space);

/**
 * @brief Get all known volumes including ejected USB drives and the SD slot.
 */
int storage_get_all_volumes(storage_vol_info_t *out, int max_vols, bool refresh_space);

/**
 * @brief Safely eject a specific volume by mount_name ("usb0".."usb3", "sd").
 */
esp_err_t storage_eject_volume(const char *mount_name);

/**
 * @brief Remount a previously ejected volume (or newly inserted SD card) by mount_name.
 */
esp_err_t storage_remount_volume(const char *mount_name);

/**
 * @brief Deterministic Config Volume Priority:
 *        1. /sd if mounted
 *        2. First usb0..usb3 that already has a valid /config directory
 *        3. First mounted usb0..usb3 (creates /config)
 *        Returns pdrv (0..9), or -1 if no storage is mounted.
 */
int storage_get_config_pdrv(void);

/**
 * @brief Get mount name of the active Config Volume ("sd", "usb0", ...).
 */
bool storage_get_config_vol_name(char *out, size_t out_len);

/**
 * @brief Format "<cfg_pdrv>:/config/<filename>" (returns false if no storage).
 */
bool storage_config_path(const char *filename, char *out_buf, size_t out_len);

/**
 * @brief Ensure "<cfg_pdrv>:/cache" exists and format "<cfg_pdrv>:/cache/<filename>".
 */
bool storage_config_cache_path(const char *filename, char *out_buf, size_t out_len);

/**
 * @brief Ensure "<pdrv>:/cache" and "<pdrv>:/cache/images" exist on a specific drive.
 */
esp_err_t storage_ensure_drive_cache(uint8_t pdrv);

/**
 * @brief Resolve "/sd/...", "/usb0/...", "@LABEL/...", or "/..." to FatFs path + optional pdrv.
 *        Rejects ".." and "System Volume Information".
 */
esp_err_t storage_resolve_path(const char *rel_path, char *out_ff, size_t out_len, uint8_t *out_pdrv);

/**
 * @brief Legacy wrapper for storage_resolve_path(rel_path, out_buf, out_len, NULL).
 */
esp_err_t usb_storage_to_ff_path(const char *rel_path, char *out_buf, size_t out_len);

#ifdef __cplusplus
}
#endif

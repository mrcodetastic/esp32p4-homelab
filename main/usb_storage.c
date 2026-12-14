#include "usb_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usb/usb_host.h"

static const char *TAG = "storage";

typedef enum {
    USB_MSG_CONNECTED,
    USB_MSG_DISCONNECTED,
    USB_MSG_EJECT_SLOT,
    USB_MSG_REMOUNT_SLOT,
} usb_msg_id_t;

typedef struct {
    usb_msg_id_t id;
    uint8_t dev_addr;
    int slot;
    msc_host_device_handle_t dev_handle;
} usb_msg_t;

typedef struct {
    bool mounted;
    bool ejected;
    uint8_t usb_addr;
    uint8_t pdrv;
    msc_host_device_handle_t msc_dev;
    msc_host_vfs_handle_t vfs_handle;
    char fs_type[16];
    char label[32];
    char vendor[32];
    char product[32];
    uint32_t sector_size;
    uint64_t total_bytes;
    uint64_t free_bytes;
} usb_slot_t;

static QueueHandle_t s_queue = NULL;
static SemaphoreHandle_t s_lock = NULL;

static usb_slot_t s_usb[STORAGE_MAX_USB_DEVS] = {0};

static sdmmc_card_t *s_sd_card = NULL;
static sd_pwr_ctrl_handle_t s_sd_ldo = NULL;
static sd_storage_info_t s_sd_info = {0};
static uint8_t s_sd_pdrv = 0;
static bool s_sd_ejected = false;

static usb_storage_mount_cb_t s_mount_cb = NULL;

static const char *fs_type_to_str(BYTE fs_type)
{
    switch (fs_type) {
    case FS_FAT12: return "FAT12";
    case FS_FAT16: return "FAT16";
    case FS_FAT32: return "FAT32";
#if FF_FS_EXFAT
    case FS_EXFAT: return "exFAT";
#endif
    default: return "Unknown";
    }
}

static void ensure_media_dir(uint8_t pdrv)
{
    char path[32];
    snprintf(path, sizeof(path), "%u:/media", (unsigned)pdrv);
    FRESULT fr = f_mkdir(path);
    if (fr != FR_OK && fr != FR_EXIST) {
        ESP_LOGW(TAG, "f_mkdir(%s) failed: %d", path, fr);
    }
}

esp_err_t storage_ensure_drive_cache(uint8_t pdrv)
{
    char p1[32], p2[40];
    snprintf(p1, sizeof(p1), "%u:/cache", (unsigned)pdrv);
    snprintf(p2, sizeof(p2), "%u:/cache/images", (unsigned)pdrv);
    FRESULT fr = f_mkdir(p1);
    if (fr != FR_OK && fr != FR_EXIST) return ESP_FAIL;
    fr = f_mkdir(p2);
    return (fr == FR_OK || fr == FR_EXIST) ? ESP_OK : ESP_FAIL;
}

static void refresh_pdrv_stats(uint8_t pdrv, uint32_t sector_size, char *fs_type, size_t fs_len,
                               char *label, size_t lbl_len, uint64_t *total_b, uint64_t *free_b)
{
    FATFS *fs = NULL;
    DWORD free_clust = 0;
    char drv[8];
    snprintf(drv, sizeof(drv), "%u:", (unsigned)pdrv);
    if (f_getfree(drv, &free_clust, &fs) == FR_OK && fs != NULL) {
        uint64_t ss = sector_size ? sector_size : 512;
        *total_b = (uint64_t)(fs->n_fatent - 2) * (uint64_t)fs->csize * ss;
        *free_b  = (uint64_t)free_clust * (uint64_t)fs->csize * ss;
        strlcpy(fs_type, fs_type_to_str(fs->fs_type), fs_len);
    }
#if FF_USE_LABEL
    char tmp_lbl[32] = {0};
    DWORD vsn = 0;
    if (f_getlabel(drv, tmp_lbl, &vsn) == FR_OK) {
        strlcpy(label, tmp_lbl, lbl_len);
    }
#endif
}

static void wstring_to_ascii(const wchar_t *src, char *dst, size_t dst_len)
{
    size_t i = 0;
    if (!src || dst_len == 0) return;
    while (src[i] != 0 && i + 1 < dst_len) {
        wchar_t c = src[i];
        dst[i] = (c >= 32 && c < 127) ? (char)c : ' ';
        i++;
    }
    dst[i] = '\0';
    while (i > 0 && dst[i - 1] == ' ') dst[--i] = '\0';
}

static void msc_event_cb(const msc_host_event_t *event, void *arg)
{
    (void)arg;
    usb_msg_t msg = {0};
    if (event->event == MSC_DEVICE_CONNECTED) {
        msg.id = USB_MSG_CONNECTED;
        msg.dev_addr = event->device.address;
        xQueueSend(s_queue, &msg, 0);
    } else if (event->event == MSC_DEVICE_DISCONNECTED) {
        msg.id = USB_MSG_DISCONNECTED;
        msg.dev_handle = event->device.handle;
        xQueueSend(s_queue, &msg, 0);
    }
}

static void unmount_usb_slot(int slot, bool mark_ejected)
{
    if (slot < 0 || slot >= STORAGE_MAX_USB_DEVS) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_mounted = s_usb[slot].mounted;
    msc_host_vfs_handle_t vfs = s_usb[slot].vfs_handle;
    msc_host_device_handle_t dev = s_usb[slot].msc_dev;
    s_usb[slot].mounted = false;
    s_usb[slot].ejected = mark_ejected;
    s_usb[slot].vfs_handle = NULL;
    if (!mark_ejected) s_usb[slot].msc_dev = NULL;
    xSemaphoreGive(s_lock);

    if (vfs) msc_host_vfs_unregister(vfs);
    if (dev && !mark_ejected) msc_host_uninstall_device(dev);

    if (was_mounted) {
        ESP_LOGI(TAG, "USB%d %s", slot, mark_ejected ? "safely ejected" : "unmounted");
        if (s_mount_cb) s_mount_cb(false);
    }
}

static void remount_usb_slot(int slot)
{
    if (slot < 0 || slot >= STORAGE_MAX_USB_DEVS) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_usb[slot].mounted || !s_usb[slot].msc_dev) {
        xSemaphoreGive(s_lock);
        return;
    }
    msc_host_device_handle_t dev = s_usb[slot].msc_dev;
    xSemaphoreGive(s_lock);

    BYTE expected_pdrv = 0;
    if (ff_diskio_get_drive(&expected_pdrv) != ESP_OK) {
        ESP_LOGE(TAG, "No free FatFs drive slots to remount /usb%d", slot);
        return;
    }

    char mnt_path[16];
    snprintf(mnt_path, sizeof(mnt_path), "%s%d", USB_MOUNT_POINT, slot);

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 12,
        .allocation_unit_size = 0,
    };

    msc_host_vfs_handle_t vfs = NULL;
    esp_err_t err = msc_host_vfs_register(dev, mnt_path, &mount_cfg, &vfs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to remount %s (err=0x%x %s)", mnt_path, (unsigned)err, esp_err_to_name(err));
        return;
    }

    ensure_media_dir(expected_pdrv);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    usb_slot_t *u = &s_usb[slot];
    u->mounted = true;
    u->ejected = false;
    u->pdrv = expected_pdrv;
    u->vfs_handle = vfs;
    refresh_pdrv_stats(u->pdrv, u->sector_size ? u->sector_size : 512,
                       u->fs_type, sizeof(u->fs_type),
                       u->label, sizeof(u->label),
                       &u->total_bytes, &u->free_bytes);
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Remounted %s (%u:)", mnt_path, (unsigned)expected_pdrv);
    if (s_mount_cb) s_mount_cb(true);
}

static void mount_new_device(uint8_t dev_addr)
{
    int slot = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
        if (!s_usb[i].mounted && s_usb[i].msc_dev == NULL) {
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);

    if (slot < 0) {
        ESP_LOGW(TAG, "All %d USB slots full; ignoring addr=%u", STORAGE_MAX_USB_DEVS, dev_addr);
        return;
    }

    ESP_LOGI(TAG, "USB MSC device connected (addr=%u -> /usb%d), initializing...", dev_addr, slot);

    msc_host_device_handle_t dev = NULL;
    esp_err_t err = msc_host_install_device(dev_addr, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "msc_host_install_device failed: %s", esp_err_to_name(err));
        return;
    }

    msc_host_device_info_t dev_info = {0};
    msc_host_get_device_info(dev, &dev_info);

    BYTE expected_pdrv = 0;
    if (ff_diskio_get_drive(&expected_pdrv) != ESP_OK) {
        ESP_LOGE(TAG, "No free FatFs drive slots");
        msc_host_uninstall_device(dev);
        return;
    }

    char mnt_path[16];
    snprintf(mnt_path, sizeof(mnt_path), "%s%d", USB_MOUNT_POINT, slot);

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 12,
        .allocation_unit_size = 0,
    };

    msc_host_vfs_handle_t vfs = NULL;
    err = msc_host_vfs_register(dev, mnt_path, &mount_cfg, &vfs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount %s (err=0x%x %s)", mnt_path, (unsigned)err, esp_err_to_name(err));
        msc_host_uninstall_device(dev);
        return;
    }

    ensure_media_dir(expected_pdrv);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    usb_slot_t *u = &s_usb[slot];
    memset(u, 0, sizeof(*u));
    u->mounted = true;
    u->usb_addr = dev_addr;
    u->pdrv = expected_pdrv;
    u->msc_dev = dev;
    u->vfs_handle = vfs;
    u->sector_size = dev_info.sector_size ? dev_info.sector_size : 512;
    u->total_bytes = (uint64_t)dev_info.sector_count * (uint64_t)u->sector_size;
    wstring_to_ascii(dev_info.iManufacturer, u->vendor, sizeof(u->vendor));
    wstring_to_ascii(dev_info.iProduct, u->product, sizeof(u->product));
    refresh_pdrv_stats(u->pdrv, u->sector_size, u->fs_type, sizeof(u->fs_type),
                       u->label, sizeof(u->label), &u->total_bytes, &u->free_bytes);
    usb_slot_t snap = *u;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Mounted %s (%u:) %s [%s] Label='%s' %.2f GB free / %.2f GB total",
             mnt_path, (unsigned)snap.pdrv, snap.product[0] ? snap.product : "USB",
             snap.fs_type, snap.label,
             (double)snap.free_bytes / (1024.0 * 1024.0 * 1024.0),
             (double)snap.total_bytes / (1024.0 * 1024.0 * 1024.0));

    if (s_mount_cb) s_mount_cb(true);
}

static void usb_host_daemon_task(void *arg)
{
    (void)arg;
    while (1) {
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void usb_storage_task(void *arg)
{
    (void)arg;
    usb_msg_t msg;
    while (1) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) == pdTRUE) {
            if (msg.id == USB_MSG_CONNECTED) {
                mount_new_device(msg.dev_addr);
            } else if (msg.id == USB_MSG_DISCONNECTED) {
                for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
                    if (s_usb[i].msc_dev == msg.dev_handle) {
                        unmount_usb_slot(i, false);
                        break;
                    }
                }
            } else if (msg.id == USB_MSG_EJECT_SLOT) {
                unmount_usb_slot(msg.slot, true);
            } else if (msg.id == USB_MSG_REMOUNT_SLOT) {
                remount_usb_slot(msg.slot);
            }
        }
    }
}

esp_err_t usb_storage_init(void)
{
#if CONFIG_COPYPARTY_USB_VBUS_GPIO >= 0
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << CONFIG_COPYPARTY_USB_VBUS_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_conf);
    gpio_set_level(CONFIG_COPYPARTY_USB_VBUS_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
#endif

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(12, sizeof(usb_msg_t));
    ESP_RETURN_ON_FALSE(s_lock && s_queue, ESP_ERR_NO_MEM, TAG, "alloc failed");

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");
    xTaskCreate(usb_host_daemon_task, "usb_host_lib", 4096, NULL, 5, NULL);

    const msc_host_driver_config_t msc_cfg = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .callback = msc_event_cb,
    };
    ESP_RETURN_ON_ERROR(msc_host_install(&msc_cfg), TAG, "msc_host_install failed");
    xTaskCreate(usb_storage_task, "usb_store", 6144, NULL, 4, NULL);

    ESP_LOGI(TAG, "USB Host MSC ready (up to %d hub drives, exFAT + FAT32)", STORAGE_MAX_USB_DEVS);
    return ESP_OK;
}

esp_err_t sd_storage_init(void)
{
#if !CONFIG_COPYPARTY_SD_ENABLE
    return ESP_OK;
#else
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

#if CONFIG_COPYPARTY_SD_LDO_CHAN >= 0
    sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = CONFIG_COPYPARTY_SD_LDO_CHAN };
    if (sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_sd_ldo) == ESP_OK) {
        host.pwr_ctrl_handle = s_sd_ldo;
    }
#endif

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = CONFIG_COPYPARTY_SD_CLK_GPIO;
    slot.cmd = CONFIG_COPYPARTY_SD_CMD_GPIO;
    slot.d0  = CONFIG_COPYPARTY_SD_D0_GPIO;
    slot.d1  = CONFIG_COPYPARTY_SD_D1_GPIO;
    slot.d2  = CONFIG_COPYPARTY_SD_D2_GPIO;
    slot.d3  = CONFIG_COPYPARTY_SD_D3_GPIO;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 16,
        .allocation_unit_size = 16 * 1024,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mount_cfg, &s_sd_card);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No MicroSD card mounted (%s)", esp_err_to_name(err));
        if (s_sd_ldo) {
            sd_pwr_ctrl_del_on_chip_ldo(s_sd_ldo);
            s_sd_ldo = NULL;
        }
        return ESP_OK;
    }

    s_sd_pdrv = ff_diskio_get_pdrv_card(s_sd_card);
    ensure_media_dir(s_sd_pdrv);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_sd_info, 0, sizeof(s_sd_info));
    s_sd_info.mounted = true;
    s_sd_ejected = false;
    strlcpy(s_sd_info.name, s_sd_card->cid.name, sizeof(s_sd_info.name));
    refresh_pdrv_stats(s_sd_pdrv, 512, s_sd_info.fs_type, sizeof(s_sd_info.fs_type),
                       s_sd_info.label, sizeof(s_sd_info.label),
                       &s_sd_info.total_bytes, &s_sd_info.free_bytes);
    sd_storage_info_t snap = s_sd_info;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Mounted MicroSD at /sd (%u:) [%s] Label='%s' %.2f GB free / %.2f GB total",
             (unsigned)s_sd_pdrv, snap.fs_type, snap.label,
             (double)snap.free_bytes / (1024.0 * 1024.0 * 1024.0),
             (double)snap.total_bytes / (1024.0 * 1024.0 * 1024.0));

    if (s_mount_cb) s_mount_cb(true);
    return ESP_OK;
#endif
}

bool usb_storage_is_mounted(void)
{
    bool m = false;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_sd_info.mounted) m = true;
        for (int i = 0; i < STORAGE_MAX_USB_DEVS && !m; i++) {
            if (s_usb[i].mounted) m = true;
        }
        xSemaphoreGive(s_lock);
    }
    return m;
}

void usb_storage_get_info(usb_storage_info_t *out, bool refresh_space)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
            if (s_usb[i].mounted || s_usb[i].ejected) {
                if (refresh_space && s_usb[i].mounted) {
                    refresh_pdrv_stats(s_usb[i].pdrv, s_usb[i].sector_size,
                                       s_usb[i].fs_type, sizeof(s_usb[i].fs_type),
                                       s_usb[i].label, sizeof(s_usb[i].label),
                                       &s_usb[i].total_bytes, &s_usb[i].free_bytes);
                }
                out->mounted = s_usb[i].mounted;
                out->ejected = s_usb[i].ejected;
                strlcpy(out->fs_type, s_usb[i].fs_type, sizeof(out->fs_type));
                strlcpy(out->label, s_usb[i].label, sizeof(out->label));
                strlcpy(out->vendor, s_usb[i].vendor, sizeof(out->vendor));
                strlcpy(out->product, s_usb[i].product, sizeof(out->product));
                out->sector_size = s_usb[i].sector_size;
                out->total_bytes = s_usb[i].total_bytes;
                out->free_bytes = s_usb[i].free_bytes;
                break;
            }
        }
        xSemaphoreGive(s_lock);
    }
}

esp_err_t usb_storage_eject(void)
{
    return storage_eject_volume("usb0");
}

bool sd_storage_is_mounted(void)
{
    bool m = false;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        m = s_sd_info.mounted;
        xSemaphoreGive(s_lock);
    }
    return m;
}

void sd_storage_get_info(sd_storage_info_t *out, bool refresh_space)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (refresh_space && s_sd_info.mounted) {
            refresh_pdrv_stats(s_sd_pdrv, 512, s_sd_info.fs_type, sizeof(s_sd_info.fs_type),
                               s_sd_info.label, sizeof(s_sd_info.label),
                               &s_sd_info.total_bytes, &s_sd_info.free_bytes);
        }
        *out = s_sd_info;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t sd_storage_eject(void)
{
    if (!s_sd_card) return ESP_OK;
    esp_err_t err = esp_vfs_fat_sdcard_unmount("/sdcard", s_sd_card);
    s_sd_card = NULL;
    if (s_sd_ldo) {
        sd_pwr_ctrl_del_on_chip_ldo(s_sd_ldo);
        s_sd_ldo = NULL;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_sd_info.mounted = false;
    s_sd_ejected = true;
    xSemaphoreGive(s_lock);
    if (s_mount_cb) s_mount_cb(false);
    return err;
}

esp_err_t sd_storage_remount(void)
{
    if (sd_storage_is_mounted()) return ESP_OK;
    sd_storage_init();
    return sd_storage_is_mounted() ? ESP_OK : ESP_ERR_NOT_FOUND;
}

int storage_get_volumes(storage_vol_info_t *out, int max_vols, bool refresh_space)
{
    if (!out || max_vols <= 0) return 0;
    int cnt = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_sd_info.mounted && cnt < max_vols) {
        if (refresh_space) {
            refresh_pdrv_stats(s_sd_pdrv, 512, s_sd_info.fs_type, sizeof(s_sd_info.fs_type),
                               s_sd_info.label, sizeof(s_sd_info.label),
                               &s_sd_info.total_bytes, &s_sd_info.free_bytes);
        }
        storage_vol_info_t *v = &out[cnt++];
        memset(v, 0, sizeof(*v));
        v->mounted = true;
        v->is_sd = true;
        v->pdrv = s_sd_pdrv;
        strlcpy(v->mount_name, "sd", sizeof(v->mount_name));
        strlcpy(v->fs_type, s_sd_info.fs_type, sizeof(v->fs_type));
        strlcpy(v->label, s_sd_info.label, sizeof(v->label));
        strlcpy(v->product, s_sd_info.name, sizeof(v->product));
        v->sector_size = 512;
        v->total_bytes = s_sd_info.total_bytes;
        v->free_bytes = s_sd_info.free_bytes;
    }
    for (int i = 0; i < STORAGE_MAX_USB_DEVS && cnt < max_vols; i++) {
        if (!s_usb[i].mounted) continue;
        if (refresh_space) {
            refresh_pdrv_stats(s_usb[i].pdrv, s_usb[i].sector_size,
                               s_usb[i].fs_type, sizeof(s_usb[i].fs_type),
                               s_usb[i].label, sizeof(s_usb[i].label),
                               &s_usb[i].total_bytes, &s_usb[i].free_bytes);
        }
        storage_vol_info_t *v = &out[cnt++];
        memset(v, 0, sizeof(*v));
        v->mounted = true;
        v->is_sd = false;
        v->usb_addr = s_usb[i].usb_addr;
        v->pdrv = s_usb[i].pdrv;
        snprintf(v->mount_name, sizeof(v->mount_name), "usb%d", i);
        strlcpy(v->fs_type, s_usb[i].fs_type, sizeof(v->fs_type));
        strlcpy(v->label, s_usb[i].label, sizeof(v->label));
        strlcpy(v->product, s_usb[i].product, sizeof(v->product));
        v->sector_size = s_usb[i].sector_size;
        v->total_bytes = s_usb[i].total_bytes;
        v->free_bytes = s_usb[i].free_bytes;
    }
    xSemaphoreGive(s_lock);
    return cnt;
}

int storage_get_all_volumes(storage_vol_info_t *out, int max_vols, bool refresh_space)
{
    if (!out || max_vols <= 0) return 0;
    int cnt = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (cnt < max_vols) {
        if (refresh_space && s_sd_info.mounted) {
            refresh_pdrv_stats(s_sd_pdrv, 512, s_sd_info.fs_type, sizeof(s_sd_info.fs_type),
                               s_sd_info.label, sizeof(s_sd_info.label),
                               &s_sd_info.total_bytes, &s_sd_info.free_bytes);
        }
        storage_vol_info_t *v = &out[cnt++];
        memset(v, 0, sizeof(*v));
        v->mounted = s_sd_info.mounted;
        v->is_sd = true;
        v->ejected = s_sd_ejected;
        v->pdrv = s_sd_pdrv;
        strlcpy(v->mount_name, "sd", sizeof(v->mount_name));
        strlcpy(v->fs_type, s_sd_info.fs_type, sizeof(v->fs_type));
        strlcpy(v->label, s_sd_info.label, sizeof(v->label));
        strlcpy(v->product, s_sd_info.name[0] ? s_sd_info.name : "MicroSD Slot", sizeof(v->product));
        v->sector_size = 512;
        v->total_bytes = s_sd_info.total_bytes;
        v->free_bytes = s_sd_info.free_bytes;
    }
    for (int i = 0; i < STORAGE_MAX_USB_DEVS && cnt < max_vols; i++) {
        if (!s_usb[i].mounted && !s_usb[i].ejected) continue;
        if (refresh_space && s_usb[i].mounted) {
            refresh_pdrv_stats(s_usb[i].pdrv, s_usb[i].sector_size,
                               s_usb[i].fs_type, sizeof(s_usb[i].fs_type),
                               s_usb[i].label, sizeof(s_usb[i].label),
                               &s_usb[i].total_bytes, &s_usb[i].free_bytes);
        }
        storage_vol_info_t *v = &out[cnt++];
        memset(v, 0, sizeof(*v));
        v->mounted = s_usb[i].mounted;
        v->is_sd = false;
        v->ejected = s_usb[i].ejected;
        v->usb_addr = s_usb[i].usb_addr;
        v->pdrv = s_usb[i].pdrv;
        snprintf(v->mount_name, sizeof(v->mount_name), "usb%d", i);
        strlcpy(v->fs_type, s_usb[i].fs_type, sizeof(v->fs_type));
        strlcpy(v->label, s_usb[i].label, sizeof(v->label));
        strlcpy(v->product, s_usb[i].product, sizeof(v->product));
        v->sector_size = s_usb[i].sector_size;
        v->total_bytes = s_usb[i].total_bytes;
        v->free_bytes = s_usb[i].free_bytes;
    }
    xSemaphoreGive(s_lock);
    return cnt;
}

esp_err_t storage_eject_volume(const char *mount_name)
{
    if (!mount_name) return ESP_ERR_INVALID_ARG;
    if (strcasecmp(mount_name, "sd") == 0) return sd_storage_eject();
    if (strncasecmp(mount_name, "usb", 3) == 0 && mount_name[3] >= '0' && mount_name[3] <= '3') {
        if (!s_queue) return ESP_ERR_INVALID_STATE;
        usb_msg_t msg = { .id = USB_MSG_EJECT_SLOT, .slot = mount_name[3] - '0' };
        return (xQueueSend(s_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t storage_remount_volume(const char *mount_name)
{
    if (!mount_name) return ESP_ERR_INVALID_ARG;
    if (strcasecmp(mount_name, "sd") == 0) return sd_storage_remount();
    if (strncasecmp(mount_name, "usb", 3) == 0 && mount_name[3] >= '0' && mount_name[3] <= '3') {
        int slot = mount_name[3] - '0';
        if (!s_queue) return ESP_ERR_INVALID_STATE;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool can_remount = (!s_usb[slot].mounted && s_usb[slot].msc_dev != NULL);
        bool already = s_usb[slot].mounted;
        xSemaphoreGive(s_lock);
        if (already) return ESP_OK;
        if (!can_remount) return ESP_ERR_NOT_FOUND;
        usb_msg_t msg = { .id = USB_MSG_REMOUNT_SLOT, .slot = slot };
        return (xQueueSend(s_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    return ESP_ERR_NOT_FOUND;
}

bool storage_has_both_mounted(void)
{
    storage_vol_info_t vols[6];
    return storage_get_volumes(vols, 6, false) > 1;
}

char storage_get_primary_drive_char(void)
{
    int p = storage_get_config_pdrv();
    return (p >= 0) ? (char)('0' + p) : '0';
}

static bool has_valid_config_dir(uint8_t pdrv)
{
    char path[32];
    snprintf(path, sizeof(path), "%u:/config", (unsigned)pdrv);
    FILINFO *fno = malloc(sizeof(FILINFO));
    if (!fno) return false;
    bool ok = (f_stat(path, fno) == FR_OK) && ((fno->fattrib & AM_DIR) != 0);
    free(fno);
    return ok;
}

int storage_get_config_pdrv(void)
{
    if (!s_lock) return -1;
    int chosen = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_sd_info.mounted) {
        chosen = (int)s_sd_pdrv;
    } else {
        for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
            if (s_usb[i].mounted && has_valid_config_dir(s_usb[i].pdrv)) {
                chosen = (int)s_usb[i].pdrv;
                break;
            }
        }
        if (chosen < 0) {
            for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
                if (s_usb[i].mounted) {
                    chosen = (int)s_usb[i].pdrv;
                    break;
                }
            }
        }
    }
    xSemaphoreGive(s_lock);

    if (chosen >= 0) {
        char cfg_dir[32];
        snprintf(cfg_dir, sizeof(cfg_dir), "%d:/config", chosen);
        f_mkdir(cfg_dir);
    }
    return chosen;
}

bool storage_get_config_vol_name(char *out, size_t out_len)
{
    int pdrv = storage_get_config_pdrv();
    if (pdrv < 0 || !out || out_len < 4) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_sd_info.mounted && s_sd_pdrv == (uint8_t)pdrv) {
        strlcpy(out, "sd", out_len);
        xSemaphoreGive(s_lock);
        return true;
    }
    for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
        if (s_usb[i].mounted && s_usb[i].pdrv == (uint8_t)pdrv) {
            snprintf(out, out_len, "usb%d", i);
            xSemaphoreGive(s_lock);
            return true;
        }
    }
    xSemaphoreGive(s_lock);
    return false;
}

bool storage_config_path(const char *filename, char *out_buf, size_t out_len)
{
    int pdrv = storage_get_config_pdrv();
    if (pdrv < 0 || !filename || !out_buf) return false;
    snprintf(out_buf, out_len, "%d:/config/%s", pdrv, filename);
    return true;
}

bool storage_config_cache_path(const char *filename, char *out_buf, size_t out_len)
{
    int pdrv = storage_get_config_pdrv();
    if (pdrv < 0 || !filename || !out_buf) return false;
    storage_ensure_drive_cache((uint8_t)pdrv);
    snprintf(out_buf, out_len, "%d:/cache/%s", pdrv, filename);
    return true;
}

void usb_storage_register_mount_cb(usb_storage_mount_cb_t cb)
{
    s_mount_cb = cb;
}

esp_err_t storage_resolve_path(const char *rel_path, char *out_ff, size_t out_len, uint8_t *out_pdrv)
{
    if (!rel_path || !out_ff || out_len < 4) return ESP_ERR_INVALID_ARG;

    const char *p = rel_path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (*p == '\0') break;
        const char *seg = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t slen = (size_t)(p - seg);
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') return ESP_ERR_INVALID_ARG;
        if (slen == 25 && strncasecmp(seg, "System Volume Information", 25) == 0) return ESP_ERR_INVALID_ARG;
    }

    while (*rel_path == '/' || *rel_path == '\\') rel_path++;

    int target_pdrv = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (rel_path[0] == '@') {
        const char *sl = strpbrk(rel_path + 1, "/\\");
        size_t llen = sl ? (size_t)(sl - (rel_path + 1)) : strlen(rel_path + 1);
        char lbl[32] = {0};
        if (llen > 0 && llen < sizeof(lbl)) {
            memcpy(lbl, rel_path + 1, llen);
            if (s_sd_info.mounted && strcasecmp(s_sd_info.label, lbl) == 0) {
                target_pdrv = s_sd_pdrv;
            } else {
                for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
                    if (s_usb[i].mounted && strcasecmp(s_usb[i].label, lbl) == 0) {
                        target_pdrv = s_usb[i].pdrv;
                        break;
                    }
                }
            }
            if (target_pdrv >= 0) rel_path = sl ? sl + 1 : "";
        }
    } else if (s_sd_info.mounted &&
               (strcmp(rel_path, "sd") == 0 || strncmp(rel_path, "sd/", 3) == 0 || strncmp(rel_path, "sd\\", 3) == 0)) {
        target_pdrv = s_sd_pdrv;
        rel_path += (rel_path[2] == '\0') ? 2 : 3;
    } else if (strncmp(rel_path, "usb", 3) == 0 && rel_path[3] >= '0' && rel_path[3] <= '3' &&
               (rel_path[4] == '\0' || rel_path[4] == '/' || rel_path[4] == '\\')) {
        int slot = rel_path[3] - '0';
        if (s_usb[slot].mounted) {
            target_pdrv = s_usb[slot].pdrv;
            rel_path += (rel_path[4] == '\0') ? 4 : 5;
        }
    } else if (strcmp(rel_path, "usb") == 0 || strncmp(rel_path, "usb/", 4) == 0) {
        if (s_usb[0].mounted) {
            target_pdrv = s_usb[0].pdrv;
            rel_path += (rel_path[3] == '\0') ? 3 : 4;
        }
    }

    if (target_pdrv < 0) {
        for (int i = 0; i < STORAGE_MAX_USB_DEVS; i++) {
            if (s_usb[i].mounted) { target_pdrv = s_usb[i].pdrv; break; }
        }
        if (target_pdrv < 0 && s_sd_info.mounted) target_pdrv = s_sd_pdrv;
    }
    xSemaphoreGive(s_lock);

    if (target_pdrv < 0) return ESP_ERR_NOT_FOUND;
    if (out_pdrv) *out_pdrv = (uint8_t)target_pdrv;

    int n = snprintf(out_ff, out_len, "%d:/%s", target_pdrv, rel_path);
    if (n < 0 || (size_t)n >= out_len) return ESP_ERR_INVALID_SIZE;
    for (int i = 0; i < n; i++) if (out_ff[i] == '\\') out_ff[i] = '/';
    while (n > 3 && out_ff[n - 1] == '/') out_ff[--n] = '\0';
    return ESP_OK;
}

esp_err_t usb_storage_to_ff_path(const char *rel_path, char *out_buf, size_t out_len)
{
    return storage_resolve_path(rel_path, out_buf, out_len, NULL);
}

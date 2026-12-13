#include "usb_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_store";

typedef enum {
    USB_MSG_CONNECTED,
    USB_MSG_DISCONNECTED,
    USB_MSG_EJECT,
} usb_msg_id_t;

typedef struct {
    usb_msg_id_t id;
    uint8_t dev_addr;
    msc_host_device_handle_t dev_handle;
} usb_msg_t;

typedef struct {
    bool in_use;
    uint8_t usb_addr;
    msc_host_device_handle_t msc_dev;
    msc_host_vfs_handle_t vfs_handle;
    uint8_t pdrv;
    usb_storage_info_t info;
} usb_slot_t;

static QueueHandle_t s_queue = NULL;
static SemaphoreHandle_t s_lock = NULL;

static usb_slot_t s_usb[USB_MAX_DRIVES] = {0};

static sdmmc_card_t *s_sd_card = NULL;
static sd_pwr_ctrl_handle_t s_sd_ldo = NULL;
static sd_storage_info_t s_sd_info = {0};
static uint8_t s_sd_pdrv = 0;

static usb_storage_mount_cb_t s_mount_cb = NULL;

static void ensure_mandatory_dirs(uint8_t pdrv)
{
    static const char *const dirs[] = {
        "media", "media/movies", "media/tv",
        "config", "cache", "cache/images",
    };
    char path[48];
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), "%u:/%s", (unsigned)pdrv, dirs[i]);
        FRESULT fr = f_mkdir(path);
        if (fr != FR_OK && fr != FR_EXIST) {
            ESP_LOGW(TAG, "f_mkdir(%s) failed: %d", path, fr);
        }
    }
}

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

static void refresh_usb_slot_stats_locked(int slot)
{
    if (slot < 0 || slot >= USB_MAX_DRIVES || !s_usb[slot].info.mounted) return;
    FATFS *fs = NULL;
    DWORD free_clust = 0;
    char drv[8];
    snprintf(drv, sizeof(drv), "%u:", (unsigned)s_usb[slot].pdrv);
    if (f_getfree(drv, &free_clust, &fs) == FR_OK && fs != NULL) {
        uint64_t sect_size = s_usb[slot].info.sector_size ? s_usb[slot].info.sector_size : 512;
        s_usb[slot].info.total_bytes = (uint64_t)(fs->n_fatent - 2) * (uint64_t)fs->csize * sect_size;
        s_usb[slot].info.free_bytes  = (uint64_t)free_clust * (uint64_t)fs->csize * sect_size;
        strlcpy(s_usb[slot].info.fs_type, fs_type_to_str(fs->fs_type), sizeof(s_usb[slot].info.fs_type));
    }
#if FF_USE_LABEL
    char label[32] = {0};
    DWORD vsn = 0;
    if (f_getlabel(drv, label, &vsn) == FR_OK) {
        strlcpy(s_usb[slot].info.label, label, sizeof(s_usb[slot].info.label));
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

static void unmount_slot(int slot, bool mark_ejected)
{
    if (slot < 0 || slot >= USB_MAX_DRIVES) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_mounted = s_usb[slot].info.mounted;
    msc_host_vfs_handle_t vfs = s_usb[slot].vfs_handle;
    msc_host_device_handle_t dev = s_usb[slot].msc_dev;
    s_usb[slot].info.mounted = false;
    s_usb[slot].info.ejected = mark_ejected;
    s_usb[slot].vfs_handle = NULL;
    if (!mark_ejected) {
        s_usb[slot].msc_dev = NULL;
        s_usb[slot].in_use = false;
    }
    xSemaphoreGive(s_lock);

    if (vfs) msc_host_vfs_unregister(vfs);
    if (dev && !mark_ejected) msc_host_uninstall_device(dev);

    if (was_mounted) {
        ESP_LOGI(TAG, "USB drive /usb%d %s", slot, mark_ejected ? "safely ejected" : "unmounted");
    }
}

static void mount_new_device(uint8_t dev_addr)
{
    int slot = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < USB_MAX_DRIVES; i++) {
        if (!s_usb[i].in_use) { slot = i; break; }
    }
    xSemaphoreGive(s_lock);

    if (slot < 0) {
        ESP_LOGW(TAG, "All %d USB drive slots in use; ignoring addr=%u", USB_MAX_DRIVES, dev_addr);
        return;
    }

    ESP_LOGI(TAG, "USB MSC device connected (addr=%u -> slot %d), initializing...", dev_addr, slot);

    msc_host_device_handle_t dev = NULL;
    esp_err_t err = msc_host_install_device(dev_addr, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "msc_host_install_device failed: %s", esp_err_to_name(err));
        return;
    }

    msc_host_device_info_t dev_info = {0};
    if (msc_host_get_device_info(dev, &dev_info) == ESP_OK) {
        ESP_LOGI(TAG, "USB MSC[/usb%d]: VID=0x%04x PID=0x%04x sectors=%" PRIu32 " sector_size=%" PRIu32 " (%.2f GB)",
                 slot, dev_info.idVendor, dev_info.idProduct,
                 dev_info.sector_count, dev_info.sector_size,
                 ((double)dev_info.sector_count * (double)dev_info.sector_size) / (1024.0 * 1024.0 * 1024.0));
    }

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 16,
        .allocation_unit_size = 0,
    };

    BYTE expected_pdrv = 0;
    ff_diskio_get_drive(&expected_pdrv);

    char mnt[16];
    snprintf(mnt, sizeof(mnt), "/usb%d", slot);

    msc_host_vfs_handle_t vfs = NULL;
    err = msc_host_vfs_register(dev, mnt, &mount_cfg, &vfs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount %s (err=0x%x %s). Ensure MBR/GPT exFAT or FAT32.",
                 mnt, (unsigned)err, esp_err_to_name(err));
        msc_host_uninstall_device(dev);
        return;
    }

    ensure_mandatory_dirs(expected_pdrv);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_usb[slot], 0, sizeof(usb_slot_t));
    s_usb[slot].in_use = true;
    s_usb[slot].usb_addr = dev_addr;
    s_usb[slot].msc_dev = dev;
    s_usb[slot].vfs_handle = vfs;
    s_usb[slot].pdrv = expected_pdrv;
    s_usb[slot].info.mounted = true;
    s_usb[slot].info.sector_size = dev_info.sector_size ? dev_info.sector_size : 512;
    s_usb[slot].info.total_bytes = (uint64_t)dev_info.sector_count * (uint64_t)s_usb[slot].info.sector_size;
    wstring_to_ascii(dev_info.iManufacturer, s_usb[slot].info.vendor, sizeof(s_usb[slot].info.vendor));
    wstring_to_ascii(dev_info.iProduct, s_usb[slot].info.product, sizeof(s_usb[slot].info.product));
    refresh_usb_slot_stats_locked(slot);
    usb_storage_info_t snap = s_usb[slot].info;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Mounted %s (%u:): %s %s [%s] Label='%s' %.2f GB free / %.2f GB total",
             mnt, (unsigned)expected_pdrv,
             snap.vendor[0] ? snap.vendor : "USB",
             snap.product[0] ? snap.product : "Storage",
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
            switch (msg.id) {
            case USB_MSG_CONNECTED:
                mount_new_device(msg.dev_addr);
                break;
            case USB_MSG_DISCONNECTED: {
                int target = -1;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                for (int i = 0; i < USB_MAX_DRIVES; i++) {
                    if (s_usb[i].in_use && s_usb[i].msc_dev == msg.dev_handle) {
                        target = i;
                        break;
                    }
                }
                xSemaphoreGive(s_lock);
                if (target >= 0) unmount_slot(target, false);
                if (s_mount_cb) s_mount_cb(usb_storage_is_mounted());
                break;
            }
            case USB_MSG_EJECT:
                for (int i = 0; i < USB_MAX_DRIVES; i++) {
                    if (s_usb[i].in_use) unmount_slot(i, true);
                }
                if (s_mount_cb) s_mount_cb(usb_storage_is_mounted());
                break;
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
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    gpio_set_level(CONFIG_COPYPARTY_USB_VBUS_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
#endif

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(16, sizeof(usb_msg_t));
    ESP_RETURN_ON_FALSE(s_lock && s_queue, ESP_ERR_NO_MEM, TAG, "alloc failed");

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");
    ESP_RETURN_ON_FALSE(xTaskCreate(usb_host_daemon_task, "usb_host_lib", 4096, NULL, 5, NULL) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "usb_host_lib task failed");

    const msc_host_driver_config_t msc_cfg = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .callback = msc_event_cb,
    };
    ESP_RETURN_ON_ERROR(msc_host_install(&msc_cfg), TAG, "msc_host_install failed");
    ESP_RETURN_ON_FALSE(xTaskCreate(usb_storage_task, "usb_store", 6144, NULL, 4, NULL) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "usb_store task failed");

    ESP_LOGI(TAG, "USB Host MSC ready (up to %d drives, hubs supported, exFAT/FAT32)", USB_MAX_DRIVES);
    return ESP_OK;
}

int usb_storage_get_primary_slot(void)
{
    int p = -1;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < USB_MAX_DRIVES; i++) {
            if (s_usb[i].info.mounted) { p = i; break; }
        }
        xSemaphoreGive(s_lock);
    }
    return p;
}

int usb_storage_get_mounted_count(void)
{
    int cnt = 0;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < USB_MAX_DRIVES; i++) {
            if (s_usb[i].info.mounted) cnt++;
        }
        xSemaphoreGive(s_lock);
    }
    return cnt;
}

bool usb_storage_get_slot_info(int slot, usb_storage_info_t *out, bool refresh_space)
{
    if (!out || slot < 0 || slot >= USB_MAX_DRIVES) return false;
    memset(out, 0, sizeof(*out));
    bool mounted = false;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (refresh_space && s_usb[slot].info.mounted) refresh_usb_slot_stats_locked(slot);
        *out = s_usb[slot].info;
        mounted = s_usb[slot].info.mounted;
        xSemaphoreGive(s_lock);
    }
    return mounted;
}

bool usb_storage_is_mounted(void)
{
    return (usb_storage_get_primary_slot() >= 0) || sd_storage_is_mounted();
}

void usb_storage_get_info(usb_storage_info_t *out, bool refresh_space)
{
    if (!out) return;
    int p = usb_storage_get_primary_slot();
    if (p >= 0) {
        usb_storage_get_slot_info(p, out, refresh_space);
    } else {
        memset(out, 0, sizeof(*out));
    }
}

esp_err_t usb_storage_eject(void)
{
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    usb_msg_t msg = {.id = USB_MSG_EJECT};
    return (xQueueSend(s_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void usb_storage_register_mount_cb(usb_storage_mount_cb_t cb)
{
    s_mount_cb = cb;
}

esp_err_t usb_storage_to_ff_path(const char *rel_path, char *out_buf, size_t out_len)
{
    if (!rel_path || !out_buf || out_len < 4) return ESP_ERR_INVALID_ARG;

    const char *p = rel_path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (*p == '\0') break;
        const char *seg_start = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t seg_len = (size_t)(p - seg_start);
        if (seg_len == 2 && seg_start[0] == '.' && seg_start[1] == '.') return ESP_ERR_INVALID_ARG;
        if (seg_len == 25 && strncasecmp(seg_start, "System Volume Information", 25) == 0) return ESP_ERR_INVALID_ARG;
    }

    while (*rel_path == '/' || *rel_path == '\\') rel_path++;

    uint8_t pdrv = (uint8_t)(storage_get_primary_drive_char() - '0');

    if (s_sd_info.mounted &&
        (strcmp(rel_path, "sd") == 0 || strncmp(rel_path, "sd/", 3) == 0 || strncmp(rel_path, "sd\\", 3) == 0)) {
        pdrv = s_sd_pdrv;
        rel_path += (rel_path[2] == '\0') ? 2 : 3;
    } else if (strncmp(rel_path, "usb", 3) == 0 && rel_path[3] >= '1' && rel_path[3] <= '0' + USB_MAX_DRIVES &&
               (rel_path[4] == '\0' || rel_path[4] == '/' || rel_path[4] == '\\')) {
        int s = rel_path[3] - '1';
        if (s_usb[s].info.mounted) {
            pdrv = s_usb[s].pdrv;
            rel_path += (rel_path[4] == '\0') ? 4 : 5;
        }
    } else if (strcmp(rel_path, "usb") == 0 || strncmp(rel_path, "usb/", 4) == 0 || strncmp(rel_path, "usb\\", 4) == 0) {
        int ps = usb_storage_get_primary_slot();
        if (ps >= 0) {
            pdrv = s_usb[ps].pdrv;
            rel_path += (rel_path[3] == '\0') ? 3 : 4;
        }
    }

    int n = snprintf(out_buf, out_len, "%u:/%s", (unsigned)pdrv, rel_path);
    if (n < 0 || (size_t)n >= out_len) return ESP_ERR_INVALID_SIZE;

    for (int i = 0; i < n; i++) {
        if (out_buf[i] == '\\') out_buf[i] = '/';
    }
    while (n > 3 && out_buf[n - 1] == '/') out_buf[--n] = '\0';
    return ESP_OK;
}

static void refresh_sd_stats_locked(void)
{
    if (!s_sd_info.mounted) return;
    FATFS *fs = NULL;
    DWORD free_clust = 0;
    char drv[8];
    snprintf(drv, sizeof(drv), "%u:", (unsigned)s_sd_pdrv);
    if (f_getfree(drv, &free_clust, &fs) == FR_OK && fs != NULL) {
        uint64_t sect_size = 512;
        s_sd_info.total_bytes = (uint64_t)(fs->n_fatent - 2) * (uint64_t)fs->csize * sect_size;
        s_sd_info.free_bytes  = (uint64_t)free_clust * (uint64_t)fs->csize * sect_size;
        strlcpy(s_sd_info.fs_type, fs_type_to_str(fs->fs_type), sizeof(s_sd_info.fs_type));
    }
#if FF_USE_LABEL
    char label[32] = {0};
    DWORD vsn = 0;
    if (f_getlabel(drv, label, &vsn) == FR_OK) {
        strlcpy(s_sd_info.label, label, sizeof(s_sd_info.label));
    }
#endif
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
        if (s_sd_ldo) { sd_pwr_ctrl_del_on_chip_ldo(s_sd_ldo); s_sd_ldo = NULL; }
        return ESP_OK;
    }

    s_sd_pdrv = ff_diskio_get_pdrv_card(s_sd_card);
    ensure_mandatory_dirs(s_sd_pdrv);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_sd_info, 0, sizeof(s_sd_info));
    s_sd_info.mounted = true;
    strlcpy(s_sd_info.name, s_sd_card->cid.name, sizeof(s_sd_info.name));
    refresh_sd_stats_locked();
    sd_storage_info_t snap = s_sd_info;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Mounted MicroSD at /sdcard (%u:) [%s] Label='%s' %.2f GB free / %.2f GB total",
             (unsigned)s_sd_pdrv, snap.fs_type, snap.label,
             (double)snap.free_bytes / (1024.0 * 1024.0 * 1024.0),
             (double)snap.total_bytes / (1024.0 * 1024.0 * 1024.0));

    if (s_mount_cb) s_mount_cb(true);
    return ESP_OK;
#endif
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
        if (refresh_space && s_sd_info.mounted) refresh_sd_stats_locked();
        *out = s_sd_info;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t sd_storage_eject(void)
{
    if (!s_sd_card) return ESP_OK;
    esp_err_t err = esp_vfs_fat_sdcard_unmount("/sdcard", s_sd_card);
    s_sd_card = NULL;
    if (s_sd_ldo) { sd_pwr_ctrl_del_on_chip_ldo(s_sd_ldo); s_sd_ldo = NULL; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_sd_info.mounted = false;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "MicroSD card safely ejected");
    return err;
}

bool storage_has_both_mounted(void)
{
    return (usb_storage_get_primary_slot() >= 0) && sd_storage_is_mounted();
}

char storage_get_primary_drive_char(void)
{
    int p = usb_storage_get_primary_slot();
    if (p >= 0) return (char)('0' + s_usb[p].pdrv);
    if (sd_storage_is_mounted()) return (char)('0' + s_sd_pdrv);
    return '0';
}

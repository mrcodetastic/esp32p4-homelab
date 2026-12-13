#include "usb_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "ff.h"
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

static QueueHandle_t s_queue = NULL;
static SemaphoreHandle_t s_lock = NULL;

static msc_host_device_handle_t s_msc_dev = NULL;
static msc_host_vfs_handle_t s_vfs_handle = NULL;
static usb_storage_info_t s_info = {0};
static usb_storage_mount_cb_t s_mount_cb = NULL;

static void ensure_mandatory_dirs(void)
{
    static const char *const dirs[] = {
        "0:/media",
        "0:/media/movies",
        "0:/media/tv",
        "0:/config",
        "0:/cache",
        "0:/cache/images",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        FRESULT fr = f_mkdir(dirs[i]);
        if (fr != FR_OK && fr != FR_EXIST) {
            ESP_LOGW(TAG, "f_mkdir(%s) failed: %d", dirs[i], fr);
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

static void refresh_fs_stats_locked(void)
{
    if (!s_info.mounted) {
        return;
    }

    FATFS *fs = NULL;
    DWORD free_clust = 0;
    FRESULT res = f_getfree("0:", &free_clust, &fs);
    if (res == FR_OK && fs != NULL) {
        uint64_t sect_size = s_info.sector_size ? s_info.sector_size : 512;
        uint64_t total_sect = (uint64_t)(fs->n_fatent - 2) * (uint64_t)fs->csize;
        uint64_t free_sect  = (uint64_t)free_clust * (uint64_t)fs->csize;
        s_info.total_bytes = total_sect * sect_size;
        s_info.free_bytes  = free_sect * sect_size;
        strlcpy(s_info.fs_type, fs_type_to_str(fs->fs_type), sizeof(s_info.fs_type));
    }

#if FF_USE_LABEL
    char label[32] = {0};
    DWORD vsn = 0;
    if (f_getlabel("0:", label, &vsn) == FR_OK) {
        strlcpy(s_info.label, label, sizeof(s_info.label));
    }
#endif
}

static void wstring_to_ascii(const wchar_t *src, char *dst, size_t dst_len)
{
    size_t i = 0;
    if (!src || dst_len == 0) {
        return;
    }
    while (src[i] != 0 && i + 1 < dst_len) {
        wchar_t c = src[i];
        dst[i] = (c >= 32 && c < 127) ? (char)c : ' ';
        i++;
    }
    dst[i] = '\0';
    // Trim trailing spaces
    while (i > 0 && dst[i - 1] == ' ') {
        dst[--i] = '\0';
    }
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

static void unmount_current_device(bool mark_ejected)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_mounted = s_info.mounted;
    s_info.mounted = false;
    s_info.ejected = mark_ejected;
    xSemaphoreGive(s_lock);

    if (s_vfs_handle) {
        esp_err_t err = msc_host_vfs_unregister(s_vfs_handle);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "msc_host_vfs_unregister: %s", esp_err_to_name(err));
        }
        s_vfs_handle = NULL;
    }

    if (s_msc_dev && !mark_ejected) {
        esp_err_t err = msc_host_uninstall_device(s_msc_dev);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "msc_host_uninstall_device: %s", esp_err_to_name(err));
        }
        s_msc_dev = NULL;
    }

    if (was_mounted) {
        ESP_LOGI(TAG, "USB drive %s", mark_ejected ? "safely ejected" : "unmounted");
        if (s_mount_cb) {
            s_mount_cb(false);
        }
    }
}

static void mount_new_device(uint8_t dev_addr)
{
    if (s_msc_dev != NULL) {
        ESP_LOGW(TAG, "A USB drive is already attached; ignoring addr=%u", dev_addr);
        return;
    }

    ESP_LOGI(TAG, "USB MSC device connected (addr=%u), initializing...", dev_addr);

    msc_host_device_handle_t dev = NULL;
    esp_err_t err = msc_host_install_device(dev_addr, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "msc_host_install_device failed: %s", esp_err_to_name(err));
        return;
    }

    msc_host_device_info_t dev_info = {0};
    err = msc_host_get_device_info(dev, &dev_info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "msc_host_get_device_info failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "USB MSC info: VID=0x%04x PID=0x%04x sectors=%" PRIu32 " sector_size=%" PRIu32 " (%.2f GB)",
                 dev_info.idVendor, dev_info.idProduct,
                 dev_info.sector_count, dev_info.sector_size,
                 ((double)dev_info.sector_count * (double)dev_info.sector_size) / (1024.0 * 1024.0 * 1024.0));
    }

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 16,
        .allocation_unit_size = 0,
    };

    msc_host_vfs_handle_t vfs = NULL;
    err = msc_host_vfs_register(dev, USB_MOUNT_POINT, &mount_cfg, &vfs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount USB drive at %s (err=0x%x %s). Ensure it has an MBR or GPT partition formatted as exFAT or FAT32.",
                 USB_MOUNT_POINT, (unsigned)err, esp_err_to_name(err));
        msc_host_uninstall_device(dev);
        return;
    }

    s_msc_dev = dev;
    s_vfs_handle = vfs;

    ensure_mandatory_dirs();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_info, 0, sizeof(s_info));
    s_info.mounted = true;
    s_info.ejected = false;
    s_info.sector_size = dev_info.sector_size ? dev_info.sector_size : 512;
    s_info.total_bytes = (uint64_t)dev_info.sector_count * (uint64_t)s_info.sector_size;
    wstring_to_ascii(dev_info.iManufacturer, s_info.vendor, sizeof(s_info.vendor));
    wstring_to_ascii(dev_info.iProduct, s_info.product, sizeof(s_info.product));
    refresh_fs_stats_locked();
    usb_storage_info_t snap = s_info;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Mounted USB HDD at %s: %s %s [%s] Label='%s' %.2f GB free / %.2f GB total",
             USB_MOUNT_POINT,
             snap.vendor[0] ? snap.vendor : "USB",
             snap.product[0] ? snap.product : "Storage",
             snap.fs_type,
             snap.label,
             (double)snap.free_bytes / (1024.0 * 1024.0 * 1024.0),
             (double)snap.total_bytes / (1024.0 * 1024.0 * 1024.0));

    if (s_mount_cb) {
        s_mount_cb(true);
    }
}

static void usb_host_daemon_task(void *arg)
{
    (void)arg;
    while (1) {
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "usb_host_lib_handle_events: %s", esp_err_to_name(err));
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
            case USB_MSG_DISCONNECTED:
                unmount_current_device(false);
                break;
            case USB_MSG_EJECT:
                unmount_current_device(true);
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
    ESP_LOGI(TAG, "Enabled USB VBUS on GPIO %d", CONFIG_COPYPARTY_USB_VBUS_GPIO);
    vTaskDelay(pdMS_TO_TICKS(100));
#endif

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(8, sizeof(usb_msg_t));
    ESP_RETURN_ON_FALSE(s_lock && s_queue, ESP_ERR_NO_MEM, TAG, "alloc failed");

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");

    BaseType_t ok = xTaskCreate(usb_host_daemon_task, "usb_host_lib", 4096, NULL, 5, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "usb_host_lib task failed");

    const msc_host_driver_config_t msc_cfg = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .callback = msc_event_cb,
    };
    ESP_RETURN_ON_ERROR(msc_host_install(&msc_cfg), TAG, "msc_host_install failed");

    ok = xTaskCreate(usb_storage_task, "usb_store", 6144, NULL, 4, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "usb_store task failed");

    ESP_LOGI(TAG, "USB Host MSC ready (exFAT + FAT32 supported). Plug in a USB HDD.");
    return ESP_OK;
}

bool usb_storage_is_mounted(void)
{
    bool mounted = false;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        mounted = s_info.mounted;
        xSemaphoreGive(s_lock);
    }
    return mounted;
}

void usb_storage_get_info(usb_storage_info_t *out, bool refresh_space)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (refresh_space && s_info.mounted) {
            refresh_fs_stats_locked();
        }
        *out = s_info;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t usb_storage_eject(void)
{
    if (!s_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    usb_msg_t msg = {.id = USB_MSG_EJECT};
    return (xQueueSend(s_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void usb_storage_register_mount_cb(usb_storage_mount_cb_t cb)
{
    s_mount_cb = cb;
}

esp_err_t usb_storage_to_ff_path(const char *rel_path, char *out_buf, size_t out_len)
{
    if (!rel_path || !out_buf || out_len < 4) {
        return ESP_ERR_INVALID_ARG;
    }

    // Reject path traversal attempts and hidden Windows system folder
    const char *p = rel_path;
    while (*p) {
        while (*p == '/' || *p == '\\') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *seg_start = p;
        while (*p && *p != '/' && *p != '\\') {
            p++;
        }
        size_t seg_len = (size_t)(p - seg_start);
        if (seg_len == 2 && seg_start[0] == '.' && seg_start[1] == '.') {
            return ESP_ERR_INVALID_ARG;
        }
        if (seg_len == 25 && strncasecmp(seg_start, "System Volume Information", 25) == 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    // Skip leading slashes
    while (*rel_path == '/' || *rel_path == '\\') {
        rel_path++;
    }

    int n = snprintf(out_buf, out_len, "0:/%s", rel_path);
    if (n < 0 || (size_t)n >= out_len) {
        return ESP_ERR_INVALID_SIZE;
    }

    // Normalize backslashes and strip trailing slash (except "0:/")
    for (int i = 0; i < n; i++) {
        if (out_buf[i] == '\\') {
            out_buf[i] = '/';
        }
    }
    while (n > 3 && out_buf[n - 1] == '/') {
        out_buf[--n] = '\0';
    }

    return ESP_OK;
}

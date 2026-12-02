/* App storage: FAT with wear levelling on the "storage" partition, mounted at /storage. */
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "os_internal.h"

#define BASE "/storage"

static const char *TAG = "os.storage";
static wl_handle_t s_wl = WL_INVALID_HANDLE;

esp_err_t storage_init(void)
{
    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,
        .max_files = 8,
        .allocation_unit_size = 4096,
    };
    const esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(BASE, "storage", &cfg, &s_wl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s", esp_err_to_name(err));
        return err;
    }
    mkdir(BASE "/apps", 0775);
    mkdir(BASE "/data", 0775);
    uint64_t total, free;
    storage_usage(&total, &free);
    ESP_LOGI(TAG, "mounted at " BASE ": %llu KB free of %llu KB", free / 1024, total / 1024);
    return ESP_OK;
}

void storage_usage(uint64_t *total, uint64_t *free)
{
    *total = *free = 0;
    if (s_wl != WL_INVALID_HANDLE) {
        esp_vfs_fat_info(BASE, total, free);
    }
}

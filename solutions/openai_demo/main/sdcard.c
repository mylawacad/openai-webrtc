/* microSD card storage - see sdcard.h
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "sdcard.h"

#define TAG "SDCARD"

// Freenove ESP32-S3-WROOM: microSD on the back of the board, 1-bit SDMMC.
// Clear of the audio (4/5/6/7/15/16), display (13/14) and button (18) pins.
#define SDCARD_PIN_CLK 39
#define SDCARD_PIN_CMD 38
#define SDCARD_PIN_D0  40

static sdmmc_card_t *s_card = NULL;

int sdcard_init(void)
{
    if (s_card != NULL) {
        return 0;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_1BIT;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = SDCARD_PIN_CLK;
    slot.cmd = SDCARD_PIN_CMD;
    slot.d0 = SDCARD_PIN_D0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        // Never reformat: the card is the user's, and a mount failure is far
        // more likely to be a missing card than a corrupt filesystem
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount(SDCARD_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        // Optional hardware - carry on without it
        s_card = NULL;
        ESP_LOGW(TAG, "No SD card mounted (%s); images will be held in RAM instead",
                 esp_err_to_name(err));
        return -1;
    }

    ESP_LOGI(TAG, "SD card mounted at %s, %lluMB",
             SDCARD_MOUNT_POINT, ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) >> 20);
    return 0;
}

bool sdcard_is_mounted(void)
{
    return s_card != NULL;
}

int sdcard_write_file(const char *path, const uint8_t *data, size_t len)
{
    if (s_card == NULL || path == NULL || data == NULL) {
        return -1;
    }

    FILE *file = fopen(path, "wb");
    if (file == NULL) {
        // Most likely cause is an 8.3 violation (see SDCARD_MOUNT_POINT), which
        // fails here with no other symptom
        ESP_LOGE(TAG, "Cannot open %s for writing - check it is a valid 8.3 name", path);
        return -1;
    }

    size_t written = fwrite(data, 1, len, file);
    // fclose can still fail on a full or yanked card, so the write is not
    // confirmed until it returns
    bool closed_ok = (fclose(file) == 0);

    if (written != len || !closed_ok) {
        ESP_LOGE(TAG, "Short write to %s (%zu/%zu bytes)", path, written, len);
        remove(path);
        return -1;
    }
    ESP_LOGI(TAG, "Wrote %zu bytes to %s", len, path);
    return 0;
}

int sdcard_read_file(const char *path, uint8_t *data, size_t cap, size_t *len)
{
    if (s_card == NULL || path == NULL || data == NULL || len == NULL) {
        return -1;
    }
    *len = 0;

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return -1;  // absent is normal, not worth logging
    }

    size_t got = fread(data, 1, cap, file);
    // Anything still pending means the file is bigger than the caller allows,
    // and a half-read file is worse than none
    bool truncated = (fgetc(file) != EOF);
    fclose(file);

    if (truncated) {
        ESP_LOGE(TAG, "%s is larger than the %zu byte buffer", path, cap);
        return -1;
    }
    *len = got;
    return 0;
}

/* microSD card storage
 *
 * The Freenove ESP32-S3-WROOM board carries a microSD slot on the back, wired
 * to GPIO38-40 as a 1-bit SDMMC bus. None of those pins clash with the audio,
 * display or button wiring.
 *
 * Used as a staging area for images on their way to the printer, so a
 * multi-hundred-kilobyte JPEG never has to be held in RAM.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SDCARD_MOUNT_POINT "/sdcard"

// CONFIG_FATFS_LFN_NONE is set, so paths must be 8.3: at most eight characters
// of name and THREE of extension. "printers.json" cannot be created;
// "printers.jsn" can. fopen() simply fails, with no hint as to why.

/**
 * @brief  Mount the SD card
 *
 * @note   Optional hardware: a missing or unreadable card is logged and left
 *         alone, it is not an error worth failing the boot over. Never formats
 *         the card.
 *
 * @return
 *      - 0       Mounted
 *      - Others  No usable card
 */
int sdcard_init(void);

/**
 * @brief  Whether a card is mounted and writable
 */
bool sdcard_is_mounted(void);

/**
 * @brief  Write a whole file, replacing anything already at that path
 *
 * @param[in]  path  Absolute path under SDCARD_MOUNT_POINT
 * @param[in]  data  Bytes to write
 * @param[in]  len   Number of bytes
 *
 * @return
 *      - 0       Written and flushed
 *      - Others  Not written
 */
int sdcard_write_file(const char *path, const uint8_t *data, size_t len);

/**
 * @brief  Read a whole file
 *
 * @param[in]   path  Absolute path under SDCARD_MOUNT_POINT
 * @param[out]  data  Destination buffer
 * @param[in]   cap   Capacity of data
 * @param[out]  len   Number of bytes read
 *
 * @return
 *      - 0       Read, and it fitted
 *      - Others  Missing, unreadable, or larger than cap
 */
int sdcard_read_file(const char *path, uint8_t *data, size_t cap, size_t *len);

#ifdef __cplusplus
}
#endif

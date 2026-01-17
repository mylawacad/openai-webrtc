/* OLED Display Driver using ESP-IDF built-in esp_lcd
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

/**
 * @brief Initialize OLED display using built-in ESP-IDF esp_lcd driver
 * 
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_init(void);

/**
 * @brief Display text on OLED
 * 
 * @param text Text string to display
 * @param x X coordinate
 * @param y Y coordinate
 * 
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_text(const char *text, int x, int y);

/**
 * @brief Display bitmap image from base64 encoded string
 * 
 * @param base64_str Base64 encoded bitmap data (128x64 bits = 1024 bytes)
 * 
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_image_base64(const char *base64_str);

/**
 * @brief Display raw bitmap image
 * 
 * @param bitmap Raw bitmap data (128x64 bits = 1024 bytes, 1 bit per pixel)
 * @param size Size of bitmap data in bytes (should be 1024)
 * 
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_image(const uint8_t *bitmap, size_t size);

/**
 * @brief Clear OLED display
 * 
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_clear(void);

/**
 * @brief Check if OLED is initialized
 * 
 * @return true if initialized, false otherwise
 */
bool oled_is_initialized(void);

#ifdef __cplusplus
}
#endif

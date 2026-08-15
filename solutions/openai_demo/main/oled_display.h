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
 * @brief Set the status text on the reserved bottom line
 *
 * @note Survives oled_display_text() and image updates. Keep it to one or two
 *       short words, e.g. "Ready", "Listening", "Thinking", "Talking".
 *
 * @param status Short status string
 *
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_status(const char *status);

/**
 * @brief  Hold a message on the status line until it is released
 *
 * @note   For something a person has been asked to read off the screen. An
 *         ordinary status update ("Talking", "Ready") is still recorded
 *         underneath but is not painted, so releasing shows whatever is current
 *         by then.
 *
 *         Releases an image if one holds the panel - there is no point pinning
 *         something nobody can see.
 *
 *         Cheap and non-blocking, like oled_display_status().
 */
int oled_display_pin(const char *text);

/**
 * @brief  Release a pinned message
 */
int oled_display_unpin(void);

/**
 * @brief Mark a background tool as running (right zone of the status line)
 *
 * @note Independent of oled_display_status(), which owns the conversation state
 *       on the left. Keep names to 7 characters or fewer - e.g. "Draw", "Print",
 *       "TV". Longer names are silently truncated to fit the zone.
 *       With several running, the line shows "Draw+2".
 *
 * @param name Short tool name
 *
 * @return
 *      - >=0 activity id, pass to oled_activity_end()
 *      - -1 on failure or when no slot is free
 */
int oled_activity_begin(const char *name);

/**
 * @brief Mark a background tool as finished
 *
 * @param id Activity id from oled_activity_begin()
 */
void oled_activity_end(int id);

/**
 * @brief Release a displayed image and hand the screen back to LVGL
 *
 * @note While an image is shown, status updates are held back (repainting would
 *       erase the image). Call this to restore the normal text + status view;
 *       the most recent held status is applied.
 *
 * @return
 *      - 0 on success
 *      - -1 on failure
 */
int oled_display_release_image(void);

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

/* OLED Display - Based on ESP-IDF i2c_oled example
 * SPDX-License-Identifier: CC0-1.0
 */

#include "oled_display.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_sh1107.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_err.h"
#include <string.h>
#include <stdlib.h>
#include "mbedtls/base64.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"

static const char *TAG = "OLED";

#define I2C_BUS_PORT           0
#define LCD_PIXEL_CLOCK_HZ     (400 * 1000)
#define PIN_NUM_SDA            13
#define PIN_NUM_SCL            14
#define PIN_NUM_RST            -1
#define I2C_HW_ADDR            0x3C
#define LCD_H_RES              128
#define LCD_V_RES              64
#define LCD_CMD_BITS           8
#define LCD_PARAM_BITS         8

// SH1107 buffer - vertical-byte format (each byte = 8 vertical pixels, LSB=top)
static uint8_t oled_buffer[LCD_H_RES * LCD_V_RES / 8];
static esp_lcd_panel_handle_t panel_handle = NULL;
static lv_display_t *lvgl_disp = NULL;
static bool oled_initialized = false;

int oled_display_init(void)
{
    if (oled_initialized) {
        ESP_LOGW(TAG, "OLED already initialized");
        return 0;
    }
    
    ESP_LOGI(TAG, "Initialize I2C bus");
    i2c_master_bus_handle_t i2c_bus = NULL;
    i2c_master_bus_config_t bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .i2c_port = I2C_BUS_PORT,
        .sda_io_num = PIN_NUM_SDA,
        .scl_io_num = PIN_NUM_SCL,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &i2c_bus));
    
    ESP_LOGI(TAG, "Install panel IO");
    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t io_config = {
        .dev_addr = I2C_HW_ADDR,
        .scl_speed_hz = LCD_PIXEL_CLOCK_HZ,
        .control_phase_bytes = 1,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        .dc_bit_offset = 0,
        .flags = {
            .disable_control_phase = 1,
        }
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus, &io_config, &io_handle));
    
    ESP_LOGI(TAG, "Install SH1107 panel driver");
    esp_lcd_panel_dev_config_t panel_config = {
        .bits_per_pixel = 1,
        .reset_gpio_num = PIN_NUM_RST,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_sh1107(io_handle, &panel_config, &panel_handle));
    
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    
    // Andrew - Configure for 1.3" 128x64 SSD1106 display
    // The esp_lcd_sh1107 driver defaults are for 128x128 displays
    // Override settings for our 64-row display variant
    // TODO#: use https://components.espressif.com/components/tny-robotics/sh1106-esp-idf/versions/1.0.0/readme
    // TODo#: or use https://github.com/espressif/esp-idf/blob/master/components/esp_lcd/include/esp_lcd_panel_ssd1306.h
    ESP_LOGI(TAG, "Configuring for 64-row display (multiplex=0x3f, offset=0x00)");
    esp_lcd_panel_io_tx_param(io_handle, 0x00, (uint8_t[]){0xa8}, 1); // Multiplex ratio command
    esp_lcd_panel_io_tx_param(io_handle, 0x00, (uint8_t[]){0x3f}, 1); // 0x3f = 63+1 = 64 rows (default 0x7f=128)
    esp_lcd_panel_io_tx_param(io_handle, 0x00, (uint8_t[]){0xd3}, 1); // Display offset command  
    esp_lcd_panel_io_tx_param(io_handle, 0x00, (uint8_t[]){0x00}, 1); // No offset (default 0x60=96 pixels)
    
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
    
    // Draw test pattern - fill with alternating pattern to verify display works
    memset(oled_buffer, 0, sizeof(oled_buffer));
    
    // Simple test: Draw border + checkerboard pattern
    for (int y = 0; y < LCD_V_RES; y++) {
        for (int x = 0; x < LCD_H_RES; x++) {
            bool pixel_on = false;
            
            // Border
            if (y == 0 || y == LCD_V_RES-1 || x == 0 || x == LCD_H_RES-1) {
                pixel_on = true;
            }
            // Checkerboard
            else if (((x / 8) + (y / 8)) % 2 == 0) {
                pixel_on = true;
            }
            
            // Write to SSD1306 buffer using EXACT formula from ESP-IDF example
            if (pixel_on) {
                uint8_t *buf = oled_buffer + LCD_H_RES * (y >> 3) + x;
                (*buf) |= (1 << (y % 8));
            }
        }
    }
    
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, LCD_H_RES, LCD_V_RES, oled_buffer));
    
    // Initialize LVGL
    ESP_LOGI(TAG, "Initialize LVGL");
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));
    
    // Create LVGL display for monochrome OLED
    // Monochrome displays require full buffer (128*64 pixels for 1-bit = 1024 bytes)
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = LCD_H_RES * LCD_V_RES,  // Full buffer required for monochrome
        .double_buffer = false,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = true,
        .rotation = {
            .swap_xy = false,
            .mirror_x = true,   // Flip horizontally
            .mirror_y = true,   // Flip vertically
        },
        .flags = {
            .buff_dma = false,
        }
    };
    lvgl_disp = lvgl_port_add_disp(&disp_cfg);
    
    // Clear display and show initial message
    lvgl_port_lock(0);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_clean(screen);
    
    // Set screen background to black
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    
    // Create a test label to verify display is working
    lv_obj_t *label = lv_label_create(screen);
    lv_label_set_text(label, "OLED Ready");
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    lv_obj_set_width(label, LCD_H_RES);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(label, 0, 0);  // Top-left, same as oled_display_text()
    
    // Force immediate refresh
    lv_refr_now(lvgl_disp);
    
    lvgl_port_unlock();
    
    // Give LVGL time to render
    vTaskDelay(pdMS_TO_TICKS(100));
    
    oled_initialized = true;
    ESP_LOGI(TAG, "OLED initialized with LVGL support");
    return 0;
}


int oled_display_text(const char *text, int x, int y)
{
    if (!oled_initialized || !lvgl_disp) {
        ESP_LOGW(TAG, "OLED not initialized");
        return -1;
    }
    
    if (!text) {
        ESP_LOGE(TAG, "Text is NULL");
        return -1;
    }
    
    ESP_LOGI(TAG, "Displaying text at (%d,%d): %s", x, y, text);
    
    // Lock LVGL for thread safety
    lvgl_port_lock(0);
    
    // Clear previous content
    lv_obj_t *screen = lv_screen_active();
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    
    // Create label with text
    lv_obj_t *label = lv_label_create(screen);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    
    // Use default small font (unixsum 8px built-in for monochrome)
    // Montserrat 14 is the smallest standard font available
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    
    // Enable text wrapping to fit display width
    lv_obj_set_width(label, LCD_H_RES - x);  // Set width from x position to edge
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    
    // Position the label
    lv_obj_set_pos(label, x, y);
    
    // Force immediate refresh
    lv_refr_now(lvgl_disp);
    
    // Unlock LVGL
    lvgl_port_unlock();
    
    ESP_LOGI(TAG, "Text displayed successfully");
    return 0;
}

int oled_display_image_base64(const char *base64_str)
{
    if (!oled_initialized || !panel_handle) {
        ESP_LOGW(TAG, "OLED not initialized");
        return -1;
    }
    
    if (!base64_str) {
        ESP_LOGE(TAG, "Base64 string is NULL");
        return -1;
    }
    
    size_t input_len = strlen(base64_str);
    ESP_LOGI(TAG, "DrawImage: Received base64 length=%d", input_len);
    ESP_LOGI(TAG, "First 60 chars: %.60s", base64_str);
    
    // CRITICAL: Detect PNG/JPEG - AI keeps sending these!
    if (strncmp(base64_str, "iVBOR", 5) == 0) {
        ESP_LOGE(TAG, "❌ AI SENT PNG FILE! Need RAW BITMAP BYTES!");
        ESP_LOGE(TAG, "Tool description FAILED - AI must generate pixel array programmatically");
        return -1;
    }
    if (base64_str[0] == '/' && base64_str[1] == '9') {
        ESP_LOGE(TAG, "❌ AI SENT JPEG FILE! Need RAW BITMAP BYTES!");
        return -1;
    }
    
    // Decode base64
    uint8_t *bitmap = malloc(LCD_H_RES * LCD_V_RES / 8);
    if (!bitmap) {
        ESP_LOGE(TAG, "Failed to allocate bitmap");
        return -1;
    }
    
    size_t output_len = 0;
    int ret = mbedtls_base64_decode(bitmap, LCD_H_RES * LCD_V_RES / 8, 
                                     &output_len, (const unsigned char *)base64_str, input_len);
    
    if (ret != 0 || output_len != (LCD_H_RES * LCD_V_RES / 8)) {
        ESP_LOGE(TAG, "Base64 decode FAILED: ret=%d, got %d bytes, expected %d", 
                 ret, output_len, LCD_H_RES * LCD_V_RES / 8);
        free(bitmap);
        return -1;
    }
    
    ESP_LOGI(TAG, "✓ Decoded successfully: %d bytes", output_len);
    
    // Display the bitmap
    memcpy(oled_buffer, bitmap, LCD_H_RES * LCD_V_RES / 8);
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, LCD_H_RES, LCD_V_RES, oled_buffer));
    
    free(bitmap);
    ESP_LOGI(TAG, "✓ Image displayed");
    return 0;
}

int oled_display_image(const uint8_t *bitmap, size_t size)
{
    if (!oled_initialized || !panel_handle) {
        ESP_LOGE(TAG, "OLED not initialized - call oled_display_init() first");
        return -2;
    }
    
    if (!bitmap) {
        ESP_LOGE(TAG, "Bitmap pointer is NULL");
        return -3;
    }
    
    if (size != (LCD_H_RES * LCD_V_RES / 8)) {
        ESP_LOGE(TAG, "Invalid bitmap size: got %zu bytes, expected %d bytes", 
                 size, LCD_H_RES * LCD_V_RES / 8);
        return -4;
    }
    
    // Copy bitmap to OLED buffer and display
    memcpy(oled_buffer, bitmap, LCD_H_RES * LCD_V_RES / 8);
    esp_err_t ret = esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, LCD_H_RES, LCD_V_RES, oled_buffer);
    
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Display draw failed with error: %d (0x%x)", ret, ret);
        return -5;
    }
    
    ESP_LOGI(TAG, "✓ Image displayed successfully");
    return 0;
}

int oled_display_clear(void)
{
    if (!oled_initialized || !panel_handle) {
        return -1;
    }
    
    memset(oled_buffer, 0, sizeof(oled_buffer));
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, LCD_H_RES, LCD_V_RES, oled_buffer));
    return 0;
}

bool oled_is_initialized(void)
{
    return oled_initialized;
}
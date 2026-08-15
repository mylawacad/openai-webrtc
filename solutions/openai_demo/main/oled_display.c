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

// Bottom line is reserved for the status indicator; content gets the rest.
// unscii_8 is a 1bpp pixel font, so it stays sharp on this 1-bit panel.
#define STATUS_FONT            (&lv_font_unscii_8)
#define STATUS_H               10
#define CONTENT_H              (LCD_V_RES - STATUS_H)

// SH1107 buffer - vertical-byte format (each byte = 8 vertical pixels, LSB=top)
static uint8_t oled_buffer[LCD_H_RES * LCD_V_RES / 8];
static esp_lcd_panel_handle_t panel_handle = NULL;
static lv_display_t *lvgl_disp = NULL;
static bool oled_initialized = false;
// Status line has two zones: conversation state (left) and background tool
// activity (right). They are independent - the voice loop is always in exactly
// one state, while zero or more tools run alongside it.
// unscii_8 is monospace, so the layout is fixed arithmetic - no measuring.
// 128px / 8px = 16 characters on the status line, split 9 + 7:
//   state    9 chars - fits "Listening", the longest runtime state
//   activity 7 chars - fits "Drawing", the longest tool name
// With no tool running the state gets all 16 characters, so long boot
// messages like "Console init" still fit.
#define STATUS_CHAR_W          8
#define ACTIVITY_CHARS         7
#define ACTIVITY_ZONE_W        (ACTIVITY_CHARS * STATUS_CHAR_W)

#define MAX_ACTIVITIES         4
// Names longer than the zone are truncated on the way in, so nothing can clip
#define ACTIVITY_NAME_MAX      (ACTIVITY_CHARS + 1)

// Persistent labels: content is replaced freely, status must survive every update
static lv_obj_t *content_label = NULL;
static lv_obj_t *state_label = NULL;
static lv_obj_t *activity_label = NULL;

// The status text lives in these variables, not in the labels, so it can be
// re-rendered after an image releases the screen
static char state_text[20];
// Held on the status line until explicitly released, over the top of whatever
// the conversation is doing. Empty when nothing is pinned.
static char pinned[20];
static struct {
    bool in_use;
    char name[ACTIVITY_NAME_MAX];
} activities[MAX_ACTIVITIES];

// Images are blitted straight to the panel, but LVGL is in full-refresh mode for
// monochrome, so any repaint would erase them. While an image is up, status
// changes are recorded but not drawn.
static bool image_showing = false;

// Paints both status zones; caller must hold the LVGL lock
static void render_status_locked(void);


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
    
    // Content label - upper area, replaced by oled_display_text()
    content_label = lv_label_create(screen);
    lv_label_set_text(content_label, "");
    lv_obj_set_style_text_color(content_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(content_label, &lv_font_montserrat_14, 0);
    lv_obj_set_width(content_label, LCD_H_RES);
    lv_label_set_long_mode(content_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(content_label, 0, 0);

    // Status line, left zone - conversation state
    snprintf(state_text, sizeof(state_text), "Booting");
    state_label = lv_label_create(screen);
    lv_label_set_text(state_label, state_text);
    lv_obj_set_style_text_color(state_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(state_label, STATUS_FONT, 0);
    lv_obj_set_style_bg_color(state_label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(state_label, LV_OPA_COVER, 0);
    lv_obj_set_size(state_label, LCD_H_RES, STATUS_H);
    lv_label_set_long_mode(state_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(state_label, 0, CONTENT_H);

    // Status line, right zone - active background tools
    activity_label = lv_label_create(screen);
    lv_label_set_text(activity_label, "");
    lv_obj_set_style_text_color(activity_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(activity_label, STATUS_FONT, 0);
    lv_obj_set_style_bg_color(activity_label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(activity_label, LV_OPA_COVER, 0);
    lv_obj_set_style_text_align(activity_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(activity_label, LV_LABEL_LONG_CLIP);
    // Fixed zone; render_status_locked() only shows or hides it
    lv_obj_set_size(activity_label, ACTIVITY_ZONE_W, STATUS_H);
    lv_obj_set_pos(activity_label, LCD_H_RES - ACTIVITY_ZONE_W, CONTENT_H);
    lv_obj_add_flag(activity_label, LV_OBJ_FLAG_HIDDEN);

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
    
    // Showing text takes the panel back from any image
    image_showing = false;

    // Lock LVGL for thread safety
    lvgl_port_lock(0);

    // Repaint the status from whatever changed while the image was up
    render_status_locked();

    // Update the persistent content label - the status line must not be destroyed,
    // so the screen is never cleaned here
    lv_label_set_text(content_label, text);
    lv_obj_set_width(content_label, LCD_H_RES - x);
    lv_obj_set_pos(content_label, x, y);

    // Force immediate refresh
    lv_refr_now(lvgl_disp);

    // Unlock LVGL
    lvgl_port_unlock();
    
    ESP_LOGI(TAG, "Text displayed successfully");
    return 0;
}

// Paint both zones from the stored state. Caller must hold the LVGL lock.
static void render_status_locked(void)
{
    int count = 0;
    const char *first = NULL;
    for (int i = 0; i < MAX_ACTIVITIES; i++) {
        if (activities[i].in_use) {
            if (first == NULL) {
                first = activities[i].name;
            }
            count++;
        }
    }

    // One tool gets named; several collapse to a single word so the zone is
    // always at most ACTIVITY_CHARS wide
    if (count == 1) {
        lv_label_set_text(activity_label, first);
    } else if (count > 1) {
        lv_label_set_text(activity_label, "Tools");
    }

    if (count) {
        lv_obj_remove_flag(activity_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(state_label, LCD_H_RES - ACTIVITY_ZONE_W);
    } else {
        // Hidden rather than empty: its opaque background would otherwise cover
        // the right end of a full-width state message
        lv_obj_add_flag(activity_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(state_label, LCD_H_RES);
    }

    // A pinned message outranks the conversation state. Only the grown-up
    // challenge uses this: its digits have to survive the model answering, and
    // "Talking" lands on the status line about a second later - which made the
    // number unreadable and the whole unlock unusable. state_text still tracks
    // the real state underneath, so unpinning shows whatever is current.
    lv_label_set_text(state_label, pinned[0] != '\0' ? pinned : state_text);
}

// Redraw unless an image owns the panel, in which case the change is kept in the
// state variables and painted when the image is released
static int refresh_status(void)
{
    if (image_showing) {
        return 0;
    }
    // Bounded lock and no forced redraw: callers must not block (e.g. the WiFi
    // event callback). The LVGL port task paints it shortly after.
    if (!lvgl_port_lock(50)) {
        ESP_LOGW(TAG, "Status update skipped, LVGL busy");
        return -1;
    }
    render_status_locked();
    lvgl_port_unlock();
    return 0;
}

int oled_display_status(const char *status)
{
    if (!oled_initialized || !state_label || !status) {
        return -1;
    }
    snprintf(state_text, sizeof(state_text), "%s", status);
    return refresh_status();
}

int oled_display_pin(const char *text)
{
    if (!oled_initialized || !state_label || !text) {
        return -1;
    }
    snprintf(pinned, sizeof(pinned), "%s", text);
    // Releases the panel if an image holds it: a pinned message is something
    // somebody has been asked to read, so it has to be on screen now
    oled_display_release_image();
    return refresh_status();
}

int oled_display_unpin(void)
{
    if (!oled_initialized || !state_label) {
        return -1;
    }
    pinned[0] = '\0';
    return refresh_status();
}

int oled_activity_begin(const char *name)
{
    if (!oled_initialized || !name) {
        return -1;
    }
    int id = -1;
    for (int i = 0; i < MAX_ACTIVITIES; i++) {
        if (!activities[i].in_use) {
            id = i;
            break;
        }
    }
    if (id < 0) {
        ESP_LOGW(TAG, "No free activity slot for '%s'", name);
        return -1;
    }
    activities[id].in_use = true;
    snprintf(activities[id].name, sizeof(activities[id].name), "%s", name);
    refresh_status();
    return id;
}

void oled_activity_end(int id)
{
    if (id < 0 || id >= MAX_ACTIVITIES) {
        return;
    }
    activities[id].in_use = false;
    refresh_status();
}

int oled_display_release_image(void)
{
    if (!oled_initialized || !state_label) {
        return -1;
    }
    if (!image_showing) {
        return 0;
    }
    image_showing = false;

    if (!lvgl_port_lock(50)) {
        return -1;
    }
    render_status_locked();
    // Hand the panel back to LVGL - repaint everything over the image
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(lvgl_disp);
    lvgl_port_unlock();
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
    image_showing = true;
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

    image_showing = true;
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
/* Board configuration for MAX98357A and SPH0645

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <stdio.h>
#include "esp_log.h"
#include "driver/gpio.h"
#include "settings.h"
#include "esp_codec_dev.h"
#include "oled_display.h"
#include "sdcard.h"

static const char *TAG = "Board_MAX98357A_SPH0645";

// GPIO pin definitions for MAX98357A and SPH0645
#define MAX98357A_GAIN_PIN      GPIO_NUM_21    // Optional gain control pin
#define MAX98357A_SD_PIN        GPIO_NUM_NC    // Shutdown pin (not connected)

// Declare external codec handle getters from media_sys.c
extern esp_codec_dev_handle_t get_record_handle(void);
extern esp_codec_dev_handle_t get_playback_handle(void);

void init_board(void)
{
    ESP_LOGI(TAG, "Initializing board for MAX98357A and SPH0645");
    
    // Configure MAX98357A gain pin if used
    if (MAX98357A_GAIN_PIN != GPIO_NUM_NC) {
        gpio_config_t io_conf = {
            .intr_type = GPIO_INTR_DISABLE,
            .mode = GPIO_MODE_OUTPUT,
            .pin_bit_mask = (1ULL << MAX98357A_GAIN_PIN),
            .pull_down_en = 0,
            .pull_up_en = 0,
        };
        gpio_config(&io_conf);
        
        // Set gain to default level (HIGH = 15dB, LOW = 9dB, Float = 12dB)
        gpio_set_level(MAX98357A_GAIN_PIN, 1);  // 15dB gain
        ESP_LOGI(TAG, "MAX98357A gain pin configured");
    }
    
    // Configure shutdown pin if used
    if (MAX98357A_SD_PIN != GPIO_NUM_NC) {
        gpio_config_t io_conf = {
            .intr_type = GPIO_INTR_DISABLE,
            .mode = GPIO_MODE_OUTPUT,
            .pin_bit_mask = (1ULL << MAX98357A_SD_PIN),
            .pull_down_en = 0,
            .pull_up_en = 0,
        };
        gpio_config(&io_conf);
        
        // Enable the amplifier (HIGH = enabled, LOW = shutdown)
        gpio_set_level(MAX98357A_SD_PIN, 1);
        ESP_LOGI(TAG, "MAX98357A shutdown pin configured");
    }
    
    ESP_LOGI(TAG, "Board initialization completed");
    ESP_LOGI(TAG, "MAX98357A: I2S amplifier ready");
    ESP_LOGI(TAG, "SPH0645: I2S MEMS microphone ready");
    
    // Initialize OLED display
    if (oled_display_init() == 0) {
        ESP_LOGI(TAG, "OLED SH110X display initialized");
        oled_display_status("Board OK");
    } else {
        ESP_LOGW(TAG, "OLED display initialization failed (continuing without display)");
    }

    // Optional: images awaiting printing are staged here instead of in RAM.
    // sdcard_init() logs and shrugs if there is no card.
    sdcard_init();
}

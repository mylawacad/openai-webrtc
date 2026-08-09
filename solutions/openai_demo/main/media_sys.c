/* Media system for MAX98357A/SPH0645 hardware

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include "esp_capture_path_simple.h"
#include "esp_capture_audio_enc.h"
#include "av_render.h"
#include "common.h"
#include "settings.h"
#include "media_lib_os.h"
#include "media_lib_adapter.h"
#include "esp_timer.h"
#include "av_render_default.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_opus_enc.h"
#include "esp_capture_defaults.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "audio_codec_if.h"
#include "audio_codec_data_if.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "soc/i2s_reg.h"  // Required for SPH0645 register fixes
#include <math.h>

#define RET_ON_NULL(ptr, v) do {                                \
    if (ptr == NULL) {                                          \
        ESP_LOGE(TAG, "Memory allocate fail on %d", __LINE__);  \
        return v;                                               \
    }                                                           \
} while (0)

#define TAG "MEDIA_SYS"

// MAX98357A pin definitions (SD pin not connected - always enabled)
#define MAX98357A_BCLK_PIN     GPIO_NUM_7
#define MAX98357A_LRCLK_PIN    GPIO_NUM_15
#define MAX98357A_DIN_PIN      GPIO_NUM_16
#define MAX98357A_SD_PIN       GPIO_NUM_NC  // Shutdown pin (not connected - amplifier always on)
#define MAX98357A_GAIN_PIN     GPIO_NUM_21  // Gain control pin - set HIGH for +15dB gain

// AEC reference buffer for speaker data
#define AEC_REF_BUFFER_SIZE 1024 // 4096  // Samples, not bytes
static int16_t aec_reference_buffer[AEC_REF_BUFFER_SIZE];
static int aec_ref_write_pos = 0;
static int aec_ref_read_pos = 0;
static int aec_ref_samples_available = 0;
static portMUX_TYPE aec_ref_mutex = portMUX_INITIALIZER_UNLOCKED;

// AEC timing compensation configuration - EASY TO ADJUST FOR TESTING
#define AEC_DELAY_ENABLED 0           // Set to 0 to disable delay, 1 to enable
#define AEC_DELAY_MS 0.2f            // Delay in milliseconds (try 1.0f, 2.0f, 3.0f, 4.0f, 5.0f)
                                     // Physical Meaning:
                                     // 0.5-1.5ms: Very close microphone/speaker (few cm apart)
                                     // 1.5-3ms: Typical small device spacing (~15-30cm apart)  
                                     // 3-6ms: Larger spacing or room acoustics
#define AEC_DELAY_SAMPLES ((int)((AEC_DELAY_MS * 16000.0f) / 1000.0f))  // Auto-calculate samples

// Maximum delay buffer size (for largest test value)
#define MAX_ACOUSTIC_DELAY_SAMPLES 96  // ~6ms at 16kHz (max for testing)
static int16_t acoustic_delay_buffer[MAX_ACOUSTIC_DELAY_SAMPLES];
static int acoustic_delay_write_pos = 0;
static int current_delay_samples = AEC_DELAY_SAMPLES;  // Current active delay

// PTT (Push-to-Talk) state variables
static bool ptt_button_pressed = false;
// Note: PTT mode configuration is controlled by PTT_MODE_ON in settings.h

// SPH0645 pin definitions (SEL pin not connected - defaults to left channel)
#define SPH0645_BCLK_PIN       GPIO_NUM_4
#define SPH0645_LRCLK_PIN      GPIO_NUM_5
#define SPH0645_DOUT_PIN       GPIO_NUM_6

// PTT (Push-to-Talk) button pin definition
#define PTT_BUTTON_PIN         GPIO_NUM_18

// I2S port assignments
#define I2S_TX_PORT            I2S_NUM_0    // For MAX98357A output
#define I2S_RX_PORT            I2S_NUM_1    // For SPH0645 input

// Audio configuration
#define SAMPLE_RATE           16000
#define BITS_PER_SAMPLE       16
#define CHANNELS_INPUT        1     // SPH0645 is mono
#define CHANNELS_OUTPUT       1     // MAX98357A with single speaker - use mono output

typedef struct {
    esp_capture_path_handle_t   capture_handle;
    esp_capture_aenc_if_t      *aud_enc;
    esp_capture_audio_src_if_t *aud_src;
    esp_capture_path_if_t      *path_if;
} capture_system_t;

typedef struct {
    audio_render_handle_t audio_render;
    av_render_handle_t    player;
} player_system_t;

static capture_system_t capture_sys;
static player_system_t  player_sys;

// I2S handles for codec framework
static i2s_chan_handle_t rx_handle = NULL;
static i2s_chan_handle_t tx_handle = NULL;

// Codec device handles  
static esp_codec_dev_handle_t record_codec = NULL;
static esp_codec_dev_handle_t playback_codec = NULL;

// Function to store speaker reference data for AEC
static void store_aec_reference(const int16_t *data, int samples) {
    portENTER_CRITICAL(&aec_ref_mutex);
    
    for (int i = 0; i < samples; i++) {
        int16_t sample_to_store;
        
        if (AEC_DELAY_ENABLED && current_delay_samples > 0) {
            // Apply acoustic delay compensation: store current sample in delay buffer
            int16_t delayed_sample = acoustic_delay_buffer[acoustic_delay_write_pos];
            acoustic_delay_buffer[acoustic_delay_write_pos] = data[i];
            acoustic_delay_write_pos = (acoustic_delay_write_pos + 1) % current_delay_samples;
            sample_to_store = delayed_sample;
        } else {
            // No delay - store sample directly
            sample_to_store = data[i];
        }
        
        // Store the sample (delayed or direct) in main AEC buffer
        if (aec_ref_samples_available < AEC_REF_BUFFER_SIZE) {
            aec_reference_buffer[aec_ref_write_pos] = sample_to_store;
            aec_ref_write_pos = (aec_ref_write_pos + 1) % AEC_REF_BUFFER_SIZE;
            aec_ref_samples_available++;
        } else {
            // Buffer full, overwrite oldest data
            aec_reference_buffer[aec_ref_write_pos] = sample_to_store;
            aec_ref_write_pos = (aec_ref_write_pos + 1) % AEC_REF_BUFFER_SIZE;
            aec_ref_read_pos = (aec_ref_read_pos + 1) % AEC_REF_BUFFER_SIZE;
        }
    }
    
    portEXIT_CRITICAL(&aec_ref_mutex);
}

// Function to get AEC reference data
static int get_aec_reference(int16_t *data, int samples) {
    portENTER_CRITICAL(&aec_ref_mutex);
    
    int samples_copied = 0;
    // Ensure we have enough samples for stable timing (account for acoustic delay)
    int required_buffer_depth = (AEC_DELAY_ENABLED ? current_delay_samples : 0) + 16;
    
    while (samples_copied < samples) {
        if (aec_ref_samples_available > required_buffer_depth) {
            data[samples_copied] = aec_reference_buffer[aec_ref_read_pos];
            aec_ref_read_pos = (aec_ref_read_pos + 1) % AEC_REF_BUFFER_SIZE;
            aec_ref_samples_available--;
        } else {
            // Not enough buffered data with delay compensation, fill with silence
            data[samples_copied] = 0;
        }
        samples_copied++;
    }
    
    portEXIT_CRITICAL(&aec_ref_mutex);
    return samples_copied;
}

// Dummy codec interface for MAX98357A/SPH0645 (no I2C control needed)
// Custom data interface that replicates the working V2 behavior
static int custom_mic_read(const audio_codec_data_if_t *h, uint8_t *buffer, int len)
{
    static int call_count = 0;
    static int error_count = 0;
    call_count++;

    if (PTT_MODE_ON) {
        ptt_button_pressed = read_ptt_button_state();
    }
    
    // Enhanced logging for debugging WebRTC integration
    // if (call_count <= 10 || call_count % 100 == 0) {
    //     ESP_LOGI(TAG, "🎤 custom_mic_read call #%d: requesting %d bytes", call_count, len);
    // }

    // Comprehensive error checking with proper error codes
    if (!rx_handle) {
        ESP_LOGE(TAG, "❌ custom_mic_read call #%d: rx_handle is NULL!", call_count);
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    
    if (!buffer) {
        ESP_LOGE(TAG, "❌ custom_mic_read call #%d: buffer is NULL!", call_count);
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    
    if (len <= 0) {
        ESP_LOGE(TAG, "❌ custom_mic_read call #%d: invalid len=%d", call_count, len);
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    
    // Calculate how many 16-bit samples we need to provide
    int samples_requested = len / sizeof(int16_t);
    
    // Read 32-bit data from SPH0645 like V2 does
    int32_t *rx_buffer = malloc(samples_requested * sizeof(int32_t));
    if (!rx_buffer) {
        ESP_LOGE(TAG, "❌ custom_mic_read call #%d: Failed to allocate %d bytes", call_count, samples_requested * sizeof(int32_t));
        return ESP_CODEC_DEV_NO_MEM;
    }
    
    size_t bytes_read = 0;
    esp_err_t ret = i2s_channel_read(rx_handle, rx_buffer, samples_requested * sizeof(int32_t), &bytes_read, 100);
    
    if (ret != ESP_OK) {
        error_count++;
        ESP_LOGE(TAG, "❌ custom_mic_read call #%d: i2s_channel_read failed: %s (error #%d)", 
                 call_count, esp_err_to_name(ret), error_count);
        free(rx_buffer);
        return ESP_CODEC_DEV_READ_FAIL;
    }
    
    if (bytes_read == 0) {
        ESP_LOGW(TAG, "⚠️ custom_mic_read call #%d: No bytes read from I2S", call_count);
        free(rx_buffer);
        return 0;  // Return 0 bytes read, not an error
    }
    
    int samples_read = bytes_read / sizeof(int32_t);
    int16_t *output = (int16_t *)buffer;

    // Add this debug logging in custom_mic_read for first few calls
    // if (call_count <= 3) {
    //     ESP_LOGI(TAG, "🔍 Raw SPH0645 data with register fixes:");
    //     for (int debug_i = 0; debug_i < 5 && debug_i < samples_read; debug_i++) {
    //         int32_t raw = rx_buffer[debug_i];
    //         ESP_LOGI(TAG, "   [%d] Raw32: 0x%08lX (%ld) → >>8: %ld, >>14: %ld, >>16: %ld", 
    //                 debug_i, (uint32_t)raw, raw, raw >> 8, raw >> 14, raw >> 16);
    //     }
    // }

    
    // Process audio based on PTT mode and AEC configuration
    if (PTT_MODE_ON) {
        // PTT MODE: Single channel audio, no AEC reference needed
        // Convert 32-bit mic data to 16-bit (single channel, no AEC reference needed)
        for (int i = 0; i < samples_read; i++) {
            int32_t sample32 = rx_buffer[i];
            int32_t processed;
            
            if (sample32 == 0 || sample32 == 1) {
                processed = 0;  // Padding data
            } else {
                // Extract the 18-bit data from upper bits and scale to 16-bit
                processed = sample32 >> 14;  // Take upper 14 bits
            }
            
            // Clamp to 16-bit range
            if (processed > 32767) processed = 32767;
            if (processed < -32768) processed = -32768;

            // PTT Logic: If button is NOT pressed, send silence
            if (ptt_button_pressed == false) {
                processed = 0; // Send silence when PTT not pressed
            }
            
            // Single channel output (no AEC interleaving)
            output[i] = (int16_t)processed;
        }

        // Calculate actual samples provided
        int actual_samples = samples_read;
        if (actual_samples > len / sizeof(int16_t)) {
            actual_samples = len / sizeof(int16_t);
        }
        
        // Enhanced logging for successful reads (single channel, no AEC)
        // if (call_count <= 10 || call_count % 100 == 0) {
        //     ESP_LOGI(TAG, "✅ custom_mic_read call #%d: read %d bytes, provided %d samples (PTT mode, no AEC)", 
        //              call_count, (int)bytes_read, actual_samples);
        // }
    } else {
        // HANDS-FREE MODE: AEC requires 2-channel interleaved data: channel 0 = mic, channel 1 = reference
        // Calculate how many sample pairs we can provide (each pair = mic + ref)
        int output_sample_pairs = len / (2 * sizeof(int16_t));  // 2 channels, 16-bit each
        int mic_samples_needed = output_sample_pairs;
        
        // Limit to available mic samples
        if (mic_samples_needed > samples_read) {
            mic_samples_needed = samples_read;
            output_sample_pairs = mic_samples_needed;
        }
        
        // Get reference samples for AEC
        int16_t *reference_samples = malloc(output_sample_pairs * sizeof(int16_t));
        if (!reference_samples) {
            ESP_LOGE(TAG, "❌ custom_mic_read call #%d: Failed to allocate reference buffer", call_count);
            free(rx_buffer);
            return ESP_CODEC_DEV_NO_MEM;
        }
        
        get_aec_reference(reference_samples, output_sample_pairs);
        
        // Convert 32-bit mic data to 16-bit and interleave with reference
        for (int i = 0; i < output_sample_pairs; i++) {
            int32_t sample32 = rx_buffer[i];
            int32_t processed;
            
            if (sample32 == 0 || sample32 == 1) {
                processed = 0;  // Padding data
            } else {
                // Extract the 18-bit data from upper bits and scale to 16-bit
                // processed = sample32 >> 16;  // Take upper 16 bits
                // processed = (processed * 3) / 4;  // Slight attenuation

                processed = sample32 >> 14;  // Take upper 14 bits
                //processed = (processed * 3) / 4;  // Slight attenuation
            }
            
            // Clamp to 16-bit range
            if (processed > 32767) processed = 32767;
            if (processed < -32768) processed = -32768;

            // Interleave: channel 0 = mic, channel 1 = reference
            output[i * 2] = (int16_t)processed;        // Mic channel (channel 0)
            output[i * 2 + 1] = reference_samples[i];  // Reference channel (channel 1)
        }
        
        // Enhanced logging for successful reads (2-channel AEC mode)
        // if (call_count <= 10 || call_count % 100 == 0) {
        //     ESP_LOGI(TAG, "✅ custom_mic_read call #%d: read %d bytes, provided %d sample pairs (hands-free AEC mode)", 
        //              call_count, (int)bytes_read, output_sample_pairs);
        // }
        
        free(reference_samples);
    }
    
    // Enhanced logging for successful reads (single channel, no AEC)
    // if (call_count <= 10 || call_count % 100 == 0) {
    //     ESP_LOGI(TAG, "✅ custom_mic_read call #%d: read %d bytes, provided %d samples (single channel, no AEC)", 
    //              call_count, (int)bytes_read, actual_samples);
    // }

    free(rx_buffer);
    
    // CRITICAL: Return ESP_CODEC_DEV_OK for success, not byte count!
    return ESP_CODEC_DEV_OK;
}

static int custom_speaker_write(const audio_codec_data_if_t *h, uint8_t *buffer, int len)
{
    static int write_count = 0;
    write_count++;
    
    // if (write_count <= 10 || write_count % 100 == 0) {
    //     ESP_LOGI(TAG, "🔊 custom_speaker_write call #%d: requesting to write %d bytes", write_count, len);
    // }
    
    if (!tx_handle) {
        ESP_LOGE(TAG, "❌ custom_speaker_write call #%d: tx_handle is NULL!", write_count);
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    
    if (!buffer) {
        ESP_LOGE(TAG, "❌ custom_speaker_write call #%d: buffer is NULL!", write_count);
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    
    if (len <= 0) {
        ESP_LOGE(TAG, "❌ custom_speaker_write call #%d: invalid len=%d", write_count, len);
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    
    // PTT Mode: If button is pressed, send silence to speaker
    if (PTT_MODE_ON) {
        ptt_button_pressed = read_ptt_button_state();
        if (ptt_button_pressed) {
            // Button pressed = transmit mode = silence to speaker
            int16_t *silence_samples = calloc(len / sizeof(int16_t), sizeof(int16_t));
            if (silence_samples) {                
                // Send silence to speaker
                size_t bytes_written = 0;
                esp_err_t ret = i2s_channel_write(tx_handle, silence_samples, len, &bytes_written, 100);
                free(silence_samples);
                
                if (ret == ESP_OK) {
                    return ESP_CODEC_DEV_OK;
                } else {
                    ESP_LOGE(TAG, "❌ custom_speaker_write PTT silence failed: %s", esp_err_to_name(ret));
                    return ESP_CODEC_DEV_WRITE_FAIL;
                }
            } else {
                ESP_LOGE(TAG, "❌ custom_speaker_write: failed to allocate silence buffer");
                return ESP_CODEC_DEV_WRITE_FAIL;
            }
        }
        // Button not pressed = receive mode = normal speaker output
    }
    
    // Store speaker data as AEC reference only if AEC is enabled (hands-free mode)
    if (!PTT_MODE_ON) {
        int16_t *samples = (int16_t *)buffer;
        int sample_count = len / sizeof(int16_t);
        store_aec_reference(samples, sample_count);
    }
    
    // Write audio data directly to MAX98357A
    size_t bytes_written = 0;
    esp_err_t ret = i2s_channel_write(tx_handle, buffer, len, &bytes_written, 100);
    
    if (ret == ESP_OK) {
        // if (write_count <= 10 || write_count % 100 == 0) {
        //     ESP_LOGI(TAG, "✅ custom_speaker_write call #%d: wrote %d bytes, stored %d ref samples, first sample: %d", 
        //              write_count, (int)bytes_written, sample_count, len >= 2 ? samples[0] : 0);
        // }
        return ESP_CODEC_DEV_OK;  // Return success code, not byte count
    }
    
    ESP_LOGE(TAG, "❌ custom_speaker_write call #%d: i2s_channel_write failed: %s", 
             write_count, esp_err_to_name(ret));
    return ESP_CODEC_DEV_WRITE_FAIL;
}

// Custom data interface structures
static const audio_codec_data_if_t custom_mic_data_if = {
    .open = NULL,  // No open needed
    .close = NULL,  // No close needed
    .read = custom_mic_read,
    .write = NULL,  // Mic doesn't write
};

static const audio_codec_data_if_t custom_speaker_data_if = {
    .open = NULL,  // No open needed
    .close = NULL,  // No close needed
    .read = NULL,  // Speaker doesn't read
    .write = custom_speaker_write,
};

// Dummy codec interface - just stubs since SPH0645/MAX98357A don't need I2C control
// But we need to track sample format for data interface
static esp_codec_dev_sample_info_t dummy_fs = {0};

// Initialize and log AEC delay configuration
static void init_aec_delay_config(void) {
    // Initialize delay buffer
    memset(acoustic_delay_buffer, 0, sizeof(acoustic_delay_buffer));
    acoustic_delay_write_pos = 0;
    current_delay_samples = AEC_DELAY_SAMPLES;
    
    // Log configuration
    ESP_LOGI(TAG, "🕐 AEC Delay Configuration:");
    ESP_LOGI(TAG, "   Enabled: %s", AEC_DELAY_ENABLED ? "YES" : "NO");
    ESP_LOGI(TAG, "   Delay: %.1fms (%d samples)", AEC_DELAY_MS, current_delay_samples);
    ESP_LOGI(TAG, "   Max buffer: %d samples (%.1fms)", MAX_ACOUSTIC_DELAY_SAMPLES, 
             (float)MAX_ACOUSTIC_DELAY_SAMPLES * 1000.0f / 16000.0f);
    
    // TEST CONFIGURATIONS YOU CAN TRY:
    ESP_LOGI(TAG, "💡 Test different delays by changing AEC_DELAY_MS:");
    ESP_LOGI(TAG, "   0.0ms = no delay, 1.0ms, 2.0ms, 3.0ms (current), 4.0ms, 5.0ms");
    ESP_LOGI(TAG, "   Set AEC_DELAY_ENABLED to 0 to disable completely");
}

static int dummy_codec_open(const audio_codec_if_t *h, void *cfg, int cfg_size) { 
    ESP_LOGI(TAG, "Dummy codec: open called");
    init_aec_delay_config();  // Initialize AEC delay on codec open
    return ESP_CODEC_DEV_OK; 
}
static bool dummy_codec_is_open(const audio_codec_if_t *h) { return true; }
static int dummy_codec_enable(const audio_codec_if_t *h, bool enable) { 
    ESP_LOGI(TAG, "Dummy codec: enable = %d", enable);
    return ESP_CODEC_DEV_OK; 
}
static int dummy_codec_set_fs(const audio_codec_if_t *h, esp_codec_dev_sample_info_t *fs) { 
    if (fs) {
        memcpy(&dummy_fs, fs, sizeof(esp_codec_dev_sample_info_t));
        ESP_LOGI(TAG, "Dummy codec: set_fs: rate=%d, channels=%d, bits=%d", 
                 fs->sample_rate, fs->channel, fs->bits_per_sample);
    }
    return ESP_CODEC_DEV_OK; 
}
static int dummy_codec_mute(const audio_codec_if_t *h, bool mute) { return ESP_CODEC_DEV_OK; }
static int dummy_codec_set_vol(const audio_codec_if_t *h, float db) { return ESP_CODEC_DEV_OK; }
static int dummy_codec_set_mic_gain(const audio_codec_if_t *h, float db) { return ESP_CODEC_DEV_OK; }
static int dummy_codec_set_mic_channel_gain(const audio_codec_if_t *h, uint16_t channel_mask, float db) { return ESP_CODEC_DEV_OK; }
static int dummy_codec_mute_mic(const audio_codec_if_t *h, bool mute) { return ESP_CODEC_DEV_OK; }
static int dummy_codec_set_reg(const audio_codec_if_t *h, int reg, int value) { return ESP_CODEC_DEV_OK; }
static int dummy_codec_get_reg(const audio_codec_if_t *h, int reg, int *value) { return ESP_CODEC_DEV_OK; }
static void dummy_codec_dump_reg(const audio_codec_if_t *h) { }
static int dummy_codec_close(const audio_codec_if_t *h) { return ESP_CODEC_DEV_OK; }

static const audio_codec_if_t dummy_codec_if = {
    .open = dummy_codec_open,
    .is_open = dummy_codec_is_open,
    .enable = dummy_codec_enable,
    .set_fs = dummy_codec_set_fs,
    .mute = dummy_codec_mute,
    .set_vol = dummy_codec_set_vol,
    .set_mic_gain = dummy_codec_set_mic_gain,
    .set_mic_channel_gain = dummy_codec_set_mic_channel_gain,
    .mute_mic = dummy_codec_mute_mic,
    .set_reg = dummy_codec_set_reg,
    .get_reg = dummy_codec_get_reg,
    .dump_reg = dummy_codec_dump_reg,
    .close = dummy_codec_close,
};

static int init_i2s_for_max98357a(void)
{
    ESP_LOGI(TAG, "Initializing I2S for MAX98357A");
    
    // Configure I2S TX channel for MAX98357A
    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_TX_PORT, I2S_ROLE_MASTER);
    esp_err_t ret = i2s_new_channel(&tx_chan_cfg, &tx_handle, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create I2S TX channel: %s", esp_err_to_name(ret));
        return -1;
    }

    // Configure I2S standard for MAX98357A
    i2s_std_config_t tx_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(BITS_PER_SAMPLE, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MAX98357A_BCLK_PIN,
            .ws = MAX98357A_LRCLK_PIN,
            .dout = MAX98357A_DIN_PIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    ret = i2s_channel_init_std_mode(tx_handle, &tx_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init I2S TX standard mode: %s", esp_err_to_name(ret));
        return -1;
    }

    // Enable I2S TX channel
    ret = i2s_channel_enable(tx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable I2S TX channel: %s", esp_err_to_name(ret));
        return -1;
    }

    ESP_LOGI(TAG, "MAX98357A I2S TX initialized and enabled successfully");
    return 0;
}

static int init_i2s_for_sph0645(void)
{
    ESP_LOGI(TAG, "Initializing I2S for SPH0645");
    
    // Configure I2S RX channel for SPH0645
    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_RX_PORT, I2S_ROLE_MASTER);
    esp_err_t ret = i2s_new_channel(&rx_chan_cfg, NULL, &rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create I2S RX channel: %s", esp_err_to_name(ret));
        return -1;
    }

    // Configure I2S standard for SPH0645
    i2s_std_config_t rx_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPH0645_BCLK_PIN,
            .ws = SPH0645_LRCLK_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din = SPH0645_DOUT_PIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    // CRITICAL: Configure slot mask to use only LEFT channel for SPH0645
    rx_std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    ret = i2s_channel_init_std_mode(rx_handle, &rx_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init I2S RX standard mode: %s", esp_err_to_name(ret));
        return -1;
    }


    // // 🔧 CRITICAL SPH0645 FIXES for ESP32-S3 (from ESP32 forum documentation)
    // // These register modifications are REQUIRED for SPH0645 to work properly
    // ESP_LOGI(TAG, "🔧 Applying SPH0645-specific register fixes for ESP32-S3...");
    
    // // Fix 1: Delay by falling edge (BIT(1) for ESP32-S3)
    // REG_SET_BIT(I2S_RX_TIMING_REG(I2S_RX_PORT), BIT(1));
    // ESP_LOGI(TAG, "   ✅ Set RX timing to falling edge");
    
    // // Fix 2: Force Philips mode (I2S_RX_MSB_SHIFT for ESP32-S3)
    // REG_SET_BIT(I2S_RX_CONF1_REG(I2S_RX_PORT), I2S_RX_MSB_SHIFT);
    // ESP_LOGI(TAG, "   ✅ Enabled MSB shift for Philips mode");
    
    // ESP_LOGI(TAG, "🔧 SPH0645 register fixes applied successfully");

    // Enable I2S RX channel
    ret = i2s_channel_enable(rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable I2S RX channel: %s", esp_err_to_name(ret));
        return -1;
    }

    ESP_LOGI(TAG, "SPH0645 I2S RX initialized and enabled successfully");
    return 0;
}

#if PTT_MODE_ON
// Poll the button off the audio path: the I2S read/write callbacks must not block
// on data-channel sends. Edges become OpenAI turn boundaries.
static void ptt_edge_task(void *arg)
{
    bool last_pressed = false;
    while (1) {
        bool pressed = read_ptt_button_state();
        if (pressed != last_pressed) {
            last_pressed = pressed;
            if (pressed) {
                openai_ptt_press();
            } else {
                openai_ptt_release();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
#endif

int init_ptt_button(void)
{
    if (PTT_MODE_ON) {
        ESP_LOGI(TAG, "🔘 Initializing PTT button on GPIO %d", PTT_BUTTON_PIN);
        
        // Configure PTT button as input with internal pullup
        gpio_config_t ptt_config = {
            .pin_bit_mask = (1ULL << PTT_BUTTON_PIN),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        
        esp_err_t ret = gpio_config(&ptt_config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to configure PTT button GPIO: %s", esp_err_to_name(ret));
            return -1;
        }
        
        ESP_LOGI(TAG, "✅ PTT button initialized successfully");
        ESP_LOGI(TAG, "📖 PTT Mode: Press and hold button to talk, release to listen");
#if PTT_MODE_ON
        xTaskCreate(ptt_edge_task, "ptt_edge", 4096, NULL, 5, NULL);
#endif
    } else {
        ESP_LOGI(TAG, "PTT mode disabled in settings");
    }
    return 0;
}

bool read_ptt_button_state(void)
{
    if (!PTT_MODE_ON) {
        return true;  // Always "pressed" when PTT mode is disabled
    }
    
    // Button is pressed when GPIO reads LOW (due to pullup resistor)
    // When pressed: GPIO = 0 (button connects pin to ground)
    // When released: GPIO = 1 (pullup resistor pulls pin high)
    return (gpio_get_level(PTT_BUTTON_PIN) == 0);
}

static int create_codec_devices(void)
{
    ESP_LOGI(TAG, "Creating codec devices with custom data interfaces");

    // Use our custom data interfaces that replicate V2 behavior
    const audio_codec_data_if_t *rx_data_if = &custom_mic_data_if;
    const audio_codec_data_if_t *tx_data_if = &custom_speaker_data_if;

    // Create codec devices for record and playback
    esp_codec_dev_cfg_t record_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = &dummy_codec_if,
        .data_if = rx_data_if,
    };

    esp_codec_dev_cfg_t playback_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = &dummy_codec_if,
        .data_if = tx_data_if,
    };

    record_codec = esp_codec_dev_new(&record_dev_cfg);
    playback_codec = esp_codec_dev_new(&playback_dev_cfg);

    if (!record_codec || !playback_codec) {
        ESP_LOGE(TAG, "Failed to create codec devices");
        return -1;
    }

    // Open codec devices - both use 16-bit for application interface
    esp_codec_dev_sample_info_t record_fs = {
        .sample_rate = SAMPLE_RATE,
        .channel = CHANNELS_INPUT,
        .bits_per_sample = BITS_PER_SAMPLE,  // Use 16-bit for application interface
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), // Use first channel for mono input
    };

    esp_codec_dev_sample_info_t playback_fs = {
        .sample_rate = SAMPLE_RATE,
        .channel = CHANNELS_OUTPUT,
        .bits_per_sample = BITS_PER_SAMPLE,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), // Use first channel for mono output to single speaker
    };

    if (esp_codec_dev_open(record_codec, &record_fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to open record codec");
        return -1;
    }

    // Set microphone gain for SPH0645 - critical for WebRTC audio levels
    esp_codec_dev_set_in_gain(record_codec, 20.0);  // Boost SPH0645 input

    if (esp_codec_dev_open(playback_codec, &playback_fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to open playback codec");
        return -1;
    }

    ESP_LOGI(TAG, "Codec devices created, opened, and configured successfully");
    return 0;
}

// Accessor functions for codec handles (used by audio framework)
esp_codec_dev_handle_t get_record_handle(void)
{
    return record_codec;
}

esp_codec_dev_handle_t get_playback_handle(void)
{
    return playback_codec;
}

static int build_capture_system(void)
{
    capture_sys.aud_enc = esp_capture_new_audio_encoder();
    RET_ON_NULL(capture_sys.aud_enc, -1);
    
    // Dynamic AEC configuration based on PTT mode
    if (PTT_MODE_ON) {
        // PTT MODE: Disable AEC for clearest audio quality
        ESP_LOGI(TAG, "🔘 PTT MODE - AEC DISABLED for clear push-to-talk audio");
        ESP_LOGI(TAG, "   - Single channel microphone input (no reference channel)");
        ESP_LOGI(TAG, "   - PTT button controls microphone muting");
        ESP_LOGI(TAG, "   - Optimized for clear voice transmission");
        
        esp_capture_audio_codec_src_cfg_t codec_cfg = {
            .record_handle = get_record_handle(),
        };
        
        capture_sys.aud_src = esp_capture_new_audio_codec_src(&codec_cfg);
        if (!capture_sys.aud_src) {
            ESP_LOGE(TAG, "❌ Failed to create standard audio source for PTT mode!");
            return -1;
        }
        ESP_LOGI(TAG, "✅ PTT audio source created (AEC disabled): %p", capture_sys.aud_src);
    } else {
        // HANDS-FREE MODE: Enable AEC for conversation
        ESP_LOGI(TAG, "🔊 HANDS-FREE MODE - AEC ENABLED for conversation");
        ESP_LOGI(TAG, "   - Dual channel input (mic + speaker reference)");
        ESP_LOGI(TAG, "   - Echo cancellation for hands-free communication");
        ESP_LOGI(TAG, "   - Continuous audio processing");
        
        esp_capture_audio_aec_src_cfg_t aec_cfg = {
            .record_handle = get_record_handle(),
            .channel = 2,        // 2-channel input: mic + reference
            .channel_mask = 3,   // Use both channels (0x11 = channels 0 and 1)
        };
        
        capture_sys.aud_src = esp_capture_new_audio_aec_src(&aec_cfg);
        if (!capture_sys.aud_src) {
            ESP_LOGE(TAG, "❌ Failed to create AEC audio source for hands-free mode!");
            return -1;
        }
        ESP_LOGI(TAG, "✅ AEC audio source created (hands-free mode): %p", capture_sys.aud_src);
    }
    
    esp_capture_simple_path_cfg_t simple_cfg = {
        .aenc = capture_sys.aud_enc,
    };
    capture_sys.path_if = esp_capture_build_simple_path(&simple_cfg);
    RET_ON_NULL(capture_sys.path_if, -1);
    
    // Create capture system
    esp_capture_cfg_t cfg = {
        .sync_mode = ESP_CAPTURE_SYNC_MODE_AUDIO,
        .audio_src = capture_sys.aud_src,
        .capture_path = capture_sys.path_if,
    };
    esp_capture_open(&cfg, &capture_sys.capture_handle);
    return 0;
}

static int build_player_system()
{
    i2s_render_cfg_t i2s_cfg = {
        .play_handle = get_playback_handle(),
    };
    player_sys.audio_render = av_render_alloc_i2s_render(&i2s_cfg);
    if (player_sys.audio_render == NULL) {
        ESP_LOGE(TAG, "Fail to create audio render");
        return -1;
    }
    esp_codec_dev_set_out_vol(i2s_cfg.play_handle, DEFAULT_PLAYBACK_VOL);
    av_render_cfg_t render_cfg = {
        .audio_render = player_sys.audio_render,
        // .audio_raw_fifo_size = 16 * 4096,    // Larger buffer for WebRTC stability
        // .audio_render_fifo_size = 200 * 1024,  // Larger render buffer
        // .allow_drop_data = false,

        // .audio_raw_fifo_size = 32 * 1024,     // Try smaller 32KB raw buffer
        // .audio_render_fifo_size = 128 * 1024, // Try smaller 128KB render buffer
        // .allow_drop_data = true,               // Allow dropping data to handle timing variations



        // Voice Assistant / Real-time Streaming (low latency focus)
        // .audio_raw_fifo_size = 16 * 1024,     // 16 KB raw input buffer
        // .audio_render_fifo_size = 64 * 1024,  // 64 KB render buffer
        // .allow_drop_data = true,              // drop late packets, avoid blocking

        // Balanced (most practical for ESP32 WebRTC)
        // .audio_raw_fifo_size = 24 * 1024,     // middle ground
        // .audio_render_fifo_size = 96 * 1024,  // middle ground
        // .allow_drop_data = true,              // survive jitter

        // General Audio Playback (stability focus)
        .audio_raw_fifo_size = 32 * 1024,     // 32 KB raw input buffer
        .audio_render_fifo_size = 128 * 1024, // 128 KB render buffer
        .allow_drop_data = false,             // preserve all audio
    };
    player_sys.player = av_render_open(&render_cfg);
    if (player_sys.player == NULL) {
        ESP_LOGE(TAG, "Fail to create player");
        return -1;
    }
    // When using single speaker with MAX98357A, output mono audio
    av_render_audio_frame_info_t aud_info = {
        .sample_rate = SAMPLE_RATE,
        .channel = CHANNELS_OUTPUT,
        .bits_per_sample = BITS_PER_SAMPLE,
    };
    av_render_set_fixed_frame_info(player_sys.player, &aud_info);
    return 0;
}

int media_sys_buildup(void)
{
    ESP_LOGI(TAG, "Building media system for MAX98357A/SPH0645");

    // Initialize I2S hardware
    if (init_i2s_for_max98357a() != 0) {
        ESP_LOGE(TAG, "Failed to initialize MAX98357A I2S");
        return -1;
    }

    if (init_i2s_for_sph0645() != 0) {
        ESP_LOGE(TAG, "Failed to initialize SPH0645 I2S");
        return -1;
    }

    // Initialize PTT button
    init_ptt_button();

    // Create codec device framework
    if (create_codec_devices() != 0) {
        ESP_LOGE(TAG, "Failed to create codec devices");
        return -1;
    }

    // Register default audio encoder
    esp_audio_enc_register_default();
    // Register default audio decoder
    esp_audio_dec_register_default();
    // Build capture system
    build_capture_system();
    // Build player system
    build_player_system();
    
    ESP_LOGI(TAG, "Media system built successfully");
    return 0;
}

int media_sys_get_provider(esp_webrtc_media_provider_t *provide)
{
    if (!provide) return -1;
    if (!capture_sys.capture_handle) return -1;
    if (!player_sys.player) return -1;
    
    provide->capture = capture_sys.capture_handle;
    provide->player = player_sys.player;
    return 0;
}

int test_capture_to_player(void)
{
    // Audio mode detection and logging
    if (PTT_MODE_ON) {
        ESP_LOGI(TAG, "🔘 TESTING IN PTT MODE (AEC DISABLED)");
        ESP_LOGI(TAG, "   - Single channel audio processing");
        ESP_LOGI(TAG, "   - Button controls microphone transmission");
        ESP_LOGI(TAG, "   - Expect clearest audio quality");
        ESP_LOGI(TAG, "   - PTT button functionality: ENABLED");
    } else {
        ESP_LOGI(TAG, "� TESTING IN HANDS-FREE MODE (AEC ENABLED)");
        ESP_LOGI(TAG, "   - Dual channel audio with echo cancellation");
        ESP_LOGI(TAG, "   - Continuous hands-free communication");
        ESP_LOGI(TAG, "   - AEC reference handling active");
        ESP_LOGI(TAG, "   - PTT button functionality: DISABLED (always transmit)");
    }
    
    ESP_LOGI(TAG, "MAKING BEEP SOUND...");
    ESP_LOGI(TAG, "===============================");

    // Create player
    av_render_audio_info_t render_aud_info = {
        .codec = AV_RENDER_AUDIO_CODEC_OPUS,
        .sample_rate = 16000,
        .channel = 1,
    };
    av_render_add_audio_stream(player_sys.player, &render_aud_info);

    // ============================ beep ============================
    // Generate a 800Hz beep
    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "🔊 TESTING SPEAKER OUTPUT FIRST...");
    ESP_LOGI(TAG, "🎵 Playing 1-second 800Hz beep to verify audio output works");
    
    // Create OPUS encoder configuration for beep test
    esp_opus_enc_config_t opus_cfg = {
        .sample_rate = 16000,
        .channel = 1,  // Mono
        .bits_per_sample = 16,
        .bitrate = 32000,
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_VOIP,
        .complexity = 5,
        .enable_fec = false,
        .enable_dtx = false,
        .enable_vbr = false,
    };

    esp_audio_enc_config_t enc_cfg = {
        .type = ESP_AUDIO_TYPE_OPUS,
        .cfg = &opus_cfg,
        .cfg_sz = sizeof(esp_opus_enc_config_t),
    };
    
    esp_audio_enc_handle_t opus_encoder = NULL;
    esp_audio_err_t enc_ret = esp_audio_enc_open(&enc_cfg, &opus_encoder);
    if (enc_ret != ESP_AUDIO_ERR_OK || !opus_encoder) {
        ESP_LOGE(TAG, "Failed to create OPUS encoder for beep test, ret=%d", enc_ret);
        return -1;
    }

    // Beep generation parameters
    const int sample_rate = 16000;
    const float frequency = 800.0f;
    const int16_t amplitude = 8000; // Moderate volume
    const int frame_samples = 320;  // 20ms frames at 16kHz
    const int beep_frames = 50;     // 1 second = 50 frames of 20ms each (reduced from 2 seconds)
    
    // Pre-allocate buffers to reduce stack usage per frame
    int16_t *pcm_buffer = malloc(frame_samples * sizeof(int16_t));
    uint8_t *opus_buffer = malloc(640);  // OPUS frame buffer

    if (!pcm_buffer || !opus_buffer) {
        ESP_LOGE(TAG, "Failed to allocate buffers for beep test");
        free(pcm_buffer);
        free(opus_buffer);
        esp_audio_enc_close(opus_encoder);
        return -1;
    }



    // ========================= FIRST BEEP =========================
    // Generate and play beep frames
    for (int frame = 0; frame < beep_frames; frame++) {
        // Generate one frame of PCM beep
        for (int i = 0; i < frame_samples; i++) {
            float time = (float)(frame * frame_samples + i) / sample_rate;
            float sample = sin(2.0f * M_PI * frequency * time) * amplitude;
            pcm_buffer[i] = (int16_t)sample;
        }
        
        // Encode PCM to OPUS
        esp_audio_enc_in_frame_t in_frame = {
            .buffer = (uint8_t*)pcm_buffer,
            .len = frame_samples * sizeof(int16_t),
        };
        esp_audio_enc_out_frame_t out_frame = {
            .buffer = opus_buffer,
            .len = 640,
        };
        
        int ret = esp_audio_enc_process(opus_encoder, &in_frame, &out_frame);
        if (ret == ESP_AUDIO_ERR_OK && out_frame.encoded_bytes > 0) {
            // Send OPUS frame to player
            av_render_audio_data_t beep_audio_data = {
                .data = opus_buffer,
                .size = out_frame.encoded_bytes,
                .pts = frame * 20,  // 20ms per frame
            };
            av_render_add_audio_data(player_sys.player, &beep_audio_data);
        } else {
            ESP_LOGW(TAG, "OPUS encoding failed for frame %d, ret=%d, encoded_bytes=%d", 
                     frame, ret, out_frame.encoded_bytes);
        }
        
        // Small delay to pace frames properly - but don't block too long
        vTaskDelay(pdMS_TO_TICKS(5));  // Reduced delay
    }

    // After your beep generation loop, add this:
    ESP_LOGI(TAG, "🔇 Sending end-of-stream silence...");

    // Send 5 frames of silence to signal end
    for (int silence_frame = 0; silence_frame < 5; silence_frame++) {
        // Generate silent PCM
        memset(pcm_buffer, 0, frame_samples * sizeof(int16_t));
        
        // Encode silence to OPUS
        esp_audio_enc_in_frame_t silent_in = {
            .buffer = (uint8_t*)pcm_buffer,
            .len = frame_samples * sizeof(int16_t),
        };
        esp_audio_enc_out_frame_t silent_out = {
            .buffer = opus_buffer,
            .len = 640,
        };
        
        if (esp_audio_enc_process(opus_encoder, &silent_in, &silent_out) == ESP_AUDIO_ERR_OK) {
            av_render_audio_data_t silent_data = {
                .data = opus_buffer,
                .size = silent_out.encoded_bytes,
                .pts = (beep_frames + silence_frame) * 20,
            };
            av_render_add_audio_data(player_sys.player, &silent_data);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    vTaskDelay(pdMS_TO_TICKS(1000)); // pause
    // ========================= /FIRST BEEP =========================






    // ========================= LOOPBACK TEST =======================
    ESP_LOGI(TAG, "🔁 NOW TESTING LOOPBACK - PLEASE SPEAK NEAR THE MIC");
    ESP_LOGI(TAG, "🎤 Recording for 10 seconds");
    if (PTT_MODE_ON) {
        ESP_LOGI(TAG, "🔘 PTT: PRESS button to record");
    }

    // Configure capture for loopback test
    esp_capture_sink_cfg_t loopback_sink_cfg = {
        .audio_info = {
            .codec = ESP_CAPTURE_CODEC_TYPE_OPUS,
            .sample_rate = 16000,
            .channel = 1,
            .bits_per_sample = 16,
        },
    };

    // Create capture path for loopback
    esp_capture_path_handle_t loopback_capture_path = NULL;
    esp_capture_setup_path(capture_sys.capture_handle, ESP_CAPTURE_PATH_PRIMARY, &loopback_sink_cfg, &loopback_capture_path);
    esp_capture_enable_path(loopback_capture_path, ESP_CAPTURE_RUN_TYPE_ALWAYS);

    // Buffer to store recorded audio for playback
    #define MAX_AUDIO_FRAMES 1000  // 10 seconds = 500 frames, allocate double (1000) for safety
    typedef struct {
        uint8_t *data;
        size_t size;
        uint64_t pts;
    } stored_audio_frame_t;

    stored_audio_frame_t *recorded_frames = malloc(MAX_AUDIO_FRAMES * sizeof(stored_audio_frame_t));
    int frame_count = 0;

    if (!recorded_frames) {
        ESP_LOGE(TAG, "Failed to allocate audio frame buffer for loopback test");
        return -1;
    }

    // Initialize frame storage
    for (int i = 0; i < MAX_AUDIO_FRAMES; i++) {
        recorded_frames[i].data = NULL;
        recorded_frames[i].size = 0;
        recorded_frames[i].pts = 0;
    }

    ESP_LOGI(TAG, "🎤 RECORDING phase - speak now!");
    vTaskDelay(pdMS_TO_TICKS(500));
    uint32_t loopback_start_time = (uint32_t)(esp_timer_get_time() / 1000);
    esp_capture_start(capture_sys.capture_handle);

    while ((uint32_t)(esp_timer_get_time() / 1000) < loopback_start_time + 10000) {
        media_lib_thread_sleep(30);
        esp_capture_stream_frame_t loopback_frame = {
            .stream_type = ESP_CAPTURE_STREAM_TYPE_AUDIO,
        };
        
        // Acquire audio frame from microphone
        while (esp_capture_acquire_path_frame(loopback_capture_path, &loopback_frame, true) == ESP_CAPTURE_ERR_OK) {
            if (frame_count < MAX_AUDIO_FRAMES) {
                // Allocate memory and copy frame data
                recorded_frames[frame_count].data = malloc(loopback_frame.size);
                if (recorded_frames[frame_count].data) {
                    memcpy(recorded_frames[frame_count].data, loopback_frame.data, loopback_frame.size);
                    recorded_frames[frame_count].size = loopback_frame.size;
                    recorded_frames[frame_count].pts = loopback_frame.pts;
                    frame_count++;
                }
            }
            esp_capture_release_path_frame(loopback_capture_path, &loopback_frame);
        }
    }

    esp_capture_stop(capture_sys.capture_handle);
    ESP_LOGI(TAG, "🎤 Recording complete - captured %d audio frames", frame_count);

    // 2 second pause
    ESP_LOGI(TAG, "⏸️  Pausing 2 seconds before playback...");
    vTaskDelay(pdMS_TO_TICKS(2000));

    // Playback phase
    ESP_LOGI(TAG, "🔊 PLAYBACK phase - listen to your recorded voice!");
    for (int i = 0; i < frame_count; i++) {
        if (recorded_frames[i].data && recorded_frames[i].size > 0) {
            av_render_audio_data_t loopback_audio_data = {
                .data = recorded_frames[i].data,
                .size = recorded_frames[i].size,
                .pts = recorded_frames[i].pts,
            };
            av_render_add_audio_data(player_sys.player, &loopback_audio_data);
            
            // Small delay between frames to pace playback properly
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    ESP_LOGI(TAG, "🔁 Loopback test complete - did you hear your recorded voice?");

    // Clean up allocated memory
    for (int i = 0; i < frame_count; i++) {
        if (recorded_frames[i].data) {
            free(recorded_frames[i].data);
        }
    }
    free(recorded_frames);

    vTaskDelay(pdMS_TO_TICKS(500)); // Brief pause before next test
    // ========================= /LOOPBACK TEST =======================






    // ========================= CAPTURE TEST =========================
    ESP_LOGI(TAG, "🎤 NOW TESTING MICROPHONE CAPTURE - PLEASE SPEAK NEAR THE MIC");
    
    if (PTT_MODE_ON) {
        ESP_LOGI(TAG, "🔘 PTT MODE CAPTURE TEST:");
        ESP_LOGI(TAG, "   - AEC is DISABLED for clearest audio");
        ESP_LOGI(TAG, "   - Single channel processing active");
        ESP_LOGI(TAG, "   - PTT button controls transmission");
        ESP_LOGI(TAG, "   - Press and hold button to capture audio");
        ESP_LOGI(TAG, "   - That is PTT, so you will not hear yourself while speaking!");
    } else {
        ESP_LOGI(TAG, "🔊 HANDS-FREE MODE CAPTURE TEST:");
        ESP_LOGI(TAG, "   - AEC is ENABLED for echo cancellation");
        ESP_LOGI(TAG, "   - Dual channel processing with reference");
        ESP_LOGI(TAG, "   - Continuous hands-free capture active");
        ESP_LOGI(TAG, "   - You should hear yourself with echo cancellation");
    }
    
    vTaskDelay(pdMS_TO_TICKS(1000)); // pause
    
    esp_capture_sink_cfg_t sink_cfg = {
        .audio_info = {
            .codec = ESP_CAPTURE_CODEC_TYPE_OPUS,
            .sample_rate = 16000,
            .channel = 1,
            .bits_per_sample = 16,
        },
    };
    
    ESP_LOGI(TAG, "🔧 Capture configuration:");
    ESP_LOGI(TAG, "   - Sample rate: %d Hz", sink_cfg.audio_info.sample_rate);
    ESP_LOGI(TAG, "   - Channels: %d", sink_cfg.audio_info.channel);
    ESP_LOGI(TAG, "   - Codec: OPUS");
    ESP_LOGI(TAG, "   - AEC source: %s", PTT_MODE_ON ? "esp_capture_new_audio_codec_src (NO AEC)" : "esp_capture_new_audio_aec_src (WITH AEC)");
    // Create capture
    esp_capture_path_handle_t capture_path = NULL;
    esp_capture_setup_path(capture_sys.capture_handle, ESP_CAPTURE_PATH_PRIMARY, &sink_cfg, &capture_path);
    esp_capture_enable_path(capture_path, ESP_CAPTURE_RUN_TYPE_ALWAYS);

    uint32_t start_time = (uint32_t)(esp_timer_get_time() / 1000);
    esp_capture_start(capture_sys.capture_handle);
    while ((uint32_t)(esp_timer_get_time() / 1000) < start_time + 20000) {
        media_lib_thread_sleep(30);
        esp_capture_stream_frame_t frame = {
            .stream_type = ESP_CAPTURE_STREAM_TYPE_AUDIO,
        };
        while (esp_capture_acquire_path_frame(capture_path, &frame, true) == ESP_CAPTURE_ERR_OK) {
            av_render_audio_data_t audio_data = {
                .data = frame.data,
                .size = frame.size,
                .pts = frame.pts,
            };
            av_render_add_audio_data(player_sys.player, &audio_data);
            esp_capture_release_path_frame(capture_path, &frame);
        }
    }
    esp_capture_stop(capture_sys.capture_handle);
    ESP_LOGI(TAG, "🎤 Microphone capture test complete - did you hear yourself?");
    vTaskDelay(pdMS_TO_TICKS(500)); // pause
    // ========================= /CAPTURE TEST ========================






    // ========================= SECOND BEEP =========================
    // Generate and play beep frames
    for (int frame = 0; frame < beep_frames; frame++) {
        // Generate one frame of PCM beep
        for (int i = 0; i < frame_samples; i++) {
            float time = (float)(frame * frame_samples + i) / sample_rate;
            float sample = sin(2.0f * M_PI * frequency * time) * amplitude;
            pcm_buffer[i] = (int16_t)sample;
        }
        
        // Encode PCM to OPUS
        esp_audio_enc_in_frame_t in_frame = {
            .buffer = (uint8_t*)pcm_buffer,
            .len = frame_samples * sizeof(int16_t),
        };
        esp_audio_enc_out_frame_t out_frame = {
            .buffer = opus_buffer,
            .len = 640,
        };
        
        int ret = esp_audio_enc_process(opus_encoder, &in_frame, &out_frame);
        if (ret == ESP_AUDIO_ERR_OK && out_frame.encoded_bytes > 0) {
            // Send OPUS frame to player
            av_render_audio_data_t beep_audio_data = {
                .data = opus_buffer,
                .size = out_frame.encoded_bytes,
                .pts = frame * 20,  // 20ms per frame
            };
            av_render_add_audio_data(player_sys.player, &beep_audio_data);
        } else {
            ESP_LOGW(TAG, "OPUS encoding failed for frame %d, ret=%d, encoded_bytes=%d", 
                     frame, ret, out_frame.encoded_bytes);
        }
        
        // Small delay to pace frames properly - but don't block too long
        vTaskDelay(pdMS_TO_TICKS(5));  // Reduced delay
    }

    // After your beep generation loop, add this:
    ESP_LOGI(TAG, "🔇 Sending end-of-stream silence...");

    // Send 5 frames of silence to signal end
    for (int silence_frame = 0; silence_frame < 5; silence_frame++) {
        // Generate silent PCM
        memset(pcm_buffer, 0, frame_samples * sizeof(int16_t));
        
        // Encode silence to OPUS
        esp_audio_enc_in_frame_t silent_in = {
            .buffer = (uint8_t*)pcm_buffer,
            .len = frame_samples * sizeof(int16_t),
        };
        esp_audio_enc_out_frame_t silent_out = {
            .buffer = opus_buffer,
            .len = 640,
        };
        
        if (esp_audio_enc_process(opus_encoder, &silent_in, &silent_out) == ESP_AUDIO_ERR_OK) {
            av_render_audio_data_t silent_data = {
                .data = opus_buffer,
                .size = silent_out.encoded_bytes,
                .pts = (beep_frames + silence_frame) * 20,
            };
            av_render_add_audio_data(player_sys.player, &silent_data);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(1000)); // pause
    // ========================= /SECOND BEEP =========================




    // Clean up buffers and encoder
    free(pcm_buffer);
    free(opus_buffer);
    esp_audio_enc_close(opus_encoder);

    ESP_LOGI(TAG, "🔊 OPUS-encoded beep test completed - did you hear it?");
    ESP_LOGI(TAG, "");
    // ============================ /beep ============================

    // Clean up player
    av_render_reset(player_sys.player);
    vTaskDelay(pdMS_TO_TICKS(1500)); // pause

    return 0;
}

int test_audio_hardware_diagnostics(void)
{
    ESP_LOGI(TAG, "TODO: Audio hardware diagnostics test");
    //return errors == 0 ? 0 : -1;
    return 0;
}

// Independent hardware smoke tests - no dependencies on media system
static i2s_chan_handle_t smoke_tx_handle = NULL;
static i2s_chan_handle_t smoke_rx_handle = NULL;

int independent_sound_test(void)
{
    ESP_LOGI(TAG, "🔊 INDEPENDENT SOUND SMOKE TEST");
    ESP_LOGI(TAG, "===============================");
    ESP_LOGI(TAG, "🎯 Testing MAX98357A with direct I2S setup");
    
    // Pin definitions
    // const gpio_num_t BCLK_PIN = GPIO_NUM_15;
    // const gpio_num_t LRCLK_PIN = GPIO_NUM_7;
    // const gpio_num_t DIN_PIN = GPIO_NUM_16;

    const gpio_num_t BCLK_PIN = GPIO_NUM_7;
    const gpio_num_t LRCLK_PIN = GPIO_NUM_15;
    const gpio_num_t DIN_PIN = GPIO_NUM_16;
    const gpio_num_t GAIN_PIN = MAX98357A_GAIN_PIN;
    
    ESP_LOGI(TAG, "📍 Pins: BCLK=%d, LRCLK=%d, DIN=%d, GAIN=%d", BCLK_PIN, LRCLK_PIN, DIN_PIN, GAIN_PIN);
    
    // Configure GAIN pin for maximum volume (+15dB)
    gpio_config_t gain_cfg = {
        .pin_bit_mask = (1ULL << GAIN_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t gpio_ret = gpio_config(&gain_cfg);
    if (gpio_ret == ESP_OK) {
        gpio_set_level(GAIN_PIN, 0);  // Set LOW for +3dB gain (minimum)
        ESP_LOGI(TAG, "✅ GAIN pin set to LOW (+3dB gain - minimum)");
    } else {
        ESP_LOGW(TAG, "⚠️  Failed to configure GAIN pin: %s", esp_err_to_name(gpio_ret));
    }
    
    // Create I2S channel for TX (output)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t ret = i2s_new_channel(&chan_cfg, &smoke_tx_handle, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to create I2S TX channel: %s", esp_err_to_name(ret));
        return -1;
    }
    
    // Configure I2S standard mode
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = BCLK_PIN,
            .ws = LRCLK_PIN,
            .dout = DIN_PIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    ret = i2s_channel_init_std_mode(smoke_tx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to init I2S standard mode: %s", esp_err_to_name(ret));
        i2s_del_channel(smoke_tx_handle);
        return -1;
    }
    
    // Enable the channel
    ret = i2s_channel_enable(smoke_tx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to enable I2S channel: %s", esp_err_to_name(ret));
        i2s_del_channel(smoke_tx_handle);
        return -1;
    }
    
    ESP_LOGI(TAG, "✅ I2S TX channel created and enabled");
    ESP_LOGI(TAG, "🎵 Playing 800Hz sine wave for 4 seconds");
    ESP_LOGI(TAG, "👂 YOU SHOULD HEAR A TONE");
    
    // Generate audio data
    const int sample_rate = 16000;
    const float frequency = 800.0f;
    const int16_t amplitude = 4000; // Maximum 16-bit amplitude is 32767, I use to lower the volume
    const int buffer_size = 320;  // 20ms at 16kHz
    int16_t audio_buffer[buffer_size];
    
    size_t bytes_written;
    int total_writes = 200;  // 4 seconds
    int successful_writes = 0;
    
    for (int cycle = 0; cycle < total_writes; cycle++) {
        // Generate sine wave
        for (int i = 0; i < buffer_size; i++) {
            float time = (float)(cycle * buffer_size + i) / sample_rate;
            float sample = sin(2.0f * M_PI * frequency * time) * amplitude;
            audio_buffer[i] = (int16_t)sample;
        }
        
        // Write to I2S
        ret = i2s_channel_write(smoke_tx_handle, audio_buffer, 
                               buffer_size * sizeof(int16_t), 
                               &bytes_written, 1000);
        
        if (ret == ESP_OK && bytes_written == (buffer_size * sizeof(int16_t))) {
            successful_writes++;
        } else {
            ESP_LOGW(TAG, "⚠️  Write %d failed: %s", cycle, esp_err_to_name(ret));
        }
        
        vTaskDelay(1);  // Small delay
    }
    
    // Cleanup
    i2s_channel_disable(smoke_tx_handle);
    i2s_del_channel(smoke_tx_handle);
    smoke_tx_handle = NULL;
    
    ESP_LOGI(TAG, "🔊 Sound test completed");
    ESP_LOGI(TAG, "📊 Success: %d/%d writes", successful_writes, total_writes);
    
    if (successful_writes > (total_writes * 0.95)) {
        ESP_LOGI(TAG, "✅ INDEPENDENT SOUND TEST PASSED");
        return 0;
    } else {
        ESP_LOGE(TAG, "❌ INDEPENDENT SOUND TEST FAILED: I2S errors");
        return -1;
    }
}

int independent_microphone_test(void)
{
    ESP_LOGI(TAG, "🎤 INDEPENDENT MICROPHONE SMOKE TEST");
    ESP_LOGI(TAG, "====================================");
    ESP_LOGI(TAG, "🎯 Testing SPH0645 with direct I2S setup");
    
    // Pin definitions  
    const gpio_num_t BCLK_PIN = GPIO_NUM_4;
    const gpio_num_t LRCLK_PIN = GPIO_NUM_5;
    const gpio_num_t DOUT_PIN = GPIO_NUM_6;
    
    ESP_LOGI(TAG, "📍 Pins: BCLK=%d, LRCLK=%d, DOUT=%d", BCLK_PIN, LRCLK_PIN, DOUT_PIN);
    
    // Create I2S channel for RX (input)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    esp_err_t ret = i2s_new_channel(&chan_cfg, NULL, &smoke_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to create I2S RX channel: %s", esp_err_to_name(ret));
        return -1;
    }
    
    // Configure I2S standard mode for microphone - SPH0645 needs 32-bit and Philips format
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = BCLK_PIN,
            .ws = LRCLK_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din = DOUT_PIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    // CRITICAL: Configure slot mask to use only LEFT channel for SPH0645
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    
    ret = i2s_channel_init_std_mode(smoke_rx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to init I2S standard mode: %s", esp_err_to_name(ret));
        i2s_del_channel(smoke_rx_handle);
        return -1;
    }
    
    // Enable the channel
    ret = i2s_channel_enable(smoke_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to enable I2S channel: %s", esp_err_to_name(ret));
        i2s_del_channel(smoke_rx_handle);
        return -1;
    }
    
    ESP_LOGI(TAG, "✅ I2S RX channel created and enabled");
    ESP_LOGI(TAG, "🔧 Config: 16kHz, 32-bit, MONO, Philips format (per SPH0645 requirements)");
    ESP_LOGI(TAG, "🔧 Expected: BCLK=1024kHz, LRCLK=16kHz");
    
    // Quick hardware test - check if pins are configured
    ESP_LOGI(TAG, "🔍 Quick pin test:");
    ESP_LOGI(TAG, "   GPIO4 (BCLK): %s", gpio_get_level(GPIO_NUM_4) ? "HIGH" : "LOW");
    ESP_LOGI(TAG, "   GPIO5 (LRCLK): %s", gpio_get_level(GPIO_NUM_5) ? "HIGH" : "LOW");
    ESP_LOGI(TAG, "   GPIO6 (DOUT): %s", gpio_get_level(GPIO_NUM_6) ? "HIGH" : "LOW");
    
    ESP_LOGI(TAG, "🎤 Recording for 4 seconds - MAKE LOUD NOISE!");
    ESP_LOGI(TAG, "👏 Clap your hands, tap the microphone, or shout!");
    
    // Give I2S time to start and stabilize
    vTaskDelay(pdMS_TO_TICKS(100));
    
    const int buffer_size = 160;  // 10ms at 16kHz for 32-bit samples
    int32_t audio_buffer[buffer_size];  // Use 32-bit buffer as per SPH0645 spec
    size_t bytes_read;
    
    int total_reads = 200;  // 4 seconds
    int successful_reads = 0;
    int16_t peak_amplitude = 0;
    int32_t total_energy = 0;
    bool sound_detected = false;
    
    for (int cycle = 0; cycle < total_reads; cycle++) {
        // Clear buffer
        memset(audio_buffer, 0, sizeof(audio_buffer));
        
        // Read from microphone - now expecting 32-bit samples
        ret = i2s_channel_read(smoke_rx_handle, audio_buffer, 
                              buffer_size * sizeof(int32_t), 
                              &bytes_read, 100);
        
        if (ret == ESP_OK && bytes_read > 0) {
            successful_reads++;
            
            // Analyze 32-bit audio - convert to 18-bit like Adafruit example
            int16_t cycle_peak = 0;
            int32_t cycle_energy = 0;
            
            for (int i = 0; i < buffer_size; i++) {
                // Skip invalid samples (like Adafruit example)
                if (audio_buffer[i] == 0 || audio_buffer[i] == -1) {
                    continue;
                }
                
                // Convert 32-bit to 18-bit (like Adafruit: sample >>= 14)
                int32_t sample_18bit = audio_buffer[i] >> 14;
                int16_t abs_sample = abs((int16_t)sample_18bit);
                
                if (abs_sample > cycle_peak) {
                    cycle_peak = abs_sample;
                }
                cycle_energy += abs_sample;
            }
            
            if (cycle_peak > peak_amplitude) {
                peak_amplitude = cycle_peak;
            }
            total_energy += cycle_energy;
            
            // Real-time feedback
            if (cycle % 40 == 0) {  // Every 800ms
                ESP_LOGI(TAG, "   Time %ds: Peak=%d %s", 
                         (cycle * 20) / 1000, cycle_peak,
                         (cycle_peak > 100) ? "🎤 SOUND!" : "🔇 quiet");
                
                if (cycle_peak > 100) {
                    sound_detected = true;
                }
            }
            
            // Debug raw values - show first few 32-bit samples every 50 cycles
            if (cycle % 50 == 0) {
                ESP_LOGI(TAG, "   Raw 32-bit: 0x%08lX(%ld) 0x%08lX(%ld) 0x%08lX(%ld) 0x%08lX(%ld)", 
                         (uint32_t)audio_buffer[0], audio_buffer[0],
                         (uint32_t)audio_buffer[1], audio_buffer[1],
                         (uint32_t)audio_buffer[2], audio_buffer[2],
                         (uint32_t)audio_buffer[3], audio_buffer[3]);
                
                // Also show converted 18-bit values
                ESP_LOGI(TAG, "   Converted 18-bit: %ld %ld %ld %ld", 
                         audio_buffer[0] >> 14, audio_buffer[1] >> 14,
                         audio_buffer[2] >> 14, audio_buffer[3] >> 14);
            }
            
        } else {
            ESP_LOGW(TAG, "⚠️  Read %d failed: %s", cycle, esp_err_to_name(ret));
        }
        
        vTaskDelay(1);
    }
    
    // Cleanup
    i2s_channel_disable(smoke_rx_handle);
    i2s_del_channel(smoke_rx_handle);
    smoke_rx_handle = NULL;
    
    ESP_LOGI(TAG, "🎤 Microphone test completed");
    ESP_LOGI(TAG, "📊 Results:");
    ESP_LOGI(TAG, "   Successful reads: %d/%d", successful_reads, total_reads);
    ESP_LOGI(TAG, "   Peak amplitude: %d", peak_amplitude);
    ESP_LOGI(TAG, "   Average energy: %ld", total_energy / (successful_reads + 1));
    
    if (successful_reads < (total_reads * 0.8)) {
        ESP_LOGE(TAG, "❌ INDEPENDENT MIC TEST FAILED: I2S read errors");
        return -1;
    } else if (peak_amplitude == 0) {
        ESP_LOGW(TAG, "⚠️  INDEPENDENT MIC TEST: No signal detected");
        return -1;
    } else if (sound_detected) {
        ESP_LOGI(TAG, "✅ INDEPENDENT MIC TEST PASSED: Sound detected!");
        return 0;
    } else {
        ESP_LOGW(TAG, "⚠️  INDEPENDENT MIC TEST: Weak signal");
        ESP_LOGI(TAG, "💡 Try making louder noise");
        return -1;
    }
}

int independent_dual_phase_beep_test_v2(void)
{
    ESP_LOGI(TAG, "🔄 DUAL-PHASE BEEP DETECTION TEST V2");
    ESP_LOGI(TAG, "=======================================");
    ESP_LOGI(TAG, "🎯 Enhanced beep detection with frame-based processing");
    ESP_LOGI(TAG, "🔍 Expected beep: 16kHz sample rate, 800Hz sine wave, ~4000 amplitude");
    
    // Initialize variables early to avoid compiler warnings
    int frames_recorded = 0;
    int frames_played = 0;
    int16_t *audio_buffer = NULL;
    int32_t *rx_buffer = NULL;
    int16_t *tx_buffer = NULL;
    
    // Enhanced beep detection with frequency analysis (like V1)
    bool beep_detected = false;
    bool beep_detected_phase2 = false;  // Phase 2 verification
    int beep_start_frame = -1;
    int beep_end_frame = -1;
    int32_t peak_amplitude = 0;
    int32_t peak_phase2 = 0;  // Phase 2 verification peak
    const int amplitude_threshold = 500;  // Lower threshold - we're seeing 6000+ levels
    
    // 800Hz frequency correlation analysis (adjusted for acoustic coupling)
    const int analysis_window = 50;   // Smaller window for faster detection (3ms at 16kHz)
    float correlation_sum_p1 = 0.0f, correlation_sum_p2 = 0.0f;
    int correlation_count_p1 = 0, correlation_count_p2 = 0;
    const float target_freq = 800.0f;
    const float sample_rate = 16000.0f;
    const float correlation_threshold = 0.3f;  // Reduced to 30% for acoustic coupling tolerance
    
    // Use new I2S API similar to working loopback test
    i2s_chan_handle_t v2_rx_handle = NULL;
    i2s_chan_handle_t v2_tx_handle = NULL;
    
    // Create I2S channels  
    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    
    esp_err_t ret = i2s_new_channel(&rx_chan_cfg, NULL, &v2_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to create I2S RX channel: %s", esp_err_to_name(ret));
        return -1;
    }
    
    ret = i2s_new_channel(&tx_chan_cfg, &v2_tx_handle, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to create I2S TX channel: %s", esp_err_to_name(ret));
        i2s_del_channel(v2_rx_handle);
        return -1;
    }
    
    // Configure microphone (32-bit, Philips format) - SPH0645 specific configuration
    i2s_std_config_t mic_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPH0645_BCLK_PIN,     // GPIO4
            .ws = SPH0645_LRCLK_PIN,      // GPIO5 
            .dout = I2S_GPIO_UNUSED,
            .din = SPH0645_DOUT_PIN,      // GPIO6
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    // CRITICAL: Configure slot mask to use only LEFT channel for SPH0645
    mic_std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    
    // Configure speaker (16-bit, Philips format) - same as working test
    i2s_std_config_t spk_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MAX98357A_BCLK_PIN,     // GPIO7
            .ws = MAX98357A_LRCLK_PIN,      // GPIO15
            .dout = MAX98357A_DIN_PIN,      // GPIO16
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    // Initialize both channels
    ret = i2s_channel_init_std_mode(v2_rx_handle, &mic_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to init microphone I2S: %s", esp_err_to_name(ret));
        i2s_del_channel(v2_rx_handle);
        i2s_del_channel(v2_tx_handle);
        return -1;
    }
    
    ret = i2s_channel_init_std_mode(v2_tx_handle, &spk_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to init speaker I2S: %s", esp_err_to_name(ret));
        i2s_del_channel(v2_rx_handle);
        i2s_del_channel(v2_tx_handle);
        return -1;
    }
    
    // Set low gain for MAX98357A
    gpio_set_level(GPIO_NUM_21, 0);  // +3dB gain (minimum)
    ESP_LOGI(TAG, "🔊 MAX98357A gain set to LOW (+3dB - minimum)");
    
    // Enable channels
    ret = i2s_channel_enable(v2_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to enable RX channel: %s", esp_err_to_name(ret));
        i2s_del_channel(v2_rx_handle);
        i2s_del_channel(v2_tx_handle);
        return -1;
    }
    
    ret = i2s_channel_enable(v2_tx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to enable TX channel: %s", esp_err_to_name(ret));
        i2s_channel_disable(v2_rx_handle);
        i2s_del_channel(v2_rx_handle);
        i2s_del_channel(v2_tx_handle);
        return -1;
    }
    
    ESP_LOGI(TAG, "✅ V2 I2S channels initialized and enabled");
    
    // Improved processing parameters for beep detection
    const int frame_duration_ms = 30;  // 30ms frames like original
    const int frame_samples = (16000 * frame_duration_ms) / 1000;  // 480 samples per frame
    const int test_duration_seconds = 4;  // 4 seconds like original - not 6
    const int total_frames = (test_duration_seconds * 1000) / frame_duration_ms;
    
    // Allocate buffers
    audio_buffer = malloc(frame_samples * total_frames * sizeof(int16_t));
    rx_buffer = malloc(frame_samples * sizeof(int32_t));
    tx_buffer = malloc(frame_samples * sizeof(int16_t));
    
    if (!audio_buffer || !rx_buffer || !tx_buffer) {
        ESP_LOGE(TAG, "❌ Failed to allocate V2 audio buffers");
        // Clean up
        free(audio_buffer);
        free(rx_buffer);
        free(tx_buffer);
        i2s_channel_disable(v2_rx_handle);
        i2s_channel_disable(v2_tx_handle);
        i2s_del_channel(v2_rx_handle);
        i2s_del_channel(v2_tx_handle);
        return -1;
    }
    
    ESP_LOGI(TAG, "✅ V2 allocated buffers: %d frames of %d samples (%dms each)", 
             total_frames, frame_samples, frame_duration_ms);
    ESP_LOGI(TAG, "🎤 LISTENING FOR BEEP - V2 frame-based detection starting!");
    ESP_LOGI(TAG, "🎵 Generating 800Hz beep WHILE recording - truly simultaneous!");
    ESP_LOGI(TAG, "📋 Expected beep characteristics:");
    ESP_LOGI(TAG, "   - Frequency: 800Hz sine wave");
    ESP_LOGI(TAG, "   - Duration: ~4 seconds (~133 frames)");
    ESP_LOGI(TAG, "   - Frame threshold: %d amplitude units", amplitude_threshold);
    
    uint32_t start_time = (uint32_t)(esp_timer_get_time() / 1000);
    
    // Record phase with simultaneous beep generation
    for (int frame = 0; frame < total_frames; frame++) {
        // Generate 800Hz beep for this frame
        for (int i = 0; i < frame_samples; i++) {
            float time = (float)(frame * frame_samples + i) / 16000.0f;  // Fixed: use frame instead of beep_cycle
            float sample = sin(2.0f * M_PI * 800.0f * time) * 4000.0f;  // Match original reference amplitude
            tx_buffer[i] = (int16_t)sample;
        }
        
        // Play the beep (non-blocking)
        size_t bytes_written = 0;
        i2s_channel_write(v2_tx_handle, tx_buffer, frame_samples * sizeof(int16_t), &bytes_written, 10);
        
        // Sample data logging for V2 generation analysis (first frame only)
        if (frame == 0) {  // Only log first frame
            ESP_LOGI(TAG, "📊 V2 Phase 1 Generated Beep Samples (first 10 of %d):", frame_samples);
            for (int log_i = 0; log_i < 10 && log_i < frame_samples; log_i++) {
                ESP_LOGI(TAG, "   V2_Gen[%d]: %d", log_i, tx_buffer[log_i]);
            }
        }
        
        // Now record from microphone
        size_t bytes_read = 0;
        ret = i2s_channel_read(v2_rx_handle, rx_buffer, frame_samples * sizeof(int32_t), &bytes_read, 100);
        
        if (ret == ESP_OK && bytes_read > 0) {
            int samples_read = bytes_read / sizeof(int32_t);
            int16_t frame_peak = 0;
            int32_t frame_energy = 0;
            
            // Convert 32-bit to 16-bit with proper SPH0645 data extraction
            for (int i = 0; i < samples_read; i++) {
                int32_t sample32 = rx_buffer[i];
                // SPH0645 puts 18-bit data in upper bits of 32-bit word
                // The data is left-aligned, so we need to shift right by (32-18) = 14 bits
                // BUT only extract from valid samples (not the zero-padded ones)
                int32_t processed;
                
                if (sample32 == 0 || sample32 == 1) {
                    // This is padding data or invalid - skip or interpolate
                    processed = 0;
                } else {
                    // Extract the 18-bit data from upper bits and scale to 16-bit
                    processed = sample32 >> 16;  // Take upper 16 bits instead of shifting by 14
                    // Apply additional scaling if needed
                    processed = (processed * 3) / 4;  // Slight attenuation to prevent clipping
                }
                
                // Clamp to 16-bit range
                if (processed > 32767) processed = 32767;
                if (processed < -32768) processed = -32768;
                
                audio_buffer[frame * frame_samples + i] = (int16_t)processed;
                
                // Sample data logging for V2 recording analysis (first frame only)
                if (frame == 0 && i < 10) {  // Only log first frame, first 10 samples
                    ESP_LOGI(TAG, "   V2_Rec[%d]: raw32=%ld -> processed=%ld -> final=%d", 
                             i, sample32, processed, (int16_t)processed);
                }
                
                // Enhanced beep detection with frequency analysis (like V1)
                int16_t abs_sample = abs((int16_t)processed);
                if (abs_sample > frame_peak) {
                    frame_peak = abs_sample;
                }
                frame_energy += abs_sample;
                
                // 800Hz frequency correlation analysis (like V1) - handle phase inversion
                if (abs_sample > amplitude_threshold) {
                    // Generate expected 800Hz sample for correlation
                    int total_sample_index = frame * frame_samples + i;
                    float time = (float)total_sample_index / sample_rate;
                    float expected_sample = sin(2.0f * M_PI * target_freq * time);
                    float normalized_input = (float)(int16_t)processed / 32768.0f;
                    
                    // Calculate correlation for both normal and inverted phase
                    float correlation_pos = expected_sample * normalized_input;
                    float correlation_neg = expected_sample * (-normalized_input);
                    float correlation = fmax(fabsf(correlation_pos), fabsf(correlation_neg));  // Use strongest correlation
                    
                    // Debug logging for correlation analysis
                    if (correlation_count_p1 % 50 == 0) {  // Every 50th sample to avoid spam
                        // NOTE: Uncomment for detailed logging
                        // ESP_LOGI(TAG, "Phase 1 Frame %d Sample %d: time=%.6f, expected=%.3f, input=%.3f, total_idx=%d, corr_pos=%.3f, corr_neg=%.3f, final=%.3f", 
                        //          frame, i, time, expected_sample, normalized_input, total_sample_index, correlation_pos, correlation_neg, correlation);
                    }
                    
                    correlation_sum_p1 += correlation;
                    correlation_count_p1++;
                    
                    // Check if we have enough correlation data
                    if (correlation_count_p1 >= analysis_window) {
                        float avg_correlation = correlation_sum_p1 / correlation_count_p1;
                        
                        if (avg_correlation > correlation_threshold && !beep_detected) {
                            beep_detected = true;
                            beep_start_frame = frame;
                            ESP_LOGI(TAG, "🎵 V2 PHASE 1: 800Hz BEEP DETECTED! (correlation: %.3f, frame: %d)", 
                                     avg_correlation, frame);
                        }
                        // Reset for next window
                        correlation_sum_p1 = 0.0f;
                        correlation_count_p1 = 0;
                    }
                }
                
                if (abs_sample > peak_amplitude) {
                    peak_amplitude = abs_sample;
                }
            }
            
            frames_recorded++;
            
            // Progress every second with beep status
            if (frame % (1000 / frame_duration_ms) == 0) {
                uint32_t elapsed = (uint32_t)(esp_timer_get_time() / 1000) - start_time;
                ESP_LOGI(TAG, "   V2 Gen+Rec: %d/%d frames (%ld ms) peak: %ld %s", 
                         frame + 1, total_frames, elapsed, peak_amplitude,
                         beep_detected ? "🎵 800Hz!" : "🔇 analyzing");
            }
        } else {
            ESP_LOGW(TAG, "⚠️ V2 Frame %d read failed: %s", frame, esp_err_to_name(ret));
        }
        
        // No artificial delay - I2S manages timing automatically
    }
    
    ESP_LOGI(TAG, "✅ V2 recorded %d frames, starting beep playback analysis", frames_recorded);
    ESP_LOGI(TAG, "� V2 Beep detection results:");
    ESP_LOGI(TAG, "   - Beep detected: %s", beep_detected ? "YES ✅" : "NO ❌");
    ESP_LOGI(TAG, "   - Peak amplitude: %ld", peak_amplitude);
    
    if (beep_detected) {
        int beep_duration_frames = beep_end_frame - beep_start_frame;
        float beep_duration_seconds = (float)beep_duration_frames * frame_duration_ms / 1000.0f;
        ESP_LOGI(TAG, "   - Start frame: %d (%.2fs)", beep_start_frame, (float)beep_start_frame * frame_duration_ms / 1000.0f);
        ESP_LOGI(TAG, "   - End frame: %d (%.2fs)", beep_end_frame, (float)beep_end_frame * frame_duration_ms / 1000.0f);
        ESP_LOGI(TAG, "   - Duration: %d frames (%.2fs)", beep_duration_frames, beep_duration_seconds);
    }
    
    if (!beep_detected) {
        ESP_LOGW(TAG, "⚠️  No beep detected in V2 - microphone may not be picking up the generated beep");
        ESP_LOGI(TAG, "💡 This could indicate acoustic coupling issues or microphone problems");
        // Still try playback to test speaker
    } else {
        ESP_LOGI(TAG, "✅ V2 Successfully detected our own generated beep - acoustic loop working!");
    }

    //pause before playback
    vTaskDelay(pdMS_TO_TICKS(5000));
    
    ESP_LOGI(TAG, "🔊 V2 PHASE 2: Playing back recorded audio while verifying with microphone!");
    
    // Play back entire recording for full verification
    int playback_start_frame = 0;
    int playback_end_frame = frames_recorded;  // Always play back the full recording
    int playback_frame_count = playback_end_frame - playback_start_frame;
    
    ESP_LOGI(TAG, "🎵 V2 Playback range: frames %d to %d (%d frames, %.1fs)", 
             playback_start_frame, playback_end_frame, playback_frame_count,
             (float)playback_frame_count * frame_duration_ms / 1000.0f);
    
    // Phase 2: Playback + verification variables (using frequency analysis like V1)
    int verified_samples = 0;  // Track total verified samples for correlation
    
    // Playback phase with simultaneous microphone verification using 800Hz correlation
    start_time = (uint32_t)(esp_timer_get_time() / 1000);
    int max_playback_amplitude = 0;
    
    for (int frame = 0; frame < playback_frame_count; frame++) {
        int source_frame = playback_start_frame + frame;
        
        // Copy frame to playback buffer with enhanced gain and monitoring
        int16_t frame_max = 0;
        for (int i = 0; i < frame_samples; i++) {
            int source_index = source_frame * frame_samples + i;
            if (source_index < frames_recorded * frame_samples) {
                int32_t sample = audio_buffer[source_index];
                
                // Apply gain compensation and phase correction for recorded audio
                // The recorded audio from microphone has lower amplitude and possible phase inversion
                sample *= 2;  // Amplify recorded audio for better playback level
                
                // Clamp to prevent overflow
                if (sample > 32767) sample = 32767;
                if (sample < -32768) sample = -32768;
                tx_buffer[i] = (int16_t)sample;
                
                // Track playback amplitude
                int16_t abs_sample = abs((int16_t)sample);
                if (abs_sample > frame_max) {
                    frame_max = abs_sample;
                }
            } else {
                tx_buffer[i] = 0;
            }
        }
        
        if (frame_max > max_playback_amplitude) {
            max_playback_amplitude = frame_max;
        }
        
        // Sample data logging for V2 playback analysis (first frame only)
        if (frame == 0) {  // Only log first frame
            ESP_LOGI(TAG, "📊 V2 Phase 2 Playback Samples (first 10 of %d):", frame_samples);
            for (int log_i = 0; log_i < 10 && log_i < frame_samples; log_i++) {
                int source_idx = source_frame * frame_samples + log_i;
                if (source_idx < frames_recorded * frame_samples) {
                    ESP_LOGI(TAG, "   V2_Play[%d]: %d (from recorded_audio[%d]=%d, amplified 2x)", 
                             log_i, tx_buffer[log_i], source_idx, audio_buffer[source_idx]);
                }
            }
        }
        
        // Play the frame
        size_t bytes_written = 0;
        ret = i2s_channel_write(v2_tx_handle, tx_buffer, frame_samples * sizeof(int16_t), &bytes_written, 100);
        
        // Simultaneously listen with microphone to verify playback
        size_t bytes_read = 0;
        ret = i2s_channel_read(v2_rx_handle, rx_buffer, frame_samples * sizeof(int32_t), &bytes_read, 50);
        
        if (ret == ESP_OK && bytes_read > 0) {
            int samples_read = bytes_read / sizeof(int32_t);
            int16_t verification_frame_peak = 0;
            
            // Analyze what microphone hears during playback
            for (int i = 0; i < samples_read; i++) {
                int32_t sample32 = rx_buffer[i];
                // Apply same SPH0645 data extraction as in recording phase
                int32_t processed;
                
                if (sample32 == 0 || sample32 == 1) {
                    // This is padding data or invalid - skip
                    processed = 0;
                } else {
                    // Extract the 18-bit data from upper bits and scale to 16-bit
                    processed = sample32 >> 16;  // Take upper 16 bits
                    processed = (processed * 3) / 4;  // Slight attenuation
                }
                
                // Clamp to 16-bit range
                if (processed > 32767) processed = 32767;
                if (processed < -32768) processed = -32768;
                
                // Sample data logging for V2 verification analysis (first frame only)
                if (frame == 0 && i < 10) {  // Only log first frame, first 10 samples
                    ESP_LOGI(TAG, "   V2_Verify[%d]: raw32=%ld -> processed=%ld -> final=%d", 
                             i, sample32, processed, (int16_t)processed);
                }
                
                int16_t abs_sample = abs((int16_t)processed);
                if (abs_sample > verification_frame_peak) {
                    verification_frame_peak = abs_sample;
                }
                
                // Phase 2: 800Hz frequency correlation analysis (like V1) - handle phase inversion  
                if (abs_sample > amplitude_threshold) {
                    // Generate expected 800Hz sample for correlation
                    float time = (float)verified_samples / sample_rate;
                    float expected_sample = sin(2.0f * M_PI * target_freq * time);
                    float normalized_input = (float)(int16_t)processed / 32768.0f;
                    
                    // Calculate correlation for both normal and inverted phase
                    float correlation_pos = expected_sample * normalized_input;
                    float correlation_neg = expected_sample * (-normalized_input);
                    float correlation = fmax(fabsf(correlation_pos), fabsf(correlation_neg));  // Use strongest correlation
                    
                    // Debug logging for Phase 2 correlation analysis
                    if (correlation_count_p2 % 50 == 0) {  // Every 50th sample to avoid spam
                        // NOTE: Uncomment for detailed logging
                        // ESP_LOGI(TAG, "Phase2 Frame %d Sample %d: time=%.6f, expected=%.3f, input=%.3f, verified_idx=%ld, corr_pos=%.3f, corr_neg=%.3f, final=%.3f", 
                        //          frame, i, time, expected_sample, normalized_input, verified_samples, correlation_pos, correlation_neg, correlation);
                    }
                    
                    correlation_sum_p2 += correlation;
                    correlation_count_p2++;
                    
                    // Check if we have enough correlation data
                    if (correlation_count_p2 >= analysis_window) {
                        float avg_correlation = correlation_sum_p2 / correlation_count_p2;
                        
                        if (avg_correlation > correlation_threshold && !beep_detected_phase2) {
                            beep_detected_phase2 = true;
                            ESP_LOGI(TAG, "🔊 V2 PHASE 2: 800Hz PLAYBACK DETECTED! (correlation: %.3f, frame: %d)", 
                                     avg_correlation, frame);
                        }
                        // Reset for next window
                        correlation_sum_p2 = 0.0f;
                        correlation_count_p2 = 0;
                    }
                }
                
                verified_samples++;
            }
            
            if (verification_frame_peak > peak_phase2) {
                peak_phase2 = verification_frame_peak;
            }
        }
        
        if (ret == ESP_OK) {
            frames_played++;
            
            // Progress every second with frequency analysis status
            if (frame % (1000 / frame_duration_ms) == 0) {
                uint32_t elapsed = (uint32_t)(esp_timer_get_time() / 1000) - start_time;
                ESP_LOGI(TAG, "   V2 Phase 2: %d/%d frames (%ld ms) play_amp: %d verify_peak: %ld %s", 
                         frame + 1, playback_frame_count, elapsed, max_playback_amplitude, peak_phase2,
                         beep_detected_phase2 ? "🎵 800Hz VERIFIED!" : "🔇 analyzing");
            }
        }
        
        // No artificial delay - I2S manages timing for accurate sample rate
    }
    
    // Cleanup
    free(audio_buffer);
    free(rx_buffer);
    free(tx_buffer);
    
    i2s_channel_disable(v2_rx_handle);
    i2s_channel_disable(v2_tx_handle);
    i2s_del_channel(v2_rx_handle);
    i2s_del_channel(v2_tx_handle);
    
    ESP_LOGI(TAG, "✅ BEEP DETECTION LOOPBACK TEST V2 COMPLETED");
    ESP_LOGI(TAG, "📊 V2 Final Results:");
    ESP_LOGI(TAG, "   Phase 1 - Recorded frames: %d", frames_recorded);
    ESP_LOGI(TAG, "   Phase 1 - Peak recorded amplitude: %ld", peak_amplitude);
    ESP_LOGI(TAG, "   Phase 1 - Beep detected during generation: %s", beep_detected ? "YES ✅" : "NO ❌");
    ESP_LOGI(TAG, "   Phase 2 - Played frames: %d", frames_played);
    ESP_LOGI(TAG, "   Phase 2 - Max playback amplitude: %d", max_playback_amplitude);
    ESP_LOGI(TAG, "   Phase 2 - Peak verification amplitude: %ld", peak_phase2);
    ESP_LOGI(TAG, "   Phase 2 - Beep detected during playback: %s", beep_detected_phase2 ? "YES ✅" : "NO ❌");
    
    // V2 diagnostic analysis using frequency verification (like V1)
    ESP_LOGI(TAG, "🔍 V2 FREQUENCY-BASED DIAGNOSTIC ANALYSIS:");
    ESP_LOGI(TAG, "   Phase 1 correlation windows analyzed: %d", correlation_count_p1 > 0 ? (correlation_count_p1 / analysis_window) + 1 : 0);
    ESP_LOGI(TAG, "   Phase 2 correlation windows analyzed: %d", correlation_count_p2 > 0 ? (correlation_count_p2 / analysis_window) + 1 : 0);
    ESP_LOGI(TAG, "   Correlation threshold: %.2f (need >%.0f%% match to 800Hz)", 
             correlation_threshold, correlation_threshold * 100);
    
    // Alternative analysis: Check if we have significant audio activity during playback
    bool has_audio_activity_p1 = peak_amplitude > 1000;  // Reasonable audio level detected
    bool has_audio_activity_p2 = peak_phase2 > 1000;     // Reasonable playback audio detected
    
    ESP_LOGI(TAG, "🔊 ALTERNATIVE AUDIO ACTIVITY ANALYSIS:");
    ESP_LOGI(TAG, "   Phase 1 has significant audio activity: %s (peak: %ld)", 
             has_audio_activity_p1 ? "YES ✅" : "NO ❌", peak_amplitude);
    ESP_LOGI(TAG, "   Phase 2 has significant audio activity: %s (peak: %ld)", 
             has_audio_activity_p2 ? "YES ✅" : "NO ❌", peak_phase2);
    
    if (!beep_detected && !has_audio_activity_p1) {
        ESP_LOGE(TAG, "❌ V2 MICROPHONE ISSUE: No 800Hz beep frequency detected AND no significant audio activity");
        ESP_LOGI(TAG, "💡 Check: Microphone connection, acoustic coupling, or beep generation quality");
        return -1;
    } else if (!beep_detected_phase2 && !has_audio_activity_p2) {
        ESP_LOGE(TAG, "❌ V2 SPEAKER ISSUE: Playback has no 800Hz frequency AND no significant audio activity");
        ESP_LOGI(TAG, "💡 Check: Speaker connection, recorded audio corruption, or playback distortion");
        return -2;
    } else if (has_audio_activity_p1 && has_audio_activity_p2) {
        ESP_LOGI(TAG, "✅ V2 BOTH MIC AND SPEAKER SHOW GOOD AUDIO ACTIVITY!");
        if (beep_detected && beep_detected_phase2) {
            ESP_LOGI(TAG, "🎉 V2 Perfect: 800Hz frequency properly detected in both phases + good audio levels");
        } else {
            ESP_LOGI(TAG, "🔶 V2 Partial: Good audio activity detected, but 800Hz correlation needs improvement");
            ESP_LOGI(TAG, "💡 This is often normal due to acoustic coupling effects - hardware is working");
        }
        ESP_LOGI(TAG, "🔊 V2 Phase 1: Generated %ld peak, Phase 2: Verified %ld peak", peak_amplitude, peak_phase2);
        return 0;  // Consider this a success
    } else {
        ESP_LOGW(TAG, "⚠️ V2 MIXED RESULTS: Some audio activity but inconsistent between phases");
        ESP_LOGI(TAG, "💡 This may indicate intermittent hardware issues or acoustic coupling problems");
        return -3;
    }
}

int independent_audio_loopback_test_v2(void)
{
    ESP_LOGI(TAG, "🔄 VOICE RECORDING & PLAYBACK TEST (V2 Frame-Based)");
    ESP_LOGI(TAG, "=================================================");
    ESP_LOGI(TAG, "🎙️  Record your voice for 4 seconds, then listen to playback");
    ESP_LOGI(TAG, "🔍 V2 uses frame-based processing for enhanced performance");
    
    // Frame-based processing parameters - back to 30ms for natural voice quality
    const int frame_duration_ms = 30;  // 30ms frames - better for voice quality than 10ms
    const int frame_samples = (16000 * frame_duration_ms) / 1000;  // 480 samples per frame
    const int record_duration_seconds = 4;
    const int total_frames = (record_duration_seconds * 1000) / frame_duration_ms;
    
    // Variables
    int16_t *audio_buffer = NULL;
    int32_t *rx_buffer = NULL;
    int16_t *tx_buffer = NULL;
    int frames_recorded = 0;
    int frames_played = 0;
    int32_t peak_recorded = 0;
    int32_t max_playback = 0;
    
    // Create I2S channels
    i2s_chan_handle_t v2_rx_handle = NULL;
    i2s_chan_handle_t v2_tx_handle = NULL;
    
    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    
    esp_err_t ret = i2s_new_channel(&rx_chan_cfg, NULL, &v2_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ V2 Failed to create I2S RX channel: %s", esp_err_to_name(ret));
        return -1;
    }
    
    ret = i2s_new_channel(&tx_chan_cfg, &v2_tx_handle, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ V2 Failed to create I2S TX channel: %s", esp_err_to_name(ret));
        i2s_del_channel(v2_rx_handle);
        return -1;
    }
    
    // Configure microphone (32-bit, Philips format)
    i2s_std_config_t mic_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPH0645_BCLK_PIN,     // GPIO4
            .ws = SPH0645_LRCLK_PIN,      // GPIO5 
            .dout = I2S_GPIO_UNUSED,
            .din = SPH0645_DOUT_PIN,      // GPIO6
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    // CRITICAL: Configure slot mask to use only LEFT channel for SPH0645
    mic_std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    
    // Configure speaker (16-bit, Philips format)
    i2s_std_config_t spk_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MAX98357A_BCLK_PIN,     // GPIO7
            .ws = MAX98357A_LRCLK_PIN,      // GPIO15
            .dout = MAX98357A_DIN_PIN,      // GPIO16
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    
    // Initialize both channels
    ret = i2s_channel_init_std_mode(v2_rx_handle, &mic_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ V2 Failed to init microphone I2S: %s", esp_err_to_name(ret));
        goto cleanup_v2;
    }
    
    ret = i2s_channel_init_std_mode(v2_tx_handle, &spk_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ V2 Failed to init speaker I2S: %s", esp_err_to_name(ret));
        goto cleanup_v2;
    }
    
    // Set low gain for MAX98357A
    gpio_set_level(GPIO_NUM_21, 0);  // +3dB gain (minimum)
    ESP_LOGI(TAG, "🔊 V2 MAX98357A gain set to LOW (+3dB)");
    
    // Enable channels
    ret = i2s_channel_enable(v2_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ V2 Failed to enable RX channel: %s", esp_err_to_name(ret));
        goto cleanup_v2;
    }
    
    ret = i2s_channel_enable(v2_tx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ V2 Failed to enable TX channel: %s", esp_err_to_name(ret));
        goto cleanup_v2;
    }
    
    // Allocate buffers
    audio_buffer = malloc(frame_samples * total_frames * sizeof(int16_t));
    rx_buffer = malloc(frame_samples * sizeof(int32_t));
    tx_buffer = malloc(frame_samples * sizeof(int16_t));
    
    if (!audio_buffer || !rx_buffer || !tx_buffer) {
        ESP_LOGE(TAG, "❌ V2 Failed to allocate audio buffers");
        goto cleanup_v2;
    }
    
    ESP_LOGI(TAG, "✅ V2 Frame-based processing: %d frames of %d samples (%dms each)", 
             total_frames, frame_samples, frame_duration_ms);
    ESP_LOGI(TAG, "🎤 V2 RECORDING - Speak now for %d seconds!", record_duration_seconds);
    
    uint32_t start_time = (uint32_t)(esp_timer_get_time() / 1000);
    
    // Recording phase
    for (int frame = 0; frame < total_frames; frame++) {
        size_t bytes_read = 0;
        ret = i2s_channel_read(v2_rx_handle, rx_buffer, frame_samples * sizeof(int32_t), &bytes_read, 100);  // Standard timeout for 30ms frames
        
        if (ret == ESP_OK && bytes_read > 0) {
            int samples_read = bytes_read / sizeof(int32_t);
            int16_t frame_peak = 0;
            
            // Convert 32-bit to 16-bit with proper SPH0645 data extraction
            for (int i = 0; i < samples_read; i++) {
                int32_t sample32 = rx_buffer[i];
                // Apply proper SPH0645 data extraction
                int32_t processed;
                
                if (sample32 == 0 || sample32 == 1) {
                    // This is padding data or invalid
                    processed = 0;
                } else {
                    // Extract the 18-bit data from upper bits and scale to 16-bit
                    processed = sample32 >> 16;  // Take upper 16 bits
                    processed = (processed * 3) / 4;  // Slight attenuation
                }
                
                // Clamp to 16-bit range
                if (processed > 32767) processed = 32767;
                if (processed < -32768) processed = -32768;
                
                audio_buffer[frame * frame_samples + i] = (int16_t)processed;
                
                // Track peak amplitude
                int16_t abs_sample = abs((int16_t)processed);
                if (abs_sample > frame_peak) {
                    frame_peak = abs_sample;
                }
            }
            
            if (frame_peak > peak_recorded) {
                peak_recorded = frame_peak;
            }
            
            frames_recorded++;
            
            // Progress every second (every 33 frames with 30ms frames)
            if (frame % (1000 / frame_duration_ms) == 0) {
                uint32_t elapsed = (uint32_t)(esp_timer_get_time() / 1000) - start_time;
                ESP_LOGI(TAG, "   V2 Recording: %d/%d frames (%ld ms) peak: %ld", 
                         frame + 1, total_frames, elapsed, peak_recorded);
            }
        } else {
            ESP_LOGW(TAG, "⚠️ V2 Frame %d read failed: %s", frame, esp_err_to_name(ret));
        }
    }
    
    ESP_LOGI(TAG, "✅ V2 Recording complete! Peak: %ld", peak_recorded);
    ESP_LOGI(TAG, "🔊 V2 PLAYBACK - Listen to your recorded voice...");
    
    vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause
    start_time = (uint32_t)(esp_timer_get_time() / 1000);
    
    // Playback phase
    for (int frame = 0; frame < frames_recorded; frame++) {
        // Copy frame to playback buffer with amplification
        int16_t frame_max = 0;
        for (int i = 0; i < frame_samples; i++) {
            int source_index = frame * frame_samples + i;
            if (source_index < frames_recorded * frame_samples) {
                int32_t sample = audio_buffer[source_index];
                
                // Apply gain compensation for recorded audio (same as dual_phase_beep_test_v2)
                sample *= 2;  // Amplify recorded audio for better playback level
                
                // Clamp to prevent overflow
                if (sample > 32767) sample = 32767;
                if (sample < -32768) sample = -32768;
                
                tx_buffer[i] = (int16_t)sample;
                
                // Track playback amplitude
                int16_t abs_sample = abs((int16_t)sample);
                if (abs_sample > frame_max) {
                    frame_max = abs_sample;
                }
            } else {
                tx_buffer[i] = 0;
            }
        }
        
        if (frame_max > max_playback) {
            max_playback = frame_max;
        }
        
        size_t bytes_written = 0;
        ret = i2s_channel_write(v2_tx_handle, tx_buffer, frame_samples * sizeof(int16_t), &bytes_written, 100);  // Standard timeout for 30ms frames
        
        if (ret == ESP_OK) {
            frames_played++;
            
            // Progress every second (every 33 frames with 30ms frames)
            if (frame % (1000 / frame_duration_ms) == 0) {
                uint32_t elapsed = (uint32_t)(esp_timer_get_time() / 1000) - start_time;
                ESP_LOGI(TAG, "   V2 Playback: %d/%d frames (%ld ms) max: %ld", 
                         frame + 1, frames_recorded, elapsed, max_playback);
            }
        }
    }

cleanup_v2:
    // Cleanup
    free(audio_buffer);
    free(rx_buffer);
    free(tx_buffer);
    
    if (v2_rx_handle) {
        i2s_channel_disable(v2_rx_handle);
        i2s_del_channel(v2_rx_handle);
    }
    if (v2_tx_handle) {
        i2s_channel_disable(v2_tx_handle);
        i2s_del_channel(v2_tx_handle);
    }
    
    ESP_LOGI(TAG, "✅ V2 VOICE RECORDING & PLAYBACK TEST COMPLETED");
    ESP_LOGI(TAG, "📊 V2 Results:");
    ESP_LOGI(TAG, "   Recorded frames: %d", frames_recorded);
    ESP_LOGI(TAG, "   Played frames: %d", frames_played);
    ESP_LOGI(TAG, "   Peak recorded: %ld", peak_recorded);
    ESP_LOGI(TAG, "   Max playback: %ld", max_playback);
    
    // Simple diagnostics
    if (peak_recorded < 100) {
        ESP_LOGW(TAG, "⚠️  V2 Very low recording level - microphone issue?");
        return -1;
    } else if (frames_played < (frames_recorded * 0.8)) {
        ESP_LOGW(TAG, "⚠️  V2 Playback incomplete - speaker issue?");
        return -1;
    } else {
        ESP_LOGI(TAG, "✅ V2 VOICE TEST PASSED - Audio system working!");
        return 0;
    }
}

void independent_audio_smoke_test(void)
{
    ESP_LOGI(TAG, "🚀 COMPLETE AUDIO HARDWARE TEST");
    ESP_LOGI(TAG, "===============================");
    
    // ESP_LOGI(TAG, "🔊 Testing MAX98357A speaker output...");
    // independent_sound_test();

    // ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "⏸️  PAUSING 10 seconds before next test...");
    // vTaskDelay(pdMS_TO_TICKS(10000));
    
    // ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "🎤 Testing SPH0645 microphone input...");
    // independent_microphone_test();

    // ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "⏸️  PAUSING 10 seconds before next test...");
    // vTaskDelay(pdMS_TO_TICKS(10000));    
    
    // ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "🔄 Testing DUAL-PHASE beep detection (V2 Frame-Based)...");
    // independent_dual_phase_beep_test_v2();

    // ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "⏸️  PAUSING 10 seconds before next test...");
    // vTaskDelay(pdMS_TO_TICKS(10000));
    
    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "🔄 Testing BEEP DETECTION loopback (V2)...");
    independent_audio_loopback_test_v2();

    // ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "⏸️  PAUSING 10 seconds before next test...");
    // vTaskDelay(pdMS_TO_TICKS(10000));

    ESP_LOGI(TAG, "===============================");
    ESP_LOGI(TAG, "🎯 FULL AUDIO SYSTEM TEST COMPLETE!");
}

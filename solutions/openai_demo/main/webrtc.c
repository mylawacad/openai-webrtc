/* OpenAI realtime communication Demo code

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include "esp_webrtc.h"
#include "media_lib_os.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_webrtc_defaults.h"
#include "esp_peer_default.h"
#include "common.h"
#include <cJSON.h>
#include "settings.h"
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include "oled_display.h"
#include "esp_jpeg_dec.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/base64.h"

#define TAG "OPENAI_APP"

#define ELEMS(a) (sizeof(a) / sizeof(a[0]))

typedef struct attribute_t attribute_t;
typedef struct class_t     class_t;
typedef enum {
    ATTRIBUTE_TYPE_NONE,
    ATTRIBUTE_TYPE_BOOL,
    ATTRIBUTE_TYPE_INT,
    ATTRIBUTE_TYPE_STRING,
    ATTRIBUTE_TYPE_PARENT,
} attribute_type_t;

struct attribute_t {
    char            *name;
    char            *desc;
    attribute_type_t type;
    union {
        bool         b_state;
        int          i_value;
        char        *s_value;
        attribute_t *attr_list;
    };
    int  attr_num;
    bool required;
    int (*control)(attribute_t *attr);
};

struct class_t {
    char        *name;
    char        *desc;
    attribute_t *attr_list;
    int          attr_num;
    class_t     *next;
};

static esp_webrtc_handle_t webrtc  = NULL;
static class_t            *classes = NULL;

// Image generation state
static bool image_generation_in_progress = false;
static esp_http_client_handle_t active_image_client = NULL;
// Tracks whether a model response is in flight, so response.cancel is only sent
// when there is something to cancel (otherwise the API returns an error)
static volatile bool response_active = false;

// Function call state
static char *current_call_id = NULL;
static char *current_function_output = NULL;

// Forward declaration
static int send_response(char *text);
static int send_function_output(const char *call_id, const char *output);
// Reports the outcome of background (async) work back into the conversation
static int image_report(const char *text);

// Helper function to set function output
static void set_function_output(const char *format, ...) {
    if (current_function_output) {
        free(current_function_output);
    }
    
    va_list args;
    va_start(args, format);
    int size = vsnprintf(NULL, 0, format, args);
    va_end(args);
    
    current_function_output = (char*)malloc(size + 1);
    if (current_function_output) {
        va_start(args, format);
        vsnprintf(current_function_output, size + 1, format, args);
        va_end(args);
    }
}

static int set_light_on_off(attribute_t *attr)
{
    printf("Light set to %s\n", attr->b_state ? "ON" : "OFF");
    return 0;
}

static int set_light_color_red(attribute_t *attr)
{
    printf("Red set to %d\n", attr->i_value);
    return 0;
}

static int set_light_color_blue(attribute_t *attr)
{
    printf("Blue set to %d\n", attr->i_value);
    return 0;
}

static int set_light_color_green(attribute_t *attr)
{
    printf("Green set to %d\n", attr->i_value);
    return 0;
}

static int set_speaker_volume(attribute_t *attr)
{
    printf("Volume set to %d\n", attr->i_value);
    return 0;
}

static int set_door_state(attribute_t *attr)
{
    printf("Door is %s\n", attr->b_state ? "Opened" : "Closed");
    return 0;
}

static int handle_display_text(attribute_t *attr)
{
    if (!attr->s_value || strlen(attr->s_value) == 0) {
        ESP_LOGE(TAG, "No text provided to display");
        send_response("Error: No text provided to display.");
        return -1;
    }
    
    ESP_LOGI(TAG, "Displaying text on OLED: %s", attr->s_value);
    
    // Display text at position (0, 0) - top-left corner
    int result = oled_display_text(attr->s_value, 0, 0);
    
    char response_msg[256];
    if (result == 0) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Successfully displayed text: %s", attr->s_value);
        ESP_LOGI(TAG, "✓ %s", response_msg);
        send_response(response_msg);
        return 0;
    } else {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to display text (code %d)", result);
        ESP_LOGE(TAG, "✗ %s", response_msg);
        send_response(response_msg);
        return -1;
    }
}

// Runs on its own thread (core 0) - does blocking HTTPS + JPEG decode, so it must
// never be called from the data channel callback (that task carries the audio).
static int draw_image_blocking(attribute_t *attr)
{
    if (!attr->s_value || strlen(attr->s_value) == 0) {
        ESP_LOGE(TAG, "No description provided for image generation");
        set_function_output("Error: No description provided.");
        return -1;
    }
    
    // Cancel any in-progress image generation
    if (image_generation_in_progress && active_image_client) {
        ESP_LOGW(TAG, "Cancelling previous image generation request");
        esp_http_client_cleanup(active_image_client);
        active_image_client = NULL;
        image_generation_in_progress = false;
    }
    
    // Mark generation as in progress
    image_generation_in_progress = true;
    
    // Clear the content area so no stale text gets repainted over the image.
    // The "Draw" activity marker is owned by the caller (image_gen_thread).
    oled_display_text("", 0, 0);
    
    char response_msg[256];
    ESP_LOGI(TAG, "Generating image with prompt: %s", attr->s_value);
    
    // Prepare JSON request body for OpenAI Image API
    cJSON *request_json = cJSON_CreateObject();
    cJSON_AddStringToObject(request_json, "model", "gpt-image-1");
    cJSON_AddStringToObject(request_json, "prompt", attr->s_value);
    cJSON_AddNumberToObject(request_json, "n", 1);
    cJSON_AddStringToObject(request_json, "size", "1536x1024");  // 1.5:1 ratio, closer to 128x64's 2:1
    cJSON_AddStringToObject(request_json, "output_format", "jpeg");
    cJSON_AddStringToObject(request_json, "quality", "low");
    cJSON_AddNumberToObject(request_json, "output_compression", 60);
    
    char *request_body = cJSON_PrintUnformatted(request_json);
    cJSON_Delete(request_json);
    
    if (!request_body) {
        ESP_LOGE(TAG, "Failed to create request JSON");
        image_report("Error: Failed to create API request.");
        return -1;
    }
    
    // Prepare authorization header
    char auth_header[512];
    snprintf(auth_header, sizeof(auth_header), "Bearer %s", OPENAI_API_KEY);
    
    // HTTP response buffer - allocate dynamically to handle large base64 images
    char *http_response = NULL;
    size_t response_len = 0;
    size_t response_capacity = 200000; // Start with 200KB buffer
    http_response = malloc(response_capacity);
    if (!http_response) {
        ESP_LOGE(TAG, "Failed to allocate HTTP response buffer");
        free(request_body);
        image_report("Error: Out of memory.");
        return -1;
    }
    
    // Configure HTTP client
    esp_http_client_config_t config = {
        .url = "https://api.openai.com/v1/images/generations",
        .method = HTTP_METHOD_POST,
        .timeout_ms = 60000, // 60 second timeout for image generation
        .crt_bundle_attach = esp_crt_bundle_attach, // Enable certificate verification
    };
    
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client");
        free(http_response);
        free(request_body);
        image_generation_in_progress = false;
        image_report("Error: Failed to initialize HTTP client.");
        return -1;
    }
    
    // Store the active client so it can be cancelled if needed
    active_image_client = client;
    
    // Set headers
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_post_field(client, request_body, strlen(request_body));
    
    ESP_LOGI(TAG, "Sending request to OpenAI Image API...");
    esp_err_t err = esp_http_client_open(client, strlen(request_body));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        active_image_client = NULL;
        image_generation_in_progress = false;
        free(http_response);
        free(request_body);
        image_report("Error: Failed to connect to OpenAI API.");
        return -1;
    }
    
    // Write request body
    int wlen = esp_http_client_write(client, request_body, strlen(request_body));
    free(request_body);
    
    if (wlen < 0) {
        ESP_LOGE(TAG, "Failed to write request body");
        esp_http_client_cleanup(client);
        active_image_client = NULL;
        image_generation_in_progress = false;
        free(http_response);
        image_report("Error: Failed to send request.");
        return -1;
    }
    
    // Read response
    int content_length = esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);
    
    ESP_LOGI(TAG, "HTTP Status: %d, Content-Length: %d", status_code, content_length);
    
    if (status_code != 200) {
        ESP_LOGE(TAG, "API request failed with status %d", status_code);
        
        // Read the full error response
        char *error_response = malloc(2048);
        if (error_response) {
            int total_read = 0;
            while (total_read < 2047) {
                int read_len = esp_http_client_read(client, error_response + total_read, 2047 - total_read);
                if (read_len <= 0) break;
                total_read += read_len;
            }
            error_response[total_read] = '\0';
            ESP_LOGE(TAG, "Error response: %s", error_response);
            
            // Parse the error JSON to extract the message
            cJSON *error_json = cJSON_Parse(error_response);
            if (error_json) {
                cJSON *error_obj = cJSON_GetObjectItem(error_json, "error");
                if (error_obj) {
                    cJSON *msg = cJSON_GetObjectItem(error_obj, "message");
                    if (cJSON_IsString(msg) && msg->valuestring) {
                        snprintf(response_msg, sizeof(response_msg), 
                                 "Image generation failed: %s", msg->valuestring);
                    } else {
                        snprintf(response_msg, sizeof(response_msg), 
                                 "Image generation failed with status %d", status_code);
                    }
                } else {
                    snprintf(response_msg, sizeof(response_msg), 
                             "Image generation failed with status %d", status_code);
                }
                cJSON_Delete(error_json);
            } else {
                snprintf(response_msg, sizeof(response_msg), 
                         "Image generation failed with status %d", status_code);
            }
            free(error_response);
        } else {
            snprintf(response_msg, sizeof(response_msg), 
                     "Image generation failed with status %d", status_code);
        }
        
        esp_http_client_cleanup(client);
        active_image_client = NULL;
        image_generation_in_progress = false;
        free(http_response);
        image_report(response_msg);
        return -1;
    }
    
    // Read response body in chunks
    response_len = 0;
    while (1) {
        // Ensure we have space in buffer
        if (response_len + 4096 > response_capacity) {
            response_capacity *= 2;
            char *new_buf = realloc(http_response, response_capacity);
            if (!new_buf) {
                ESP_LOGE(TAG, "Failed to expand response buffer");
                esp_http_client_cleanup(client);
                active_image_client = NULL;
                image_generation_in_progress = false;
                free(http_response);
                image_report("Error: Out of memory while receiving response.");
                return -1;
            }
            http_response = new_buf;
        }
        
        int read_len = esp_http_client_read(client, http_response + response_len, 4096);
        if (read_len < 0) {
            ESP_LOGE(TAG, "Failed to read response");
            esp_http_client_cleanup(client);
            active_image_client = NULL;
            image_generation_in_progress = false;
            free(http_response);
            image_report("Error: Failed to read API response.");
            return -1;
        } else if (read_len == 0) {
            break; // EOF
        }
        response_len += read_len;
        ESP_LOGI(TAG, "Downloaded %zu bytes...", response_len);
    }
    
    http_response[response_len] = '\0';
    esp_http_client_cleanup(client);
    active_image_client = NULL;
    
    ESP_LOGI(TAG, "Received %zu bytes from API", response_len);
    
    // Parse JSON response
    cJSON *response_json = cJSON_Parse(http_response);
    free(http_response);
    
    if (!response_json) {
        ESP_LOGE(TAG, "Failed to parse JSON response");
        image_report("Error: Invalid API response.");
        return -1;
    }
    
    // Extract base64-encoded JPEG from response
    cJSON *data_array = cJSON_GetObjectItem(response_json, "data");
    if (!cJSON_IsArray(data_array) || cJSON_GetArraySize(data_array) == 0) {
        ESP_LOGE(TAG, "No image data in response");
        cJSON_Delete(response_json);
        image_report("Error: No image data received.");
        return -1;
    }
    
    cJSON *first_item = cJSON_GetArrayItem(data_array, 0);
    cJSON *b64_json = cJSON_GetObjectItem(first_item, "b64_json");
    
    if (!cJSON_IsString(b64_json) || !b64_json->valuestring) {
        ESP_LOGE(TAG, "No b64_json field in response");
        cJSON_Delete(response_json);
        image_report("Error: Invalid image format in response.");
        return -1;
    }
    
    const char *base64_image = b64_json->valuestring;
    size_t base64_len = strlen(base64_image);
    
    ESP_LOGI(TAG, "Decoding base64 image (%zu bytes)...", base64_len);
    
    // Decode base64 to get JPEG data
    size_t jpeg_size = 0;
    mbedtls_base64_decode(NULL, 0, &jpeg_size, (const unsigned char *)base64_image, base64_len);
    
    uint8_t *jpeg_data = malloc(jpeg_size);
    if (!jpeg_data) {
        ESP_LOGE(TAG, "Failed to allocate JPEG buffer");
        cJSON_Delete(response_json);
        image_report("Error: Out of memory for image decoding.");
        return -1;
    }
    
    size_t actual_jpeg_size = 0;
    int decode_ret = mbedtls_base64_decode(jpeg_data, jpeg_size, &actual_jpeg_size, 
                                           (const unsigned char *)base64_image, base64_len);
    
    cJSON_Delete(response_json);
    
    if (decode_ret != 0) {
        ESP_LOGE(TAG, "Base64 decode failed: %d", decode_ret);
        free(jpeg_data);
        image_report("Error: Failed to decode image data.");
        return -1;
    }
    
    ESP_LOGI(TAG, "Decoded JPEG image: %zu bytes", actual_jpeg_size);
    
    // Now decode the JPEG using the existing decoder code
    jpeg_dec_config_t jpeg_config = DEFAULT_JPEG_DEC_CONFIG();
    
    jpeg_dec_handle_t jpeg_dec = NULL;
    jpeg_error_t decode_err = jpeg_dec_open(&jpeg_config, &jpeg_dec);
    if (decode_err != JPEG_ERR_OK) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to initialize JPEG decoder.");
        ESP_LOGE(TAG, "✗ %s (err=%d)", response_msg, decode_err);
        free(jpeg_data);
        image_report(response_msg);
        return -1;
    }
    
    // Parse JPEG header
    jpeg_dec_header_info_t header_info;
    jpeg_dec_io_t io = {
        .inbuf = jpeg_data,
        .inbuf_len = actual_jpeg_size,
        .outbuf = NULL,
        .out_size = 0
    };
    
    decode_err = jpeg_dec_parse_header(jpeg_dec, &io, &header_info);
    if (decode_err != JPEG_ERR_OK) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to parse JPEG header.");
        ESP_LOGE(TAG, "✗ %s (err=%d)", response_msg, decode_err);
        jpeg_dec_close(jpeg_dec);
        free(jpeg_data);
        image_report(response_msg);
        return -1;
    }
    
    ESP_LOGI(TAG, "JPEG size: %dx%d", header_info.width, header_info.height);
    
    // Get required output buffer size
    int outbuf_len = 0;
    decode_err = jpeg_dec_get_outbuf_len(jpeg_dec, &outbuf_len);
    if (decode_err != JPEG_ERR_OK || outbuf_len <= 0) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to get buffer size for decoded image.");
        ESP_LOGE(TAG, "✗ %s (err=%d, len=%d)", response_msg, decode_err, outbuf_len);
        jpeg_dec_close(jpeg_dec);
        free(jpeg_data);
        image_report(response_msg);
        return -1;
    }
    
    // Allocate 16-byte aligned output buffer
    uint8_t *output_buf = (uint8_t *)jpeg_calloc_align(outbuf_len, 16);
    if (!output_buf) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Out of memory for image decoding.");
        ESP_LOGE(TAG, "✗ %s", response_msg);
        jpeg_dec_close(jpeg_dec);
        free(jpeg_data);
        image_report(response_msg);
        return -1;
    }
    
    // Decode JPEG
    io.inbuf = jpeg_data;
    io.inbuf_len = actual_jpeg_size;
    io.outbuf = output_buf;
    io.out_size = outbuf_len;
    
    decode_err = jpeg_dec_process(jpeg_dec, &io);
    jpeg_dec_close(jpeg_dec);
    free(jpeg_data); // Free the JPEG data after decoding
    
    if (decode_err != JPEG_ERR_OK) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to decode JPEG.");
        ESP_LOGE(TAG, "✗ %s (err=%d)", response_msg, decode_err);
        jpeg_free_align(output_buf);
        image_report(response_msg);
        return -1;
    }
    
    ESP_LOGI(TAG, "JPEG decoded successfully: %d bytes", outbuf_len);
    ESP_LOGI(TAG, "Generated image size: %dx%d (will be scaled to 128x64)", 
             header_info.width, header_info.height);
    
    // Validate RGB888 output buffer size
    int expected_size = header_info.width * header_info.height * 3;
    if (outbuf_len < expected_size) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Decoded size %d is less than expected %d bytes.", 
                 outbuf_len, expected_size);
        ESP_LOGE(TAG, "✗ %s", response_msg);
        jpeg_free_align(output_buf);
        image_report(response_msg);
        return -1;
    }
    
    // Convert RGB888 to SH1107 page-based monochrome format (128x64, 1024 bytes)
    // SH1107 format: vertical bytes where each byte = 8 vertical pixels, LSB=top
    // Layout: buffer[column + (page * 128)] where page = y >> 3
    const int display_width = 128;
    const int display_height = 64;
    const int bitmap_size = (display_width * display_height) / 8;  // 1024 bytes
    
    uint8_t *mono_bitmap = (uint8_t *)calloc(bitmap_size, 1);
    if (!mono_bitmap) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Out of memory for bitmap conversion.");
        ESP_LOGE(TAG, "✗ %s", response_msg);
        jpeg_free_align(output_buf);
        image_report(response_msg);
        return -1;
    }
    
    // Scale down from source image to 128x64 and convert to SH1107 vertical-byte format
    // Use nearest-neighbor sampling for simplicity
    float x_scale = (float)header_info.width / display_width;
    float y_scale = (float)header_info.height / display_height;
    
    for (int y = 0; y < display_height; y++) {
        for (int x = 0; x < display_width; x++) {
            // Map display coordinates to source image coordinates
            int src_x = (int)(x * x_scale);
            int src_y = (int)(y * y_scale);
            
            // Ensure we don't exceed source bounds
            if (src_x >= header_info.width) src_x = header_info.width - 1;
            if (src_y >= header_info.height) src_y = header_info.height - 1;
            
            int rgb_index = (src_y * header_info.width + src_x) * 3;
            
            // Calculate luminance using standard weights: Y = 0.299*R + 0.587*G + 0.114*B
            uint8_t r = output_buf[rgb_index];
            uint8_t g = output_buf[rgb_index + 1];
            uint8_t b = output_buf[rgb_index + 2];
            int luminance = (299 * r + 587 * g + 114 * b) / 1000;
            
            // Apply threshold (128 = middle gray)
            if (luminance > 128) {
                int page = y >> 3;           // Which page (0-7)
                int bit_pos = y & 0x07;      // Which bit within the page byte (0-7)
                int buffer_index = page * display_width + x;
                mono_bitmap[buffer_index] |= (1 << bit_pos);
            }
            // else pixel remains black (0) - already initialized by calloc
        }
    }
    
    jpeg_free_align(output_buf);
    
    // Display the image on OLED
    ESP_LOGI(TAG, "Displaying generated image on OLED...");
    int display_result = oled_display_image(mono_bitmap, bitmap_size);
    
    if (display_result != 0) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to display image (code %d).", display_result);
        ESP_LOGE(TAG, "✗ %s", response_msg);
        free(mono_bitmap);
        image_report(response_msg);
        return -1;
    }
    
    free(mono_bitmap);
    
    // Success - send positive feedback to AI
    snprintf(response_msg, sizeof(response_msg),
             "The image is now displayed on the screen: %s", attr->s_value);
    ESP_LOGI(TAG, "✓ %s", response_msg);
    image_generation_in_progress = false;
    image_report(response_msg);

    return 0;
}

// Thread body: the prompt is owned here and freed on exit
static void image_gen_thread(void *arg)
{
    char *prompt = (char *)arg;
    // Runs alongside the conversation, so it shows in the activity zone rather
    // than replacing the Talking/Thinking state
    int activity = oled_activity_begin("Drawing");
    // draw_image_blocking only reads s_value, so a stack attribute is enough
    attribute_t attr = {
        .name = "description",
        .type = ATTRIBUTE_TYPE_STRING,
        .s_value = prompt,
    };
    draw_image_blocking(&attr);
    oled_activity_end(activity);
    free(prompt);
    media_lib_thread_destroy(NULL);
}

static int handle_draw_image(attribute_t *attr)
{
    if (!attr->s_value || strlen(attr->s_value) == 0) {
        ESP_LOGE(TAG, "No description provided for image generation");
        set_function_output("Error: No description provided.");
        return -1;
    }

    char *prompt = strdup(attr->s_value);
    if (prompt == NULL) {
        set_function_output("Error: Out of memory.");
        return -1;
    }

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "img_gen", image_gen_thread, prompt) != 0) {
        ESP_LOGE(TAG, "Failed to start image generation thread");
        free(prompt);
        set_function_output("Error: Failed to start image generation.");
        return -1;
    }

    // Answer the tool call immediately so the model keeps talking while the image
    // is fetched. The outcome arrives later as a system item via image_report(),
    // so tell the model to expect that rather than to guess at timing.
    set_function_output("Image generation started. Do not claim it is on screen yet - "
                        "a system message will confirm when it is displayed or if it failed.");
    return 0;
}

static class_t *build_volume_class(void)
{
    class_t *vol = (class_t *)calloc(1, sizeof(class_t));
    if (vol == NULL) {
        return NULL;
    }
    static attribute_t vol_attrs[] = {
        {
            .name = "volume",
            .desc = "Speaker volume range 0-100",
            .type = ATTRIBUTE_TYPE_INT,
            .control = set_speaker_volume,
            .required = true,
        },
    };
    vol->name = "SetVolume";
    vol->desc = "Changes speaker volume";
    vol->attr_list = vol_attrs;
    vol->attr_num = ELEMS(vol_attrs);
    return vol;
}

static class_t *build_door_class(void)
{
    class_t *vol = (class_t *)calloc(1, sizeof(class_t));
    if (vol == NULL) {
        return NULL;
    }
    static attribute_t vol_attrs[] = {
        {
            .name = "open",
            .desc = "Open or close the door",
            .type = ATTRIBUTE_TYPE_BOOL,
            .control = set_door_state,
            .required = true,
        },
    };
    vol->name = "OpenDoor";
    vol->desc = "Toggle the door state to open or close";
    vol->attr_list = vol_attrs;
    vol->attr_num = ELEMS(vol_attrs);
    return vol;
}

static class_t *build_draw_image_class(void)
{
    class_t *draw = (class_t *)calloc(1, sizeof(class_t));
    if (draw == NULL) {
        return NULL;
    }
    static attribute_t draw_attrs[] = {
        {
            .name = "description",
            .desc = "Detailed prompt for image generation. CRITICAL: Always include in your description: '128x64 pixel monochrome black and white display' and specify 'high contrast with clear bold lines and shapes, designed for small screen clarity'. Create rich descriptions that guide the model to generate imagery optimized for this specific display - bold shapes, strong contrast, clear focal points, avoiding excessive fine detail that won't be visible at 128x64 resolution. Example: 'A bold knight in armor next to a castle door, designed for 128x64 pixel monochrome black and white display, high contrast with clear lines, simple but striking composition focusing on the main subjects'.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_draw_image,
            .required = true,
        },
    };
    draw->name = "DrawImage";
    draw->desc = "Generates images for a 128x64 monochrome OLED screen. IMPORTANT: When creating the description, you MUST explicitly state '128x64 pixel monochrome black and white display' and 'high contrast with clear bold lines' in the prompt. This guides the image generation model to create appropriate imagery. Be detailed and verbose in your descriptions while ensuring the model understands the display constraints.";
    draw->attr_list = draw_attrs;
    draw->attr_num = ELEMS(draw_attrs);
    return draw;
}

static class_t *build_display_text_class(void)
{
    class_t *text_display = (class_t *)calloc(1, sizeof(class_t));
    if (text_display == NULL) {
        return NULL;
    }
    static attribute_t text_attrs[] = {
        {
            .name = "text",
            .desc = "Text string to display on the OLED screen",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_display_text,
            .required = true,
        },
    };
    text_display->name = "DisplayText";
    text_display->desc = "Displays text message on the OLED screen using LVGL fonts";
    text_display->attr_list = text_attrs;
    text_display->attr_num = ELEMS(text_attrs);
    return text_display;
}

static class_t *build_light_class(void)
{
    class_t *light = (class_t *)calloc(1, sizeof(class_t));
    if (light == NULL) {
        return NULL;
    }
    static attribute_t light_color[] = {
        {
            .name = "red",
            .desc = "Red value in the range of 0-255",
            .type = ATTRIBUTE_TYPE_INT,
            .control = set_light_color_red,
            .required = true,
        },
        {
            .name = "green",
            .desc = "Green value in the range of 0-255",
            .type = ATTRIBUTE_TYPE_INT,
            .control = set_light_color_green,
            .required = true,
        },
        {
            .name = "blue",
            .desc = "Blue value in the range of 0-255",
            .control = set_light_color_blue,
            .type = ATTRIBUTE_TYPE_INT,
            .required = true,
        },
    };
    static attribute_t light_attrs[] = {
        {
            .name = "LightState",
            .desc = "New light state (true or false is expected)",
            .type = ATTRIBUTE_TYPE_BOOL,
            .control = set_light_on_off,
            .required = true,
        },
        {
            .name = "LightColor",
            .desc = "Set light color of red, green and blue",
            .type = ATTRIBUTE_TYPE_PARENT,
            .attr_list = light_color,
            .attr_num = ELEMS(light_color),
        },
    };
    light->name = "SetLightState";
    light->desc = "Changes the state of the light";
    light->attr_list = light_attrs;
    light->attr_num = ELEMS(light_attrs);
    return light;
}

static void add_class(class_t *cls)
{
    if (classes == NULL) {
        classes = cls;
    } else {
        // Traverse to the end of the linked list
        class_t *iter = classes;
        while (iter->next) {
            iter = iter->next;
        }
        iter->next = cls;
    }
}

static int build_classes(void)
{
    static bool build_once = false;
    if (build_once) {
        return 0;
    }
    add_class(build_light_class());
    add_class(build_volume_class());
    add_class(build_door_class());
    add_class(build_draw_image_class());
    add_class(build_display_text_class());
    build_once = true;
    return 0;
}

static char *get_attr_type(attribute_type_t type)
{
    if (type == ATTRIBUTE_TYPE_BOOL) {
        return "boolean";
    }
    if (type == ATTRIBUTE_TYPE_INT) {
        return "integer";
    }
    if (type == ATTRIBUTE_TYPE_STRING) {
        return "string";
    }
    if (type == ATTRIBUTE_TYPE_PARENT) {
        return "object";
    }
    return "";
}

static int add_parent_attribute(cJSON *parent, attribute_t *attr)
{
    cJSON *properties = cJSON_CreateObject();
    cJSON_AddItemToObject(parent, "properties", properties);
    int require_num = 0;
    for (int i = 0; i < attr->attr_num; i++) {
        attribute_t *sub_attr = &attr->attr_list[i];
        cJSON *prop = cJSON_CreateObject();
        cJSON_AddItemToObject(properties, sub_attr->name, prop);
        cJSON_AddStringToObject(prop, "type", get_attr_type(sub_attr->type));
        cJSON_AddStringToObject(prop, "description", sub_attr->desc);
        if (sub_attr->type == ATTRIBUTE_TYPE_PARENT) {
            add_parent_attribute(prop, sub_attr);
        }
        if (sub_attr->required) {
            require_num++;
        }
    }
    if (require_num) {
        cJSON *requires = cJSON_CreateArray();
        for (int i = 0; i < attr->attr_num; i++) {
            attribute_t *sub_attr = &attr->attr_list[i];
            if (sub_attr->required) {
                cJSON_AddItemToArray(requires, cJSON_CreateString(sub_attr->name));
            }
        }
        cJSON_AddItemToObject(parent, "required", requires);
    }
    return 0;
}

// Persona lives on the session, not on a response. Putting it in
// response.create.instructions made the model read it as a user request and
// open with "Sure, ..." before the user had said anything.
#define OPENAI_INSTRUCTIONS                                                        \
    "You are a helpful voice assistant built into a small device. "                \
    "You can show text on a "     \
    "tiny display, and draw images on it. Keep answers short and easy to listen "  \
    "to. Open the conversation with a brief greeting such as 'How can I help?' - " \
    "the user has not said anything yet, so do not acknowledge or agree to "       \
    "anything, and do not start with words like 'Sure' or 'Okay'."

static int send_function_desc(void)
{
    // Sent even with no tools registered - this also carries the instructions
    if (webrtc == NULL) {
        return 0;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "session.update");
    cJSON *session = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "session", session);

    // GA session.update schema (verified against a working OpenAI Realtime WebRTC client):
    // requires "type", and modalities moved from "modalities" to "output_modalities".
    cJSON_AddStringToObject(session, "type", "realtime");
    cJSON_AddStringToObject(session, "instructions", OPENAI_INSTRUCTIONS);
    cJSON *modalities = cJSON_CreateArray();
    cJSON_AddItemToArray(modalities, cJSON_CreateString("audio"));
    cJSON_AddItemToObject(session, "output_modalities", modalities);
    cJSON *tools = cJSON_CreateArray();
    cJSON_AddItemToObject(session, "tools", tools);

    class_t *iter = classes;
    while (iter) {
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddItemToArray(tools, tool);
        cJSON_AddStringToObject(tool, "type", "function");
        cJSON_AddStringToObject(tool, "name", iter->name);
        cJSON_AddStringToObject(tool, "description", iter->desc);
        cJSON *parameters = cJSON_CreateObject();
        cJSON_AddItemToObject(tool, "parameters", parameters);
        cJSON_AddStringToObject(parameters, "type", "object");
        cJSON *properties = cJSON_CreateObject();
        cJSON_AddItemToObject(parameters, "properties", properties);
        int require_num = 0;
        for (int i = 0; i < iter->attr_num; i++) {
            attribute_t *attr = &iter->attr_list[i];
            cJSON *prop = cJSON_CreateObject();
            cJSON_AddItemToObject(properties, attr->name, prop);
            cJSON_AddStringToObject(prop, "type", get_attr_type(attr->type));
            cJSON_AddStringToObject(prop, "description", attr->desc);
            if (attr->type == ATTRIBUTE_TYPE_PARENT) {
                add_parent_attribute(prop, attr);
            }
            if (attr->required) {
                require_num++;
            }
        }
        if (require_num) {
            cJSON *requires = cJSON_CreateArray();
            for (int i = 0; i < iter->attr_num; i++) {
                attribute_t *attr = &iter->attr_list[i];
                if (attr->required) {
                    cJSON_AddItemToArray(requires, cJSON_CreateString(attr->name));
                }
            }
            cJSON_AddItemToObject(parameters, "required", requires);
        }
        iter = iter->next;
    }
    char *json_string = cJSON_Print(root);
    if (json_string) {
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL, (uint8_t *)json_string, strlen(json_string));
        free(json_string);
    }
    cJSON_Delete(root);
    return 0;
}

static int match_and_execute(cJSON *cur, attribute_t *attr)
{
    cJSON *attr_value = cJSON_GetObjectItemCaseSensitive(cur, attr->name);
    if (!attr_value) {
        if (attr->required) {
            printf("Missing required attribute: %s\n", attr->name);
        }
        return 0;
    }

    // Process based on attribute type
    if (attr->type == ATTRIBUTE_TYPE_BOOL && cJSON_IsBool(attr_value)) {
        attr->b_state = cJSON_IsTrue(attr_value);
        if (attr->control) {
            attr->control(attr);
        }
    } else if (attr->type == ATTRIBUTE_TYPE_INT && cJSON_IsNumber(attr_value)) {
        attr->i_value = attr_value->valueint;
        if (attr->control) {
            attr->control(attr);
        }
    } else if (attr->type == ATTRIBUTE_TYPE_STRING && cJSON_IsString(attr_value)) {
        attr->s_value = attr_value->valuestring;
        if (attr->control) {
            attr->control(attr);
        }
    } else if (attr->type == ATTRIBUTE_TYPE_PARENT && cJSON_IsObject(attr_value)) {
        // Process nested attributes
        for (int j = 0; j < attr->attr_num; j++) {
            attribute_t *sub_attr = &attr->attr_list[j];
            match_and_execute(attr_value, sub_attr);
        }
    } else {
        printf("Unhandled attribute type or invalid value for: %s\n", attr->name);
    }

    return 1; // Success
}

static int process_json(const char *json_data)
{
    cJSON *root = cJSON_Parse(json_data);
    if (!root) {
        printf("Error parsing JSON data\n");
        return -1; // Parsing error
    }

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "response.function_call_arguments.done") != 0) {
        cJSON_Delete(root);
        return 0;
    }
    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        printf("Function Call %s\n", payload);
        free(payload);
    }

    // Extract call_id
    const cJSON *call_id = cJSON_GetObjectItemCaseSensitive(root, "call_id");
    if (cJSON_IsString(call_id) && call_id->valuestring) {
        // Store call_id globally
        if (current_call_id) {
            free(current_call_id);
        }
        current_call_id = strdup(call_id->valuestring);
    }

    // Clear any previous function output
    if (current_function_output) {
        free(current_function_output);
        current_function_output = NULL;
    }

    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON *arguments = cJSON_GetObjectItemCaseSensitive(root, "arguments");
    if (!cJSON_IsString(name) || !name->valuestring || !cJSON_IsString(arguments) || !arguments->valuestring) {
        printf("Invalid JSON format\n");
        cJSON_Delete(root);
        return -1; // Invalid format
    }

    cJSON *args_root = cJSON_Parse(arguments->valuestring);
    if (!args_root) {
        printf("Error parsing arguments JSON\n");
        cJSON_Delete(root);
        return -1; // Parsing error
    }

    // Find the corresponding class and attributes
    class_t *iter = classes;
    bool function_executed = false;
    while (iter) {
        if (strcmp(iter->name, name->valuestring) == 0) {
            for (int i = 0; i < iter->attr_num; i++) {
                attribute_t *attr = &iter->attr_list[i];
                match_and_execute(args_root, attr);
            }
            function_executed = true;
            break;
        }
        iter = iter->next;
    }

    cJSON_Delete(args_root);
    cJSON_Delete(root);

    // Send function output back to OpenAI
    if (function_executed && current_call_id) {
        const char *output = current_function_output ? current_function_output : "Function executed successfully";
        send_function_output(current_call_id, output);
    }

    return 0;
}

static int webrtc_data_handler(esp_webrtc_custom_data_via_t via, uint8_t *data, int size, void *ctx)
{
    // Ensure null termination for JSON parsing
    char *json_str = malloc(size + 1);
    if (!json_str) {
        ESP_LOGE(TAG, "Failed to allocate memory for JSON string");
        return -1;
    }
    memcpy(json_str, data, size);
    json_str[size] = '\0';
    
    // ESP_LOGI(TAG, "Received data (%d bytes): %.100s%s", size, json_str, size > 100 ? "..." : "");
    
    process_json(json_str);

    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGE(TAG, "Failed to parse JSON");
        free(json_str);
        return -1;
    }
    
    // Get the message type
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (cJSON_IsString(type) && type->valuestring) {
        // printf("📦 Event: %s\n", type->valuestring);
        
        // Handle session events
        if (strcmp(type->valuestring, "session.created") == 0) {
            const cJSON *session = cJSON_GetObjectItemCaseSensitive(root, "session");
            if (cJSON_IsObject(session)) {
                const cJSON *session_id = cJSON_GetObjectItemCaseSensitive(session, "id");
                if (cJSON_IsString(session_id) && session_id->valuestring) {
                    printf("🔗 Session created: %s\n", session_id->valuestring);
                }
            }
        }
        
        // Handle conversation item creation
        else if (strcmp(type->valuestring, "conversation.item.created") == 0) {
            const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "item");
            if (cJSON_IsObject(item)) {
                const cJSON *item_id = cJSON_GetObjectItemCaseSensitive(item, "id");
                const cJSON *role = cJSON_GetObjectItemCaseSensitive(item, "role");
                const cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
                
                if (cJSON_IsString(item_id) && cJSON_IsString(role)) {
                    printf("💬 Item created [%s]: %s", role->valuestring, item_id->valuestring);
                    
                    // Try to extract text content
                    if (cJSON_IsArray(content) && cJSON_GetArraySize(content) > 0) {
                        const cJSON *first_content = cJSON_GetArrayItem(content, 0);
                        if (cJSON_IsObject(first_content)) {
                            const cJSON *text = cJSON_GetObjectItemCaseSensitive(first_content, "text");
                            const cJSON *transcript = cJSON_GetObjectItemCaseSensitive(first_content, "transcript");
                            
                            if (cJSON_IsString(text) && text->valuestring) {
                                printf(" - %s", text->valuestring);
                            } else if (cJSON_IsString(transcript) && transcript->valuestring) {
                                printf(" - %s", transcript->valuestring);
                            } else if (strcmp(role->valuestring, "user") == 0) {
                                printf(" - [Transcribing...]");
                            }
                        }
                    }
                    printf("\n");
                }
            }
        }
        
        // Handle audio transcription completion
        else if (strcmp(type->valuestring, "conversation.item.input_audio_transcription.completed") == 0) {
            const cJSON *item_id = cJSON_GetObjectItemCaseSensitive(root, "item_id");
            const cJSON *transcript = cJSON_GetObjectItemCaseSensitive(root, "transcript");
            
            if (cJSON_IsString(item_id)) {
                const char *final_transcript = "[inaudible]";
                if (cJSON_IsString(transcript) && transcript->valuestring && 
                    strlen(transcript->valuestring) > 0 && strcmp(transcript->valuestring, "\n") != 0) {
                    final_transcript = transcript->valuestring;
                }
                printf("🎤 Audio transcription completed [%s]: %s\n", item_id->valuestring, final_transcript);
            }
        }
        
        // Handle streaming text responses
        else if (strcmp(type->valuestring, "response.text.delta") == 0) {
            // const cJSON *item_id = cJSON_GetObjectItemCaseSensitive(root, "item_id");
            // const cJSON *delta = cJSON_GetObjectItemCaseSensitive(root, "delta");
            // if (cJSON_IsString(delta) && delta->valuestring) {
            //     printf("%s", delta->valuestring);  // Print without newline for streaming effect
            //     fflush(stdout);
            // }
        }
        
        // Handle streaming audio transcript
        else if (strcmp(type->valuestring, "response.audio_transcript.delta") == 0) {
            // const cJSON *item_id = cJSON_GetObjectItemCaseSensitive(root, "item_id");
            // const cJSON *delta = cJSON_GetObjectItemCaseSensitive(root, "delta");
            // if (cJSON_IsString(delta) && delta->valuestring) {
            //     printf("%s", delta->valuestring);  // Print without newline for streaming effect
            //     fflush(stdout);
            // }
        }
        
        // Handle completed text responses
        else if (strcmp(type->valuestring, "response.text.done") == 0) {
            const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(text) && text->valuestring) {
                printf("\n💭 Complete text: %s\n", text->valuestring);
            }
        }
        
        // Handle completed audio transcripts
        else if (strcmp(type->valuestring, "response.audio_transcript.done") == 0) {
            const cJSON *transcript = cJSON_GetObjectItemCaseSensitive(root, "transcript");
            if (cJSON_IsString(transcript) && transcript->valuestring) {
                printf("\n🔊 Complete transcript: %s\n", transcript->valuestring);
            }
        }
        
        // Handle output item completion
        else if (strcmp(type->valuestring, "response.output_item.done") == 0) {
            const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "item");
            if (cJSON_IsObject(item)) {
                const cJSON *item_id = cJSON_GetObjectItemCaseSensitive(item, "id");
                const cJSON *role = cJSON_GetObjectItemCaseSensitive(item, "role");
                
                if (cJSON_IsString(item_id) && cJSON_IsString(role)) {
                    printf("✅ Output item completed [%s]: %s\n", role->valuestring, item_id->valuestring);
                    
                    // If it's an assistant message, extract the complete text
                    if (strcmp(role->valuestring, "assistant") == 0) {
                        const cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
                        if (cJSON_IsArray(content) && cJSON_GetArraySize(content) > 0) {
                            const cJSON *first_content = cJSON_GetArrayItem(content, 0);
                            if (cJSON_IsObject(first_content)) {
                                const cJSON *text = cJSON_GetObjectItemCaseSensitive(first_content, "text");
                                if (cJSON_IsString(text) && text->valuestring && strlen(text->valuestring) > 0) {
                                    printf("🤖 Assistant: %s\n", text->valuestring);
                                }
                            }
                        }
                    }
                }
            }
        }
        
        else if (strcmp(type->valuestring, "response.created") == 0) {
            response_active = true;
        }

        // Handle response completion
        else if (strcmp(type->valuestring, "response.done") == 0) {
            response_active = false;
            printf("🏁 Response completed\n");
            
            // Check for function calls in the response
            const cJSON *response = cJSON_GetObjectItemCaseSensitive(root, "response");
            if (cJSON_IsObject(response)) {
                const cJSON *output = cJSON_GetObjectItemCaseSensitive(response, "output");
                if (cJSON_IsArray(output)) {
                    int output_size = cJSON_GetArraySize(output);
                    for (int i = 0; i < output_size; i++) {
                        const cJSON *output_item = cJSON_GetArrayItem(output, i);
                        if (cJSON_IsObject(output_item)) {
                            const cJSON *output_type = cJSON_GetObjectItemCaseSensitive(output_item, "type");
                            if (cJSON_IsString(output_type) && strcmp(output_type->valuestring, "function_call") == 0) {
                                const cJSON *name = cJSON_GetObjectItemCaseSensitive(output_item, "name");
                                // const cJSON *call_id = cJSON_GetObjectItemCaseSensitive(output_item, "call_id");
                                const cJSON *arguments = cJSON_GetObjectItemCaseSensitive(output_item, "arguments");
                                
                                if (cJSON_IsString(name) && name->valuestring) {
                                    printf("⚙️  Function call: %s\n", name->valuestring);
                                    if (cJSON_IsString(arguments) && arguments->valuestring) {
                                        printf("   Arguments: %s\n", arguments->valuestring);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        
        // Handle rate limits
        else if (strcmp(type->valuestring, "rate_limits.updated") == 0) {
            const cJSON *rate_limits = cJSON_GetObjectItemCaseSensitive(root, "rate_limits");
            if (cJSON_IsArray(rate_limits)) {
                printf("📊 Rate limits updated:\n");
                int limits_size = cJSON_GetArraySize(rate_limits);
                for (int i = 0; i < limits_size; i++) {
                    const cJSON *limit = cJSON_GetArrayItem(rate_limits, i);
                    if (cJSON_IsObject(limit)) {
                        const cJSON *name = cJSON_GetObjectItemCaseSensitive(limit, "name");
                        const cJSON *remaining = cJSON_GetObjectItemCaseSensitive(limit, "remaining");
                        const cJSON *reset_seconds = cJSON_GetObjectItemCaseSensitive(limit, "reset_seconds");
                        
                        if (cJSON_IsString(name) && cJSON_IsNumber(remaining)) {
                            printf("   %s: %d remaining", name->valuestring, remaining->valueint);
                            if (cJSON_IsNumber(reset_seconds)) {
                                printf(" (resets in %ds)", reset_seconds->valueint);
                            }
                            printf("\n");
                        }
                    }
                }
            }
        }
        
        // Handle errors
        else if (strcmp(type->valuestring, "error") == 0) {
            oled_display_status("ERR: API");
            const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
            if (cJSON_IsObject(error)) {
                const cJSON *message = cJSON_GetObjectItemCaseSensitive(error, "message");
                const cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
                
                printf("❌ Error");
                if (cJSON_IsString(code) && code->valuestring) {
                    printf(" [%s]", code->valuestring);
                }
                if (cJSON_IsString(message) && message->valuestring) {
                    printf(": %s", message->valuestring);
                }
                printf("\n");
            }
        }
        
        // Handle input audio buffer events
        else if (strcmp(type->valuestring, "input_audio_buffer.speech_started") == 0) {
            printf("🎙️  Speech started\n");
        }
        else if (strcmp(type->valuestring, "input_audio_buffer.speech_stopped") == 0) {
            printf("🎙️  Speech stopped\n");
        }

        // Playback state drives the status line
        else if (strcmp(type->valuestring, "output_audio_buffer.started") == 0) {
            oled_display_status("Talking");
        }
        else if (strcmp(type->valuestring, "output_audio_buffer.stopped") == 0 ||
                 strcmp(type->valuestring, "output_audio_buffer.cleared") == 0) {
            oled_display_status("Ready");
        }
        
        // For debugging: show unknown message types
        else {
            // char *payload = cJSON_PrintUnformatted(root);
            // if (payload) {
            //     printf("❓ Unknown message: %s\n", payload);
            //     free(payload);
            // }
        }
    }
    
    cJSON_Delete(root);
    free(json_str);
    return 0;
}

static int send_response(char *text)
{
    if (webrtc == NULL) {
        ESP_LOGE(TAG, "WebRTC not started yet");
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "type", "response.create");
        cJSON *response = cJSON_CreateObject();
        // GA field is "output_modalities", not "modalities"; omit it here and inherit the
        // session's already-configured modality (set at client-secret creation time) rather
        // than guess at a value.
        cJSON_AddStringToObject(response, "instructions", text);
        cJSON_AddItemToObject(root, "response", response);
    }
    // Print the initial JSON structure
    char *send_text = cJSON_Print(root);
    if (send_text) {
        printf("Begin to send json:%s\n", send_text);
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL, (uint8_t *)send_text, strlen(send_text));
        // Clean up
        free(send_text);
    }
    cJSON_Delete(root); // Free the cJSON object
    return 0;
}

static int send_function_output(const char *call_id, const char *output)
{
    if (webrtc == NULL) {
        ESP_LOGE(TAG, "WebRTC not started yet");
        return -1;
    }
    
    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "type", "conversation.item.create");
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "type", "function_call_output");
        cJSON_AddStringToObject(item, "call_id", call_id);
        cJSON_AddStringToObject(item, "output", output);
        cJSON_AddItemToObject(root, "item", item);
    }
    
    char *send_text = cJSON_Print(root);
    if (send_text) {
        printf("Sending function output: %s\n", send_text);
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL, (uint8_t *)send_text, strlen(send_text));
        free(send_text);
    }
    cJSON_Delete(root);
    
    // After sending function output, trigger a response
    cJSON *response_root = cJSON_CreateObject();
    if (response_root) {
        cJSON_AddStringToObject(response_root, "type", "response.create");
    }
    
    char *response_text = cJSON_Print(response_root);
    if (response_text) {
        printf("Triggering response: %s\n", response_text);
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL, (uint8_t *)response_text, strlen(response_text));
        free(response_text);
    }
    cJSON_Delete(response_root);
    
    return 0;
}

// A tool answered its call immediately and finished later (image generation).
// The outcome is added to the conversation as a durable system item, so the model
// actually knows the work completed rather than only that it was started.
static int image_report(const char *text)
{
    if (webrtc == NULL || text == NULL) {
        return -1;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return -1;
    }
    cJSON_AddStringToObject(root, "type", "conversation.item.create");
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "message");
    cJSON_AddStringToObject(item, "role", "system");
    cJSON *content = cJSON_CreateArray();
    cJSON *part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "type", "input_text");
    cJSON_AddStringToObject(part, "text", text);
    cJSON_AddItemToArray(content, part);
    cJSON_AddItemToObject(item, "content", content);
    cJSON_AddItemToObject(root, "item", item);

    char *send_text = cJSON_PrintUnformatted(root);
    if (send_text) {
        printf("Reporting to model: %s\n", send_text);
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL,
                                    (uint8_t *)send_text, strlen(send_text));
        free(send_text);
    }
    cJSON_Delete(root);

    // Only ask for a reply if the model is not already talking - requesting a
    // response while one is running is an API error. Otherwise the item just sits
    // in context and the model picks it up on the next turn.
    if (!response_active) {
        cJSON *response_root = cJSON_CreateObject();
        if (response_root) {
            cJSON_AddStringToObject(response_root, "type", "response.create");
            char *response_text = cJSON_PrintUnformatted(response_root);
            if (response_text) {
                esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL,
                                            (uint8_t *)response_text, strlen(response_text));
                free(response_text);
            }
            cJSON_Delete(response_root);
        }
    }
    return 0;
}

static int webrtc_event_handler(esp_webrtc_event_t *event, void *ctx)
{
    printf("====================Event %d======================\n", event->type);
    switch (event->type) {
        case ESP_WEBRTC_EVENT_CONNECTED:
            oled_display_status("Peer OK");
            break;
        case ESP_WEBRTC_EVENT_CONNECT_FAILED:
            oled_display_status("ERR: Peer");
            break;
        case ESP_WEBRTC_EVENT_DISCONNECTED:
            oled_display_status("Disconnected");
            break;
        case ESP_WEBRTC_EVENT_DATA_CHANNEL_DISCONNECTED:
        case ESP_WEBRTC_EVENT_DATA_CHANNEL_CLOSED:
            oled_display_status("Chan closed");
            break;
        default:
            break;
    }
    if (event->type == ESP_WEBRTC_EVENT_DATA_CHANNEL_CONNECTED) {
        // As ESP32 act as SCTP server, it does not create data channel automatically
        // Here manually create one data channel
        esp_peer_data_channel_cfg_t cfg = {
            .label = "esp_channel",
        };
        esp_peer_handle_t peer_handle = NULL;
        esp_webrtc_get_peer_connection(webrtc, &peer_handle);
        esp_peer_create_data_channel(peer_handle, &cfg);
    }
    if (event->type == ESP_WEBRTC_EVENT_DATA_CHANNEL_OPENED) {
        oled_display_status("Ready");
        // Order matters: configure the session (instructions + tools) first, then
        // give the model a throwaway turn to answer, then ask for the response.
        // A bare response.create is what makes it greet instead of "acknowledge".
        send_function_desc();
        openai_send_text("...");
        openai_trigger_response();
    }
    return 0;
}

int openai_send_text(char *text)
{
    if (webrtc == NULL) {
        ESP_LOGE(TAG, "WebRTC not started yet");
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "type", "conversation.item.create");
        cJSON_AddNullToObject(root, "previous_item_id");
        cJSON *item = cJSON_CreateObject();
        if (item) {
            cJSON_AddStringToObject(item, "type", "message");
            cJSON_AddStringToObject(item, "role", "user");
        }
        cJSON *contentArray = cJSON_CreateArray();
        cJSON *contentItem = cJSON_CreateObject();
        cJSON_AddStringToObject(contentItem, "type", "input_text");
        cJSON_AddStringToObject(contentItem, "text", text);
        cJSON_AddItemToArray(contentArray, contentItem);
        cJSON_AddItemToObject(item, "content", contentArray);
        // Add the item to the root object
        cJSON_AddItemToObject(root, "item", item);
    }
    // Print the initial JSON structure
    char *send_text = cJSON_Print(root);
    if (send_text) {
        printf("Begin to send json:%s\n", send_text);
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL, (uint8_t *)send_text, strlen(send_text));
        // Clean up
        free(send_text);
    }
    cJSON_Delete(root); // Free the cJSON object
    return 0;
}

int openai_trigger_response(void)
{
    if (webrtc == NULL) {
        ESP_LOGE(TAG, "WebRTC not started yet");
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "type", "response.create");
    }
    // Print the initial JSON structure
    char *send_text = cJSON_Print(root);
    if (send_text) {
        printf("Begin to send json:%s\n", send_text);
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL, (uint8_t *)send_text, strlen(send_text));
        // Clean up
        free(send_text);
    }
    cJSON_Delete(root); // Free the cJSON object
    return 0;
}

#if PTT_MODE_ON
// Send a bare {"type": "..."} client event over the data channel
static int send_bare_event(const char *type)
{
    if (webrtc == NULL) {
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return -1;
    }
    cJSON_AddStringToObject(root, "type", type);
    char *send_text = cJSON_PrintUnformatted(root);
    if (send_text) {
        esp_webrtc_send_custom_data(webrtc, ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL,
                                    (uint8_t *)send_text, strlen(send_text));
        free(send_text);
    }
    cJSON_Delete(root);
    return 0;
}

int openai_ptt_press(void)
{
    // Talking again takes the screen back from any image on display
    oled_display_release_image();
    oled_display_status("Listening");
    // Barge-in: drop stale input audio, and stop the model only if it is actually
    // responding - cancelling with nothing in flight is an API error
    send_bare_event("input_audio_buffer.clear");
    if (response_active) {
        response_active = false;
        return send_bare_event("response.cancel");
    }
    return 0;
}

int openai_ptt_release(void)
{
    oled_display_status("Thinking");
    // Commit the captured turn, then ask for the reply
    send_bare_event("input_audio_buffer.commit");
    return send_bare_event("response.create");
}
#endif

int start_webrtc(void)
{
    build_classes();
    if (network_is_connected() == false) {
        ESP_LOGE(TAG, "Wifi not connected yet");
        return -1;
    }
    if (webrtc) {
        esp_webrtc_close(webrtc);
        webrtc = NULL;
    }
    esp_peer_default_cfg_t peer_cfg = {
        .agent_recv_timeout = 500,
    };
    openai_signaling_cfg_t openai_cfg = {
        .token = OPENAI_API_KEY,
    };
    esp_webrtc_cfg_t cfg = {
        .peer_cfg = {
            .audio_info = {
#ifdef WEBRTC_SUPPORT_OPUS
                .codec = ESP_PEER_AUDIO_CODEC_OPUS,
                .sample_rate = 16000,
                .channel = 1,
#else
                .codec = ESP_PEER_AUDIO_CODEC_G711A,
#endif
            },
            .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
            .enable_data_channel = DATA_CHANNEL_ENABLED,
            .on_custom_data = webrtc_data_handler,
            .manual_ch_create = true, // Disable esp_peer create data channel automatically
            .extra_cfg = &peer_cfg,
            .extra_size = sizeof(peer_cfg),
        },
        .signaling_cfg.extra_cfg = &openai_cfg,
        .signaling_cfg.extra_size = sizeof(openai_cfg),
        .peer_impl = esp_peer_get_default_impl(),
        .signaling_impl = esp_signaling_get_openai_signaling(),
    };
    int ret = esp_webrtc_open(&cfg, &webrtc);
    if (ret != 0) {
        ESP_LOGE(TAG, "Fail to open webrtc");
        oled_display_status("ERR: Open");
        return ret;
    }
    // Set media provider
    esp_webrtc_media_provider_t media_provider = {};
    media_sys_get_provider(&media_provider);
    esp_webrtc_set_media_provider(webrtc, &media_provider);

    // Set event handler
    esp_webrtc_set_event_handler(webrtc, webrtc_event_handler, NULL);

    // Start webrtc - signaling runs inside, reporting its own stages
    ret = esp_webrtc_start(webrtc);
    if (ret != 0) {
        ESP_LOGE(TAG, "Fail to start webrtc");
        oled_display_status("ERR: Start");
    }
    return ret;
}

void query_webrtc(void)
{
    if (webrtc) {
        esp_webrtc_query(webrtc);
    }
}

int stop_webrtc(void)
{
    if (webrtc) {
        esp_webrtc_handle_t handle = webrtc;
        webrtc = NULL;
        esp_webrtc_close(handle);
    }
    return 0;
}

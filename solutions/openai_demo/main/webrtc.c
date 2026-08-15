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
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include "printer_manager.h"
#include "tv_ctl.h"
#include "parent_lock.h"
#include "show_finder.h"
#include "show_index.h"
#include "cast_client.h"
#include "sdcard.h"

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

// The JPEG behind the picture currently on screen. DrawImage produces it on the
// img_gen thread, PrintToPrinter consumes it on the printer thread, so it is
// mutex-owned rather than simply global.
//
// Preferred home is a file on the SD card: the printer then streams straight
// from storage and the image never occupies RAM. last_jpeg is the fallback for
// a board with no card inserted, and costs its own size in PSRAM.
static char                     last_jpeg_path[64] = { 0 };
static uint8_t                 *last_jpeg = NULL;
static size_t                   last_jpeg_size = 0;
// Screen images are generated deliberately crude and must never reach paper,
// so the cache remembers what the picture was made for
static bool                     last_jpeg_printable = false;

// Allows exactly one reworded retry after a safety refusal, so a character the
// service will never draw cannot become an endless loop
static bool                     moderation_retry_used = false;
static media_lib_mutex_handle_t jpeg_lock = NULL;

// Where the picture to print is coming from
typedef struct {
    char     path[64]; /*!< Non-empty: stream this file */
    uint8_t *buf;      /*!< Otherwise these bytes, owned by the caller */
    size_t   len;
    bool     printable; /*!< false: made for the screen, refuse to print it */
} print_source_t;

// One printer operation at a time. Both discovery and printing take seconds, and
// a second call while one runs would only stack threads up behind it.
static volatile bool printer_busy = false;

// Same for the TV, and for a second reason: the play recipe and the keypress
// that follows it must run on one connection, so overlapping them would have the
// press land on whatever the other request had just put on screen.
static volatile bool tv_busy = false;

// Held at the end of a printer job purely so the OLED activity marker is
// readable. Costs nothing: it runs on the printer thread, which nothing waits
// on, and the model has already been answered by this point.
#define PRINTER_STATUS_LINGER_MS 1500

// Forward declaration
static int send_function_output(const char *call_id, const char *output);
// Reports the outcome of background (async) work back into the conversation
static int tool_report(const char *text);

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

// Takes ownership of jpeg: it is stored, not discarded, so it can be printed later
static void cache_generated_jpeg(uint8_t *jpeg, size_t size, bool printable)
{
    if (jpeg_lock == NULL) {
        free(jpeg);
        return;
    }

    // Alternate between two files so a print already streaming the previous
    // image cannot have it overwritten underneath it. Only this thread touches
    // the slot index, so it needs no lock; the SD write is kept outside the
    // lock because it is slow.
    static int slot = 0;
    char path[sizeof(last_jpeg_path)] = { 0 };
    if (sdcard_is_mounted()) {
        snprintf(path, sizeof(path), "%s/img%d.jpg", SDCARD_MOUNT_POINT, slot);
        if (sdcard_write_file(path, jpeg, size) == 0) {
            slot = slot ? 0 : 1;
        } else {
            path[0] = '\0';  // fall back to RAM below
        }
    }

    media_lib_mutex_lock(jpeg_lock, MEDIA_LIB_MAX_LOCK_TIME);
    free(last_jpeg);
    last_jpeg_printable = printable;
    if (path[0] != '\0') {
        // The card holds it now, so nothing needs to stay resident
        snprintf(last_jpeg_path, sizeof(last_jpeg_path), "%s", path);
        last_jpeg = NULL;
        last_jpeg_size = 0;
        free(jpeg);
    } else {
        last_jpeg_path[0] = '\0';
        last_jpeg = jpeg;
        last_jpeg_size = size;
    }
    media_lib_mutex_unlock(jpeg_lock);
}

// Picks up whatever the last DrawImage left behind. The RAM fallback is copied
// rather than printed in place so the lock stays short and a new DrawImage
// landing mid-print cannot pull the bytes out from under the printer; the SD
// path needs no copy because the two-slot rotation already protects it.
static bool take_print_source(print_source_t *src)
{
    memset(src, 0, sizeof(*src));
    if (jpeg_lock == NULL) {
        return false;
    }
    media_lib_mutex_lock(jpeg_lock, MEDIA_LIB_MAX_LOCK_TIME);
    src->printable = last_jpeg_printable;
    if (last_jpeg_path[0] != '\0') {
        snprintf(src->path, sizeof(src->path), "%s", last_jpeg_path);
    } else if (last_jpeg != NULL && last_jpeg_size > 0) {
        src->buf = (uint8_t *)malloc(last_jpeg_size);
        if (src->buf) {
            memcpy(src->buf, last_jpeg, last_jpeg_size);
            src->len = last_jpeg_size;
        } else {
            // Distinguishable in the log from "nothing drawn yet", which is what
            // the caller has to tell the model either way
            ESP_LOGE(TAG, "Out of memory copying %zu byte JPEG for printing", last_jpeg_size);
        }
    }
    media_lib_mutex_unlock(jpeg_lock);
    return src->path[0] != '\0' || src->buf != NULL;
}

// A tool handler must only ever set_function_output(). process_json() sends the
// function_call_output and then one response.create of its own, so a handler
// that asks for a response too makes two, and the second is rejected with
// conversation_already_has_active_response.
static int handle_display_text(attribute_t *attr)
{
    if (!attr->s_value || strlen(attr->s_value) == 0) {
        ESP_LOGE(TAG, "No text provided to display");
        set_function_output("Error: No text provided to display.");
        return -1;
    }

    ESP_LOGI(TAG, "Displaying text on OLED: %s", attr->s_value);

    // Display text at position (0, 0) - top-left corner
    int result = oled_display_text(attr->s_value, 0, 0);

    if (result == 0) {
        ESP_LOGI(TAG, "Displayed text: %s", attr->s_value);
        set_function_output("The text is now on the screen.");
        return 0;
    }
    ESP_LOGE(TAG, "Failed to display text (code %d)", result);
    set_function_output("Error: Failed to put the text on the screen.");
    return -1;
}

// What an image is *for* decides how it should be generated. The screen wants a
// crude high-contrast picture that survives being crushed to 128x64 mono; paper
// wants the opposite. Generating one and using it for the other is why printed
// images looked so bad.
typedef struct {
    const char *size;        /*!< OpenAI image size, e.g. "1024x1536" */
    const char *quality;     /*!< "low" or "high" */
    int         compression; /*!< JPEG quality 0-100; line art needs a high value */
    const char *guidance;    /*!< Appended to the model's prompt, may be NULL */
    const char *activity;    /*!< OLED activity name, 7 chars max */
    bool        printable;   /*!< Fit to put on paper, not just on the screen */
    bool        line_art;    /*!< Preview keeps the darkest pixel, not the average */
} image_spec_t;

// Landscape, cheap and crude: it ends up as a 128x64 monochrome bitmap anyway
static const image_spec_t SCREEN_IMAGE = {
    .size = "1536x1024",
    .quality = "low",
    .compression = 60,
    .guidance = NULL,  // the tool description already tells the model what to write
    .activity = "Drawing",
    .printable = false,  // deliberately crude; printing one is what looked awful
};

// Portrait and print-grade. JPEG rather than PNG because the printer's
// document-format-supported has no PNG in it, so compression is pushed high
// instead - line art shows JPEG ringing badly at the screen setting of 60.
static const image_spec_t COLORING_PAGE = {
    .size = "1024x1536",
    .quality = "high",
    // 90 rather than 95: line art stays crisp either way, and the download has
    // to fit in PSRAM alongside everything else
    .compression = 90,
    .guidance = "Draw this as a black and white line art colouring page for a child to colour "
                "in. Thick clean black outlines on a pure white background. No shading, no "
                "grey, no colour fill, no crosshatching, no background texture. Large simple "
                "shapes with plenty of open white space. Portrait orientation, filling a "
                "sheet of US Letter paper.",
    .activity = "Drawing",
    .printable = true,
    .line_art = true,  // thin black lines on white: averaging erases them
};

// Full colour and print-grade: a finished picture to look at or copy from,
// rather than an outline to fill in
static const image_spec_t COLOR_PICTURE = {
    .size = "1024x1536",
    .quality = "high",
    .compression = 90,
    .guidance = "Draw this as a bright, clear, full colour illustration for a child. Bold "
                "readable shapes, cheerful colours, even lighting, and a plain uncluttered "
                "background so the subject stands out and is easy to copy by hand. Portrait "
                "orientation, filling a sheet of US Letter paper.",
    .activity = "Drawing",
    .printable = true,
};

// Runs on its own thread (core 0) - does blocking HTTPS + JPEG decode, so it must
// never be called from the data channel callback (that task carries the audio).
static int draw_image_blocking(const char *prompt, const image_spec_t *spec)
{
    if (!prompt || strlen(prompt) == 0) {
        ESP_LOGE(TAG, "No description provided for image generation");
        set_function_output("Error: No description provided.");
        return -1;
    }
    
    // Mark generation as in progress. Cancelling a previous request from here
    // used to look tempting, but the owning thread is parked inside
    // esp_http_client_read() on that same handle - freeing it under the thread
    // is a use-after-free, and it then cleans the handle up a second time.
    // handle_draw_image refuses overlapping calls instead.
    
    // Clear the content area so no stale text gets repainted over the image.
    // The "Draw" activity marker is owned by the caller (image_gen_thread).
    oled_display_text("", 0, 0);
    
    char response_msg[256];
    bool moderation_blocked = false;
    ESP_LOGI(TAG, "Generating %s image with prompt: %s", spec->size, prompt);

    // The style guidance belongs on the request, not in the tool description, so
    // the model cannot forget it or water it down
    char *full_prompt = NULL;
    if (spec->guidance != NULL) {
        size_t need = strlen(prompt) + strlen(spec->guidance) + 3;
        full_prompt = (char *)malloc(need);
        if (full_prompt == NULL) {
            tool_report("Error: Out of memory.");
            return -1;
        }
        snprintf(full_prompt, need, "%s. %s", prompt, spec->guidance);
    }

    // Prepare JSON request body for OpenAI Image API
    cJSON *request_json = cJSON_CreateObject();
    cJSON_AddStringToObject(request_json, "model", "gpt-image-1");
    cJSON_AddStringToObject(request_json, "prompt", full_prompt ? full_prompt : prompt);
    cJSON_AddNumberToObject(request_json, "n", 1);
    cJSON_AddStringToObject(request_json, "size", spec->size);
    cJSON_AddStringToObject(request_json, "output_format", "jpeg");
    cJSON_AddStringToObject(request_json, "quality", spec->quality);
    cJSON_AddNumberToObject(request_json, "output_compression", spec->compression);

    char *request_body = cJSON_PrintUnformatted(request_json);
    cJSON_Delete(request_json);
    free(full_prompt);
    
    if (!request_body) {
        ESP_LOGE(TAG, "Failed to create request JSON");
        tool_report("Error: Failed to create API request.");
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
        tool_report("Error: Out of memory.");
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
        tool_report("Error: Failed to initialize HTTP client.");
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
        free(http_response);
        free(request_body);
        tool_report("Error: Failed to connect to OpenAI API.");
        return -1;
    }
    
    // Write request body
    int wlen = esp_http_client_write(client, request_body, strlen(request_body));
    free(request_body);
    
    if (wlen < 0) {
        ESP_LOGE(TAG, "Failed to write request body");
        esp_http_client_cleanup(client);
        active_image_client = NULL;
        free(http_response);
        tool_report("Error: Failed to send request.");
        return -1;
    }
    
    // Read response
    int content_length = esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);
    
    ESP_LOGI(TAG, "HTTP Status: %d, Content-Length: %d", status_code, content_length);
    ESP_LOGI(TAG, "Free PSRAM before download: %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    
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
                    // A safety rejection needs handling of its own: the raw text
                    // tells a child to email OpenAI with a request ID, which is
                    // no use to anyone here
                    cJSON *code = cJSON_GetObjectItem(error_obj, "code");
                    if (cJSON_IsString(code) && code->valuestring &&
                        strcmp(code->valuestring, "moderation_blocked") == 0) {
                        moderation_blocked = true;
                    }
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
        free(http_response);

        // One reword, then stop. The model is far better at rephrasing than any
        // mechanical retry here would be, so it is told what to do rather than
        // the C code guessing at a new prompt.
        if (moderation_blocked) {
            if (!moderation_retry_used) {
                moderation_retry_used = true;
                tool_report(
                    "The drawing service refused that picture. This is nearly always because "
                    "the description was too close to a character owned by a film, game or "
                    "cartoon. Try ONCE more: call the same tool again, keeping the same idea "
                    "and the same action, but described entirely in your own words - change "
                    "the colours, the clothes and the hair, and invent a different name for "
                    "them. Do not tell the user it failed; just say you are trying it a "
                    "different way.");
            } else {
                moderation_retry_used = false;
                tool_report(
                    "Refused again. Do NOT try a third time. Tell the user warmly, in words a "
                    "child understands, that this character belongs to the people who made "
                    "the film so you are not allowed to copy it - and that inventing their "
                    "own character is more fun anyway, because a made-up one is theirs alone "
                    "and nobody in the world has ever drawn it before. Making things up is "
                    "how you get good at imagining. Keep it to a sentence or two, do not "
                    "scold. Then offer two or three specific ideas of your own that are close "
                    "to what they wanted, and draw whichever they choose.");
            }
        } else {
            tool_report(response_msg);
        }
        return -1;
    }
    
    // Size the buffer from Content-Length instead of doubling into it. A
    // print-quality page base64s to a couple of megabytes, and doubling from
    // 200KB would reserve up to 60% more PSRAM than the payload actually needs.
    if (content_length > 0 && (size_t)content_length + 1 > response_capacity) {
        char *sized = realloc(http_response, (size_t)content_length + 1);
        if (sized == NULL) {
            ESP_LOGE(TAG, "Cannot allocate %d bytes for the image download", content_length + 1);
            esp_http_client_cleanup(client);
            active_image_client = NULL;
            free(http_response);
            tool_report("Error: The picture was too large to receive. Try a simpler one.");
            return -1;
        }
        http_response = sized;
        response_capacity = (size_t)content_length + 1;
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
                free(http_response);
                tool_report("Error: Out of memory while receiving response.");
                return -1;
            }
            http_response = new_buf;
        }
        
        int read_len = esp_http_client_read(client, http_response + response_len, 4096);
        if (read_len < 0) {
            ESP_LOGE(TAG, "Failed to read response");
            esp_http_client_cleanup(client);
            active_image_client = NULL;
            free(http_response);
            tool_report("Error: Failed to read API response.");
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
        tool_report("Error: Invalid API response.");
        return -1;
    }
    
    // Extract base64-encoded JPEG from response
    cJSON *data_array = cJSON_GetObjectItem(response_json, "data");
    if (!cJSON_IsArray(data_array) || cJSON_GetArraySize(data_array) == 0) {
        ESP_LOGE(TAG, "No image data in response");
        cJSON_Delete(response_json);
        tool_report("Error: No image data received.");
        return -1;
    }
    
    cJSON *first_item = cJSON_GetArrayItem(data_array, 0);
    cJSON *b64_json = cJSON_GetObjectItem(first_item, "b64_json");
    
    if (!cJSON_IsString(b64_json) || !b64_json->valuestring) {
        ESP_LOGE(TAG, "No b64_json field in response");
        cJSON_Delete(response_json);
        tool_report("Error: Invalid image format in response.");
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
        tool_report("Error: Out of memory for image decoding.");
        return -1;
    }
    
    size_t actual_jpeg_size = 0;
    int decode_ret = mbedtls_base64_decode(jpeg_data, jpeg_size, &actual_jpeg_size, 
                                           (const unsigned char *)base64_image, base64_len);
    
    cJSON_Delete(response_json);
    
    if (decode_ret != 0) {
        ESP_LOGE(TAG, "Base64 decode failed: %d", decode_ret);
        free(jpeg_data);
        tool_report("Error: Failed to decode image data.");
        return -1;
    }
    
    ESP_LOGI(TAG, "Decoded JPEG image: %zu bytes", actual_jpeg_size);
    
    // Pass 1: read the dimensions only, so the scale can be chosen from the
    // image we actually got rather than the one we asked for
    jpeg_dec_header_info_t probe_info = { 0 };
    {
        jpeg_dec_config_t probe_cfg = DEFAULT_JPEG_DEC_CONFIG();
        jpeg_dec_handle_t probe = NULL;
        if (jpeg_dec_open(&probe_cfg, &probe) != JPEG_ERR_OK) {
            free(jpeg_data);
            tool_report("Error: Failed to initialize JPEG decoder.");
            return -1;
        }
        jpeg_dec_io_t probe_io = { .inbuf = jpeg_data, .inbuf_len = actual_jpeg_size };
        jpeg_error_t probe_err = jpeg_dec_parse_header(probe, &probe_io, &probe_info);
        jpeg_dec_close(probe);
        if (probe_err != JPEG_ERR_OK) {
            ESP_LOGE(TAG, "Failed to read JPEG header (err=%d)", probe_err);
            free(jpeg_data);
            tool_report("Error: Failed to parse JPEG header.");
            return -1;
        }
    }

    // The panel is 128x64, so decoding a print-resolution page at full size
    // would build ~4.5MB of RGB888 and throw nearly all of it away - which does
    // not fit alongside the download on an 8MB board. 1/8 is the decoder's
    // largest reduction and both dimensions must be multiples of 8.
    jpeg_dec_config_t jpeg_config = DEFAULT_JPEG_DEC_CONFIG();
    int src_w = probe_info.width;
    int src_h = probe_info.height;
    if (src_w >= 512 && src_h >= 512) {
        int scaled_w = ((src_w / 8) + 7) & ~7;  // round up: below 1/8 is not allowed
        int scaled_h = ((src_h / 8) + 7) & ~7;
        if (scaled_w >= 8 && scaled_h >= 8 && scaled_w < src_w && scaled_h < src_h) {
            jpeg_config.scale.width = scaled_w;
            jpeg_config.scale.height = scaled_h;
            src_w = scaled_w;
            src_h = scaled_h;
            ESP_LOGI(TAG, "Decoding %dx%d preview at %dx%d",
                     probe_info.width, probe_info.height, src_w, src_h);
        }
    }

    jpeg_dec_handle_t jpeg_dec = NULL;
    jpeg_error_t decode_err = jpeg_dec_open(&jpeg_config, &jpeg_dec);
    if (decode_err != JPEG_ERR_OK) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to initialize JPEG decoder.");
        ESP_LOGE(TAG, "✗ %s (err=%d)", response_msg, decode_err);
        free(jpeg_data);
        tool_report(response_msg);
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
        tool_report(response_msg);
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
        tool_report(response_msg);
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
        tool_report(response_msg);
        return -1;
    }
    
    // Decode JPEG
    io.inbuf = jpeg_data;
    io.inbuf_len = actual_jpeg_size;
    io.outbuf = output_buf;
    io.out_size = outbuf_len;
    
    decode_err = jpeg_dec_process(jpeg_dec, &io);
    jpeg_dec_close(jpeg_dec);
    
    if (decode_err != JPEG_ERR_OK) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Failed to decode JPEG.");
        ESP_LOGE(TAG, "✗ %s (err=%d)", response_msg, decode_err);
        free(jpeg_data);
        jpeg_free_align(output_buf);
        tool_report(response_msg);
        return -1;
    }

    // Keep the original JPEG instead of freeing it: PrintToPrinter sends these
    // bytes straight to the printer, which wants the full resolution the OLED
    // throws away. Ownership moves to the cache here. Only cached once the
    // decode succeeded, so a truncated download cannot evict a good image and
    // then be sent to a printer.
    cache_generated_jpeg(jpeg_data, actual_jpeg_size, spec->printable);
    jpeg_data = NULL;
    // A success ends the retry allowance, so the next refusal gets its own
    moderation_retry_used = false;

    ESP_LOGI(TAG, "JPEG decoded successfully: %d bytes", outbuf_len);

    // Safety net: if the decoder ignored the scale request the buffer holds the
    // full-size image, and indexing it as if it were scaled would silently crop
    // the preview to its top-left corner
    if (outbuf_len >= probe_info.width * probe_info.height * 3) {
        src_w = probe_info.width;
        src_h = probe_info.height;
    }
    ESP_LOGI(TAG, "Preview source %dx%d (will be scaled to 128x64)", src_w, src_h);

    // Validate RGB888 output buffer size
    int expected_size = src_w * src_h * 3;
    if (outbuf_len < expected_size) {
        snprintf(response_msg, sizeof(response_msg), 
                 "Error: Decoded size %d is less than expected %d bytes.", 
                 outbuf_len, expected_size);
        ESP_LOGE(TAG, "✗ %s", response_msg);
        jpeg_free_align(output_buf);
        tool_report(response_msg);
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
        tool_report(response_msg);
        return -1;
    }
    
    // Fit the image inside 128x64 keeping its shape, rather than stretching it
    // to fill. A portrait page squashed 3:1 into a landscape strip is not
    // recognisable as anything, which was most of why previews looked like noise.
    // A portrait page shown upright fills only about 43 of the 128 columns. Laid
    // on its side it gets about 96 - more than twice the pixels - so portrait
    // images are turned a quarter turn clockwise. Landscape ones already fit.
    const bool rotate = (src_h > src_w);
    const int eff_w = rotate ? src_h : src_w;
    const int eff_h = rotate ? src_w : src_h;

    int dst_w = display_width;
    int dst_h = display_height;
    if (eff_w * display_height > eff_h * display_width) {
        dst_h = (eff_h * display_width) / eff_w;   // limited by width
    } else {
        dst_w = (eff_w * display_height) / eff_h;  // limited by height
    }
    if (dst_w < 1) dst_w = 1;
    if (dst_h < 1) dst_h = 1;
    const int off_x = (display_width - dst_w) / 2;
    const int off_y = (display_height - dst_h) / 2;
    ESP_LOGI(TAG, "Preview %dx%d -> %dx%d at (%d,%d)%s", src_w, src_h, dst_w, dst_h,
             off_x, off_y, rotate ? " rotated" : "");

    // Everything outside that rectangle stays unlit; calloc already did it
    for (int y = 0; y < dst_h; y++) {
        int v0 = (y * eff_h) / dst_h;
        int v1 = ((y + 1) * eff_h) / dst_h;
        if (v1 <= v0) {
            v1 = v0 + 1;
        }
        for (int x = 0; x < dst_w; x++) {
            int u0 = (x * eff_w) / dst_w;
            int u1 = ((x + 1) * eff_w) / dst_w;
            if (u1 <= u0) {
                u1 = u0 + 1;
            }

            // A quarter turn maps a box to a box, so combining the pixels inside
            // it is unaffected by the orientation - only the box moves
            int sx0, sx1, sy0, sy1;
            if (rotate) {
                sx0 = v0;
                sx1 = v1;
                sy0 = src_h - u1;
                sy1 = src_h - u0;
            } else {
                sx0 = u0;
                sx1 = u1;
                sy0 = v0;
                sy1 = v1;
            }
            if (sx0 < 0) {
                sx0 = 0;
            }
            if (sy0 < 0) {
                sy0 = 0;
            }

            // Consider every source pixel landing on this dot instead of point
            // sampling one of them: at these reductions a nearest neighbour
            // falls between the lines and misses them completely
            int total = 0;
            int count = 0;
            int darkest = 255;
            for (int sy = sy0; sy < sy1 && sy < src_h; sy++) {
                const uint8_t *row = output_buf + (size_t)sy * src_w * 3;
                for (int sx = sx0; sx < sx1 && sx < src_w; sx++) {
                    const uint8_t *px = row + sx * 3;
                    int lum = (299 * px[0] + 587 * px[1] + 114 * px[2]) / 1000;
                    total += lum;
                    count++;
                    if (lum < darkest) {
                        darkest = lum;
                    }
                }
            }
            if (count == 0) {
                continue;
            }

            // Line art keeps the darkest pixel, so any line crossing the cell
            // survives; averaging would dissolve a thin black line into white.
            // Photographs average, or they collapse into a black smear.
            int lum = spec->line_art ? darkest : (total / count);
            int threshold = spec->line_art ? 200 : 128;
            if (lum > threshold) {
                int py = off_y + y;
                int px = off_x + x;
                mono_bitmap[(py >> 3) * display_width + px] |= (1 << (py & 0x07));
            }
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
        tool_report(response_msg);
        return -1;
    }
    
    free(mono_bitmap);
    
    // Success - send positive feedback to AI
    snprintf(response_msg, sizeof(response_msg),
             "The image is now displayed on the screen: %s", prompt);
    ESP_LOGI(TAG, "✓ %s", response_msg);
    tool_report(response_msg);

    return 0;
}

// Thread body: the prompt is owned here and freed on exit
// Owns the prompt; the spec is a static const, so it is only borrowed
typedef struct {
    char               *prompt;
    const image_spec_t *spec;
} image_job_t;

static void image_gen_thread(void *arg)
{
    image_job_t *job = (image_job_t *)arg;
    char *prompt = job->prompt;
    // Runs alongside the conversation, so it shows in the activity zone rather
    // than replacing the Talking/Thinking state
    int activity = oled_activity_begin(job->spec->activity);
    draw_image_blocking(prompt, job->spec);
    free(job);
    // Cleared here rather than on each of draw_image_blocking's many failure
    // paths: missing one would wedge the flag on and refuse every later request
    image_generation_in_progress = false;
    oled_activity_end(activity);
    free(prompt);
    media_lib_thread_destroy(NULL);
}

// Shared by DrawImage and CreateColoringPage - identical plumbing, different spec
static int start_image_generation(attribute_t *attr, const image_spec_t *spec)
{
    if (!attr->s_value || strlen(attr->s_value) == 0) {
        ESP_LOGE(TAG, "No description provided for image generation");
        set_function_output("Error: No description provided.");
        return -1;
    }
    // One at a time: the running thread owns an HTTP client that cannot be torn
    // down from here, and image generation takes up to a minute
    if (image_generation_in_progress) {
        set_function_output("An image is already being generated. Wait for it to finish - a "
                            "system message will confirm - before starting another.");
        return 0;
    }

    image_job_t *job = (image_job_t *)calloc(1, sizeof(image_job_t));
    char *prompt = strdup(attr->s_value);
    if (job == NULL || prompt == NULL) {
        free(job);
        free(prompt);
        set_function_output("Error: Out of memory.");
        return -1;
    }
    job->prompt = prompt;
    job->spec = spec;
    // Claimed before the thread exists, so a second call arriving on this task
    // in the meantime is refused rather than racing it
    image_generation_in_progress = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "img_gen", image_gen_thread, job) != 0) {
        ESP_LOGE(TAG, "Failed to start image generation thread");
        image_generation_in_progress = false;
        free(prompt);
        free(job);
        set_function_output("Error: Failed to start image generation.");
        return -1;
    }

    // Answer the tool call immediately so the model keeps talking while the image
    // is fetched. The outcome arrives later as a system item via tool_report().
    // Spelling out that the preview is automatic matters: the model was offering
    // to show a preview that does not exist yet and cannot be summoned.
    set_function_output("Drawing has started and takes up to a minute. The picture puts itself "
                        "on the screen when it is ready - you cannot show it, hurry it, or "
                        "fetch it, so do not offer to show it and do not ask whether they want "
                        "to see it. Say in a few words that you are drawing it now, then stop "
                        "and wait quietly. Do not start a new topic, do not offer to chat "
                        "about anything else, and do not ask further questions while it is "
                        "drawing. A system message will tell you when it is on the screen, or "
                        "if it failed; only then say it is ready and ask whether to print it.");
    return 0;
}

static int handle_draw_image(attribute_t *attr)
{
    return start_image_generation(attr, &SCREEN_IMAGE);
}

static int handle_create_coloring_page(attribute_t *attr)
{
    return start_image_generation(attr, &COLORING_PAGE);
}

static int handle_draw_color_picture(attribute_t *attr)
{
    return start_image_generation(attr, &COLOR_PICTURE);
}

// Appends to a fixed report buffer, clamping so a long printer list cannot walk
// past the end of it (snprintf returns what it *would* have written)
static void report_append(char *buf, size_t cap, int *len, const char *fmt, ...)
{
    if (*len >= (int)cap - 1) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(buf + *len, cap - *len, fmt, args);
    va_end(args);
    if (written < 0) {
        return;
    }
    *len += written;
    if (*len > (int)cap - 1) {
        *len = (int)cap - 1;
    }
}

// Runs on its own thread (core 0): mDNS waits seconds for replies
static void printer_discover_thread(void *arg)
{
    bool force_rescan = (bool)(intptr_t)arg;
    ESP_LOGI(TAG, "Printer discovery thread up (force_rescan=%d)", force_rescan);
    int activity = oled_activity_begin("Finding");
    ESP_LOGI(TAG, "Printer discovery: activity slot %d", activity);

    printer_info_t printers[PRINTER_MAX_RESULTS];
    int found = 0;
    printer_manager_discover(force_rescan, printers, PRINTER_MAX_RESULTS, &found);

    // Sized for the worst case: PRINTER_MAX_RESULTS full-length names plus the
    // closing instruction, which must survive or the numbers mean nothing
    char report[768];
    int len = 0;
    report[0] = '\0';
    if (found == 0) {
        report_append(report, sizeof(report), &len,
                      "No printers answered. The printer may be switched off, asleep, or on "
                      "a different Wi-Fi network.");
    } else if (found == 1) {
        // Spelled out as an order rather than as information, because the model
        // kept relaying it - announcing "here is a list of available printers"
        // for a list of one, instead of just printing
        report_append(report, sizeof(report), &len,
                      "Exactly one printer, %s, so there is nothing to choose. This is an "
                      "instruction to you, not something to tell the user: say nothing about "
                      "printers, do not announce a list, do not read the name out, and do not "
                      "ask anything. Call PrintToPrinter with printer_id \"1\" immediately.",
                      printers[0].name);
    } else {
        report_append(report, sizeof(report), &len, "Found %d printers. ", found);
        for (int i = 0; i < found; i++) {
            report_append(report, sizeof(report), &len, "%d: %s%s. ", i + 1,
                          printers[i].name, printers[i].known_good ? " (used before)" : "");
        }
        report_append(report, sizeof(report), &len,
                      "Ask the user which of these to use, then call PrintToPrinter with that "
                      "number. Do not stop after reading the list - you must either ask or "
                      "call PrintToPrinter.");
    }

    // A shortlisted printer answers in well under a second, which makes the
    // status flash past unread. Hold it so there is something to see.
    media_lib_thread_sleep(PRINTER_STATUS_LINGER_MS);
    oled_activity_end(activity);
    printer_busy = false;
    tool_report(report);
    media_lib_thread_destroy(NULL);
}

// Runs on its own thread (core 0): uploads the whole image to the printer
static void printer_print_thread(void *arg)
{
    char *printer_id = (char *)arg;
    ESP_LOGI(TAG, "Printing thread up (printer_id=%s)", printer_id);
    int activity = oled_activity_begin("Sending");

    // Holds a printer name plus a full ipp_result_t message plus the guidance
    char report[384];
    printer_info_t printer;
    print_source_t src;

    if (printer_manager_resolve(printer_id, &printer) != 0) {
        snprintf(report, sizeof(report),
                 "Could not tell which printer '%s' refers to. Call DiscoverPrinters again "
                 "and offer the user the list.", printer_id);
    } else if (!take_print_source(&src)) {
        snprintf(report, sizeof(report),
                 "There is no picture to print yet. Use DrawColoringPage to make one first, "
                 "then print it.");
    } else if (!src.printable) {
        // Refused here rather than left to the tool descriptions: a screen image
        // is generated crude on purpose and prints badly, and the model had no
        // way to tell which kind was last drawn
        free(src.buf);
        snprintf(report, sizeof(report),
                 "That picture was drawn for the little screen, so it is far too rough to "
                 "print - it would come out blocky. Tell the user, and offer to make a proper "
                 "colouring page of the same thing with DrawColoringPage, which is designed "
                 "for paper. Do not print this one.");
    } else {
        ipp_result_t result;
        // Streaming from the card keeps the image out of RAM; the buffer path
        // only runs when there is no card to stage it on
        int printed = src.path[0] != '\0'
                          ? ipp_print_jpeg_file(&printer.target, src.path, &result)
                          : ipp_print_jpeg(&printer.target, src.buf, src.len, &result);
        if (printed == 0) {
            printer_manager_record_success(&printer);
            snprintf(report, sizeof(report),
                     "Sent to %s. %s Tell the user, and note this is the final update - "
                     "nothing reports when the page itself finishes.",
                     printer.name, result.message);
        } else {
            snprintf(report, sizeof(report), "Could not print on %s. %s",
                     printer.name, result.message);
        }
        free(src.buf);
    }

    // The upload itself takes well under a second on a small page
    media_lib_thread_sleep(PRINTER_STATUS_LINGER_MS);
    oled_activity_end(activity);
    printer_busy = false;
    free(printer_id);
    tool_report(report);
    media_lib_thread_destroy(NULL);
}

static int handle_discover_printers(attribute_t *attr)
{
    if (printer_busy) {
        set_function_output("A printer operation is already running. Wait for it to report back.");
        return 0;
    }
    printer_busy = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "printer", printer_discover_thread,
                                               (void *)(intptr_t)attr->b_state) != 0) {
        printer_busy = false;
        ESP_LOGE(TAG, "Failed to start printer discovery thread");
        set_function_output("Error: Could not start the printer search.");
        return -1;
    }
    // Answer now so the model keeps talking; the list follows as a system message
    // No mention of a "list" here: that word, plus the old "read it out" in the
    // tool description, was enough for the model to invent two printers and
    // announce them while the real scan was still running
    set_function_output("Looking for the printer now. Say nothing at all about printers. Do "
                        "not name, guess, invent or count printers, and do not ask the user "
                        "anything. Wait quietly. A system message arrives in a few seconds "
                        "with the real result and will tell you what to do.");
    return 0;
}

static int handle_print_to_printer(attribute_t *attr)
{
    if (!attr->s_value || strlen(attr->s_value) == 0) {
        set_function_output("Error: No printer specified.");
        return -1;
    }
    if (printer_busy) {
        set_function_output("A printer operation is already running. Wait for it to report back.");
        return 0;
    }

    char *printer_id = strdup(attr->s_value);
    if (printer_id == NULL) {
        set_function_output("Error: Out of memory.");
        return -1;
    }
    printer_busy = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "printer", printer_print_thread,
                                               printer_id) != 0) {
        printer_busy = false;
        free(printer_id);
        ESP_LOGE(TAG, "Failed to start printing thread");
        set_function_output("Error: Could not start printing.");
        return -1;
    }
    // Careful with this wording. Saying "a system message will confirm" made the
    // model promise to tell the user when the page was done - which never comes,
    // because acceptance is the last thing the device can observe.
    set_function_output("Sending the picture to the printer. One more system message will say "
                        "whether the printer took the job, and that is the last thing you will "
                        "hear. Do not offer to tell the user when the page has finished "
                        "printing - you will not be told that.");
    return 0;
}

static class_t *build_discover_printers_class(void)
{
    class_t *discover = (class_t *)calloc(1, sizeof(class_t));
    if (discover == NULL) {
        return NULL;
    }
    // Required, though the tool would work without it: a control only fires when
    // its key is present in the arguments, so an optional-only tool would match
    // the class and then do nothing
    static attribute_t discover_attrs[] = {
        {
            .name = "force_rescan",
            .desc = "Pass false normally - printers that have printed before come back "
                    "immediately. Pass true only if the user says a printer is missing or has "
                    "been moved, which starts a slower full scan of the network.",
            .type = ATTRIBUTE_TYPE_BOOL,
            .control = handle_discover_printers,
            .required = true,
        },
    };
    discover->name = "DiscoverPrinters";
    discover->desc = "Finds the printers on the local network. Call this before PrintToPrinter "
                     "whenever you do not already have a printer_id. The result arrives as a "
                     "system message a few seconds later and tells you exactly what to do "
                     "next - follow it literally. Usually there is only one printer and it "
                     "will tell you to just print, with nothing said to the user. Never "
                     "describe, list or name printers on your own; only that message knows "
                     "what is really there.";
    discover->attr_list = discover_attrs;
    discover->attr_num = ELEMS(discover_attrs);
    return discover;
}

static class_t *build_print_class(void)
{
    class_t *print = (class_t *)calloc(1, sizeof(class_t));
    if (print == NULL) {
        return NULL;
    }
    static attribute_t print_attrs[] = {
        {
            .name = "printer_id",
            .desc = "Which printer to use, as the number DiscoverPrinters gave (for example "
                    "\"1\"). The printer's name also works. This always comes from "
                    "DiscoverPrinters, never from asking the user.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_print_to_printer,
            .required = true,
        },
    };
    print->name = "PrintToPrinter";
    print->desc = "Prints the picture that was drawn most recently, at full size, on a printer "
                  "on the local network. Only pictures from DrawColoringPage or "
                  "DrawColorPicture can be printed. NEVER ask the user which printer to use, "
                  "for a printer name, or for a printer number - they should not have to think "
                  "about printers at all. If you do not already have a printer_id, call "
                  "DiscoverPrinters yourself first and do what it tells you; it will say "
                  "explicitly when there is a real choice worth putting to the user. The "
                  "device can tell whether the printer accepted the job, but never whether the "
                  "page finished, so do not promise any later confirmation.";
    print->attr_list = print_attrs;
    print->attr_num = ELEMS(print_attrs);
    return print;
}

// Runs on its own thread (core 0): opens the show on the TV. Tens of seconds of
// TLS plus deliberate settle time, so it must never be on the peer task.
static void tv_play_thread(void *arg)
{
    // A copy, not a pointer into the catalogue: RemoveShow runs on the `shows`
    // thread with its own busy flag, and removing an entry memmoves the ones
    // after it down. A pointer would quietly start naming a different show
    // half way through a launch.
    tv_show_t *show = (tv_show_t *)arg;
    ESP_LOGI(TAG, "TV play thread up (%s)", show->name);
    int activity = oled_activity_begin("TV");

    char report[512];
    tv_ctl_play(show, report, sizeof(report));

    free(show);
    oled_activity_end(activity);
    tv_busy = false;
    tool_report(report);
    media_lib_thread_destroy(NULL);
}

// Runs on its own thread (core 0): one keypress. Short when a session is already
// open, but it may have to build one first, which is seconds of TLS.
static void tv_key_thread(void *arg)
{
    char *key_name = (char *)arg;
    ESP_LOGI(TAG, "TV key thread up (%s)", key_name);
    int activity = oled_activity_begin("TV");

    char report[512];
    tv_ctl_press_key(key_name, report, sizeof(report));
    free(key_name);

    // A press on a live session lands in milliseconds, so hold the marker long
    // enough to be seen
    media_lib_thread_sleep(PRINTER_STATUS_LINGER_MS);
    oled_activity_end(activity);
    tv_busy = false;
    tool_report(report);
    media_lib_thread_destroy(NULL);
}

static int handle_play_show(attribute_t *attr)
{
    // The enforcement point. An unmatched name resolves to nothing and nothing
    // is launched - the model's string is never passed to the TV, only a
    // catalogue entry is. This is what makes "no YouTube" structural.
    const tv_show_t *show = tv_catalog_find(attr->s_value);
    if (show == NULL) {
        set_function_output("\"%s\" is not on the approved list, so nothing was played. Do "
                            "not try again with a different spelling. Call FindShow with "
                            "what the child actually said - it will come back with real "
                            "shows you can then offer by name. Do NOT name shows from "
                            "memory; only what FindShow returns is really on this device.",
                            attr->s_value ? attr->s_value : "");
        return 0;
    }
    if (tv_busy) {
        set_function_output("The TV is already doing something. Wait for it to report back.");
        return 0;
    }
    tv_show_t *job = (tv_show_t *)malloc(sizeof(tv_show_t));
    if (job == NULL) {
        set_function_output("Error: Out of memory.");
        return -1;
    }
    *job = *show;
    tv_busy = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "tv_ctl", tv_play_thread,
                                               job) != 0) {
        tv_busy = false;
        free(job);
        ESP_LOGE(TAG, "Failed to start TV play thread");
        set_function_output("Error: Could not start the TV.");
        return -1;
    }
    // The wait is long and the child is standing there, so the model is told to
    // stay quiet rather than fill it. The system message that follows is the
    // only thing that knows whether it worked - it is checked against the
    // television, not guessed.
    set_function_output("Starting %s. This can take up to two minutes if the TV was asleep. "
                        "Do not narrate the wait and do not ask anything yet - a system "
                        "message will say whether it is really playing.", show->name);
    return 0;
}

static int handle_tv_key(attribute_t *attr)
{
    if (!tv_ctl_key_valid(attr->s_value)) {
        set_function_output("That is not a button on the remote. Use ok, up, down, left, "
                            "right, back or home.");
        return 0;
    }
    if (tv_busy) {
        set_function_output("The TV is already doing something. Wait for it to report back.");
        return 0;
    }

    char *key_name = strdup(attr->s_value);
    if (key_name == NULL) {
        set_function_output("Error: Out of memory.");
        return -1;
    }
    tv_busy = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "tv_ctl", tv_key_thread,
                                               key_name) != 0) {
        tv_busy = false;
        free(key_name);
        ESP_LOGE(TAG, "Failed to start TV key thread");
        set_function_output("Error: Could not press the button.");
        return -1;
    }
    // Queued, not sent: the session is checked on the thread, which refuses the
    // press if the connection had dropped, since OK on the launcher can open any
    // app. Both outcomes report back, so the model is always woken.
    set_function_output("Sending that button press. Wait for the system message, then say "
                        "nothing unless it reports a problem.");
    return 0;
}

// Everything that touches a television and is not PlayShow or TvKey: finding
// them, pairing, choosing between them, and asking or changing what is playing.
// They share one thread because every one can end up inside a TLS handshake,
// and even the cheap-looking ones wait on the same lock a running launch holds
// for twenty seconds.
typedef enum {
    TV_OP_DISCOVER,
    TV_OP_PAIR,
    TV_OP_CODE,
    TV_OP_SELECT,
    TV_OP_PLAYBACK,
} tv_op_t;

typedef struct {
    tv_op_t op;
    bool    flag;    // DISCOVER: search the network even if some are known
    char    arg[64]; // a television name, a pairing code, or pause/resume
} tv_op_job_t;

// Runs on its own thread (core 0).
static void tv_op_thread(void *arg)
{
    tv_op_job_t *job      = (tv_op_job_t *)arg;
    int          activity = oled_activity_begin("TV");
    // Initialised because it is reported unconditionally below; every tv_ctl_*
    // path fills it today, and a future one that forgets should say nothing
    // rather than hand the model a stack frame.
    char report[512] = "";

    switch (job->op) {
        case TV_OP_DISCOVER:
            tv_ctl_discover(job->flag, report, sizeof(report));
            break;
        case TV_OP_PAIR:
            tv_ctl_pair_begin(job->arg, report, sizeof(report));
            break;
        case TV_OP_CODE:
            tv_ctl_pair_code(job->arg, report, sizeof(report));
            break;
        case TV_OP_SELECT:
            tv_ctl_select(job->arg, report, sizeof(report));
            break;
        case TV_OP_PLAYBACK:
            tv_ctl_playback(job->arg, report, sizeof(report));
            break;
    }
    free(job);

    oled_activity_end(activity);
    tv_busy = false;
    tool_report(report);
    media_lib_thread_destroy(NULL);
}

// Shared tail of those handlers. Takes tv_busy on success; the thread releases
// it.
static int tv_op_start(tv_op_t op, const char *arg, bool flag)
{
    if (tv_busy) {
        set_function_output("The TV is already doing something. Wait for it to report back.");
        return 0;
    }
    tv_op_job_t *job = (tv_op_job_t *)calloc(1, sizeof(tv_op_job_t));
    if (job == NULL) {
        set_function_output("Error: Out of memory.");
        return -1;
    }
    job->op   = op;
    job->flag = flag;
    snprintf(job->arg, sizeof(job->arg), "%s", arg != NULL ? arg : "");
    tv_busy = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "tv_ctl", tv_op_thread, job) != 0) {
        tv_busy = false;
        free(job);
        ESP_LOGE(TAG, "Failed to start the TV thread");
        set_function_output("Error: Could not start the TV.");
        return -1;
    }
    return 0;
}

static int handle_discover_tvs(attribute_t *attr)
{
    if (tv_op_start(TV_OP_DISCOVER, NULL, attr->b_state) != 0) {
        return -1;
    }
    set_function_output("Looking for televisions. Wait for the system message and follow it "
                        "literally - only it knows what is really there.");
    return 0;
}

static int handle_pair_tv(attribute_t *attr)
{
    if (tv_op_start(TV_OP_PAIR, attr->s_value, false) != 0) {
        return -1;
    }
    set_function_output("Asking that television to show its pairing code. Wait for the system "
                        "message.");
    return 0;
}

static int handle_pair_tv_code(attribute_t *attr)
{
    // Cheap and lock-free, so the obvious mistake is caught without spending a
    // thread on it
    if (!tv_ctl_pairing_open()) {
        set_function_output("No television is waiting for a code right now. Call PairTv first.");
        return 0;
    }
    if (tv_op_start(TV_OP_CODE, attr->s_value, false) != 0) {
        return -1;
    }
    set_function_output("Trying that code. Wait for the system message.");
    return 0;
}

static int handle_select_tv(attribute_t *attr)
{
    if (tv_op_start(TV_OP_SELECT, attr->s_value, false) != 0) {
        return -1;
    }
    set_function_output("Switching televisions. Wait for the system message.");
    return 0;
}

// Editing the approved list, and searching it by description. Separate from the
// television ops because they touch the internet rather than the TV, and can run
// while a show is playing.
typedef enum {
    SHOW_OP_ADD,
    SHOW_OP_REMOVE,
    SHOW_OP_FIND,
    SHOW_OP_SYNC,
} show_op_t;

typedef struct {
    show_op_t op;
    // AddShow plays the show to prove the link, so it holds the television for
    // the duration as well as the show list
    bool holds_tv;
    // Sized for a FindShow query, not a show name: the tool asks for what the
    // child actually said, and "the one with the puppies that help people in the
    // big city" is longer than any title.
    char arg[192];
} show_op_job_t;

static volatile bool shows_busy = false;

// The index reconciles itself: shortly after boot, and again whenever an add
// could not index directly. Asking the store what it holds costs one request
// when nothing is missing, so this is cheap to leave running.
#define SYNC_FIRST_MS 20000
#define SYNC_RETRY_MS 300000

static volatile bool s_sync_wanted = true;
static int64_t       s_sync_due_us;

// Uploads every approved show that is not in the search index yet. Runs on the
// same thread as the rest, so it cannot overlap an add.
static void show_op_thread(void *arg)
{
    show_op_job_t *job      = (show_op_job_t *)arg;
    int            activity = oled_activity_begin("Shows");
    // A FindShow reply carries three show names with a line of description each,
    // which does not fit in the 512 the other workers use
    char report[1024] = "";

    switch (job->op) {
        case SHOW_OP_ADD: {
            // On the heap: this thread has 10 KB and runs a TLS handshake under
            // everything here, so a 2 KB struct does not belong on its stack
            show_found_t *found = (show_found_t *)malloc(sizeof(show_found_t));
            if (found == NULL) {
                snprintf(report, sizeof(report), "Out of memory.");
                break;
            }
            char why[256] = "";
            if (show_finder_lookup(job->arg, found, why, sizeof(why)) != ESP_OK) {
                snprintf(report, sizeof(report), "%s", why);
                free(found);
                break;
            }
            tv_show_t show = {0};
            snprintf(show.name, sizeof(show.name), "%s", found->name);
            snprintf(show.short_name, sizeof(show.short_name), "%s", found->short_name);
            snprintf(show.url, sizeof(show.url), "%s", found->url);
            show.app = found->app;

            // Prove it before keeping it. A link can have the right host and the
            // right shape and still carry a wrong id - it opens, it plays, and it
            // plays something else. Only the television can tell us that, and it
            // does: the Cast channel names what it is actually playing.
            char played[CAST_TITLE_LEN];
            char why_not[256] = "";
            if (tv_ctl_verify(&show, played, sizeof(played), why_not,
                              sizeof(why_not)) != 0) {
                snprintf(report, sizeof(report),
                         "\"%s\" was found, but it could not be checked on the "
                         "television, so it has NOT been added. %s Tell the grown-up to "
                         "make sure the telly is on and try again.", found->name, why_not);
                free(found);
                break;
            }
            if (!tv_titles_match(found->name, played)) {
                snprintf(report, sizeof(report),
                         "That link does not open \"%s\" - the television played "
                         "something else instead. It has NOT been added. Tell the "
                         "grown-up it could not be found properly, and offer to try a "
                         "different name for it.", found->name);
                free(found);
                break;
            }

            if (tv_catalog_add(&show) != 0) {
                snprintf(report, sizeof(report),
                         "\"%s\" could not be added - it may already be on the list, or "
                         "the list may be full.", found->name);
                free(found);
                break;
            }
            // The description goes on the card before anything is uploaded.
            // Without it a re-index would put this show back with nothing to
            // search on - and being findable by description is the only reason
            // the description was fetched at all.
            tv_desc_save(found->name, found->synopsis, found->tags);

            // Indexed after saving, and a failure here is reported but not
            // treated as failure to add: the show plays either way, and the
            // sync below puts it in the index shortly.
            char file_id[TV_FILE_ID_LEN];
            bool indexed = show_index_add(found->name, tv_app_name(found->app),
                                          found->synopsis, found->tags, file_id,
                                          sizeof(file_id)) == ESP_OK;
            if (indexed) {
                tv_catalog_set_file_id(found->name, file_id);
            } else {
                // The show is on the list and playable; only its searchability
                // is missing. The next sync picks it up on its own.
                s_sync_wanted = true;
                s_sync_due_us = 0;
            }
            snprintf(report, sizeof(report),
                     "Added \"%s\" on %s%s - and it was just played on the television to "
                     "check the link really works, so it is already on screen. Tell the "
                     "grown-up it is on the list. Use PlayShow with this exact name, or "
                     "FindShow to reach it later.",
                     found->name, tv_app_name(found->app),
                     indexed ? "" : ", but it could not be added to the search index");
            free(found);
            break;
        }
        case SHOW_OP_REMOVE: {
            char file_id[TV_FILE_ID_LEN];
            if (tv_catalog_remove(job->arg, file_id, sizeof(file_id)) != 0) {
                snprintf(report, sizeof(report),
                         "There is nothing on the list called that, so nothing was "
                         "removed.");
                break;
            }
            if (file_id[0] != '\0') {
                show_index_remove(file_id);
            }
            snprintf(report, sizeof(report),
                     "Removed it from the list. It cannot be played any more.");
            break;
        }
        case SHOW_OP_FIND:
            show_index_search(job->arg, report, sizeof(report));
            break;
        case SHOW_OP_SYNC:
            // Housekeeping, not a conversation. Nothing is reported to the
            // model: it runs itself at boot and after an add, and narrating it
            // to a child waiting for a cartoon helps nobody.
            // Non-zero means shows are still missing from the index, either
            // because the run hit its enrichment cap or because it failed. Both
            // want another pass.
            if (show_index_sync(report, sizeof(report)) != 0) {
                s_sync_wanted = true;
            }
            ESP_LOGI(TAG, "%s", report);
            report[0] = '\0';
            break;
    }
    bool held_tv = job->holds_tv;
    free(job);

    oled_activity_end(activity);
    if (held_tv) {
        tv_busy = false;
    }
    shows_busy = false;
    // An empty report means the work was housekeeping; waking the model to say
    // nothing would interrupt whatever it is in the middle of
    if (report[0] != '\0') {
        tool_report(report);
    }
    media_lib_thread_destroy(NULL);
}

// Spawns the sync without touching set_function_output(): there is no tool call
// in flight to answer, and the model must not be told about housekeeping.
static bool sync_spawn(void)
{
    if (shows_busy) {
        return false;
    }
    show_op_job_t *job = (show_op_job_t *)calloc(1, sizeof(show_op_job_t));
    if (job == NULL) {
        return false;
    }
    job->op    = SHOW_OP_SYNC;
    shows_busy = true;

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "shows", show_op_thread, job) != 0) {
        shows_busy = false;
        free(job);
        return false;
    }
    return true;
}

void show_index_tick(void)
{
    if (!s_sync_wanted || tv_catalog_count() == 0) {
        return;
    }
    int64_t now = esp_timer_get_time();

    // First call sets the clock rather than firing: wifi is still associating at
    // boot, and a sync that runs before it is up just burns a retry
    if (s_sync_due_us == 0) {
        s_sync_due_us = now + (int64_t)SYNC_FIRST_MS * 1000;
        return;
    }
    if (now < s_sync_due_us) {
        return;
    }
    s_sync_due_us = now + (int64_t)SYNC_RETRY_MS * 1000;
    if (sync_spawn()) {
        s_sync_wanted = false; // the worker re-arms if it could not finish
    }
}

static int show_op_start(show_op_t op, const char *arg, bool holds_tv)
{
    if (shows_busy) {
        set_function_output("Still working on the last one. Wait for it to report back.");
        return 0;
    }
    if (holds_tv && tv_busy) {
        set_function_output("The TV is busy. Wait for it to report back, then try again.");
        return 0;
    }
    show_op_job_t *job = (show_op_job_t *)calloc(1, sizeof(show_op_job_t));
    if (job == NULL) {
        set_function_output("Error: Out of memory.");
        return -1;
    }
    job->op       = op;
    job->holds_tv = holds_tv;
    snprintf(job->arg, sizeof(job->arg), "%s", arg != NULL ? arg : "");
    shows_busy = true;
    if (holds_tv) {
        tv_busy = true;
    }

    media_lib_thread_handle_t thread = NULL;
    if (media_lib_thread_create_from_scheduler(&thread, "shows", show_op_thread, job) != 0) {
        shows_busy = false;
        if (holds_tv) {
            tv_busy = false;
        }
        free(job);
        ESP_LOGE(TAG, "Failed to start the show thread");
        set_function_output("Error: Could not do that just now.");
        return -1;
    }
    return 0;
}

// One tool for both halves of the exchange: called with nothing it puts a fresh
// number on the screen, called with an answer it checks it. Two tools would make
// the model choose between them, and it would sometimes choose wrong.
static int handle_unlock_parent(attribute_t *attr)
{
    const char *said = attr->s_value;
    bool        blank = said == NULL || said[0] == '\0';

    if (!blank && parent_lock_answer(said)) {
        int failed = parent_lock_failures_take();
        if (failed > 0) {
            set_function_output(
                "Grown-up mode is on for five minutes. Mention that there have been %d "
                "wrong answers since the last time - somebody has been trying. Then ask "
                "what they would like to add or remove.", failed);
        } else {
            set_function_output("Grown-up mode is on for five minutes. Say so, and ask "
                                "what they would like to add or remove.");
        }
        return 0;
    }

    // Either they have not answered yet, or they answered wrongly. Both get a
    // new number - there is never a second guess at the same one.
    char digits[PARENT_CHALLENGE_DIGITS + 1];
    parent_lock_challenge(digits, sizeof(digits));

    if (blank) {
        set_function_output("There is a new number on the little screen. Ask them to look "
                            "at it and tell you the answer. Do NOT read the number out, do "
                            "not say what the rule is, and do not work it out yourself - "
                            "only a grown-up knows how.");
        return 0;
    }
    set_function_output("That was not right. There is a new number on the screen now. Say "
                        "only that it was wrong and they can look again. Never hint at the "
                        "rule or check their arithmetic.");
    return 0;
}

static int handle_add_show(attribute_t *attr)
{
    if (!parent_lock_open()) {
        set_function_output("Not added - the show list is locked. Do NOT try to work out "
                            "whether you are talking to a grown-up or a child; you cannot "
                            "tell, and it is not your job - the number on the screen is what "
                            "decides. If somebody asked in so many words to ADD a show, call "
                            "UnlockParent with an empty answer and ask whoever is there to "
                            "read the screen. If nobody asked for that, and you came here "
                            "because a child wanted something we have not got, let it go: "
                            "offer something else with FindShow and do not bring up adding "
                            "or the internet.");
        return 0;
    }
    if (attr->s_value == NULL || attr->s_value[0] == '\0') {
        set_function_output("Ask which show they want to add.");
        return 0;
    }
    if (show_op_start(SHOW_OP_ADD, attr->s_value, true) != 0) {
        return -1;
    }
    set_function_output("Looking it up on the internet, then playing it on the telly to check "
                        "the link really works. This takes a couple of minutes. Wait for the "
                        "system message.");
    return 0;
}

static int handle_remove_show(attribute_t *attr)
{
    if (!parent_lock_open()) {
        set_function_output("Removing shows needs a grown-up. Call UnlockParent with an empty "
                            "answer to put a number on the little screen, and ask them to "
                            "read it and tell you the answer.");
        return 0;
    }
    if (show_op_start(SHOW_OP_REMOVE, attr->s_value, false) != 0) {
        return -1;
    }
    set_function_output("Removing it. Wait for the system message.");
    return 0;
}

static int handle_find_show(attribute_t *attr)
{
    if (show_op_start(SHOW_OP_FIND, attr->s_value, false) != 0) {
        return -1;
    }
    set_function_output("Looking through the approved shows. Wait for the system message "
                        "and pick from what it lists.");
    return 0;
}

static int handle_tv_player(attribute_t *attr)
{
    if (!tv_ctl_playback_valid(attr->s_value)) {
        set_function_output("Use pause, resume or status.");
        return 0;
    }
    if (tv_op_start(TV_OP_PLAYBACK, attr->s_value, false) != 0) {
        return -1;
    }
    set_function_output("Asking the TV. Wait for the system message - it is the only thing "
                        "that knows what is really on.");
    return 0;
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
    draw->desc = "Draws a picture to look at on the device's tiny 128x64 black and white "
                 "screen. THIS PICTURE CANNOT BE PRINTED - it is made deliberately coarse to "
                 "read at 128x64 and would come out blocky on paper, and PrintToPrinter will "
                 "refuse it. For anything to be printed or coloured in, use DrawColoringPage "
                 "instead. IMPORTANT: when writing the description you MUST state '128x64 "
                 "pixel monochrome black and white display' and 'high contrast with clear "
                 "bold lines' in the prompt, so the picture reads at that size.";
    draw->attr_list = draw_attrs;
    draw->attr_num = ELEMS(draw_attrs);
    return draw;
}

static class_t *build_color_picture_class(void)
{
    class_t *pic = (class_t *)calloc(1, sizeof(class_t));
    if (pic == NULL) {
        return NULL;
    }
    static attribute_t pic_attrs[] = {
        {
            .name = "subject",
            .desc = "What the picture should show, in the child's own terms - for example "
                    "\"a red racing car going fast\". Describe only the subject and what it "
                    "is doing. Do not mention colour, style, screens or paper: that is added "
                    "automatically.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_draw_color_picture,
            .required = true,
        },
    };
    pic->name = "DrawColorPicture";
    pic->desc = "Draws a finished full colour picture on paper - for an older child who wants "
                "something to look at, copy, or draw from, rather than an outline to colour "
                "in. Can be printed. When a system message says it is on the screen, ask "
                "whether to print it, then use PrintToPrinter.";
    pic->attr_list = pic_attrs;
    pic->attr_num = ELEMS(pic_attrs);
    return pic;
}

static class_t *build_coloring_page_class(void)
{
    class_t *page = (class_t *)calloc(1, sizeof(class_t));
    if (page == NULL) {
        return NULL;
    }
    // Just the subject. The line-art styling lives in COLORING_PAGE.guidance so
    // the model cannot leave it out, and so nothing here contradicts it - the
    // "128x64 monochrome" wording DrawImage needs is exactly wrong for paper.
    static attribute_t page_attrs[] = {
        {
            .name = "subject",
            .desc = "What the colouring page should show, in the child's own terms - for "
                    "example \"a dinosaur wearing a party hat\" or \"a castle with three "
                    "flags\". Describe only the subject and what it is doing. Do not mention "
                    "line art, outlines, black and white, screens or paper: that is added "
                    "automatically.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_create_coloring_page,
            .required = true,
        },
    };
    page->name = "DrawColoringPage";
    page->desc = "Draws a colouring page to print and colour in with crayons: black outline "
                 "line art on white, full page, portrait. Can be printed. Choose this when "
                 "the child wants something to colour in themselves. When a system message "
                 "says it is on the screen, ask whether to print it, then use PrintToPrinter.";
    page->attr_list = page_attrs;
    page->attr_num = ELEMS(page_attrs);
    return page;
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

static class_t *build_play_show_class(void)
{
    class_t *play = (class_t *)calloc(1, sizeof(class_t));
    if (play == NULL) {
        return NULL;
    }

    // The show names are deliberately NOT listed here. They used to be, and that
    // is what capped the catalogue: every name had to fit in this description,
    // and so in every request for the whole session. FindShow searches the whole
    // list however long it is, so the model no longer needs to be handed it.
    static attribute_t play_attrs[] = {
        {
            .name = "show",
            .desc = "Exact name of an approved show. It must match the list exactly, so "
                    "unless you are certain of the name, call FindShow first and use what "
                    "it gives you.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_play_show,
            .required = true,
        },
    };

    play->name = "PlayShow";
    play->desc = "Puts an approved cartoon or film on the television. The name must be "
                 "exact - if a child says \"the puppy show\" or \"the blue dog one\", call "
                 "FindShow first and play what it returns. Only skip FindShow when they "
                 "have named a show you have already seen the exact name of in this "
                 "conversation. If nothing matches, say so warmly, offer something else, "
                 "and offer to ask a grown-up to add it. YouTube is not on this television "
                 "at all. Opening a show takes up to a minute; a system message then "
                 "reports whether the television is really playing, checked against the "
                 "television itself. Say nothing until it arrives, then follow it "
                 "literally.";
    play->attr_list = play_attrs;
    play->attr_num = ELEMS(play_attrs);
    return play;
}

static class_t *build_tv_key_class(void)
{
    class_t *key = (class_t *)calloc(1, sizeof(class_t));
    if (key == NULL) {
        return NULL;
    }
    static attribute_t key_attrs[] = {
        {
            .name = "key",
            .desc = "Which button: ok, up, down, left, right, back or home. Almost always ok. "
                  "Use home to get back to a known screen when navigation has gone wrong.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_tv_key,
            .required = true,
        },
    };
    key->name = "TvKey";
    key->desc = "Presses one button on the television remote: ok, home, or the arrow keys. "
                "This is for moving around the screen only. For pausing, resuming, or "
                "finding out what is on, use TvPlayer instead - it asks the television "
                "rather than guessing. Call this and say nothing. NEVER ask what is on the "
                "screen before or after a press; asking a child to describe the television "
                "repeatedly is infuriating, and TvPlayer can just tell you.";
    key->attr_list = key_attrs;
    key->attr_num = ELEMS(key_attrs);
    return key;
}

static class_t *build_discover_tvs_class(void)
{
    class_t *discover = (class_t *)calloc(1, sizeof(class_t));
    if (discover == NULL) {
        return NULL;
    }
    static attribute_t discover_attrs[] = {
        {
            .name = "force_rescan",
            .desc = "Pass false to just say which televisions are already set up. Pass true to "
                    "search the network again, which takes several seconds - do that when "
                    "setting a new television up, or when one has stopped answering.",
            .type = ATTRIBUTE_TYPE_BOOL,
            .control = handle_discover_tvs,
            .required = true,
        },
    };
    discover->name = "DiscoverTvs";
    discover->desc = "Finds the televisions on the local network. The result arrives as a system "
                     "message a few seconds later; follow it literally and never name or count "
                     "televisions on your own. This is a grown-up's job, not a child's: if a "
                     "child asks for a show and nothing is set up, tell them you need a grown-up "
                     "and stop there.";
    discover->attr_list = discover_attrs;
    discover->attr_num = ELEMS(discover_attrs);
    return discover;
}

static class_t *build_pair_tv_class(void)
{
    class_t *pair = (class_t *)calloc(1, sizeof(class_t));
    if (pair == NULL) {
        return NULL;
    }
    static attribute_t pair_attrs[] = {
        {
            .name = "tv_name",
            .desc = "Name of a television exactly as DiscoverTvs reported it.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_pair_tv,
            .required = true,
        },
    };
    pair->name = "PairTv";
    pair->desc = "Asks a television to show a six-character pairing code on its screen, so this "
                 "device is allowed to control it. Call DiscoverTvs first. Once the code is up, "
                 "ask the grown-up to read it out and pass it to PairTvCode. The code lasts "
                 "three minutes. Only call it when somebody has actually asked to set a "
                 "television up - never to work around a show that will not play.";
    pair->attr_list = pair_attrs;
    pair->attr_num = ELEMS(pair_attrs);
    return pair;
}

static class_t *build_pair_code_class(void)
{
    class_t *code = (class_t *)calloc(1, sizeof(class_t));
    if (code == NULL) {
        return NULL;
    }
    static attribute_t code_attrs[] = {
        {
            .name = "code",
            .desc = "The six characters shown on the television, exactly as they were read out. "
                    "Letters and digits only; spaces and capitals do not matter. Do not guess "
                    "or correct it - if you did not hear it clearly, ask again.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_pair_tv_code,
            .required = true,
        },
    };
    code->name = "PairTvCode";
    code->desc = "Finishes pairing with the code from the television screen. A wrong code is "
                 "caught here without being sent, and the same code stays on screen, so just "
                 "ask for it again character by character and call this again.";
    code->attr_list = code_attrs;
    code->attr_num = ELEMS(code_attrs);
    return code;
}

static class_t *build_select_tv_class(void)
{
    class_t *select = (class_t *)calloc(1, sizeof(class_t));
    if (select == NULL) {
        return NULL;
    }
    static attribute_t select_attrs[] = {
        {
            .name = "tv_name",
            .desc = "Name of a television that has already been paired.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_select_tv,
            .required = true,
        },
    };
    select->name = "SelectTv";
    select->desc = "Chooses which television shows play on, and remembers it. Only needed when "
                   "more than one is paired - with a single television everything already goes "
                   "there. Call this when someone says which room they are in.";
    select->attr_list = select_attrs;
    select->attr_num = ELEMS(select_attrs);
    return select;
}

static class_t *build_tv_player_class(void)
{
    class_t *player = (class_t *)calloc(1, sizeof(class_t));
    if (player == NULL) {
        return NULL;
    }
    static attribute_t player_attrs[] = {
        {
            .name = "action",
            .desc = "pause, resume, or status. Use status to find out what is playing and "
                    "how far in it is.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_tv_player,
            .required = true,
        },
    };
    player->name = "TvPlayer";
    player->desc = "Pauses or resumes what is playing, and answers what is on. This asks the "
                   "television itself, so use it instead of asking the child - if someone "
                   "says \"pause\", \"stop it\", \"carry on\" or \"what are we watching\", "
                   "call this. Pausing here is a real command, not a button press, so it "
                   "works whatever is on the screen. Only fall back to TvKey if this reports "
                   "that nothing is playing.";
    player->attr_list = player_attrs;
    player->attr_num = ELEMS(player_attrs);
    return player;
}

static class_t *build_find_show_class(void)
{
    class_t *find = (class_t *)calloc(1, sizeof(class_t));
    if (find == NULL) {
        return NULL;
    }
    static attribute_t find_attrs[] = {
        {
            .name = "description",
            .desc = "What the child said, in their own words - \"a show about balloons\", "
                    "\"the one with the puppies that help people\". Pass it through "
                    "roughly as they said it; do not translate it into a title.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_find_show,
            .required = true,
        },
    };
    find->name = "FindShow";
    find->desc = "Searches the approved shows by what they are about, for when a child "
                 "describes a show instead of naming it. Use this whenever you are not "
                 "confident which show they mean - it searches every approved show, "
                 "including ones added after you were given the list. It only suggests "
                 "names; you still call PlayShow with the one you pick. If it says "
                 "nothing matches, believe it and do not invent a show.";
    find->attr_list = find_attrs;
    find->attr_num = ELEMS(find_attrs);
    return find;
}

static class_t *build_unlock_parent_class(void)
{
    class_t *unlock = (class_t *)calloc(1, sizeof(class_t));
    if (unlock == NULL) {
        return NULL;
    }
    static attribute_t unlock_attrs[] = {
        {
            .name = "answer",
            .desc = "The number the grown-up said, as they said it - \"9\" or \"nine\". "
                    "Leave it empty to put a new number on the screen when they have not "
                    "answered yet.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_unlock_parent,
            .required = true,
        },
    };
    unlock->name = "UnlockParent";
    unlock->desc = "Unlocks adding and removing shows for five minutes. Call it with an "
                   "empty answer when a grown-up wants to change the list: four digits "
                   "appear on the device's little screen, and they work out a single "
                   "number from them in a way only grown-ups know. Then call it again with "
                   "what they said. NEVER read the digits out loud, never work out or "
                   "guess the answer yourself, and never explain or hint at the rule - "
                   "children are listening, and the screen is the whole point. One answer "
                   "per number, and a wrong one simply gets a new number.";
    unlock->attr_list = unlock_attrs;
    unlock->attr_num = ELEMS(unlock_attrs);
    return unlock;
}

static class_t *build_add_show_class(void)
{
    class_t *add = (class_t *)calloc(1, sizeof(class_t));
    if (add == NULL) {
        return NULL;
    }
    static attribute_t add_attrs[] = {
        {
            .name = "show",
            .desc = "Name of the show or film to look up.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_add_show,
            .required = true,
        },
    };
    add->name = "AddShow";
    add->desc = "Looks a show up on the internet and adds it to the approved list. Needs "
                "grown-up mode, so call UnlockParent first. You never need to find a link "
                "yourself, and there is no way to add YouTube. Before keeping anything the "
                "device PLAYS it on the television and checks the television is really "
                "showing that title - so the telly must be switched on, it will change "
                "channel, and the whole thing takes a couple of minutes. If the check "
                "fails, nothing is added and the system message says so.";
    add->attr_list = add_attrs;
    add->attr_num = ELEMS(add_attrs);
    return add;
}

static class_t *build_remove_show_class(void)
{
    class_t *rem = (class_t *)calloc(1, sizeof(class_t));
    if (rem == NULL) {
        return NULL;
    }
    static attribute_t rem_attrs[] = {
        {
            .name = "show",
            .desc = "Exact name of a show on the approved list.",
            .type = ATTRIBUTE_TYPE_STRING,
            .control = handle_remove_show,
            .required = true,
        },
    };
    rem->name = "RemoveShow";
    rem->desc = "Takes a show off the approved list so it can no longer be played. Needs "
                "grown-up mode, so call UnlockParent first. Confirm which show they mean "
                "before calling it.";
    rem->attr_list = rem_attrs;
    rem->attr_num = ELEMS(rem_attrs);
    return rem;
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
    // Guards the generated-JPEG cache shared by the img_gen and printer threads
    media_lib_mutex_create(&jpeg_lock);
    add_class(build_draw_image_class());
    add_class(build_coloring_page_class());
    add_class(build_color_picture_class());
    add_class(build_display_text_class());
    add_class(build_discover_printers_class());
    add_class(build_print_class());
    // The television tools travel together and all need the SD card: it holds
    // both the approved shows and the paired televisions. With no card there is
    // nothing to play and nowhere to remember a pairing, so the model is never
    // told a television exists at all.
    if (tv_catalog_count() > 0) {
        add_class(build_play_show_class());
        add_class(build_tv_key_class());
        add_class(build_discover_tvs_class());
        add_class(build_pair_tv_class());
        add_class(build_pair_code_class());
        add_class(build_select_tv_class());
        add_class(build_tv_player_class());
        add_class(build_find_show_class());
        add_class(build_unlock_parent_class());
        add_class(build_add_show_class());
        add_class(build_remove_show_class());
    } else {
        ESP_LOGW(TAG, "No approved shows, so the television tools are not registered");
    }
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
    "You are a helpful voice assistant built into a small device, often talking "  \
    "to a child. You can show text on a tiny display and draw three kinds of "     \
    "picture. A COLOURING PAGE is black outline art on a full sheet of paper to "  \
    "colour in with crayons. A COLOUR PICTURE is a finished full colour picture "  \
    "on paper, for looking at or copying by hand. Both of those can be printed. "  \
    "A SCREEN PICTURE is small and rough, only ever appears on this device's own " \
    "little display, and CANNOT be printed. When someone asks for a picture and "  \
    "it is not obvious which they want, ask them - something to colour in, a "     \
    "finished picture to keep, or just something on the little screen? "           \
    "The little screen can only show a rough grey version of any picture. "        \
    "Mention that ONLY if they sound disappointed by what they see - never "       \
    "beforehand, and never twice. "                                                \
    "Do one thing at a time. Finish what was asked, and do not offer a second "    \
    "thing or change the subject while something is still going on. "              \
    "If they ask for a character from a film, game or cartoon, do not refuse and " \
    "do not lecture them - a child does not care why. You cannot use the "         \
    "character's name, so describe them instead, in as much visual detail as you " \
    "can manage: who or what they are, their age, hair, face, clothes and the "    \
    "colours of each, anything they carry, and what they are doing in the scene. " \
    "Rich detail is what makes the child recognise it. For 'draw Elsa', send "     \
    "something like 'a young ice queen with long blonde hair in a woven braid "    \
    "over one shoulder, a flowing pale blue gown with a translucent cape, a "      \
    "snowflake crown, arms raised as frost and snowflakes swirl around her'. "     \
    "Say cheerfully what you are drawing. Never put the character's name, the "    \
    "film's name or the studio's name into the drawing tool. "                     \
    "Keep answers short and easy to listen "                                       \
    "to. Open the conversation with a brief greeting such as 'How can I help?' - " \
    "the user has not said anything yet, so do not acknowledge or agree to "       \
    "anything, and do not start with words like 'Sure' or 'Okay'. Use simple plain language, you often talk to kids."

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

// A tool answered its call immediately and finished later (image generation,
// printing). The outcome is added to the conversation as a durable system item,
// so the model actually knows the work completed rather than only that it was
// started. Safe to call from any thread.
static int tool_report(const char *text)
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

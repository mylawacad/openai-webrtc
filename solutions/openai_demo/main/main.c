/* OpenAI realtime communication test

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "esp_webrtc.h"
#include "media_lib_adapter.h"
#include "media_lib_os.h"
#include "esp_timer.h"
#include "esp_cpu.h"
#include "common.h"
#include "esp_capture_defaults.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include "media_sys.h"
#include "oled_display.h"
#include "printer_manager.h"
#include "tv_ctl.h"
#include "parent_lock.h"

static int start_chat(int argc, char **argv)
{
    start_webrtc();
    return 0;
}

#define RUN_ASYNC(name, body)           \
    void run_async##name(void *arg)     \
    {                                   \
        body;                           \
        media_lib_thread_destroy(NULL); \
    }                                   \
    media_lib_thread_create_from_scheduler(NULL, #name, run_async##name, NULL);

static int stop_chat(int argc, char **argv)
{
    RUN_ASYNC(stop, { stop_webrtc(); });
    return 0;
}

static int assert_cli(int argc, char **argv)
{
    *(int *)0 = 0;
    return 0;
}

static int sys_cli(int argc, char **argv)
{
    sys_state_show();
    return 0;
}

static int wifi_cli(int argc, char **argv)
{
    if (argc < 1) {
        return -1;
    }
    char *ssid = argv[1];
    char *password = argc > 2 ? argv[2] : NULL;
    return network_connect_wifi(ssid, password);
}

static int measure_cli(int argc, char **argv)
{
    void measure_enable(bool enable);
    void show_measure(void);
    measure_enable(true);
    media_lib_thread_sleep(1500);
    measure_enable(false);
    return 0;
}

static int dump_cli(int argc, char **argv)
{
    bool enable = (argc > 1);
    printf("Enable AEC dump %d\n", enable);
    esp_capture_enable_aec_src_dump(enable);
    return 0;
}

static int rec2play_cli(int argc, char **argv)
{
    // test_capture_to_player();
    // Run in separate thread to avoid stack overflow in console task
    RUN_ASYNC(rec2play, { test_capture_to_player(); });
    return 0;
}

static int audiotest_cli(int argc, char **argv)
{
    test_audio_hardware_diagnostics();
    return 0;
}

static int text_cli(int argc, char **argv)
{
    if (argc > 1) {
        openai_send_text(argv[1]);
        openai_trigger_response();
    }
    return 0;
}

static int init_console()
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "esp>";
    repl_config.task_stack_size = 20 * 1024;  // Increased from 10KB to 20KB for OPUS encoding
    repl_config.task_priority = 22;
    repl_config.max_cmdline_length = 1024;
    // install console REPL environment
#if CONFIG_ESP_CONSOLE_UART
    esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&uart_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t cdc_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_cdc(&cdc_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t usbjtag_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usbjtag_config, &repl_config, &repl));
#endif
    esp_console_cmd_t cmds[] = {
        {
            .command = "start",
            .help = "Start OpenAI realtime communication\r\n",
            .func = start_chat,
        },
        {
            .command = "stop",
            .help = "Stop chat\n",
            .func = stop_chat,
        },
        {
            .command = "i",
            .help = "Show system status\r\n",
            .func = sys_cli,
        },
        {
            .command = "assert",
            .help = "Assert system\r\n",
            .func = assert_cli,
        },
        {
            .command = "wifi",
            .help = "wifi ssid psw\r\n",
            .func = wifi_cli,
        },
        {
            .command = "m",
            .help = "measure system loading\r\n",
            .func = measure_cli,
        },
        {
            .command = "dump",
            .help = "Dump AEC data\r\n",
            .func = dump_cli,
        },
        {
            .command = "text",
            .help = "Send text message\r\n",
            .func = text_cli,
        },
        {
            .command = "rec2play",
            .help = "Play recorded voice\r\n",
            .func = rec2play_cli,
        },
        {
            .command = "audiotest",
            .help = "Comprehensive audio hardware diagnostics\r\n",
            .func = audiotest_cli,
        },
    };
    for (int i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    }
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    return 0;
}

static void thread_scheduler(const char *thread_name, media_lib_thread_cfg_t *thread_cfg)
{
    if (strcmp(thread_name, "pc_task") == 0) {
        thread_cfg->stack_size = 25 * 1024;
        thread_cfg->priority = 18;
        thread_cfg->core_id = 1;
    }
    if (strcmp(thread_name, "start") == 0) {
        thread_cfg->stack_size = 6 * 1024;
    }
    if (strcmp(thread_name, "img_gen") == 0) {
        // HTTPS + TLS + JPEG decode. Core 0 and low priority so it never
        // competes with the audio pipeline pinned to core 1.
        thread_cfg->stack_size = 10 * 1024;
        thread_cfg->priority = 5;
        thread_cfg->core_id = 0;
    }
    if (strcmp(thread_name, "printer") == 0) {
        // mDNS scan then an IPP upload - seconds of blocking work, so core 0
        // alongside img_gen. The stack carries a nested chain (result array,
        // report buffer, IPP request and reply buffers, then esp_http_client)
        // rather than one flat frame, hence 12K despite there being no TLS.
        thread_cfg->stack_size = 12 * 1024;
        thread_cfg->priority = 5;
        thread_cfg->core_id = 0;
    }
    if (strcmp(thread_name, "tv_ctl") == 0) {
        // A TLS handshake to the TV, then multi-second waits between the steps
        // of the play recipe. Core 0 with the other blocking tools. 10K matches
        // img_gen, which does the same kind of work: the deep frame is the
        // mbedTLS handshake, and the RSA-2048 CertificateVerify allocates
        // several MPI temporaries under it.
        thread_cfg->stack_size = 10 * 1024;
        thread_cfg->priority = 5;
        thread_cfg->core_id = 0;
    }
    if (strcmp(thread_name, "shows") == 0) {
        // A web search through the Responses API, then a multipart upload to the
        // vector store - two TLS sessions and several kilobytes of JSON, so the
        // frame is deep for the same reason img_gen's is. Core 0 with the other
        // blocking tools; it must never compete with the audio on core 1.
        thread_cfg->stack_size = 10 * 1024;
        thread_cfg->priority = 5;
        thread_cfg->core_id = 0;
    }
    if (strcmp(thread_name, "rec2play") == 0) {
        thread_cfg->stack_size = 25 * 1024;  // Large stack for OPUS encoding
        thread_cfg->priority = 15;
        thread_cfg->core_id = 1;
    }
    if (strcmp(thread_name, "pc_send") == 0) {
        thread_cfg->stack_size = 4 * 1024;
        thread_cfg->priority = 15;
        thread_cfg->core_id = 1;
    }
    if (strcmp(thread_name, "Adec") == 0) {
        thread_cfg->stack_size = 40 * 1024;
        thread_cfg->priority = 10;
        thread_cfg->core_id = 1;
    }
    if (strcmp(thread_name, "venc") == 0) {
#if CONFIG_IDF_TARGET_ESP32S3
        thread_cfg->stack_size = 20 * 1024;
#endif
        thread_cfg->priority = 10;
    }
#ifdef WEBRTC_SUPPORT_OPUS
    if (strcmp(thread_name, "aenc") == 0) {
        thread_cfg->stack_size = 40 * 1024;
        thread_cfg->priority = 10;
    }
    if (strcmp(thread_name, "SrcRead") == 0) {
        thread_cfg->stack_size = 40 * 1024;
        thread_cfg->priority = 16;
        thread_cfg->core_id = 0;
    }
    if (strcmp(thread_name, "buffer_in") == 0) {
        thread_cfg->stack_size = 6 * 1024;
        thread_cfg->priority = 10;
        thread_cfg->core_id = 0;
    }
#endif
}

static int network_event_handler(bool connected)
{
    // NOTE: Added to control WebRTC start on boot, defined in settings.h
    // default is true
    if (!START_WEBRTC_ON_BOOT) {
        return 0;
    }

    // Run async so that not block wifi event callback
    if (connected) {
        oled_display_status("Connecting");
        RUN_ASYNC(start, { start_webrtc(); });
    } else {
        oled_display_status("No WiFi");
        RUN_ASYNC(stop, { stop_webrtc(); });
    }
    return 0;
}

/**
 * @brief Run a simple LED blink test for smoke testing
 * @param led_pin GPIO pin number connected to the LED
 */
static void run_blink_test(gpio_num_t led_pin)
{
    ESP_LOGI("BLINK_TEST", "Starting blink test for smoke testing on GPIO %d", led_pin);
    
    // Configure LED pin
    gpio_reset_pin(led_pin);
    gpio_set_direction(led_pin, GPIO_MODE_OUTPUT);
    
    // Blink loop
    while (1) {
        ESP_LOGI("BLINK_TEST", "LED ON");
        gpio_set_level(led_pin, 1);
        media_lib_thread_sleep(1000);
        ESP_LOGI("BLINK_TEST", "LED OFF");
        gpio_set_level(led_pin, 0);
        media_lib_thread_sleep(1000);
    }
}

void app_main(void)
{
    // Initialize logging
    esp_log_level_set("*", ESP_LOG_INFO);
    
    // const gpio_num_t LED_PIN = 2;
    // run_blink_test(LED_PIN);

    // Independent audio hardware smoke test - no complex dependencies
    //independent_audio_smoke_test();
    
    // Initialize App
    media_lib_add_default_adapter();
    media_lib_thread_set_schedule_cb(thread_scheduler);
    // init_board() brings up the OLED itself, so status starts reporting after it
    init_board();

    oled_display_status("Audio init");
    if (media_sys_buildup() != 0) {
        // Report it, but still bring up console and network so the failure is
        // debuggable instead of leaving the device dark
        oled_display_status("ERR: Audio");
        ESP_LOGE("OPENAI_APP", "Media system buildup failed");
    }
    oled_display_status("Console init");
    init_console();
    // Before network_init(), not after. That call returns as soon as
    // esp_wifi_start() is issued, and association then fires
    // network_event_handler -> start_webrtc() -> build_classes(), which bakes
    // the show names into the PlayShow description. Losing that race would
    // advertise an empty list for the whole session, and build_once latches so
    // it never recovers. This needs only the SD card, mounted by init_board().
    tv_catalog_init();
    // Reads the remembered televisions off the same card. Separate from the
    // catalogue because a house with no approved shows and a house with no
    // television are different problems, and only the first one hides the tools.
    tv_ctl_init();
    oled_display_status("WiFi...");
    network_init(WIFI_SSID, WIFI_PASSWORD, network_event_handler);
    // Needs esp_netif and NVS, both brought up by network_init(). Starts no
    // scan - printers are looked for only when the model asks.
    printer_manager_init();
    while (1) {
        media_lib_thread_sleep(2000);
        query_webrtc();
        // Nothing in the pairing protocol polls the connection, so an abandoned
        // pairing code would hold a socket and its TLS buffers until reboot.
        // Returns immediately unless a window is actually open.
        tv_ctl_tick();
        // Closes the grown-up window when its five minutes are up, rather than
        // leaving it open until someone next tries to use it
        parent_lock_tick();
        // Uploads any approved show the search index does not have yet. Asks the
        // index what it holds rather than trusting a local flag, so a store that
        // was emptied, or a card moved between devices, repairs itself.
        show_index_tick();
    }
    
}

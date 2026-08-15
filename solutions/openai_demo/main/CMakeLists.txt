
idf_component_register(SRCS "webrtc.c"  "main.c" "board.c"  "media_sys.c"
                      "openai_signaling.c" "oled_display.c"
                      "printer_manager.c" "ipp_client.c" "sdcard.c"
                      "tv_ctl.c" "tv_catalog.c" "tv_devices.c"
                      "parent_lock.c" "openai_api.c" "show_finder.c" "show_index.c"
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "certs/client.crt" "certs/client.key")

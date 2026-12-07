idf_component_register(
    SRCS "main.cpp" "net.cpp" "ha.cpp" "perf.cpp" "home.cpp" "ui.cpp" "remote.cpp" "power.cpp" "saver.cpp" "pet.cpp" "sky.cpp" "rate.cpp" "sound.cpp" "timers.cpp" "wifi_ui.cpp" "lv_mem_psram.c"
         "homi_font_14.c" "homi_font_18.c" "homi_font_32.c" "homi_font_clock.c"
    INCLUDE_DIRS "."
    WHOLE_ARCHIVE
    REQUIRES esp32_s3_touch_lcd_1_85B
    PRIV_REQUIRES esp_timer esp_wifi esp_netif esp_event esp_http_server app_update nvs_flash tcp_transport json esp_driver_gpio esp_http_client mbedtls)

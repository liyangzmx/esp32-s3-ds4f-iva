idf_component_register(SRCS "main.c" "ai_client.c" "rgb_led.c" "tts_client.c" "asr_client.c" "vad_recorder.c" "wuw_detector.c" "wifi_config.c" "board/board_audio.c" "board/board_oled.c" "board/board_button.c"
                    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_client esp_http_server esp_driver_uart esp_driver_gpio esp_driver_i2s esp_driver_i2c esp_lcd esp_timer mbedtls espressif__esp-sr
                    INCLUDE_DIRS "." "board")

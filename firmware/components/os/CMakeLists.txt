idf_component_register(SRCS "anim.c" "audio.c" "aec.c" "voice.c" "voice_features.c" "voice_model.cc" "bt.c" "chart.c" "assets.c" "bus.c" "clock.c" "console.c" "frame.c" "keyboard.c" "lock.c" "pager.c" "power.c" "scene.c" "scroll.c" "settings.c" "slider.c"
                            "shell.c" "storage.c" "net.c" "assistant_setup.c" "assistant.c" "alarm.c" "alarm_ui.c" "wheel.c" "weather.c" "diag.c" "ota.c" "wallpaper.c" "wifi.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES board co5300 cst9220 esp_timer esp_app_format app_update nvs_flash fatfs
                                     esp_driver_i2c esp_driver_i2s esp_driver_uart esp_driver_usb_serial_jtag pthread esp_wifi esp_netif
                                     esp_event lwip bt mbedtls micro_speech_features espressif__esp-tflite-micro esp_http_client
                                     espressif__esp_websocket_client esp_http_server json espressif__esp-sr espcoredump
                       EMBED_FILES "../../../wakeword/models/third_party/andromeda/andromeda.tflite"
                                   "../../../wakeword/models/third_party/stop/stop.tflite"
                                   "../../assets/sounds/connected.pcm" "../../assets/sounds/hangup.pcm" "../../assets/sounds/alarm0.pcm"
                                   "../../assets/sounds/alarm1.pcm" "../../assets/sounds/alarm2.pcm"
                       EMBED_TXTFILES "assistant_setup.html")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wextra -Werror $<$<COMPILE_LANGUAGE:C>:-std=gnu11>)

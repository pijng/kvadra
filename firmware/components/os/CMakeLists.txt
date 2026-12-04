idf_component_register(SRCS "anim.c" "bt.c" "chart.c" "assets.c" "bus.c" "clock.c" "console.c" "frame.c" "keyboard.c" "lock.c" "pager.c" "power.c" "scene.c" "scroll.c" "settings.c" "slider.c"
                            "shell.c" "storage.c" "wallpaper.c" "wifi.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES board co5300 cst9220 esp_timer esp_app_format app_update nvs_flash fatfs
                                     esp_driver_i2c esp_driver_uart esp_driver_usb_serial_jtag pthread esp_wifi esp_netif
                                     esp_event lwip bt mbedtls)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wextra -Werror)

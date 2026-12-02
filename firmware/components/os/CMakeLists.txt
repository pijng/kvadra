idf_component_register(SRCS "assets.c" "bus.c" "clock.c" "frame.c" "pager.c" "power.c" "scene.c" "scroll.c" "settings.c" "slider.c"
                            "shell.c" "storage.c" "wallpaper.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES board co5300 cst9220 esp_timer esp_app_format app_update nvs_flash fatfs
                                     esp_driver_i2c)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wextra -Werror)

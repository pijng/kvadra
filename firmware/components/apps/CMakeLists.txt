idf_component_register(SRCS "launcher.c" "settings.c" "andromeda.c"
                       INCLUDE_DIRS "include"
                       REQUIRES os
                       PRIV_REQUIRES esp_timer)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wextra -Werror)

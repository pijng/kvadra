idf_component_register(SRCS "co5300.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board esp_driver_spi esp_driver_gpio hal)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wextra -Werror)

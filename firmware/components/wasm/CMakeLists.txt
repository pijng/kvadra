idf_component_register(SRCS "wasm_apps.c" INCLUDE_DIRS "include" REQUIRES os PRIV_REQUIRES json vfs
                       espressif__wasm-micro-runtime)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wextra -Werror)

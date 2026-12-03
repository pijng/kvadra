idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES board co5300 cst9220 os apps wasm)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wextra -Werror)

# /storage (FAT with wear levelling) prebuilt with the installed apps: tools/build_wasm_apps.py
# fills build/storage before the firmware build
fatfs_create_spiflash_image(storage ${CMAKE_BINARY_DIR}/storage FLASH_IN_PROJECT)

# TensorFlow Lite Micro microfrontend, vendored from
# https://github.com/esphome-libs/esp-micro-speech-features tag v1.2.3 (Apache-2.0, see LICENSE).
# Vendored instead of fetched through the component manager so that USE_ESP32 can be defined:
# that switches the window/FFT/filterbank/PCAN tables to PSRAM (MALLOC_CAP_SPIRAM) instead of
# internal RAM (~11.4 KB in total). The sources are otherwise unmodified.
idf_component_register(
    SRCS "src/fft.c" "src/fft_util.c" "src/filterbank.c" "src/filterbank_util.c"
         "src/frontend.c" "src/frontend_util.c" "src/kiss_fft.c" "src/kiss_fftr.c"
         "src/log_lut.c" "src/log_scale.c" "src/log_scale_util.c"
         "src/noise_reduction.c" "src/noise_reduction_util.c"
         "src/pcan_gain_control.c" "src/pcan_gain_control_util.c"
         "src/window.c" "src/window_util.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src")

target_compile_definitions(${COMPONENT_LIB} PRIVATE USE_ESP32=1)

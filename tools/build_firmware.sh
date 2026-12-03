#!/usr/bin/env bash
# Build the firmware and produce firmware/build/flash_image.bin: a full 16 MB flash image
# (bootloader + partition table + app, 0xFF-padded) for the emulator and for esptool.
set -eo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"

# shellcheck source=/dev/null
. "$IDF_PATH/export.sh" >/dev/null
set -u

# WASM apps -> firmware/build/storage (the /storage image)
python3 "$ROOT/tools/build_wasm_apps.py"

cd "$ROOT/firmware"
idf.py build

cd build
python -m esptool --chip esp32s3 merge_bin --fill-flash-size 16MB -o flash_image.bin @flash_args

size=$(wc -c <flash_image.bin | tr -d ' ')
if [ "$size" -ne $((16 * 1024 * 1024)) ]; then
    echo "flash_image.bin has unexpected size $size" >&2
    exit 1
fi
echo "Wrote $ROOT/firmware/build/flash_image.bin ($size bytes)"

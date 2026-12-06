#!/usr/bin/env bash
# Flash the built firmware to the board over USB, and make sure it is the slot that boots.
#
#   tools/flash.sh            # app only (keeps /storage: settings, apps)
#   tools/flash.sh --full     # the whole 16 MB image (wipes /storage and the saved settings)
#
# After an OTA the board boots from the other OTA slot, so writing the app to 0x30000 alone would
# change nothing: this script erases the otadata sector too, and the bootloader picks ota_0.
set -eo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
# shellcheck source=/dev/null
. "$IDF_PATH/export.sh" >/dev/null

PORT="${PORT:-$(ls /dev/cu.usbmodem* 2>/dev/null | head -1)}"
if [ -z "$PORT" ]; then
    echo "no board found (/dev/cu.usbmodem*)" >&2
    exit 1
fi

cd "$ROOT/firmware/build"
if [ "$1" = "--full" ]; then
    python -m esptool --chip esp32s3 --port "$PORT" -b 921600 write_flash 0x0 flash_image.bin
else
    python -m esptool --chip esp32s3 --port "$PORT" -b 921600 write_flash 0x30000 amoled216.bin
    # otadata at 0xf000: erasing it makes the bootloader choose ota_0 (the slot just written)
    python -m esptool --chip esp32s3 --port "$PORT" -b 921600 erase_region 0xf000 0x2000
fi
echo "flashed $PORT"

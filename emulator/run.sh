#!/usr/bin/env bash
# Run a firmware image on the emulated Waveshare ESP32-S3-Touch-AMOLED-2.16.
#
#   emulator/run.sh [options] [IMAGE]
#
#   IMAGE              full 16 MB flash image (default: firmware/build/flash_image.bin)
#   --headless         no window (-display none)
#   --scale K          window = K x the real panel size (38.8 mm, measured from the main display
#                      on macOS; 480 points elsewhere for K = 1). Default 2; --scale 1 = true size
#   --window N         window side in screen points (overrides --scale)
#   --control PATH     control socket path (default: /tmp/amoled216-<user>.sock)
#   --te-gpio N        route the panel TE output to GPIO N (the real board has no TE wire)
#   --gdb              wait for GDB on tcp::1234
#   --icount           deterministic time: each guest instruction costs 4 ns (~250 MIPS, close to
#                      the 240 MHz chip); no host jitter. Idle time passes in real time; busy time
#                      runs as fast as the host emulates (~0.8x real time on an M-series Mac)
#   --icount-fast      the same, but idle time is skipped: guest time runs several times faster
#                      than real time (for automated tests; clocks race ahead)
#   --serial FILE      write the console to FILE instead of stdio
#   -- ARGS            extra QEMU arguments
#
# Mouse = finger (the pointer stays visible and is not captured: it leaves the window freely).
# Keys: P = PWR, L = PWR long press, B = BOOT, 1..4 = window scale (x true size) while running.
# Control socket: one command per line, e.g. `echo "tap 240 240" | nc -U /tmp/amoled216-$USER.sock`;
# "help" lists commands (touch, tap, swipe, key, shot, stats, scale K, window N).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$here")"
qemu="$here/build/qemu-system-xtensa"
image="$root/firmware/build/flash_image.bin"
# macOS: native Cocoa window (absolute pointer, no grab). Elsewhere: SDL.
if [[ "$(uname)" == Darwin ]]; then
    display=(-display cocoa,show-cursor=on)
else
    display=(-display sdl)
fi
window=
scale=2
control="/tmp/amoled216-${USER:-user}.sock"
te_gpio=none
serial=(-serial mon:stdio)
extra=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --headless) display=(-display none); shift ;;
        --window) window="$2"; shift 2 ;;
        --scale) scale="$2"; shift 2 ;;
        --control) control="$2"; shift 2 ;;
        --te-gpio) te_gpio="$2"; shift 2 ;;
        --gdb) extra+=(-gdb tcp::1234 -S); shift ;;
        --icount) extra+=(-icount shift=2,sleep=on); shift ;;
        --icount-fast) extra+=(-icount shift=2,sleep=off); shift ;;
        --serial) serial=(-serial "file:$2"); shift 2 ;;
        --) shift; extra+=("$@"); break ;;
        -*) echo "unknown option $1" >&2; exit 2 ;;
        *) image="$1"; shift ;;
    esac
done

[[ -x "$qemu" ]] || { echo "emulator not built: run emulator/build.sh" >&2; exit 1; }
[[ -f "$image" ]] || { echo "no flash image $image: run tools/build_firmware.sh" >&2; exit 1; }
size=$(wc -c < "$image" | tr -d ' ')
[[ "$size" == 16777216 ]] || { echo "$image must be a full 16 MB flash image (got $size bytes)" >&2; exit 1; }

# The panel's active area: 2.16" diagonal, 480 x 480 -> 38.8 mm square. unit = window side at
# scale 1 (true size on macOS, 480 points elsewhere); the keys 1..4 rescale from it at runtime.
unit=480
hidpi=1     # physical pixels per point: the picture is rendered at the screen's real resolution
if [[ "$(uname)" == Darwin ]]; then
    read -r unit hidpi < <(python3 - <<'EOF'
import ctypes, ctypes.util
cg = ctypes.cdll.LoadLibrary(ctypes.util.find_library("CoreGraphics"))
class Size(ctypes.Structure):
    _fields_ = [("w", ctypes.c_double), ("h", ctypes.c_double)]
cg.CGMainDisplayID.restype = ctypes.c_uint32
cg.CGDisplayScreenSize.restype = Size
cg.CGDisplayScreenSize.argtypes = [ctypes.c_uint32]
cg.CGDisplayPixelsWide.restype = ctypes.c_size_t
cg.CGDisplayPixelsWide.argtypes = [ctypes.c_uint32]
d = cg.CGMainDisplayID()
mm = cg.CGDisplayScreenSize(d).w      # physical width
pt = cg.CGDisplayPixelsWide(d)        # width in points of the current mode
cg.CGDisplayCopyDisplayMode.restype = ctypes.c_void_p
cg.CGDisplayCopyDisplayMode.argtypes = [ctypes.c_uint32]
cg.CGDisplayModeGetPixelWidth.restype = ctypes.c_size_t
cg.CGDisplayModeGetPixelWidth.argtypes = [ctypes.c_void_p]
mode = cg.CGDisplayCopyDisplayMode(d)
px = cg.CGDisplayModeGetPixelWidth(mode) if mode else pt
side_mm = 2.16 * 25.4 / 2 ** 0.5
print(round(side_mm * pt / mm) if mm > 0 else 480, max(1, round(px / pt)) if pt else 1)
EOF
)
fi
if [[ "${display[*]}" == "-display none" ]]; then
    hidpi=1
fi
if [[ -z "$window" ]]; then
    window=$(python3 -c "print(round($unit * $scale))")
fi

# eFuses of an ESP32-S3 rev 0.3 (as idf.py qemu), kept across runs like real eFuses
state="$here/state"
efuse="$state/efuse.bin"
if [[ ! -f "$efuse" ]]; then
    mkdir -p "$state"
    python3 - "$efuse" <<'EOF'
import sys
blk = bytearray(1024)
blk[38] = 0x0c   # chip revision 0.3, the same block idf.py qemu writes
open(sys.argv[1], "wb").write(bytes(blk))
EOF
fi

rm -f "$control"
exec "$qemu" \
    -M "esp32s3-amoled216,control=ctl,window=$window,unit=$unit,hidpi=$hidpi,te-gpio=$te_gpio" \
    -drive "file=$image,if=mtd,format=raw" \
    -drive "file=$efuse,if=none,format=raw,id=efuse" \
    -global driver=nvram.esp32s3.efuse,property=drive,value=efuse \
    -global driver=timer.esp32s3.timg,property=wdt_disable,value=true \
    -chardev "socket,id=ctl,path=$control,server=on,wait=off" \
    "${display[@]}" "${serial[@]}" "${extra[@]}"

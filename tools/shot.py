#!/usr/bin/env python3
"""Screenshot of the real board over the USB service console (console command "shot").

    tools/shot.py out.png

The board renders the current screen into PSRAM and prints it as base64 lines of RGB565 in
panel byte order (big-endian); this script decodes them to a PNG.
"""
import base64
import glob
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from _venv import require  # noqa: E402

require("serial")
require("PIL")
import serial
from PIL import Image


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "shot.png"
    port = sorted(glob.glob("/dev/cu.usbmodem*"))[0]
    with serial.Serial(port, 115200, timeout=0.2) as s:
        s.reset_input_buffer()
        s.write(b"shot\n")
        deadline, buf = time.time() + 20, b""
        while time.time() < deadline and b"\nok shot" not in buf and b"\nerr " not in buf:
            buf += s.read(65536)
    lines = buf.decode(errors="replace").splitlines()
    head = next((l for l in lines if l.startswith("shot ")), None)
    if not head:
        sys.exit("no answer")
    w, h = map(int, head.split()[1:3])
    chunks = []
    for l in lines:
        if not l.startswith("S:"):
            continue
        try:
            chunks.append(base64.b64decode(l[2:]))
        except Exception:      # a log line slipped into the stream: the frame will be short
            pass
    data = b"".join(chunks)
    if len(data) != w * h * 2:
        sys.exit(f"got {len(data)} bytes, want {w * h * 2}")
    img = Image.frombytes("RGB", (w, h), bytes(_rgb(data)))
    img.save(out)
    print(out)


def _rgb(data):
    for i in range(0, len(data), 2):
        v = data[i] << 8 | data[i + 1]
        yield (v >> 11) * 255 // 31
        yield (v >> 5 & 63) * 255 // 63
        yield (v & 31) * 255 // 31


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Send one service-console command to the board over USB and print the answer.

    tools/console.py pace 1
    tools/console.py rowns 33467
"""
import glob
import sys
import time

import serial

port = sorted(glob.glob("/dev/cu.usbmodem*"))[0]
with serial.Serial(port, 115200, timeout=0.2) as s:
    s.write((" ".join(sys.argv[1:]) + "\n").encode())
    deadline, out = time.time() + 2, b""
    while time.time() < deadline and b"ok " not in out and b"err " not in out:
        out += s.read(256)
    print(next((l for l in out.decode(errors="replace").splitlines() if l.startswith(("ok", "err"))), "no answer"))

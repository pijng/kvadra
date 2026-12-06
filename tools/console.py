#!/usr/bin/env python3
"""Send one service-console command to the board over USB and print the answer.

    tools/console.py pace 1
    tools/console.py rowns 33467
"""
import glob
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from _venv import require  # noqa: E402

require("serial")
import serial

port = sorted(glob.glob("/dev/cu.usbmodem*"))[0]
with serial.Serial(port, 115200, timeout=0.2) as s:
    s.write((" ".join(sys.argv[1:]) + "\n").encode())
    deadline, out = time.time() + float(os.environ.get("CONSOLE_WAIT", "2")), b""
    while time.time() < deadline and b"\nok " not in out and b"\nerr " not in out:
        out += s.read(256)
    # The answer: lines printed by the command up to "ok ..." / "err ...", without the log and STATS
    lines = [l for l in out.decode(errors="replace").splitlines()
             if l and not l.startswith(("STATS", "I (", "W (", "E (", "D (", "\x1b"))]
    print("\n".join(lines) if lines else "no answer")

#!/usr/bin/env python3
"""Set the board's clock from this computer over the service console (USB serial).

    tools/set_time.py [--port /dev/cu.usbmodem*] [--tz MINUTES]

Sends `time <unix seconds>` (UTC) and, with --tz, the time zone offset east of UTC in minutes
(default on the device: 180, Moscow). Needs pyserial (the ESP-IDF environment has it).
"""
import argparse
import sys
import glob
import os
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from _venv import require  # noqa: E402

require("serial")
import serial


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=None)
    ap.add_argument("--tz", type=int, default=None, help="minutes east of UTC, e.g. 180")
    args = ap.parse_args()
    port = args.port or sorted(glob.glob("/dev/cu.usbmodem*"))[0]
    with serial.Serial(port, 115200, timeout=0.2) as s:
        cmds = [] if args.tz is None else [f"tz {args.tz}"]
        cmds.append(f"time {int(time.time())}")
        for c in cmds:
            s.write((c + "\n").encode())
            deadline, out = time.time() + 2, b""
            while time.time() < deadline and b"ok " not in out and b"err " not in out:
                out += s.read(256)
            line = next((l for l in out.decode(errors="replace").splitlines() if l.startswith(("ok", "err"))), "no answer")
            print(f"{c}: {line}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Drive the emulator through a scenario and capture what the panel shows, for visual checks.

Runs the firmware headless (deterministic time, on a copy of the flash image), waits for the boot
splash to end (or captures it: --splash), executes steps in order and writes PNG screenshots plus a contact sheet of all of them.

Steps (one argument each):
  CMD                 a control-socket command, e.g. "tap 140 120", "swipe 240 476 240 250 1200",
                      "touch down 240 476"; gestures are waited for
  shot:NAME           screenshot once the UI has settled (one full STATS second after the last step)
  now:NAME            screenshot immediately (mid-animation)
  frames:NAME:MS:N    N screenshots MS ms of guest time apart, starting now (animations)
  wait:MS             let MS ms of guest time pass

Example:
  emulator/.venv/bin/python tools/emu_capture.py "tap 140 120" frames:open:16:20 \\
      "swipe 240 476 240 300 120" shot:home
Output: --out DIR (default /tmp/amoled216-capture): NN_NAME.png, sheet.png, console.log.
Prints the STATS line after each settled shot. Needs Pillow (emulator/.venv has it).
"""
import argparse
import os
import shutil
import sys

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emu_smoke as e  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("steps", nargs="+")
    ap.add_argument("--image", default=os.path.join(ROOT, "firmware/build/flash_image.bin"))
    ap.add_argument("--out", default="/tmp/amoled216-capture")
    ap.add_argument("--splash", action="store_true", help="start right after boot (capture the splash)")
    ap.add_argument("--thumb", type=int, default=200, help="contact sheet cell size")
    args = ap.parse_args()

    shutil.rmtree(args.out, ignore_errors=True)
    os.makedirs(args.out)
    image = os.path.join(args.out, "flash.bin")
    shutil.copyfile(args.image, image)
    proc, log, sock, _ = e.start_emulator(image, args.out, "")
    shots = []

    def vtime():
        return int(ctl.call("stats").split("vtime_ms=")[1].split()[0])

    def settle():
        _, pos = e.wait_for(log, e.STATS_LINE, 120, os.path.getsize(log))
        m, _ = e.wait_for(log, e.STATS_LINE, 120, pos)
        return m.group(0).strip()

    def shot(name):
        ppm = os.path.join(args.out, f"{len(shots):02d}_{name}.ppm")
        reply = ctl.call(f"shot {ppm}")
        if not reply.startswith("ok"):
            raise RuntimeError(reply)
        png = ppm[:-4] + ".png"
        Image.open(ppm).save(png)
        os.remove(ppm)
        shots.append(png)

    try:
        ctl = e.Control(sock, 30)
        _, pos = e.wait_for(log, r"BOOT ok", 120)
        if not args.splash:
            e.wait_splash(log, 120, pos)
        for step in args.steps:
            kind, _, rest = step.partition(":")
            if kind == "shot":
                print(f"{rest}: {settle()}")
                shot(rest)
            elif kind == "now":
                shot(rest)
            elif kind == "frames":
                name, ms, n = rest.split(":")
                t0 = vtime()
                for i in range(int(n)):
                    while vtime() - t0 < i * int(ms):
                        pass
                    shot(f"{name}{i:02d}")
            elif kind == "wait":
                t0 = vtime()
                while vtime() - t0 < int(rest):
                    pass
            else:
                reply = ctl.call(step)
                if not reply.startswith("ok"):
                    raise RuntimeError(f"{step}: {reply}")
                if step.split()[0] in ("tap", "swipe"):
                    ctl.wait_event("gesture-done", 120)
    finally:
        e.stop_emulator(proc)

    if shots:
        t = args.thumb
        cols = min(len(shots), 6)
        sheet = Image.new("RGB", (cols * t, ((len(shots) + cols - 1) // cols) * t))
        for i, p in enumerate(shots):
            sheet.paste(Image.open(p).resize((t, t)), ((i % cols) * t, (i // cols) * t))
        sheet.save(os.path.join(args.out, "sheet.png"))
    print(f"{len(shots)} shots in {args.out} (sheet.png)")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Smoke test: run the firmware in the board emulator headless and check display, touch and the
system layer.

Checks:
  - firmware boots and reports the panel and the touch controller;
  - the panel shows a picture, and the open shade shows the Wi-Fi tile in its "on" colour;
  - the QSPI traffic is valid for the CO5300 (no rejected transactions);
  - with deterministic emulator time (--icount-fast: ~250 MIPS, no host jitter, idle time skipped)
    the frame loop holds
    60 fps and no scan pass shows parts of two frames (torn=0 in the panel model).
  - a scripted swipe reaches the firmware as touch reports with display coordinates;
  - the quick settings shade: opens by a pull from the top edge, tiles toggle on tap, closes by
    swipe up, by tap below it, and springs back after a short slow pull;
  - home screen pages: swiped sideways; only the built-in tiles are there (empty slots stay empty);
  - apps: an icon opens Settings, Settings changes brightness and switches, the Система row
    opens the system screen with memory charts, the shade works over an app and the app follows
    changes made there; home by the back button, by a swipe from the left edge and by a flick up
    from the bottom; apps keep running;
  - app switcher: a slow pull up from the bottom opens it with a card per running app, a tap on
    a card opens that app, a card flicked up closes its app, a tap outside goes home;
  - lock screen and sleep: PWR puts the screen to sleep (always-on clock), a tap wakes it to the
    lock screen, a short swipe up does not unlock, a long one does; long PWR opens the power
    menu (cancel closes it, the restart capsule reboots, the power off capsule ends the emulator);
  - settings survive a reboot (NVS in flash).

The emulator writes to its flash image, so the test runs on a copy in --out.

Usage: tools/emu_smoke.py [--image PATH] [--out DIR] [--seconds N]
Exit code 0 on success. Screenshots (PPM) and the console logs are left in --out.
"""
import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STATS_RE = re.compile(r"STATS fps=([\d.]+) frame_ms=([\d.]+) scanline=(\d+) touches=(\d+) down=(\d) x=(-?\d+) y=(-?\d+)")
# A whole STATS line (the console log is read while the guest is still writing it)
STATS_LINE = r"STATS [^\n]*\n"


def stats_fields(line):
    """STATS line -> {name: int, float or str}"""
    out = {}
    for k, v in re.findall(r"(\w+)=(\S+)", line):
        try:
            out[k] = int(v)
        except ValueError:
            try:
                out[k] = float(v)
            except ValueError:
                out[k] = v
    return out


# Partitions holding state from earlier runs (firmware/partitions.csv). The build image may have
# been used by an interactive emulator session, which writes to it: settings are erased, the app
# storage goes back to the image the build made (installed apps, tools/build_wasm_apps.py).
NVS = (0x9000, 0x6000)
STORAGE = (0xAB0000, 0x550000)
STORAGE_IMAGE = os.path.join(ROOT, "firmware/build/storage.bin")


def fresh_image(src, dst):
    """Copy the flash image as on a new device: no settings, the storage as built"""
    with open(src, "rb") as f:
        data = bytearray(f.read())
    off, size = NVS
    data[off:off + size] = b"\xff" * size
    off, size = STORAGE
    storage = open(STORAGE_IMAGE, "rb").read() if os.path.exists(STORAGE_IMAGE) else b""
    data[off:off + size] = storage + b"\xff" * (size - len(storage))
    with open(dst, "wb") as f:
        f.write(data)


def wait_splash(log, timeout, pos):
    """Wait for the first STATS line after the boot splash; returns the log offset after it"""
    while True:
        m, pos = wait_for(log, STATS_LINE, timeout, pos)
        if stats_fields(m.group(0)).get("splash") == 0:
            return pos


def start_emulator(image, out, tag, extra=()):
    """Headless emulator on `image`; returns (process, console log, control socket, QMP socket)."""
    log = os.path.join(out, f"console{tag}.log")
    sock = os.path.join(out, f"control{tag}.sock")
    qmp_path = os.path.join(out, f"qmp{tag}.sock")
    open(log, "w").close()
    proc = subprocess.Popen(
        [os.path.join(ROOT, "emulator/run.sh"), "--headless", "--icount-fast", "--control", sock, "--serial", log,
         image, "--", "-qmp", f"unix:{qmp_path},server=on,wait=off", *extra],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=open(os.path.join(out, f"qemu{tag}.log"), "w"))
    return proc, log, sock, qmp_path


def stop_emulator(proc):
    proc.terminate()
    try:
        proc.wait(10)
    except subprocess.TimeoutExpired:
        proc.kill()


class Control:
    def __init__(self, path, timeout):
        deadline = time.time() + timeout
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except OSError:
                self.sock.close()
                if time.time() > deadline:
                    raise
                time.sleep(0.1)
        self.sock.settimeout(30)
        self.buf = b""

    def call(self, line):
        self.sock.sendall(line.encode() + b"\n")
        while True:
            reply = self._line()
            if not reply.startswith("event "):
                return reply

    def wait_event(self, name, timeout):
        self.sock.settimeout(timeout)
        while True:
            if self._line() == f"event {name}":
                self.sock.settimeout(30)
                return

    def _line(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("control channel closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode()


class Qmp:
    """QEMU monitor: host input events go through the same path as the window's mouse."""

    def __init__(self, path, ctl):
        self.ctl = ctl
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(path)
        self.file = self.sock.makefile("rw")
        self.file.readline()                          # greeting
        self.call("qmp_capabilities")

    def call(self, command, **arguments):
        self.file.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if "return" in reply or "error" in reply:
                return reply

    def _vtime_ms(self):
        return int(re.search(r"vtime_ms=(\d+)", self.ctl.call("stats")).group(1))

    def tap(self, x, y, hold_ms=80):
        def batch(down):
            # Button first, then the position: the order the Cocoa window uses
            return [{"type": "btn", "data": {"down": down, "button": "left"}},
                    {"type": "abs", "data": {"axis": "x", "value": x * 0x8000 // 480 + 8}},
                    {"type": "abs", "data": {"axis": "y", "value": y * 0x8000 // 480 + 8}}]
        self.call("input-send-event", events=batch(True))
        t0 = self._vtime_ms()
        while self._vtime_ms() - t0 < hold_ms:        # hold in guest time (icount runs unpaced)
            pass
        self.call("input-send-event", events=batch(False))


def pixel(img, x, y, width=480):
    i = (y * width + x) * 3
    return img[i], img[i + 1], img[i + 2]


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    magic, size, _maxval, pixels = data.split(b"\n", 3)
    if magic != b"P6":
        raise ValueError(f"{path}: not a binary PPM")
    w, h = map(int, size.split())
    return w, h, pixels


def wait_for(log_path, pattern, timeout, after=0):
    """Return (match, offset) for the first line matching pattern after byte offset `after`."""
    rx = re.compile(pattern)
    deadline = time.time() + timeout
    while time.time() < deadline:
        with open(log_path, "r", errors="replace") as f:
            f.seek(after)
            text = f.read()
        for m in rx.finditer(text):
            return m, after + m.end()
        time.sleep(0.2)
    raise TimeoutError(f"no '{pattern}' in {log_path} within {timeout}s")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(ROOT, "firmware/build/flash_image.bin"))
    ap.add_argument("--out", default=tempfile.mkdtemp(prefix="amoled216-smoke-"))
    ap.add_argument("--seconds", type=float, default=120, help="timeout for each step (host time)")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    image = os.path.join(args.out, "flash.bin")
    fresh_image(args.image, image)
    proc, log, sock, qmp_path = start_emulator(image, args.out, "")
    failures = []
    final_bright = None
    try:
        ctl = Control(sock, timeout=30)

        m, pos = wait_for(log, r"BOOT ok panel_id=(\S+) touch=(\w+)", args.seconds)
        print(f"boot: panel_id={m.group(1)} touch={m.group(2)}")
        if m.group(2) != "ok":
            failures.append("touch controller not found by the firmware")

        # The boot splash: the name fades in and the screen fades out to the home screen
        pos = wait_splash(log, args.seconds, pos)
        # Skip the second in which it ended; judge the next one
        m, pos = wait_for(log, r"STATS fps=([\d.]+) .* drawn=(\d+)", args.seconds, pos)
        print(f"stats: {m.group(0)}")
        if not 59.5 <= float(m.group(1)) <= 60.5:
            failures.append(f"frame loop runs at {m.group(1)} per second, expected 60 (one per scan pass)")
        drawn = int(m.group(2))
        print(f"idle: {drawn} frames drawn in a second (damage tracking: only the changed rows)")
        if drawn > 2:
            failures.append(f"{drawn} frames drawn per second while nothing moves")
        torn0 = int(re.search(r"torn=(\d+)", ctl.call("stats")).group(1))

        path = os.path.join(args.out, "start.ppm")
        reply = ctl.call(f"shot {path}")
        if reply.startswith("ok"):
            w, h, a = read_ppm(path)
            lit = sum(1 for i in range(0, len(a), 3 * 97) if a[i] or a[i + 1] or a[i + 2])
            print(f"panel: {w}x{h}, lit samples {lit}")
            if (w, h) != (480, 480):
                failures.append(f"panel size {w}x{h}")
            if lit == 0:
                failures.append("panel is black")
        else:
            failures.append(f"shot failed: {reply}")

        stats = ctl.call("stats")
        print(f"emulator: {stats}")
        rejected = int(re.search(r"rejected=(\d+)", stats).group(1))
        if rejected:
            failures.append(f"{rejected} QSPI transactions rejected by the CO5300 model (see qemu.log)")
        torn = int(re.search(r"torn=(\d+)", stats).group(1)) - torn0
        if torn:
            failures.append(f"{torn} torn scan passes: frames are not synchronised with the panel scan")

        # Swipe left to right across the middle; the firmware must see the finger moving
        m0, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
        touches0 = int(m0.group(4))
        if not ctl.call("swipe 60 240 420 240 1500").startswith("ok"):
            failures.append("swipe command failed")
        seen_down = []
        deadline = time.time() + args.seconds
        while time.time() < deadline:
            m, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
            if m.group(5) == "1":
                seen_down.append((int(m.group(6)), int(m.group(7))))
            elif seen_down:
                break
        ctl.wait_event("gesture-done", args.seconds)
        m, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
        touches = int(m.group(4)) - touches0
        print(f"touch: {touches} reports during the swipe, finger seen at {seen_down}, after lift down={m.group(5)}")
        if touches < 10:
            failures.append(f"only {touches} touch reports for a 1.5 s swipe")
        if not seen_down:
            failures.append("firmware never saw the finger down")
        elif not all(abs(y - 240) <= 2 and 60 <= x <= 420 for x, y in seen_down):
            failures.append(f"touch coordinates off the swipe path: {seen_down}")
        if m.group(5) != "0":
            failures.append("finger still down after the swipe ended")
        ctl.call("shot " + os.path.join(args.out, "after_swipe.ppm"))

        # Quick settings shade: pull from the top edge, toggle tiles, close by swipe up and by tap
        def ui_after(command):
            nonlocal pos
            if not ctl.call(command).startswith("ok"):
                failures.append(f"control command failed: {command}")
            if command.split()[0] in ("tap", "swipe"):
                ctl.wait_event("gesture-done", args.seconds)
            # Skip what the console printed so far and the STATS second in progress; the next
            # STATS line covers a whole second after the gesture, when the spring has settled
            pos = os.path.getsize(log)
            _, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
            m, pos = wait_for(log, STATS_LINE, args.seconds, pos)
            state = stats_fields(m.group(0))
            print(f"ui: {command:28s} -> app={state['app']} shade={state['shade']} wifi={state['wifi']} "
                  f"bt={state['bt']} bright={state['bright']} running={state['running']} "
                  f"switcher={state['switcher']} page={state['page']}")
            return state

        def expect(command, want, what):
            """want: (shade, wifi, bt) or {STATS field: value}"""
            if isinstance(want, tuple):
                want = dict(zip(("shade", "wifi", "bt"), want))
            got = ui_after(command)
            wrong = {k: got.get(k) for k in want if got.get(k) != want[k]}
            if wrong:
                failures.append(f"{what}: got {wrong}, expected {want}")

        def expect_pixel(path, x, y, rgb, what):
            """rgb at full brightness; the panel model dims the screenshot like the real panel"""
            _, _, img = read_ppm(path)
            got = pixel(img, x, y)
            level = int(re.search(r"brightness=(\d+)", ctl.call("stats")).group(1))
            rgb = tuple(c * level // 255 for c in rgb)
            if any(abs(a - b) > 8 for a, b in zip(got, rgb)):
                failures.append(f"{what}: pixel ({x},{y}) is {got}, expected {rgb}")

        # A slow pull: no scan pass may be skipped and every frame must fit the 16.7 ms budget.
        # (Frames that show no change are not drawn at all: at ~1 px per touch report some
        # reports repeat the previous position, so "drawn" is below 60 by design.)
        ctl.call("swipe 240 4 240 300 2500")
        pos = os.path.getsize(log)
        _, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
        m, pos = wait_for(log, r"STATS .*max_frame_ms=([\d.]+) drawn=(\d+) rows=\d+ missed=(\d+)", args.seconds, pos)
        print(f"drag: {m.group(2)} frames drawn in a second, {m.group(3)} scan passes skipped, "
              f"worst frame {m.group(1)} ms")
        if int(m.group(3)) or float(m.group(1)) > 16.6 or int(m.group(2)) < 40:
            failures.append(f"during a drag: {m.group(2)} frames drawn, {m.group(3)} passes skipped, "
                            f"worst frame {m.group(1)} ms")
        ctl.wait_event("gesture-done", args.seconds)
        # Let the lift reach the firmware before the next touch (one touch scan is 10 ms)
        _, pos = wait_for(log, STATS_RE.pattern, args.seconds, os.path.getsize(log))
        # Control Center: full screen; toggles in a column (Wi-Fi 72,160 / Bluetooth 72,272 /
        # microphone 72,384), brightness and volume sliders to the right; empty glass at the bottom
        CC = 480
        expect("tap 240 450", (0, 0, 0), "a tap on empty glass closes Control Center")

        expect("swipe 240 240 240 420 300", (0, 0, 0), "a swipe away from the top edge must not open the shade")
        expect("swipe 240 4 240 400 300", (CC, 0, 0), "pull from the top edge opens Control Center")
        expect("tap 72 160", (CC, 1, 0), "tap on Wi-Fi turns it on")
        expect("tap 72 272", (CC, 1, 1), "tap on Bluetooth turns it on")
        path = os.path.join(args.out, "shade_open.ppm")
        ctl.call(f"shot {path}")
        expect_pixel(path, 40, 160, (94, 92, 230), "the Wi-Fi button is on (accent disc)")
        expect_pixel(path, 40, 272, (94, 92, 230), "the Bluetooth button is on (accent disc)")
        expect("tap 72 160", (CC, 0, 1), "second tap on Wi-Fi turns it off")
        expect("swipe 240 445 240 100 300", (0, 0, 1), "swipe up closes Control Center")
        expect("swipe 240 4 240 400 300", (CC, 0, 1), "it opens again with the toggles as left")
        expect("tap 240 450", (0, 0, 1), "a tap on empty glass closes it")
        expect("swipe 240 4 240 60 600", (0, 0, 1), "a short slow pull springs back closed")
        # The same tap through QEMU's host input path (as a mouse in the window does): the button
        # event comes first, the position after it, in one batch
        expect("swipe 240 4 240 400 300", (CC, 0, 1), "pull from the top edge opens Control Center")
        qmp = Qmp(qmp_path, ctl)
        qmp.tap(72, 160)
        m, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
        m, pos = wait_for(log, STATS_RE.pattern, args.seconds, pos)
        m, pos = wait_for(log, STATS_LINE, args.seconds, pos)
        state = stats_fields(m.group(0))
        print(f"ui: {'host mouse tap 72 160':28s} -> shade={state['shade']} wifi={state['wifi']} bt={state['bt']}")
        if (state["shade"], state["wifi"], state["bt"]) != (CC, 1, 1):
            failures.append(f"host mouse tap on Wi-Fi: {state}, expected shade={CC} wifi=1 bt=1")
        expect("tap 240 450", (0, 1, 1), "a tap on empty glass closes it")

        # Home screen pages
        expect("swipe 400 240 80 240 300", {"page": 1}, "swipe left shows the second home page")
        expect("swipe 80 240 400 240 300", {"page": 0}, "swipe right goes back to the first page")

        # A display band cut short on the bus. On the chip the GDMA falls behind under Wi-Fi traffic,
        # the SPI stops with OUTFIFO_EMPTY_ERR and no completion interrupt comes (the UI used to
        # hang forever). The driver must finish the band, keep drawing and repaint the strip.
        before = os.path.join(args.out, "cut_before.ppm")
        ctl.call(f"shot {before}")
        ctl.call("spi-cut")
        expect("swipe 400 240 80 240 300", {"page": 1}, "the UI keeps drawing after a display band is cut short")
        expect("swipe 80 240 400 240 300", {"page": 0, "cut": 1}, "the cut band is counted (STATS cut=1)")
        after = os.path.join(args.out, "cut_after.ppm")
        ctl.call(f"shot {after}")
        # Below the status bar (its clock may tick): the same picture, no black strip left
        img_before, img_after = read_ppm(before)[2], read_ppm(after)[2]
        row = 480 * 3
        if img_before[48 * row:] != img_after[48 * row:]:
            failures.append("after a cut band the screen is repainted to the same picture")

        # Apps: the Settings icon (128,132). Settings is a list of sections whose rows start at
        # KIT_LIST_Y 160 and are KIT_ROW_H 68 high, groups 24 px apart: Wi-Fi 194, Bluetooth 262,
        # Экран 354, Звук 422, Ассистент 514, Погода 582, Система 674, Об устройстве 742. The
        # content is 680 px (last row bottom 776 - content origin 96); with END_PAD 16 and the
        # 28 px safe-area gap over the 384 px viewport it scrolls up to 680 + 16 + 28 - 384 =
        # 340 px, so at the end Ассистент shows at 514 - 340 = 174, Погода at 582 - 340 = 242
        # and Система at 674 - 340 = 334.
        expect("tap 128 132", {"app": "settings", "running": 1}, "the icon opens Settings")
        ctl.call("shot " + os.path.join(args.out, "settings_main.ppm"))
        # «Звук» (row centre 422) is visible without scrolling
        expect("tap 240 422", {"app": "settings"}, "the Звук row opens the sound screen")
        expect("tap 240 294", {"app": "settings", "mic": 0}, "the Microphone row turns the microphone off")
        path = os.path.join(args.out, "settings_sound.ppm")
        ctl.call(f"shot {path}")
        expect_pixel(path, 400, 294, (255, 255, 255), "Sound shows the microphone off (knob on the left)")
        # Control Center works over an app, and the app sees the change made there
        expect("swipe 240 4 240 400 300", {"app": "settings", "shade": CC}, "Control Center opens over an app")
        expect("tap 72 384", {"app": "settings", "shade": CC, "mic": 1}, "the microphone button over an app")
        expect("tap 240 450", {"app": "settings", "shade": 0}, "a tap on empty glass closes it over an app")
        path = os.path.join(args.out, "settings_after_shade.ppm")
        ctl.call(f"shot {path}")
        expect_pixel(path, 390, 294, (48, 209, 88), "Settings follows the change made in Control Center")
        expect("tap 60 72", {"app": "settings"}, "the back link returns to the section list")
        # «Экран» spans 320..388 (centre 354), also visible at offset 0
        expect("tap 240 354", {"app": "settings"}, "the Экран row opens the display screen")
        # Brightness slider (row centre y 226): at 255 the knob is at x 381; 288 px of travel for
        # 245 steps, so 29 px to the left is ~230
        got = ui_after("swipe 381 226 352 226 300")
        if got["app"] != "settings" or not 225 <= got["bright"] <= 235:
            failures.append(f"dragging the slider lowers the brightness: got {got['bright']}, expected ~230")
        path = os.path.join(args.out, "settings.ppm")
        ctl.call(f"shot {path}")
        expect_pixel(path, 200, 226, (94, 92, 230), "the slider is filled up to the knob")
        expect_pixel(path, 352, 226, (255, 255, 255), "the slider knob is at the brightness")
        # A tap on a pushed screen must not reach the slider of the screen under it
        # (Автоблокировка row 346 -> list; "30 секунд" row at y 226 = the slider row below)
        bright = got["bright"]
        ui_after("tap 240 346")
        expect("tap 120 226", {"app": "settings", "bright": bright},
               "a tap on a pushed screen does not move the slider of the screen under it")
        ui_after("tap 60 72")
        expect("tap 60 72", {"app": "settings"}, "the back link returns to the list")
        # «Погода» (centre 582) is past the 384 px viewport: at the 340 px end it shows at 242
        ui_after("swipe 240 420 240 120 400")                           # scroll the list to its end
        expect("tap 240 242", {"app": "settings"}, "the Погода row opens the weather screen")
        path = os.path.join(args.out, "settings_weather.ppm")
        ctl.call(f"shot {path}")
        expect("swipe 4 240 300 240 300", {"app": "settings", "running": 1}, "swipe from the left edge goes back a screen")
        expect("swipe 4 240 300 240 300", {"app": "launcher", "running": 1}, "on the first screen it goes home")
        # «Система» (centre 674): at the 340 px end it shows at 334
        expect("tap 128 132", {"app": "settings", "running": 1}, "Settings comes back without a restart")
        ui_after("swipe 240 420 240 120 400")                           # scroll the list to its end
        expect("tap 240 334", {"app": "settings"}, "the Система row opens the system screen")
        ctl.call("shot " + os.path.join(args.out, "settings_system.ppm"))
        expect("tap 60 72", {"app": "settings"}, "the back link returns to the section list")
        expect("swipe 240 476 240 300 120", {"app": "launcher", "switcher": 0, "running": 1},
               "a flick up from the bottom goes home")

        # App switcher: one running app (Settings)
        expect("swipe 240 476 240 250 1200", {"switcher": 1, "cards": 1}, "a slow pull up opens the switcher")
        ctl.call("shot " + os.path.join(args.out, "switcher.ppm"))
        expect("tap 240 430", {"switcher": 0, "app": "launcher", "running": 1}, "a tap outside the cards goes home")
        expect("swipe 240 476 240 250 1200", {"switcher": 1, "cards": 1, "app": "launcher"},
               "a slow pull up on the home screen opens the switcher")
        expect("tap 240 248", {"app": "settings", "switcher": 0}, "a tap on the front card opens its app")
        expect("swipe 240 476 240 250 1200", {"switcher": 1, "cards": 1, "app": "launcher"},
               "the pull from an app opens the switcher")
        expect("swipe 240 300 240 40 200", {"switcher": 0, "cards": 0, "running": 0, "app": "launcher"},
               "closing the last card goes straight home")
        # Brightness slider in Control Center (x 136..288, y 112..432): dragging down lowers it,
        # and the drag does not close Control Center
        before = got["bright"]
        expect("swipe 240 4 240 400 300", {"shade": CC}, "Control Center opens")
        got = ui_after("swipe 212 200 212 300 600")
        if not got["bright"] < before - 40 or got["shade"] != CC:
            failures.append(f"Control Center brightness slider: got bright={got['bright']} (from {before}) "
                            f"shade={got['shade']}")
        final_bright = got["bright"]
        expect("tap 240 450", {"shade": 0}, "a tap on empty glass closes it")

        # Clock opens from its tile (second slot): an empty list on a fresh device, then «+» in
        # the header (432,76) pushes the alarm editor; its «Отмена»/back link (60,72) returns.
        expect("tap 352 132", {"app": "clock", "running": 1}, "the Часы icon opens Clock")
        ctl.call("shot " + os.path.join(args.out, "clock_empty.ppm"))
        expect("tap 432 76", {"app": "clock"}, "the plus button opens the alarm editor")
        path = os.path.join(args.out, "clock_editor.ppm")
        ctl.call(f"shot {path}")
        expect_pixel(path, 240, 390, (32, 32, 32), "the alarm editor shows the time card")
        expect("tap 60 72", {"app": "clock"}, "the editor's cancel link returns to the list")
        expect("swipe 240 476 240 300 120", {"app": "launcher", "running": 1},
               "a flick up from the bottom goes home from Clock")

        # The home screen has only the two built-in tiles (Settings and Часы): the bottom row of
        # the 2x2 page is empty, so taps where an installed WASM app used to sit open no app
        expect("tap 128 310", {"app": "launcher"}, "a tap on the empty third home slot opens nothing")
        expect("tap 352 310", {"app": "launcher"}, "a tap on the empty fourth home slot opens nothing")

        # Lock screen and sleep (always-on display is on by default)
        expect("key pwr", {"locked": 1, "display": "aod"}, "PWR puts the screen to sleep with the clock on")
        path = os.path.join(args.out, "aod.ppm")
        ctl.call(f"shot {path}")
        expect_pixel(path, 240, 400, (0, 0, 0), "the always-on display is black around the clock")
        expect("tap 240 300", {"locked": 1, "display": "on"}, "a tap wakes the screen to the lock screen")
        ctl.call("shot " + os.path.join(args.out, "lock.ppm"))
        expect("swipe 240 400 240 340 300", {"locked": 1}, "a short swipe up does not unlock")
        expect("swipe 240 400 240 120 300", {"locked": 0, "app": "launcher"}, "a swipe up unlocks")
        expect("key pwr-long", {"menu": 1, "locked": 0}, "long PWR opens the power menu")
        ctl.call("shot " + os.path.join(args.out, "power_menu.ppm"))
        expect("swipe 84 268 220 268 300", {"menu": 1}, "a capsule released half way does nothing")
        expect("tap 240 358", {"menu": 0}, "Cancel closes the power menu")

        torn = int(re.search(r"torn=(\d+)", ctl.call("stats")).group(1)) - torn0
        # Like the real board, the panel model may not answer reads: then there is no scan
        # position (and no TE without the board mod), frames go by the clock and tears are
        # expected — reported, not failed (docs/BRINGUP.md, docs/hw/TE_MOD.md)
        unsynced = "does not answer reads" in open(log, errors="replace").read()
        print(f"panel: {torn} torn scan passes over the whole run"
              + (" (no scan sync on this board: expected)" if unsynced else ""))
        if torn and not unsynced:
            failures.append(f"{torn} torn scan passes during the animations")

        # Restart from the power menu: the firmware boots again (settings flushed first)
        ui_after("key pwr-long")
        boot_pos = os.path.getsize(log)
        ctl.call("swipe 84 268 430 268 400")
        _, boot_pos = wait_for(log, r"BOOT ok", args.seconds, boot_pos)
        pos = wait_splash(log, args.seconds, boot_pos)
        print("power menu: restart booted again")
        # Power off: the PMU cuts the power, the emulator ends
        ui_after("key pwr-long")
        ctl.call("swipe 84 156 430 156 400")
        try:
            proc.wait(args.seconds)
            print("power menu: powered off")
        except subprocess.TimeoutExpired:
            failures.append("the power off capsule did not power the board off")
    except Exception as e:  # noqa: BLE001 - report any harness failure as a test failure
        failures.append(f"{type(e).__name__}: {e}")
    finally:
        stop_emulator(proc)

    # Reboot from the same flash: the settings changed above must be there
    if not failures:
        proc, log, _, _ = start_emulator(image, args.out, "-reboot")
        try:
            _, pos = wait_for(log, r"BOOT ok", args.seconds)
            pos = wait_splash(log, args.seconds, pos)
            m, pos = wait_for(log, STATS_LINE, args.seconds, pos)
            state = stats_fields(m.group(0))
            print(f"reboot: app={state['app']} wifi={state['wifi']} bt={state['bt']} bright={state['bright']}")
            want = {"app": "launcher", "wifi": 1, "bt": 1, "mic": 1, "bright": final_bright}
            wrong = {k: state.get(k) for k in want if state.get(k) != want[k]}
            if wrong:
                failures.append(f"settings after reboot: got {wrong}, expected {want}")
        except Exception as e:  # noqa: BLE001
            failures.append(f"reboot: {type(e).__name__}: {e}")
        finally:
            stop_emulator(proc)

    # A cold boot on the battery (no charger): the bar must show the level at once, not wait for
    # a charger event. The gauge can answer 0 for a moment after power-up; the firmware retries
    # and must not paint an empty battery.
    if not failures:
        proc, log, _, _ = start_emulator(image, args.out, "-battery", ("-global", "axp2101.charger=off"))
        try:
            _, pos = wait_for(log, r"BOOT ok", args.seconds)
            m, pos = wait_for(log, STATS_LINE, args.seconds, pos)
            state = stats_fields(m.group(0))
            print(f"on battery: battery={state['battery']}")
            if state.get("battery") != 80:
                failures.append(f"a cold boot on the battery shows battery={state.get('battery')}, expected 80")
            if state.get("charging") != 0:
                failures.append(f"the board reports charging={state.get('charging')} while on the battery")
            # The gauge falls 1 % a minute in the model and the board prints the whole session
            # after two samples: 1 %/min is 60 %/h. This is the meter (the AXP2101 has no current
            # ADC); asserting the two-minute session keeps the CI step short.
            m, _ = wait_for(log, r"session (\d+) % in (\d+) min \(([\d.]+) % per hour", 240)
            if int(m.group(2)) < 1 or abs(float(m.group(3)) - 60.0) > 2.0:
                failures.append(
                    f"session after {m.group(2)} min: {m.group(3)} %/h, expected 60 at 1 %/min")
            else:
                print(f"drain: {m.group(1)} % in {m.group(2)} guest minutes = {m.group(3)} %/h")
        except Exception as e:  # noqa: BLE001
            failures.append(f"on battery: {type(e).__name__}: {e}")
        finally:
            stop_emulator(proc)

    print(f"artifacts: {args.out}")
    if failures:
        for f in failures:
            print(f"FAIL: {f}")
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())

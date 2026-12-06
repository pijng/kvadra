---
name: emulator-verify
description: Build the AMOLED-2.16 firmware and verify a change in the board emulator — smoke test, scripted gestures, screenshots and animation frame captures, reading STATS. Use after any firmware change and whenever a visual or timing claim needs proof.
---

# Build and verify in the emulator

Every firmware change ends here: build, run the smoke test, look at the screen. Tests alone are
not proof for UI work — capture frames and look at them.

## Build

```bash
tools/build_firmware.sh 2>&1 | grep -E 'error|warning:|Wrote|binary size'   # -> firmware/build/flash_image.bin (16 MB)
emulator/build.sh                                                      # after changes in emulator/src or patches
```

- Success = the final `Wrote .../firmware/build/flash_image.bin (16777216 bytes)` line. If that
  line is missing the build FAILED, even if later steps ran — do not flash or test that image.
- Warnings are errors (`-Wextra -Werror`). An empty grep (besides `Wrote`) = clean build.
- After changing `firmware/sdkconfig.defaults`: `rm firmware/sdkconfig`, then build.
- `fatal: No names found` during the build is harmless.
- PATH quirk: build scripts use `emulator/.venv` (a broken depot_tools ninja is on PATH).

## Smoke test (must pass)

```bash
python3 tools/emu_smoke.py --out /tmp/smoke 2>&1 | grep -E 'FAIL|PASS|torn|drag|reboot'
```

- Runs headless with `--icount-fast` on a **copy** of the image (the emulator writes flash),
  then reboots from that flash to check persistence. Artifacts (PPM shots, console log) in `--out`.
- Checks: boot, 60 fps loop, idle draws nothing, drag at 60 fps with every frame < 16.6 ms,
  `torn=0`, gestures and app flows via `STATS` fields, pixel colours of key widgets.
- A second emulator then boots on the battery (`-global axp2101.charger=off`) and asserts
  `battery=80` right after boot (a cold boot must show the level without a charger event) and
  `drain 60 %/h` after 10 guest minutes — the model's gauge falls 1 %/min. Under `--icount-fast`
  guest time runs ~10× faster than real, so those 10 guest minutes cost ~1 min.
- When UI layout changes, update coordinates in `tools/emu_smoke.py` — read the screenshot to
  get them; never guess. Prefer expectations that are robust to ±1 touch sample.
- Home screen: Settings icon (128, 132), Часы icon (352, 132); the bottom row of the 2×2 page
  is empty (the repo ships no WASM app). «Система» lives inside Settings: swipe 240 400→240 200,
  then tap 240 334.

## Look at the screen

```bash
emulator/.venv/bin/python tools/emu_capture.py "tap 140 120" frames:open:16:20 shot:settings \
    "swipe 240 476 240 250 1200" now:mid shot:switcher
```

Then `read /tmp/amoled216-capture/sheet.png` (contact sheet) or single `NN_name.png`.

- Step commands are control-socket commands (below). `touch down/move/up` lets you hold a
  finger mid-gesture — put `wait:MS` between them, otherwise the whole stroke lands in one
  touch scan and the firmware sees a tap.
- A frame shot during a panel write can look skewed for one frame — compare neighbours before
  calling it a bug.
- Steps: `shot:NAME` waits until the UI settles and prints STATS; `now:NAME` shoots at once;
  `frames:NAME:MS:N` = N shots MS ms (guest time) apart; `wait:MS`.
- Separate independent gestures with `shot:`: a tap followed at once by a swipe lands the swipe
  in the middle of the opening transition.
- Boot shows a splash first; the tools wait for `splash=0` in STATS (`--splash` captures it).
- Motion problems (jitter, hooks, bounces): measure per-frame positions — see `animation-debug`.

## Control socket (`help` lists all; one command per line)

`touch down|move X Y`, `touch up`, `tap X Y [MS]`, `swipe X0 Y0 X1 Y1 MS`,
`key pwr|pwr-long|boot-down|boot-up` (PWR short: sleep/wake, long: power menu; the power off capsule ends QEMU via AXP2101 0x10 bit 0), `shot PATH.ppm`, `stats`, `spi-cut` (fault: the next display band is cut short as when the chip's GDMA falls behind — SPI stops with OUTFIFO_EMPTY_ERR, no TOTAL_EOF), `scale K`, `window N`.
Gestures emit `event gesture-done` 40 ms (virtual) after the lift, so back-to-back taps stay two strokes (the touch controller reports at its own rate). `stats` → panel model counters incl. `torn`, `brightness`,
`vtime_ms` (guest time).

## STATS line (firmware console, once per guest second)

`fps` scan passes/s (60 expected) · `frame_ms`/`max_frame_ms` busy time of drawn frames
(budget 16.6) · `render_ms` · `drawn` frames that sent pixels · `rows` avg damaged rows ·
`missed` scan passes without a frame · `late` frames pushed to the next pass by slow callbacks ·
`cut` display bands cut short on the bus since boot (each forces a full repaint; on the board a
few per hour under Wi‑Fi traffic is expected) ·
shell state: `shade wifi bt app running switcher cards page battery bright`.
Parse with `emu_smoke.stats_fields(line)`; match whole lines with `emu_smoke.STATS_LINE`
(the log is read while the guest writes it).

## Emulator modes (`emulator/run.sh`)

- default: guest time = host time; rare tears from host stalls. For the user's interactive use.
- `--icount`: deterministic CPU (~250 MIPS), idle in real time, ~0.8× real time under load.
- `--icount-fast`: idle skipped, guest clock races ahead (clocks/uptime "fly") — tests only.
- `--headless`, `--scale K` (1 = true panel size), `--control PATH`, `--serial FILE`, `-- QEMU args`.
- QMP `screendump` corrupts images whose width × 3 is not a multiple of 4 — use `shot`.

## On the real board (no hands needed)

The board's service console drives and photographs the real UI (`docs/BRINGUP.md` «Сервисная консоль»).
Flash only the app (~25 s incl. boot, keeps NVS and /storage):

```bash
source ~/esp/esp-idf/export.sh
cd firmware/build && python -m esptool --chip esp32s3 --port /dev/cu.usbmodem* -b 921600 \
    write_flash 0x30000 amoled216.bin
```

Then `emulator/.venv/bin/python tools/console.py tap X Y` / `swipe X0 Y0 X1 Y1 MS` and
`emulator/.venv/bin/python tools/shot.py /tmp/x.png` (read the PNG). Also `mem` (heap: internal /
DMA / PSRAM free, largest, min, total) and `wifi …` / `bt …` for the radio. Full details and the
STATS/reset recipe: skill `board-verify`.

The emulator has **no radio**: `radio_present()` (all-zero factory MAC) makes the services log
`unavailable: no radio (emulator)`, and Settings shows «Wi-Fi недоступен на этом устройстве».
Wi-Fi/BLE UI and behaviour must be verified on the board. «Система» is reached as above; the
same taps work on the board. Everything else (radios, real panel timing, brightness, AOD) is in
`board-verify`.

## Interpreting results

- Emulator timing ≠ hardware (no PSRAM/cache model). Treat < 14 ms frames as "probably OK",
  15–16.6 ms as a risk to re-check on the board, and say so in the report.
- One `missed=1` at an app transition = the snapshot frame (known, ~30 ms, no tear).
- Tests start from a fresh image: NVS erased, /storage restored from `firmware/build/storage.bin`
  (installed WASM apps), so runs do not depend on earlier interactive sessions.
- The CO5300 model does not answer reads by default (like the real board, `answers-reads=off`):
  no scan position, frames paced by the clock, tears expected — the smoke test reports the
  torn count instead of failing when the firmware logs "does not answer reads".
- A torn pass prints `co5300: torn pass at N ms: rows written behind the scan (e.g. A) and ahead
  of it (e.g. B)` to `qemu.log` (virtual ms ≈ firmware log time): match it to the STATS second
  and the step. Four torn passes at ~2.0–2.6 s are the boot splash (counted before `torn0`).
- Report what was exercised: smoke PASS line, worst frame, torn count, screenshots viewed.

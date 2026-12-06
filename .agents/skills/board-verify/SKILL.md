---
name: board-verify
description: Verify firmware on the real AMOLED-2.16 board — flash the app, drive the UI with the service console (tap/swipe/shot), read STATS and heap over serial, and know which claims only the board can settle (radio, panel timing, brightness, power). Use after emulator checks pass and whenever a claim is about real hardware.
---

# Verify on the real board

The board is connected at `/dev/cu.usbmodem*`; the number changes on reconnect (21401, 21201, …),
so always glob. Host Python with pyserial + PIL: `emulator/.venv/bin/python`. `tools/console.py`
and `tools/shot.py` take the first matching port. Opening the port resets the board (DTR/RTS):
a command sent right after opening runs before the services are up — `sleep 8` after a connect
before `tools/console.py …` (`CONSOLE_WAIT` only extends how long the reply is read).

## Build and flash

```bash
tools/build_firmware.sh
# success = last line "Wrote .../firmware/build/flash_image.bin (16777216 bytes)"
tools/flash.sh          # app at 0x30000 + otadata erase, ~25 s incl. boot, keeps NVS + /storage
tools/flash.sh --full   # whole 16 MB image: wipes NVS and /storage
```

- `tools/flash.sh` erases otadata (0xf000, 0x2000) as well, so the slot just written boots — after
  an OTA the board otherwise boots the other slot and looks unchanged. `PORT=/dev/cu.usbmodem…` to
  pick one when several match.
- `--full` only when the partition table or first-boot contents change.
- Never flash while an OTA download or a battery measurement is running: a flash resets the board
  and wipes the drain history (%/h needs unbroken time on the battery).
- If the `Wrote .../flash_image.bin` line is missing the build FAILED — do not flash, even if
  later steps ran. `fatal: No names found` is harmless.
- After editing `firmware/sdkconfig.defaults`: `rm firmware/sdkconfig` then build.

## Console commands (`tools/console.py <cmd>`, answer ends `ok …` / `err …`)

| Command | Does |
|---|---|
| `time <unix>`, `tz <minutes>` | clock/RTC (UTC) and zone; `tools/set_time.py` |
| `madctl <hex>`, `pace 0..2`, `rowns <ns>` | panel orientation, frame write pacing |
| `pmu` | AXP2101 registers |
| `bat`, `bat clear` | battery %, mV, charging; `drain <win> min: D ± R %/h over N min, ~mA at 1000 mAh` (± = one gauge step over the window); the history freezes while charging, so read the last on-battery slope while plugged or unplug → wait ≥10 min → plug → read; `bat clear` resets it |
| `regs <from> <to>`, `pmuw <reg> <val>` | raw AXP2101 read/write (hex) — e.g. `pmuw 30 ff` enables every ADC channel |
| `net window` | background sync window: `open, unrestricted` / `open, N ms left` / `closed, next in N ms` (see OS_EVT_WIFI / Wi-Fi sleep) |
| `set <key> <value>` | any system setting as the UI would; `set <key>` alone echoes the stored value or `not set`; `set autolock 0` before a long tap/shot session (the board locks after 60 s and taps then hit the lock screen), restore with `set autolock 60` |
| `mem` | internal / DMA / PSRAM: free, largest, min, total |
| `tap x y`, `swipe x0 y0 x1 y1 [ms]` | synthetic touch through the real touch queue |
| `shot` | screen as base64; `tools/shot.py out.png` writes a PNG (~1 s) |
| `wifi [status\|scan\|list\|join <ssid> [pass]\|forget <ssid>]` | Wi-Fi service |
| `wifi period <s>`, `wifi window <s>` | sleep-policy timing: sync-window period and length (default 15 min / 12 s) — for battery tests |
| `bt [scan\|list]` | BLE address/scan (scan lasts 8 s) |

UI loop: `tap`/`swipe` by screenshot coordinates, then
`emulator/.venv/bin/python tools/shot.py /tmp/board.png` and read the PNG. Scans take seconds:
poll `wifi status` / `wifi list` instead of assuming instant results.

## STATS and reset

115200 baud, one line per second. Fields: `fps frame_ms scanline render_ms max_frame_ms drawn
rows missed late`, touch `touches down x y`, system `battery bright locked display menu`, shell
state.
Read it without the command replies:

```python
import glob, serial, time
p = serial.Serial(sorted(glob.glob('/dev/cu.usbmodem*'))[0], 115200, timeout=0.2)
p.dtr = False; p.rts = True; time.sleep(0.15); p.rts = False   # DTR/RTS reset pulse
end = time.time() + 8
while time.time() < end:
    line = p.readline().decode(errors='replace')
    if line.startswith('STATS'):
        print(line.strip())
```

Reset with the DTR/RTS pulse (the board's auto-reset circuit; esptool drives the same lines) or
power-cycle. STATS interleaves with logs — filter by prefix.

## A hang: collect evidence before resetting

- Do not reset. Check what still lives: `tools/console.py mem` (console task) and whether STATS
  lines still come (UI task). Console alive + no STATS = the UI task is blocked.
- Task backtraces without new firmware: `openocd -f board/esp32s3-builtin.cfg` (service) +
  `xtensa-esp32s3-elf-gdb -batch -ex 'target extended-remote :3333' -ex 'thread apply all bt'
  firmware/build/amoled216.elf`; static state: `p 'co5300.c'::s`. Attaching over the built-in
  USB-JTAG RESETS the cores (PC 0x40000400, "Core was reset"): RAM (tasks, driver state) is the
  hang's, peripheral registers are reset values — read registers from firmware instead (a timed
  wait that logs them, as `co5300.c` `log_stall` does). Stop OpenOCD and reflash afterwards.
- Reproduce with a scripted loop over the serial port (one process owns the port: send `tap`/
  `swipe`, read the log, stop when STATS stop), then fix and re-run the same loop.

## Heap and what only the board can prove

- `tools/console.py mem` after boot with Wi-Fi + BLE on: internal free ~79 KB, minimum ~43 KB (BLE off: ~115 KB);
  check `largest` can still satisfy the next DMA/band allocation. See skill `memory-budget`.
- «Настройки → Система» shows the same trend: swipe 240 400→240 200, tap 240 334; two charts
  («свободно X из Y», columns = used, dashed red line = total) update once per second.
- Board only: Wi-Fi/BT scan, join, password, reconnect, SNTP→RTC (the emulator has no radio:
  services log `unavailable: no radio (emulator)`, UI shows «Wi-Fi недоступен на этом устройстве»);
  real panel timing/tears/scanline; brightness 0, AOD, sleep/wake, touch calibration; actual
  PSRAM speed; charging and power-off.
- The user must judge by eye: colours and dithering at 50–70 cm, true black at brightness 0,
  motion smoothness, fonts at distance, audio. Screenshots prove pixels, not perception.

Home-screen taps (same as the emulator smoke test): Settings (128, 132), Часы (352, 132); the
bottom row is empty (the repo ships no WASM app).

Report: which commands/gestures ran, screenshots viewed, STATS numbers, `mem` before/after, and
what was NOT verified on the board.

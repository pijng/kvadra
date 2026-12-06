---
name: emulator-dev
description: Change the AMOLED-2.16 board emulator (Espressif QEMU fork) — device models (CO5300 panel, CST9220 touch, I2C chips, GPIO, GPSPI), machine wiring, control socket commands, window/scaling, and upstream QEMU patches. Use when the emulator misbehaves or needs a new peripheral or feature.
---

# Emulator development

QEMU = Espressif fork pinned in `emulator/qemu.pin`, built into `emulator/build/`.

## Layout

| Path                                                            | What                                                                               |
| --------------------------------------------------------------- | ---------------------------------------------------------------------------------- |
| `emulator/src/hw/amoled216/*.c`, `src/include/hw/amoled216/*.h` | our models; symlinked into `qemu-src/hw/amoled216` by `build.sh`                   |
| `emulator/patches/0001-esp32s3-amoled216.patch`                 | all edits to upstream files (esp32s3.c wiring, meson, gdma, cocoa.m, qemu-timer.c) |
| `emulator/qemu-src/`                                            | checkout (gitignored)                                                              |
| `emulator/run.sh`                                               | launcher: window size/`unit`/`hidpi` from the Mac's display, modes, control socket |

## Workflow

- Our models: edit `emulator/src/...`, then `emulator/build.sh`. No patch step.
- Upstream files: edit in `emulator/qemu-src/`, then **`emulator/build.sh --save-patch`** —
  otherwise the change is lost on a clean checkout. `--clean` rebuilds from scratch.
- Build has no gnutls/slirp/nettle (brew is broken here): no network in the emulator yet.
- Add `#include <math.h>` etc. explicitly; QEMU builds with implicit-declaration errors.

## Models (board.c machine `esp32s3-amoled216`)

- Properties: `control`, `te-gpio`, `window` (points), `unit` (points at scale 1), `hidpi`,
  `refresh-mhz`. Keys in the window: P/L power, B boot, 1–4 scale.
- `co5300.c`: QSPI command parser, GRAM, scanner at 60 Hz (vblank 18 lines) driving `0x45`
  scan line and the `torn` counter, brightness, area-weighted resampling to the window
  (`taps_init`), `co5300_set_window` for live resize, `co5300_save_ppm` for `shot`. Rows are
  presented as the scan passes them (that is what `torn` measures), but copied to the window
  only when a pass ends: the host window refreshes at its own times and would otherwise show a
  seam between two frames that the real panel never shows to the eye.
- `cst9220.c`: reports at the scan cadence (100 Hz), lift reported on the next scan.
- `axp2101.c` (battery 80 %, charging), `pcf85063.c` RTC, `qmi8658.c`, `es_codecs.c`, `esp32s3_i2c.c`,
  `esp32s3_gpspi.c` (inline completion), `esp32s3_gpio_full.c`.
  - QOM bool property `charger` (default true): `-global axp2101.charger=off` boots on the
    battery — no VBUS (ADC 0, STATUS1 VBUS bit clear) and STATUS2 = 0, so charging direction 00.
    In that mode the fuel gauge (0xA4) falls 1 % per guest minute (counted from VM start), so
    drain tests take minutes, not hours.
  - The device has no current channel: the ADC block is vbat/TS/VBUS/VSYS/TDIE only, and the gauge
    is the only meter — firmware must derive mA from %/h, not from a current register.
- Control socket commands live in `board.c ctl_command()`; keep `help` text in sync and document
  new ones in README (Russian) and `emulator-verify`.

## Rules

- Model the datasheet/TRM behaviour; where the hardware is unknown (scan direction, vblank),
  keep the assumption documented in the model header and in PLAN.md "проверить на плате".
- Host UI work happens at the UI refresh rate (`gfx_update`), never per guest event (BQL).
- Verify: `emulator/build.sh`, then the firmware smoke (`emulator-verify`); for window/scaling
  changes, measure the window (CoreGraphics window list) and screendump at a width with
  width × 3 % 4 == 0.

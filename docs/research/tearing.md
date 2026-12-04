# Why the reference firmwares do not tear, and why we do

Board: Waveshare ESP32-S3-Touch-AMOLED-2.16, 480x480 AMOLED, CO5300 over QSPI at 80 MHz.
Repo state: `waveshare` @ `0a38c00`.
External trees read (cloned to `/tmp/tear_research/src`):

| Tree | Commit | Purpose |
|---|---|---|
| `PopaSpinka/HaloWatch` | `c925c5b` | watch firmware on the 1.75C (CO5300, 466x466), reported tear-free |
| `waveshareteam/ESP32-S3-Touch-AMOLED-2.16` | `4608af9` | official examples for our exact board |
| `kodediy/esp_lcd_co5300` | `610bdac` | registry CO5300 esp_lcd driver (same code as the official one) |
| `espressif/esp-iot-solution` (master) | fetched raw | official `esp_lcd_co5300`, `esp_lcd_sh8601`, `esp_lv_adapter` |
| `facebookincubator/muse-gadget-sdk` PR #241 | fetched diff | TE-synchronised CO5300 driver, the most explicit public description of the tear mechanism |

Facts from our repository are cited as `path:line`. Facts from cloned trees are cited as
`repo/path:line` (the clones are not part of our repo and were not copied into it).

---

## 0. Summary

1. **The two public firmwares we found that report "no tearing" on a CO5300 both use the
   panel's TE output wired to a GPIO.** HaloWatch uses `HALO_PIN_TE = 13`
   (`HaloWatch/libraries/Halo/src/halo_internal.h:14`, `halo_display.cpp:437-445`), and
   muse's CO5300 driver synchronises every band to TE edges
   (`muse-gadget-sdk` PR #241, `muse_lcd_bands.c`). Neither has a no-TE trick. Our board
   routes TE only to test pad TP3 (`docs/hw/TE_MOD.md:9-12`, schematic net `LCD_TE` /
   `PITP301`), so this class of solution is unavailable without a wire.
2. **The official Waveshare 2.16 BSP does not avoid tearing.** Its LVGL adapter is
   configured with `ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE`
   (`Waveshare-ESP32-components/bsp/esp32_s3_touch_amoled_2_16/esp32_s3_touch_amoled_2_16.c:565`),
   uses 50-row partial buffers (`:517-520`) at a 40 MHz QSPI clock
   (`esp_lcd_co5300.h:131-145`), and its examples never mention TE or tearing. The Arduino
   examples likewise use 40 MHz (`Arduino_ESP32QSPI.h:11-12`) and 0x36 = 0xA0 with no TE
   (`examples/arduino/01_HelloWorld/01_HelloWorld.ino:26`,
   `Arduino_CO5300.h:121-149`). They simply do not run full-screen 60 fps motion, so tearing
   is not exercised.
3. **The Espressif `esp_lcd_co5300` driver has no tear avoidance either**: 40 MHz QSPI,
   `draw_bitmap()` sends CASET/RASET then one `0x32` RAMWR transfer
   (`esp-iot-solution/.../esp_lcd_co5300_spi.c:287-314`), no TE, and `swap_xy()` returns
   `ESP_ERR_NOT_SUPPORTED` (kodediy `esp_lcd_co5300.c:342-350`).
4. **Our tearing is explained by two independent problems**, both visible in our own logs:
   * the stripe schedule is **not actually met** — `stripe_late` is 58 % of stripes in
     `hw/stripes_swipe.log:1` and 98 % in `hw/pairs_shade.log:1`, while a full frame fills
     16.36 of the 16.67 ms period; the write front therefore has no stable relation to the
     scan;
   * even if it were met, **the scan phase is unknown and drifts**: the panel runs from its
     own 22 MHz oscillator with ±2 % tolerance (datasheet lines 5268-5281) against our
     crystal-derived `esp_timer`; a 2 % mismatch walks the phase through a full frame in
     ~0.8 s, which matches "seams on some frames".
5. **A new datasheet gap that matters:** the CO5300 command table documents MADCTL bits only
   as MY/MX (lines 6166-6168, 8639-8690), yet Waveshare's own BSP uses 0x60/0xC0/0xA0 as
   90/180/270° rotations (`esp32_s3_touch_amoled_2_16.c:610-624`). So MV/MH exist although
   the datasheet marks them "don't care". Our 0xA0 is not a 180° flip: it is a **90°/270°
   rotation (MV set)**. With MV set, the panel's fixed gate scan becomes the memory **x**
   axis — which is exactly the "scan along columns, right to left" we measured. This
   reconciles our observation with every other CO5300 report (which says the scan is
   row-by-row **in the unrotated memory frame**).
6. **There is no software-only way to guarantee tear-free full-screen motion on this board.**
   The datasheet exposes the scan line only through 0x45 GSL (needs a working read path) and
   through TE/STESL (needs a pin); it has no frame-rate/porch/phase-reset command, no double
   buffer, and a single GRAM. The remaining options are (a) revive the read path, (b) probe
   TP3, (c) remove schedule jitter and accept rare seams, (d) reduce the updated area.

---

## 1. HaloWatch (Waveshare ESP32-S3-Touch-AMOLED-1.75C, CO5300, 466x466)

### 1.1 Board and TE wiring

* Board identified in `HaloWatch/README.md:60-76`: "1.75" AMOLED, 466 × 466, ... CO5300
  driver over QSPI, **TE signal**".
* Pins: `HALO_PIN_CS 12`, `HALO_PIN_TE 13`
  (`HaloWatch/libraries/Halo/src/halo_internal.h:12-14`). TE is a real GPIO on that board.
* README is explicit about the mechanism: "The display reports each refresh with its TE
  signal; a light frame is sent ahead of the refresh, a heavy one right behind it"
  (`HaloWatch/README.md:96`), and "The animation clock is the moment the screen will show
  the frame (taken from the TE signal ...)" (`:100`).

### 1.2 Driver architecture

The driver is essentially the same design as ours (register-level GPSPI2 + GDMA, recorded
"shapes", commands on one line, pixels on four):

* header comment: command = `0x02`, address = `{0x00, cmd, 0x00}`; pixels = `0x32` with
  address `0x003C00` (RAMWRC), RGB565 big-endian; window CASET/PASET then RAMWR; window runs
  to the bottom of the screen (`HaloWatch/libraries/Halo/src/halo_display.cpp:1-20`).
* QSPI bus on SPI2, `spi_bus_initialize`, two devices: `dev_init` at **40 MHz** and
  `dev_fast` at the configured rate (`halo_display.cpp:366-382`).
* Default runtime rate **80 MHz**, 3 DMA buffers of 16 rows, "80 МГц — круг за 9,6 мс"
  (`HaloWatch/libraries/Halo/src/Halo.h:38-39`).
* Band size 16 rows (`Halo.h:30`), buffers are `HALO_ROWS * HALO_W * 2` = 14,912 B each
  (`halo_display.cpp:26`, `:404-408`).
* No LVGL, no Arduino_GFX: own drawing engine; the README table says "own driver"
  (`README.md:74`).

### 1.3 Init sequence (much shorter than ours)

`halo_display.cpp:392-401`:

```
reset (RST high 10 ms, low 120 ms, high 120 ms)
0x11            Sleep Out, 120 ms
0xFE 0x00       page 0
0xC4 0x80       SPI mode
0x3A 0x55       16 bit/pixel
0x53 0x20       brightness by 0x51
0x63 0xFF       HBM brightness
0x36 0x00       MADCTL: no rotation, RGB
0x20            inversion off
```

After the first black frame it sends `0x29` (display on), `0x51 brightness`,
`0x58 0x00` (contrast enhance off) and `0x35 0x00` (TE on, V-blank mode)
(`halo_display.cpp:429-437`).

Differences from ours: **no page-2 writes** (`0xFE 0x20`, `0x19 0x10`, `0x1C 0xA0`), **no
0x51/0x63 in the init table** (sent later), **0x20 inversion off**, and **MADCTL 0x00**
instead of 0xA0. Its CASET is offset by 6 because the 466-wide panel sits in a 480-column
RAM (`X_OFFSET 6`, `halo_display.cpp:26`, `:413`).

### 1.4 How frames are flushed and paced

* TE is enabled with `0x35 0x00`; the GPIO ISR runs on **any edge**. It treats the **rise**
  as the start of the inter-frame pause and the **fall** as the start of the row scan
  (`halo_display.cpp:249-275`). It measures the TE period and blanking; the blanking default
  is 616 µs (`halo_display.cpp:250`).
* The frame task waits for a TE (`hd_wait_te`), then for each damaged 16-row band:
  * decides **ahead** vs **chase** with `fits_ahead()`: can this band be written and still
    finish before the scan reaches its rows?
    (`halo_frame.cpp:270-285`, `:333-337`);
  * in chase mode it waits until the current pass has passed the band:
    `wait_until(scan + (y+rows)*row_us + 40)` (`halo_frame.cpp:377`);
  * then submits the band (`hd_send`), which sends CASET/PASET only when the window changes
    and otherwise uses RAMWRC continuation (`halo_display.cpp:196-219`).
* The model: `row_us = (period - blank) / HALO_H`; `scan = te_rise + blank`
  (`halo_frame.cpp:333-335`). The scan starts at the TE **fall** and lasts period −
  blanking.
* Full-screen cost at 80 MHz is ~9.6 ms (comment in `Halo.h:38`), less than the ~16 ms
  scan, so a whole frame can be written **ahead** of the scan if it starts at TE.

### 1.5 Why it does not tear (concretely)

Because it **knows the phase**. After the TE edge it knows exactly where the scan is (the
fall is line 0), so it can either put each band ahead of the scan or hold it until the scan
has passed. Without TE, its own model has no input: `hd_te_period()` returns 0 when no TE
arrived (`halo_display.cpp:296-298`), and the frame clock falls back to the board clock
(`halo_frame.cpp:427`). **HaloWatch is therefore evidence that TE is the fix, not evidence
that a CO5300 can be driven tear-free open-loop.**

---

## 2. Waveshare official 2.16 examples

### 2.1 ESP-IDF BSP (`waveshare/esp32_s3_touch_amoled_2_16` v2.0.x)

Init sequence (`Waveshare-ESP32-components/bsp/esp32_s3_touch_amoled_2_16/esp32_s3_touch_amoled_2_16.c:55-71`):

```
0x11            600 ms
0xFE 0x20
0x19 0x10
0x1C 0xA0
0xFE 0x00
0xC4 0x80
0x3A 0x55
0x35 0x00       TE on
0x53 0x20
0x51 0xFF
0x63 0xFF
0x2A 00 00 01 DF
0x2B 00 00 01 DF
0x36 0xA0
0x29            600 ms
```

This is exactly our sequence (`firmware/components/co5300/co5300.c:376-391`).

Display path:

* QSPI bus with `CO5300_PANEL_IO_QSPI_CONFIG`, whose `pclk_hz` is **40 MHz**
  (`esp_lcd_co5300.h:131-145`); panel driver `esp_lcd_co5300` with
  `use_qspi_interface = 1` (`:441-455`).
* LVGL through `esp_lv_adapter`: `buffer_height = 50`, `use_psram = true`,
  `require_double_buffer = true` (`:515-521`), and **`tear_avoid_mode =
  ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE`** by default (`:565`).
* No TE GPIO, no TE synchronisation. The Kconfig only exposes DPI frame-buffer count
  (`bsp_Kconfig:70-80`), irrelevant for QSPI.
* Rotation is done by MADCTL: 0x00/0x60/0xC0/0xA0 for 0/90/180/270
  (`esp32_s3_touch_amoled_2_16.c:610-624`). This is the evidence that MV/MH exist despite
  the datasheet's "don't care" bits.

Conclusion: the official BSP **can tear**; its 50-row partial updates at 40 MHz cannot even
keep up with the scan (48,000 B per 50-row band takes 2.4 ms at 20 MB/s, while the scan
covers 50 rows in 1.7 ms), and the adapter explicitly disables tear avoidance. It is not a
reference for a fix.

### 2.2 Arduino examples

* `Arduino_ESP32QSPI` bus, `Arduino_CO5300` driver, `gfx->begin()`, then
  `bus->writeC8D8(0x36, 0xA0)` — the same MADCTL as ours
  (`examples/arduino/01_HelloWorld/01_HelloWorld.ino:20-28`).
* Init table (`examples/arduino/libraries/GFX_Library_for_Arduino/src/display/Arduino_CO5300.h:121-149`):
  `0x11`, `0xFE 0x00`, `0xC4 0x80`, `0x3A 0x55`, `0x53 0x20`, `0x63 0xFF`, `0x29`,
  `0x51 0xD0`, `0x58 0x00`. No page-2 writes, no TE.
* The LVGL example uses a **single** draw buffer of `LCD_WIDTH * LCD_HEIGHT / 10` (23,040
  pixels, 46 KB) in internal RAM, flushes each LVGL area with a blocking
  `draw16bitRGBBitmap` (`examples/arduino/04_LVGL_QMI8658_ui/04_LVGL_QMI8658_ui.ino:12,
  53-66, 80-100`), and runs `lv_timer_handler(); delay(5);` in `loop()`
  (`:152-154`) — a ~5 ms LVGL tick, no render-mode/tear settings. No double buffering, no
  TE, no tear avoidance.
* The library's `setRotation()` constants are wrong for this panel (`X_AXIS_FLIP 0x02`,
  `Y_AXIS_FLIP 0x05`, `Arduino_CO5300.h:105-106`), another sign these examples are not
  maintained for tear-free motion.

---

## 3. Espressif `esp_lcd_co5300`

### 3.1 Registry/community driver (same source as official v1)

* Init: `MADCTL` (from `rgb_ele_order`), `COLMOD`, then
  `0x11`, `0x34` (TE **off**), `0xFE 0x00`, `0xC4 0x80`, `0x3A 0x55`, `0x53 0x20`,
  `0x63 0xFF`, `0x2A 00 16 01 AF`, `0x2B 00 00 01 F5`, `0x29`, `0x51 0xFF`, `0x58 0x00`
  (`kodediy/esp_lcd_co5300/esp_lcd_co5300.c:198-211`).
* `draw_bitmap()` sends CASET, RASET, then one `LCD_CMD_RAMWR` transfer through `tx_color`
  with opcode `0x32` (`esp_lcd_co5300.c:287-330`, `:157-173`). It never uses RAMWRC
  continuation and never waits for a frame boundary.
* `swap_xy()` is explicitly unsupported (`esp_lcd_co5300.c:342-350`) — i.e., the driver only
  knows MY/MX.
* QSPI `pclk_hz = 40 MHz`, `quad_mode = true`, `lcd_cmd_bits = 32`
  (`esp-iot-solution/.../include/esp_lcd_co5300.h:131-145`).

### 3.2 Official esp-iot-solution variant

* Default init (`off/esp_lcd_co5300_spi.c:212-225`): `0xFE 0x00`, `0xC4 0x80`,
  **`0x35` with zero data bytes** (TE on, but no mode byte — likely a bug), `0x53 0x20`,
  `0x51 0xFF`, `0x63 0xFF`, `0x2A 00 06 01 DD`, `0x2B 00 00 01 D1`, `0x11`, `0x29`.
* The README's custom-init example shows the intended TE setup:
  `{0x44, {0x00,0xC8}, 2}` (STESL to line 200) and `{0x35, {0x00}, 0}` (TE on, V-blank)
  (`off/README.md:96-105`). Nothing in the driver consumes TE or reads 0x45.

Conclusion: the official driver is a plain "write GRAM as fast as possible" driver. It is
not a tearing solution; it is the same class as ours, minus the custom pacing.

---

## 4. muse-gadget-sdk PR #241 — the clearest public model of the tear

PR: <https://github.com/facebookincubator/muse-gadget-sdk/pull/241>
Title: "esp32: draw in step with the panel's tearing-effect signal (Waveshare 1.75/1.75C,
ESP-Mosaico)".

Quoting the PR description (`/tmp/tear_research/src/muse241.diff`, commit message and
`muse_lcd_bands.c` comments):

* "The CO5300 AMOLED panels ... read their memory **top to bottom once a refresh (16.8 ms,
  0.6 ms of it blanking)** while QSPI writes it at its own pace. Wherever the scan and a
  write pass each other inside the written rows, that refresh shows the new picture on one
  side and the old one on the other: a tear line."
* "* Each band LVGL sends has been drawn whole, so its write time is known: a fixed cost
  plus its size at the wire's pace ... This allows the system to predict when QSPI writes
  will complete and synchronize them with the display's refresh cycle to avoid tearing."
* Code: `te_meets(t0, w, y1, y2, fall, p, scan)` tests whether a write of rows [y1,y2)
  starting at `t0` and taking `w` crosses any scan; `te_hold()` delays the band until it
  stays clear for its whole estimated duration; `te_done()` counts bands that met a scan.
* Model constants: `scan = period - blank`, `fall` = TE falling edge; a full 466 px screen
  write at their bus rate is **26 ms**, longer than the 16.2 ms scan, so a whole-screen
  write always tears; individual LVGL bands can be held clear.

This is important for us in two ways:
1. It confirms the scan is **rows** in the memory frame and that TE **fall** is the start of
   the active scan (the same model as HaloWatch).
2. It shows the correct fix when the frame is slower than the scan: **hold each band until
   the scan has passed it** (chase), which is exactly what our stripe schedule tries to do
   — but we have no `fall` and no measured write time, only a 60 Hz timer and a guessed
   510-line pass.

Why our case differs on geometry: muse/HaloWatch use **horizontal bands** (16 or N rows,
full width). We use **vertical stripes** (32 columns, full height). With MADCTL 0xA0 (MV=1)
our x axis is the gate axis, so a vertical stripe **is** a horizontal band in physical
terms. Our geometry is therefore equivalent; only the naming differs. This is [inferred]
from the MADCTL behavior (see §5.4), and it is testable (§7, E8).

---

## 5. CO5300 datasheet facts

File: `docs/hw/co5300-datasheet.txt` (V0.01, 2023).

### 5.1 QSPI write path

* QSPI uses `CSX`, `SCL`, `SIO0..SIO3`; the display reads on the rising edge of SCL
  (lines 1643-1650).
* Instruction codes: `0x02` command/pixel write, `0x03` command read, `0x32` 4-wire pixel
  write (24-clk address), `0x12` 4-wire pixel write (6-clk address), `0x72/0x52` 2-wire,
  `0x38` enter quad, `0xFF` reset to single (lines 1002-1013).
* Command write: instruction `0x02`, address `{0x00, CMD, 0x00}`, then parameters
  (lines 1026-1032).
* Pixel write address is `0x002C00` (RAMWR) or `0x003C00` (RAMWRC / memory continue)
  (lines 1097-1110, 1220). Our driver uses exactly these (`co5300.c:47-54`, `:520`).

### 5.2 Read path

* Read: instruction `0x03`, 24-bit address, then **SIO0 is Hi-Z and the DDI drives Dout on
  SIO0** (lines 1617-1630). There is no separate read-data lane in QSPI mode.
* The chip has a separate `SDO` pin ("Serial output signal in QSPI I/F ... If the host
  places the SDI line into high-impedance state during the read interval, the SDI and SDO
  can be tied together", lines 651-657), but the 2.16 module's FPC J4 brings out only
  `QSPI_SIO0..3`, `QSPI_SCL`, `LCD_CS`, `LCD_RESET`, `LCD_TE` (schematic net list, J4;
  `docs/hw/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf`). No `SDO` net exists on the board.
* Read timing: `TSCYC` read min 100 ns (10 MHz), `TSOD` max 45 ns (lines 5382-5405). Our
  read clock is exactly 10 MHz (`co5300.c:442-446`).
* Our board does not answer reads: ID returns `00` or `07 FF FF` (tail of our address bits
  with/without pull-up), which the driver detects as `can_read = false`
  (`co5300.c:529-543`; `docs/BRINGUP.md:109-112`). The Rust driver for the same board also
  marks readback as "unverified" (`tssujt/esp-hal-co5300/README.md`, Wiring section), so
  there is no public confirmation that reads ever work on this module.

### 5.3 Tearing effect

* TE pin is a digital output, enabled by software (lines 759-762). TE1 is a second output,
  "if not used, please open" (lines 763-766).
* Modes (lines 1726-1778, 1807-1822):
  * mode 1 (`0x35` M=0): V-blank only;
  * mode 2 (`0x35` M=1): V-blank + H-blank;
  * mode 3 (`0x44` N != 0): one pulse at scan line N;
  * `0x44` N=0 is equivalent to `0x35` M=0 (line 9111).
* `STESL 0x44` "turns on the TE output signal when the display module reaches line N";
  takes effect on the **frame following the current frame**; range 1..1280+porch
  (lines 9102-9117).
* `GSL 0x45` returns the current scan line N; total scan lines = `Vdisplay + Vporch`; line 0
  is the first line of V sync (lines 9181-9186). It needs the read path.
* TE is active low in Sleep In (line 9113). No GPIO on our board (TP3 only).

### 5.4 Frame rate, oscillator, porch

* Internal oscillator 22 MHz, tolerance ±2 % over temperature (lines 5268-5281).
* Vertical frame rate **60 Hz** typ; `VTOTAL`, `VSW`, `VFP`, `VBP` are **TBD** in the
  datasheet (lines 5425-5439). There is **no frame-rate control, porch, or oscillator trim
  command** in the command list (lines 6063-6360) — only `C2h` "Set_DSIP Mode" (DSI) and
  `C4h` "Set_DSPI Mode" (SPI), neither related to frame timing.
* Consequence: the panel's frame period is 16.67 ms ±2 % (16.33-17.00 ms), with an unknown
  porch. Our model assumes 60 Hz and 510 lines (`frame.c:68`), i.e. 32.68 µs per line and
  ~0.98 ms blanking. The true number may be 480 lines (34.7 µs, zero porch) or something
  else. The datasheet does not tell us; only TE or GSL can.

### 5.5 MADCTL (the important gap)

* Documented: `MY` (row increment), `MX` (column increment), `RGB`; bits 5/4/2/1/0 are
  marked "don't care" (lines 8639-8690; command list line 6166).
* Reality: Waveshare's BSP sets 0x60 for 90°, 0xC0 for 180°, 0xA0 for 270°
  (`esp32_s3_touch_amoled_2_16.c:610-624`), which only makes sense if bit 5 is **MV**
  (row/column exchange) and the usual ILI-style bit layout applies. The Arduino library's
  constants (`0x02`/`0x05`) are simply wrong, but the raw 0xA0 is used everywhere.
* Our init sets 0x36 = 0xA0 (`co5300.c:390`), i.e. MV=1 + MY=1 (and bit 5 set). **[inferred]**
  With MV=1, the host's x axis maps to the panel's gate axis, so the panel's fixed
  row-by-row gate scan appears as a scan along memory **x**. That is exactly the "columns,
  right to left" we measured (`docs/BRINGUP.md:113-120`). The physical panel still scans
  gate lines; only the memory coordinate system is rotated.
* There is no documented way to reverse the gate scan direction (no ML/MH in the CO5300
  table); MY/MX only reverse the address increment, which is what makes the scan appear
  right-to-left vs left-to-right in memory coordinates.

### 5.6 GRAM and display modes

* Single internal GRAM: "1,843,200 bits" (lines 224, 281), described as "480 x 480 x 1/3 x
  24 bits for 16.7M-color images" (lines 234-235). There is **no second frame buffer** and
  no "host frame update"/double-buffer mode anywhere in the command list.
* Partial window updates are supported ("specified GRAM window area can be updated
  selectively", lines 230-233), but they do not isolate the host from the scan.
* `DISPOFF 0x28`: "output from Frame Memory is disabled and blank page inserted ... no
  change of contents of frame memory ... no abnormal visible effect" (lines 7813-7817).
  It blanks the display; it does not offer a non-visible phase reset.
* `DISPON 0x29` only recovers from DISPOFF (lines 7889-7893). No documented frame/phase
  reset.
* Idle mode (`0x39`) only reduces color depth (lines 8790-8800). Partial mode (`0x12`,
  PTLAR) restricts the scanned area (lines 7380-7395); the rest is blank, so it cannot be
  used to hide writes.
* `SLPOUT/SLPIN` stop/start the display; not usable per frame.

### 5.7 Bus limits

* Write clock: `TSCYC` min 20 ns = **50 MHz** maximum; note 3 says the max SCL for 4-wire
  QSPI RGB888/666/555 is 50 MHz (lines 5377-5409). We run **80 MHz** (`co5300.c:441`),
  60 % over the spec. HaloWatch also runs 80 MHz and works, so the panel tolerates it, but
  it is a margin risk (temperature, FPC, batch) and should be treated as a variable in
  experiments, not as the tear mechanism (bit errors would show as wrong pixels, not clean
  seams).

---

## 6. Our setup vs the references — line-by-line differences that matter

| Item | Ours | HaloWatch | Waveshare BSP | Espressif driver | Tear relevance |
|---|---|---|---|---|---|
| TE GPIO | none (TP3 only) | GPIO13 (`halo_internal.h:14`) | none | none | **decisive** |
| TE command | `0x35 0x00` in init (`co5300.c:384`) | `0x35 0x00` (`halo_display.cpp:437`) | `0x35 0x00` (`bsp:63`) | `0x35` 0 bytes (`spi.c:216`) | none without pin |
| QSPI clock | 80 MHz (`co5300.c:441`) | 80 MHz runtime (`Halo.h:38`) | 40 MHz (`esp_lcd_co5300.h:136`) | 40 MHz (`:136`) | margin/latency |
| MADCTL | 0xA0 (`co5300.c:390`) | 0x00 (`halo_display.cpp:400`) | 0xA0 (`bsp:69`) | 0x00 default | geometry/scan axis |
| Page-2 init | `FE20,19=10,1C=A0` (`co5300.c:378-380`) | none | same as ours (`bsp:57-59`) | none | panel timing possibly |
| Inversion | not sent | `0x20` (`halo_display.cpp:401`) | not sent | `0x20` in example | visual only |
| Band shape | vertical 32-col stripes, full height (`frame.c:82`, `:352-414`) | 16-row bands, full width (`Halo.h:30`) | LVGL 50-row bands (`bsp:517`) | LVGL/area rectangles | equivalent under MV=1 [inferred] |
| Buffers | 3 x 16-row internal DMA (`co5300.c:443-448`, `:502`) | 3 x 16-row internal DMA (`Halo.h:39`) | LVGL draw buffers 2x50 rows in PSRAM (`bsp:517-520`) | user | not tear |
| Flush ordering | right-to-left stripes (`frame.c:361-414`) | ahead/chase per band (`halo_frame.cpp:333-377`) | immediate per area | immediate per area | **ordering/phase** |
| Pacing source | `esp_timer` 60 Hz, 510 lines (`frame.c:39-68`, `:340-343`) | TE edges, measured period/blank (`halo_display.cpp:250-298`) | none (LVGL timer) | none | **decisive** |
| Schedule margin | strips scheduled from `t0`, render ~12.9 ms of 15.7 ms slots (`frame.c:360-414`; `hw/stripes_swipe.log:1`) | estimates band write time from past bands, holds (`halo_frame.cpp:191-230`) | none | none | **high** |

Additional differences that are **not** tear causes but are worth knowing:

* Our read attempt uses `SPI_DEVICE_3WIRE` with command `0x03` (`co5300.c:486-497`, `:321-339`);
  HaloWatch never reads. The official/Rust drivers do not confirm reads on this module.
* Our `0x2A/0x2B` init sets 0..479; Waveshare BSP also 0..479; the registry driver defaults to
  22..431 / 0..501 and the official driver to 6..477 / 0..465 for other panels. Correct for ours.
* Our `0x3A=0x55` matches all references.
* Our `0x36=0xA0` matches Waveshare's default rotation; so the UI orientation is right, but
  the scan is on the memory x axis and the stripe logic is built around that (good).

---

## 7. Why ours tears — ranked hypotheses

### H1. No TE: the phase is unknowable and drifts (confidence: very high)

Evidence:

* HaloWatch and muse are tear-free **because** of TE; both explicitly say so
  (`HaloWatch/README.md:96-100`; muse PR #241).
* Our board has TE only on TP3 (`docs/hw/TE_MOD.md:9-12`; schematic J4 pin 3/TP3).
* The panel's frame clock is its own 22 MHz oscillator ±2 % (datasheet 5268-5281); the host
  frame clock is `esp_timer` from the 40 MHz crystal (`firmware/sdkconfig:797-798`). The
  relative period error can be up to 0.33 ms per frame, i.e. the phase walks through a full
  frame in ~50 frames (~0.8 s) at 2 % [computed]. Seams appearing "on some frames" and
  changing over seconds is the signature.
* Even with a perfect initial phase, our 510-line/60 Hz model (`frame.c:68`) has a guessed
  porch (datasheet says VFP/VBP are TBD), so the assumed scan speed can be wrong by several
  percent.

**Test (E3 + E2):** add a console `phase <us>` that shifts the stripe schedule by 0..16600 µs
in 500 µs steps. If one phase is clean for a few seconds and then develops seams, H1 is
confirmed (the beat walks the phase away). Measure the true period/blanking with a probe on
TP3 (E2) to predict the beat rate: at 2 % mismatch the clean window is ~0.8 s, at 0.1 %
it is ~16 s. If no phase is ever clean, H1 is not the only cause.

### H2. The stripe schedule is not met; the write front wanders (confidence: high)

Evidence:

* `hw/stripes_swipe.log:1`: `render_ms=12.87`, `frame_ms=16.36`, `submit_ms=2.10`,
  `drain_ms=0.78`, `stripe_late=113`, `drawn=13`. Fifteen stripes per frame (480/32) means
  ~195 stripe slots in 13 frames; 113 late = **58 %**.
* `hw/pairs_shade.log:1`: `acquire_ms=4.05`, `render_ms=12.68`, `frame_ms=19.39` (fps 56.5),
  `stripe_late=221`, `drawn=15` → 221/225 = **98 %** late.
* The stripe deadline is computed from `t0`, **before** `shell_frame()` and
  `scene_prepare()` (`frame.c:315-360`), so the first stripes are systematically late by
  the preparation time. The code comment admits the phase is unknown and that preparation
  "eats into the slack" (`frame.c:360-365`), but with render ~12.9 ms against 15.7 ms of
  slots there is almost no slack to eat.
* A 32-column stripe is 30,720 B = 0.77 ms at 40 MB/s; its slot is 32 x 32.68 µs = 1.05 ms,
  so the margin is only 0.28 ms. A 0.3 ms cache/FAT/NVS hiccup makes it late.
* When a stripe is late, its write crosses the scan line at a different point than the
  model; the next stripe starts from the nominal schedule, so the boundary between two
  stripes (a vertical seam in memory coordinates) shows two different frames.

**Test (E4):** move `ts` after `scene_prepare()`, submit only stripes that are ready on
time (skip the frame otherwise), and drop `stripe_late` to ~0. If seams persist with zero
late stripes, H2 is not the cause. If they vanish, H2 was dominant.

This hypothesis is independent of H1: even with a known phase, a schedule that misses its
deadlines by ~1 stripe produces seams.

### H3. Flash / PSRAM / cache stalls add jitter (confidence: medium-high)

This is the lead from <https://github.com/espressif/arduino-esp32/discussions/12339>.
Assessment for our case:

* The reported failure was an **RGB panel with continuous DMA refill from PSRAM**: a flash
  write locks SPI0/1, the CPU cannot fetch code from flash, the refill ISR is late, the
  panel shows a glitch. The accepted fix is `CONFIG_SPIRAM_XIP_FROM_PSRAM`, which copies
  `.text`/`.rodata` to PSRAM so instruction fetch no longer depends on the flash chip.
* Our panel has its own GRAM and our DMA source is **internal SRAM** band buffers
  (`co5300.c:502`), so there is no continuous refill to starve. The failure mode is
  different: a flash/cache stall delays **rendering and submission** of a stripe, which is
  exactly H2's jitter. The panel keeps scanning during the stall; a stripe that should have
  gone out at `tk` goes out late.
* Our firmware has 479 KB of `.flash.text` and 452 KB of `.flash.rodata`
  (`firmware/build/amoled216.map:25115`, `:42958`), i.e. nearly 1 MB of code/const data
  behind the flash cache. Caches are small: 16 KB instruction, 32 KB data
  (`firmware/sdkconfig:913-932`). Fonts, icons and UI code are fetched through them during
  the frame.
* Runtime flash traffic exists: `settings_flush()` (NVS) is called every frame in the gap
  (`frame.c:423`, `:452`), FAT reads happen for WASM apps, and the wallpaper/glass images
  live in PSRAM. The gap is not real when a frame already takes 16.36 ms of a 16.67 ms
  period.
* The fix is plausible but **not free**: ~931 KB would move to PSRAM (8 MB available),
  PSRAM is octal 80 MHz (`sdkconfig.defaults:14-17`), and `.text` from PSRAM is cached but
  slower on misses; PSRAM bandwidth is also used by assets. Because the panel DMA reads
  internal SRAM, the pixel path is unaffected. [inferred] XIP should reduce `stripe_late`
  and `max_frame_ms`, but cannot fix H1.
* Note: `firmware/sdkconfig.defaults:5` says QIO but the generated `firmware/sdkconfig:561`
  says `CONFIG_ESPTOOLPY_FLASHMODE="dio"`. If the board really boots in DIO, instruction
  fetch is half the QIO bandwidth and stalls are worse. Check the boot log/esptool before
  drawing conclusions.
* **Test (E5):** enable `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`, rebuild, rerun the same swipe, and
  compare `stripe_late`, `max_frame_ms`, `acquire_ms` and the seam frequency. Confirmation:
  a clear drop in `stripe_late`/`max_frame_ms` and fewer seams, without a change in phase
  behaviour. Cheaper isolation: skip `settings_flush()` during the swipe, disable Wi-Fi/BT,
  and run a non-WASM app; if seams drop, flash/NVS/FAT traffic is involved.

### H4. The scan-orientation/pacing model may be subtly wrong (confidence: medium)

* Both other CO5300 sources we read (HaloWatch and muse) say the panel scans **rows top to
  bottom** in the memory frame. We concluded "columns" from tear appearance
  (`docs/BRINGUP.md:113-120`). The MADCTL finding (§5.5) reconciles this: with 0xA0 (MV=1)
  our memory x is the gate axis, so a "column" scan in our coordinates is a row scan in the
  panel's native frame. The geometry is consistent, but the **line count and direction**
  (480 vs 510, right-to-left) are still guesses. If the true scan is 480 lines with a
  different porch, our 32.68 µs/line is off by up to 6 %, which alone walks the phase
  across a stripe in ~20 frames.
* There is no documented way to reverse the gate scan; MY/MX only reverse the address
  increment. If our right-to-left assumption is wrong, the stripes chase the scan from the
  wrong side and every frame tears at a different boundary.
* **Test (E6 + E2):** try 0x36 = 0x00, 0x60, 0xC0, 0xA0 (`0x36` one byte) and observe the
  tear orientation with a full-screen vertical gradient plus a moving bar; write one 16-row
  band and one 32-column stripe to see which axis the tear follows. Measure the true line
  count with GSL (E1) or TE (E2). Confirmation: 0xA0 makes the scan memory-x while 0x00
  makes it memory-y (MV theory), and the measured line count matches the pacing model.

### H5. 80 MHz overclock and init differences (confidence: low for tearing)

* The datasheet caps 4-wire QSPI at 50 MHz (lines 5377-5409); we run 80 MHz
  (`co5300.c:441`). HaloWatch also runs 80 MHz, so the panel tolerates it, but marginal
  timing could produce occasional bad pixels — not clean seams.
* Our init adds the page-2 writes `0xFE 0x20`, `0x19 0x10`, `0x1C 0xA0`
  (`co5300.c:378-380`) that HaloWatch omits but the Waveshare BSP includes. These are
  undocumented panel-timing/power registers; they could change the frame period/porch. We
  cannot read them back, so treat them as a variable: test the HaloWatch-style minimal init
  and see whether the seam beat changes.
* **Test (E7):** set `bus_hz` to 40 MHz. At 20 MB/s a full-height stripe cannot keep up at
  any width (write 48 µs per column vs 32.7 µs scan), so switch to 16-row full-width bands
  (15,360 B = 0.77 ms, scan 0.52 ms) and use the row pacing path (`PACE_RATE_DOWN`).
  Then compare with 80 MHz + 32-column stripes. Confirmation: if only 40 MHz is clean, the
  80 MHz overclock/margins matter; if 80 MHz is cleaner, write-speed margin (H2) matters.

### H6. "The others do not actually avoid tearing" (confidence: medium for Waveshare/Espressif, unknown for the colleague)

* Waveshare BSP: `TEAR_AVOID_MODE_NONE` (`bsp:565`), 40 MHz, 50-row buffers — it should tear
  on full-screen motion; its demos do not stress that.
* Espressif driver: no TE, no pacing — should tear.
* Colleague's ≤40 fps LVGL build: 40 fps by itself does **not** prevent tearing. A full
  480x480 frame at 40 MHz takes 23 ms, longer than a 25 ms period, so a full-frame flush
  is even more likely to cross a scan; at 80 MHz it is 11.5 ms of 25 ms. If it is truly
  tear-free, likely explanations are (in order): TE is wired/used on their revision or
  board; they flush only small dirty areas (watch UI); or they use a panel/board with a
  different scan/porch and got lucky. Their code is private, so this is [inferred] and
  should be checked by asking two questions: "is TE connected?" and "what is the flush
  granularity / buffer height?".
* **Test (E8 + ask):** if they say TE is connected, the comparison is settled. If not, ask
  for their buffer height and whether they ever animate a full-screen page; a 50-row
  partial flush that is held until the scan passes would tear at band boundaries too.

### H7. Buffer starvation / dual-core scheduling (confidence: medium, part of H2)

`acquire_ms=4.05` in `hw/pairs_shade.log:1` means the UI task waited 4 ms for a free band
buffer; during that time the scan moved ~120 lines. The helper core renders the next stripe
while the UI core renders the current one (`frame.c:246-258`, `:371-400`); if the helper is
late, the pair is late, and the buffer queue (3 buffers, `co5300.c:443`) fills. This is a
scheduling/latency problem, not a panel problem, but it directly moves the write front.
* **Test (E4 + logging):** log acquire/render/submit timestamps per stripe and compare with
  `tk`. Confirmation: a late helper or a buffer wait immediately precedes every visually
  observed seam; after giving the helper one more buffer (4 instead of 3) or moving the
  split, `acquire_ms` drops and seams decrease.

---

## 8. Experiments we can run without soldering

Each experiment is ordered by value. "No soldering" means firmware/config/console only,
except E2, which is a probe on an existing test pad (TP3).

### E1 (highest value): can the read path be revived?

Goal: get `0x45` GSL working, which would give the exact scan line and make the whole
problem disappear.

Facts to exploit: the read protocol needs SIO0 bidirectional (datasheet 1617-1630); our
driver sets `0xC4=0x80` **before** any read (`co5300.c:382`), and C4h is named
`Set_DSPI Mode` with bit 7 `SPI_WRAM_CMD1` (command list line 6354). It is plausible that
this bit changes the SPI state machine and disables readback [inferred].

Steps:

1. After reset and `0x11`, **before** sending `0xC4=0x80`, read `0x04` (RDDID, 3 bytes) at
   1 MHz and at 10 MHz, then `0xDA/0xDB/0xDC` (ID1/2/3). Send `0xC4=0x00` explicitly first
   and retry.
2. Keep CS low across command+address+data; ensure SIO0 is input with pull-up during the
   data phase. If using esp-idf, try a **plain 1-bit SPI bus** (only SIO0 as MOSI/MISO)
   instead of the QSPI bus + `SPI_DEVICE_3WIRE`, and try bit-banging with GPIO:
   `CS=0; send 0x03; send addr 0x00,0x04,0x00; release SIO0; read 3 bytes`.
3. If an ID appears (the DDB defaults are SID 0x3310, MID 0x0000, per command list
   lines 6340-6350), immediately read `0x45` twice 5 ms apart; the values must change and
   be < 1280. Then read it continuously for a second to measure the wrap period (the true
   line count) and the phase.
4. If reads work only before `0xC4=0x80`, test whether `0x32` pixel writes still work after
   clearing C4; if not, toggle C4 around each read (command-only, ~1 µs) and measure the
   cost.

Confirmation: a changing 0x45 value. If it works, replace the timer pacing with
"wait until GSL is in [start, start+window), then send the frame in stripes behind the
scan" — the same algorithm as `frame.c:160-190` but with real data.

If E1 fails: the module's SDO is not connected/tied. Then readback is impossible without
hardware; move to E2/E4.

### E2: measure TE once with a probe on TP3 (no soldering)

TP3 is a test pad; a fine pogo pin/needle probe + scope/logic analyser can capture it
without soldering. Enable TE with `0x35 0x00` (already in our init, `co5300.c:384`) and
measure:

* period (expect 16.33-17.0 ms given ±2 %);
* blanking (TE high time; HaloWatch measured 616 µs on the 1.75, `halo_display.cpp:250`);
* the delay from `DISPON` to the first TE fall (phase at boot);
* whether the period changes with temperature/voltage.

This is diagnostic only, but it removes the 510-line guess and tells us the true beat rate.
If a permanent wire is later allowed, the same pad is the fix (`docs/hw/TE_MOD.md`).

### E3: phase sweep (firmware-only) — decisive for H1

Add `frame_set_phase_us(int us)` and a console command `phase <us>` that shifts the stripe
schedule start (`ts = t0 + phase`) without changing anything else. Sweep 0..16600 µs in
500 µs steps while a full-screen animation runs.

* If **some phase is clean for several seconds and then develops seams**, H1 is confirmed:
  the initial phase can be aligned, but the panel/host clock beat walks it away. Expected
  clean duration at 2 % mismatch: ~0.8 s; at 0.1 %: ~16 s.
* If **no phase is ever clean**, the write is crossing the scan within a stripe/frame
  regardless of start (H2/H4): the schedule/render is too slow or the line model is wrong.
* If a phase is clean **forever**, the panel and host clocks happen to be close enough on
  this unit; then a one-time factory calibration is viable (but not robust over
  temperature).

This experiment needs a small firmware patch; it does not violate the "research only"
constraint if done on a scratch branch by the main agent.

### E4: remove schedule lateness (firmware-only)

1. Move `ts` to **after** `scene_prepare()` (or set `ts = esp_timer_get_time()` at the
   first stripe) so preparation is not charged to the first slot.
2. Add a "lead" of one stripe: render stripe k+1 while stripe k is on the bus (already
   partly done), and submit each stripe at `tk` only if it is ready; otherwise skip the
   frame rather than send a late stripe.
3. Reduce stripe width to 16 (slot 0.52 ms, write 0.38 ms) and/or render only the damaged
   rows per stripe (currently full height `dmg.y1-dmg.y0`, `frame.c:353-356`).
4. Instrument each submit with its `esp_timer` timestamp and the DMA completion time; log
   the distribution of (actual start − tk).

Success: `stripe_late` near 0 and no late submits. If seams persist with zero late
stripes, the remaining cause is phase (H1) or the line model (H4).

### E5: XIP from PSRAM / stall isolation (config-only, addresses H3)

1. Baseline: run the same swipe, record `stripe_late`, `max_frame_ms`, `acquire_ms`,
   `render_ms` and film the screen.
2. Enable `CONFIG_SPIRAM_XIP_FROM_PSRAM=y` (menuconfig: Component config -> ESP PSRAM ->
   SPI RAM config -> Enable executable in place (XiP) from PSRAM). Rebuild, rerun. Compare
   the same numbers and the seam frequency.
3. Cheaper isolation: temporarily skip `settings_flush()` during the swipe, disable Wi-Fi/BT,
   and run a non-WASM app. If seams drop, flash/NVS/FAT stalls are involved.
4. Alternative to full XIP: mark the render hot path `IRAM_ATTR` and copy the font/icon
   tables used per frame into internal RAM; this targets the same stalls with less PSRAM.

Expected: XIP reduces jitter and `stripe_late` but does not eliminate phase seams. If it
does eliminate them, H2/H3 were dominant and the phase error was small enough that the
schedule margin covered it.

### E6: MADCTL / scan-axis test (firmware-only, addresses H4)

The datasheet's MADCTL table is incomplete; the BSP's rotation table proves MV/MH work.
Test 0x36 = 0x00, 0x60, 0xC0, 0xA0 (with a test image that makes orientation obvious):

1. For each value, display a full-screen vertical gradient and a moving vertical bar; note
   whether the tear is horizontal or vertical and which edge it starts from.
2. Write a single 16-row full-width band and a single 32-column full-height stripe while a
   counter animation runs; the shape of the tear identifies which memory axis is the scan
   axis.
3. Try the **untouched orientation** (0x00, like HaloWatch) with a transposed test pattern:
   if the panel then scans memory rows, a horizontal-band writer can use HaloWatch's exact
   model and a 480-line assumption.

Confirmation: if 0x00 makes the scan memory-y and 0xA0 makes it memory-x, the MV theory is
proven and the stripe geometry is justified; if both behave the same, our "column scan"
conclusion is an artifact and the band writer should be reconsidered.

### E7: 40 MHz with horizontal bands (firmware-only, addresses H5)

At 40 MHz (20 MB/s) no full-height stripe can keep up with the scan at any width: a
480-row column costs 48 µs of wire time vs 32.7 µs of scan time. So test 40 MHz with the
row path instead: `PACE_RATE_DOWN`, 16-row full-width bands (15,360 B = 0.77 ms vs 0.52 ms
of scan), and compare seam frequency with the 80 MHz stripe mode. If 40 MHz is cleaner, the
80 MHz overclock/margins matter; if it is worse because writes are slower, the write-speed
margin matters (H2). This also gives a data point for the datasheet's 50 MHz limit.

### E8: full-frame-after-TE proof of concept (only if E2/E3 gives a phase)

At 80 MHz a full 480x480x2 = 460,800 B frame takes 11.5 ms [computed], less than the
~15.7 ms active scan. If a TE edge (or a calibrated phase) is available, start **one**
RAMWR for the whole frame right after the scan start and write ahead of the scan — no
stripes, no per-stripe deadlines, and a worst-case 4 ms margin. This is HaloWatch's "ahead"
mode and the cleanest possible implementation. Test it with a temporary probe on TP3
before committing to any hardware mod: if it removes all seams, TE is the only real fix.

### E9: reduce the problem instead of solving it (product-level)

If neither reads nor TE can be had:

* Update only dirty rectangles, not full-screen stripes; a small rect has a small chance of
  being crossed by the scan per update (~write time / 16.7 ms). At 1 KB writes that is
  ~0.025 ms/16.7 ms ≈ 0.15 % per rect; with 100 rects/frame ≈ 14 % of frames have one
  crossed rect, and only that rect tears (much less visible than a full-height stripe).
* Slow down large motion (scroll by fewer pixels per frame) so a torn boundary is less
  noticeable.
* Avoid full-screen animations during background flash traffic (NVS/FAT/WASM).

---

## 9. Can the host learn or influence the scan phase? (datasheet inventory)

| Mechanism | Command / pin | What it gives | Usable now? |
|---|---|---|---|
| Get scan line | `0x45` GSL, read 2 bytes (lines 9181-9186) | exact line 0..Vdisplay+Vporch | **no** — read path dead (E1) |
| TE mode 1/2 | `0x35` M=0/1, output pin (lines 1726-1778) | V-blank / V+H blank pulses | **no** — TE on TP3 only |
| TE at line N | `0x44` STESL (lines 9102-9117) | one pulse at a chosen line | **no** — same pin |
| TE period/blank measurement | edges of TE | true frame period, porch | **no** — needs pin (E2) |
| MADCTL MY/MX/MV | `0x36` (lines 8639-8690 + BSP table) | address/scan axis orientation | **yes** — geometry only, not phase |
| Frame rate / porch / oscillator | none in command list | — | **no** — fixed 60 Hz ±2 % |
| Phase reset | none documented; DISPOFF blanks (7813), DISPON recovers (7889) | — | **no** |
| Partial mode | `0x12`/PTLAR (7380-7395) | restrict scanned area; rest blank | no (visible) |
| Idle mode | `0x39` | fewer colors, same scan | no |
| GRAM readback | `0x2E`/`0x3E` (lines 8226, 9038) | read what is stored, not scan | no (read path) |
| SDO pin | chip pin (651-657) | alternate read lane | not on J4 |
| `C4h` bit 7 | SPI mode (6354) | possibly gates readback | **test E1** |

No command changes the internal oscillator, the frame rate, the porch, or the gate scan
direction. `STESL` only moves the TE pulse; it does not reset the frame counter. `DISPOFF`
inserts a blank page (visible), so it cannot be used as a per-frame phase reset.

---

## 10. Recommendation / decision tree

1. **Try E1 first** (read path before `C4=0x80`, 1-bit bus, bit-bang). It costs a day and, if
   it works, gives a perfect fix with zero hardware. The fact that a Rust driver for this
   exact board documents "ID readback" but marks it unverified
   (`tssujt/esp-hal-co5300/README.md`) means nobody has proven it either way.
2. **If E1 fails, do E2** (probe TP3 with a pogo/needle, no solder) to measure the real
   period/blanking and confirm the model. This is also the only way to validate any
   open-loop calibration.
3. **In parallel, do E4** (remove schedule lateness). Even if phase is the root cause, a
   schedule that misses 58-98 % of its deadlines guarantees seams; fixing it is necessary
   for any later phase fix and may reduce the seam rate substantially.
4. **Test E5** (XIP/IRAM) because the logs show multi-millisecond acquire stalls and the
   board runs ~1 MB of code/rodata from flash with small caches. Expect a reduction in
   jitter, not a cure.
5. **Only then consider open-loop phase calibration** (E3). If a phase is clean for seconds
   but drifts, no open-loop scheme is robust; the honest options are a TE wire, a probe-based
   factory calibration with periodic re-calibration, or accepting rare seams.
6. **If a TE wire ever becomes acceptable**, skip the stripes: send the whole 460,800 B
   frame in one RAMWR after the TE fall (11.5 ms at 80 MHz) and write ahead of the scan
   (E8). That is what HaloWatch does and it is the only design that removes the problem
   rather than hiding it.

---

## 11. Source index

### Our repository

* `firmware/components/co5300/co5300.c:47-54` — QSPI opcodes and commands; `:376-391` —
  init sequence; `:441-448` — bus/read clocks and band size; `:481-497` — SPI device
  config; `:502` — internal DMA band buffers; `:529-543` — read-path probe / `can_read`;
  `:321-339` — `read_cmd`.
* `firmware/components/os/frame.c:39-68` — scan window, 510-line model; `:82-121` — stripe
  width; `:160-190` — GSL-based pacing; `:300-420` — frame loop, stripe scheduling and
  `stripe_late`; `:423`, `:452` — `settings_flush()` in the frame gap.
* `firmware/sdkconfig.defaults:4-22` — flash QIO 80 MHz, octal PSRAM 80 MHz, 240 MHz CPU;
  `firmware/sdkconfig:862` — XIP from PSRAM off; `:913-932` — 16 KB I-cache / 32 KB D-cache;
  `:561` — flash mode string "dio".
* `firmware/build/amoled216.map:25115` — `.flash.text` 0x74f88; `:42958` — `.flash.rodata`
  0x6e57c.
* `hw/stripes_swipe.log:1`, `hw/pairs_shade.log:1`, `hw/cols_swipe.log:1` — STATS.
* `docs/BRINGUP.md:109-120` — read failure, column-scan observation, stripe result.
* `docs/hw/TE_MOD.md:9-12` — TE only on TP3; `docs/hw/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf`
  — J4 net list (LCD_TE, QSPI_SIO0..3, no SDO).

### Datasheet (`docs/hw/co5300-datasheet.txt`)

* 224, 228-235, 281 — resolutions, 1,843,200-bit GRAM, compression.
* 651-657 — SDO pin and SDI/SDO tie.
* 1002-1013 — QSPI instruction codes; 1026-1032 — command write; 1097-1110, 1220 — pixel
  write addresses.
* 1617-1630 — read cycle on SIO0.
* 1726-1778, 1807-1822 — TE modes and output position.
* 5268-5281 — 22 MHz oscillator ±2 %.
* 5377-5409 — QSPI AC timing, 50 MHz max, 10 MHz read, SDO 45 ns.
* 5425-5439 — vertical timing, 60 Hz, porches TBD.
* 6063-6360 — complete command list (C2h/C4h; no frame-rate control).
* 7380-7395 — partial mode; 7813-7817 — DISPOFF blank page; 7889-7893 — DISPON.
* 8639-8690 — MADCTL documented bits.
* 9102-9117 — STESL; 9181-9186 — GSL.

### HaloWatch

* `README.md:60-76, 96-100` — board, TE signal, no-tearing explanation.
* `libraries/Halo/src/halo_internal.h:12-14` — pins, TE=13.
* `libraries/Halo/src/halo_display.cpp:1-20` — protocol; `:249-275` — TE ISR (rise=blank,
  fall=scan); `:357-401` — init; `:404-445` — buffers, shapes, `0x35`, TE GPIO.
* `libraries/Halo/src/halo_frame.cpp:1-30` — ahead/chase model; `:270-285` — `fits_ahead`;
  `:333-377` — TE timing and chase wait.
* `libraries/Halo/src/Halo.h:28-39` — 466x466, 16-row bands, 80 MHz, 3 buffers.

### Waveshare

* `ESP32-S3-Touch-AMOLED-2.16/examples/arduino/01_HelloWorld/01_HelloWorld.ino:20-28` —
  QSPI bus, `0x36=0xA0`.
* `.../libraries/GFX_Library_for_Arduino/src/display/Arduino_CO5300.h:105-149` — MADCTL
  constants and init table.
* `.../src/display/Arduino_CO5300.cpp:12-61` — init/rotation.
* `.../examples/arduino/04_LVGL_QMI8658_ui/04_LVGL_QMI8658_ui.ino:12, 53-66, 80-100` —
  single 46 KB draw buffer, blocking flush.
* `Waveshare-ESP32-components/bsp/esp32_s3_touch_amoled_2_16/esp32_s3_touch_amoled_2_16.c:55-71`
  — init; `:431-455` — QSPI setup; `:499-525` — LVGL profile; `:565` — tear avoid NONE;
  `:610-624` — rotation MADCTL table.
* `esp-iot-solution/components/display/lcd/esp_lcd_co5300/include/esp_lcd_co5300.h:105-145`
  — bus/IO macros, 40 MHz.

### Espressif / community CO5300

* `kodediy/esp_lcd_co5300/esp_lcd_co5300.c:23-25` — opcodes; `:198-211` — init;
  `:287-330` — `draw_bitmap`; `:342-350` — `swap_xy` unsupported.
* `esp-iot-solution/components/display/lcd/esp_lcd_co5300/esp_lcd_co5300_spi.c:212-225` —
  official init; `:287-314` — draw; `README.md:96-105` — STESL/TE example.
* `esp-iot-solution/components/display/tools/esp_lvgl_adapter/include/esp_lv_adapter_display.h:60-120`
  — tear-avoid modes, TE sync requires a GPIO.
* `tssujt/esp-hal-co5300/README.md` — 2.16 target, 40 MHz, SIO0 readback unverified.

### External discussion

* <https://github.com/espressif/arduino-esp32/discussions/12339> — RGB panel tearing when
  NVS/flash writes lock the bus; `CONFIG_SPIRAM_XIP_FROM_PSRAM` fix reported by `Wchun77`;
  maintainer note about IRAM/ISR placement.
* <https://github.com/facebookincubator/muse-gadget-sdk/pull/241> — TE-synchronised CO5300
  bands, scan 16.2/16.8 ms, tear-crossing predicate, band hold.

---

## 12. Open questions that only the board can answer

1. Does `0x45` work before `C4=0x80`, or on a plain 1-bit bus? (E1)
2. What is the real TE period and blanking on the 2.16 panel? (E2)
3. Is the scan 480 or 510 lines, and which direction in memory? (E2/E6)
4. Does `0x36=0x00` (MV off) move the scan to memory y and change tear orientation? (E6)
5. How much of `stripe_late` is flash/cache vs rendering work vs buffer starvation? (E4/E5)
6. Is the colleague's build using TE or only dirty rectangles? (ask)
7. Does the 80 MHz bus cause any pixel corruption on this unit at temperature? (E7)

---
name: memory-budget
description: Keep the ESP32-S3 firmware inside its internal RAM budget — decide internal vs PSRAM for buffers, stacks and radio/TLS/WASM features, measure free/min/largest heap, find big statics and per-task usage. Use when adding a buffer, task, radio or WASM feature, or when internal memory runs low.
---

# Internal RAM budget

ESP32-S3: ~345 KB internal SRAM heap total, 8 MB PSRAM. Measured on the board: Wi-Fi + BLE on
→ ~79 KB free (min ~43 KB); BLE off → ~115 KB. Internal RAM is a system resource: display DMA,
ISR data, task stacks, Wi-Fi/BLE controllers, TLS and WAMR all compete. New large data goes to
PSRAM.

Costs (internal): BLE controller + host ~36 KB (`bt.c` refuses to start below 48 KB free — the
controller asserts and reboots instead of failing), Wi-Fi driver ~43 KB, display bands 67.5 KB.

## Where things go

| Use | Where |
|---|---|
| Scene nodes, app state, snapshots, WASM modules/linear memory, wallpaper | PSRAM (`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`) |
| Display band buffers (DMA), ISR data, anything used with flash cache disabled | internal |
| Task stacks (FreeRTOS default internal; Wi-Fi/BLE and any task that writes NVS/flash) | internal |
| Wi-Fi/LWIP buffers | PSRAM when `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` |
| Plain `malloc` under 4 KB | internal (`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`) — ask for `MALLOC_CAP_SPIRAM` explicitly |

Known internal users: 3 display band buffers 24 rows × 480 × 2 = 22.5 KB each (`main.c`
`lcd.band_rows = 24`; snapshots borrow one between frames via `co5300_band_acquire/release`),
task stacks (`ui`/`ui2` 8 KB, `wifi` 4 KB, `bt` 3 KB), Wi-Fi/BLE controller + event loop, IRAM
code. PSRAM is slower and cannot feed DMA or run with the cache off.

Static arrays only touched by tasks (lists, rings, scratch) take `EXT_RAM_BSS_ATTR` (PSRAM bss,
`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`): `s_charts`, BT/Wi-Fi scan tables, saved
networks. Tasks that never write flash/NVS get PSRAM stacks with
`xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM)` (`console`, `power`). Keep internal: hot
render data (`s_tint`), anything an IRAM ISR reads.

## Measure

```bash
tools/console.py mem            # internal / dma / psram: free, largest, min, total
```

- `largest` matters as much as `free`: fragmentation decides whether the next allocation fits.
- «Настройки → Система» (swipe 240 400→240 200, tap 240 334) charts used RAM/PSRAM against total,
  one point per second; useful before/after a feature on the board.
- Static footprint:

```bash
source ~/esp/esp-idf/export.sh
python -m esp_idf_size --archives firmware/build/amoled216.map   # per-archive DRAM/IRAM/flash
xtensa-esp32s3-elf-nm -S --size-sort firmware/build/amoled216.elf | tail -40
```

(`esp_idf_size` is not a literal command here; `python -m esp_idf_size` is the installed form.
`idf.py -C firmware size` also works but may trigger a rebuild first.)

- Per-task heap (diagnostic build): append `CONFIG_HEAP_TASK_TRACKING=y` to `firmware/sdkconfig`,
  build, flash; `mem` then also prints `task <name> internal N psram M` per task (allocations
  made by a task, incl. stacks of tasks it created). Tracking itself costs ~10 KB — `rm
  firmware/sdkconfig` and rebuild afterwards.

## Knobs already in effect

| Option | Why |
|---|---|
| `SPIRAM_TRY_ALLOCATE_WIFI_LWIP`, `ESP_WIFI_DYNAMIC_TX_BUFFER` | Wi-Fi/LWIP buffers in PSRAM |
| `ESP_WIFI_IRAM_OPT=n`, `ESP_WIFI_RX_IRAM_OPT=n` | Wi-Fi code in flash, not IRAM |
| `SPIRAM_MALLOC_ALWAYSINTERNAL=4096` | small mallocs stay internal; PSRAM for big ones |
| `BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`, `BT_CTRL_BLE_MAX_ACT=3` | NimBLE memory in PSRAM, few links |
| 24-row bands | 3 × 22.5 KB internal DMA instead of 3 × 30 KB |
| `ESP_WIFI_STATIC_RX_BUFFER_NUM=4` | static RX buffers are internal (DMA), 1.6 KB each |
| `RINGBUF_PLACE_FUNCTIONS_INTO_FLASH`, `ESP_PHY_IRAM_OPT=n` | less IRAM code (IRAM eats the same SRAM) |
| `SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` | `EXT_RAM_BSS_ATTR` arrays in PSRAM |

Not done on purpose: `HEAP_PLACE_FUNCTION_INTO_FLASH` (Wi-Fi/BT IRAM handlers may allocate with
the cache off — rare crashes during flash writes); 2 band buffers (−22.5 KB, but less slack
between render and DMA — measure frame times on the board first).
| 16 KB instruction / 32 KB data cache | already minimal (cache memory is internal) |

Do not raise these without measuring: `mem` before/after on the board with the radios on, plus
the System charts over a minute. Keep internal `min` comfortably above zero; a failed band or
Wi-Fi allocation at runtime is a hang, not a warning.

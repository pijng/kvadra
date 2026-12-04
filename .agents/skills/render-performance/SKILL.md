---
name: render-performance
description: Keep AMOLED-2.16 frames inside the 16.6 ms budget — the cost model of the scene renderer, rules for effects (transparency, blur, scaling, animation), and how to profile slow or torn frames. Use when adding visual effects, animations, or when STATS shows missed/late frames or tears.
---

# Render performance

Target: 60 fps, every frame < 16.6 ms, zero tears. The panel bus alone takes ~11.5 ms for a full
480×480 frame, so a full-screen frame leaves **~5 ms of render time on two cores**. Damage
tracking (only changed rows are sent) is what makes most frames cheap — protect it.

## How a frame works (`components/os/frame.c`, `scene.c`)

1. `wait_scan_window()` — start when the panel scan is in rows 300..399, once per pass.
2. `shell_frame(dt)` — input, events, app callbacks, springs.
3. `scene_prepare()` — dirty nodes → damaged rows (old + new bounds). Damage is a single row
   range [y0, y1): anything moving at the top and bottom redraws everything between.
4. Bands of 32 rows: core 1 renders the left half, core 0 the right; GDMA sends while the next
   band renders. Re-checks the scan window before sending (slow callbacks → skipped pass, not tear).
5. `settings_flush()` after the frame: flash writes stall both cores' caches — never write
   flash inside a frame.

## On the real board (no scan position)

The panel cannot be read and TE is not wired (`docs/BRINGUP.md`, `docs/hw/TE_MOD.md`). The board
is mounted on its right side: with MADCTL 0x00 the picture is upright and the scan runs top to
bottom, so the frame goes out as horizontal bands (32 rows, core 1 the left half, core 0 the
right) written top-down at the scan speed (PACE_RATE_DOWN; `s_row_ns`, ~510 lines per pass
assumed). Band pacing only applies while there is no scan position; once reads work, frames start
in the scan window instead. The emulator runs both cores serially in virtual time: do not judge
two-core schemes there, measure on the board (`STATS` over USB, `tools/console.py`).

## Cost model (measured in the emulator, kcycles per full-screen layer)

| Operation                                   | Cost              | Notes                                           |
| ------------------------------------------- | ----------------- | ----------------------------------------------- |
| Opaque fill (`fill_span`, 2 px per store)   | cheap             |                                                 |
| Pixel-doubled image copy (wallpaper, glass) | cheap             | one PSRAM read per 2 px                         |
| Scaled image (nearest, `step` 16.16)        | moderate          | used for app transition pictures                |
| Per-pixel blend (`blend()`) over the screen | **too expensive** | full-screen translucent layer = 25–45 ms frames |
| Anti-aliased text / icons (4-bit masks)     | per glyph pixel   | fine at UI sizes                                |

## Rules

- **No full-screen per-pixel blending per frame.** Alternatives already in the renderer:
  - a translucent rect over the whole band (scrim) is applied as a tint to the colours of the
    nodes under it (`find_layers` → `ctx->tint`), not per pixel: per-channel tables with 8-bit
    alpha and 4x4 ordered dither baked in (`tint_get`, 16 phases, cached per core per frame);
    solid colours use the rounding phase, pictures the dither phase of their (source) pixel.
    Generic `blend()` has only 32 alpha levels — fine for small things, steps and bands when
    animated over large areas;
  - pixel-doubled images: the second screen row of a source row is a `memcpy` of the first
    (tint and dither are per source pixel), halving the work under a scrim;
  - an opaque node covering the band skips everything under it (`skip_until`);
  - blur/crossfade of static pictures: **precompute** steps (`wallpaper_level(k)`, 17 levels from
    sharp to glass) and copy the needed one;
  - group opacity (`os_node_set_opacity` on a group → `ctx->fade`) blends per pixel: OK for small
    content (icons, text), fade it out early (e.g. gone by 60% of the animation).
- Static pictures: half resolution in PSRAM, drawn doubled (`scene_image` with 2× size = fast path).
- Snapshots (`frame_snapshot`) render the whole screen synchronously: one missed frame. Take
  them at transition starts only.
- Animations: springs (`spring_step`, ω=18 UI; transitions ω=26). Cut the slow tail of scaled
  pictures (snap at 97%) — at 1 px/frame size changes, nearest sampling shimmers.
- Fully transparent nodes are skipped; a zero-alpha rect can still be a tap target.
- `os_node_set_*` mark dirty only on real change — keep it that way (idle frames draw nothing).

## Profiling a slow frame

1. Find it: `grep STATS console.log` and look at `max_frame_ms`, `render_ms`, `missed`, `late`
   per second, together with the shell fields (`app`, `switcher`, `shade`) to know which UI state.
2. Temporary instrumentation (remove before finishing): cycle counters around draw calls in
   `render()` keyed by node kind (`esp_cpu_get_cycle_count()`), per-core totals in
   `scene_render()`, printed next to STATS. Compare kcycles/s against ~240 000 per core.
3. Disassemble a hot loop when per-pixel cost looks too high:
   `~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-objdump -d build/esp-idf/os/CMakeFiles/__idf_os.dir/scene.c.obj`
   (static functions are inlined into `render`; look for `loop` blocks).
4. Tears (`torn` > 0) with `missed=0`: something wrote outside the scan-safe window — check for
   flash writes, long callbacks, or frames > ~22 ms.
5. Verify with `emulator-verify` (smoke + frames), report worst frame and torn count.

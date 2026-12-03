---
name: animation-debug
description: Find and fix motion glitches in the AMOLED-2.16 UI — jitter, hooks/detours, bounces, jumps, things lingering or popping — by measuring per-frame positions in the emulator instead of eyeballing. Use whenever the user reports an animation or gesture that "twitches", "jumps", "makes a hook", "lingers", or after changing any spring, transition or gesture code.
---

# Animation debugging

Motion bugs are seen by the user, not by the smoke test. Never fix them by eye: **measure the
motion, find the cause, fix, measure again, and re-check the neighbouring animations** (fixes
here regress each other).

## 1. Reproduce and measure

Frames (guest time, deterministic):
```bash
emulator/.venv/bin/python tools/emu_capture.py "tap 140 120" shot:app \
  "touch down 240 476" wait:60 "touch move 240 330" wait:60 "touch move 240 260" wait:250 "touch up" \
  frames:land:16:40 shot:end
```
- Hold a finger with `touch down/move/up` + `wait:` — a plain `swipe` cannot stop mid-way.
- Put `shot:` between independent gestures: a gesture started during a transition changes the
  scenario (a touch finishes running transitions).

Turn frames into numbers (one line of PIL per question), e.g. the left/right edge of a dark card
on a row, the mean per-frame difference (shimmer), the y of a known row (scroll):
```python
row = [im.getpixel((x, 300)) for x in range(480)]; dark = [x for x in range(480) if row[x] < 12]
```
A correct motion is **monotonic and ends without reversal**. Print the series; a reversal or a
tail of ±1 changes is the bug.

Internal values: a temporary `printf("SCR %.1f %d\n", ...)` in the step function (offset, mode,
velocity) and `grep` the console log. Remove it before finishing (`grep -n printf` the file).

## 2. Known causes (check these first)

| Symptom | Cause | Fix used |
|---|---|---|
| Hook / detour on landing | Target moves while flying (card still sliding in) | Pin the target, or aim at where it is drawn *now* each frame (`card_rect`) |
| Small jump at the very end | Two animations with different springs end at different times; a mode flag flips when the faster one ends | Tie flags to **state** (opening vs closing), not to "animation finished" |
| Shimmer in the slow tail of a scale | Nearest sampling, size changes ±1 px per frame | Stiffer spring (ω 26) and snap at 97% |
| Bounce at a scroll end on a slow scroll | Coasting hits the end and a spring takes over with the remaining speed | Brake to land exactly at the end below a speed threshold |
| Shakes back and forth, worse and worse (only when frames are slow: real-time emulator, heavy screen) | Explicit Euler is unstable for ω·dt > 1; a stiff spring with a long frame overshoots more each step, which makes the next frame even longer | `spring_step_omega` substeps ≤ 4 ms — never integrate a spring in one big step yourself |
| Something lingers then pops | Element excluded from the shared exit motion, or a fade that never reaches 0 | Same exit for all; end the animation once invisible |
| State lost after leaving an app | Logic keeps running for hidden nodes (geometry of hidden nodes = empty) | Skip widgets whose node is not shown |
| Piece of content left visible at an edge | Slide distance smaller than the distance to the edge | Compute the distance from the real position (incl. scroll) |

## 3. Rules for new motion

- One source of truth per moving thing; derive drawn position and transition targets from the
  same function.
- Interruptible: a new touch ends or takes over the animation (`tr_finish` in `stroke_start`).
- Spring constants: UI 18, transitions 26, scroll bounce 16 (`spring_step_omega`).
- After a fix, re-run the captures of **every** related flow (open, close to icon, close to
  switcher, switcher in/out, card dismiss) and compare the series; then the smoke test.
- Record the rule in `docs/GUIDELINES.md` → «Движение» if it is a user-visible behaviour.

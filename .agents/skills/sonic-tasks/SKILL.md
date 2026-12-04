---
name: sonic-tasks
description: Write or execute a sonic (DeepSeek) work package for the Kvadra UI — the task template the parent fills (target files, contract, acceptance, report), and the rules/pitfalls the sonic worker follows. Use when delegating layout/fix/research to sonic, or when working as sonic on such a task.
---

# sonic tasks

`sonic` is a fast DeepSeek worker: it implements layout/fixes/research from a written spec, never
builds/flashes/runs the emulator, and stays inside the named files. The parent designs, owns
shared files, builds and verifies. If the provider fails with `unknown certificate verification
error`, retry — it is transient.

## Project rule (user's choice)

All code writing and research go to sonic. The main agent keeps the serious part: planning and
contracts, review, builds, flashing, verification on the emulator and the board, re-checks.
Small integration glue (CMake, os.h contract lines, one-line hooks) may stay with the parent.

## Parent: write the task

Use `task` with `agent: "sonic"`. One task = one screen/component/fix; files must be disjoint
from sibling tasks. Put the whole contract in `context` (sonic has no conversation) and point at
the relevant skill (it may not load project skills):

```
# Target
firmware/components/apps/settings.c — new «Сеть» rows. NOT os.h, CMakeLists, sdkconfig.

# Contract
os_text_input(title, initial, secret, done_label, cb, ctx) -> ...
kit_group/kit_value_row/kit_footer semantics ...
Layer/screen coordinates: ...

# Change
1. Add screen X pushed from row at ...
2. Call os_text_input(..., "Подключиться", done, NULL) ...
3. On event OS_EVT_..., update value nodes via ...

# Acceptance
Visible rows/text/coordinates; no other file touched; compiles with -Wall -Wextra -Werror.

# Report
Files changed, coordinates (centre + box) of every tap target, deviations, syntax check result.
```

- Give exact signatures and constants, not "use the API". Name the style reference file.
- Ask for coordinates for the smoke test; review the design yourself. Parallelise only with
  disjoint files; the parent owns `os.h`, `os_internal.h`, CMakeLists, `sdkconfig`, assets and
  builds. sonic messages the parent instead of editing shared files.
- Do not ask sonic to build or test. Run the build, smoke test and screenshots after it returns.
- Relevant skills to cite: `kit-layout` (layout/fixes), `wasm-app-dev` (WASM), `assets`
  (icons/fonts), `radio-services` (Wi-Fi/BT), `memory-budget` (buffers/stacks).

## sonic: working rules

- Read the named target files, `docs/GUIDELINES.md` and the cited skill before editing.
- Touch only the files in Target. If the spec is ambiguous, choose the smallest change consistent
  with the kit and list it under deviations — do not invent a second convention.
- No builds, tests, emulator, flash or formatters. A syntax check is allowed (below).
- Report files changed, exact tap coordinates (centre x,y and box), deviations, and whether the
  syntax check ran.

## Compile pitfalls (all seen in real sonic output)

- Do not name types with libc/sys names (`key_t` collides) — prefix, e.g. `kb_key_t`.
- `-Werror=format-truncation` with Cyrillic: UTF-8 Russian is 2 bytes per letter. Size buffers
  for the worst case (a phrase + a 32-byte SSID needs 96+ bytes) or `memcpy` instead of
  `snprintf("%s")` on unbounded input.
- Code must pass `-Wall -Wextra -Werror`, C11, 4-space indent, braces on the same line.
- Syntax check with the exact flags of the file:

```bash
source ~/esp/esp-idf/export.sh
python3 - <<'EOF'
import json, shlex, subprocess
cmd = next(e['command'] for e in json.load(open('firmware/build/compile_commands.json'))
           if e['file'].endswith('settings.c'))
subprocess.run(shlex.split(cmd) + ['-fsyntax-only'])
EOF
```

Rough `clang -fsyntax-only -std=c11 -Wall -Wextra -Werror -I...` is acceptable when the build
directory is stale, but say so. Never claim a clean build you did not see.

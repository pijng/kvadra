---
name: wasm-app-dev
description: Write or change an installable Kvadra app that runs as WebAssembly (apps/<id>/ with app.json and C sources), or extend the API available to such apps (natives in firmware/components/wasm/wasm_apps.c). Use for any task about WASM apps, the SDK, app packages or the app host.
---

# WASM apps

Full description: `docs/WASM.md`. UI rules: `docs/GUIDELINES.md`; layout facts: skill `kit-layout`.

## An app

```
apps/<id>/app.json   {"name": "Приложение", "color": [255, 149, 0], "icon": "hash"}
apps/<id>/*.c        same C API as built-in apps: os.h, os_assets.h, ui_kit.h
```

- Defines `const os_app_t kvadra_app = { .id, .name, .color, .icon, .create, .destroy, .event,
  .back_gesture }` (not `app_xxx`). The launcher uses app.json for name/colour/icon.
- `id` = folder name, ≤ 31 chars, unique. `icon` = lower-case `OS_ICON_*` name without the prefix
  (list in `firmware/components/os/include/os_assets.h`). A new icon is added in
  `tools/gen_assets.py` (skill `assets`) — tell the parent rather than doing it silently.
- Navigation apps: `static kit_nav_t nav;` + `back_gesture` returning
  `kit_nav_gesture(&nav, phase, dx)`.
- Persisted values: `os_setting_get/set` (keys ≤ 15 chars; the namespace is shared with the
  system — prefix with the app id).
- libc is available (wasi-libc: `snprintf`, `memcpy`, `malloc` inside the app's memory).
- A WASM app is `apps/<id>/app.json` + sources; the repo currently ships none — the SDK (`sdk/`)
  and `docs/WASM.md` are the reference.

## What the app may call

Only the functions registered in `s_natives` (`firmware/components/wasm/wasm_apps.c`). The full
node/widget API is there, plus:

| Available extra | Notes |
| --- | --- |
| `os_log(text)` | line in the system log |
| `os_node_chart(...)`, `os_chart_push(...)` | native chart, ring kept by the system |
| `os_text_input(title, initial, secret, done_label, cb, ctx)` | system sheet + keyboard; `text` valid only during `cb` |

Not available: `os_app_list`, `os_app_foreground`, `os_app_set_icon_node`, `os_get_status`,
`os_publish`, `os_start`. **Wi-Fi and Bluetooth are not exposed to apps yet**; do not design an
app around them. Any other import fails the build (`tools/build_wasm_apps.py` checks the import
section).

## Extending the API (host side)

- One native per os.h function, `NAT("name", fn, "signature")`: `i` i32, `$` string (validated
  by WAMR), pointers to app memory passed as `i` and checked with
  `wasm_runtime_validate_app_addr` before `wasm_runtime_addr_app_to_native`.
- Nodes are handles: `handle_new` for every node returned to the app, `node_of` to resolve (NULL
  → ignore the call). Never return or accept raw pointers.
- Callbacks: `cb_new(kind, fn, ctx)` + a trampoline that calls `wasm_runtime_call_indirect`;
  bind node callbacks to the handle (`h[].cb`) so they are freed with the node.
- Validate enums/ranges (`OS_FONT_COUNT`, `OS_ICON_COUNT`, opacity 0..255).
- Update `docs/WASM.md` (API list) in the same change.

## Build and check

`python3 tools/build_wasm_apps.py` (zig, wasm32-wasi reactor) → `firmware/build/storage/apps/`;
`tools/build_firmware.sh` puts them into the /storage image. Run builds only if the task allows;
otherwise a syntax check is fine:
`clang -fsyntax-only -std=c11 -Wall -Wextra -Werror -I sdk/include -I firmware/components/os/include -I firmware/components/apps apps/<id>/*.c`.

Report: files, the app's tap coordinates (see `kit-layout`), natives added, deviations.

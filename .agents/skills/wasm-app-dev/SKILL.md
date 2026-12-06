---
name: wasm-app-dev
description: Write or change an installable Kvadra app that runs as WebAssembly (apps/<id>/ with app.json and C sources), give it network access (kvadra_net_* plus the "net" permission), or extend the API available to such apps (natives in firmware/components/wasm/wasm_apps.c). Use for any task about WASM apps, the SDK, app packages or the app host.
---

# WASM apps

Full description: `docs/WASM.md`. UI rules: `docs/GUIDELINES.md`; layout facts: skill `kit-layout`.

## An app

```
apps/<id>/app.json   {"name": "Приложение", "color": [255, 149, 0], "icon": "hash",
                      "permissions": ["net"]}
apps/<id>/*.c        same C API as built-in apps: os.h, os_assets.h, ui_kit.h, kvadra_net.h
```

- Defines `const os_app_t kvadra_app = { .id, .name, .color, .icon, .create, .destroy, .event,
  .back_gesture }` (not `app_xxx`). The launcher uses app.json for name/colour/icon.
- `id` = folder name, ≤ 31 chars, unique. `icon` = lower-case `OS_ICON_*` name without the prefix
  (list in `firmware/components/os/include/os_assets.h`). A new icon is added in
  `tools/gen_assets.py` (skill `assets`) — tell the parent rather than doing it silently.
- `permissions` is optional. `"net"` grants the network calls below; without it the calls never
  reach the net service: `kvadra_net_request` returns `OS_NET_ERR_PERM`, and ids the app does not
  own are ignored (`kvadra_net_window` only reads the schedule and works without it). Unknown
  names are ignored; the planned form is `net:<host>` for a host allowlist.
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
| `kvadra_net_*` | HTTP(S) only, needs `"net"`; see below |

Not available: `os_app_list`, `os_app_foreground`, `os_app_set_icon_node`, `os_get_status`,
`os_publish`, `os_start`, and Wi-Fi/Bluetooth control (scan/connect/pair). **WebSocket is not
exposed to apps.** Any other import fails the build (`tools/build_wasm_apps.py` checks the import
section).

## Network (`sdk/include/kvadra_net.h`)

| Call | Contract |
| --- | --- |
| `kvadra_net_request(method, url, headers, body, body_len)` | queue a request (method NULL = GET; `headers` `"K: V\r\n"` or NULL); returns id > 0 or a negative `os_net_err_t` at once; completion is `OS_EVT_NET_DONE` with value = id |
| `kvadra_net_result(id, &r, buf, cap)` | copies `min(cap, body len)` bytes into app memory and fills `status/len/truncated/elapsed_ms`; returns 0 while running, for an id this app does not own, or a bad buffer. The body stays available until free, so call again with a larger buffer |
| `kvadra_net_cancel(id)` | ask the worker to stop; `OS_EVT_NET_DONE` still arrives with `OS_NET_ERR_CANCELED`; the id stays until free |
| `kvadra_net_free(id)` | release the request and response (also stops a running one); the system frees leftover requests when the module unloads |
| `kvadra_net_window(&w)` | `open`, `ms_left` (−1 = unrestricted), `ms_next`; available without the permission |

- The system keeps the response in PSRAM and never hands out its pointer; only the copy in the
  app's buffer is visible to the app.
- Each slot owns its ids in its own table (8 tracked): ids are app-local — another app's id is
  never read, cancelled, and its `OS_EVT_NET_DONE` is not delivered. Four requests may be
  outstanding system-wide; request and response bodies are capped at `OS_NET_MAX_BODY` = 256 KB.
- Foreground (screen awake): the station is up, requests are unrestricted — send from `create`.
  Background (`wifi_sleep = 0`, screen asleep): the network exists only inside a sync window;
  `OS_EVT_WIFI` with `OS_WIFI_CONNECTED` opens it, `OS_WIFI_DISCONNECTED` closes it.
- Outside a window a request fails at once with `OS_NET_ERR_STATE`; one cut by the close
  finishes with `OS_NET_ERR_WINDOW` — retry in the next window, it is not a network failure.
  Nothing is queued by the system; keep-alive and WebSockets do not survive sleep.
- On `OS_NET_ERR_WINDOW` or `OS_NET_ERR_STATE`, wait for the next `OS_WIFI_CONNECTED` rather
  than polling; release every id with `kvadra_net_free` when done.

## Extending the API (host side)

- One native per os.h function in `s_natives[]`:
  `NAT("name", fn, "signature")` — `i` i32, `$` string (validated by WAMR); a callback/out
  pointer arrives as `i`.
- `APP()` returns the calling slot (custom module data); out-pointers are offsets into app
  memory — check with `wasm_runtime_validate_app_addr` and convert with
  `wasm_runtime_addr_app_to_native`. Strings passed as `i` are validated with
  `wasm_runtime_validate_app_str_addr`; 0 means NULL only through a helper like `app_opt_str`
  (the `$` signature resolves 0 to the base of linear memory).
- Nodes are handles: `handle_new` for every node returned to the app, `node_of` to resolve (NULL
  → ignore the call). Never return or accept raw pointers.
- Callbacks: `cb_new(kind, fn, ctx)` + a trampoline that calls `wasm_runtime_call_indirect`;
  bind node callbacks to the handle (`h[].cb`) so they are freed with the node.
- Validate enums/ranges (`OS_FONT_COUNT`, `OS_ICON_COUNT`, opacity 0..255).
- Update `docs/WASM.md` (API list) in the same change; add the SDK declaration if apps need it.

## Build and check

`python3 tools/build_wasm_apps.py` (zig, wasm32-wasi reactor) → `firmware/build/storage/apps/`;
`tools/build_firmware.sh` puts them into the /storage image. The builder rejects any import the
system does not provide. Run builds only if the task allows; otherwise a syntax check is fine:
`clang -fsyntax-only -std=c11 -Wall -Wextra -Werror -I sdk/include -I firmware/components/os/include -I firmware/components/apps apps/<id>/*.c`.

Report: files, the app's tap coordinates (see `kit-layout`), natives added, deviations.

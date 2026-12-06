---
name: radio-services
description: Work on the Kvadra Wi-Fi and Bluetooth services (firmware/components/os/wifi.c, bt.c) — os.h contract, events, thread rules, the wifi_sleep policy and 15 min sync windows, the os_net_* budget, saved networks/NVS, SNTP, NimBLE observer scans, console testing, emulator behaviour, next steps. Use for any radio, network, scan, pairing or connectivity task.
---

# Wi-Fi and Bluetooth services

Public API: `firmware/components/os/include/os.h` (`os_wifi_*`, `os_bt_*`, `os_net_window`, `OS_EVT_WIFI*`,
`OS_SETTING_WIFI`, `OS_SETTING_WIFI_SLEEP`, `OS_SETTING_BT`). Start hooks: `wifi_start` / `bt_start` in
`os_internal.h` (called by `os_start`); the shell applies settings with `wifi_set_enabled` / `bt_set_enabled`.
Events are published from service tasks and delivered to apps on the UI task.

## API (`os.h`)

| Call | Contract |
|---|---|
| `os_wifi_scan()` | start a scan while enabled; result via `OS_EVT_WIFI_SCAN_DONE` (value = count) |
| `os_wifi_scan_results(out, max)` | snapshot of the last scan, one per SSID, strongest first; returns count |
| `os_wifi_connect(ssid, pass)` | queue a connection (`pass` NULL/`""` for open; empty with a saved network reuses its password); does not wait — progress via `OS_EVT_WIFI` (value = `os_wifi_state_t`) |
| `os_wifi_forget(ssid)`, `os_wifi_get_status(out)` | drop saved credentials / snapshot state, ssid, rssi, ip, mac |
| `os_wifi_bars(rssi)` | 0..3 bars for the status bar and lists |
| `os_bt_scan(seconds)` | scan for up to 60 s; `OS_EVT_BT_SCAN_DONE` (value = count) |
| `os_bt_scan_results(out, max)`, `os_bt_get_address(out)` | named-first snapshot / own address, `""` when off |
| `os_net_window(out)` | background budget: `open`, `ms_left` (−1 = unrestricted), `ms_next`; foreground or `wifi_sleep = 1` reports open/unrestricted |

## Sleep policy and sync windows

`OS_SETTING_WIFI_SLEEP` (`"wifi_sleep"`, 0 by default) decides what the station does while the screen sleeps:

| Value | Behaviour |
|---|---|
| 0 (default) | the station is disconnected and the radio off; it comes back only inside sync windows — every 15 min for 12 s (`s_period_us` / `s_window_us`) |
| 1 | the station stays connected through sleep, `WIFI_PS_MAX_MODEM` between DTIMs |

- All driver work runs on the `wifi` service task: the sleep/wake path only enqueues `CMD_SLEEP`
  through `wifi_set_low_power(bool)`, and the service loop applies the policy. Never call
  `esp_wifi_*` from the UI task.
- The console overrides the timing live (battery tests): `wifi period <s>` / `wifi window <s>`,
  seconds ≥ 1. They take effect from the next window boundary; an open window keeps its deadline.
- `os_net_window()`: foreground (screen awake) or `wifi_sleep = 1` gives `open = true`,
  `ms_left = -1` — unrestricted.
- A window is the only background opportunity. `OS_EVT_WIFI` = `OS_WIFI_CONNECTED` opens the view,
  `OS_WIFI_DISCONNECTED` closes it.
- Outside a window a request fails at once with `OS_NET_ERR_STATE`; one cut by the close finishes
  with `OS_NET_ERR_WINDOW` (retry next window). `OS_NET_ERR_PERM` comes from the WASM permission
  check, before the driver.
- When `wifi.c` closes a window it calls `net_window_closed()`: net.c cancels every live HTTP slot
  with `WINDOW`, so each still finishes through its normal event path.
- A window is never extended for outstanding requests and never moved earlier for an app; nothing
  is queued. Keep-alive and WebSockets do not survive sleep.

## Architecture and thread rules

| Piece | Rule |
|---|---|
| `wifi.c` | UI functions only enqueue a command; all radio work on the `wifi` task (stack 4096, prio 3), including `CMD_SLEEP` (power save + policy). Wi-Fi events arrive on the default event-loop task and update state under a mutex. NVS writes, SNTP start and the RTC write happen on the `wifi` task tick. |
| `bt.c` | UI functions enqueue; NimBLE init/stop/scan run on the `bt` task (stack 3072, prio 4, core 0). Advertising reports come from the NimBLE host task; the device table and own address are mutex-protected. |
| Both | The UI task must never block on the radio: no `esp_wifi_*`/NimBLE calls from app callbacks, no flash writes from the UI task. Publish `os_event_t` and let UIs rebuild from events. Queues are bounded — drop and log when full. |

## Wi-Fi behaviour

- Station mode. States: `OFF`, `DISCONNECTED`, `CONNECTING`, `CONNECTED`, `FAILED`. Saved
  networks: up to 8 `{ssid, password}`, most recent first, one blob in NVS namespace `"wifi"`
  key `"nets"`. A credential is saved only after `IP_EVENT_STA_GOT_IP`; forgetting the current
  network disconnects.
- Enabling connects to the most recent saved network (boot auto-connect included). A connect
  attempt retries twice (`CONNECT_RETRIES=2`) then `FAILED`; later link loss retries every 10 s
  while the network is saved.
- Scan: 32 APs after de-duplicating by SSID (strongest kept), hidden SSIDs dropped, strongest
  first; scans are deferred while connecting. `OS_EVT_WIFI_SCAN_DONE` carries the count.
- After the first IP: one SNTP attempt (`pool.ntp.org`) → `clock_set(time(NULL))` → RTC.
- `os_wifi_bars`: RSSI ≥ −60 → 3, ≥ −70 → 2, ≥ −80 → 1, else 0.

## Bluetooth behaviour

- NimBLE observer only: scans advertisers (address, name, RSSI); it never connects or advertises.
- Up to 48 devices; the weakest is evicted when full; named devices sort first, then strongest.
  Scan duration is capped at 60 s (Settings scans for 8 s). Turning Bluetooth off stops the scan
  and deinitialises the NimBLE port. `os_bt_get_address` returns `""` while off.

## Cost in sleep

With `wifi_sleep = 1` the station stays associated with `WIFI_PS_MAX_MODEM` between DTIMs; with 0
the radio is off outside windows. On a home AP the whole AOD state — panel at 100/255, connected
station, mic — measured 35 ± 5 mA over 119 min (3.5 %/h, ≈ 28 h): the radio was not the dominant
consumer. Panel off, radio off is ≈ 19 mA. The gauge steps 1 % = 10 mAh, so at 35 mA one step is
≈ 17 min; read `power_drain(30)` / `power_drain(60)` and treat ±1 % as noise (`bat clear` resets).

## Testing on the board

```bash
tools/console.py wifi status                    # state, ssid, rssi, ip, mac
tools/console.py wifi scan; sleep 3; tools/console.py wifi list
tools/console.py wifi join MyNet secret         # no spaces in the SSID here
tools/console.py wifi forget MyNet
tools/console.py wifi period 120                # override 15 min / 12 s (battery tests)
tools/console.py wifi window 5
tools/console.py net window                     # open, N ms left | closed, next in N ms | open, unrestricted
tools/console.py bt scan; sleep 9; tools/console.py bt list   # rssi addr name
tools/console.py bt                             # own address
```

`wifi list` prints RSSI, two flags — `L` = secure (else `-`), `S` = saved (else `-`) — then the
SSID. Settings scans every 10 s while its Wi-Fi screen is open and shows lock-then-bars at the
right of each row; the password sheet is `os_text_input(..., secret=true, ...)`. Verify radio UI
only on the board.

## Emulator

`radio_present()` (factory MAC all zero) is false: `wifi_start` / `bt_start` log
`unavailable: no radio (emulator)` and keep the services OFF. The Wi-Fi screen shows
«Wi-Fi недоступен на этом устройстве», Bluetooth shows «Bluetooth недоступен» after 2 s. Do not
try to test scans or connections in the emulator.

## Next steps

Still missing: a notification service that wakes on a sync window, a host allowlist (`net:<host>`
permissions), and WebSockets for WASM apps (HTTP(S) only). NimBLE pairing/security is disabled.
Keep TLS buffers and new task stacks in mind — see skill `memory-budget`.

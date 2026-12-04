---
name: radio-services
description: Work on the Kvadra Wi-Fi and Bluetooth services (firmware/components/os/wifi.c, bt.c) — os.h contract, events, thread rules, saved networks/NVS, SNTP, NimBLE observer scans, console testing, emulator behaviour, next steps. Use for any radio, network, scan, pairing or connectivity task.
---

# Wi-Fi and Bluetooth services

Public API: `firmware/components/os/include/os.h` (`os_wifi_*`, `os_bt_*`, `OS_EVT_WIFI*`,
`OS_SETTING_WIFI`, `OS_SETTING_BT`). Internal start hooks: `wifi_start` / `bt_start` in
`os_internal.h`, called by `os_start`; the shell calls `wifi_set_enabled` / `bt_set_enabled` on
setting changes.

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

Events are published from service tasks and delivered to apps on the UI task.

## Architecture and thread rules

| Piece | Rule |
|---|---|
| `wifi.c` | UI functions only enqueue a command; all radio work on the `wifi` task (stack 4096, prio 3). Wi-Fi events arrive on the default event-loop task and update state under a mutex. NVS writes, SNTP start and the RTC write happen on the `wifi` task tick. |
| `bt.c` | UI functions enqueue; NimBLE init/stop/scan run on the `bt` task (stack 3072, prio 4, core 0). Advertising reports come from the NimBLE host task; the device table and own address are mutex-protected. |
| Both | The UI task must never block on the radio: no `esp_wifi_*`/NimBLE calls from app callbacks, no flash writes from the UI task. Publish `os_event_t` and let UIs rebuild from events. Queues are bounded — drop and log when full. |

## Wi-Fi behaviour

- Station mode. States: `OFF`, `DISCONNECTED`, `CONNECTING`, `CONNECTED`, `FAILED`.
- Saved networks: up to 8 `{ssid, password}`, most recent first, one blob in NVS namespace
  `"wifi"` key `"nets"`. A credential is saved only after `IP_EVENT_STA_GOT_IP`; forgetting the
  current network disconnects.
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
  and deinitialises the NimBLE port.
- `os_bt_get_address` returns `""` while Bluetooth is off.

## Testing on the board

```bash
tools/console.py wifi status                    # state, ssid, rssi, ip, mac
tools/console.py wifi scan; sleep 3; tools/console.py wifi list
tools/console.py wifi join MyNet secret         # no spaces in the SSID here
tools/console.py wifi forget MyNet
tools/console.py bt scan; sleep 9; tools/console.py bt list   # rssi addr name
tools/console.py bt                             # own address
```

`wifi list` prints RSSI, two flags — `L` = secure (else `-`), `S` = saved (else `-`) — then the
SSID. Settings scans every 10 s while its Wi-Fi screen is open and shows lock-then-bars at the
right of each row; the password sheet is `os_text_input(..., secret=true, ...)`. Radio UI can
only be verified on the board.

## Emulator

`radio_present()` (factory MAC all zero) is false: `wifi_start` / `bt_start` log
`unavailable: no radio (emulator)` and keep the services OFF. The Wi-Fi screen shows
«Wi-Fi недоступен на этом устройстве», Bluetooth shows «Bluetooth недоступен» after 2 s. Do not
try to test scans or connections in the emulator.

## Next steps

HTTPS client with certificates, NimBLE pairing/security (currently disabled), and a capability-
gated radio API for WASM apps (not exposed today). Keep TLS buffers and new task stacks in mind —
see skill `memory-budget`.

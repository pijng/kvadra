# kvadra-relay

Голосовой релей между платой Kvadra (ESP32-S3, AMOLED 2.16) и **бесплатным голосовым
режимом ChatGPT** через веб-эндпоинт `POST https://chatgpt.com/realtime/wm?dcid=0`.

```
ESP32-S3 ── WSS / PCM16 16 kHz / 20 мс ──►  VPS: kvadra-relay  ── WebRTC + Opus ──► chatgpt.com
   ▲                                           │                                   (Azure media)
   └──────── PCM16 16 kHz / 20 мс ◄────────────┘◄── Opus 48 kHz ── DataChannel oai-events
```

Плата не тянет WebRTC (RAM), а Cloudflare блокирует её TLS-фингерпринт. Поэтому WebRTC
терминирует релей: он хранит cookie ChatGPT, получает `accessToken`, поднимает
`RTCPeerConnection`, а с платой общается простым WebSocket'ом с 20-мс кадрами PCM16 и
JSON-статусами. 3x-ui/Xray на VPS **не затрагивается** — релей это отдельный процесс на
отдельном TCP-порту (по умолчанию 8443).

Реализация: Go + [pion/webrtc v4](https://github.com/pion/webrtc), Opus через libopus
(cgo, `gopkg.in/hraban/opus.v2`), WebSocket через gorilla/websocket. TLS-клиент к
chatgpt.com — uTLS с Chrome ClientHello и HTTP/1.1 (это то, что проходит Cloudflare с VPS;
см. `docs/research/chatgpt-voice.md` §8.2–8.5).

## Что нужно

- Ubuntu/Debian VPS, 1 vCPU, ~1 ГБ RAM (релейу хватает ~30–45 МБ), ~400 МБ диска на
  Go-тулчейн и модули при установке.
- Аккаунт ChatGPT (бесплатный), залогиненный в поддерживаемой стране.
- Открытый TCP-порт релея (по умолчанию 8443). UDP наружу — обычный egress, отдельно
  открывать ничего не нужно.
- Понимание рисков: endpoint неофициальный, использование cookie вне браузера нарушает
  ToS OpenAI, аккаунт могут ограничить. Cookie — это полный доступ к аккаунту, поэтому он
  живёт только на VPS (файл 0600) и никогда не попадает в логи.

## Установка (3 команды)

```bash
# 1. скопировать каталог relay/ на VPS (или git clone репозитория)
rsync -a relay/ root@VPS:/opt/kvadra-relay/

# 2. собрать и установить (создаст ключ, сертификат, конфиг, systemd-юнит)
cd /opt/kvadra-relay && sudo ./install.sh
#    вариант с доменом и другим портом: sudo ./install.sh --port 8443 voice.example.com

# 3. положить cookie ChatGPT (сервис подхватит без перезапуска) и проверить сессию
sudo -u kvadra-relay /usr/local/bin/kvadra-relay -config /etc/kvadra-relay/config.json \
    -set-cookie '<Cookie header>'
sudo -u kvadra-relay /usr/local/bin/kvadra-relay -config /etc/kvadra-relay/config.json -check
```

В конце `install.sh` печатает три вещи, которые нужны плате:

```
URL:          wss://<IP-или-домен>:8443/voice
Ключ:         <32 hex>
Сертификат:   -----BEGIN CERTIFICATE----- … (PEM, вставляется в настройках платы)
```

Cookie можно не вводить на VPS вручную: плата может прислать её в `hello` (поле `cookie`),
релей сохранит её и дальше будет сам хранить ротированные значения. Ручной `-set-cookie`
нужен для первичной проверки без платы.

Релей перечитывает файл cookie **перед каждой сессией** (если он изменился), поэтому после
`-set-cookie` перезапускать сервис не нужно — достаточно начать новый звонок с платы.

### Где взять Cookie header

1. Открыть `https://chatgpt.com` в браузере, войти в аккаунт.
2. DevTools → Network → любой запрос к `chatgpt.com` → Request Headers → скопировать
   значение `Cookie` целиком (там есть `__Secure-next-auth.session-token.0` и `.1`).
3. Вставить в `-set-cookie '…'` (в кавычках). Можно также передать файл через stdin:
   `… -set-cookie - < cookie.txt`.

Достаточно только session-token, но полный header надёжнее: сохраняется и `oai-did`.
Голый токен (без `=`) тоже принимается.

`-check` печатает `OK`, email и сколько живёт accessToken, либо `EXPIRED` с причиной
(нет cookie / сессия мертва / сеть).

## Настройка платы

На странице настройки платы («Ассистент» → Relay) указать:

- URL `wss://<IP или домен>:8443/voice`;
- ключ (Bearer);
- PEM сертификата релея (плата использует его как единственный CA, проверку CN/хоста
  можно не делать — сертификат всё равно сгенерирован с SAN на IP и домен);
- voice (`cove` по умолчанию) и язык (`ru`).

Больше на плате ничего не нужно: ни ChatGPT cookie, ни токена.

## Обновление

```bash
# заново скопировать relay/ (rsync/git pull) в /opt/kvadra-relay, затем:
cd /opt/kvadra-relay && sudo ./install.sh
```

`install.sh` идемпотентен: конфиг, ключ, сертификат и cookie сохраняются, пересобирается
только бинарь, юнит перезапускается. Сменить порт: `sudo ./install.sh --port 9443`.
Перевыпустить сертификат: удалить `/etc/kvadra-relay/cert.pem` и `key.pem`, затем
`sudo ./install.sh` (после этого вставить новый PEM в плату).

## Логи, статус, память

```bash
journalctl -u kvadra-relay -f          # в реальном времени
systemctl status kvadra-relay
```

Уровень логов задаётся в конфиге (`log_level`: `debug|info|warn|error`); в логах есть
email аккаунта и состояния сессии, но **нет** cookie, токенов и SDP.

Память: измерено на dev-машине — ~18 МБ RSS в простое и ~21 МБ пик в локальном тесте,
где в одном процессе работали два WebRTC-пира (релей + имитация ChatGPT) с Opus и
ресемплером. На VPS во время живого звонка ожидается ~25–45 МБ — это оценка, полный звонок
требует действующего cookie. В юните стоит жёсткий `MemoryMax=80M` и
`GOMEMLIMIT=64MiB`/`GOGC=50`, чтобы Go не раздувал heap рядом с 3x-ui.

## Конфигурация

`/etc/kvadra-relay/config.json` (0640 root:kvadra-relay):

| Поле | По умолчанию | Смысл |
|---|---|---|
| `listen` | `":8443"` | адрес WSS-сервера |
| `key` | генерируется | Bearer-ключ платы (32 hex) |
| `cert_file`, `key_file` | `/etc/kvadra-relay/*.pem` | TLS-сертификат релея |
| `cookie_file` | `/var/lib/kvadra-relay/cookie.json` | cookie ChatGPT (0600, пишет сам релей) |
| `log_level` | `info` | уровень логов |
| `tls_fingerprint` | `chrome` | TLS-клиент к chatgpt.com: `chrome` (uTLS) или `go` (stdlib) |
| `default_voice` | `cove` | voice, если `hello` его не прислал |
| `public_ip` | пусто | для VPS за 1:1 NAT: публичный IP в ICE-кандидатах |
| `stun` | пусто | `stun:host:port`, только если публичный IP не на интерфейсе |
| `debug_dump_dir` | пусто | каталог для WAV-дампов каждого звонка: `<время>-<peer>-uplink-16k.wav` (что прислала плата) и `-downlink-16k.wav` (что ушло на плату); пусто = выключено |

После правки конфига: `systemctl restart kvadra-relay`.

## Протокол плата ↔ релей

Транспорт: `wss://<host>:<port>/voice`, заголовок `Authorization: Bearer <key>` (неверный
ключ → HTTP 401). Ping каждые 15 с.

- Плата → релей: `{"type":"hello","v":1,"voice":"cove","language":"ru","cookie":"…"}`;
  бинарные кадры PCM16 LE, 16 кГц, моно, 20 мс (640 байт), непрерывно;
  `{"type":"stop_speaking"}` (barge-in), `{"type":"end"}`.
- Релей → плата: `{"type":"state","state":"connecting|listening|thinking|speaking|ended|error","detail":"…"}`,
  `{"type":"error","code":"auth|quota|network|internal","message":"…"}` перед закрытием,
  опционально `{"type":"transcript","role":"user|assistant","text":"…"}`;
  бинарные кадры PCM16 16 кГц/20 мс, отдаются ровно в темпе реального времени.

Одновременно активна одна сессия: новый `hello` заменяет предыдущую.

## Как это работает внутри

1. `hello` → при наличии cookie она сохраняется (0600) и заменяет прежнюю.
2. `GET /api/auth/session` с браузерными заголовками → `accessToken`; cookie, которую
   вернул сервер (`Set-Cookie`), сохраняется **до** использования токена. Если до `exp`
   JWT меньше 5 минут — один повторный запрос, затем ошибка `auth`.
3. pion создаёт offer: только Opus (`opus/48000/2`, PT 111), `sendrecv`, `rtcp-mux`,
   m-line SCTP (`webrtc-datachannel`, порт 5000), `a=group:BUNDLE`; в отправляемом SDP
   `a=setup:actpass` заменяется на `a=setup:active`, чтобы релей был DTLS-клиентом и
   владел SCTP stream 0 (ChatGPT использует только его). DataChannel — negotiated, id 0.
4. Multipart `POST /realtime/wm?dcid=0` (`sdp` + `session` JSON), заголовки
   `Authorization`, `OAI-Device-Id`, `OAI-Session-Id`, `OAI-Language`,
   `OAI-Client-Version/Build-Number`, `X-OpenAI-Target-Path/Route`, `Origin`, `Referer`,
   `User-Agent`. Ответ — SDP answer.
5. Uplink: PCM16 16 кГц → Opus 16 кГц mono, 24 кбит/с, 20 мс (ресемплер 16→48 не нужен:
   Opus всегда несёт 48-кГц RTP-clock).
6. Downlink: Opus 48 кГц → декод libopus → FIR-децимация 48→16 кГц → очередь ≤ 200 мс →
   кадры 640 байт каждые 20 мс; при нехватке данных отправляется тишина. `stop_speaking`
   очищает очередь, шлёт в DataChannel `action_request stop_speaking` и выбрасывает новый
   downlink до ближайшего `state_update` не `speaking` (не дольше 800 мс).
7. DataChannel-события: `state_update` → `listening|thinking|speaking`, `usage_update`
   с `hang_up`, `goodbye`/`close_ready`/`close_request` → `ended`; `tool_update` с
   `update_type: "hangup"` → релей доигрывает уже поставленные в очередь кадры downlink,
   затем шлёт `ended` и закрывает звонок.

### Диагностика звонка (call stats)

Раз в 5 секунд в journal пишется строка `call stats`:

| Поле | Что показывает |
|---|---|
| `board_frames_in`, `board_seconds_in`, `board_mean_abs` | сколько PCM16 пришло от платы и средняя амплитуда: во время речи заметно > 0, ноль = плата шлёт тишину или не тот формат |
| `opus_packets_enc`, `opus_bytes_enc`, `write_calls`, `write_errors` | сколько кадров закодировано и отдано в WebRTC-трек |
| `rtp_out_packets`, `rtp_out_bytes`, `rtp_out_errors` | счётчик интерсептора у SRTP-писателя: достоверный признак, что uplink RTP реально ушёл (pion v4 не отдаёт `outbound-rtp` в `GetStats`, поэтому старый счётчик всегда был 0) |
| `rtp_in_packets`, `read_rtp_packets`, `opus_frames_decoded`, `pcm48_samples` | входящий звук от ChatGPT |
| `frames_out`, `silence_frames_out` | сколько 20-мс кадров ушло на плату и сколько из них тишина |
| `dc_ready`, `dc_messages`, `dc_types` | состояние и типы событий data-канала `oai-events` |
| `ice_state`, `ice_pair`, `pc_state` | ICE/PeerConnection и выбранная пара кандидатов |

Первые три сообщения data-канала и каждое неизвестное событие пишутся в INFO с raw
(до 300 символов); смена ICE-состояния и выбранная пара — тоже INFO. При
`log_level: debug` дополнительно печатаются offer/answer SDP, session JSON и каждое
DC-сообщение.

Закрытие data-канала логируется с `initiator` (`chatgpt event (goodbye/close/hang_up/tool_update)` /
`relay` / `peer/transport`), временем звонка и последними счётчиками: так видно, закрыл
звонок сервер по неактивности или наша сторона. С `debug_dump_dir` каждый звонок оставляет
два WAV — их можно прослушать, чтобы понять, что реально уходило в ChatGPT и приходило на
плату.

Быстрая расшифровка: если `board_frames_in` ≈ 50/с, `board_mean_abs` > 0,
`opus_packets_enc` ≈ `board_frames_in`, а `rtp_out_packets` растёт — плата и uplink в
порядке. Если при этом `dc_messages` = 0 и `rtp_in_packets` = 0, сервер ничего не присылает:
смотрите `sdp answer media` (audio должен быть `a=sendrecv`, `a=setup:passive`) и
`incoming data channel` (события должны идти по потоку 0).

## Тестовый клиент (fakeboard)

`tools/fakeboard` эмулирует плату: стримит WAV 16 кГц моно PCM16 кадрами по 20 мс,
сохраняет ответ в WAV, печатает состояния/ошибки/транскрипты, пинует сертификат как плата.

```bash
cd relay
go build -o /tmp/fakeboard ./tools/fakeboard
ffmpeg -i вопрос.m4a -ar 16000 -ac 1 -c:a pcm_s16le speech.wav

/tmp/fakeboard -url wss://IP:8443/voice -key '<ключ>' -cert /etc/kvadra-relay/cert.pem \
               -in speech.wav -out reply.wav -duration 30s

# проверить barge-in через 5 с и завершение через 20 с:
/tmp/fakeboard … -stop-at 5s -end-at 20s
```

Без действующего cookie клиент дойдёт до `state: connecting` и получит
`{"type":"error","code":"auth"}` — это ожидаемое поведение.

## Диагностика

| Симптом | Причина / что делать |
|---|---|
| `dial failed: HTTP 401` | неверный ключ в `Authorization` |
| `error auth: no ChatGPT session cookie` | не задан cookie: `-set-cookie` или пришлите в `hello` |
| `error auth: … no accessToken` | сессия ChatGPT мертва: заново войти в браузере и обновить cookie |
| `error network: HTTP 403` | Cloudflare/регион: VPS должен быть в поддерживаемой стране; проверьте `curl https://chatgpt.com/api/auth/session` |
| `error network: WebRTC data channel did not open` | UDP egress к Azure закрыт или сервер не принял offer; смотрите `log_level: debug` |
| нет звука на плате, состояния идут | проверьте, что бинарные кадры идут непрерывно (fakeboard: `received N frames`) |
| `systemctl` показывает OOM | MemoryMax 80M; проверьте утечку/нагрузку, лог с `debug` |

Проверить, что TLS/HTTP-путь к chatgpt.com проходит именно с этого VPS (без cookie):
`RELAY_LIVE_OFFER=1 go test ./internal/chatgpt -run TestLiveOfferShape -v` — ожидается
`HTTP 400 invalid_offer`, а не `403 cf-mitigated`.

## Безопасность

- Ключ — 32 случайных hex; сравнение constant-time; без ключа соединение не апгрейдится.
- TLS — самоподписанный сертификат-якорь (10 лет, `CA:TRUE`, SAN = публичный IP/домен),
  плата пинует его PEM и не проверяет CN. Проверка цепочки mbedTLS проходит, потому что
  сертификат помечен как CA и подписан сам собой.
- Cookie-файл `0600`, каталог `0700`; сервис работает от системного пользователя
  `kvadra-relay`, конфиг `0640 root:kvadra-relay`; сервис запущен с `ProtectSystem=strict`,
  `NoNewPrivileges`, `PrivateTmp`.
- Наружу открыт только TCP-порт релея (ufw, если включён). Порты и настройки 3x-ui не
  меняются.
- Смена ключа: отредактировать `key` в конфиге, `systemctl restart kvadra-relay`, затем
  обновить ключ на плате.

## Удаление

```bash
systemctl disable --now kvadra-relay
rm -f /etc/systemd/system/kvadra-relay.service /usr/local/bin/kvadra-relay
rm -rf /etc/kvadra-relay /var/lib/kvadra-relay
systemctl daemon-reload
```

## Ограничения

- Endpoint недокументирован и может измениться; Cloudflare может ужесточить проверку
  фингерпринта. Запасной вариант — `tls_fingerprint: "go"` (stdlib TLS), но он с большей
  вероятностью получит 403.
- Live-режим ChatGPT хранит аудио/видео 30 дней по данным OpenAI; аккаунт могут ограничить
  за использование неофициального клиента.
- Лимиты Free не опубликованы; `usage_update`/`hang_up` корректно завершает сессию.
- AEC/barge-in остаются на плате (см. прошивку); релей только передаёт `stop_speaking`.

Источники и детали протокола: `docs/research/chatgpt-voice.md` §8.

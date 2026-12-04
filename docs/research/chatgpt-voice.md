# Голосовой сеанс с ChatGPT на ESP32-S3 AMOLED-2.16: разбор chatgpt-web-voice, варианты транспорта, full-duplex и barge-in

Исследование от 2026-12-05. Задача: после wake word «Андромеда» держать непрерывный full-duplex
разговор с ChatGPT — микрофон уходит вверх, ответ звучит в динамике, речь пользователя во время
ответа прерывает его (barge-in). Ниже — факты из исходников референсного проекта, документации
OpenAI, Espressif и схемы платы; всё, что не измерено и не процитировано, помечено **[оценка]**
или **[вывод]**. Прошивка не менялась, сборка не запускалась.

---

## 0. Короткий вывод

1. **Референс `chatgpt-web-voice` — не OpenAI Realtime API.** Это reverse-engineered веб-голос
   ChatGPT: `POST https://chatgpt.com/realtime/wm?dcid=0` с `Authorization: Bearer <web access_token>`
   и multipart-телом `sdp` + `session`; медиа терминирует браузер, сервер только проксирует SDP
   ([voice_service.py:30](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L30),
   [voice_service.py:177-183](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L177-L183)).
   API-ключ не нужен, нужен токен веб-сессии ChatGPT; официального разрешения на такое
   использование нет, а общие Terms of Use запрещают reverse engineering, автоматическое
   извлечение данных и обход ограничений ([Terms of Use](https://openai.com/policies/terms-of-use/)).
2. **Для платы нужен официальный Realtime API и ключ.** Вариант «повторить веб-эндпоинт на
   ESP32» требует полноценного браузерного WebRTC-стека и хрупкого токена ChatGPT; вариант
   «релей на телефоне/сервере» оставляет гаджет зависимым от хоста.
3. **Рекомендуемый транспорт для этой платы — WebSocket + PCM 24 кГц** (fallback G.711 8 кГц):
   TLS-WebSocket без DTLS/SRTP/Opus укладывается в свободные ~79–98 КБ внутренней RAM вместе с
   AEC, если TLS-буферы вынести в PSRAM, тогда как нативный WebRTC с Opus и AEC по документированным цифрам не оставляет запаса
   ([esp_peer README](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/README.md),
   [ESP-SR AEC](https://docs.espressif.com/projects/esp-sr/en/latest/esp32s3/acoustic_echo_cancellation/README.html)).
4. **Barge-in без AEC практически невозможен:** динамик попадает в микрофон. На плате есть аппаратная цепь
   AEC: выходы ES8311 `OUTP/OUTN` через RC-сеть заведены на дифференциальный вход MIC3 ES7210
   (`ADC_MIC3_P/N`), значит reference-канал физически существует
   ([схема, стр. 1, блок «ADC/AEC»](docs/hw/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf)).
   Нужно перевести ES7210 в TDM 4-channel и обрабатывать MIC1 + MIC3 через ESP-SR AEC.
5. **Пользователь должен дать платный API-ключ OpenAI** (или согласиться на релей с ключом на
   хосте). Стоимость `gpt-realtime-2.1` — примерно **$0.019/мин слушания + $0.077/мин речи**,
   то есть **$0.05–0.15 за минуту диалога**; mini — в 3.2 раза дешевле
   ([OpenAI pricing](https://openai.com/api/pricing/),
   [cost optimization](https://platform.openai.com/docs/guides/voice-latency-cost.md)).

---

## 1. Референсный проект `dyhhhhhh/chatgpt-web-voice`

### 1.1 Что это

FastAPI-шлюз, который проксирует SDP к веб-голосу ChatGPT и держит пул веб-аккаунтов; медиа
идёт напрямую между браузером и серверами ChatGPT/Azure, шлюз медиа не терминирует
([README, Architecture](https://github.com/dyhhhhhh/chatgpt-web-voice#architecture)).
Лицензия — **MIT**, Copyright (c) 2026 chatgpt-web-voice contributors
([LICENSE](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/LICENSE)).
Последняя запись CHANGELOG — v0.1.1 от 2026-07-23
([CHANGELOG.md](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/CHANGELOG.md)).

### 1.2 Endpoint и авторизация

| Что | Факт | Источник |
|---|---|---|
| Endpoint сигналинга | `https://chatgpt.com/realtime/wm?dcid=0` | [voice_service.py:30](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L30) |
| Метод/тело | `POST`, `multipart/form-data` с полями `sdp` и `session` | [voice_service.py:177-183](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L177-L183) |
| Авторизация | `Authorization: Bearer <access_token>` веб-сессии ChatGPT | [voice_service.py:160-171](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L160-L171) |
| Доп. заголовки | `origin`/`referer: https://chatgpt.com`, `oai-device-id`, `oai-client-version`, `oai-client-build-number`, браузерный UA | [voice_service.py:161-171](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L161-L171) |
| Откуда токен | `data/accounts.json`, поле `access_token` (JWT), опционально `refresh_token`, `device_id`, `proxy` | [accounts.example.json](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/data/accounts.example.json) |
| Обход TLS-фингерпринта | `curl_cffi` с `impersonate: chrome136`, `verify` по умолчанию выключен | [http_client.py](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/http_client.py), [config.py](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/config.py) |

`session` — JSON с `voice_session_id`, `voice` (cove/fathom/…), `voice_mode` (`wingman`),
`language_code` (`auto`), `backend_reasoning_effort: instant`, `timezone_offset_min` и т.д.
([voice_service.py:138-157](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L138-L157)).
Ответ — SDP answer, проверяется по префиксу `v=0`
([voice_service.py:241-246](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L241-L246)).

**Это не `/v1/realtime/...` и не API-ключ.** В README прямо сказано: нужен обычный
`access_token` веб-аккаунта ChatGPT, официальный Realtime API key не требуется
([README](https://github.com/dyhhhhhh/chatgpt-web-voice#chatgpt-web-voice)).

### 1.3 SDP offer/answer

Браузер создаёт `RTCPeerConnection` c STUN Google, `bundlePolicy: max-bundle`, ждёт
`iceGatheringState === complete` (таймаут 2.5 с), затем отправляет `pc.localDescription.sdp`
на `/api/voice/session`; шлюз подставляет его в multipart к ChatGPT, а полученный answer
ставит через `setRemoteDescription({type:'answer', sdp:data.answer_sdp})`
([static/voice.html:1611-1617](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1611-L1617),
[static/voice.html:1729-1737](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1729-L1737),
[static/voice.html:1739-1751](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1739-L1751),
[static/voice.html:1778](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1778)).
То есть устройство-инициатор — браузер (offerer), ChatGPT — answerer. Тот же принцип у
Espressif `openai_demo`: `is_initiator = true`
([openai_signaling.c:225-235](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/openai_signaling.c#L225-L235)).

### 1.4 DataChannel и события

Канал называется **`oai-events`**, создаётся согласованно: `{negotiated: true, id: 0}`
([static/voice.html:1620](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1620)).
Каждое сообщение — конверт `{"type":"data_message","data":"<json string>"}`; внутри —
`state_update` (`listening`/`speaking`/`idle`), `relay_message` (текст/картинки),
`action_request` (`stop_speaking`), `chat_message_delta` (субтитры)
([static/voice.html:719-723](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L719-L723),
[static/voice.html:1640-1668](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1640-L1668),
[README, In-call protocol](https://github.com/dyhhhhhh/chatgpt-web-voice#in-call-protocol)).
`state_update` — это состояние голосового веб-клиента ChatGPT, а не события Realtime API
(`response.output_audio.delta` и т.п. здесь нет).

### 1.5 Аудиокодек

В репозитории нет кода кодека: медиа идёт по WebRTC, формат выбирает браузер. Браузер
запрашивает микрофон через `getUserMedia` с `echoCancellation: true` и
`noiseSuppression: true`, но без `sampleRate`/`channelCount`
([static/voice.html:1541-1547](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1541-L1547)).
Стандартный WebRTC-аудиокодек браузеров — **Opus, 48 кГц, 20 мс кадры**; SDP в репозитории не
фиксируется, поэтому конкретный `rtpmap` — **[вывод]** из спецификации WebRTC/Opus, а не факт
из кода. AEC выполняет браузер (WebRTC), не ChatGPT.

### 1.6 Детекция реплик и прерывание

Серверного VAD-конфига в проекте нет. Фронтенд сам считает RMS локального микрофона, калибрует
порог по фоновому шуму и, если пользователь говорит громче порога дольше hold-времени, вызывает
`interruptAssistant()`; тот локально глушит `<audio>` и отправляет
`{"type":"action_request","payload":{"action":"stop_speaking"}}`
([static/voice.html:757-773](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L757-L773),
[static/voice.html:776-790](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L776-L790)).
Это не `response.cancel`/`conversation.item.truncate` Realtime API: у веб-эндпоинта свой
`action_request`. После прерывания проигрывание подавляется до следующего `state_update`.

### 1.7 Можно ли без платного API-ключа и что говорит ToS

**Технически да:** проекту нужен только `access_token` бесплатного веб-аккаунта ChatGPT
([README](https://github.com/dyhhhhhh/chatgpt-web-voice#chatgpt-web-voice)); `accounts.example.json`
содержит JWT access token, не API key. Платный API-ключ не используется.

**Разрешено ли:** официальной поддержки этого пути нет. README сам пишет «Requires your own
ChatGPT web login session token… Follow OpenAI ToS and local laws»
([README, License/disclaimer](https://github.com/dyhhhhhh/chatgpt-web-voice#license--disclaimer)).
Общие OpenAI Terms of Use запрещают, среди прочего: attempt to reverse engineer/decompile or
discover source or underlying components; automatically or programmatically extracting data or
Output; interfering with the Services, including circumventing rate limits or restrictions or
bypassing protective measures. Использование веб-сессионного токена вне веб-клиента и обращение
к недокументированному `/realtime/wm` попадает под эти формулировки; отдельного разрешения в
документации OpenAI нет ([Terms of Use](https://openai.com/policies/terms-of-use/)). Это не
юридическое заключение; для продукта нужен официальный API.

---

## 2. Варианты для ESP32-S3

### 2.1 Сравнительная таблица

| Критерий | (a) Нативный WebRTC (`esp-webrtc-solution` / `esp_peer`) | (b) Realtime API по WebSocket | (c) Релей на хосте (телефон/ПК/сервер) |
|---|---|---|---|
| Что на устройстве | ICE + DTLS-SRTP + RTP/SCTP + Opus + jitter buffer | TLS WebSocket + JSON/base64 + PCM/G.711 + resampling | TLS WebSocket (простой протокол) или UDP/Opus; WebRTC и OpenAI-ключ на хосте |
| Внутренняя RAM | esp_peer «minimal setup < 60 KB» без PSRAM; mbedTLS DTLS 16+4 КБ content buffers по умолчанию; Opus **[оценка 40–60 КБ]**; AEC 30.9 КБ; стек peer 10 КБ | TLS 16+4 КБ content + ~10–15 КБ контекст; WS 4–8 КБ; AEC 30.9 КБ; без Opus | На устройстве только WS ~15–25 КБ + AEC 30.9 КБ; можно вообще без AEC, если хост делает WebRTC AEC (но эхо с динамика всё равно) |
| PSRAM | Буферы RTP/jitter/data channel: по умолчанию 100–400 КБ каждый, тюнятся до 1–8 КБ; mbedTLS можно в PSRAM | PCM-кольца 48–96 КБ, jitter 24–48 КБ; TLS можно в PSRAM | Минимум |
| CPU | Opus enc/dec + SRTP + DTLS, AEC; на ESP32-S3 **[оценка 25–40% одного ядра]** | Resampling 16↔24 + base64 + cJSON + AEC; **[оценка 25–35% одного ядра]**, из них AEC 20–30% | Почти всё на хосте; на устройстве 3–8% |
| Задержка | Минимальная: RTP, jitter buffer, серверный буфер и авто-truncation | +20–50 мс к WebRTC; TCP head-of-line при потерях | +лишний хоп 10–100 мс; зависит от хоста |
| Устойчивость к потерям Wi-Fi | NACK/retransmission, jitter buffer | TCP retransmit, возможны паузы звука | Зависит от локальной сети |
| Сложность | Высокая: SDP/ICE/DTLS/SRTP, но есть готовый `openai_demo` | Средняя: WS-клиент, парсинг событий, resampling, truncation | Средняя на устройстве + отдельное приложение/сервер |
| Зрелость | 426★, push 2026-11-03; `esp_peer` 1.5.8; известны утечки internal heap (#190, #181) | `esp_websocket_client` — штатный компонент IDF; OpenAI Realtime WS стабилен | Зависит от хоста; у пользователя всегда должен быть телефон/ПК |
| Лицензия | Espressif Modified MIT (только с продуктами Espressif); `esp_peer` — та же; demo-файлы Public Domain/CC0 | ESP-IDF Apache-2.0; OpenAI SDK не нужен | Своя + OpenAI API |
| Когда выбирать | Если после измерений остаётся ≥55 КБ internal и BLE можно выключить на время звонка | **Рекомендуется для v1**: влезает в бюджет, проще отладка | Если нужен именно веб-аккаунт ChatGPT или нет места под AEC/Opus |

Источники строк: [esp_peer README](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/README.md),
[esp_peer_default.h:24-55](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/include/esp_peer_default.h#L24-L55),
[peer_demo.c:280](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/examples/peer_demo/main/peer_demo.c#L280),
[openai_demo/sdkconfig.defaults](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/sdkconfig.defaults),
[ESP-SR AEC](https://docs.espressif.com/projects/esp-sr/en/latest/esp32s3/acoustic_echo_cancellation/README.html),
[IDF mbedTLS Kconfig](https://github.com/espressif/esp-idf/blob/v5.5/components/mbedtls/Kconfig),
[наша память](.agents/skills/memory-budget/SKILL.md).

### 2.2 (a) Нативный WebRTC: что уже есть у Espressif

`esp-webrtc-solution` содержит `esp_peer` (ICE/DTLS/SCTP/RTP/SRTP, аудио G711A/G711U/Opus,
видео H.264/MJPEG), `esp_capture`, `av_render` и демо `solutions/openai_demo`
([README репозитория](https://github.com/espressif/esp-webrtc-solution#solutions)).
`openai_demo` — ровно наш сценарий: OpenAI Realtime GA, эфемерный токен, Opus, AEC
([openai_demo README](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/README.md)).
Важные факты:

- Сигналинг: `POST /v1/realtime/client_secrets` с project API key → `client_secret.value`;
  затем `POST /v1/realtime/calls` с `Authorization: Bearer <ephemeral>` и `Content-Type:
  application/sdp`, тело — локальный SDP
  ([openai_signaling.c:150-185](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/openai_signaling.c#L150-L185),
  [openai_signaling.c:274-305](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/openai_signaling.c#L274-L305)).
- STUN/TURN не используется: `ice_info.stun_url = NULL`, `ice_use_lite_mode = true`
  ([openai_demo README, Technical Details](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/README.md),
  [webrtc.c:650-653](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/webrtc.c#L650-L653)).
- Кодек: `WEBRTC_SUPPORT_OPUS`, `sample_rate = 16000`, `channel = 1`; при выключенном Opus —
  G711A ([settings.h](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/settings.h),
  [webrtc.c:660-670](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/webrtc.c#L660-L670)).
  Opus на проводе всегда имеет clock 48 кГц; 16 кГц — это частота кодирования/`maxplaybackrate`
  **[вывод]**. `esp_audio_codec` README перечисляет Opus 8/12/16/24/48 кГц, mono/dual и
  complexity 0–10, но не публикует RAM/CPU; поэтому 40–60 КБ и 5–10% — **[оценка]**, а не
  документальная цифра ([esp_audio_codec README](https://github.com/espressif/esp-adf-libs/blob/master/esp_audio_codec/README.md)).
- AEC: демо использует `esp_capture_new_audio_aec_src`, для S3 `channel = 4`,
  `channel_mask = 1 | 2`; комментарий: «for S3 when use ES7210 it use TDM mode second channel
  is reference data». Выход рендерится в 2 канала 16 кГц, правый канал — reference для ES8311
  ([media_sys.c:60-80](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/media_sys.c#L60-L80),
  [media_sys.c:90-120](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/media_sys.c#L90-L120)).
- Требования к IDF: `CONFIG_MBEDTLS_SSL_PROTO_DTLS`, `CONFIG_MBEDTLS_SSL_DTLS_SRTP`,
  `CONFIG_MBEDTLS_X509_CREATE_C`; демо также включает `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`
  и `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256`
  ([sdkconfig.defaults](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/sdkconfig.defaults),
  [esp_peer README, Dependencies](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/README.md)).
- `esp_peer` требует `esp_libsrtp ^1.0.0`; лицензия компонента — Espressif Modified MIT
  («for use EXCLUSIVELY with Espressif Systems products»)
  ([idf_component.yml](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/idf_component.yml),
  [LICENSE](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/LICENSE)).
- Зрелость: 426 звёзд, последний push 2026-11-03; `esp_peer` 1.5.8. В трекере есть отчёты об
  утечке internal heap ~13 КБ за цикл на 1.5.0 (#190) и ~1840 Б на 1.4.1 (#181); changelog
  1.5.1 заявляет исправление утечки DTLS re-setup
  ([#190](https://github.com/espressif/esp-webrtc-solution/issues/190),
  [#181](https://github.com/espressif/esp-webrtc-solution/issues/181),
  [CHANGELOG](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/CHANGELOG.md)).

`libpeer` (sepfy) — родитель `esp_peer`, MIT, 1562★, последний push 2026-08-23, C + BSD sockets,
Opus, пример ESP32
([libpeer](https://github.com/sepfy/libpeer)). Он проще, но не имеет готового OpenAI-демо и
ESP32-S3-оптимизаций; для продукта лучше `esp_peer`.

### 2.3 (b) Realtime API по WebSocket: точные форматы

- URL: `wss://api.openai.com/v1/realtime`; авторизация — `Authorization: Bearer <API key>`
  (или эфемерный токен), заголовок `OpenAI-Safety-Identifier` опционален
  ([API reference, Connect](https://developers.openai.com/api/reference/resources/realtime.md)).
- Вход: `input_audio_buffer.append` с base64-аудио; чанк ≤ 15 МБ; формат задаётся в
  `session.audio.input.format`
  ([Realtime conversations](https://platform.openai.com/docs/guides/realtime-conversations.md)).
- PCM: **только 24 кГц**, mono, signed 16-bit little-endian; G.711 `audio/pcmu`/`audio/pcma` —
  8 кГц, 1 байт/сэмпл
  ([API reference, Realtime Audio Config](https://developers.openai.com/api/reference/resources/realtime.md),
  [Realtime conversations](https://platform.openai.com/docs/guides/realtime-conversations.md)).
  16 кГц PCM у Realtime API нет; 16 кГц есть у GPT-Live (`session.audio.format`), но это другой
  продукт/протокол
  ([GPT-Live WebSockets](https://platform.openai.com/docs/guides/voice-websockets.md)).
- Выход: `response.output_audio.delta` с base64; формат — `session.audio.output.format` или
  per-response
  ([Realtime conversations](https://platform.openai.com/docs/guides/realtime-conversations.md)).
- VAD: `server_vad` (threshold, prefix_padding_ms, silence_duration_ms, create_response,
  interrupt_response) или `semantic_vad`; события `input_audio_buffer.speech_started` /
  `speech_stopped`; по умолчанию VAD включён
  ([VAD guide](https://platform.openai.com/docs/guides/realtime-vad.md)).
- Прерывание: на `speech_started` клиент обязан немедленно остановить проигрывание, очистить
  очередь, запомнить `audio_end_ms` и отправить `conversation.item.truncate`; сервер отменит
  ответ и пришлёт `response.done` со `status: cancelled`. `response.cancel` — ручная отмена,
  `input_audio_buffer.clear` — очистка входа
  ([Realtime conversations, Interruption and Truncation](https://platform.openai.com/docs/guides/realtime-conversations.md)).
- Полоса: PCM 24 кГц = 48 КБ/с; base64 = 64 КБ/с; плюс JSON-обёртки (~1.3 КБ на 20-мс чанк)
  → **~65–70 КБ/с в каждую сторону**, ~1.1 Мбит/с суммарно с TLS **[оценка]**. G.711 8 кГц —
  ~10.7 КБ/с base64 в каждую сторону, но узкополосный звук.
- RAM: mbedTLS при `CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN=y` держит 16 КБ in + 4 КБ out
  content buffers на соединение; `CONFIG_MBEDTLS_DYNAMIC_BUFFER` **несовместим с DTLS**, но для
  TLS-WebSocket совместим и освобождает буферы между записями
  ([IDF Kconfig:82-110](https://github.com/espressif/esp-idf/blob/v5.5/components/mbedtls/Kconfig#L82-L110)).
  `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` переносит их в PSRAM
  ([Kconfig:31](https://github.com/espressif/esp-idf/blob/v5.5/components/mbedtls/Kconfig#L31)).
- Ресемплинг: 16 кГц микрофон → 24 кГц (×3/2) и 24 кГц ответ → 16 кГц (×2/3). Для 20-мс
  кадров это 320 → 480 сэмплов и 480 → 320; polyphase FIR на 3 фазы, состояние < 2 КБ
  **[оценка]**.

### 2.4 (c) Релей на хосте

Схема: плата → (WebSocket/UDP, Opus или PCM) → телефон/ПК/сервер → WebRTC → OpenAI. Плюсы:
OpenAI-ключ и WebRTC-стек не на устройстве; можно использовать веб-аккаунт ChatGPT (как в
референсе), если хост играет роль браузера; AEC можно делать на хосте, но эхо с динамика платы
в её микрофон всё равно надо давить на плате, если микрофон и динамик рядом. Минусы: гаджет не
работает без хоста; лишний хоп и задержка; нужно писать и поддерживать второе приложение;
юридически использование веб-токена ChatGPT остаётся спорным. Релей оправдан, если (1) нужен
именно ChatGPT-аккаунт без API-оплаты, (2) на устройстве не хватает RAM под AEC+кодек, (3)
хост уже есть в продукте (например, телефон как пульт).

### 2.5 Рекомендация

**Для этой платы — вариант (b), WebSocket + PCM 24 кГц, с G.711 8 кГц как fallback.**
Причины, по фактам:

1. Внутренняя RAM: с Wi-Fi+BLE свободно ~79 КБ (min ~43 КБ), без BLE ~115 КБ
   ([memory-budget](.agents/skills/memory-budget/SKILL.md)). Нативный стек добавляет
   esp_peer (<60 КБ) + Opus + AEC 30.9 КБ + стеки, то есть **[оценка] 75–110 КБ**; WebSocket
   добавляет TLS 20–35 КБ + WS 4–8 КБ + AEC 30.9 КБ; при TLS в PSRAM это **50–60 КБ**
   internal, при TLS в internal — 80–90 КБ. Первый вариант оставляет запас под UI и фрагментацию.
2. Wi-Fi/BLE coexistence: BLE-контроллер+хост ~36 КБ и стартует только при ≥48 КБ свободных;
   нативный WebRTC с BLE, скорее всего, потребует выключать BLE на звонок. WebSocket оставляет
   BLE включённым ([memory-budget](.agents/skills/memory-budget/SKILL.md), `bt.c`).
3. Barge-in: серверный VAD + клиентский truncate дают тот же UX; WebRTC-преимущество
   (серверный output buffer/авто-truncation) важно, но не критично, если клиент аккуратно
   останавливает очередь по `speech_started`.
4. Отладка: текстовые JSON-события и `wss` проще логировать на консоли, чем DTLS/SRTP.
5. Opus не нужен: PCM 24 кГц даёт лучшее качество, чем Opus 16 кГц, и не требует
   `esp_audio_codec`/libopus (лишние лицензии и RAM).

Условие перехода на (a): после задачи 3 (AEC) измерить `mem`; если свободно ≥55 КБ internal
при включённом BLE и AEC, нативный WebRTC даст меньшую задержку и лучшую устойчивость к потерям.
Если BLE можно выключать на время звонка — (a) становится основным кандидатом.

---

## 3. Full-duplex звук и barge-in на этой плате

### 3.1 Что уже есть в прошивке

- I2S0, 16 кГц, stereo, 16 bit, ESP32-S3 master, ES7210 slave, MCLK 4.096 МГц; включён только
  MIC1, `audio_read()` возвращает mono int16
  ([audio.c:1-7](firmware/components/os/audio.c#L1-L7),
  [audio.c:29-38](firmware/components/os/audio.c#L29-L38)).
- ES7210 настроен как Philips I2S, `SDP1=0x60`, `SDP2=0x00` (SDOUT1 = ADC1/2)
  ([audio.c:118-119](firmware/components/os/audio.c#L118-L119)); MIC1 24 дБ
  ([audio.c:138-139](firmware/components/os/audio.c#L138-L139)).
- DMA: 3 дескриптора × 160 кадров = 30 мс; чтение 10-мс блоками
  ([audio.c:29-32](firmware/components/os/audio.c#L29-L32)).
- MCLK/BCLK/WS физически общие с ES8311; сервис владеет всем портом, пока работает
  ([audio.c:4-7](firmware/components/os/audio.c#L4-L7)).
- Пины: MCLK 42, BCLK 9, LRCK 45, DSDIN 8 (ESP→ES8311), ASDOUT 10 (ES7210→ESP), PA_CTRL 46
  ([board.h:56-61](firmware/components/board/include/board.h#L56-L61)).
- ES8311 на I2C 0x18, ES7210 на 0x40
  ([board.h:37-38](firmware/components/board/include/board.h#L37-L38)).
- Wake word: одна задача `voice` на core 0, prio 2, стек 4 КБ, 10-мс блоки, событие
  `OS_EVT_WAKE_WORD`; занято ~6.4 КБ internal + 42 КБ PSRAM
  ([voice.c:1-18](firmware/components/os/voice.c#L1-L18),
  [voice.c:515](firmware/components/os/voice.c#L515),
  [wakeword.md](docs/research/wakeword.md)).

### 3.2 Схема: AEC reference уже разведён

На стр. 1 схемы, блоки «Codec», «ADC», «PA&SPEAKER&MIC», есть сеть **«AEC»**: выходы ES8311
`OUTP`/`OUTN` через резисторы 2.2 кОм и RC-цепочки (47 нФ, 10 кОм, 20 кОм, 2.2 мкФ, 4.3 кОм,
100 пФ, 0.22 мкФ) заведены на дифференциальные входы ES7210 `ADC_MIC3_P` и `ADC_MIC3_N`
([схема, стр. 1](docs/hw/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf)). MIC1 и MIC2 — обычные
микрофоны; MIC3 — reference динамика; MIC4, судя по схеме, не используется.

Следствия:

- Для AEC нужен **TDM-режим ES7210 на 4 канала**, чтобы одним I2S-потоком получить MIC1 и
  MIC3. Сейчас порт в Philips stereo и читает только слот 0; `SDP2=0x00` выбирает SDOUT1 =
  ADC1/2 ([audio.c:38](firmware/components/os/audio.c#L38),
  [audio.c:118-119](firmware/components/os/audio.c#L118-L119)).
- Reference — аналоговый выход ES8311 **до** усилителя PA; громкость ES8311 (цифровая/аналоговая)
  должна входить в reference так же, как в реальный звук. Если громкость меняется после точки
  отвода, AEC получит неверный уровень — это открытый вопрос к проверке.
- Альтернатива аналоговому reference — цифровой буфер, который мы отправляем в I2S TX
  (`DSDIN`), с компенсацией задержки DAC/PA. Это точнее по уровню, но требует калибровки
  задержки; аналоговая цепь уже разведена и не требует калибровки уровня **[вывод]**.

### 3.3 AEC: варианты и цена

| Вариант | Факты | Оценка для нас |
|---|---|---|
| ESP-SR AEC (AFE) | `AEC_MODE_FD_LOW_COST`: 30.9 КБ internal + 90.0 КБ PSRAM, 6.28 мс на 32-мс кадр, 19.6% CPU; `SR_LOW_COST`: 18.8 КБ + 64 КБ, 2.29 мс, 7.2%; `VOIP_LOW_COST`: 26.9 КБ + 64.1 КБ, 4.37 мс, 27.3% | Для двустороннего разговора — `FD_LOW_COST`; 30.9 КБ internal — главный конкурент TLS. Замеры сделаны на ESP32-P4 240 МГц, на S3 CPU будет выше **[оценка +20–50%]** |
| WebRTC AEC в браузере | В референсе `echoCancellation: true` — AEC делает браузер, не OpenAI ([voice.html:1541](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1541)) | На устройстве браузера нет; сервер AEC не делает |
| Полудуплекс | Глушить микрофон, пока звучит ответ | Barge-in невозможен; только как аварийный режим |
| Наушники/внешний микрофон | Убирает акустическую обратную связь | Меняет продукт; не для встроенного динамика |

ESP-SR AEC API: `aec_create(16000, filter_length=4, mic_num=1, mode)`, кадр 32 мс (512
сэмплов), входы `mic` и `ref` — int16, выравнивание 16 байт; можно передать
`aec_config_t.caps = MALLOC_CAP_PSRAM | MALLOC_CAP_8BIT`. Режимы `SR`, `FD`, `VOIP`; для
full-duplex рекомендуется `AEC_MODE_FD_LOW_COST`
([ESP-SR AEC](https://docs.espressif.com/projects/esp-sr/en/latest/esp32s3/acoustic_echo_cancellation/README.html)).
Лицензия ESP-SR — «ESPRESSIF MIT License», использование разрешено на продуктах Espressif
([esp-sr LICENSE](https://github.com/espressif/esp-sr/blob/master/LICENSE)).

**Вывод:** AEC обязателен и должен работать на 16 кГц, 32-мс кадрами, с reference из MIC3.
Полудуплекс — только fallback при перегрузке CPU или отсутствии reference.

### 3.4 Barge-in в каждом варианте

| Транспорт | Как прерывается ответ | Что делает прошивка |
|---|---|---|
| WebSocket + Realtime API | Сервер по VAD присылает `input_audio_buffer.speech_started`, отменяет response; клиент останавливает очередь и шлёт `conversation.item.truncate` с `audio_end_ms` ([docs](https://platform.openai.com/docs/guides/realtime-conversations.md)) | Держать `played_ms` для текущего item; по событию — `i2s` mute/stop + сброс кольца; отправить truncate; ждать `response.done(status=cancelled)` |
| Нативный WebRTC | Сервер сам управляет буфером вывода и автоматически обрезает непроигранное при вмешательстве ([docs](https://platform.openai.com/docs/guides/realtime-conversations.md)) | Только остановить локальный рендер; truncate не нужен |
| Веб-проект ChatGPT | Локальный RMS-детектор + `action_request stop_speaking` ([voice.html:757-773](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L757-L773)) | Не применимо к официальному API |

Ключевое: **AEC должен давить эхо до VAD**, иначе собственный голос ассистента из динамика
вызовет `speech_started` и бесконечное самопрерывание. В референсе эту роль играет браузерный
`echoCancellation`; на нашей плате — ESP-SR AEC.

---

## 4. Авторизация, конфиг и стоимость

### 4.1 Откуда берётся ключ

- **Официальный путь:** project API key OpenAI → `POST /v1/realtime/client_secrets` →
  короткоживущий `client_secret.value` → `POST /v1/realtime/calls` (WebRTC) или
  `Authorization: Bearer <key>` на `wss://api.openai.com/v1/realtime` (WebSocket)
  ([OpenAI demo signaling](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/openai_signaling.c#L150-L185),
  [API reference](https://developers.openai.com/api/reference/resources/realtime.md)).
- **На устройстве без бэкенда:** хранить API key в NVS нельзя считать безопасным (его можно
  вычитать из flash при физическом доступе), но это практичный минимум. Эфемерный токен
  требует сервера/телефона, который знает основной ключ; это вариант (c).
- **Никогда не хардкодить ключ в прошивку.** Наше правило — NVS + Settings/console
  ([settings.c:1-20](firmware/components/os/settings.c#L1-L20),
  [os.h:256-258](firmware/components/os/include/os.h#L256-L258)).
- В `settings.c` сейчас только int32-кэш; строку ключа хранить отдельным NVS-namespace
  (`voice`, ключ `api_key`) через `nvs_set_str`, а не через `os_setting_set`. Ввод — строка
  «Ключ OpenAI» в «Настройки → Сеть» с `os_text_input(..., secret=true, ...)`; альтернатива —
  консольная команда `voice key <...>` для bring-up
  ([os.h:257-258](firmware/components/os/include/os.h#L257-L258),
  [console.c:36-80](firmware/components/os/console.c#L36-L80)).

### 4.2 Модели и цена

| Модель | Audio input | Audio cached input | Audio output | $/мин слушания | $/мин речи | $/мин диалога 50/50 |
|---|---:|---:|---:|---:|---:|---:|
| `gpt-realtime-2.1` | $32.00 / 1M | $0.40 / 1M | $64.00 / 1M | $0.0192 | $0.0768 | **$0.048** + текст/кэш |
| `gpt-realtime-2.1-mini` | $10.00 / 1M | $0.30 / 1M | $20.00 / 1M | $0.0060 | $0.0240 | **$0.015** + текст/кэш |

На странице цен на 2026-12-05 перечислены только эти две Realtime-модели; `gpt-realtime`,
`gpt-4o-realtime-preview` и `gpt-4o-mini-realtime-preview` ещё встречаются в reference/SDK,
но их актуальную цену и доступность надо проверять в аккаунте
([OpenAI pricing](https://openai.com/api/pricing/),
[API reference](https://developers.openai.com/api/reference/resources/realtime.md)).

Цены — с [OpenAI pricing](https://openai.com/api/pricing/). Токены: вход 1 токен / 100 мс
(600/мин), выход 1 токен / 50 мс (1200/мин)
([cost optimization](https://platform.openai.com/docs/guides/voice-latency-cost.md)).
Реальная минута дороже из-за повторной отправки истории и текстовых токенов; для оценки
продукта закладывать **$0.05–0.15/мин** на `gpt-realtime-2.1` и **$0.02–0.05/мин** на mini
**[оценка]**. Модели в reference: `gpt-realtime-2.1`, `gpt-realtime-2.1-mini`,
`gpt-4o-realtime-preview`, `gpt-4o-mini-realtime-preview`
([API reference](https://developers.openai.com/api/reference/resources/realtime.md)).
Espressif demo по умолчанию использует `gpt-realtime-2` и voice `alloy`
([common.h:22-23](https://github.com/espressif/esp-webrtc-solution/blob/main/solutions/openai_demo/main/common.h#L22-L23));
доступность конкретной модели надо проверять в аккаунте.

### 4.3 Юридические ограничения

- Официальный Realtime API разрешён для коммерческого продукта на условиях OpenAI Services
  Agreement / API terms; ключ и оплата — на пользователе.
- Веб-путь `chatgpt.com/realtime/wm` — недокументированный; общие Terms of Use запрещают
  reverse engineering, автоматическое извлечение данных и обход защит
  ([Terms of Use](https://openai.com/policies/terms-of-use/)). Референсный проект сам
  предупреждает «Follow OpenAI ToS» ([README](https://github.com/dyhhhhhh/chatgpt-web-voice#license--disclaimer)).
- Хранить чужой ChatGPT access_token на устройстве и давать к нему доступ третьим лицам —
  риск нарушения условий аккаунта; для продукта не рекомендуется.
- Для ЕС/РФ отдельно проверить доступность api.openai.com и оплату; это не технический, а
  организационный вопрос (открытый вопрос ниже).

---

## 5. Интеграция в наши соглашения

### 5.1 Сервис `os/assistant.c`

Новый файл `firmware/components/os/assistant.c` (+ пара `os/assistant_net.c` при желании),
задача `assistant` на core 0, prio 3, стек 8 КБ internal (в задаче есть TLS/JSON и запись
NVS только при старте; стек лучше internal, как у `wifi`/`voice`
[voice.c:515](firmware/components/os/voice.c#L515),
[wifi.c:961](firmware/components/os/wifi.c#L961)). API в `os_internal.h`:

```c
esp_err_t assistant_start(void);   /* открыть сессию, захватить микрофон */
void      assistant_stop(void);    /* закрыть сессию, вернуть микрофон wake word */
bool      assistant_running(void);
```

Состояния: `IDLE`, `CONNECTING`, `LISTENING`, `SPEAKING`, `ERROR`. Публикуем событие
`OS_EVT_ASSISTANT_STATE` (новый id в `os_event_id_t`) со `value` = состояние, `key =
"assistant"`; приложение `andromeda.c` рисует лицо по нему. Сейчас `andromeda.c` реагирует только на
`OS_EVT_VOICE_ACTIVITY` и `OS_EVT_WAKE_WORD` и закрывается через 6 с тишины
([andromeda.c:278-305](firmware/components/apps/andromeda.c#L278-L305)); в режиме звонка тишина
должна считаться только когда `state == LISTENING`, иначе долгий ответ ассистента закроет
приложение. Это правка `andromeda.c` в задаче интеграции, не в этом исследовании.

### 5.2 Микрофон: один захват, два потребителя

Самый простой и надёжный вариант — **передача владения**, а не параллельное чтение:

1. Wake word service (`voice.c`) останавливает захват: `voice_set_enabled(false)` шлёт
   `VOICE_CMD_SET`, а сервис при `!s_want` вызывает `listen_stop()` и `audio_stop()`
   ([voice.c:457-461](firmware/components/os/voice.c#L457-L461),
   [voice.c:526-545](firmware/components/os/voice.c#L526-L545)).
2. `assistant_start()` вызывает новый `audio_call_start()`: ES7210 TDM 4ch, I2S full-duplex
   (TX+RX), 16 кГц, MIC1 + MIC3(ref).
3. На время звонка wake word не слушает; barge-in делает серверный VAD. Это экономит CPU и
   избегает двух читателей одного I2S-порта.
4. `assistant_stop()` останавливает call-режим и, если `OS_SETTING_MIC=1`, возвращает
   wake word.

Параллельный вариант (один захват → ring → wake word + call) возможен, но требует диспетчера,
копирования 10-мс блоков и синхронизации; для v1 не нужен. `audio_start/stop` уже
сериализованы мьютексом, но `audio_read()` рассчитан на одного потребителя
([audio.c:74-84](firmware/components/os/audio.c#L74-L84)).

### 5.3 Динамик и полный дуплекс

- ES8311 сейчас не инициализируется в прошивке; нужно добавить `es8311_init()` по I2C 0x18:
  MCLK 4.096 МГц, 16 кГц, 16 bit, slave, DAC → `OUTP/OUTN` → PA (`GPIO46`), громкость из
  `OS_SETTING_VOLUME` (0..100) ([board.h:37](firmware/components/board/include/board.h#L37),
  [os.h:104](firmware/components/os/include/os.h#L104)).
- I2S: один канал `i2s_new_channel(&chan, &tx, &rx)`; TX и RX на общих BCLK/WS/MCLK; DMA TX
  3×160 кадров (960 Б), RX 3×160 кадров × 4 слота (3.84 КБ) — internal, DMA не умеет PSRAM
  ([memory-budget](.agents/skills/memory-budget/SKILL.md)).
- Кольцо воспроизведения: 24 кГц → 16 кГц после ресемплера; 500 мс = 16 КБ; 2 с = 64 КБ,
  PSRAM. Jitter buffer 300–500 мс.
- Микрофонное кольцо: 20-мс кадры 24 кГц = 960 Б; 100 мс = 4.8 КБ, PSRAM.
- Микширования нет: во время ответа микрофон только слушает VAD/AEC; музыка/тон не
  смешиваются.

### 5.4 События для лица

| Событие | Когда | Реакция `andromeda.c` |
|---|---|---|
| `OS_EVT_ASSISTANT_STATE = CONNECTING` | старт сессии | глаза прищурить, пульс |
| `LISTENING` | `session.created` / `speech_stopped` | глаза открыты, рот нейтральный |
| `SPEAKING` | первый `response.output_audio.delta` | рот/глаза анимировать от RMS выхода |
| `ERROR` | `error`/обрыв/TLS | красная вспышка, текст на консоли |
| `OS_EVT_VOICE_ACTIVITY` | локальный RMS или серверный `speech_started` | сброс 6-с таймера, «проснулся» |

Публиковать события можно из задачи assistant через `os_publish()`; доставка — на UI-задаче
([os.h:80-92](firmware/components/os/include/os.h#L80-L92)).

### 5.5 Память: таблица

| Буфер/узел | Где | Размер | Источник |
|---|---|---:|---|
| I2S RX DMA (4 ch TDM, 3×160) | internal | 3.84 КБ | расчёт по `audio.c:30-32`, TDM 4×16 бит |
| I2S TX DMA (3×160) | internal | 0.96 КБ | расчёт |
| AEC `FD_LOW_COST` | internal + PSRAM | 30.9 КБ + 90 КБ | ESP-SR AEC |
| TLS content buffers (16+4 КБ) | internal или PSRAM | 20 КБ | IDF Kconfig |
| TLS context/handshake | internal/PSRAM | ~10–15 КБ **[оценка]** | — |
| `esp_websocket_client` | internal | 4–8 КБ | настройка `buffer_size` |
| JSON/base64 scratch | internal | ~8 КБ **[оценка]** | cJSON + 1.3 КБ событие |
| Resampler state | internal | <2 КБ **[оценка]** | 3-фазный FIR |
| PCM ring out (2 с, 16 кГц) | PSRAM | 64 КБ | расчёт |
| PCM ring in (100 мс, 24 кГц) | PSRAM | 4.8 КБ | расчёт |
| Задача assistant | internal | 8 КБ стек | по аналогии `wifi` |
| **Итого internal, WebSocket** | | **~50–60 КБ** (TLS в PSRAM) / **~80–90 КБ** (TLS internal) | сумма |
| **Итого internal, WebRTC** | | **~75–110 КБ** | esp_peer <60 + AEC 30.9 + Opus + стеки |

При свободных ~79 КБ с BLE (min 43 КБ) WebSocket проходит только если TLS вынесен в PSRAM
(`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`) или включён `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`
(последний допустим для TLS, но не для DTLS); с TLS в internal сумма ~80–90 КБ не влезает.
WebRTC не влезает в оба случая без отключения BLE
([memory-budget](.agents/skills/memory-budget/SKILL.md),
[Kconfig:31,100-110](https://github.com/espressif/esp-idf/blob/v5.5/components/mbedtls/Kconfig#L31)). При BLE off (~115 КБ) проходят оба,
но WebRTC всё равно требует PSRAM для буферов и mbedTLS.

### 5.6 CPU

- AEC `FD_LOW_COST`: 6.28 мс на 32-мс кадр = 19.6% одного ядра ESP32-P4 240 МГц; на S3
  **[оценка 25–35%]**.
- Resampling + base64 + JSON **[оценка 4–8%]** одного ядра.
- TLS/сеть: шифрование ~1.1 Мбит/с, AES ускоритель S3 — **[оценка 3–5%]**.
- Итого core 0: **~35–45%**; главный UI-поток на core 1 (`UI_CORE 1`), а helper `ui2`,
  `voice` и `console` — на core 0 (`HELPER_CORE 0`) [frame.c:29-30](firmware/components/os/frame.c#L29-L30),
  [frame.c:388-395](firmware/components/os/frame.c#L388-L395),
  [voice.c:515](firmware/components/os/voice.c#L515). `wifi_task` создаётся без привязки
  ([wifi.c:961](firmware/components/os/wifi.c#L961)), поэтому её всплески могут попасть на
  любое ядро; AEC надо запускать на core 0 с приоритетом ниже Wi-Fi (prio 2–3) и не
  блокировать дольше 6 мс.

---

## 6. План внедрения

Каждый шаг — отдельная задача кодинг-агенту; приёмка выполняется на плате через консоль/логи.

### Шаг 1. Воспроизведение: ES8311 + тон/WAV

- Файлы: `os/es8311.c/h`, `os/audio.c` (TX), `os/console.c` (команды), `os/CMakeLists.txt`.
- Сделать: init ES8311 (I2C 0x18), PA `GPIO46`, I2S TX 16 кГц/16 бит, кольцо 2 с в PSRAM;
  команды `audio tone <hz> <sec>`, `audio wav <path>`; громкость из `OS_SETTING_VOLUME`.
- Приёмка: `audio tone 1000 2` — слышен тон, в логе `tx underrun=0`, `mem` internal не
  просел больше чем на 8 КБ; WAV с SD играет без хрипа.

### Шаг 2. Full-duplex TDM: MIC1 + MIC3(ref)

- Файлы: `os/audio.c`, `os/audio.h`, `os/console.c`.
- Сделать: `audio_call_start()` с `i2s_new_channel(&chan,&tx,&rx)`, ES7210 TDM 4ch
  (`SDP1/SDP2`), `audio_call_read(mic,ref,n)`; dump 5 с в WAV на SD.
- Приёмка: `audio dump 5` даёт 2 WAV; при тоне 1 кГц в динамике ref-канал показывает тот же
  тон, MIC1 — эхо на 20–30 дБ ниже; переключение TX/RX не рвёт поток.

### Шаг 3. AEC + barge-in детектор

- Файлы: `os/aec.c/h`, `os/audio.c`, `os/CMakeLists.txt` (esp-sr).
- Сделать: `AEC_MODE_FD_LOW_COST`, 32-мс кадры, `aec_process(mic,ref,out)`, метрика ERLE;
  событие `OS_EVT_VOICE_ACTIVITY` из очищенного сигнала.
- Приёмка: тон 1 кГц 70 дБ в динамике, MIC1 — ERLE ≥ 20 дБ **[цель]**, ложных
  `speech_started` нет; фраза «Андромеда» во время тона детектируется; `mem` фиксирует
  internal free ≥ 45 КБ.

### Шаг 4. Сетевой leg: WebSocket + ключ из NVS

- Файлы: `os/assistant.c`, `os/assistant_net.c`, `os/settings.c`/NVS, `os/console.c`.
- Сделать: `wss://api.openai.com/v1/realtime`, `session.update` (model, voice, PCM 24k,
  server_vad), поток тишины 20 мс, приём приветствия; команда `voice key`, `voice connect`.
- Приёмка: лог `session.created`, `session.updated`; ответа аудио-дельты приходят; 60 с без
  reconnect; `mem` internal ≥ 40 КБ; ключ не виден в логе.

### Шаг 5. Полный сеанс: 16↔24 кГц, очередь, состояние

- Файлы: `os/assistant.c`, `os/resample.c/h`, `apps/andromeda.c`.
- Сделать: mic 16k→24k, append; output 24k→16k, ring, I2S; состояния и события; таймер
  тишины только в `LISTENING`.
- Приёмка: вопрос голосом → слышен ответ; 3 реплики подряд; задержка первого аудио
  < 1.5 с **[цель]**; лицо меняет состояние; приложение не закрывается во время ответа.

### Шаг 6. Barge-in

- Файлы: `os/assistant.c`.
- Сделать: на `input_audio_buffer.speech_started` — mute/stop I2S, сброс ring, подсчёт
  `played_ms`, `conversation.item.truncate`, ждать `response.done(cancelled)`; лог.
- Приёмка: во время ответа сказать «стоп» — звук обрывается < 100 мс, в логе
  `speech_started → truncate → response.done cancelled`, следующий ответ корректен; без AEC
  тест повторяем и фиксируем ложные срабатывания (документируем).

### Шаг 7. Настройки и стоимость

- Файлы: `apps/settings.c`, `os/assistant.c`, `os/console.c`.
- Сделать: строка «Голосовой ассистент» с вводом ключа (secret), выбор модели/голоса,
  счётчик минут/оценка $, предупреждение при > N минут.
- Приёмка: ключ сохраняется после reboot, маскируется; `voice cost` печатает минуты и
  оценку; очистка ключа работает.

### Шаг 8. (Опционально) Spike нативного WebRTC

- Собрать `solutions/openai_demo` под нашу плату (board manager или свои пины), замерить
  `mem`/CPU/латентность; решить, переходить ли на (a).
- Приёмка: 5-минутный звонок, internal free ≥ 20 КБ, отсутствие утечки за 3 цикла
  connect/disconnect (проверка #190).

---

## 7. Итог

**Путь:** `docs/research/chatgpt-voice.md`.

**Рекомендуемая архитектура (5 строк):**

1. Официальный OpenAI Realtime API `gpt-realtime-2.1` (fallback mini) по `wss://api.openai.com/v1/realtime`, PCM 24 кГц.
2. `os/assistant.c` — задача на core 0; старт из `andromeda.c`, стоп по закрытию/тишине; ключ в NVS.
3. Микрофон: wake word отдаёт владение, ES7210 TDM 4ch (MIC1 + MIC3 reference), ESP-SR AEC `FD_LOW_COST`.
4. Вход 16→24 кГц и `input_audio_buffer.append`; выход 24→16 кГц в ES8311/I2S TX, громкость из `OS_SETTING_VOLUME`.
5. Barge-in: серверный `server_vad` → `speech_started` → стоп очереди + `conversation.item.truncate`; события `CONNECTING/LISTENING/SPEAKING/ERROR` в лицо.

**Память/CPU [оценка]:** internal 50–60 КБ (WebSocket, TLS в PSRAM) или 80–90 КБ (TLS в internal),
PSRAM ~190–235 КБ (AEC 90 + кольца 65–70 + TLS 30–35),
CPU core 0 35–45%, первый звук 0.8–1.5 с на хорошем Wi-Fi.

**Что должен предоставить пользователь:** платный OpenAI API key с доступом к Realtime
(и оплату), решение по модели (2.1 vs mini), решение по сетевому доступу (прямой IP или прокси) и согласие на
хранение ключа в NVS устройства.

**Юридические оговорки:** веб-путь ChatGPT (`/realtime/wm`, токен веб-сессии) не
поддерживается OpenAI и подпадает под запреты reverse engineering/автоматического извлечения
данных/обхода защит; для продукта использовать только официальный Realtime API. Референсный
проект — MIT, но его юридическая модель не переносится на продукт.

**Открытые вопросы:**

1. Точная TDM-конфигурация ES7210 для 4 каналов и номер слота MIC3; проверить на осциллографе/дампе.
2. Зависит ли аналоговый AEC-reference от громкости ES8311 (точка отвода до/после регулятора) и какова задержка DAC→PA→ADC.
3. Реальный запас internal RAM после TLS+AEC при включённом BLE; измерить `tools/console.py mem`.
4. Доступность `gpt-realtime-2.1` и оплата из региона пользователя; нужен ли прокси.
5. Стоит ли тратить 90 КБ PSRAM и 30.9 КБ internal на `FD_LOW_COST` или начать с `SR_LOW_COST` (18.8 КБ) и проверить, хватает ли для barge-in.

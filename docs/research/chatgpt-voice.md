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

---

## 8. Бесплатный голосовой режим ChatGPT (free) с устройства

**Границы раздела.** Ниже — путь через веб-сессию ChatGPT (`chatgpt.com/realtime/wm`), без
API-ключа и оплаты за минуты, с бесплатным аккаунтом. Это не официальный Realtime API:
endpoint недокументирован, а пользователь принял риск нарушения ToS для личного домашнего
использования. Для продукта рекомендация §2.5 (официальный Realtime API) остаётся в силе.

### 8.1 Что обещает gptlives.com и что на самом деле говорит OpenAI

[gptlives.com/gpt-live-free](https://gptlives.com/gpt-live-free/) — **сторонний
сайт-агрегатор, не OpenAI**. Он утверждает: Free Voice работает на «GPT-Live-1 mini»,
«обычно до двух часов в день», это обычный consumer Voice на web/mobile, API-кредитов не
даёт. Проверка по официальным источникам на 2026-12-05:

| Утверждение gptlives | Что говорит OpenAI | Источник |
|---|---|---|
| Free = **GPT-Live-1 mini**, до **2 ч/день** | Free = «**Limited access to GPT-Live-1.1 Quip**. Limits may change». Числа 2 ч для Free в актуальной таблице нет; есть только «limited» и сноска «subject to abuse guardrails» | [OpenAI Voice FAQ](https://help.openai.com/en/articles/20001274-chatgpt-voice), раздел Usage limits |
| Free — consumer Voice на web/mobile | Да: Voice in Chat доступен на web, iOS, Android; в web — кнопка **Start Voice** в поле ввода | [OpenAI Voice FAQ](https://help.openai.com/en/articles/20001274-chatgpt-voice), Availability / On web |
| Full duplex | Да, но это говорит не gptlives, а OpenAI: «Live can listen and speak at the same time, so you can interrupt or continue speaking while ChatGPT is responding» | [OpenAI Voice FAQ](https://help.openai.com/en/articles/20001274-chatgpt-voice), FAQ «Can I speak while ChatGPT is talking?» |
| Free = $0, API отдельно | Да: Free $0; `gpt-live-1` — отдельный API-продукт, Free API tier не поддерживается | [ChatGPT pricing](https://openai.com/chatgpt/pricing/), [gpt-live-1 model page](https://developers.openai.com/api/docs/models/gpt-live-1) |
| «mini» — актуальное имя | Нет: сам gptlives пишет, что после rollout 15.10.2026 Free и Go маппятся на **GPT-Live-1.1 Quip**, «a different name and a smaller model than the mini label above», и просит «do not treat its old plan mapping as current» | [gptlives.com/gpt-live-free](https://gptlives.com/gpt-live-free/) |

**Вывод о доверии.** Страница датирована 2026-09-19, ссылается на старую Voice FAQ
(`help.openai.com/en/articles/8400625-voice-mode-faq`, сейчас редиректит на 20001274) и сама
себе противоречит: сначала «Free Voice using GPT-Live-1 mini … up to two hours per day», потом
«no claim that Free runs … an unverified “mini” model». Это SEO-агрегатор, а не источник
истины; для продукта использовать только официальную таблицу лимитов. Актуальная таблица:
Free — limited Quip; Go — 3 ч Quip; Plus — 3 ч GPT-Live-1.1; Pro $100 — 15 ч; Pro $200 —
unlimited; Business — 3 ч плюс 1.25 кредита/мин
([Voice FAQ](https://help.openai.com/en/articles/20001274-chatgpt-voice)).

**Откуда могла взяться «2 часа».** В протоколе `usage_update` сервер отдаёт
`session_remaining_s` и `audio_remaining_s`; в замере seneca на живом аккаунте было
`audio ≈ 15 h`, а **cap одной сессии ≈ 2 h (7170 s)**
([phase0.md:19](https://github.com/IchoTolotos/seneca-speaker/blob/main/docs/phase0.md#L19)).
Это лимит длительности одного звонка, а не доказанный дневной лимит Free. LILO отдельно
пишет «around two hours a day on a free account»
([lilo protocol:125](https://github.com/swappcloud/lilo/blob/main/docs/chatgpt-voice-protocol.md#L125)),
но это наблюдение проекта, не опубликованное правило OpenAI.

**Какая модель реально отвечает.** Клиент её не выбирает: в `session` JSON поля
`requested_default_model`, `model_slug`, `model_slug_advanced` пустые, `backend_reasoning_effort`
— лишь подсказка; сервер берёт модель по плану аккаунта
([voice_service.py:138-157](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L138-L157),
[session_json.c](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/src/session_json.c#L20-L36)).
На Free это GPT-Live-1.1 Quip; принудительно переключить на Plus-модель через этот endpoint
нельзя.

### 8.2 Что именно должен сделать не-браузерный клиент сегодня

Ниже — последовательность, снятая с четырёх независимых реализаций: reference
`chatgpt-web-voice`, ESP32-прошивка `seneca-speaker`, SDK `login-with-chatgpt` и протокол
`btw-live`. Все они ходят в один и тот же `POST /realtime/wm?dcid=0`.

#### Шаг 0. Аккаунт и сессия

Нужен обычный бесплатный аккаунт ChatGPT, залогиненный в браузере в **поддерживаемой
стране** (см. §8.3). API-ключ не нужен. Нужна web-сессия: cookie
`__Secure-next-auth.session-token.0` (и `.1`, если сессия разбита на чанки) плюс стабильный
`oai-did`/`oai-device-id`
([seneca README:10-11](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L10-L11),
[seneca relay:86](https://github.com/IchoTolotos/seneca-speaker/blob/main/relay/README.md#L86)).

#### Шаг 1. Получить `accessToken`

`GET https://chatgpt.com/api/auth/session` с заголовками `Cookie`, `Accept:
application/json`, `OAI-Device-Id`, `Origin`, `Referer`, `Accept-Language`, браузерным
`User-Agent`
([chatgpt_auth.c:164-169](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/main/chatgpt_auth.c#L164-L169),
[voice.html](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html)).
Ответ — JSON с `accessToken` (JWT), `expires`, `user.email`
([login-with-chatgpt realtime.ts:198-211](https://github.com/opencoredev/login-with-chatgpt/blob/main/packages/core/src/realtime.ts#L198-L211)).
`expires` — срок сессии (ISO-строка), а не TTL токена; TTL `accessToken` смотреть в его
JWT-claim `exp` (seneca парсит его без проверки подписи:
[jwt.c:46-58](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/src/jwt.c#L46-L58)).

Важные свойства:

- **Cookie ротируется на каждом вызове.** Новое значение надо сохранить до использования
  токена; OpenAI считает старый session-token одноразовым, повторный запрос с ним даёт
  анонимную сессию
  ([bootstrap.go:207-212](https://github.com/aurora-develop/aurora/blob/main/internal/bootstrap/bootstrap.go#L207-L212)).
  seneca пишет cookie в NVS A/B-слотами с CRC и восстанавливается после reboot
  ([seneca README:10-11](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L10-L11)).
- **`accessToken` — короткоживущий JWT.** Точный TTL OpenAI не публикует; seneca обновляет
  его, когда до `exp` осталось < 24 ч, и не чаще раза в час, а для звонка требует ≥ 300 с
  запаса ([session_fsm.c:14-17](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/src/session_fsm.c#L14-L17)).
  LILO называет его «short-lived JWT» и обновляет через HTTPS, используя сохранённую cookie
  ([lilo:116](https://github.com/swappcloud/lilo/blob/main/docs/chatgpt-voice-protocol.md#L116)).
  Практический вывод: **не вшивать токен в прошивку и не считать его долгоживущим**.
- 200 без `accessToken`/`user.email` = сессия мертва, нужен повторный логин
  ([seneca README](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/README.md#L85-L90)).

#### Шаг 2. Собрать SDP offer

Клиент — **offerer и controlling ICE agent**; ChatGPT — answerer. Минимальный offer:

- одна audio m-line: `opus/48000/2`, `sendrecv`, `rtcp-mux`;
- application m-line: SCTP/DataChannel (`webrtc-datachannel`, `a=sctp-port:5000`);
- `a=group:BUNDLE ...`, `bundlePolicy: max-bundle`;
- `a=setup:active` в offer, чтобы устройство было DTLS/SCTP-клиентом и получило чётный
  stream id 0;
- опционально inert `sendonly` video m-line: `login-with-chatgpt` пишет, что наблюдаемый
  handshake «expects that SDP m-line»
  ([realtime-voice.mdx:337-340](https://github.com/opencoredev/login-with-chatgpt/blob/main/docs/content/docs/guides/realtime-voice.mdx#L337-L340)),
  а seneca в ежедневной работе использует **audio + application без video**
  ([seneca README:91-101](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L91-L101)).
  Это расхождение наблюдений: безопасный вариант для релея — добавить inert video
  transceiver, для экономии — проверить без него.

Схема (не дословный дамп):

```text
v=0
o=- <id> <ver> IN IP4 0.0.0.0
s=-
t=0 0
a=group:BUNDLE 0 1
a=msid-semantic: WMS
m=audio 9 UDP/TLS/RTP/SAVPF 111
a=mid:0
a=sendrecv
a=rtcp-mux
a=ice-ufrag:<ufrag>
a=ice-pwd:<pwd>
a=fingerprint:sha-256 <DTLS>
a=setup:active
a=rtpmap:111 opus/48000/2
a=fmtp:111 minptime=10;useinbandfec=1
m=application 9 UDP/DTLS/SCTP webrtc-datachannel
a=mid:1
a=sctp-port:5000
a=max-message-size:262144
```

Ответ сервера — `200`/`201`, `Content-Type: text/plain`, тело начинается с `v=0`; иначе
ошибка ([voice_service.py:241-246](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L241-L246)).
В answer, по HAR-записи: `a=ice-lite`; audio mid 0 — Opus (+ PCMU/PCMA), `sendrecv`, SSRC
cname `realtimeapi`; video mid 1 — H.264 `recvonly`; application mid 2 — SCTP; ICE host
candidates на диапазонах Azure, порты **3478/UDP** и **443/TCP passive**
([btw-live PROTOCOL:71-75](https://github.com/Warexpor/btw-live/blob/master/re/PROTOCOL.md#L71-L75)).

#### Шаг 3. Отправить offer на `/realtime/wm`

`POST https://chatgpt.com/realtime/wm?dcid=0`, `multipart/form-data`, два поля:

- `sdp` — offer, CRLF, trailing newline, начинается с `v=0`;
- `session` — JSON (пример ниже).

Минимальный `session` (reference; seneca добавляет `conversation_id`, `chat_mode`,
`backend_reasoning_effort`):

```json
{
  "backend_reasoning_effort": "instant",
  "language_code": "auto",
  "requested_default_model": "",
  "voice": "cove",
  "voice_session_id": "<UUID>",
  "voice_status_request_id": "<тот же UUID>",
  "timezone_offset_min": -180,
  "timezone": "Europe/Moscow",
  "voice_mode": "wingman",
  "model_slug": "",
  "model_slug_advanced": "",
  "client_tools": [],
  "history_and_training_disabled": false,
  "conversation_mode": { "kind": "primary_assistant" },
  "enable_message_streaming": true
}
```

Источники: [voice_service.py:138-157](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L138-L157),
[session_json.c](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/src/session_json.c#L20-L36).
`voice_session_id` — новая UUID на каждый звонок; `conversation_id` (если есть) переносит
разговор в тот же чат
([btw-live PROTOCOL:78-92](https://github.com/Warexpor/btw-live/blob/master/re/PROTOCOL.md),
[seneca README](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/README.md#L45-L55)).
`client_tools` на `/wm` принимает только зарезервированные device-tool ID (`timer`,
`stopwatch`, `precise_location`, `led`); произвольные функции отклоняются
([realtime-voice.mdx:22-28](https://github.com/opencoredev/login-with-chatgpt/blob/main/docs/content/docs/guides/realtime-voice.mdx#L22-L28)).

Заголовки, которые отправляют рабочие реализации:

| Заголовок | Значение | Обязательность |
|---|---|---|
| `Authorization` | `Bearer <accessToken>` | **да**; без него 401 `missing_authorization` |
| `Content-Type` | `multipart/form-data; boundary=...` | да |
| `Accept` | `application/sdp` | желательно |
| `OAI-Device-Id` | стабильный UUID (совпадает с `oai-did` cookie) | да |
| `OAI-Session-Id` | UUID вкладки/звонка | да у seneca/btw; reference не шлёт |
| `OAI-Language` | `ru-RU`/`en-US` | да |
| `OAI-Client-Version` | git-hash сборки веб-клиента | да |
| `OAI-Client-Build-Number` | число сборки | да |
| `X-OpenAI-Target-Path` / `-Route` | `/realtime/wm` | да у seneca/btw |
| `chatgpt-account-id` | id аккаунта из JWT/сессии | опционально; reference не шлёт |
| `Origin` / `Referer` | `https://chatgpt.com` / `https://chatgpt.com/` | да |
| `User-Agent` | браузерный | да |

Сводка: [voice_service.py:160-171](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/app/voice_service.py#L160-L171),
[chatgpt_wm.c:87-100](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/main/chatgpt_wm.c#L87-L100),
[btw-live PROTOCOL:33-45](https://github.com/Warexpor/btw-live/blob/master/re/PROTOCOL.md#L33-L45).
`chatgpt-account-id` и `OAI-Session-Id`, вероятно, не обязательны (reference работает без
первого и с произвольным device id), но отправлять все поля безопаснее **[вывод]**.

#### Шаг 4. ICE, DTLS, SCTP, звук

- **ICE:** клиент controlling; в рабочем seneca — **без STUN/TURN, только host candidates,
  UDP**; answer ICE-lite содержит публичные host candidates, и сервер узнаёт наш NAT-mapping
  как prflx-candidate
  ([seneca README:93-94](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L93-L94)).
  Reference в браузере использует только Google STUN (`stun.l.google.com:19302`,
  `stun4`), TURN не настраивает
  ([voice.html:1611-1617](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1611-L1617)).
  TURN не обязателен, но и не запрещён: ICE-серверы выбирает клиент, а relay-candidate просто
  попадает в offer (см. §8.5).
- **DTLS:** стандартный DTLS-SRTP; seneca переписывает offer в `a=setup:active`, чтобы быть
  SCTP-клиентом и получить чётный stream 0
  ([seneca README:95](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L95)).
- **SCTP/DataChannel:** сервер использует **только stream 0**; DCEP OPEN он игнорирует, но
  события идут уже через ~77 мс после DTLS. Отправка на нечётный stream сбрасывает
  ассоциацию, поэтому слать только в 0. Сервер также открывает stream 2 — его надо
  игнорировать
  ([seneca README:96](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L96),
  [seneca README:192](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L192)).
- **Кодек:** в SDP `opus/48000/2` (RTP clock 48 кГц, до 2 каналов). Устройство может
  кодировать **Opus 16 кГц mono, 24 кбит/с** — seneca так и делает; SDP всё равно говорит
  48k/2, а входящий 48k/2 декодируется и ресемплится в 16k mono
  ([seneca README:99](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L99)).
  То есть **ресемплинг 16→48 на uplink не нужен**; ресемплинг только на downlink 48→16.
  PCMU/PCMA в answer — fallback, браузер/устройство выбирают Opus.
- **Задержка:** браузерный seneca-подобный путь подключается за ~4.9 с (Safari, phase0);
  первый звук зависит от сети и сервера.

#### Шаг 5. DataChannel `oai-events`

Канал: negotiated, **id 0**, label `oai-events` (reference) или пустой label (HAR btw);
важен id, не label
([voice.html:1620](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1620),
[btw-live PROTOCOL:107](https://github.com/Warexpor/btw-live/blob/master/re/PROTOCOL.md#L107)).
Каждое сообщение — конверт:

```json
{ "type": "data_message", "data": "<JSON-строка>" }
```

Внутри:

| Направление | Тип | Смысл |
|---|---|---|
| сервер → клиент | `state_update` | `payload.new_state`: `listening` / `speaking` / `responding` / `idle` |
| сервер → клиент | `chat_message_delta` | субтитры/текст по мере речи; `direction:"out"` — ассистент |
| сервер → клиент | `relay_message` | целое сообщение (текст/картинка) |
| сервер → клиент | `usage_update` | `session_remaining_s`, `audio_remaining_s`, `hang_up`, `reconnect` |
| сервер → клиент | `goodbye`, `close_ready`, `close_request` | завершение звонка |
| сервер → клиент | `spawn_update` | фоновая работа/поиск |
| клиент → сервер | `action_request` | `{"action":"stop_speaking"}` — barge-in; также `start_listening`, `stop_listening`, `resume_listening` |
| клиент → сервер | `relay_message` | отправить текст в разговор |

Источники: [voice.html:1640-1668](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L1640-L1668),
[seneca README:48-70](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/components/speaker_core/README.md#L48-L70),
[lilo:67-78](https://github.com/swappcloud/lilo/blob/main/docs/chatgpt-voice-protocol.md#L67-L78).

**Barge-in и конец реплики.** Явного `input_audio_buffer.commit`/`response.cancel` здесь нет.
Сервер сам сегментирует речь по VAD и присылает `state_update`. Клиент должен **локально**
детектировать речь пользователя во время ответа (RMS микрофона после AEC) и отправить
`action_request stop_speaking`, затем приглушить/очистить очередь воспроизведения. Так
делают reference (RMS-калибровка + hold) и seneca (sustained speech + BOOT)
([voice.html:757-790](https://github.com/dyhhhhhh/chatgpt-web-voice/blob/main/static/voice.html#L757-L790),
[seneca README:35-36](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L35-L36)).
Для push-to-talk можно явно слать `start_listening`/`stop_listening`
([login-with-chatgpt realtime-voice.mdx:333-336](https://github.com/opencoredev/login-with-chatgpt/blob/main/docs/content/docs/guides/realtime-voice.mdx#L333-L336)).

#### Анти-бот: что из этого нужно именно голосовому endpoint

| Механизм | Нужен `/realtime/wm`? | Доказательство |
|---|---|---|
| `accessToken` из `/api/auth/session` | **да** | все реализации; без него 401 |
| session cookie | **да**, чтобы получить токен | seneca, lilo, btw |
| `oai-device-id`, `oai-session-id`, client version/build | **да/желательно** | seneca, btw, reference |
| `/sentinel/chat-requirements` + proof-of-work | **нет** | ни reference, ни seneca, ни lilo, ни btw не шлют `openai-sentinel-token`; seneca в ежедневной работе |
| Cloudflare Turnstile (`dx`, JS-VM) | **нет** | то же; Turnstile нужен текстовому `/backend-api/f/conversation`, не `/wm` |
| `cf_clearance` cookie | **нет как обязательное** | рабочие клиенты его не передают; проходит TLS-фингерпринт |
| браузерный TLS/HTTP-фингерпринт | **да, на edge** | ESP32 напрямую получает challenge; см. ниже |
| `X-OpenAI-Target-Path/Route` | да у seneca/btw | `chatgpt_wm.c:96-97` |

**Cloudflare — главный барьер, а не криптография.** `chatgpt.com` стоит за Cloudflare;
нативный TLS-клиент ESP32 получает `cf-mitigated: challenge`, поэтому seneca вынесла
`/api/auth/session` и `/realtime/wm` на домашний relay, а медиа оставила напрямую
([seneca Kconfig:32-37](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/main/Kconfig.projbuild#L32-L37),
[seneca relay:1-16](https://github.com/IchoTolotos/seneca-speaker/blob/main/relay/README.md#L1-L16)).
LILO: «plain Rust HTTP client gets fingerprinted and refused (403)», поэтому offer отправляет
скрытое окно chatgpt.com с браузерными cookie и Cloudflare clearance
([lilo:29-30](https://github.com/swappcloud/lilo/blob/main/docs/chatgpt-voice-protocol.md#L29-L30)).
btw-live: «same cookies get CF 403 from Python; need browser/CDP TLS context or full CF
clearance» ([btw-live PROTOCOL:105](https://github.com/Warexpor/btw-live/blob/master/re/PROTOCOL.md#L105)).
При этом HTTP/1.1 с домашнего IP и Node `fetch` с GitHub Actions (Azure, US) проходят;
workerd/curl по HTTP/2 — нет
([phase0.md:11-13](https://github.com/IchoTolotos/seneca-speaker/blob/main/docs/phase0.md#L11-L13)).
То есть блокировка зависит от TLS/HTTP-фингерпринта и IP-репутации, а не от страны сама по
себе.

`cf_clearance`, если он всё-таки нужен, живёт **15–30 минут** и требует браузерного JS;
aurora обновляет его отдельным bootstrap-запросом к `/`, `/api/auth/session`,
`/cdn-cgi/trace` ([cookie_bootstrap.go:14-23](https://github.com/aurora-develop/aurora/blob/main/internal/chatgpt/cookie_bootstrap.go#L14-L23)).
На ESP32 это не решается: challenge — JS/браузерный, а не арифметика.

#### Proof-of-work: алгоритм и цена (для текстового пути, не для голоса)

Текстовый `/backend-api/f/conversation` требует заголовок `openai-sentinel-token` с
`{p,t,c,id,flow}`; `p` — requirements-token `gAAAAAC<base64(JSON)>~S`, `t` — Turnstile, `c` —
sentinel-token с `/sentinel/req`
([prooftoken.go:334-352](https://github.com/aurora-develop/aurora/blob/main/internal/prooftoken/prooftoken.go#L334-L352)).
PoW в актуальном SDK (образец 2026-06) — **FNV-1a 32-bit**, не SHA3:

1. Взять 25-элементный fingerprint-config, `config[3] = nonce`, `config[9] = elapsed_ms`.
2. `base64(JSON.stringify(config))`.
3. `hash = FNV1a(seed + base64)`, сравнить первые `len(difficulty)` hex-символов с
   `difficulty` (лексикографически).
4. Повторять до 500 000 раз; при успехе — `gAAAAAB<base64>~S`.

Источник: [prooftoken.go:258-285](https://github.com/aurora-develop/aurora/blob/main/internal/prooftoken/prooftoken.go#L258-L285),
FNV-1a — [prooftoken.go:127-140](https://github.com/aurora-develop/aurora/blob/main/internal/prooftoken/prooftoken.go#L127-L140).
Старый g4f использовал SHA3-512 по `seed + base64` и до 100 000 итераций
([proofofwork.py:1-40](https://github.com/xtekky/gpt4free/blob/main/g4f/Provider/openai/proofofwork.py#L1-L40)) —
это уже неактуально; алгоритм меняется вместе с SDK, поэтому устройству пришлось бы
догонять изменения.

**Цена на ESP32-S3 [оценка].** Одна итерация — JSON ~600–800 Б + base64 + FNV по ~700–900 Б:
порядка 50–150 мкс на 240 МГц (JSON/base64 дороже самого хеша). При difficulty 3 hex-символа
ожидание ~4 тыс. итераций → 0,2–0,6 с; при 4 → ~65 тыс. → 3–10 с; худший случай 500 тыс. →
25–75 с. Это не смертельно, но бессмысленно: голосовому endpoint PoW не нужен. Turnstile же
требует исполнить обфусцированный JS в виртуальной машине — aurora реализует её на Go
тысячами строк
([turnstile.go](https://github.com/aurora-develop/aurora/blob/main/internal/turnstile/turnstile.go)),
на ESP32 это нецелесообразно.

**Итог по PoW:** FNV-PoW устройство посчитать **может** (секунды, не минуты), Turnstile —
**нет** (нужен JS-движок и браузерная среда). Но для `/realtime/wm` **ни то, ни другое не
требуется**; helper нужен только если когда-нибудь понадобится текстовый
`/backend-api/f/conversation`.

### 8.3 Регион: доступен ли chatgpt.com без VPN

Борт получает `403 unsupported_country_region_territory` от `api.openai.com`. Официальная
страница перечисляет страны, где поддерживается **ChatGPT на web и mobile, а также API**;
если страны нет в списке, сервис не поддерживается
([OpenAI supported countries](https://help.openai.com/en/articles/7947663-chatgpt-and-openai-api-supported-countries-and-territories)).
России и Беларуси в списке нет; там же сказано: «Accessing or offering access to our services
outside of the countries and territories listed below may result in your account being blocked
or suspended». Значит:

- **`chatgpt.com` web voice гео-блокируется так же, как API.** Отдельного «веб-исключения»
  нет; 403 от API — достаточный признак, что и web-сессия из этого региона не откроется.
- **VPN-роутер сам по себе не решает.** Он даёт «поддерживаемый» IP, но Cloudflare
  по-прежнему челленджит TLS-фингерпринт ESP32; нужен relay с браузерным TLS или relay,
  терминирующий медиа.
- **Egress relay должен быть в поддерживаемой стране.** Домашний ПК/VPS в RU не подойдёт,
  даже если он «видит» OpenAI; нужен VPS в поддерживаемой стране (или домашний ПК,
  подключённый к такому VPN, но тогда relay всё равно нужен).
- **Что гнать через relay:** минимум — HTTPS auth + SDP (единицы КБ на звонок, плюс
  обновление cookie раз в сутки). Медиа — UDP WebRTC; если прямой UDP до Azure из региона
  работает, его можно не гнать. Если не работает — TURN или relay, терминирующий медиа
  (§8.5). Для рекомендованной схемы (§8.4) через VPS идёт **и сигналинг, и медиа**, но уже
  как PCM/WSS, а не WebRTC.
- **Datacenter IP не приговор.** phase0: GitHub Actions (Azure, US) с Node `fetch` получал
  реальные 200/401; Cloudflare Workers был жёстко заблокирован из-за заголовка `CF-Worker`,
  а не из-за IP
  ([phase0.md:11-16](https://github.com/IchoTolotos/seneca-speaker/blob/main/docs/phase0.md#L11-L16)).
  VPS надо проверять: `GET /api/auth/session` → 200/401, dummy `POST /realtime/wm` →
  400 `invalid_offer` (значит, edge пропустил).

| Вариант | Что идёт через relay/VPN | Медиа |
|---|---|---|
| VPN-роутер на всю сеть | весь IP-трафик платы | напрямую; TLS-фингерпринт ESP32 всё равно челленджится, поэтому нужен ещё relay для auth/SDP |
| Relay только для сигналинга (seneca-модель) | HTTPS auth + SDP, единицы КБ на звонок | плата ↔ Azure напрямую (UDP) |
| Relay терминирует WebRTC (рекоменд.) | сигналинг + PCM16/WSS | relay ↔ Azure (UDP), плата ↔ relay (TCP) |

### 8.4 Железо: esp_peer напрямую против relay

Ключевой прецедент: **seneca-speaker** — ESP32-S3 (XIAO ESP32S3, 8 МБ PSRAM), `esp_peer`
1.5.7, Opus 16 кГц mono, DataChannel stream 0, без STUN/TURN, в ежедневной работе
([seneca README:1-15](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L1-L15)).
То есть прямой путь **технически доказан** на таком же классе чипа. Но у seneca есть
аппаратный AEC в XVF3800; у нас его нет — нужен ESP-SR AEC с reference из MIC3 (§3.2–3.3).

| Критерий | (a) Прямой `esp_peer` на плате | (b) Relay терминирует WebRTC |
|---|---|---|
| Что на устройстве | ICE + DTLS-SRTP + SCTP + Opus enc/dec + AEC | TLS WebSocket + PCM16 + AEC |
| Internal RAM | esp_peer «minimal <60 КБ» + DTLS 20 КБ + Opus 40–60 КБ + AEC 30.9 КБ + стеки → **130–160 КБ [оценка]** | WS 15–25 КБ + AEC 30.9 КБ + TLS-контекст; TLS-буферы в PSRAM → **50–60 КБ** |
| PSRAM | RTP/jitter/DC буферы 100–400 КБ по умолчанию (тюнятся), Opus/стеки | кольца PCM 48–96 КБ, jitter 24–48 КБ |
| CPU core 0 | Opus + SRTP + DTLS + AEC → **25–40% [оценка]** | PCM/WS + AEC → **20–30% [оценка]** |
| Задержка | минимальная | + RTT до relay (10–100 мс) |
| Устойчивость | NACK/jitter, UDP | TCP head-of-line |
| Сложность | высокая, но есть seneca/openai_demo | средняя: aiortc/Node на VPS + WS-протокол |
| Проверено | seneca, в ежедневной работе | btw-live: «local aiortc + HTTP mint» |

**Память.** При наших ~95 КБ свободной internal (§5.5; текущий замер) прямой путь не
влезает: даже без BLE (~115 КБ) сумма 130–160 КБ не оставляет запаса под UI и фрагментацию.
Relay-путь укладывается в 50–60 КБ, если TLS в PSRAM (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`),
что у нас уже сделано
([net.c:1-16](firmware/components/os/net.c#L1-L16)).
`esp_peer` можно частично вынести в PSRAM, но его внутренние буферы и DTLS-контекст —
не все; гарантий нет **[оценка]**.

**Opus и ресемплинг.** Uplink: Opus encoder принимает 16 кГц mono напрямую, RTP-timestamp
считается в 48 кГц — **ресемплера 16→48 нет**. Downlink: Opus 48k/2 → 16k mono, один
resampler; seneca делает это через `av_render`
([seneca README:45-99](https://github.com/IchoTolotos/seneca-speaker/blob/main/firmware/README.md#L45-L99)).
Это дешевле, чем оценка «16↔48» в §5.6, но не отменяет стоимость Opus/DTLS.

**Рекомендация для дома: (b), relay терминирует WebRTC.** Причины:

1. Влезает в RAM без выключения BLE и без риска утечек `esp_peer` (#190/#181).
2. Не требует `esp_peer`/Opus/DTLS на плате; наш `os_net` уже умеет WSS и бинарные кадры
   ([os.h:355-358](firmware/components/os/include/os.h#L355-L358)).
3. Relay всё равно нужен из-за Cloudflare (seneca это доказала), а раз он есть — пусть
   держит и WebRTC, и cookie.
4. AEC остаётся на плате (он нужен для barge-in), но Opus/SRTP/DTLS уходят на VPS.

Схема:

```text
ESP32-S3 (mic ES7210 + spk ES8311)
  │  PCM16 16 kHz mono, 20 ms, binary WSS + JSON control
  ▼
VPS / home PC relay (Python aiortc или Node)
  │  WebRTC: Opus 48k + DataChannel oai-events
  ▼
chatgpt.com /realtime/wm  ──► Azure media
```

Если нужен именно прямой путь (например, нет доверия к VPS), брать seneca как референс:
`esp_peer` 1.5.7, audio-only offer, `a=setup:active`, stream 0, Opus 16k mono, ICE-lite,
без STUN/TURN; relay только для auth+mint. Но на нашей плате это потребует выключения BLE
и, скорее всего, всё равно не оставит запаса internal.

### 8.5 VPS с 3x-ui: что настроить для платы (включая WebRTC)

#### Почему ESP32 не может запустить Xray/VLESS

Xray-core — Go-приложение: десятки МБ кода/данных, Go runtime, goroutines, TLS 1.3 + uTLS
(подмена ClientHello), XTLS/REALITY, x25519. У Go **нет порта под Xtensa** (`go tool dist
list` не содержит `xtensa`; RISC-V есть только под Linux/BSD, не под bare-metal ESP-IDF).
ESP32-S3 — Xtensa LX7, 512 КБ SRAM; разместить там Xray невозможно ни по flash, ни по RAM,
ни по среде исполнения. Поэтому VLESS-инбаунд 3x-ui для платы бесполезен.

#### Что плата реально может использовать из 3x-ui

3x-ui умеет, помимо VLESS/VMess/Trojan/SS/WireGuard, inbounds **HTTP** и **SOCKS/Mixed**
([3x-ui README:29](https://github.com/MHSanaei/3x-ui#features),
[HTTP fixture](https://github.com/MHSanaei/3x-ui/blob/main/frontend/src/test/golden/fixtures/inbound/http-basic.json),
[SOCKS fixture](https://github.com/MHSanaei/3x-ui/blob/main/frontend/src/test/golden/fixtures/inbound/mixed-basic.json)).
Оба подходят **только для TCP-сигналинга** (HTTPS auth + SDP, WSS), не для UDP-медиа:

- HTTP inbound: Basic auth (в 3x-ui — `accounts: [{user, pass}]`, в документации Xray —
  `users`), `CONNECT host:443`; опционально TLS
  на streamSettings, но тогда плата должна сначала установить TLS **до прокси** (HTTPS
  proxy), а не TLS до chatgpt.com
  ([Xray HTTP inbound](https://xtls.github.io/en/config/inbounds/http.html)).
- SOCKS inbound: `auth: "password"`, `accounts`/`users`, `udp: true|false`, `ip` для UDP
  ([Xray SOCKS inbound](https://xtls.github.io/en/config/inbounds/socks.html)).

**Поддержка прокси в ESP-IDF 5.5.** В `esp_http_client` и `esp_websocket_client` **нет**
встроенного HTTP/SOCKS-прокси. Есть только hook кастомного транспорта:
`CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT` и поле `transport` в
`esp_http_client_config_t`; он заменяет весь транспорт схемы, поэтому TLS придётся делать
самому
([esp_http_client.h:231-232](https://github.com/espressif/esp-idf/blob/v5.5/components/esp_http_client/include/esp_http_client.h#L231-L232),
[Kconfig:25](https://github.com/espressif/esp-idf/blob/v5.5/components/esp_http_client/Kconfig#L25)).
Практически это означает: либо написать `CONNECT`-транспорт с mbedTLS внутри (300–500 строк),
либо отдельный минимальный HTTP/1.1-клиент через mbedTLS для двух запросов. Для WSS — то же
плюс WebSocket-handshake поверх туннеля. Это отдельная задача, не «включить галочку».

##### Если всё-таки использовать 3x-ui как forward proxy (только сигналинг)

1. **HTTP inbound.** Panel → Inbounds → Add → Protocol **HTTP**, порт 8080. В терминах Xray:
   `{"protocol":"http","settings":{"accounts":[{"user":"board","pass":"<strong>"}],
   "allowTransparent":false}}`
   ([Xray HTTP inbound](https://xtls.github.io/en/config/inbounds/http.html)).
   Аутентификация — Basic. TLS на streamSettings означает **HTTPS proxy**: плата должна
   сначала сделать TLS до прокси, затем `CONNECT`; иначе логин/пароль идут открытым текстом.
2. **SOCKS/Mixed inbound (альтернатива).** Protocol **SOCKS** (или Mixed), порт 1080,
   `{"auth":"password","accounts":[{"user":"board","pass":"<strong>"}],"udp":true,
   "ip":"<private IP VPS>"}`
   ([Xray SOCKS inbound](https://xtls.github.io/en/config/inbounds/socks.html)).
   `udp:true` нужен только для варианта 2 (UDP ASSOCIATE); `ip` — локальный адрес VPS,
   иначе UDP-relay не поднимется.
3. **Проверить с ноутбука, не с платы:**
   `curl -x http://board:<pass>@<vps>:8080 -sS -o /dev/null -w '%{http_code}\n'
   https://chatgpt.com/api/auth/session` → 200/401;
   `curl -x socks5h://board:<pass>@<vps>:1080 ...` — то же. Если curl получает 403
   `cf-mitigated`, проблема не в 3x-ui, а в egress/TLS-фингерпринте VPS.
4. **На плате реализовать туннель.** HTTP: TCP → `CONNECT chatgpt.com:443 HTTP/1.1` +
   `Proxy-Authorization: Basic ...` → дождаться `200` → mbedTLS handshake поверх этого fd →
   обычный HTTP/1.1 POST. SOCKS5: greeting `05 02 00 02` → auth RFC1929 → `CONNECT` →
   TLS. Для WSS — тот же туннель, затем WebSocket-handshake. Это ~300–500 строк в `os/net.c`
   или отдельном `os/net_proxy.c`; в IDF 5.5 готового прокси нет (см. выше).
5. **Медиа через этот прокси не пойдёт:** `CONNECT` — TCP-only. Для WebRTC нужен TURN
   (вариант 1) или relay (вариант 3).

#### Медиа: три варианта

| Вариант | Как | Плюсы | Минусы |
|---|---|---|---|
| **1. TURN/TURNS на VPS** | coturn; в `esp_peer` задать `stun_url = "turns:turn.example.com:5349?transport=tcp"`, `user/psw`; `tcp_support = true` | `esp_peer` уже поддерживает RFC5766/8656 и TURNS с проверкой сертификата; chatgpt.com не надо менять | TURN over TCP = head-of-line; VPS трафик; URL-парсинг внутри закрытой `libpeer_default.a` — проверить smoke-тестом |
| **2. SOCKS5 UDP ASSOCIATE** | 3x-ui SOCKS inbound `udp: true`; плата делает ASSOCIATE и шлёт UDP в обёртке | один inbound на всё | `esp_peer` не даёт hook на UDP-транспорт (prebuilt lib); нужен свой ICE/UDP слой; MTU/keepalive; не рекомендуется |
| **3. Relay-приложение на VPS** | relay сам WebRTC-пир к chatgpt.com; плате — PCM/Opus по WSS | не трогает 3x-ui; не нужен TURN; media и сигналинг в одном месте; проще плата | VPS несёт медиа-трафик; задержка +RTT; нужно писать relay |

**Рекомендуется вариант 3.** 3x-ui при этом **не меняется**: relay — отдельный процесс на
том же VPS, слушает свой порт (например, 8443/WSS), ходит наружу в chatgpt.com. VLESS-
инбаунд остаётся для других клиентов.

##### Конкретные шаги для варианта 3

1. **Проверить VPS как egress.** С VPS:
   `curl -sS -o /dev/null -w '%{http_code}\n' https://chatgpt.com/api/auth/session` → 200
   или 401; `POST /realtime/wm` с пустым SDP → 400 `invalid_offer`. Если 403
   `cf-mitigated`, использовать `curl_cffi` (impersonate chrome) или Node `fetch`, а не
   голый Python `requests`; при необходимости сменить IP/локацию VPS.
2. **Установить relay.** Python 3.11 + `aiortc` + `aiohttp`/`websockets` + `curl_cffi`
   (или Node + `wrtc`). Relay хранит cookie, получает `accessToken`, строит offer, постит
   `/realtime/wm`, держит `RTCPeerConnection` и DataChannel, мостит PCM16 16k ↔ Opus 48k.
   Ориентир — btw-live: «local aiortc + HTTP mint»
   ([btw-live PROTOCOL:107](https://github.com/Warexpor/btw-live/blob/master/re/PROTOCOL.md#L107)).
3. **TLS для платы.** Caddy/Nginx с Let's Encrypt на отдельном домене/порту (8443), reverse
   proxy на `127.0.0.1:8790`; либо TLS внутри relay. Плата подключается
   `wss://relay.example.com:8443/voice`.
4. **Firewall.** Открыть только TCP 8443 (или 443) для платы; UDP наружу — для WebRTC к
   Azure (обычно разрешён). 3x-ui-порты не трогать.
5. **systemd.** `Restart=always`, env-файл с `CHATGPT_COOKIE`, `RELAY_TOKEN`, лог без
   заголовков/тел.
6. **Плата.** Settings → «Ассистент» → Relay URL + secret → Test → Save. Токен ChatGPT на
   плате не нужен.

##### Если всё-таки нужен TURN (вариант 1)

`/etc/turnserver.conf`:

```ini
listening-port=3478
tls-listening-port=5349
fingerprint
lt-cred-mech
user=board:STRONG_PASSWORD
realm=turn.example.com
cert=/etc/letsencrypt/live/turn.example.com/fullchain.pem
pkey=/etc/letsencrypt/live/turn.example.com/privkey.pem
min-port=49160
max-port=49200
no-cli
no-multicast-peers
external-ip=<VPS_PUBLIC_IP>
```

Открыть UDP 3478 и TCP 5349; проверить `turnutils_uclient` с внешней машины. В `esp_peer`:
`ice_server_cfg_t { stun_url = "turns:turn.example.com:5349?transport=tcp", user, psw }`,
`tcp_support = true`, `insecure_skip_turn_cert_verify = false`
([esp_peer_default.h:75-93](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/include/esp_peer_default.h#L75-L93)).
`esp_peer` заявляет RFC5766/8656 и TURN-over-TLS
([esp_peer README:22-24](https://github.com/espressif/esp-webrtc-solution/blob/main/components/esp_peer/README.md#L22-L24)).
Клиент сам выбирает ICE-серверы, поэтому chatgpt.com не нужно «разрешать» ваш TURN: relay-
candidate просто попадает в offer, а ICE-lite-сервер спаривается с ним как с обычным
srflx/relay-candidate **[вывод из стандарта ICE + практики seneca с prflx]**; проверить
smoke-тестом, т.к. парсер URL в `esp_peer` закрыт.

### 8.6 Токен и настройки: где что хранить

**Рекомендуемая схема (relay):**

| Секрет | Где | Как вводится |
|---|---|---|
| ChatGPT session cookie | на VPS/home PC, в env/закрытом файле relay | один раз руками в файл/страницу relay |
| ChatGPT `accessToken` | не хранится; получается relay из cookie и живёт в RAM | автоматически |
| Relay shared secret | на плате, NVS namespace `assist`, ключ `relay_secret` | Settings → «Ассистент» или console |
| Relay URL | на плате, NVS | Settings/console |
| Proxy user/pass (если нужен) | на плате, NVS | browser setup page |

Почему не на плате: cookie — это **полный логин** ChatGPT; `accessToken` короткоживущий, а
прямой HTTPS к chatgpt.com с ESP32 всё равно блокируется Cloudflare. Держать секрет на
relay безопаснее и проще.

**Прямой ответ «куда вставлять accessToken»:** в рекомендованной схеме — **никуда на
плате**; вставляется session cookie в relay (env/файл/страница relay), а `accessToken`
relay получает сам. Если токен нужен именно на устройстве для теста — консольная команда
`assist token <jwt>` (значение не логировать) или поле «Токен» на браузерной странице;
`os_text_input` для JWT не подходит (63 байта). Помнить: токен умрёт через дни, для
постоянной работы — cookie.

**Если нужен прямой путь (seneca-модель):** на плате хранить именно **session cookie**
(`.0`/`.1`), а не `accessToken`: cookie живёт долго и ротируется, токен — короткий. Ввод —
только через браузерную страницу: `os_text_input` ограничен **63 байтами UTF-8**
([os.h:259-261](firmware/components/os/include/os.h#L259-L261)), а JWT/cookie — килобайты.
Консольная команда `assist cookie <...>` годится для bring-up, но не для повседневного ввода.
`settings.c` хранит только int32 в namespace `sys`
([settings.c:1-6](firmware/components/os/settings.c#L1-L6)); строки/блобы — отдельный
namespace `assist` через `nvs_set_str`/`nvs_set_blob`, с маскированием в логах.

### 8.7 Локальная страница настройки на устройстве

Запуск: Settings → «Ассистент» → кнопка «Настроить с телефона». На экране — URL
`http://<board-ip>:8080/`, QR и 6-значный PIN. Страница живёт только пока открыт этот экран
(плюс 10 минут idle); при выходе сервер останавливается. Это отдельная задача, не часть
текущего ресерча.

#### Экранные поля

- **ChatGPT**: session cookie `.0`, `.1` (или JSON-карта) — только для прямого режима;
  в relay-режиме поле скрыто/не нужно. Допустим и `accessToken` для быстрого теста, но он
  короткоживущий: для постоянной работы — cookie. Показывать email аккаунта после проверки.
- **Relay**: URL (`wss://...`), shared secret, интервал ping.
- **Proxy (опционально)**: тип `none|http|socks5`, host, port, user, pass, TLS on/off.
  Только для сигналинга; медиа — см. §8.5.
- **Голос**: voice (`cove`, `juniper`, `maple`, `ember`, `breeze`, `fathom`, `glimmer`,
  `orbit`, `vale`), language (`ru-RU`/`auto`), model (для web-пути игнорируется), barge-in
  sensitivity (RMS threshold/hold ms), mic gain, speaker volume, wake word cutoff
  (по умолчанию 0.72).
- **Действия**: Save, Test connection, Clear credentials, Close.

#### Endpoints

| Метод | Путь | Назначение |
|---|---|---|
| GET | `/` | встроенный HTML (flash, `EMBED_FILES`) |
| GET | `/api/config` | JSON; секреты **маскированы**: `{"relay_secret_set":true,...}`, без значений |
| POST | `/api/config` | частичное обновление; пустая строка = «не менять»; `"clear":true` = удалить |
| POST | `/api/test` | DNS/TCP/TLS/relay-auth/ChatGPT-auth по шагам, вернуть latency и код |
| GET | `/api/status` | IP, heap, состояние voice, последняя ошибка |
| POST | `/api/close` | остановить сервер |

Все `/api/*` требуют `X-Setup-PIN`; `Content-Type: application/json`; ответы
`Cache-Control: no-store`.

Пример `POST /api/config` (пустой `secret` = не менять; `"clear":true` = удалить):

```json
{
  "relay": { "url": "wss://relay.example.com:8443/voice", "secret": "" },
  "proxy": { "type": "none" },
  "voice": {
    "voice": "juniper", "language": "ru-RU", "model": "",
    "barge_db": -38, "barge_hold_ms": 250,
    "mic_gain": 1.0, "volume": 70, "wake_cutoff": 0.72
  },
  "chatgpt": { "cookie_0": "", "cookie_1": "" }
}
```

`GET /api/config` возвращает то же без секретов: `"secret_set": true`,
`"cookie_set": true`, `"email": "..."`, без значений cookie/пароля. Поле `chatgpt` в
рекомендованном relay-режиме можно не показывать; `model` для web-пути игнорируется.

#### Память

`esp_http_server` по умолчанию: task stack **4096 Б internal**, `max_open_sockets=7`,
`max_req_hdr_len=1024`
([esp_http_server.h:53-65](https://github.com/espressif/esp-idf/blob/v5.5/components/esp_http_server/include/esp_http_server.h#L53-L65)).
Для setup-страницы ставить `max_open_sockets=2`, `lru_purge_enable=true`,
`max_req_hdr_len=1024`; итого **~8–12 КБ internal [оценка]** (стек + таблица сокетов +
буферы заголовков) плюс 4–8 КБ PSRAM на JSON. HTML — в flash, не в RAM. TLS для страницы не
нужен; если включать — +20–30 КБ и сертификат, не рекомендуется.

#### Безопасность

- PIN генерируется `esp_random` при старте, показывается только на устройстве; сравнение
  constant-time; 5 неверных попыток → стоп.
- Сервер слушает только STA-интерфейс, порт 8080; не AP; только 2 сокета.
- Секреты никогда не отдаются в GET; в логах — ни заголовков, ни тел, ни cookie.
- `Cache-Control: no-store`, `X-Frame-Options: DENY`, без CORS.
- Предупреждение в UI: cookie — полный доступ к аккаунту; на плату лучше не вводить, а
  держать на relay. Кнопка «Clear credentials» стирает namespace `assist` и перезагружает
  voice.
- Если нужен TLS на странице (не обязательно): self-signed сертификат + предупреждение
  браузера; +20–30 КБ.

#### Задачи на реализацию

1. `os/assistant_setup.c/h`: `esp_http_server`, PIN, endpoints, NVS `assist`, маскирование.
2. `apps/settings.c`: раздел «Ассистент», кнопка запуска, экран с URL/QR/PIN, остановка при
   выходе.
3. QR: в репозитории своего QR-энкодера нет; добавить маленький C-энкодер (~2–3 КБ flash)
   или показывать только URL (QR — удобство, не требование).
4. `os/assistant.c`: WSS-клиент к relay, PCM16 16k/20 мс бинарными кадрами, JSON control
   (`stop`, `mute`, `state`), реконнект.
5. `os/audio.c`: call-режим TDM 4ch (MIC1 + MIC3 ref), ESP-SR AEC, кольца PCM.
6. (Опционально) `os/net.c`: HTTP CONNECT/SOCKS5 для сигналинга, если relay недоступен
   напрямую; не нужен для рекомендованной схемы.

### 8.8 Итог

**Вердикт (5 строк):**

1. **Да, бесплатный веб-голос технически воспроизводим:** `POST /realtime/wm?dcid=0` +
   `accessToken` из `/api/auth/session`, без API-ключа; Free — ограниченный
   **GPT-Live-1.1 Quip**, full duplex.
2. **Блокирует не криптография, а Cloudflare:** ESP32 напрямую получает
   `cf-mitigated: challenge`; нужен relay/VPS с браузерным TLS.
3. **Вторая блокировка — регион:** доступ к chatgpt.com покрыт тем же списком supported
   countries; из неподдерживаемой страны (например, RU/BY) нужен egress в поддерживаемой
   стране (VPS), иначе 403/блокировка аккаунта.
4. **Прямой `esp_peer`+Opus+AEC на плате не влезает** в ~95 КБ internal (130–160 КБ
   [оценка]); рекомендуется relay, терминирующий WebRTC, и PCM16 16k по WSS.
5. **Юридически это неофициальный endpoint:** ToS-риск, аккаунт могут ограничить; для
   продукта — только официальный Realtime API (§2.5).

**Минимальная архитектура:** плата (mic/speaker + ESP-SR AEC) ↔ WSS PCM16 16k ↔ relay на
VPS в поддерживаемой стране (cookie + `accessToken` + `aiortc`/Node WebRTC + DataChannel
`oai-events`) ↔ `chatgpt.com/realtime/wm` ↔ Azure media. 3x-ui не меняется; TURN не нужен,
пока relay сам терминирует медиа.

**Что должен сделать пользователь:** (1) бесплатный ChatGPT-аккаунт, залогиненный в
поддерживаемой стране; (2) VPS в поддерживаемой стране, проверить `/api/auth/session` →
200/401 и dummy `/realtime/wm` → 400 `invalid_offer`; (3) один раз положить session cookie
(`.0`/`.1`) в relay; (4) запустить relay и ввести на устройстве только relay URL + secret;
(5) принять ToS-риск и риск блокировки аккаунта.

**Риски:** недокументированный endpoint может измениться без предупреждения; Cloudflare
может ужесточить fingerprint; free-лимиты не опубликованы и меняются; cookie = полный
доступ к аккаунту (хранить только на relay, NVS-шифрование желательно); аудио/видео клипы
Live хранятся 30 дней по данным OpenAI
([Voice FAQ](https://help.openai.com/en/articles/20001274-chatgpt-voice)); TURN/VPS добавляет
задержку и трафик; barge-in со встроенным динамиком без AEC практически невозможен.

**Открытые вопросы:**

1. Точный минимальный набор заголовков `/realtime/wm`: reference работает без
   `OAI-Session-Id`/`chatgpt-account-id`, seneca шлёт все; проверить на живом аккаунте.
2. Нужна ли inert video m-line именно нашему relay (seneca без неё работает, SDK
   login-with-chatgpt — с ней).
3. Реальный free-лимит минут/сутки и поведение `usage_update` на Free (2 ч — это cap
   сессии, не доказанный дневной лимит).
4. Переживёт ли relay `cf_clearance`/TLS-фингерпринт при смене Cloudflare; нужен ли
   headless-браузер как fallback.
5. Поддерживает ли `esp_peer` TURNS-URL с `?transport=tcp` в закрытой `libpeer_default.a`
   (README заявляет RFC8656, но парсер не виден).

---

## 9. AEC

Реализация: `firmware/components/os/aec.c` (`aec.h`) — обёртка над «plain» AEC из ESP-SR,
`audio.c` — кольцо программной reference и диагностика, `assistant.c` — тракт
`mic → AEC(mic, ref) → gain → relay`. Проверено на хосте (обёртка, FIFO кадров, кольцо,
NLP, ERLE); на плате требуются замеры `mem`, `audio delay` и ERLE в звонке.

### 9.1 Библиотека

| Факт | Значение |
|---|---|
| Компонент | `espressif/esp-sr` **2.6.2** (registry, 2026-11-11), зависимости `esp-dl 3.3.13`, `dl_fft >= 0.6.0`, `espressif/cjson ^1.7.19`; `esp-dsp 1.8.0` — только для esp32/s2/c3/c5/c6, не для S3 |
| IDF | `idf: ">=5.0"`; проект на **5.5.6** |
| Лицензия | **ESPRESSIF MIT License** (Copyright (c) 2018 Espressif Systems (Shanghai) PTE LTD): разрешено «for use on all ESPRESSIF SYSTEMS products», дальше — обычный MIT |
| API (не AFE) | `aec_create_from_config(&aec_config_t)` → `aec_get_chunksize()` → `aec_process(h, mic, ref, out)` → `aec_destroy(h)`; плюс `aec_create(16000, 4, 1, mode)` как legacy-путь |
| Режим | `AEC_MODE_FD_LOW_COST` — линейный фильтр + собственный NLP (документация: NLP действует только в FD), `nlp_level = AEC_NLP_LEVEL_AGGR`, `filter_length = 4` |
| Кадр / частота | FD и SR — **32 мс = 512 сэмплов** при 16 кГц; VOIP — 16 мс = 256. Только 16 кГц |
| Память | `aec_config_t.caps = MALLOC_CAP_SPIRAM \| MALLOC_CAP_8BIT`: инстанс в PSRAM. Документированные цифры (ESP32-P4 @240 МГц, дефолтные caps) для `FD_LOW_COST`: **30.9 КБ internal + 90.0 КБ PSRAM**; `SR_LOW_COST` — 18.8 КБ + 64.0 КБ; `VOIP_LOW_COST` — 26.9 КБ + 64.1 КБ |
| CPU | док.: `FD_LOW_COST` — **6.28 мс на 32-мс кадр = 19.6 %** одного ядра P4 @240 МГц; `SR_LOW_COST` — 2.29 мс / 7.2 %; `VOIP_LOW_COST` — 4.37 мс / 27.3 %. Для S3 (240 МГц, без AI-расширений P4) **[оценка +20–50 %]**, т.е. ~25–30 % ядра при FD; замер на плате — открытый пункт |
| Flash / модели | Ни одна модель WakeNet/MultiNet не включается: все `CONFIG_SR_WN_*`/`CONFIG_SR_MN_*` по умолчанию `n`, `CONFIG_MODEL_IN_FLASH=y` (дефолт). AEC — код в `libesp_audio_processor.a`, статические архивы линкуются по объектам, модели не тянутся. `partitions.csv` уже содержит `model` (3 МБ); при `CONFIG_PARTITION_TABLE_CUSTOM=y` esp-sr собирает `srmodels.bin`, но с пустым набором моделей это «No speech models loaded» (килобайты, не мегабайты) |
| sdkconfig | новых строк не требуется. Модели остаются выключенными; `SPIRAM_*` из `memory-budget` уже достаточны |

Память нашей обёртки (PSRAM): кольцо reference 16 КБ (8192 × int16), три FIFO по
`2*512 + 3*320 = 1600` сэмплов (3.2 КБ каждое), три кадровых буфера по 1 КБ. Internal — только
TCB/стек задачи (AEC работает на задаче assistant, без новой задачи). Прибор `audio delay`
дополнительно берёт 16 КБ + 12 КБ PSRAM на время замера и освобождает их.

### 9.2 Reference и задержка

- **Программная (по умолчанию, `AEC_REF_HW 0`)**: каждый сэмпл, принятый
  `i2s_channel_write()` в `audio_play_write()` (и три блока тишины, которыми
  `audio_play_start()` выталкивает старый DMA), пишется в PSRAM-кольцо
  (`aec_ref_put`). Это точная копия того, что получил кодек: downlink + cue + тишина.
- **Аппаратная (`AEC_REF_HW 1`)**: `audio_read_ref()` → MIC3 (аналоговый отвод ES8311).
  В `audio ref` отвод дал 1.8 mean |x| против 142 у MIC1 — поэтому по умолчанию выключен;
  тракт для проверки оставлен.
- Спаривание: блок микрофона в позиции `c` сравнивается с кольцом в `c − D`. **D по
  умолчанию 640 сэмплов (40 мс)** = очередь TX DMA (до 30 мс) + кодек + акустика;
  для HW-reference — 32. Переопределяется ключом `aec_delay` (0…2048) через
  `assist_cfg_get_int()`; пишется в NVS при `assist_cfg_init()`.
- `audio delay` (код в `audio.c`): армирует уровень −20 дБ, выталкивает 200 мс тишины,
  проигрывает 32-мс чирп 400→3200 Гц (Ханн, амплитуда 3000 ≈ −20.8 dBFS) в начале окна
  захвата, пишет 384 мс тишины, затем ищет лаг нормированной взаимной корреляцией
  захвата с кольцом (грубый шаг 4, затем ±4 по одному сэмплу). Печатает сэмплы и мс.
  Запускать без активного звонка.
- **Баг `audio slots`**: команда усредняла первый ровно секундный интервал захвата, а
  первые ~60 мс в нём — это содержимое 30-мс очереди TX и 30-мс DMA RX *до* тона; уровень
  теста применялся через `audio_set_volume_db()`, который был no-op, если воспроизведение
  ещё не стартовало, и `audio_play_start()` оставлял DAC замьюченным при пользовательской
  громкости 0. Теперь уровень «армируется» и применяется в `audio_play_start()`, первые
  200 мс отбрасываются, печатается уровень реально поставленного тона (`tone`) и регистры
  ES8311 (mute/vol) — так «тишина при работающем динамике» сразу видна, а не маскируется.

### 9.3 Тракт и защита

- Uplink: `mic → aec_process_block(mic, ref) → uplink_sample (gain) → relay`.
- Barge-in и `OS_EVT_VOICE_ACTIVITY` считаются на **выходе AEC**, а не на сыром микрофоне.
- Стоп-слово: отдельная модель microWakeWord «Stop» (`STOP_MODEL_*`, wakeword.md «Stop») слушает
  выход AEC **до** шлюза эха и до усиления; срабатывание делает то же, что barge-in по
  громкости. `barge_in` 0 выключает только перебивание по громкости, стоп-слово работает всегда.
- На плате ESP-SR даёт лишь 7–14 дБ подавления (динамик громкий и рядом с микрофоном, эхо в
  микрофоне громче reference), поэтому после AEC стоит адаптивный «шлюз эха» (`aec.c`,
  `AEC_GATE_*`): пока играет downlink (+200 мс хвоста), блок глушится на 30 дБ, если выход AEC
  не превышает в 3 раза выученную связь `c = out/ref` (EMA в логарифмах); речь поверх ответа
  (≥ 120 мс выше порога) проходит без ослабления и запускает перебивание. Глушёные блоки не
  считаются речью для barge-in и `OS_EVT_VOICE_ACTIVITY`. Задержка software-reference —
  64 сэмпла (`audio delay` на плате мерил 119–183; reference не может быть новее эха).
- Кадры: 320-сэмпловые блоки → FIFO → 512-сэмпловый кадр; выходной FIFO загрунтован одним
  кадром тишины, поэтому каждый блок отдаёт ровно свои 320 сэмплов (задержка 32 мс), без
  аллокаций в блоке.
- Лог каждые 5 с звонка: `aec 5s: ref|x| N, mic|x| N, out|x| N, erle_db X, delay D`
  (ERLE = 20log10(mic/out) только по блокам, где reference активен).

### 9.4 Открытые пункты

1. `tools/console.py mem` в звонке: сколько internal реально занял AEC с
   `caps = PSRAM` (док. 30.9 КБ — измерено на P4 с дефолтными caps).
2. `audio delay` на плате → какое D реальное (ожидание 500–800 сэмплов) и стабильно ли оно
   между звонками.
3. ERLE и число ложных barge-in в живом разговоре; при нехватке CPU — `SR_LOW_COST`
   (7.2 % на P4, без встроенного NLP: остаётся только наш).
4. `audio slots` после фикса: видно ли MIC3-отвод при `s1` (сейчас 1.8).

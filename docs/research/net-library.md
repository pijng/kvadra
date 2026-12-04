# Сеть на ESP32-S3: HTTP(s) и WebSocket, память mbedTLS, esp_peer

Исследование от 2026-12-05. Задача: добавить в прошивку Kvadra сетевой сервис — HTTP(S)-запросы
и WebSocket-клиента — и оценить цену по внутренней RAM. Ниже факты из исходников ESP-IDF v5.5.6
(`~/esp/esp-idf`), реестра компонентов Espressif и документации; всё, что не измерено на плате,
помечено **[оценка]**. Сборка/прошивка не запускались; единственное измерение — размер объекта
бандла сертификатов в текущем `firmware/build`.

---

## 0. Короткий вывод

1. **TLS-память — только в PSRAM.** В текущей конфигурации (`CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y`,
   16K/4K, без динамических буферов) одна HTTPS-сессия стоит **~37–42 КБ внутренней RAM**
   (таблица IDF: 42 196 Б; esp-tls: ~37 КБ heap и ~3,6 КБ стека). При ~79 КБ свободных с радио
   это одна сессия и нет места под запас. Включаем `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`
   и `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`: **~22 КБ на соединение, всё в PSRAM**, внутренними
   остаются только сокеты, lwIP и служебные структуры esp-tls (~2–3 КБ).
2. **Аппаратные AES/SHA на S3 работают с буферами в PSRAM.** `SOC_PSRAM_DMA_CAPABLE=1`
   (`soc/esp32s3/include/soc/soc_caps.h:57`), и оба порта mbedTLS проверяют буфер через
   `esp_ptr_dma_ext_capable()`: AES — `port/aes/dma/esp_aes_dma_core.c` (`s_check_dma_capable`,
   комментарий «with buffers in PSRAM … 4 MB/s»), SHA — `port/sha/core/sha.c`. Буферы в flash
   (iCache) DMA не видит — такой вход копируется во внутреннюю RAM (одноразово, при хешировании
   сертификата).
3. **Бандл сертификатов бесплатен по RAM.** В текущем билде объект `x509_crt_bundle.S.obj` —
   **68 988 Б rodata во flash, 0 Б RAM** (полный бандл, 150 корневых сертификатов). Проверка идёт
   бинарным поиском по issuer и парсит открытый ключ одного найденного корня на рукопожатие
   (временно, ~1 КБ **[оценка]**) — предварительного разбора всех 200 сертификатов нет.
4. **WebSocket**: `espressif/esp_websocket_client` **1.8.0** (Apache-2.0, `idf >= 5.0`).
   Одна сессия: ~4 КБ стека задачи (создаётся внутри компонента, `xTaskCreatePinnedToCore` →
   внутренняя RAM; можно поднять до 6 КБ) + 2×1 КБ heap на rx/tx буферы + TLS по настройкам
   mbedTLS (в PSRAM). С `CONFIG_ESP_WS_CLIENT_ENABLE_DYNAMIC_BUFFER=y` буферы выделяются только
   на время отправки/приёма (−2 КБ).
5. **esp_peer** (WebRTC) — вторая фаза: лицензия **Espressif Modified MIT** (только с продуктами
   Espressif), версия **1.5.8** (2026-11-03), зависит от `espressif/esp_libsrtp ^1.0.0`;
   по README минимальная конфигурация **< 60 КБ RAM** даже без PSRAM, на ESP32-S3 два пира
   работают без внешней памяти. Требует `CONFIG_MBEDTLS_SSL_PROTO_DTLS=y` и
   `CONFIG_MBEDTLS_SSL_DTLS_SRTP=y`; сигналинг (SDP/ICE) — свой, например через наш WebSocket.

---

## 1. Память mbedTLS в IDF 5.5.6

### 1.1 Куда аллоцируется

`components/mbedtls/Kconfig` (choice `MBEDTLS_MEM_ALLOC_MODE`) и `port/esp_mem.c`:

| Опция | Что делает | Источник |
|---|---|---|
| `MBEDTLS_INTERNAL_MEM_ALLOC` (по умолчанию) | `heap_caps_calloc(..., MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)` | `port/esp_mem.c:16-17` |
| `MBEDTLS_EXTERNAL_MEM_ALLOC` | `heap_caps_calloc(..., MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)` | `port/esp_mem.c:18-19` |
| `MBEDTLS_DEFAULT_MEM_ALLOC` | обычный `calloc()` (с `SPIRAM_MALLOC_ALWAYSINTERNAL=4096` крупное уйдёт в PSRAM) | `port/esp_mem.c:26-28` |

Kconfig прямо говорит: внутренняя — «most preferred from security perspective», но на
ESP32-S2/S3 «hardware allows encryption of external SPIRAM contents provided hardware flash
encryption is enabled. In that case, using external SPIRAM allocation strategy is also safe».
Мы flash-шифрование не включаем — данные сессии в PSRAM лежат открыто, как и остальные данные
приложения; модель угроз та же, что и у снимков экрана в PSRAM.

### 1.2 Буферы записей TLS

`components/mbedtls/Kconfig`:

- `MBEDTLS_SSL_MAX_CONTENT_LEN` = 16384 (когда нет асимметрии);
- `MBEDTLS_ASYMMETRIC_CONTENT_LEN` (по умолчанию `y`) + `SSL_IN_CONTENT_LEN` = 16384,
  `SSL_OUT_CONTENT_LEN` = 4096. Kconfig: «enabling this with default values saves 12KB of dynamic
  memory per TLS connection»;
- `MBEDTLS_DYNAMIC_BUFFER` (по умолчанию `n`): TX/RX-буферы выделяются под фактический размер
  записи и освобождаются после обработки; в покое остаётся ~16-байтовый кэш счётчиков/IV.
  Зависит от асимметрии. Архитектура — `components/mbedtls/port/dynamic/dynamic_buffer_architecture.md`.

Снижать `IN_CONTENT_LEN` ниже 16 КБ без динамических буферов рискованно: расширение
`max_fragment_length` серверы почти не поддерживают, а часть цепочек сертификатов приходит
записями по несколько КБ. С `DYNAMIC_BUFFER` размер записи определяется фактическим трафиком,
поэтому `IN=16384` ничего не стоит в покое и не ломает совместимость.

### 1.3 Сколько это в байтах

| Конфигурация | Heap на соединение | Где | Источник |
|---|---|---|---|
| INTERNAL, 16K/4K, без dynamic | ~37 КБ heap + ~3,6 КБ стека | внутренняя | `docs/en/api-reference/protocols/esp_tls.rst:126-145` |
| то же (пример https_request целиком) | 42 196 Б | внутренняя | `docs/en/api-reference/protocols/mbedtls.rst:85-110` |
| INTERNAL + `DYNAMIC_BUFFER` + `DYNAMIC_FREE_CONFIG_DATA` + `DYNAMIC_FREE_CA_CERT` | 22 013 Б | внутренняя | там же |
| EXTERNAL + dynamic | ~22 КБ | PSRAM | **[вывод]** из двух строк выше (аллокатор `esp_mem.c`) |
| EXTERNAL, без dynamic | ~37–42 КБ | PSRAM | **[вывод]** |

Внутренними при `EXTERNAL_MEM_ALLOC` остаются: структуры esp-tls/socket, `lwip` pbuf (у нас
`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` → тоже PSRAM), TCB задач. **[оценка 2–3 КБ на
соединение]**; на плате проверяется консолью `net get` (см. §6).

### 1.4 Аппаратное ускорение AES/SHA и PSRAM

- `SOC_PSRAM_DMA_CAPABLE 1` — `soc/esp32s3/include/soc/soc_caps.h:57`;
  `esp_ptr_dma_ext_capable()` возвращает true для адресов PSRAM при `CONFIG_SPIRAM`
  (`esp_hw_support/esp_memory_utils.c:20-30`).
- AES: `port/aes/dma/esp_aes_dma_core.c` — `s_check_dma_capable()` проверяет
  `esp_ptr_dma_ext_capable`, дальше `esp_aes_process_dma_ext_ram()` только выравнивает буфер по
  cache line; в шапке файла: «With buffers in PSRAM (worst condition) we still achieve a speed of
  4 MB/s». Дескрипторы DMA всегда внутренние (`AES_DMA_ALLOC_CAPS = MALLOC_CAP_DMA|MALLOC_CAP_8BIT`).
- SHA: `port/sha/core/sha.c` — та же проверка; при недоступном DMA копирует вход/буфер.
  Поэтому сертификаты из flash (iCache) копируются, а данные из PSRAM — нет.
- Ограничение IDF для S3 (`docs/en/api-guides/external-ram.rst:219-223`): «DMA transaction
  descriptors cannot be placed in PSRAM» и «bandwidth … very limited» — драйверы это уже
  учитывают; на 1 Мбит/с Wi-Fi пропускной способности PSRAM хватает с запасом.

### 1.5 Бандл сертификатов

`components/mbedtls/esp_crt_bundle/esp_crt_bundle.c`: бандл — сжатый blob в flash; на проверке
`esp_crt_find_cert()` делает бинарный поиск по issuer, затем `mbedtls_pk_parse_public_key()`
для одного корня (временный контекст, освобождается). Постоянной RAM нет.

Размер: `xtensa-esp32s3-elf-size firmware/build/.../x509_crt_bundle.S.obj` →
**text 68 988, data 0, bss 0**. Это полный бандл (`CACRT_ALL` 150 сертификатов, PEM 233 263 Б).
`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN` уменьшает flash примерно вдвое при ~99 %
покрытия (текст Kconfig). `MBEDTLS_CERTIFICATE_BUNDLE_MAX_CERTS=200` — только предел поиска.

---

## 2. esp_http_client

- Встроен в IDF 5.5.6, `components/esp_http_client`. Буферы — `malloc`: по умолчанию
  `DEFAULT_HTTP_BUF_SIZE = 512` на приём и передачу (`include/esp_http_client.h:19`), т.е.
  **~1 КБ внутренней RAM** на соединение (мелкие malloc остаются внутренними из-за
  `SPIRAM_MALLOC_ALWAYSINTERNAL=4096`). Мы задаём `buffer_size_tx = 2048`, потому что в него
  собирается строка запроса и все заголовки (включая Bearer-токен); при 512 Б длинные заголовки
  дают «Out of buffer» (`esp_http_client.c:1714-1734`).
- Тело ответа читается вручную через `esp_http_client_open/write/fetch_headers/read` — так
  работает наш лимит 256 КБ и отмена между чтениями. `esp_http_client_read` при таймауте без
  данных возвращает `-ESP_ERR_HTTP_EAGAIN`, конец тела — 0 + `esp_http_client_is_complete_data_received`.
- HTTPS: `crt_bundle_attach = esp_crt_bundle_attach`. Сертификаты — только бандл, без
  `cert_pem`.
- Стек: esp-tls документирует ~3,6 КБ на задачу (таблица выше); 8 КБ в PSRAM — с запасом.

---

## 3. esp_websocket_client

- Компонент реестра: **`espressif/esp_websocket_client` 1.8.0** (создан 2026-07-22; Apache-2.0;
  `idf: '>=5.0'`; changelog 1.8.0 — interruptable wait timeout, close status code, исправления
  `vsnprintf` и гонок `stop/destroy`). Зависимостей, кроме IDF, нет.
  `idf_component.yml`: `espressif/esp_websocket_client: "~1.8.0"`.
- API: `esp_websocket_client_init/register_events/start`, `send_text/send_bin`, `close`, `destroy`.
  URL `ws://`/`wss://`; `crt_bundle_attach`; заголовки — строка с `\r\n` в конце каждого;
  `buffer_size` = 1024 по умолчанию; `task_stack` = 4096 (`esp_websocket_client.c:30-34`).
- Память на сессию: 2×`buffer_size` heap (`calloc` rx/tx, `esp_websocket_client.c:898-902`) =
  **2 КБ**, стек задачи **4 КБ внутренней RAM** (задаётся `task_stack`, `xTaskCreatePinnedToCore`
  — PSRAM для неё API не даёт; поднимаем до 6144 под TLS), плюс TLS-куча по §1.
  `CONFIG_ESP_WS_CLIENT_ENABLE_DYNAMIC_BUFFER=y` освобождает буферы в покое (−2 КБ).
- События: `WEBSOCKET_EVENT_CONNECTED/DATA/DISCONNECTED/CLOSED/ERROR`; `DATA` приходит кусками
  (`data_ptr`, `data_len`, `payload_len`, `payload_offset`, `op_code` 0x1 text / 0x2 binary).
  `esp_websocket_client_close()` нельзя звать из задачи самого клиента (проверка
  `esp_websocket_client.c:1528-1532`) — поэтому закрытие идёт с нашей задачи.
- `CONFIG_WS_TRANSPORT` (tcp_transport) по умолчанию `y`; после добавления компонента появится
  в sdkconfig, менять не нужно.

---

## 4. esp_peer / esp-webrtc-solution (вторая фаза, без кода)

| Факт | Значение | Источник |
|---|---|---|
| Компонент | `espressif/esp_peer` 1.5.8 (2026-11-03) | реестр `components.espressif.com/api/components/espressif/esp_peer` |
| Лицензия | **Espressif Modified MIT** (SPDX `LicenseRef-Espressif-Modified-MIT`): использование только с продуктами Espressif, распространение для не-Espressif запрещено | `license.txt` версии 1.5.8 |
| Зависимость | `espressif/esp_libsrtp ^1.0.0` | `idf_component.yml` компонента |
| Память | минимальная конфигурация **< 60 КБ RAM** даже без PSRAM; два пира на ESP32-S3 без внешней памяти | README esp_peer, «Minimum Resource Requirements» |
| Настройки IDF | `CONFIG_MBEDTLS_SSL_PROTO_DTLS=y`, `CONFIG_MBEDTLS_SSL_DTLS_SRTP=y` (для IDF 6 — ещё `MBEDTLS_X509_CREATE_C`) | README, «ESP-IDF Settings» |
| Модель работы | `esp_peer_open()` + `esp_peer_main_loop()` в отдельной задаче; SDP/ICE — через `on_msg`, приложение само несёт сигналинг | README, API Mapping |
| Буферы (пример конфигурации) | send pool 400 КБ, jitter 100/400 КБ, data channel cache 100 КБ — всё настраивается вниз | README, Fine-Tuning |

Как встроится: сигналинг (offer/answer + ICE-кандидаты) удобно гонять нашим WebSocket-клиентом
(§3), сам `esp_peer_main_loop` — отдельная задача (внутренний стек, ~4–6 КБ **[оценка]**),
медиа/дата-канал — в те же PSRAM-ринги и события `OS_EVT_NET_WS`-типа (отдельный
`OS_EVT_PEER`). DTLS-куча mbedTLS уйдёт в PSRAM при `MBEDTLS_EXTERNAL_MEM_ALLOC`. Лицензия
совместима (продукт на ESP32-S3), но код чужой — вторая фаза, сейчас не подключаем.

---

## 5. Рекомендуемые строки `sdkconfig.defaults`

```ini
# TLS: весь heap mbedTLS в PSRAM (AES/SHA работают с PSRAM на S3), пики — динамическими
# буферами. Внутренняя RAM на HTTPS-сессию падает с ~37–42 КБ до ~2–3 КБ.
CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y
CONFIG_MBEDTLS_DYNAMIC_BUFFER=y
CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA=y
CONFIG_MBEDTLS_DYNAMIC_FREE_CA_CERT=y
# Асимметрия уже включена по умолчанию: IN 16 КБ (совместимость), OUT 4 КБ
CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384
CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=4096
# Бандл: полный (~69 КБ flash, 0 RAM). CMN экономит ~35 КБ flash при ~99 % покрытия.
CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y
CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y
CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_MAX_CERTS=200
# WebSocket: не держать 2 КБ rx/tx, когда ничего не передаётся
CONFIG_ESP_WS_CLIENT_ENABLE_DYNAMIC_BUFFER=y
```

`CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y` уже действует (default `y` на S3, есть в
`firmware/sdkconfig:1774`) — без него PSRAM-стек задачи не создать (`portVALID_STACK_MEM`).

Стеки задач net-сервиса в PSRAM безопасны: эти задачи не пишут flash (ни NVS, ни OTA), а IDF
на время операций с flash уводит оба ядра в IRAM-код и не трогает PSRAM-стеки. Правило из
Kconfig: «should only be used for tasks where the stack is never accessed while the cache is
disabled».

---

## 6. Что проверить на плате

1. `net get https://example.com` — статус, длина, первые 200 Б, elapsed, дельты heap
   (внутренняя/PSRAM) во время запроса. Ожидание: PSRAM −15…30 КБ, внутренняя −2…4 КБ.
2. `net ws wss://echo.websocket.org hello` — эхо, состояние `open/msg/closed`.
3. С 4 параллельными запросами (`net get` ×4 из консоли подряд) — `mem` до/после; внутренняя
   RAM не должна уйти ниже ~40 КБ свободных.
4. Отмена: запрос на медленный URL + `os_net_free` — сокет закрывается в пределах таймаута
   чтения (10 с).

---

## Источники

- ESP-IDF v5.5.6: `components/mbedtls/Kconfig`, `port/esp_mem.c`, `port/dynamic/`, `port/aes/`,
  `port/sha/`, `esp_crt_bundle/`, `docs/en/api-reference/protocols/{mbedtls,esp_tls}.rst`,
  `docs/en/api-guides/external-ram.rst`, `components/esp_http_client`, `components/freertos`.
- Реестр компонентов: `https://components.espressif.com/api/components/espressif/esp_websocket_client`,
  `.../espressif/esp_peer`; README и license.txt версий 1.8.0 и 1.5.8.
- esp-webrtc-solution: `https://github.com/espressif/esp-webrtc-solution` (esp_peer README).
- Измерение: `xtensa-esp32s3-elf-size firmware/build/esp-idf/mbedtls/CMakeFiles/__idf_mbedtls.dir/__/__/x509_crt_bundle.S.obj`.

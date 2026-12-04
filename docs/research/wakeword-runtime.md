# Рантайм wake word «Квадра» на ESP32-S3: контракт модели, фронтенд, TFLM, звуковой тракт и сервис

Исследование от 2026-12-04. Задача: спроектировать постоянно слушающий сервис wake word,
который работает только при включённой настройке микрофона, укладывается в бюджет внутренней
RAM платы и запускает ровно ту модель, которую выдаёт наш стенд `wakeword/` — без переобучения
и без потери точности из-за несовпадения признаков.

Все числа ниже либо измерены (указано чем), либо взяты из исходников/даташитов (ссылка), либо
помечены **[оценка]**. Проверки на железе в этом исследовании не выполнялись: плата не
прошивалась, ES7210 не инициализировался. Всё, что помечено «на плате», — план проверки.

---

## 0. Короткий вывод

Рекомендуемый стек:

1. **Захват**: ES7210 в slave-режиме, стандартный I2S (2 слота, 16 бит, 16 кГц), MCLK 4,096 МГц
   (256·fs), один канал MIC1; I2S STD RX на ESP32-S3, DMA 3×160 кадров = 1 920 Б внутренней RAM.
2. **Признаки**: вендоренный `espressif/esp-micro-speech-features` 1.2.3 (Apache-2.0) с явной
   конфигурацией training-стенда (40 каналов, окно 30 мс, шаг 10 мс, PCAN+NR+log).
   Проверено на хосте: выход **бит-в-бит** совпадает с `pymicro-features` 2.0.2, которым
   обучалась модель (с точностью до документированного множителя 25,6).
3. **Инференс**: `espressif/esp-tflite-micro` 1.4.4 + `esp-nn` ≥1.5.0, 13 операторов,
   арена 30 000 Б в PSRAM, веса в flash (XIP, 0 Б RAM), ресурсные переменные — 6 штук,
   `MicroResourceVariables` в отдельной арене 1 024 Б.
4. **Сервис**: `os/voice.c`, одна задача на core 0, приоритет 2, стек 4 КБ; старт/стоп по
   `OS_SETTING_MIC`; событие `OS_EVT_WAKE_WORD`; при выключении микрофона освобождается всё,
   включая стек задачи.

Итоговая цена: **≈6,4 КБ внутренней RAM**, **≈42 КБ PSRAM**, **62,6 КБ flash на модель**
плюс код TFLM/esp-nn **[оценка 100–180 КБ flash]**. Загрузка одного ядра — **[оценка 6–12 %]**,
пик в пределах 1 мс на 10-мс блок.

---

## 1. Контракт модели

### 1.1 Артефакт

`wakeword/models/kvadra-v1/`:

| файл | размер | что внутри |
|---|---:|---|
| `kvadra.tflite` | 62 624 Б | int8 streaming-граф, 55 операторов, 94 тензора |
| `kvadra.json` | 380 Б | манифест microWakeWord v2 |
| `tflite_streaming_roc.txt` | 156 Б | ROC на тесте стенда |
| `sweep.csv` | 16 541 Б | развёртка порогов (recall / FA) |

Манифест `wakeword/models/kvadra-v1/kvadra.json`:

```json
"version": 2,
"micro": {
  "probability_cutoff": 0.99,
  "feature_step_size": 10,
  "sliding_window_size": 5,
  "tensor_arena_size": 30000
}
```

Поля сгенерированы `wakeword/export.py` (функция `main`, блок `manifest = {...}`); шаг 10 мс
зафиксирован там же и совпадает с `window_step_ms: 10` в `wakeword/train.yaml` и в
`wakeword/work/train/kvadra/training_config.yaml:90`.

### 1.2 Тензоры и квантование (разобрано flatbuffer-парсером `tflite`)

| | имя | shape | dtype | scale | zero point |
|---|---|---|---|---|---|
| вход | `serving_default_inputs:0` | `[1, 3, 40]` | int8 | `0.101960786` = **26/255** | **−128** |
| выход | `StatefulPartitionedCall_1:0` | `[1, 1]` | uint8 | `0.00390625` = **1/255** | **0** |

Внутри перед выходом стоит `LOGISTIC` (int8, scale 1/256, zp −128) и `QUANTIZE` в uint8.
Прошивке нужен именно uint8-выход: `p = out_uint8 / 255`.

### 1.3 Операторы (что обязан уметь resolver)

| оператор | количество |
|---|---:|
| `CALL_ONCE` | 1 |
| `VAR_HANDLE` | 6 |
| `READ_VARIABLE` | 6 |
| `ASSIGN_VARIABLE` | 6 |
| `RESHAPE` | 2 |
| `CONCATENATION` | 8 |
| `STRIDED_SLICE` | 10 |
| `CONV_2D` | 5 |
| `DEPTHWISE_CONV_2D` | 6 |
| `SPLIT_V` | 2 |
| `FULLY_CONNECTED` | 1 |
| `LOGISTIC` | 1 |
| `QUANTIZE` | 1 |

Итого **13 различных операторов**, 55 узлов. Все они есть в
`MicroMutableOpResolver` esp-tflite-micro (методы `AddCallOnce`, `AddVarHandle`,
`AddReadVariable`, `AddAssignVariable`, `AddReshape`, `AddConcatenation`, `AddStridedSlice`,
`AddConv2D`, `AddDepthwiseConv2D`, `AddSplitV`, `AddFullyConnected`, `AddLogistic`,
`AddQuantize` — проверено по `micro_mutable_op_resolver.h`). Resolver на 13 записей
достаточен; ESPHome держит 20 «с запасом».

### 1.4 Потоковое состояние

Шесть resource variables (буферы 96–106 в flatbuffer), суммарно **4 176 Б int8**:

| переменная | shape | байт |
|---|---|---:|
| stream_6 states | `[1,2,1,40]` | 80 |
| stream_7 states | `[1,4,1,32]` | 128 |
| stream_8 states | `[1,10,1,64]` | 640 |
| stream_9 states | `[1,14,1,64]` | 896 |
| stream_10 states | `[1,22,1,64]` | 1 408 |
| stream_11 states | `[1,16,1,64]` | 1 024 |

Это кольцевые истории свёрток. Их нельзя сбрасывать между вызовами; сбрасывать нужно только
при старте новой сессии (новый интерпретатор или `ResetVariableTensors()`), иначе первые
секунды после включения микрофона будут отравлены старым состоянием (та же проблема решалась
в ESPHome PR #22781).

### 1.5 Шаг (stride) и как считается вероятность

- Вход `[1,3,40]`: три кадра признаков по 40 значений. Реальная свёртка `CONV_2D` №14 имеет
  **stride H = 3** (проверено в `Conv2DOptions`), поэтому один `Invoke()` даёт ровно один шаг
  на **3 кадра = 30 мс**. Манифест `feature_step_size: 10` — это шаг *признаков*, а не инференса.
- Каждый новый кадр (10 мс) кладётся в слот 0/1/2 входа; на третьем слоте вызывается
  `Invoke()`. Это ровно логика `StreamingModel::perform_streaming_inference` в ESPHome
  (`streaming_model.cpp`, `memmove` в `input + 40*current_stride_step_`).
- Скользящее окно: последние **5** uint8-вероятностей, детекция при
  `sum > cutoff_u8 * 5`, где `cutoff_u8 = int(0.99 * 255) = 252`
  (`int(probability_cutoff*255)` в `micro_wake_word/__init__.py`; сравнение — в
  `WakeWordModel::determine_detected`, `streaming_model.cpp`).
- Прогрев: ESPHome не детектирует первые **100 инференсов = 3 с** (`MIN_SLICES_BEFORE_DETECTION`),
  счётчик растёт только на инференсах с `p < cutoff`. После детекции окно обнуляется и снова
  нужен «cool-off» из 100 инференсов. Для нас это разумный контракт; можно упростить до
  «3 с после старта и 3 с после срабатывания».

### 1.6 Размер арены

Манифест требует **30 000 Б**. Что это значит на самом деле:

- переменные — 4 176 Б (выделяются в основной арене через `context->AllocatePersistentBuffer`;
  см. `micro_resource_variable.cc`, `MicroResourceVariables::Allocate`);
- пик одновременно живых неконстантных тензоров — **5 248 Б** (расчёт по времени жизни
  тензоров из flatbuffer);
- все неконстантные тензоры вместе — 17 915 Б;
- плюс метаданные тензоров/операторов и scratch-буферы esp-nn.

**[оценка] фактический `arena_used_bytes()` ≈ 20–24 КБ**; 30 000 — консервативный запас
тренера. Прошивка должна один раз залогировать `interpreter->arena_used_bytes()` и уменьшить
арену до `used + 16`, округлённого вверх, но не ниже значения из манифеста при первом релизе.

### 1.7 Что именно обязана воспроизвести прошивка

1. 16 кГц, моно, int16 PCM, без ресемплинга и без собственного AGC.
2. Фронтенд с точной конфигурацией из §2 (40 каналов, 30 мс, 10 мс, 125–7500 Гц, NR, PCAN, log).
3. Преобразование uint16 → int8 по формуле, совпадающей с обучением (§2.4).
4. Раскладку `[1,3,40]`: три последовательных кадра, новый кадр — в следующий слот, `Invoke()`
   на каждом третьем.
5. Чтение uint8-выхода, окно 5, порог `252`, прогрев/cooldown.
6. Свежие (нулевые) resource variables при каждом включении микрофона.

Если выполнено всё перечисленное, `.tflite` работает без изменений: ни калибровка, ни
дополнительные слои не нужны.

---

## 2. Фронтенд признаков

### 2.1 Эталон обучения

Стенд вызывает `pymicro-features` 2.0.2 (`wakeword/requirements.txt`,
`microwakeword/audio/audio_utils.py::generate_features_for_clip`, по умолчанию `use_c=True`).
Конфигурация зашита в `src/micro_features.cpp` пакета (`create_frontend`):

| параметр | значение |
|---|---|
| частота | 16 000 Гц |
| окно | 30 мс (480 сэмплов) |
| шаг | 10 мс (160 сэмплов) |
| каналов | 40 |
| нижняя/верхняя полоса | 125 / 7500 Гц |
| окно | Hann, коэффициенты 12 бит (`kFrontendWindowBits`) |
| FFT | 512 точек, fixed-point int16 |
| фильтрбанк | mel, веса 12 бит (`kFilterbankBits`) |
| noise reduction | smoothing_bits 10, even 0.025, odd 0.06, floor 0.05 |
| PCAN | включён, strength 0.95, offset 80, gain_bits 21 |
| log scale | включён, `scale_shift = 6` |
| выход | `uint16_t[40]`, диапазон 0…≈670 |

Те же константы в ESPHome: `esphome/components/micro_wake_word/preprocessor_settings.h`.

### 2.2 Варианты для ESP32-S3

| вариант | лицензия | RAM | CPU | бит-в-бит с обучением |
|---|---|---|---|---|
| (a) TFLM `microfrontend` C, вендорить | Apache-2.0 | ~11,4 КБ (измерено) | ~0,5–1 мс / 10 мс **[оценка]** | да, если конфиг совпадает |
| (b) `espressif/esp-micro-speech-features` 1.2.3 | Apache-2.0 | 11 384 Б (измерено на хосте) | то же | **да, проверено** |
| (c) своя реализация | своя | можно меньше, но | много работы | риск ошибок в fixed-point |

Вариант (b) — это и есть (a), упакованный как IDF-компонент: форк
`tensorflow/lite/experimental/microfrontend/lib` с `idf_component_register`
(`https://github.com/esphome-libs/esp-micro-speech-features`, тег v1.2.3, LICENSE Apache-2.0).
При `USE_ESP32` все таблицы (окно, FFT, фильтрбанк, LUT PCAN) выделяются через
`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`; при нехватке PSRAM — обычный `malloc`.
Состояние `FrontendState` — 240 Б на стеке/в структуре, остальное — куча.

**Рекомендация: (b), вендорить в `firmware/components/` (не тянуть Component Manager ради
одного компонента), с явным `FrontendConfig`, а не с дефолтами.** Дефолты компонента —
25 мс окно, 32 канала, PCAN выключен (`src/window_util.c`, `src/filterbank_util.c`,
`src/pcan_gain_control_util.c` в репозитории компонента), то есть **не совпадают с обучением**.
Обязательные override:

```c
FrontendFillConfigWithDefaults(&cfg);
cfg.window.size_ms = 30;
cfg.window.step_size_ms = 10;
cfg.filterbank.num_channels = 40;
cfg.pcan_gain_control.enable_pcan = 1;
cfg.log_scale.enable_log = 1;
```

Остальные поля уже совпадают с таблицей §2.1.

### 2.3 Измерение (хост, macOS arm64)

Собрал `src/*.c` компонента v1.2.3, скормил 12 740 сэмплов (0,796 с, WAV
`wakeword/work/smoke/piper-denis__kvadra__0007.wav`), сравнил с `pymicro-features` 2.0.2:

- `sizeof(FrontendState)` = **240 Б**;
- куча после `FrontendPopulateState` = **11 384 Б** (не освобождается до `FrontendFreeStateContents`);
- кадров: **77 × 40** в обоих;
- `uint16` диапазон: **0…652**, насыщения нет;
- `pymicro` возвращает float, уже делённый на 25,6; после умножения на 25,6 массивы
  **совпадают точно** (`array_equal == True`, max error 0.0).

Вывод: код компонента и код тренера — один и тот же алгоритм; **бит-в-бит достижим**, если
повторить конфиг и не менять fixed-point код.

### 2.4 Пересчёт в int8 (важная деталь)

Модель ждёт int8 со scale 26/255 и zp −128. Тренер в `inference.py::quantize_input_data`
делает `data / scale + zp` и `astype(int8)`, то есть **усечение к нулю**, а не округление
(данные положительные, значит floor). С учётом `0.0390625 = 5/128` точная целочисленная
формула:

```c
q = (int)((raw * 1275) / 3328) - 128;   /* raw = uint16 0..670, деление целочисленное */
if (q < -128) q = -128;
if (q >  127) q =  127;
```

Проверено: совпадает с `float32`-путём тренера для всех `raw` 0…699 без расхождений.
ESPHome использует другую формулу — `(raw*256 + 333)/666 - 128` — это округление с
приближённым делителем; она отличается на ±1 для 282 из 700 значений. На одном тестовом
клипе обе дали одинаковые вероятности, но для воспроизведения опубликованных `sweep.csv`
нужна **усекающая** формула выше (её же использовал `evaluate.py` стенда).

---

## 3. Рантайм инференса

### 3.1 Компоненты и версии

| компонент | версия | совместимость |
|---|---|---|
| `espressif/esp-tflite-micro` | **1.4.4** (2026-12-01) | `idf >= 5.1`; README поддерживает `release/v5.5` — наш IDF 5.5.6 |
| `espressif/esp-nn` | **≥1.5.0** (доступна 1.6.0) | требование манифеста `^1.5.0`; S3 — ассемблерные SIMD-ядра |

Оба — Apache-2.0. `esp-tflite-micro` уже содержит `signal/` (FFT и т.п.), но **microfrontend
в нём нет** — поэтому фронтенд отдельный.

### 3.2 Resolver

```c
static tflite::MicroMutableOpResolver<13> resolver;
resolver.AddCallOnce(); resolver.AddVarHandle(); resolver.AddReshape();
resolver.AddReadVariable(); resolver.AddStridedSlice(); resolver.AddConcatenation();
resolver.AddAssignVariable(); resolver.AddConv2D(); resolver.AddDepthwiseConv2D();
resolver.AddSplitV(); resolver.AddFullyConnected(); resolver.AddLogistic();
resolver.AddQuantize();
```

Порядок не важен. `AddSplitV` обязателен: без него `AllocateTensors()` вернёт ошибку на
операторе 23.

### 3.3 Resource variables

Модель использует `VAR_HANDLE`. Если передать в `MicroInterpreter` `nullptr`, граф упадёт на
подготовке. Нужно явно:

```c
static uint8_t var_arena[1024] __attribute__((aligned(16)));
auto *var_alloc = tflite::MicroAllocator::Create(var_arena, sizeof var_arena);
auto *vars = tflite::MicroResourceVariables::Create(var_alloc, 8);
tflite::MicroInterpreter interp(model, resolver, arena, arena_size, vars);
```

Почему 1 024 Б достаточно: в этой арене живут только объект `MicroResourceVariables` и массив
из 8 структур `MicroResourceVariable`; сами данные переменных (4 176 Б) выделяются в
**основной** арене через `context->AllocatePersistentBuffer` (см.
`micro_resource_variable.cc::Allocate`). ESPHome использует ровно
`STREAMING_MODEL_VARIABLE_ARENA_SIZE = 1024` и `Create(ma_, 20)`.

### 3.4 Арена: internal или PSRAM

- Модель крошечная: **23 776 MAC** на инференс (посчитано по весам: 6 400 + 1 024 + 160 + 224 +
  352 + 4 096 + 288 + 480 + 4 096 + 1 472 + 4 096 + 1 088), 26 049 параметров
  (`work/train/kvadra/model_summary.txt`).
- При 33 инференсах/с на ESP32 (без SIMD) ESPHome измерила 13,3 мс с ареной в PSRAM против
  3,7 мс в internal RAM (PR #20529, ESP32-WROVER, модель 60 968 Б). На S3 с esp-nn абсолютные
  времена другие, но соотношение «PSRAM медленнее в 2–4 раза» сохраняется.
- 30 КБ internal — это половина свободной внутренней RAM при включённых Wi-Fi+BLE (по навыку
  `memory-budget`: ~79 КБ свободно, минимум ~43 КБ). Более того, `bt.c` не запускает BLE, если
  свободно <48 КБ; арена в internal может сделать включение Bluetooth невозможным.

**Решение: арена и var-arena в PSRAM, веса — в flash.** Даже при 4-кратном замедлении один
инференс остаётся ~1–2 мс на 30 мс, то есть 3–7 % ядра. Если на плате окажется, что PSRAM-арена
даёт рывки, есть резерв: уменьшить арену до фактических ~20 КБ и перенести её в internal только
при выключенном BLE (не рекомендую как базовый режим).

Веса: `const uint8_t kvadra_tflite[]` в `.rodata` (flash, XIP через кэш), RAM = 0.
Копировать веса в internal, как делает `prefer_internal_ram` в ESPHome, нам нельзя: это ещё
31 КБ.

### 3.5 Latency и CPU (оценки)

- **Инференс**: 23,8 тыс. MAC; esp-nn S3 делает 1×1 conv со скоростью ~38× быстрее ANSI C
  (README esp-nn). При 240 МГц это **[оценка] 0,2–0,6 мс** на вызов, включая 55 операторов
  и служебный оверхед TFLM.
- **Фронтенд**: 512-точечный FFT + 40-канальный фильтрбанк каждые 10 мс —
  **[оценка] 0,5–1,0 мс** на блок (5–10 % ядра).
- Итого сервис: **[оценка] 6–12 % одного ядра**, средняя нагрузка <1 мс на 10-мс блок.
  Это нужно подтвердить `esp_timer`-замерами на плате (см. §5.7).

Опубликованные ориентиры: ESPHome на ESP32-S3 выполняет инференс microWakeWord «меньше 10 мс»
(README предшественника), а на ESP32-WROVER с моделью 61 КБ и PSRAM-ареной занимала ~64 % ядра;
internal-арена снижала до ~33 % (PR #20529). У esp-nn на S3 опубликованы 54 мс для person
detection и 329 мс для MobileNetV3 — это модели на порядки тяжелее нашей (23,8 тыс. MAC против
сотен миллионов), поэтому проценты несопоставимы; наши оценки нужно подтвердить замером.

### 3.6 Почему не ESP-SR WakeNet

ESP-SR v2.6/WakeNet10 умеет русский и допускает кастомные слова, но обучение идёт через
процесс Espressif (TTS pipeline / submission agreement), модель приходит бинарным блобом,
лицензия репозитория — «Other», а не Apache-2.0. Мы не можем обучить «Квадру» локально,
воспроизвести обучение или отдать модель в репозиторий; плюс AFE/WakeNet тянут заметно
больше flash и RAM. Наш стенд уже даёт Apache-2.0-совместимый артефакт, поэтому ESP-SR —
только резервный вариант, если microWakeWord не вытянет качество.

---

## 4. Звуковой тракт

### 4.1 Пины и чипы (факты)

`firmware/components/board/include/board.h:55-62`:

| сигнал | GPIO | примечание |
|---|---|---|
| `I2S_MCLK` | 42 | общий для ES8311 и ES7210 |
| `I2S_SCLK` (BCLK) | 9 | общий |
| `I2S_LRCK` (WS) | 45 | общий |
| `I2S_DSDIN` | 8 | ESP32 → ES8311 (playback) |
| `I2S_ASDOUT` | 10 | ES7210 → ESP32 (capture) |
| `PA_CTRL` | 46 | усилитель |

ES7210 на shared I2C (`BOARD_I2C_ADDR_ES7210 0x40`), шина 400 кГц, SDA 15 / SCL 14.
По схеме (`docs/hw/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf`, U7) к ES7210 заведены
MIC1…MIC4, а `SDOUT1/TDMOUT` через 51 Ом идёт на GPIO10. Плата заявлена как dual-microphone
(документация Waveshare); **[предположение]** реально распаяны MIC1/MIC2, а MIC3/MIC4 —
входы AEC/резерв (проверить прозвонкой/уровнем сигнала).

**Критично:** MCLK/BCLK/LRCK физически общие с ES8311. Нельзя поднять два независимых I2S-
периферика на одни и те же пины. Пока сервис микрофона работает, шина должна быть одна:
16 кГц, stereo, ES7210 slave, ESP32 master. Будущее воспроизведение через ES8311 должно либо
идти по той же шине на 16 кГц (для речи приемлемо), либо переключать всю шину на 48 кГц и
ресемплировать микрофон (дорого). Это необходимо решить до появления плеера.

### 4.2 Формат ES7210

- Стандартный I2S (Philips), 2 слота: `SDOUT1` = MIC1 (left) / MIC2 (right).
  Это дефолт ES7210 и совместимо с ES8311 на той же шине.
- Альтернатива — TDM 4 слота (`tdm: true` в ESPHome; пример IDF
  `peripherals/i2s/i2s_codec/i2s_es7210_tdm`): 4×16 бит на кадр, 8 Б/кадр. Для wake word не
  нужна: лишние 2 канала × 2 Б × 16 000 = 64 КБ/с трафика и DMA, и TDM-кадр не совместим со
  stereo-ES8311.
- 16 кГц напрямую: да. MCLK = 256·16 000 = **4,096 МГц**. В таблице коэффициентов
  вендорского драйвера есть строка `{4096000, 16000, adc_div=1, dll=1, doubler=1, osr=0x20,
  lrckh=0x01, lrckl=0x00}` (`es7210.cpp`, Waveshare demo). Делитель I2S по умолчанию
  (PLL_160M) даёт 160/4,096 = 39,0625 — точно представимо 8.8-дробным делителем, APLL не
  обязателен.

### 4.3 Инициализация ES7210 по I2C

Последовательность из вендорского демо (`examples/arduino/06_ES7210/es7210.cpp`,
`es7210_adc_init`, лицензия ESPRESSIF MIT; код не копируем, повторяем регистры):

```
0x00 = 0xFF, 0x00 = 0x41        reset, release
0x01 = 0x1F                     все ADC clock off
0x09 = 0x30, 0x0A = 0x30        state cycles
0x40 = 0xC3                     analog power, VDDA 3.3 В
0x41 = 0x70, 0x42 = 0x70        MIC bias 2.87 В
0x07 = 0x20                     OSR
0x02 = 0xC1                     adc_div=1, doubler=1, dll=1
0x04 = 0x01, 0x05 = 0x00        LRCK divider для 4,096 МГц / 16 кГц
0x11: bits 16 → 0x60, fmt I2S → 0x00 (маска 0xFC)
0x12 = 0x00                     SDOUT1 = ADC1/2
0x43/0x44: gain (0..14 = 0…37,5 дБ), bit4 = 1 (enable MIC1/MIC2)
0x4B = 0x00                     питание MIC1/2
0x01 &= ~0x0B                   включить клоки ADC1/2
0x06 = 0x00; 0x47/0x48 = 0x00   старт
```

Гейн: ESPHome по умолчанию 24 дБ; вендорское демо ставит MIC1/2 0 дБ, MIC3/4 37,5 дБ.
Для нашей платы начинать с **24 дБ** на MIC1 и подбирать по RMS на живой речи (0,5–3 м).
Усиление влияет только на аналоговый уровень; фронтенд имеет PCAN, поэтому запас по гейну
некритичен, но клиппинг на громкой речи испортит признаки.

### 4.4 I2S RX в IDF 5.5

```c
i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
chan.dma_desc_num  = 3;      /* 30 мс запаса */
chan.dma_frame_num = 160;    /* 10 мс */
i2s_new_channel(&chan, NULL, &rx);

i2s_std_config_t std = {
  .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(16000),   /* clk_src PLL_160M */
  .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                  I2S_SLOT_MODE_STEREO),
  .gpio_cfg = { .mclk = BOARD_I2S_MCLK, .bclk = BOARD_I2S_SCLK,
                .ws = BOARD_I2S_LRCK, .dout = -1, .din = BOARD_I2S_ASDOUT },
};
std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
i2s_channel_init_std_mode(rx, &std);
i2s_channel_enable(rx);
```

Размер DMA считается по формуле из документации IDF:
`dma_buffer_size = dma_frame_num * slot_num * slot_bit_width / 8`
(`docs/en/api-reference/peripherals/i2s.rst`, раздел про DMA). Для 160 кадров, 2 слота,
16 бит: **640 Б на дескриптор**, 3 дескриптора = **1 920 Б**. Это внутренняя DMA-память,
в PSRAM её класть нельзя.

Чтение: `i2s_channel_read(rx, buf, 640, &n, pdMS_TO_TICKS(20))` раз в 10 мс. Буфер —
`int16_t raw[320]` (L,R,L,R…), затем downmix в `int16_t pcm[160]`:

```c
for (int i = 0; i < 160; i++) pcm[i] = raw[2*i];   /* MIC1 = left */
```

Если окажется, что MIC1 — правый канал, поменять индекс на `2*i+1` (проверяется по RMS при
постукивании по микрофону). Среднее двух каналов не использовать: фазовые различия и шум
второго микрофона только ухудшат признаки.

При старте обязательно `i2s_channel_preload_data`/несколько чтений и отбрасывание первых
блоков: ES7210 после включения выдаёт мусор ~10–20 мс.

### 4.5 Питание и полный останов

- ES7210 в рабочем режиме на 16 кГц потребляет **63 мВт** (даташит, normal operation,
  VDDA 3.3 В). Вместе с аналоговыми микрофонами это основная статья расхода сервиса.
- Стоп: записать `0x47..0x4A = 0xFF`, `0x4B = 0xFF`, `0x4C = 0xFF`, `0x01 = 0x7F`, `0x06 = 0x07`
  (вендорский `es7210_stop`), затем `i2s_channel_disable` + `i2s_del_channel`. После удаления
  канала MCLK/BCLK/WS перестают генерироваться, DMA-буферы (1 920 Б) возвращаются в heap.
- I2C-шину и остальные устройства не трогаем. ES8311 остаётся в своём состоянии; если он
  держит MCLK включённым — это его собственное потребление, к микрофону не относится.
- Проверка: ток платы при `mic=0` должен вернуться к baseline (разница <1 мА), при `mic=1` —
  вырасти примерно на 20–25 мА (63 мВт при 3,3 В ≈ 19 мА плюс микрофоны).

---

## 5. Дизайн сервиса

### 5.1 Файлы и публичный контракт

Новый файл `firmware/components/os/voice.c` (+ объявления в `os_internal.h`):

```c
void voice_start(void);              /* из os_start(): регистрирует настройку */
void voice_set_enabled(bool on);     /* из shell.c при OS_SETTING_MIC */
```

`os.h`: добавить `OS_EVT_WAKE_WORD` в `os_event_id_t` (после `OS_EVT_BT_SCAN_DONE`).
Семантика: `value` = средняя вероятность окна 0…255 (uint8), `key` = `"kvadra"`.
Отдельного API для приложений пока не нужно: приложение голосового ассистента подписывается
на событие, как лаунчер на `OS_EVT_TIME_TICK`.

Хук в `shell.c::events_update` (рядом с `OS_SETTING_MIC`, строка ~1260):

```c
} else if (!strcmp(e.key, OS_SETTING_MIC)) {
    voice_set_enabled(e.value != 0);
    cc_button_update(&s.mic_btn, e.value);
    bar_layout();
}
```

`os_start()` вызывает `voice_start()` после `bt_start()`; если `mic=1`, сервис стартует
сразу (прогрев 3 с), иначе не занимает ни байта.

### 5.2 Задача и цикл

Одна задача:

| параметр | значение | почему |
|---|---|---|
| имя | `voice` | |
| ядро | **0** | core 1 занят UI-задачей (prio 5) и рендером кадра; core 0 — радио/консоль, но у них нет 16,6-мс дедлайна |
| приоритет | **2** | ниже `ui2` (5) и `bt` (4); выше консоли (1). UI всегда вытесняет сервис |
| стек | **4 096 Б internal** | TFLM + esp-nn + фронтенд; замерить high-water mark, при запасе уменьшить до 3 КБ |
| период | 10 мс (чтение I2S блокирующее) | один блок = 160 сэмплов |

Цикл:

```
пока enabled:
    read 640 Б (10 мс) из I2S
    downmix → 160 int16
    FrontendProcessSamples(...)          // может вернуть 0 или 1 кадр
    если кадр:
        q[40] = int8(raw[40])            // §2.4
        input[40*slot] = q
        slot++
        если slot == 3:
            slot = 0
            Invoke()
            p = output_uint8
            window[pos] = p; pos = (pos+1)%5
            если warmup > 0: warmup--
            иначе если cooldown > 0: cooldown--
            иначе если sum(window) > 252*5:
                publish OS_EVT_WAKE_WORD (value = sum/5)
                cooldown = 100; memset(window, 0)
```

Никакого отдельного «кольца признаков» не нужно: входной тензор `[1,3,40]` (120 Б в арене)
сам является кольцом на 3 кадра. Дополнительный буфер — только `int8_t q[40]` (40 Б).
Это меньше памяти и меньше копирований, чем схема «ring → memcpy в тензор».

### 5.3 Старт/стоп и жизненный цикл

`voice_set_enabled(true)`:

1. если уже работает — ничего;
2. `i2c` уже поднят `board_init()`, ES7210 пишется по регистрам §4.3;
3. настраивается I2S RX (1 920 Б DMA);
4. `FrontendPopulateState` (11 384 Б PSRAM);
5. `heap_caps_malloc(30000, MALLOC_CAP_SPIRAM)` — арена;
6. `var_arena[1024]` в PSRAM/статике;
7. `MicroInterpreter` + `AllocateTensors()` + лог `arena_used_bytes()`;
8. создаётся задача `voice`, `warmup = 100`.

Ошибка на любом шаге → лог, освобождение уже выделенного, сервис остаётся выключенным;
настройка микрофона при этом не меняется (пользователь видит «микрофон включён», но в логе
причина). Это лучше, чем падать или молча не работать.

`voice_set_enabled(false)`: выставить `stop_requested`, разбудить задачу (semaphore/notify).
Задача сама: ES7210 stop → I2S disable/delete → `FrontendFreeStateContents` → удалить
интерпретатор → `free(arena)` → `vTaskDelete(NULL)`. Так весь стек задачи (4 КБ) тоже
возвращается. Создание/удаление задачи из UI-потока занимает десятки микросекунд и не
блокирует кадр; тяжёлая инициализация (I2C-запись ES7210, `AllocateTensors`) идёт уже в
задаче.

Гонки: `enabled` и `stop_requested` — `_Atomic bool`. Повторное `voice_set_enabled(true)`
во время остановки ставит флаг «перезапустить после очистки», а не создаёт вторую задачу.

### 5.4 Бюджет памяти

| буфер | байт | где | когда освобождается |
|---|---:|---|---|
| I2S DMA (3 × 640) | **1 920** | internal (DMA) | `i2s_del_channel` |
| стек задачи `voice` | **4 096** | internal | `vTaskDelete` |
| TCB + объект I2S-канала + глобалы | **~400** | internal | удаление задачи/канала |
| `FrontendState` | 240 | стек задачи | — |
| куча фронтенда (окно, FFT, фильтрбанк, LUT) | **11 384** | PSRAM | `FrontendFreeStateContents` |
| tensor arena | **30 000** | PSRAM | `free` |
| var arena | **1 024** | PSRAM | `free` |
| модель `kvadra.tflite` | **62 624** | **flash** (`.rodata`) | никогда (не RAM) |
| код TFLM + esp-nn + фронтенд | ~100–180 КБ **[оценка]** | flash | — |

В таблице не выделены `int16_t raw[320]` (640 Б) и `int16_t pcm[160]` (320 Б) — они лежат
в стеке задачи и входят в 4 096 Б; `int8_t q[40]` (40 Б) — тоже стек. Отдельного кольца
признаков нет.
**Итого internal: ≈6,4 КБ** (минимум реального: 3 дескриптора + стек 3 КБ + ~0,3 КБ ≈ 5,2 КБ).
**PSRAM: ≈42,4 КБ.** **Flash: 62,6 КБ модель + код.**

Для сравнения: внутренняя RAM при Wi-Fi+BLE — ~79 КБ свободно, минимум ~43 КБ. 6,4 КБ не
мешают ни BLE, ни TLS, ни дисплею. Арена в PSRAM принципиально: 30 КБ internal сделали бы
невозможным запуск BLE (`bt.c` требует 48 КБ свободными).

### 5.5 CPU, ядро и кадровый бюджет

- UI: `ui` — core 1, prio 5, стек 16 КБ; `ui2` — core 0, prio 5, стек 8 КБ
  (`firmware/components/os/frame.c:29-34`). Кадр 16,6 мс, рендер идёт полосами на обоих ядрах.
- `voice` на core 0 prio 2: `ui2` (prio 5) всегда вытесняет сервис, поэтому рендер не
  страдает. Сервис может быть вытеснен `bt` (prio 4) и Wi-Fi-задачами; запас DMA 20 мс
  (3 дескриптора × 10 мс) покрывает это с большим запасом.
- **[оценка] 6–12 % одного ядра** в среднем, пики <1 мс. Это надо подтвердить на плате:
  `voice` логирует `esp_timer`-время фронтенда и `Invoke()` раз в секунду (см. §5.7).

### 5.6 Латентность

| этап | задержка |
|---|---:|
| окно фронтенда | 30 мс |
| ожидание третьего кадра | 0–20 мс |
| окно 5 инференсов | 150 мс |
| инференс | <2 мс |
| **итого после конца слова** | **≈180–210 мс** |
| прогрев после включения микрофона | 3 с |
| cooldown после срабатывания | 3 с |

### 5.7 Проверка без произнесения слова

Нужны три уровня.

1. **`voice status`** — состояние, размер арены (`arena_used_bytes`), свободная internal/PSRAM,
   счётчики блоков/инференсов/срабатываний, среднее время фронтенда и `Invoke()`.

2. **`voice replay <path>`** — прочитать WAV 16 кГц/моно/16 бит из `/storage` (или встроенный
   тестовый WAV, см. ниже), прогнать через **тот же** путь «frontend → q → слоты → Invoke»,
   минуя I2S, и напечатать:

   ```
   V frame=12 p=3 avg=1 max=23
   V frame=13 p=87 avg=35 max=87
   ...
   ok replay frames=77 triggers=1
   ```

   Для CI удобнее встроить короткий WAV в flash (`EMBED_FILES test_kvadra.wav`, ~32 КБ на 1 с)
   и команду `voice selftest`: она не зависит от SD и файловой системы. `/storage`-вариант
   нужен для произвольных записей с телефона/ПК.

   Во время replay живой захват надо приостановить (не читать I2S), иначе состояние модели
   смешается. После replay — сброс интерпретатора и `warmup = 100`.

3. **`voice dump <path>`** — записать сырые uint16-признаки (40 значений на кадр,
   little-endian) в файл. На хосте:

   ```bash
   python - <<'EOF'
   import numpy as np
   from pymicro_features import MicroFrontend
   # ... прогнать тот же WAV через pymicro-features 2.0.2 ...
   board = np.fromfile("feat.bin", dtype="<u2").reshape(-1, 40)
   print("equal:", np.array_equal(stand, board), "frames:", len(board))
   EOF
   ```

   Ожидание — **0 расхождений** (проверено на хосте: бит-в-бит). Если есть расхождения,
   искать: другой `FrontendConfig`, другой размер окна/канала, `USE_ESP32`-ветку с PSRAM,
   иное число сэмплов на вызов. Допуск 0 LSB, не «±1»: fixed-point детерминирован.

4. **Порог**: `voice cutoff 0.90` — временно переопределить cutoff (не в NVS), чтобы на живой
   речи сравнить recall/FA до пересборки.

5. **Проверка отказа**: `voice replay` на WAV с тишиной/шумом не должен давать срабатываний;
   `voice replay` на записи слова — ровно одно (cooldown 3 с).

### 5.8 Эмулятор

В QEMU ES7210 нет. `voice_start` должен ловить ошибку I2C/инициализации и писать
`unavailable: no ES7210 (emulator)`, как `wifi_start`/`bt_start` при отсутствии радио.
`voice replay`/`selftest` можно разрешить и в эмуляторе (они не трогают I2S), но TFLM под
QEMU будет медленным; для CI это опционально.

---

## 6. Риски, unknowns и план внедрения

### 6.1 Риски

| # | риск | влияние | что делать |
|---|---|---|---|
| 1 | **Общая шина I2S с ES8311** | нельзя одновременно играть 48 кГц и слушать 16 кГц | зафиксировать 16 кГц на всю шину; плеер — только 16 кГц или переключение режима с ресемплингом |
| 2 | **Качество модели v1** | `sweep.csv`: при 0,99 recall 21 %, при 0,05 — 98 % и 42 FA/ч; `kvadra-v1` обучена только на синтезе | не лечится рантаймом; нужны живые записи «Квадра» и v2; на время разработки cutoff override |
| 3 | **Арена в PSRAM медленнее** | инференс 2–4× медленнее internal | замерить; при проблеме уменьшить арену и/или перенести в internal при выключенном BLE |
| 4 | **Неизвестно, какой MIC — left** | признаки с другого микрофона | определить по RMS при постукивании; константа в `voice.c` |
| 5 | **Гейн ES7210** | клиппинг или слишком тихо | начать с 24 дБ, измерить RMS на 0,5/1/3 м, при необходимости 30 дБ |
| 6 | **TFLM 1.4.4 + streaming vars** | `AllocateTensors` может не найти арену/переменные | прогнать на хосте/плате с `arena_used_bytes`, fallback 1.5×/2× как в ESPHome |
| 7 | **Flash-рост TFLM+esp-nn** | OTA-раздел/размер прошивки | померить `idf.py size-components`; при необходимости `-Os` и отключить лишние kernels |
| 8 | **Быстрое переключение mic on/off** | гонка задач, утечка DMA/PSRAM | state machine + `_Atomic`, тест 100 переключений с проверкой heap |
| 9 | **Эмулятор** | нет ES7210 | graceful unavailable, replay-путь отдельно |
| 10 | **ES7210 stop не проверен** | микрофон остаётся включённым, ток не падает | измерить ток до/после, логировать чтение регистра 0x01/0x06 |

### 6.2 План по маленьким задачам

Каждая задача самодостаточна и может быть отдана отдельному агенту.

**V1. Аудио-тракт и запись (без TFLM).**
- Добавить `firmware/components/os/audio.c` (или `board_audio.c`): I2S STD RX 16 кГц stereo,
  ES7210 init/stop по §4.3, downmix, кольцевой буфер 100 мс.
- Консоль: `audio rms` (средний/пиковый уровень за 100 мс), `audio rec <sec> <path>` — сырой
  PCM или WAV в `/storage`.
- **Приёмка**: 60 с записи без underrun (`i2s_channel_read` не таймаутит), RMS растёт от речи,
  `audio rec` открывается на ПК и слышна речь, ток при `audio stop` падает.

**V2. Фронтенд и дамп признаков.**
- Вендорить `esp-micro-speech-features` 1.2.3 в `firmware/components/`, обёртка
  `voice_features.c` с точным конфигом §2.2.
- Консоль: `voice feat <path>` — прогнать WAV из `/storage`, записать `feat.bin` (uint16×40).
- **Приёмка**: для тестового WAV `feat.bin` совпадает с `pymicro-features` 2.0.2 **бит-в-бит**
  (0 расхождений), куча фронтенда после populate = 11 384 Б ± 0, free после stop возвращается.

**V3. TFLM и probe арены.**
- Добавить `espressif/esp-tflite-micro` 1.4.4 и `esp-nn` в `idf_component.yml`; встроить
  `kvadra.tflite` через `EMBED_FILES`.
- `voice_model.c`: resolver на 13 операторов, variable arena 1 КБ, `AllocateTensors`,
  `arena_used_bytes`, `Invoke` на заранее подготовленных признаках.
- **Приёмка**: `AllocateTensors == kTfLiteOk`; лог `arena_used=…` (ожидаемо 20–24 КБ);
  вероятности на признаках тестового WAV совпадают с хостом (`ai-edge-litert`) для тех же
  int8-входов (0 расхождений); `ResetVariableTensors`/новый интерпретатор даёт одинаковый
  результат при повторном прогоне.

**V4. Сервис, настройка, событие.**
- `voice.c`: задача, старт/стоп по `OS_SETTING_MIC`, `OS_EVT_WAKE_WORD`, логика окна/прогрева/
  cooldown, освобождение всего при выключении.
- Хук в `shell.c`, вызов в `os_start`, объявление в `os_internal.h`, событие в `os.h`.
- **Приёмка**: `mic=0 → mic=1` поднимает сервис (лог, heap −42 КБ PSRAM, −6,4 КБ internal),
  `mic=1 → 0` возвращает ровно эти байты (сравнить `mem` до/после 10 раз); кадры не пропускаются
  (STATS `missed` не растёт); событие приходит в приложение.

**V5. Replay/selftest и журнал вероятностей.**
- `voice replay <path>`, `voice selftest` (встроенный WAV), `voice log 0|1`,
  `voice cutoff <0.0…1.0>`.
- **Приёмка**: на записи «Квадра» ровно 1 событие, на тишине/шуме 0; журнал показывает
  рост `p` в районе слова; повторный replay без сброса состояния не даёт ложного второго
  срабатывания (проверка cooldown).

**V6. Детектор и порог.**
- Свести логику к точному контракту §1.5; проверить `sum > 252*5`, окно 5, прогрев 100.
- **Приёмка**: 100 replay одного и того же WAV → ровно 100 событий (не 200); задержка
  <300 мс от конца слова (по меткам в логе).

**V7. Питание и устойчивость.**
- ES7210 stop, удаление I2S, 100 циклов on/off, замер тока и heap.
- **Приёмка**: ток в покое возвращается к baseline; утечек нет (internal/PSRAM после цикла
  равны исходным); после 100 циклов сервис всё ещё детектирует.

**V8. Полевой тест.**
- 24 ч в комнате с ТВ/музыкой, счётчик ложных срабатываний и пропусков, сравнение cutoff.
- **Приёмка**: FA/ч и recall зафиксированы в `docs/research/` или PLAN; выбран релизный cutoff.

### 6.3 Открытые вопросы к родителю

1. **Плеер**: согласны ли на всю I2S-шину 16 кГц (речь) или нужен режим 48 кГц с переключением
   и ресемплингом микрофона? От этого зависит, может ли `voice` владеть портом монопольно.
2. **Какую модель шипим**: `kvadra-v1` с cutoff 0,99 (0 FA/ч, recall ~21 % по `sweep.csv`) или
   более агрессивный порог 0,90–0,95 с FA? Нужно продуктовое решение до прошивки.
3. **Событие**: достаточно `OS_EVT_WAKE_WORD` с `value = p` и `key = "kvadra"`, или сразу нужен
   `OS_EVT_VOICE_STATE` (слушает/прогрев/ошибка) для иконки в статус-баре?
4. **Ядро**: core 0 (радио) выбран из-за UI на core 1; если появятся тяжёлые фоновые задачи на
   core 0, сервис можно перенести на core 1 с приоритетом 2 — UI всё равно выше.

---

## Приложение: что и как проверено

- Разобран flatbuffer `kvadra-v1/kvadra.tflite` парсером `tflite` (Python): вход/выход,
  квантование, 13 операторов, 6 resource variables (4 176 Б), пик живых тензоров (5 248 Б),
  stride первой свёртки (3), MAC (23 776).
- Прочитаны `wakeword/export.py`, `train.yaml`, `training_config.yaml`, `model_summary.txt`,
  `kvadra.json`, `sweep.csv`, `tflite_streaming_roc.txt`.
- Собран и запущен на хосте фронтенд `espressif/esp-micro-speech-features` v1.2.3:
  `sizeof(FrontendState)=240`, куча `11 384 Б`, 77 кадров, диапазон 0…652; сравнение с
  `pymicro-features` 2.0.2 — точное совпадение после умножения на 25,6.
- Собраны и проверены формулы квантования признаков (усечение тренера vs округление ESPHome).
- Модель прогнана через `ai-edge-litert` на признаках тестового WAV: выход uint8, свежий
  интерпретатор обязателен (иначе состояние переносится между прогонами).
- Прочитаны исходники ESPHome `micro_wake_word` (GPLv3 — только как описание, не копирование),
  `esp-tflite-micro` 1.4.4, `esp-nn`, IDF 5.5 `i2s.rst`, даташит ES7210, демо Waveshare.
- На железе ничего не запускалось; все «плата»-пункты — план проверки.

## Источники

- `wakeword/models/kvadra-v1/kvadra.json`, `kvadra.tflite`, `sweep.csv`;
  `wakeword/export.py`; `wakeword/train.yaml`;
  `wakeword/work/train/kvadra/{training_config.yaml,model_summary.txt}`.
- `docs/research/microwakeword.md` — предыдущее исследование (контракт microWakeWord, лицензии,
  ESPHome-рантайм).
- `firmware/components/board/include/board.h:55-62`; `docs/hw/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf`.
- `firmware/components/os/include/os.h:72-79,102`; `firmware/components/os/shell.c:1260`;
  `firmware/components/os/frame.c:29-34`; навык `.agents/skills/memory-budget/SKILL.md`.
- pymicro-features 2.0.2: `src/micro_features.cpp` (`create_frontend`), `inference.py`,
  `audio_utils.py`.
- esp-micro-speech-features v1.2.3: `https://github.com/esphome-libs/esp-micro-speech-features`
  (Apache-2.0), `src/frontend_util.c`, `src/window_util.c`, `src/filterbank_util.c`.
- esp-tflite-micro 1.4.4: `https://components.espressif.com/components/espressif/esp-tflite-micro`,
  `https://github.com/espressif/esp-tflite-micro` (README: поддержка `release/v5.5`;
  `micro_resource_variable.cc`; `micro_mutable_op_resolver.h`).
- esp-nn: `https://github.com/espressif/esp-nn` (Apache-2.0; SIMD S3; таблица ускорений).
- ESPHome micro_wake_word: `https://esphome.io/components/micro_wake_word/`,
  `streaming_model.cpp`, `preprocessor_settings.h`, PR #20529 (internal RAM: 13,3 → 3,7 мс,
  64 % → 33 % ядра на ESP32-WROVER), PR #22781 (сброс состояния).
- IDF 5.5 I2S: `https://docs.espressif.com/projects/esp-idf/en/release-v5.5/esp32s3/api-reference/peripherals/i2s.html`
  (формула DMA, full-duplex, TDM).
- IDF example `peripherals/i2s/i2s_codec/i2s_es7210_tdm` (release/v5.5).
- ES7210 datasheet: `https://files.waveshare.com/wiki/common/ES7210_DS.pdf`
  (4 канала, MCLK/LRCK=256, 63 мВт при 16 кГц).
- Waveshare ESP32-S3-Touch-AMOLED-2.16: `https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-2.16`
  (dual-mic, пины), демо `examples/arduino/06_ES7210/es7210.cpp` (ESPRESSIF MIT).
- ESP-SR: `https://github.com/espressif/esp-sr` (WakeNet10, русский, кастомные слова через
  процесс Espressif; лицензия «Other»).

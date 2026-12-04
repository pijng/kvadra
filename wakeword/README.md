# Wake word «Квадра» — стенд обучения microWakeWord

Кастомная wake word для ESP32-S3 на [microWakeWord](https://github.com/OHF-Voice/micro-wake-word).
Данные пока **синтетические** (TTS), реальные записи добавим на следующем этапе.

Артефакт — один int8 `.tflite` (stateful streaming, v2) + JSON-манифест:
16 кГц моно, кадр 40 каналов × 30 мс, шаг **10 мс**, окно решения 5 × 30 мс.
Код и скрипты — в `wakeword/`; загрузки, venv, голоса, клипы, признаки — в
`wakeword/work/` (в `.gitignore`).

## Стадии

| # | Стадия | Состояние |
|---|---|---|
| 1 | Стенд: venv, microWakeWord, TTS-голоса, генератор позитивов, smoke-проверка фронтенда | **готово** |
| 2 | Данные: QA произношения, 16.7k позитивов (28 голосов), near-miss, Common Voice 8.6 ч, RuLS 29.4 ч, speech/noise/ambient, признаки 10 мс, speaker-disjoint split | **готово** (Golos/AudioSet нет) |
| 3 | Обучение MixedNet (`microwakeword.model_train_eval`, stride 3), варианты v1 | **готово** (`models/kvadra-v1/`) |
| 4 | Экспорт int8 `.tflite` + манифест (`trained_languages: ["ru"]`, cutoff по ROC) | **готово** |
| 5 | Проверка на реальных записях и на устройстве | — |

## Быстрый старт

Нужны: macOS arm64, `python3.11` в `PATH`, `git`, `ffmpeg`, ~6 ГБ в `wakeword/work`.

```bash
cd wakeword
./setup.sh          # venv + microWakeWord (пин по коммиту) + проверка импортов
./voices.sh         # Piper denis/dmitri + Silero v5 CIS base + список ru_* голосов
./data.sh           # этап 2: генерация, QA, split, признаки (идемпотентно)
```

Отдельные шаги:

```bash
./work/venv/bin/python gen_positives.py --count 20 --out work/smoke
./work/venv/bin/python smoke.py --dir work/smoke --listen
./work/venv/bin/python qa_positives.py --dir work/smoke --mode positive
./work/venv/bin/python gen_dataset.py positives --count 2000 --jobs 8
./work/venv/bin/python features_positives.py --splits validation
./work/venv/bin/python negatives.py --source fleurs,fma,tts,hard
```

`SKIP_DOWNLOADS=1 ./data.sh` собирает всё из уже скачанного (офлайн).
`data.sh` держит все кэши внутри `work/cache` (`HF_HOME`, `HF_DATASETS_CACHE`,
`TORCH_HOME`, `PIP_CACHE_DIR`), удаляет сырые загрузки после записи признаков и
останавливается, если свободного места остаётся меньше 3 ГБ.

## Генератор позитивов

`gen_positives.py` синтезирует фразу, обрезает тишину, добавляет поля
100–200 мс, приводит к 16 кГц моно int16 и пишет WAV. Имя файла кодирует
голос, фразу и вариант: `silero-ru_zhadyra__kvadra__base__0007.wav`.
Повторный запуск идемпотентен (`--overwrite` — перегенерировать).

```bash
# произвольная фраза (жёсткие негативы)
./work/venv/bin/python gen_positives.py --text "квадрат" --count 100 --out work/negatives_hard

# список голосов и перевыбор 8 ru_* голосов Silero
./work/venv/bin/python gen_positives.py --list-voices
./work/venv/bin/python gen_positives.py --select-silero 8
```

Разброс: Piper — `length_scale` 0.90–1.20, `noise_scale` 0.50–1.20,
`noise_w_scale` 0.6–1.1; Silero — 8 дикторов, SSML `rate` (`slow`…`x-fast`)
плюс передискретизация ±6 % (темп и высота тона). Ударение для Silero — `+`:
`+квадра`; известные слова берутся из словаря `RU_STRESS`, незнакомые — эвристика
на первый гласный (может ошибаться). Piper/eSpeak ставит ударение сам.

## Выбранные голоса

Piper, 22.05 кГц, один диктор, **CC0**: `piper:denis`, `piper:dmitri`.
Silero v5 CIS base, 24 кГц, 29 голосов `ru_*`; выбраны 8 (4 мужских, 4 женских,
f0 ≈ 108–224 Гц):

| ID | f0, Гц | центроид, Гц |
|---|---|---|
| `silero:ru_igor` | 107.9 | 1370 |
| `silero:ru_dmitriy` | 127.7 | 2471 |
| `silero:ru_gamat` | 150.0 | 1484 |
| `silero:ru_albina` | 167.8 | 1544 |
| `silero:ru_zhadyra` | 185.3 | 2461 |
| `silero:ru_ekaterina` | 212.4 | 1146 |
| `silero:ru_karina` | 224.3 | 2007 |
| `silero:ru_zhazira` | 221.2 | 1473 |

Выбор записан в `work/voices/silero_ru_selected.txt`;
`gen_positives.py --select-silero 8` перевыбирает по разбросу f0/тембра.

## QA произношения (Vosk)

`qa_positives.py` распознаёт каждый клип Vosk-моделью `vosk-model-small-ru-0.22`
с ограниченной грамматикой. В лексиконе Vosk нет слова «квадра», поэтому
**строгое** совпадение даёт 26 % даже на корректных клипах: модель слышит
`квадро`/`кадра`/`кванта`. Поэтому для позитивов принимается фонетический
набор `{квадра, квадро, кватра, кванта, кадра}` (для многословных вариантов
допускается ведущее «эй»); для жёстких негативов — всё, что **не** «квадра».

Smoke-набор (200 клипов, 20 на голос): **97.5 %** принято,
строгое совпадение 26.0 %. По голосам: denis 90 %, dmitri 100 %, karina 85 %,
остальные 100 %.

Массовый набор (2000 клипов на голос, варианты 80 % «квадра» / 10 % «Квадра!» /
10 % «эй, квадра»): принято 15 000 (по 1500 на голос). Истинные rates до
ограничения: denis 86.2 %, dmitri 95.0 %, karina 92.2 %, gamat 96.2 %,
остальные 100 %. Ниже 70 % никто не остался (dmitri изначально был 64.7 % —
после допуска «кадра» и топ-апа 95 %).

Жёсткие негативы: 8 фраз × 10 голосов × 220 клипов; после QA оставлено
**12 000** (ровно 150 на голос/фразу; для `кварда` у dmitri и gamat сделан
доп. генератор). 97.8 % клипов Vosk не распознал как «квадра».

## Split (speaker-disjoint)

| split | голоса | позитивов | назначение |
|---|---|---|---|
| training | piper:denis + 6 Silero (albina, dmitriy, ekaterina, igor, zhadyra, zhazira) | 10 500 | обучение |
| validation | silero:ru_gamat | 1 500 | выбор весов/порога |
| testing | piper:dmitri + silero:ru_karina | 3 000 | финальный ROC |

Ни один диктор не встречается в двух split'ах.

## Признаки (10 мс)

Позитивы: `Clips`-совместимый загрузчик → `Augmentation` тренера
(3.2 с, RIR p=0.5, фон p=0.75, SNR −5…10 дБ, gain/EQ/pitch/band-stop,
jitter 195–205 мс) → `SpectrogramGeneration(step_ms=10)`. Каждый
аугментированный клип хранится как **один** uint16-спектрограмм (≈320 кадров);
конфиг обучения использует `truncation_strategy="split"` (окна 1.5 с с шагом
100 мс), что заменяет 10 float32-слайдов из ноутбука и экономит диск.

Проверка шага: `frames / 3.2 s = 99.1 fps` (ожидается 100 ± 5) — печатается
при генерации.

| набор | что | train / val / test, ч | размер |
|---|---|---|---|
| `features/positives` | 18 740 клипов × 3.2 с (вкл. 5 контекстных фраз) | 9.90 / 1.65 / 3.30 | 456 МБ |
| `features/positives_all` | 16 676 клипов от 28 голосов, pitch/темп ±15 % (v1k) | 14.66 / = / = | 490 МБ |
| `features/speech_tts` | TTS-речь: 1 342 предложения × 10 голосов | 16.39 / 2.66 / 3.97 | 642 МБ |
| `features/hard_negatives` | near-miss клипы + «нарисуй квадрат», «каждый кадр», «квадрокоптер» | 3.05 / 0.60 / 0.77 | 136 МБ |
| `features/cv` | Common Voice ru (natural speech) | 8.63 / 1.00 / 3.94 | 306 МБ |
| `features/ruls` | Russian LibriSpeech (natural speech) | 29.44 / 2.50 / 1.72 | 950 МБ |
| `features/mined` | 288 окон CV/RuLS, на которых v1g давал > 0.2 | 0.12 / — / — | 4 МБ |
| `features/noise` | FMA-xsmall, музыка | 1.40 / 0.18 / 0.18 | 49 МБ |
| `features/ambient` | FLEURS ru, eval | — / 0.49 / 0.51 | 28 МБ |

`val`/`test` для CV и RuLS — это ambient-наборы (не клипы с метками);
`features/ruls/testing_ambient` — 1.72 ч, `validation_ambient` — 2.50 ч,
спикеры не пересекаются с training. Тестовый ambient в `evaluate.py` —
FLEURS + CV + RuLS = 6.17 ч (плоская склейка) и 7.20 ч (паузы 0.5–1.5 с
низкоуровневого шума, fade 50 мс).

Все mmap'ы читаются `microwakeword.data.MmapFeatureGenerator`
(`training/validation/testing/validation_ambient/testing_ambient`) и
масштабируются из uint16 в 0…26 (×1/25.6). Проверено: `dtype=float32`,
диапазон 0…25.

Признаки негативов делаются так же, но без аугментации: декод в 16 кГц →
`generate_features_for_clip(step_ms=10)` → `uint16` → RaggedMmap.

## Natural Russian speech: RuLS и Common Voice (этап 2b)

**Russian LibriSpeech** (OpenSLR SLR96, ~98 ч, **Public Domain in the USA**)
берётся из HF-зеркала `istupakov/russian_librispeech` (24 parquet-шарда,
тег лицензии на HF — CC-BY-4.0; первоисточник SLR96 — PD). Один шард
(~448 МБ / ~4 ч) качается потоком и сразу превращается в mmap, сырьё
удаляется. Важно: спикер — **первый** компонент пути после `audio/`
(`audio/<speaker>/<book>/<file>`), а не второй; прежний парсер
`negatives.py::ruls_hf` брал book id (`parts[-2]`), из-за чего разбиение
по спикерам было неверным — исправлено.

```bash
./work/venv/bin/python negatives.py --source ruls   # OpenSLR-поток (медленный)
# либо шарды HF: negatives.py::ruls_hf (починены speaker id)
```

**Фактически:** 29.44 ч training (спикеры 8169, 9014, 13587), 2.50 ч
validation_ambient (295, 5397) и 1.72 ч testing_ambient (8086), speaker-
disjoint. Чанки сохраняются в `work/cache/ruls_chunks` и пересобираются в
mmap без повторной загрузки.

**Common Voice ru 17.0** (HF `fixie-ai/common_voice_17_0`, **CC0**):
8.63 ч training, 1.00 ч validation_ambient, 3.94 ч testing_ambient.
Валидационные/тестовые шарды разложены по `client_id`; тестовый ambient
дополнен клипами новых спикеров из `test-00002..05`. Shard-файлы CV **не**
speaker-disjoint между собой (один client_id встречается в нескольких
шардах), поэтому для дообучения нужно фильтровать по `client_id`, а не
брать шарды целиком.

Итог по негативам: 29.4 ч RuLS + 8.6 ч CV + 16.4 ч TTS-речи + 3.05 ч near-miss
+ 1.4 ч музыки + ambient FLEURS. Golos/AudioSet не скачаны (сеть), не
подменялись.

## Обучение и экспорт (этап 3)

```bash
./train.sh 1000     # проверка: 63 с, loss падает, ROC пишется
./train.sh 10000    # полный прогон: ~5 мин на M1 Pro CPU
```

`train.yaml` — MixedNet: `window_step_ms 10`, `stride 3`, batch 128, lr 1e-3,
`clip_duration_ms 1500`, `negative_class_weight 20`, `positive_class_weight 1`,
`target_minimization 0.9`, `maximization_metric average_viable_recall`,
`eval_step_interval 500`; kernels `[5], [7,11], [9,15], [23]`, pointwise 64×4,
first conv 32/k5/stride 3. Веса сэмплирования: positives 2, hard 5, CV 10,
RuLS 10, TTS-речь 2, noise 5, ambient 0 (только val/test). `run_train.py` —
обёртка, заменяющая `tf.summary` на no-op (TensorBoard не установлен).

Скорость: 1000 шагов — 63 с, 10 000 — 5 мин 08 с (~30 мс/шаг, batch 128) на
8-ядерном M1 Pro CPU.

### Итерация 2: kvadra-v1

Варианты (подробности и таблица — `models/README.md`):
v1e (10k, `negative_class_weight 20`), v1f (5/10k), **v1g (5/20k, выбран)**,
v1h (+RuLS 29 ч), v1i (+288 заминированных окон и TTS-фразы триггеров),
v1j (pointwise 96), v1k (позитивы от 28 голосов, pitch ±15 %).

Тестовый ambient — 6.17 ч (плоская склейка) / 7.20 ч (с паузами):
FLEURS 0.51 ч + CV 3.94 ч + RuLS 1.72 ч, speaker-disjoint от обучения.
`evaluate.py` считает firmware-логику: mean 5 окон > cutoff, прогрев 3 с,
cooldown 3 с; TTS-sentence FA и hard FA — по клипам.

| модель | cutoff | recall | hard FA | TTS FA | ambient FA/h (flat / gap) |
|---|---|---|---|---|---|
| **kvadra-v1** | **0.99** | **20.9 %** | **0.00 %** | **0.04 %** | **0.16 / 0.28** |
| kvadra-v1 | 0.50 | 86.3 % | 0.03 % | 0.89 % | 9.57 / 13.90 |
| kvadra-v0 | 0.50 | 98.5 % | 43.4 % | 28.8 % | 460.8 / 430.2 |

v0 на natural Russian speech срабатывает сотни раз в час — его прежние
«0 FA/h» были получены на 1 ч FLEURS. v1 даёт два порядка меньше FA, но
порог 0.5 FA/h достигается только при recall ~21 %. Frontier: 25.7 % recall
при 1.39 FA/h (cutoff 0.98). Это честный итог: модель готова как пайплайн,
но не как продукт; нужны десятки часов живой речи и записи с ES7210.

`models/kvadra-v0/`, `models/kvadra-v1/`: `kvadra.tflite` (int8 вход
`[1,3,40]`, uint8 выход), `kvadra.json` (v2, step 10, window 5, arena 30000),
`tflite_streaming_roc.txt`; у v1 ещё `sweep.csv` — полная таблица cutoff
0.05…0.99. Контракт входа: int8 scale 0.10196, zp −128; выход uint8
scale 1/255, zp 0.

**Ограничение качества:** главный блокер — объём natural speech
(8.6 ч CV + 29.4 ч RuLS) и отсутствие реальных записей; streaming-модель
уверенно отделяет синтетические near-miss, но на невиданных голосах
recall падает. Подробности — `models/README.md`.

## Диск

| Каталог | Размер |
|---|---|
| `work/venv` (TF + torch CPU) | 2.9 ГБ |
| `work/src/micro-wake-word` | 33 МБ |
| `work/voices` | 208 МБ |
| `work/models` (Vosk) | 87 МБ |
| `work/audio` (принятые клипы + hardlinks) | ~1.5 ГБ |
| `work/features` | ~3.3 ГБ |
| `work/train` (чекпоинты, tflite, ROC) | ~200 МБ |
| `work/cache` (кэш загрузок) | ~400 МБ |
| **`work/` итого** | **~8.5 ГБ** |

Сырьё удаляется после записи признаков; всё лежит внутри `wakeword/work`.

## Лицензии данных

| Компонент | Лицензия | Использование |
|---|---|---|
| microWakeWord (код обучения) | Apache-2.0 | пин `4665173` |
| `pymicro-features` / TFLM frontend | Apache-2.0 | признаки 10 мс |
| Piper `ru_RU-denis`, `ru_RU-dmitri` | **CC0** | позитивы/негативы |
| Silero `v5_cis_base` (CIS base), 28 голосов `ru_*` | **MIT** | позитивы/негативы |
| `piper-tts` (хост-инструмент) | GPL-3.0-or-later | только синтез; аудио не производная |
| torch, TensorFlow | BSD-3 / Apache-2.0 | окружение |
| Vosk `vosk-model-small-ru-0.22` | Apache-2.0 | QA произношения |
| Russian LibriSpeech (OpenSLR SLR96) | **Public Domain in the USA** (HF-зеркало помечено CC-BY-4.0) | natural speech negatives (29.4 / 2.5 / 1.7 ч) |
| Common Voice ru 17.0 (HF `fixie-ai`) | **CC0** | natural speech negatives (8.6 / 1.0 / 3.9 ч) |
| FLEURS ru | CC BY 4.0 | ambient (0.5 ч test + 0.5 ч val) |
| Golos | CC BY-SA 4.0-подобная | не скачано |
| FMA (xsmall) | CC BY 4.0 / лицензии треков | музыка/шум |
| AudioSet | аннотации CC BY 4.0, аудио с YouTube | не скачано |
| MIT environmental IRs | лицензия не указана | RIR-аугментация, риск для коммерции |
| `kahrendt/microwakeword` (готовые признаки) | **CC BY-NC 4.0** | **не используем** (NC + шаг 20 мс) |

## Заметки и обходные пути

* **Silero зеркало.** Официальный `models.silero.ai` недоступен (TLS handshake
  timeout; независимые прокси отдают 522). `voices.sh` пробует официальный
  URL, затем MIT-зеркало `adeshkin/silero-models-v5-cis-base-nostress` — тот
  же чекпоинт v5 CIS base в варианте `nostress`; для русского разницы нет,
  `+квадра` работает.
* **Vosk и OOV.** «Квадра» нет в лексиконе Vosk → строгий rate 26 %;
  используется фонетический допуск (см. QA). Это ограничение инструмента,
  а не TTS.
* `pymicro-features` 2.0.2 отдаёт float32 в шкале модели (0…26), а не uint16
  (0…670); в датасете храним uint16 = `float × 25.6`.
* `datasets` запинен на **3.6.0**: в 5.x для `Audio` нужен `torchcodec`;
  `features_positives.py` использует `WavClips` (soundfile) с тем же
  интерфейсом, что и `Clips`.
* `torch` 2.15.0 CPU; `tensorflow` 2.22.0 на macOS arm64 — CPU-only,
  `tensorflow-metal` не используется.
* `piper-tts` 1.8.0 — GPL-3.0 (espeak-ng), это только хост-инструмент.

# microWakeWord evaluation for «Квадра» (ESP32-S3, ESP-IDF, plain C)

Research date: 2026-12-03. Sources: GitHub API + raw files, Hugging Face APIs, ESPHome docs/source, and a hands-on smoke test on the host (Piper + microfrontend). No repo files were modified; all scratch work lives in `/tmp/mww_research`.

**Repo identity note:** the canonical project is now **`https://github.com/OHF-Voice/micro-wake-word`** (Apache-2.0, 983 stars, last commit 2026-07-06). The URL from the ticket, `kahrendt/microWakeWord`, is now a **fork that mirrors the same tree** (`fork: true`, `parent: OHF-Voice/micro-wake-word`). All paths below exist in both.

---

## 1. The artifact

Artifact = one `.tflite` (int8, **stateful streaming** graph) + one JSON manifest. No sidecar files, no separate feature extractor.

### 1.1 Format

- TFLite flatbuffer, all-int8 (`TFLITE_BUILTINS_INT8`), produced by `microwakeword/utils.py::convert_saved_model_to_tflite` with:
  - `converter.optimizations = {Optimize.DEFAULT}`
  - `converter._experimental_variable_quantization = True` (otherwise the streaming state variables stay float32 and every read/assign is wrapped in Quantize/Dequantize)
  - `inference_input_type = tf.int8`, `inference_output_type = tf.uint8`
  - representative dataset = 500 training spectrograms, one forced min pixel (0.0) and one forced max pixel (26.0), sliced by `stride`.
- **Statefulness:** the graph carries ring buffers as TFLite *resource variables* (`VAR_HANDLE` / `READ_VARIABLE` / `ASSIGN_VARIABLE`, plus one `CALL_ONCE`). `okay_nabu.tflite` v2 has 6 variables:
  `[1,2,1,40]`, `[1,4,1,32]`, `[1,10,1,64]`, `[1,14,1,64]`, `[1,22,1,64]`, `[1,5,1,64]` = **3,472 B of int8 history**.
  → A fresh interpreter (or `ResetVariableTensors()`) is mandatory per detection session; ESPHome explicitly resets state when reloading a model (esphome PR #22781, "Reset streaming input state when reloading a model", merged 2026-11-24).

### 1.2 Sizes, params, MACs (measured by parsing the published flatbuffers)

| model | ver | file bytes | params | MAC / inference | manifest arena | cutoff | window |
|---|---|---|---|---|---|---|---|
| alexa | 2 | 55,856 | 24,643 | 202,304 | 22,348 | 0.90 | 5 |
| hey_jarvis | 2 | 52,272 | 22,273 | 178,200 | 22,860 | 0.97 | 5 |
| hey_mycroft | 2 | 57,248 | 25,287 | 202,944 | 23,628 | 0.95 | 5 |
| okay_nabu | 2 | 60,264 | 24,797 | 163,456 | 26,080 | 0.97 | 5 |
| vad | 2 | 34,328 | 14,221 | 66,096 | 16,772 | 0.50 | 5 |
| okay_nabu | 1 | 115,400 | 59,755 | 59,008 | 45,672 (auto) | 0.66 | 10 |

- Of the 60 KB v2 file, **≈29.9 KB** is constant-buffer data (int8 weights + int32 biases); the remainder is flatbuffer metadata/op options (94 tensors, 109 buffers, 55 ops).
- v1 (Inception) files are all exactly 115,400 B.
- Sources: `https://github.com/esphome/micro-wake-word-models/tree/main/models` and `.../models/v2`.

### 1.3 Manifest (v2) and field semantics

Example (`models/v2/okay_nabu.json`):

```json
{
  "type": "micro",
  "wake_word": "Okay Nabu",
  "author": "Kevin Ahrendt",
  "website": "https://www.kevinahrendt.com/",
  "model": "okay_nabu.tflite",
  "trained_languages": ["en"],
  "version": 2,
  "micro": {
    "probability_cutoff": 0.97,
    "feature_step_size": 10,
    "sliding_window_size": 5,
    "tensor_arena_size": 26080,
    "minimum_esphome_version": "2024.7.0"
  }
}
```

Schema is enforced by `esphome/components/micro_wake_word/__init__.py::MANIFEST_SCHEMA_V2`:

| field | meaning |
|---|---|
| `type` | always `"micro"`. |
| `wake_word` | display string passed to the detection callback. |
| `author`, `website` | metadata (website optional in v2). |
| `model` | relative/absolute path or URL to the `.tflite`. |
| `trained_languages` | list, e.g. `["en"]`. **Metadata only** — ESPHome forwards it to Home Assistant (`voice_assistant.cpp`, `WakeWord.trained_languages`) for the UI; it does not gate detection. |
| `version` | 2 (v1 = legacy Inception manifests; ESPHome silently converts v1 → v2 with `feature_step_size=20`, `tensor_arena_size=45,672`, `trained_languages=["en"]`). |
| `micro.probability_cutoff` | 0–1. Detection when the **mean** of the last `sliding_window_size` uint8 probabilities exceeds it (`sum > cutoff * window`; firmware compares `int(cutoff*255)`). |
| `micro.sliding_window_size` | number of consecutive inference outputs averaged (5 → 5 × 30 ms = 150 ms of evidence). |
| `micro.feature_step_size` | frontend hop in ms (10 for v2). All models on a device must share it. |
| `micro.tensor_arena_size` | minimum tensor-arena bytes, measured on an ESP32-S3 by the trainer. ESPHome may probe/shrink it at load (newer esp-nn can need more). |
| `micro.minimum_esphome_version` | required field; version gate only. |

Not in the artifact: feature extractor, thresholds table, smoothing logic. Those are firmware-side and fixed by `preprocessor_settings.h` + the manifest.

---

## 2. Exact input pipeline

**Sample rate 16 kHz, mono, int16.** One feature frame = **40 channels over a 30 ms window (480 samples), hop 10 ms (160 samples)** for v2 (`feature_step_size: 10`); v1 used a 20 ms hop.

### 2.1 Frozen frontend configuration

From `esphome/components/micro_wake_word/preprocessor_settings.h` (ESPHome's copy of the constants the models were trained with):

```
PREPROCESSOR_FEATURE_SIZE          = 40
FEATURE_DURATION_MS                = 30
FILTERBANK_LOWER_BAND_LIMIT        = 125.0
FILTERBANK_UPPER_BAND_LIMIT        = 7500.0
NOISE_REDUCTION_SMOOTHING_BITS     = 10
NOISE_REDUCTION_EVEN_SMOOTHING     = 0.025
NOISE_REDUCTION_ODD_SMOOTHING      = 0.06
NOISE_REDUCTION_MIN_SIGNAL_REMAINING = 0.05
PCAN_GAIN_CONTROL_ENABLE_PCAN      = true
PCAN_GAIN_CONTROL_STRENGTH         = 0.95
PCAN_GAIN_CONTROL_OFFSET           = 80.0
PCAN_GAIN_CONTROL_GAIN_BITS        = 21
LOG_SCALE_ENABLE_LOG               = true
LOG_SCALE_SCALE_SHIFT              = 6
```

### 2.2 Algorithm (fixed point, `esp-micro-speech-features`)

1. **Hann window** (periodic, `0.5 − 0.5·cos(2π(i+0.5)/N)`), coefficients quantised to `kFrontendWindowBits` (12).
2. **512-point real FFT** (`kiss_fftr`), because FFT size = next power of 2 ≥ 480.
3. **40-channel mel filterbank**, `FreqToMel(f) = 1127·ln(1 + f/700)`, 125–7500 Hz, triangular weights quantised to 12 bits (`kFilterbankBits 12`), accumulated per 64-bit `work` slot.
4. **Energy → integer sqrt** per channel.
5. **Noise reduction**: per-channel noise estimate (10 smoothing bits, even/odd smoothing 0.025/0.06, 0.05 floor).
6. **PCAN auto-gain**: strength 0.95, offset 80, 21 gain bits.
7. **Log scale**: LUT-based log with `scale_shift = 6`.

Output is `uint16_t[40]` in the range **0…≈670**.

Training path: `microwakeword/audio/audio_utils.py::generate_features_for_clip(..., step_ms=10)` (default `use_c=True`, i.e. the same C frontend via `pymicro_features`). The mmap feature datasets store the raw `uint16`; `microwakeword/data.py` scales with `* 0.0390625` (= 1/25.6) to floats in 0…26.

### 2.3 Exact scaling to the model input

From `micro_wake_word.cpp::generate_features_`:

```c
int8_in = clamp((raw_u16 * 256 + 333) / 666 - 128, -128, 127);   // 666 = 25.6 * 26.0
```

i.e. `((feature/25.6)/26.0)*256 − 128`. The model's input tensor is `int8[1,3,40]` with **scale 26/255 = 0.1019608, zero point −128** (verified in the flatbuffers; `vad` = 0.1021752).

### 2.4 Frames per inference / stride

ESPHome reads the stride from the tensor itself: `interpreter_->input(0)->dims->data[1]` = **3** for v2, 1 for v1. Each new 40-value frame is memmoved to `offset = 40 * current_stride_step_`; `Invoke()` is called when 3 frames accumulated.

- v2: 1 inference per **30 ms**.
- v1: 1 inference per **20 ms**.
- The averaging window of 5 adds 150 ms of decision latency.

### 2.5 Reference C implementation, license, reuse

It is **not** in TFLM master anymore. ESPHome pulls an ESP-IDF component:

```python
esp32.add_idf_component(name="esphome/esp-micro-speech-features", ref="1.2.3")
```

- Source: **https://github.com/esphome-libs/esp-micro-speech-features** (Apache-2.0, `idf_component.yml`: `idf >= 4.4`, version 1.2.x).
- Files: `frontend.c`, `window.c`, `fft.c`, `kiss_fft.c`, `kiss_fftr.c`, `filterbank.c`, `filterbank_util.c`, `noise_reduction.c`, `pcan_gain_control.c`, `log_scale.c`, `log_lut.c`, `bits.h`, plus headers.
- Derived from `tensorflow/lite/experimental/microfrontend/lib`; has an `#ifdef USE_ESP32` branch that allocates window/FFT/filterbank tables with `heap_caps_malloc(MALLOC_CAP_SPIRAM)`.

**Reuse in plain ESP-IDF: yes, directly.** Add the component (or vendor the files; Apache-2.0 permits it) and call:

```c
FrontendPopulateState(&config, &state, 16000);
FrontendProcessSamples(&state, samples, num_samples, &num_samples_read);
FrontendFreeStateContents(&state);
```

State is allocated dynamically, ≈10 KB (window in/out/coefs ≈ 4.8 KB, FFT buffers ≈ 3 KB, filterbank tables ≈ 2–3 KB). The only glue ESPHome adds is the int8 formula above.

### 2.6 Host smoke test performed (this session)

- Synthesized `квадра` with Piper `ru_RU-denis-medium`: **0.894 s**, 22.05 kHz, 39,468-byte WAV.
- Resampled to 16 kHz → `pymicro-features` (`pip install pymicro-features`, Apache-2.0).
- Result: **87 frames × 40**, raw `uint16` range **0…648**, int8 after the formula **−128…121**, **0 saturated values**.
- Confirms the constants, the 10 ms hop, and the scaling arithmetic end-to-end.

---

## 3. Runtime on ESP32-S3 (what ESPHome actually does)

Files: `esphome/components/micro_wake_word/{micro_wake_word.cpp,.h, streaming_model.cpp,.h, __init__.py}` (ESPHome `dev`; component last touched 2026-11-30).

### 3.1 Inference task loop

Task created with `task_core` (default −1 = no affinity; 0/1 selectable), priority 3, stack **3,072 B** (8,192 B on ESP32-P4), optional stack in PSRAM.

Per iteration:

1. `microphone_source_->fill(50 ms)` into a ring buffer; default `ring_buffer_duration: 120 ms` = **3,840 B** (configurable 120 ms…1 s; each ms = 32 B at 16 k/mono/16-bit; 1 s = 25,600 B).
2. Drain the buffer through `FrontendProcessSamples`; each emitted 40-value feature is converted to int8 and handed to `update_model_probabilities_`.
3. `StreamingModel::perform_streaming_inference` memmoves the feature into the interpreter input at the current stride slot; on the 3rd slot it `Invoke()`s and stores the **uint8** probability into a circular buffer of `sliding_window_size`.
4. `WakeWordModel::determine_detected()` computes `sum > cutoff * window` (mean > cutoff). Gates:
   - `ignore_windows_ = -100` on load/reset → **100 inferences = 3 s of audio before any detection** (`MIN_SLICES_BEFORE_DETECTION 100`);
   - `ignore_windows_` only creeps toward 0 while `probability < cutoff`; after a detection `reset_probabilities()` zeroes the window → **refractory/cooldown ≥ 3 s of non-triggering audio**;
   - optional **VAD model** must also fire (separate 34 KB model, mean > 0.5 over 5); otherwise the event is queued with `blocked_by_vad` and dropped.
5. Detections go through a FreeRTOS queue; `loop()` invokes `on_wake_word_detected(std::string)`. With `stop_after_detection: true` (default) the component stops after the first detection (voice-assistant handoff).

### 3.2 Dependencies and build flags

Pinned in `micro_wake_word/__init__.py::to_code`:

- `espressif/esp-tflite-micro` **1.4.1**
- `espressif/esp-nn` **1.5.0**
- `esphome/esp-micro-speech-features` **1.2.3**
- flags: `-DTF_LITE_STATIC_MEMORY -DTF_LITE_DISABLE_X86_NEON -DESP_NN`
- tensor arena allocated from `RAMAllocator` (PSRAM first when available; `prefer_internal_ram: true` forces internal and copies weights there); `STREAMING_MODEL_VARIABLE_ARENA_SIZE = 1024`; `MicroResourceVariables::Create(ma_, 20)`.
- `probe_arena_size_()` tries the manifest size, then 1.5×, then 2×, then binary-searches down to `arena_used_bytes()+16` (16-byte aligned), because esp-nn versions change the requirement.

Op resolver registers 20 ops:
`AddCallOnce, AddVarHandle, AddReshape, AddReadVariable, AddStridedSlice, AddConcatenation, AddAssignVariable, AddConv2D, AddMul, AddAdd, AddMean, AddFullyConnected, AddLogistic, AddQuantize, AddDepthwiseConv2D, AddAveragePool2D, AddMaxPool2D, AddPad, AddPack, AddSplitV`.

### 3.3 Measured / stated cost

- **Inference < 10 ms per invocation on an ESP32-S3** — stated by the microWakeWord author in the archived predecessor README (`kahrendt/esphome-on-device-wake-word`, branch `master`), for the v1 model at a 20 ms stride.
- With 0.16–0.20 MMAC per inference (measured above) and esp-nn 1.5 (7 % faster than 1.2 on a Voice PE with 1 wake word + VAD, per esphome PR #15628), [inference] ~2–6 ms of pure NN compute on a 240 MHz S3.
- **RAM/arena:** 22–26 KB tensor arena (v2 wake word), 16.8 KB (vad), 45.7 KB (v1); +1,024 B variable arena; +120 ms ring buffer (3.8 KB); model weights in flash (`const uint8_t[]` progmem) unless `prefer_internal_ram`.
- [inference] frontend ~1–2 ms per 10 ms frame on an S3 with PIE; one core is far from saturated.

### 3.4 Code/documentation discrepancies found

- Docs say VAD uses the **maximum** of the window; `VADModel::determine_detected` actually computes the **mean** (`sum/size > cutoff`).
- The trainer estimates FA/h with a **25-slice** cooldown (`test.py::tflite_streaming_model_roc(ignore_slices_after_accept=25)`), while firmware uses **100** → real-world FA/h is lower than the training-time number (conservative).
- `trained_languages` never influences runtime behaviour.

---

## 4. Model architecture (MixedNet)

`microwakeword/mixednet.py`, based on MixConv (`arxiv 1907.09595`) plus streaming conversion from Google Research `kws_streaming`.

Layer stack (defaults from the training notebook):

1. `expand_dims` → `[B, T, 1, 40]`.
2. **`Conv2D(32, (5,1), stride 3, valid, no bias)` + ReLU.**
3. **4 × MixConv block**, each: optional residual 1×1 (off) → mixed depthwise Conv1D over time with channel split → `Conv2D(64, 1×1)` pointwise → BatchNorm → ReLU.
   Kernels per block: `[5]`, `[7,11]`, `[9,15]`, `[23]`; `pointwise_filters 64,64,64,64`; `repeat_in_block 1,1,1,1`; `residual_connection 0,0,0,0`.
4. Streaming identity ring buffer of `T−1` = **5** steps (keeps 6 feature vectors) → flatten **6×64 = 384** → `Dense(1)` + sigmoid.
5. Quantized output: uint8, scale 1/255, zp 0.

Verified per-op for `okay_nabu` v2: 5 Conv2D, 6 DepthwiseConv2D, 1 FullyConnected, 10 StridedSlice, 8 Concatenation, 2 SplitV, 2 Reshape, 1 Logistic, 1 Quantize, 6× (CallOnce/VarHandle/ReadVariable/AssignVariable). No pooling ops in v2 graphs.

**24,797 params, 163,456 MACs/inference, 60,264 B file.**

Legacy v1 (`microwakeword/inception.py`): Inception-style, 59,755 params, 59,008 MACs, 115,400 B file, 45,672 B arena.

Efficiency note: the model is tiny by MCU standards; 60 KB of file is mostly flatbuffer metadata (30 KB constants). A hand-written int8 engine for this exact op set is feasible but a large amount of work compared to linking TFLM + esp-nn.

---

## 5. Training a new word (and what changes for Russian)

Entry point: `notebooks/basic_training_notebook.ipynb` → `python -m microwakeword.model_train_eval --training_config=... mixednet ...`.
Python ≥ 3.10; dependencies (`setup.py`): `tensorflow>=2.18`, `ai-edge-litert`, `audiomentations`, `mmap_ninja`, `pymicro-features`, `webrtcvad-wheels`, `datasets`, `pyyaml`, `numpy>=2`.

### 5.1 Procedure as shipped

1. Generate one clip for manual listening (`target_word='khum_puter'`; comment: "phonetic spellings may produce better samples").
2. Bulk generate: `--max-samples 1000 --batch-size 100` with the LibriTTS-R generator `en_US-libritts_r-medium.pt` (904 English speakers).
3. Download augmentation sources: MIT RIRs (`davidscripka/MIT_environmental_impulse_responses`), one AudioSet shard (`agkphysics/AudioSet`, `bal_train09.tar`), FMA-xsmall (`mchl914/fma_xsmall`).
4. Build positive spectrograms: `Clips(split_count=0.1)`, `Augmentation(augmentation_duration_s=3.2, ...)`, `SpectrogramGeneration(slide_frames=10, step_ms=10)`, stored as RaggedMmap (`training/`, `validation/`, `testing/`).
5. Download pre-computed negative features from `https://huggingface.co/datasets/kahrendt/microwakeword`: `speech.zip` **3.18 GB**, `no_speech.zip` **2.00 GB**, `dinner_party.zip` **444 MB**, `dinner_party_eval.zip` **82 MB** (+ `*_background` variants, 1.0/2.85/0.15 GB).
   Config: `sampling_weight` 2 (positives) / 10 (speech) / 10 (dinner party) / 5 (no speech) / 0 (eval-only); `negative_class_weight=20`, `positive_class_weight=1`, batch 128, lr 1e-3, `training_steps=[10000]`, `eval_step_interval=500`, `clip_duration_ms=1500`.
6. Convert + quantize the streaming model (`--test_tflite_streaming_quantized 1`), read `tflite_streaming_roc.txt`, write the manifest.

### 5.2 Augmentation (`microwakeword/audio/augmentation.py`)

| transform | p | range |
|---|---|---|
| SevenBandParametricEQ | 0.1 | ±6 dB |
| TanhDistortion | 0.1 | 0.0001–0.10 |
| PitchShift | 0.1 | ±3 semitones |
| BandStopFilter | 0.1 | random band |
| AddColorNoise | 0.1 | 10–30 dB SNR |
| AddBackgroundNoise | **0.75** | **−5…10 dB SNR** |
| Gain | **1.0** | −45…0 dB |
| GainTransition | 0.25 | ±10 dB |
| RIR (ApplyImpulseResponse) | **0.5** | MIT RIRs |
| Normalize | 1.0 | only if too loud |
| jitter | — | **195–205 ms** padding so the word is not at a fixed offset |

Training-time **SpecAugment** masks time/frequency (`time_mask_*`, `freq_mask_*`; 0 by default, 2×5 is a common setting). `mix_up_augmentation_prob` and `freq_mix_augmentation_prob` are configurable (0 by default).

### 5.3 Model selection and cutoff choice

`train.py::validate_nonstreaming` / `test.py`:

- Every eval: recall at the lowest cutoff with **0 false accepts/hour** on `validation_ambient` (`recall_at_no_faph`, `cutoff_for_no_faph`), plus **average viable recall** = area under the recall-vs-FA/h curve from 0 to 2 FA/h.
- Weights chosen by (a) minimising FA/h below `target_minimization=0.9` (`minimization_metric` optional), (b) maximising `maximization_metric` (typically `average_viable_recall`).
- Final streaming ROC sweeps cutoffs 0.00–1.00 in 0.01 steps over test positives and the ambient test set (DiPCo), counting one trigger per rising edge with a 25-slice refractory; the manifest cutoff is read off that table (0.97 okay_nabu, 0.90 alexa, 0.95 hey_mycroft).

### 5.4 Training cost / GPU

- Notebook is written for Colab + GPU and warns it is "extremely slow compared to training on a local GPU". Local GPU strongly recommended.
- Concrete datapoint from a non-English clone of the pipeline (Ukrainian «Гектор», `github.com/hexapod-hektor/hektor-micro-wakeword-esp32`): **10,000 steps, batch 128, lr 1e-3, 10.3k positives → 38 minutes on a Colab T4**.
- Spectrogram/feature generation for ~10k clips is the other multi-hour CPU step [inference]. ~6 GB disk for the standard negative feature zips.

### 5.5 What is English-specific

- The multi-speaker `.pt` generator is English (LibriTTS-R, 904 speakers, eSpeak `en-us`, English phoneme map). It **cannot** say «квадра».
- Pre-computed negatives are English/multilingual speech + language-agnostic noise (still useful; Russian conversation must be added).
- Evaluation ambient set (DiPCo, English dinner party) and the published ROC numbers.
- `target_word` text/phonetics and manifest `trained_languages`.
- **Nothing in the frontend, architecture, quantization, smoothing or firmware is language-specific.** A Russian model is the same artifact with `trained_languages: ["ru"]`.

### 5.6 Piper and Russian

Piper has exactly **4 ru_RU medium voices**, all **single-speaker, 22.05 kHz, ~63 MB `.onnx`**:

| voice | speakers | dataset / license |
|---|---|---|
| `ru_RU-denis-medium` | 1 | OHF voice-datasets, **CC0** |
| `ru_RU-dmitri-medium` | 1 | OHF voice-datasets, **CC0** |
| `ru_RU-irina-medium` | 1 | RHVoice, license **unknown** |
| `ru_RU-ruslan-medium` | 1 | Ruslan corpus, **CC BY-NC-SA 4.0** |

Model cards: `https://huggingface.co/rhasspy/piper-voices/tree/main/ru/ru_RU/<voice>/medium/MODEL_CARD`.

`piper-sample-generator` supports ONNX voices and non-English. Verified in `piper_sample_generator/__main__.py` (`generate_samples_onnx`, `EspeakPhonemizer`): it loads `PiperVoice`, reads `espeak.voice` ("ru") and `num_speakers` (1) from the voice JSON, cycles length/noise scales and speakers, and writes 16-bit WAVs at the voice's sample rate.

```bash
python -m piper_sample_generator "квадра" \
  --model ru_RU-denis-medium.onnx \
  --max-samples 10000 \
  --length-scales 0.75 1 1.25 1.4 \
  --noise-scales 0.667 0.75 0.85 0.9 1.0 1.4 \
  --output-dir generated_samples
```

**Notebook bug:** it calls `python3 piper-sample-generator/generate_samples.py ...`, but that file no longer exists at master (v3.2.0 moved to `python -m piper_sample_generator`; deps `piper-tts==1.3.0`, `torch`, `audiomentations==0.33.0`). Following steps 2/3 verbatim fails.

### 5.7 Better Russian speaker diversity (critical — one Piper voice overfits)

- **Silero `v5_cis_base` / `v5_cis_base_nostress`: MIT** (`LICENSE_CIS`), Russian usable via `ru_<speaker>` IDs (e.g. `ru_zhadyra`), many cross-lingual voices, `https://models.silero.ai/models/tts/ru/v5_cis_base*.pt`, 8/24/48 kHz. For Slavic you must mark stress: `+квадра` (base), or stress only for Slavic in the `_nostress` variant. **Best permissive multi-speaker Russian source.**
- Silero `v5_6_ru` / `v4_ru`: 5 speakers (`aidar, baya, kseniya, xenia, eugene`), automatic stress, but **CC BY-NC-SA 4.0** (main repo LICENSE; only the CIS base models are MIT).
- Piper's released multi-speaker `.pt` generators (v2.0.0 assets) are **de_DE (236 spk), fr_FR (125), nl_NL (52)** — **no Russian**. Training a Russian MLS generator is possible but out of scope.
- Zero-shot cloning (Coqui XTTS-v2 — CPML, non-commercial; FireRedTTS) can add speakers from reference clips; check ToS. Cloud TTS (Gemini/Azure/ElevenLabs) ToS generally restrict using output to train models — do not assume.

### 5.8 Suggested Russian negatives

- **Common Voice Scripted Speech ru 27.0**: 293.15 h (256.8 validated), 3,767 speakers, **CC0** — ideal speech-negative corpus.
- **Golos** (SberDevices): 1,240 h total (Crowd 1,095 h + Farfield 132 h, ~980k utterances), license is a CC BY-SA 4.0 rework ("public license with attribution and conditions reserved", `https://github.com/sberdevices/golos/blob/master/license/en_us.pdf`) — share-alike implications for trained weights need legal review [inference].
- **FLEURS ru** (~12 h, CC BY 4.0) as a small clean eval set.
- Music/noise: FMA (CC BY 4.0), AudioSet (annotations CC BY 4.0, audio from YouTube), FSD50K (mixed CC), WHAM (CC BY-NC 4.0).
- Reuse the English `no_speech` features as-is (language-agnostic noise); regenerate `speech`/`dinner_party` equivalents from Russian audio at **10 ms** hop.

### 5.9 Caveat found in the negative-feature dataset

The HF card for `kahrendt/microwakeword` states the features were generated with `window_step=20`, while v2 training uses `window_step_ms=10`. Either the card is stale or positives (10 ms) and negatives (20 ms) are temporally mismatched, which would also halve the implied ambient duration and double the estimated FA/h. Measure the actual frame stride before trusting published FA/h. [inference]

---

## 6. Licenses (verified in this session)

| Component | License | Note for us |
|---|---|---|
| `OHF-Voice/micro-wake-word` (training code) | **Apache-2.0** | free to use/modify; keep NOTICE |
| `esphome/micro-wake-word-models` (weights + manifests) | **Apache-2.0** + NOTICE | weights explicitly covered, no extra terms |
| **ESPHome runtime C++ (`.c/.cpp/.h`)** | **GPLv3** ("C++/runtime codebase … GPLv3; Python codebase MIT") | **do not copy `micro_wake_word.cpp` / `streaming_model.cpp` into a non-GPL firmware** — read as reference, re-implement |
| `esphome-libs/esp-micro-speech-features` (frontend, C) | **Apache-2.0** | directly reusable in ESP-IDF |
| `espressif/esp-tflite-micro`, `espressif/esp-nn`, TFLM, `pymicro-features` | **Apache-2.0** | linkable |
| `rhasspy/piper-sample-generator` | **MIT** (pyproject) | host-side; its `piper-tts`/torch deps have their own licenses — check before redistributing the trainer |
| `kahrendt/microwakeword` HF feature dataset | **CC BY-NC 4.0** | bundled `speech`/`no_speech`/`dinner_party` features are non-commercial; the Ukrainian project released its model as CC BY-NC 4.0 for this reason |
| Aug sources (`micro-wake-word/documentation/data_sources.md`) | FMA CC BY 4.0; VOiCES CC BY 4.0; WHAM CC BY-NC 4.0; FSD50K various CC; DiPCo CDLA-Permissive 1.0 | mixed → default model ends up non-commercial |
| MIT environmental IRs (`davidscripka/MIT_environmental_impulse_responses`) | HF card `license: unknown` | risk for commercial use |
| Piper ru voices | denis **CC0**, dmitri **CC0**, irina **unknown**, ruslan **CC BY-NC-SA 4.0** | only denis/dmitri safe commercially |
| Silero TTS | main **CC BY-NC-SA 4.0**; **`v5_cis_base*` MIT** | use CIS base for permissive Russian voices |
| Common Voice ru | **CC0** | safe |
| Golos | **CC BY-SA 4.0 rework** (attribution + share-alike) | copyleft-ish; legal review |

**Commercial-clean path:** microWakeWord + esp-micro-speech-features + TFLM/esp-nn (Apache) + Piper denis/dmitri or Silero CIS-base (CC0/MIT) + Common Voice (CC0) + self-recorded audio + AudioSet/FMA noise. Avoid CC BY-NC 4.0 pre-generated features, WHAM, ruslan, Silero non-CIS, and irina (unknown).

---

## 7. Maturity

- **microWakeWord**: 983 stars, Apache-2.0, actively but slowly maintained (last commits 2026-07-06: "Pin dependencies", "Fix TF 2.21 and NumPy 2 compatibility"; 2025-12: switch to `ai_edge_litert`). README still says: **"early release. Training new models is intended for advanced users. Training a model that works well is still very difficult"** — and the shipped notebook is only a starting point (currently broken at the sample-generation step).
- **ESPHome integration**: production-grade, very actively maintained — 2026-11-24 model-reload state reset, 2026-11-12 TFLM/esp-nn bump, 2026-10-26 mic buffer handling, 2026-10-18 configurable capture buffer, 2026-10-14 selectable inference core. Ships on the Home Assistant Voice Preview Edition (ESP32-S3) with `okay_nabu` as default.
- **Official wake words** (`esphome/micro-wake-word-models`):
  - v1 (Inception, 115 KB): alexa, hey_jarvis, okay_nabu.
  - v2 (MixedNet, 52–60 KB): alexa, hey_jarvis, hey_mycroft, okay_nabu + **vad**.
  - `models/v2/experiments/` (62 KB, "minimally trained and tested, not supported"): choo_choo_homie, hey_home_assistant, hey_peppa_pig, okay_computer.
  - All manifests declare `trained_languages: ["en"]`.
- **Reported accuracy**:
  - Official ROC curves exist only as PNGs (`micro-wake-word/benchmarks/*_roc_curve.png`); no numeric table published for v2.
  - **Hey Jarvis v1 = 0.187 FA/h on DiPCo** at default config (archived predecessor README).
  - **okay_nabu on Voice PE**: 0 false accepts in ~24 min of replayed loud TV/music audio at cutoffs 0.97 and 0.92; ≈2.5 FA/h at 0.83 (esphome/home-assistant-voice-pe issue #471, user-measured).
  - Non-English evidence: Ukrainian «Гектор» (MixedNet, 87,376 B, 30.6 KB arena, ~39k MAC/30 ms): **95.5 % live recall (n=22), 1.5 FA/h on 5.3 h DiPCo at cutoff 0.8**; TTS-only models reached 59–73 % live recall — domain/voice mismatch matters more than language.

---

## 8. Bottom line for «Квадра»

**Verdict: viable, and the best fit of the candidates so far.** 60 KB flash, 26 KB arena, ~0.17 MMAC per 30 ms step, Apache-2.0 code and weights, plain-C Apache-2.0 frontend, no Arduino/ESPHome dependency required. The real risk is data quality (speaker/mic mismatch) and the research-grade training recipe, not the runtime.

### 8.1 Step list, zero → artifact

1. **Freeze the spec**: word «квадра» (stress `+квадра`), 16 kHz mono, latency target ≤ ~300 ms, FA target (e.g. ≤ 1/24 h), and commercial vs personal (drives dataset/voice choices in §6).
2. **Stand up the trainer** in a throwaway venv (Python 3.10/3.11, TF ≥ 2.18): clone `OHF-Voice/micro-wake-word`, `pip install -e .`, install `pymicro-features`, `mmap_ninja`, `audiomentations`; patch notebook steps 2/3 to `python -m piper_sample_generator`.
3. **Positives**: 10k–20k clips of «квадра» (+ intended variants «Квадра!», «эй, квадра», case forms only if they must trigger) from Piper `ru_RU-denis` + `dmitri` (CC0) and 5–10 Silero `v5_cis_base` `ru_*` voices (MIT), sweeping length/noise scales; **plus 100–300 real recordings through the actual ES7210 mic at 0.5–3 m** (this moved the Ukrainian case from 59 % to 95 % live recall).
4. **Hard negatives**: near-misses («кадр», «квадро», «кварда», «квадрат», «квадрокоптер», «кобра», «браво»), Russian everyday speech, and the word in forms that must *not* trigger.
5. **Negatives**: regenerate 10 ms features from Common Voice ru (CC0) + Golos (or own recordings) for speech; FMA/AudioSet/FSD50K for music/noise; keep English `no_speech` only if non-commercial is acceptable.
6. **Augment**: RIRs (MIT RIR set), background −5…10 dB SNR, gain, EQ, pitch ±3 st, jitter 195–205 ms, 3.2 s clips; keep a **speaker-disjoint** val/test split (`Clips(split_count=...)` splits by file — split by voice yourself, as the Ukrainian project did).
7. **Train** `mixednet` with the notebook flags, `window_step_ms=10`, `stride=3`, batch 128, lr 1e-3, 10k–50k steps (a T4 does 10k in ~40 min), `negative_class_weight` 20 (lower it if recall is poor), `target_minimization=0.9`, `maximization_metric=average_viable_recall`.
8. **Pick the cutoff** from `tflite_streaming_roc.txt` at your FA/h budget, then **re-validate on device recordings** (TTS-only validation lies).
9. **Write the manifest**: `version: 2`, `trained_languages: ["ru"]`, `probability_cutoff`, `sliding_window_size: 5`, `feature_step_size: 10`, `tensor_arena_size` = probed arena on an S3 (start from `probe`/`arena_used_bytes`; 26–34 KB typical), `minimum_esphome_version`.
10. **Flash + smoke test** the `.tflite` as a `const uint8_t[]`, exercise the checks below, and record real FA/h over ≥ 24 h in the target room.

### 8.2 Firmware components we must implement (plain C, no ESPHome)

| # | Component | Size / cost | Source |
|---|---|---|---|
| 1 | I2S capture, ES7210, 16 kHz mono int16, 120 ms ring buffer | 3.8 KB ring + DMA buffers | own |
| 2 | Microfrontend: 40 ch / 30 ms / 10 ms, 125–7500 Hz, PCAN + NR + log, uint16 out | ~10 KB RAM (PSRAM-able), ~1–2 ms per 10 ms [inference] | `esphome/esp-micro-speech-features` (Apache-2.0) |
| 3 | Scaling `int8 = clamp((raw*256+333)/666 − 128)` | trivial | own |
| 4 | int8 inference: TFLM + esp-nn, 20-op resolver, 6 resource variables, 26 KB arena + 1 KB var arena, reset variables on start | flash 60 KB + 26 KB arena (PSRAM ok) + 1 KB; < 10 ms/inference | `espressif/esp-tflite-micro` 1.4.x + `esp-nn` 1.5.0 (Apache-2.0) |
| 5 | Smoothing/detection: uint8 ring of 5, `sum > cutoff*5`, 100-slice warm-up, ≥ 3 s cooldown, callback | < 100 B | own (~50 lines) |
| 6 | *Optional* VAD model | 34 KB flash, 16.8 KB arena | published `vad.tflite` |

Estimated total: **~100 KB flash, ~35–45 KB internal RAM** (60 KB model in flash; 26 KB arena in PSRAM if preferred). One core at a few percent utilization. PSRAM not strictly required.

### 8.3 Engineering gotchas to carry into the port

- Model is **stateful**: recreate/reset the interpreter per detection session or the ring buffers poison the first 3 s (ESPHome PR #22781).
- Compare cutoffs in integers (`int(cutoff*255)`); output tensor is **uint8**, scale 1/255, zp 0.
- `microwakeword/inference.py` defaults to `step_ms=20` — **wrong for v2 models**; pass `step_ms=10` for host-side replay.
- `feature_step_size` is a frontend property; all models on one device must share it (ESPHome enforces).
- Latency budget: 30 ms hop + 150 ms window + up to 3 s warm-up after start.
- `trained_languages` is metadata only; no runtime behaviour depends on it.
- v1 manifests are silently up-converted (arena 45,672, step 20); do not mix v1/v2 assumptions.
- On ESP32 the Apache frontend allocates its tables with `MALLOC_CAP_SPIRAM`; without PSRAM it falls back to internal heap — check free internal heap.

---

## Appendix: what was actually executed

- Parsed all published v2 `.tflite` files with the `tflite` flatbuffer parser: input/output dtype+quantisation, op histogram, tensor shapes, constant-buffer byte totals, parameter counts, and per-op MACs.
- Downloaded and read ESPHome `dev` component sources, `esp-micro-speech-features` sources, microWakeWord training code, notebook, and the model manifests.
- Installed Piper + a 63 MB Russian voice, synthesized «квадра» (0.894 s), ran the C microfrontend (`pymicro-features`) on it, and reproduced the int8 scaling (87×40 frames, −128…121, no saturation).
- Queried Hugging Face, GitHub, ESPHome docs/changelog, and the ESP component registry for versions, sizes, licenses and dates.
- Did not modify the workspace; all downloads/venv are under `/tmp/mww_research`.

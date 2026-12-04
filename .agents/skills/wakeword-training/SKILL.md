---
name: wakeword-training
description: Operate the «Квадра» wake word training stand (wakeword/: microWakeWord, TTS positives, Russian negatives, features, MixedNet training, evaluation, export of the int8 tflite + manifest). Use for any task about wake word data, training runs, evaluation, cutoffs or new model versions.
---

# Wake word training stand

State and commands: `wakeword/README.md` (Russian). Background and the artifact contract:
`docs/research/microwakeword.md`. Model versions and comparisons: `wakeword/models/README.md`.

## Layout

- Scripts and configs in `wakeword/` (committed). Everything heavy in `wakeword/work/`
  (gitignored): `venv/` (python 3.11), `src/micro-wake-word` (pinned commit), `voices/`,
  `audio/`, `features/<set>/<split>/` (RaggedMmap, uint16 raw), `train/<run>/`, `cache/` (logs
  `train_<run>.log`, sweeps `sweep_<run>.csv`).
- Keep HF_HOME / TORCH_HOME / PIP_CACHE_DIR inside `wakeword/work`. Delete raw downloads once
  their features exist. Check free disk before big steps; stop and report below 3 GB.
- One training at a time (CPU, M1 Pro: ~5 min per 10k steps). Runs are resumable; name them
  `v<major><letter>` and never overwrite another run's directory.

## Invariants (do not break)

- 16 kHz mono; features 40 ch, 30 ms window, **10 ms step** everywhere; model stride 3.
  Verify any external features' stride (100 frames per second) before using them.
- Speaker-disjoint splits: test = piper:dmitri + silero:ru_karina, validation = silero:ru_gamat.
  Real-speech negatives split by speaker; ambient val/test never used for training or mining.
- Evaluation is `wakeword/evaluate.py` on fixed sets — same sets for every model so numbers stay
  comparable: recall on test positives, hard-negative FA %, TTS-sentence FA %, ambient FA/h on
  continuous streams (flat and "gap" with noise pauses) with the firmware logic: mean of 5 >
  cutoff, 100-slice warm-up, 100-slice cooldown. Never quote the trainer's own ROC as the result.
- Artifact: int8 stateful `.tflite` (in `[1,3,40]` int8 scale 26/255 zp −128, out uint8) +
  v2 manifest (`probability_cutoff`, `sliding_window_size` 5, `feature_step_size` 10,
  `tensor_arena_size`, `trained_languages: ["ru"]`). Save releases to
  `wakeword/models/kvadra-vN/` (tflite, json, sweep.csv) and update `models/README.md`.

## Data sources and network

- Positives: Piper ru denis/dmitri (CC0), Silero v5 CIS base (MIT; models.silero.ai unreachable
  here → HF mirror `adeshkin/silero-models-v5-cis-base-nostress`). QA with Vosk small ru
  (`qa_positives.py`; its lexicon lacks «квадра» → phonetic-neighbour tolerance).
- Negatives: Common Voice ru (CC0), Russian LibriSpeech SLR96 (public domain in the USA), FLEURS
  (CC BY), FMA (CC BY). Hugging Face is slow from this host (~50 KB/s); www.openslr.org main host
  is fast at times — use resumable byte ranges and streaming `tarfile` `r|gz`.
- Any non-commercial source (kahrendt HF features, WHAM, Piper ruslan, Silero non-CIS) only for
  prototypes, listed in the README licence table.

## Known results (do not re-learn)

- v1 (v1g) is the reference: 86 % recall @0.5 with ~10–14 FA/h; 21 % @0.99 with ~0.3 FA/h.
- Did not help: more RuLS hours, mined negatives, pointwise 96, all 28 Silero/Piper voices.
- The limit is confidence on unseen voices: next lever is real recordings (mic of the board).

## Report

Data hours per set/split, what changed vs the reference run, a frontier table (recall at
≤ 2 and ≤ 0.5 FA/h gap, and @0.5), wall times, disk used, problems. Mark guesses `[inferred]`.

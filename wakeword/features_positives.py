#!/usr/bin/env python3
"""Generate augmented positive spectrograms with the trainer's own pipeline.

Uses microwakeword Clips -> Augmentation (RIR + background noise, gain, EQ,
pitch, jitter) -> SpectrogramGeneration(step_ms=10).  Each augmented 3.2 s clip
is stored as one uint16 spectrogram; the training config uses
truncation_strategy="split" to cut 1.5 s windows with varying offsets (this
replaces the notebook's 10 x float32 slides and keeps the dataset in budget).

Output:
    work/features/positives/<split>/positives_mmap

Example:
    python features_positives.py --splits training --limit 100   # smoke
    python features_positives.py                                 # all splits
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import math
import random

import numpy as np
import soundfile as sf
from mmap_ninja.ragged import RaggedMmap

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
AUDIO = WORK / "audio" / "pos_split"
OUT = WORK / "features" / "positives"
BACKGROUND = WORK / "background"


def to_u16(features: np.ndarray) -> np.ndarray:
    # pymicro-features returns float in the model's 0..26 scale; uint16 raw =
    # float * 25.6 (data.py multiplies uint16 by 1/25.6 again).
    return np.rint(np.clip(features, 0.0, 26.0) * 25.6).astype(np.uint16)


class WavClips:
    """Minimal Clips-compatible loader (datasets>=5 needs torchcodec for Audio).

    Reads 16 kHz mono WAVs with soundfile and yields float32 arrays in [-1, 1],
    matching what microwakeword.audio.clips.Clips produced.
    """

    def __init__(self, input_directory: str, file_pattern: str = "*.wav"):
        self.paths = sorted(Path(input_directory).glob(file_pattern))
        self.remove_silence = False
        self.trim_zeros = False
        self.trimmed_clip_duration_s = None
        self.repeat_clip_min_duration_s = 0.0

    def _load(self, path: Path) -> np.ndarray:
        x, sr = sf.read(str(path), dtype="float32", always_2d=False)
        if x.ndim > 1:
            x = x.mean(axis=1)
        if sr != 16000:
            from scipy.signal import resample_poly

            x = resample_poly(x, 16000, sr).astype(np.float32)
        return x

    def repeat_clip(self, audio_samples: np.ndarray) -> np.ndarray:
        original = audio_samples
        desired = int(self.repeat_clip_min_duration_s * 16000)
        while audio_samples.shape[0] < desired:
            audio_samples = np.append(audio_samples, original)
        return audio_samples

    def audio_generator(self, split=None, repeat: int = 1):
        for _ in range(repeat):
            for p in self.paths:
                yield self.repeat_clip(self._load(p))

    def get_random_clip(self):
        return self.repeat_clip(self._load(random.choice(self.paths)))

    def random_audio_generator(self, max_clips: int = math.inf):
        while max_clips > 0:
            max_clips -= 1
            yield self.get_random_clip()

    def __len__(self) -> int:
        return len(self.paths)


def build_split(split: str, limit: int | None, shard_index: int = 0, shards: int = 1,
                audio_dir: Path | None = None, out_dir: Path | None = None) -> dict:
    from microwakeword.audio.augmentation import Augmentation
    from microwakeword.audio.spectrograms import SpectrogramGeneration

    src = (audio_dir or AUDIO) / split
    files = sorted(src.glob("*.wav"))
    if not files:
        raise SystemExit(f"no WAVs in {src}")
    if limit:
        files = files[:limit]
    if shards > 1:
        files = files[shard_index::shards]
        # Clips globs a directory; use a trimmed view via a temp symlink dir.
        import os
        import tempfile

        tmp = Path(tempfile.mkdtemp(prefix=f"clips_{split}_", dir=str(WORK / "cache")))
        for f in files:
            os.link(f, tmp / f.name)
        src = tmp

    impulse = BACKGROUND / "mit_rirs"
    bg = [str(p) for p in (BACKGROUND / "fma_16k", BACKGROUND / "audioset_16k")
          if p.exists() and any(p.glob("*.wav"))]
    if not impulse.exists() or not any(impulse.glob("*.wav")):
        raise SystemExit(f"missing RIRs in {impulse} (run negatives.py --source rir)")
    if not bg:
        raise SystemExit(f"no background audio in {BACKGROUND} (run negatives.py --source background)")

    clips = WavClips(input_directory=str(src), file_pattern="*.wav")
    augmenter = Augmentation(
        augmentation_duration_s=3.2,
        augmentation_probabilities={
            "SevenBandParametricEQ": 0.1,
            "TanhDistortion": 0.1,
            "PitchShift": 0.1,
            "BandStopFilter": 0.1,
            "AddColorNoise": 0.1,
            "AddBackgroundNoise": 0.75,
            "Gain": 1.0,
            "RIR": 0.5,
        },
        impulse_paths=[str(impulse)],
        background_paths=bg,
        background_min_snr_db=-5,
        background_max_snr_db=10,
        min_jitter_s=0.195,
        max_jitter_s=0.205,
    )
    gen = SpectrogramGeneration(
        clips=clips, augmenter=augmenter, step_ms=10, slide_frames=None
    )

    name = "positives_mmap" if shards == 1 else f"positives_{shard_index:02d}_mmap"
    out = (out_dir or OUT) / split / name
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists():
        return {"split": split, "skipped": True, "path": str(out)}

    t0 = time.time()
    count = [0]
    total_frames = [0]

    def samples():
        for spec in gen.spectrogram_generator():
            count[0] += 1
            total_frames[0] += spec.shape[0]
            if count[0] % 500 == 0:
                print(f"  {split}: {count[0]} clips, {total_frames[0]/100/3600:.2f} h features", flush=True)
            yield to_u16(spec)

    RaggedMmap.from_generator(
        out_dir=str(out), sample_generator=samples(), batch_size=100, verbose=False
    )
    # Stride check: 3.2 s augmented clip must yield ~320 frames (100 fps).
    r = RaggedMmap(str(out))
    first = r[0] if len(r) else np.zeros((0, 40), dtype=np.uint16)
    fps = first.shape[0] / 3.2
    if abs(fps - 100) > 5:
        raise SystemExit(f"stride check failed for {split}: {first.shape[0]} frames / 3.2 s = {fps:.1f} fps")
    return {
        "split": split,
        "clips": count[0],
        "frames": total_frames[0],
        "hours": round(total_frames[0] / 100 / 3600, 3),
        "fps": round(fps, 1),
        "seconds": round(time.time() - t0, 1),
        "path": str(out),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--splits", default="training,validation,testing")
    ap.add_argument("--limit", type=int, default=None, help="debug: N clips per split")
    ap.add_argument("--shard-index", type=int, default=0)
    ap.add_argument("--shards", type=int, default=1)
    ap.add_argument("--audio-dir", type=Path, default=None)
    ap.add_argument("--out-dir", type=Path, default=None)
    args = ap.parse_args()
    (args.out_dir or OUT).mkdir(parents=True, exist_ok=True)
    for split in [s.strip() for s in args.splits.split(",") if s.strip()]:
        info = build_split(split, args.limit, args.shard_index, args.shards,
                           args.audio_dir, args.out_dir)
        print("RESULT", info, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

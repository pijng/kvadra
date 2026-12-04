#!/usr/bin/env python3
"""Smoke-check a folder of generated WAVs.

Reports sample rate / channels / durations and runs the C microfrontend
(pymicro-features, 40 channels, 30 ms window, 10 ms step) on a few clips.

Examples:
    python smoke.py --dir work/smoke --listen
    python smoke.py --dir work/smoke --frontend 3
"""

from __future__ import annotations

import argparse
import shutil
import statistics
import sys
import wave
from collections import Counter, OrderedDict
from pathlib import Path

import numpy as np


def wav_info(path: Path) -> tuple[int, int, int, float]:
    with wave.open(str(path), "rb") as w:
        return w.getframerate(), w.getnchannels(), w.getsampwidth(), w.getnframes() / w.getframerate()


def read_pcm(path: Path) -> tuple[np.ndarray, int]:
    with wave.open(str(path), "rb") as w:
        sr = w.getframerate()
        data = w.readframes(w.getnframes())
    return np.frombuffer(data, dtype="<i2"), sr


def voice_of(path: Path) -> str:
    return path.stem.split("__")[0]


def frontend(path: Path) -> tuple[int, int, int, int, int]:
    """Run pymicro-features on 10 ms chunks.

    pymicro-features 2.0.x returns float32 values already divided by 25.6
    (the model's 0..26 input scale); the raw frontend uint16 value is
    features * 25.6.
    """
    from pymicro_features import MicroFrontend

    pcm, sr = read_pcm(path)
    if sr != 16000:
        raise SystemExit(f"{path.name}: expected 16 kHz, got {sr}")
    fe = MicroFrontend()  # 40 ch / 30 ms window / 10 ms step, v2 defaults
    raw = pcm.astype("<i2").tobytes()
    feats = []
    i = 0
    while i + 320 <= len(raw):
        out = fe.process_samples(raw[i : i + 320])
        i += out.samples_read * 2
        if out.features:
            feats.append(out.features)
    arr = np.array(feats, dtype=np.float32)
    if arr.size == 0:
        return 0, 0, 0, 0, 0
    raw = np.rint(arr * 25.6).astype(np.int32)
    return arr.shape[0], int(np.floor(arr.min())), int(np.ceil(arr.max())), int(raw.min()), int(raw.max())


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", type=Path, default=Path(__file__).resolve().parent / "work" / "smoke")
    ap.add_argument("--frontend", type=int, default=3, help="run the microfrontend on N clips")
    ap.add_argument("--listen", action="store_true", help="copy one sample per voice to <dir>/listen/")
    args = ap.parse_args()

    files = sorted(args.dir.glob("*.wav"))
    if not files:
        raise SystemExit(f"no WAV files in {args.dir}")

    durations, fmts = [], Counter()
    per_voice = OrderedDict()
    for f in files:
        sr, ch, width, dur = wav_info(f)
        fmts[(sr, ch, width)] += 1
        durations.append(dur)
        per_voice.setdefault(voice_of(f), []).append((f, dur))

    print(f"dir:      {args.dir}")
    print(f"clips:    {len(files)}")
    print(f"voices:   {len(per_voice)} ({', '.join(per_voice)})")
    print("formats:  " + ", ".join(f"{sr} Hz/{ch}ch/{width*8}bit x{n}" for (sr, ch, width), n in fmts.items()))
    print(
        "duration: min={:.3f}s median={:.3f}s max={:.3f}s mean={:.3f}s".format(
            min(durations), statistics.median(durations), max(durations), statistics.mean(durations)
        )
    )
    for voice, items in per_voice.items():
        ds = [d for _, d in items]
        print(f"  {voice:24s} n={len(ds):4d} median={statistics.median(ds):.3f}s")

    if args.frontend:
        print(f"\nmicrofrontend (10 ms step) on {min(args.frontend, len(files))} clips:")
        picks = np.linspace(0, len(files) - 1, args.frontend).round().astype(int)
        for i in sorted(set(int(x) for x in picks)):
            frames, flo, fhi, ulo, uhi = frontend(files[i])
            print(
                f"  {files[i].name:52s} frames={frames:4d} x 40  "
                f"float={flo}..{fhi}  uint16(raw)={ulo}..{uhi}"
            )

    if args.listen:
        listen = args.dir / "listen"
        if listen.exists():
            shutil.rmtree(listen)
        listen.mkdir(parents=True)
        for voice, items in per_voice.items():
            f = items[len(items) // 2][0]
            dst = listen / f"{voice}.wav"
            shutil.copy(f, dst)
            print(f"listen:   {dst}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

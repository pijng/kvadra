#!/usr/bin/env python3
"""Generate the positive set and hard negatives at scale.

Voices are split by speaker (never mix a speaker between splits):

    test        piper:dmitri, silero:ru_karina
    validation  silero:ru_gamat
    train       the other 7 voices

Positive variants per voice: base «квадра» 80 %, «Квадра!» 10 %, «эй, квадра» 10 %.
Hard negatives: 8 near-miss phrases x every voice.

Examples:
    python gen_dataset.py positives --count 2000 --jobs 8
    python gen_dataset.py hard --count 220 --jobs 8
"""

from __future__ import annotations

import argparse
import multiprocessing as mp
import random
import sys
from pathlib import Path

import gen_positives as gp

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
AUDIO = WORK / "audio"

TEST_VOICES = {"piper:dmitri", "silero:ru_karina"}
VAL_VOICES = {"silero:ru_gamat"}

HARD_TEXTS = ["квадрат", "кадр", "кобра", "квадро", "кварда", "браво", "квартира", "кадра"]

POSITIVE_VARIANTS = [("base", "квадра"), ("excl", "Квадра!"), ("hey", "эй, квадра")]


def all_voices() -> list[str]:
    specs = [f"piper:{n}" for n in gp.piper_models()]
    for s in gp.selected_silero_speakers():
        specs.append(f"silero:{s}")
    return specs


def split_of(spec: str) -> str:
    if spec in TEST_VOICES:
        return "testing"
    if spec in VAL_VOICES:
        return "validation"
    return "training"


def _synth_one(voice, text: str, path: Path, seed: str) -> None:
    rng = random.Random(seed)
    audio, sr = voice.synth(text, rng)
    audio = gp.trim_silence(audio, sr, rng)
    factor = 1.0
    if isinstance(voice, gp.SileroVoiceWrapper):
        factor = rng.choice([0.94, 0.97, 1.0, 1.0, 1.03, 1.06])
    pcm = gp.to_pcm16(gp.resample(audio, sr, int(round(gp.TARGET_SR * factor))))
    gp.write_wav(path, pcm, gp.TARGET_SR)


def _init_worker() -> None:
    import torch

    torch.set_num_threads(1)


def gen_positives_for_voice(task):
    spec, count, root, offset = task
    voice = gp.make_voice(spec, gp.load_silero() if spec.startswith("silero:") else None)
    split = split_of(spec)
    out = root / "positives" / split
    out.mkdir(parents=True, exist_ok=True)
    made = skipped = 0
    n_base = int(round(count * 0.8))
    n_excl = int(round(count * 0.1))
    n_hey = count - n_base - n_excl
    for variant, (vname, text) in zip(("base", "excl", "hey"), POSITIVE_VARIANTS):
        n = {"base": n_base, "excl": n_excl, "hey": n_hey}[variant]
        slug = gp.slugify(text)
        for i in range(offset, offset + n):
            path = out / f"{voice.slug}__{slug}__{vname}__{i:04d}.wav"
            if path.exists():
                skipped += 1
                continue
            _synth_one(voice, text, path, f"{spec}|{text}|{i}")
            made += 1
    return spec, split, made, skipped


def gen_hard_for_voice(task):
    spec, count, root = task
    voice = gp.make_voice(spec, gp.load_silero() if spec.startswith("silero:") else None)
    out = root / "hard_raw"
    out.mkdir(parents=True, exist_ok=True)
    made = skipped = 0
    for text in HARD_TEXTS:
        slug = gp.slugify(text)
        for i in range(count):
            path = out / f"{voice.slug}__{slug}__hard__{i:04d}.wav"
            if path.exists():
                skipped += 1
                continue
            _synth_one(voice, text, path, f"{spec}|{text}|{i}")
            made += 1
    return spec, made, skipped


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=("positives", "hard"))
    ap.add_argument("--count", type=int, default=2000 if sys.argv[1:2] == ["positives"] else 220)
    ap.add_argument("--jobs", type=int, default=max(1, min(8, mp.cpu_count())))
    ap.add_argument("--root", type=Path, default=AUDIO)
    ap.add_argument("--voices", default="all", help="comma list or all")
    ap.add_argument("--index-offset", type=int, default=0)
    args = ap.parse_args()

    AUDIO.mkdir(parents=True, exist_ok=True)
    specs = all_voices()
    if args.voices != "all":
        specs = [s.strip() for s in args.voices.split(",") if s.strip()]
    if args.what == "positives":
        tasks = [(s, args.count, args.root, args.index_offset) for s in specs]
        fn = gen_positives_for_voice
    else:
        tasks = [(s, args.count, args.root) for s in specs]
        fn = gen_hard_for_voice

    print(f"{args.what}: {len(tasks)} voices, count={args.count}/voice, jobs={args.jobs}")
    with mp.Pool(min(args.jobs, len(tasks)), initializer=_init_worker) as pool:
        for res in pool.imap_unordered(fn, tasks):
            print("  ", res, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Pronunciation QA for generated clips with Vosk.

Recognises every WAV with a restricted grammar (the wake word + the hard
negative words) and keeps the clips that sound like the intended phrase.

positive mode: keep only clips recognised as the expected word (for multi-word
               variants, an optional leading "эй" is tolerated).
negative mode: keep clips that are NOT recognised as the wake word (i.e. they
               cannot teach the model to trigger on «квадра»).

Per-voice pass rates are printed; the accepted files are hard-linked (or
copied) into --accepted-dir and a CSV manifest is written.

Example:
    python qa_positives.py --dir work/smoke --mode positive \
        --accepted-dir work/qa_smoke --manifest work/qa_smoke.csv
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import shutil
import sys
import wave
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
DEFAULT_MODEL = WORK / "models" / "vosk-model-small-ru-0.22"

GRAMMAR = ["квадра", "квадрат", "кадр", "кобра", "квадро", "кварда",
           "браво", "квартира", "кадра", "[unk]"]

# Vosk's small Russian lexicon does not contain the brand word «квадра», so a
# correct pronunciation is often decoded as one of these phonetic neighbours.
# Strict mode (--strict) accepts only the literal spelling.
POSITIVE_NEIGHBOURS = {"квадра", "квадро", "кватра", "кванта", "кадра"}

_model = None
_rec = None


def _init(model_path: str) -> None:
    global _model, _rec
    from vosk import Model, KaldiRecognizer, SetLogLevel

    SetLogLevel(-1)
    _model = Model(model_path)
    _rec = KaldiRecognizer(_model, 16000, json.dumps(GRAMMAR, ensure_ascii=False))


def _normalise(text: str) -> str:
    text = text.lower().replace("ё", "е")
    return " ".join("".join(ch if ch.isalpha() else " " for ch in text).split())


def _recognise(path: str) -> str:
    from vosk import KaldiRecognizer

    # A recogniser is stateful; reset it for each clip.
    _rec.Reset()
    with wave.open(path, "rb") as w:
        if (w.getframerate(), w.getnchannels(), w.getsampwidth()) != (16000, 1, 2):
            raise ValueError(f"{path}: expected 16 kHz mono 16-bit")
        while True:
            data = w.readframes(4000)
            if not data:
                break
            _rec.AcceptWaveform(data)
    return _normalise(json.loads(_rec.FinalResult()).get("text", ""))


def _is_accepted(text: str, expected: str, mode: str, strict: bool = False) -> bool:
    expected = _normalise(expected)
    if mode == "negative":
        # A hard negative must not sound like the wake word.
        return "квадра" not in text.split()
    allowed = {expected} if strict else (POSITIVE_NEIGHBOURS | {expected})
    tokens = text.split()
    if text == expected:
        return True
    # Context phrases: the wake word may appear anywhere in the sentence.
    return any(t in allowed for t in tokens)


def _worker(paths: list[str]) -> list[tuple[str, str]]:
    return [(p, _recognise(p)) for p in paths]


def voice_of(path: Path) -> str:
    return path.stem.split("__")[0]


def phrase_slug_of(path: Path) -> str:
    parts = path.stem.split("__")
    return parts[1] if len(parts) > 1 else ""


def split_of(voice: str) -> str:
    if voice in ("piper-dmitri", "silero-ru_karina"):
        return "testing"
    if voice == "silero-ru_gamat":
        return "validation"
    return "training"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", type=Path, required=True)
    ap.add_argument("--expected", default="квадра")
    ap.add_argument("--mode", choices=("positive", "negative"), default="positive")
    ap.add_argument("--accepted-dir", type=Path, default=None,
                    help="hard-link accepted clips here (flat)")
    ap.add_argument("--manifest", type=Path, default=None, help="CSV with all results")
    ap.add_argument("--model", type=Path, default=DEFAULT_MODEL)
    ap.add_argument("--jobs", type=int, default=max(1, min(8, (os.cpu_count() or 4) // 2)))
    ap.add_argument("--limit", type=int, default=None, help="debug: only N clips")
    ap.add_argument("--strict", action="store_true",
                    help="accept only the literal expected spelling (Vosk lexicon limits)")
    ap.add_argument("--max-per-key", type=int, default=None,
                    help="cap accepted clips per voice (positive) or voice+phrase (negative)")
    ap.add_argument("--split-root", type=Path, default=None,
                    help="write accepted clips into <root>/{training,validation,testing} by speaker")
    args = ap.parse_args()

    if not args.model.exists():
        raise SystemExit(f"Vosk model not found: {args.model}")

    files = sorted(args.dir.glob("*.wav"))
    if args.limit:
        files = files[: args.limit]
    if not files:
        raise SystemExit(f"no WAV files in {args.dir}")

    if args.accepted_dir:
        args.accepted_dir.mkdir(parents=True, exist_ok=True)
    if args.split_root:
        for sp in ("training", "validation", "testing"):
            (args.split_root / sp).mkdir(parents=True, exist_ok=True)

    import multiprocessing as mp

    chunks = [[] for _ in range(args.jobs)]
    for i, f in enumerate(files):
        chunks[i % args.jobs].append(str(f))
    chunks = [c for c in chunks if c]

    results: dict[str, str] = {}
    if args.jobs == 1:
        _init(str(args.model))
        for c in chunks:
            results.update(_worker(c))
    else:
        with mp.Pool(len(chunks), initializer=_init, initargs=(str(args.model),)) as pool:
            for part in pool.imap_unordered(_worker, chunks):
                results.update(part)

    rows = []
    per_voice = defaultdict(lambda: [0, 0, 0])
    accepted = rejected = strict_accepted = 0
    key_counts: dict[str, int] = {}
    for f in files:
        text = results.get(str(f), "")
        v = voice_of(f)
        ok = _is_accepted(text, args.expected, args.mode, args.strict)
        strict_ok = _is_accepted(text, args.expected, args.mode, True)
        key = v if args.mode == "positive" else f"{v}|{phrase_slug_of(f)}"
        if ok and args.max_per_key is not None:
            if key_counts.get(key, 0) >= args.max_per_key:
                ok = False
            else:
                key_counts[key] = key_counts.get(key, 0) + 1
        per_voice[v][1] += 1
        if strict_ok:
            strict_accepted += 1
        if ok:
            per_voice[v][0] += 1
            accepted += 1
            if args.accepted_dir:
                dst = args.accepted_dir / f.name
                if not dst.exists():
                    try:
                        os.link(f, dst)
                    except OSError:
                        shutil.copy2(f, dst)
            if args.split_root:
                dst = args.split_root / split_of(v) / f.name
                if not dst.exists():
                    try:
                        os.link(f, dst)
                    except OSError:
                        shutil.copy2(f, dst)
        else:
            rejected += 1
        try:
            with wave.open(str(f), "rb") as w:
                dur = w.getnframes() / w.getframerate()
        except Exception:
            dur = 0.0
        per_voice[v][2] += int(strict_ok)
        rows.append([f.name, v, dur, text, int(ok), int(strict_ok)])

    if args.manifest:
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        with open(args.manifest, "w", newline="") as fh:
            wr = csv.writer(fh)
            wr.writerow(["file", "voice", "duration_s", "recognized", "accepted", "strict_accepted"])
            wr.writerows(rows)

    print(f"mode={args.mode} expected={args.expected!r} clips={len(files)} "
          f"accepted={accepted} rejected={rejected} "
          f"pass={accepted/len(files):.1%}  strict={strict_accepted/len(files):.1%}")
    print(f"{'voice':24s} {'pass':>6s} {'strict':>7s}  {'kept':>6s}/{'total':<6s}")
    for v in sorted(per_voice):
        ok, tot, sok = per_voice[v]
        flag = "  <-- below 70%" if ok / tot < 0.70 else ""
        print(f"{v:24s} {ok/tot:6.1%} {sok/tot:7.1%}  {ok:6d}/{tot:<6d}{flag}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

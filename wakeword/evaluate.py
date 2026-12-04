#!/usr/bin/env python3
"""Cutoff sweep for the quantized streaming model (firmware detection logic).

Per set the model probabilities are computed once; cutoffs are then swept:

  recall          test positives: max 5-slice mean > cutoff
  hard-neg FA     hard-negative test clips triggering at least once
  TTS-sentence FA TTS speech test clips triggering at least once
  ambient FA/h    all ambient test features concatenated into one continuous
                  stream, mean of 5 > cutoff, 100-slice (3 s) warm-up and
                  100-slice (3 s) cooldown per accept — exactly the firmware
                  logic (window 5, no re-arm before cooldown).

The quantized model is reset to its zero state before every clip; the ambient
stream keeps its state across concatenated corpora (it is one continuous stream).

Chosen cutoff = max recall with ambient <= 0.5 FA/h and TTS-sentence FA <= 2 %.
If no cutoff satisfies both, the frontier (highest recall points) is printed.

Usage:
  python evaluate.py --tflite models/kvadra-v1/kvadra.tflite --stride 3 \
      --out work/cache/sweep_v1.csv
"""

from __future__ import annotations

import argparse
import csv
import glob
from pathlib import Path

import numpy as np
from numpy.lib.stride_tricks import sliding_window_view
from mmap_ninja.ragged import RaggedMmap

from microwakeword.inference import Model

WORK = Path(__file__).resolve().parent / "work"
FEATURES = WORK / "features"

# One model output per stride (3) feature frames; the frontend hop is 10 ms.
OUTPUT_STEP_S = 0.03
WINDOW = 5


def load_clips(pattern: str) -> list[np.ndarray]:
    out = []
    for f in sorted(glob.glob(pattern)):
        r = RaggedMmap(f)
        out.extend(r[i] for i in range(len(r)))
    return out


def clip_ma(model: Model, clips: list[np.ndarray]) -> list[np.ndarray]:
    """Per-clip smoothed probabilities, model state reset before every clip."""
    res = []
    for spec in clips:
        model.model.reset_all_variables()
        p = np.asarray(model.predict_spectrogram(spec))
        if len(p) < WINDOW:
            res.append(np.array([]))
        else:
            res.append(sliding_window_view(p, WINDOW).mean(axis=-1))
    return res


def ambient_stream(model: Model, clips: list[np.ndarray]) -> np.ndarray:
    """Smoothed probabilities for one continuous concatenated stream."""
    if not clips:
        return np.array([])
    spec = np.concatenate(clips, axis=0)
    model.model.reset_all_variables()
    p = np.asarray(model.predict_spectrogram(spec))
    return sliding_window_view(p, WINDOW).mean(axis=-1) if len(p) >= WINDOW else np.array([])


def gapped_stream(model: Model, clips: list[np.ndarray], noise: np.ndarray,
                  seed: int = 7) -> np.ndarray:
    """Continuous stream with 0.5-1.5 s of low-level noise between clips.

    Each clip and each gap is faded in/out over 50 ms so that concatenation
    does not create digital clicks / abrupt level jumps.
    """
    if not clips or noise is None or len(noise) == 0:
        return np.array([])
    rng = np.random.default_rng(seed)
    fade = np.linspace(0.0, 1.0, 5, dtype=np.float32)[:, None]
    parts = []
    for spec in clips:
        s = spec.astype(np.float32)
        s[:5] *= fade
        s[-5:] *= fade[::-1]
        parts.append(np.rint(s).astype(np.uint16))
        gl = int(rng.integers(50, 151))
        off = int(rng.integers(0, max(1, len(noise) - gl)))
        g = noise[off:off + gl].astype(np.float32)
        g[:5] *= fade
        g[-5:] *= fade[::-1]
        parts.append(np.rint(g).astype(np.uint16))
    spec = np.concatenate(parts, axis=0)
    model.model.reset_all_variables()
    p = np.asarray(model.predict_spectrogram(spec))
    return sliding_window_view(p, WINDOW).mean(axis=-1) if len(p) >= WINDOW else np.array([])


def stream_hours(ma: np.ndarray) -> float:
    return len(ma) * OUTPUT_STEP_S / 3600.0


def fa_per_hour(ma: np.ndarray, cutoff: float, warmup: int = 100,
                cooldown_slices: int = 100) -> tuple[int, float]:
    if len(ma) == 0:
        return 0, 0.0
    cooldown = 0
    accepts = 0
    for i in range(warmup, len(ma)):
        if cooldown > 0:
            cooldown -= 1
            continue
        if ma[i] > cutoff:
            accepts += 1
            cooldown = cooldown_slices
    hours = stream_hours(ma)
    return accepts, accepts / hours if hours else 0.0


def frac_trigger(clips_ma: list[np.ndarray], cutoff: float) -> tuple[int, int]:
    hits = sum(
        1 for ma in clips_ma if len(ma) and float(np.max(ma)) > cutoff
    )
    return hits, len(clips_ma)


def cutoffs() -> list[float]:
    return [round(0.05 + 0.01 * i, 2) for i in range(95)]  # 0.05 .. 0.99


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tflite", required=True)
    ap.add_argument("--stride", type=int, default=3)
    ap.add_argument("--ambient-warmup", type=int, default=100)
    ap.add_argument("--out", default=None, help="write the full sweep table as CSV")
    ap.add_argument("--label", default=None, help="label printed with the summary")
    ap.add_argument("--no-gaps", action="store_true",
                    help="skip the realistic gapped stream (hard concatenation only)")
    args = ap.parse_args()
    label = args.label or Path(args.tflite).parent.name
    model = Model(args.tflite, stride=args.stride)

    print("loading features ...", flush=True)
    pos = load_clips(str(FEATURES / "positives/testing/*_mmap"))
    hard = load_clips(str(FEATURES / "hard_negatives/testing/*_mmap"))
    tts = load_clips(str(FEATURES / "speech_tts/testing/*_mmap"))
    amb_sources = {
        "fleurs": load_clips(str(FEATURES / "ambient/testing_ambient/*_mmap")),
        "cv": load_clips(str(FEATURES / "cv/testing_ambient/*_mmap")),
        "ruls": load_clips(str(FEATURES / "ruls/testing_ambient/*_mmap")),
    }
    amb = [c for cs in amb_sources.values() for c in cs]
    print(f"clips: pos={len(pos)} hard={len(hard)} tts={len(tts)} "
          f"ambient={ {k: len(v) for k, v in amb_sources.items()} }", flush=True)

    pos_ma = clip_ma(model, pos)
    hard_ma = clip_ma(model, hard)
    tts_ma = clip_ma(model, tts)
    amb_ma = ambient_stream(model, amb)
    amb_h = stream_hours(amb_ma)
    gap_ma = None
    if not args.no_gaps:
        noise_r = RaggedMmap(str(FEATURES / "gap_noise2" / "noise_mmap"))
        gap_ma = gapped_stream(model, amb, noise_r[0])
    gap_h = stream_hours(gap_ma) if gap_ma is not None else 0.0
    src_ma = {k: ambient_stream(model, v) for k, v in amb_sources.items() if v}
    print(f"ambient hours={amb_h:.3f} gapped={gap_h:.3f}  "
          + " ".join(f"{k}={stream_hours(v):.2f}h" for k, v in src_ma.items()), flush=True)

    table = []
    print(f"{'cut':>5} {'recall':>7} {'hardFA':>7} {'ttsFA':>7} "
          f"{'FAflat':>6} {'FA/h':>8} {'FAgap':>6} {'FA/h gap':>8}")
    for c in cutoffs():
        rh, rn = frac_trigger(pos_ma, c)
        hh, hn = frac_trigger(hard_ma, c)
        th, tn = frac_trigger(tts_ma, c)
        fa, faph = fa_per_hour(amb_ma, c, args.ambient_warmup)
        if gap_ma is not None:
            gfa, gfaph = fa_per_hour(gap_ma, c, args.ambient_warmup)
        else:
            gfa, gfaph = 0, 0.0
        row = dict(cutoff=c, recall=rh / rn, hard_fa=hh / hn, tts_fa=th / tn,
                   amb_fa=fa, amb_hours=amb_h, amb_fa_per_h=faph,
                   amb_fa_gap=gfa, amb_hours_gap=gap_h, amb_fa_per_h_gap=gfaph,
                   pos_hits=rh, pos_n=rn, hard_hits=hh, hard_n=hn,
                   tts_hits=th, tts_n=tn)
        table.append(row)
        if any(abs(c - x) < 1e-9 for x in
               (0.05, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 0.95, 0.99)):
            print(f"{c:5.2f} {row['recall']:7.2%} {row['hard_fa']:7.2%} "
                  f"{row['tts_fa']:7.2%} {fa:6d} {faph:8.3f} {gfa:6d} {gfaph:8.3f}",
                  flush=True)

    if args.out:
        with open(args.out, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(table[0]))
            w.writeheader()
            w.writerows(table)
        print(f"wrote {args.out}", flush=True)

    key = "amb_fa_per_h_gap" if gap_ma is not None else "amb_fa_per_h"
    ok = [r for r in table if r[key] <= 0.5 and r["tts_fa"] <= 0.02]
    if ok:
        # max recall; tie-break lowest ambient FA/h, then highest cutoff (safest)
        best = max(ok, key=lambda r: (r["recall"], -r[key], r["cutoff"]))
        print(f"[{label}] CHOSEN cutoff={best['cutoff']:.2f} "
              f"recall={best['recall']:.2%} hardFA={best['hard_fa']:.2%} "
              f"ttsFA={best['tts_fa']:.2%} "
              f"ambFA/h(gap)={best['amb_fa_per_h_gap']:.3f} "
              f"({best['amb_fa_gap']} FA in {gap_h:.2f} h) "
              f"ambFA/h(flat)={best['amb_fa_per_h']:.3f} "
              f"({best['amb_fa']} FA in {amb_h:.2f} h)")
        for k, ma in src_ma.items():
            a, f_ = fa_per_hour(ma, best["cutoff"], args.ambient_warmup)
            print(f"  {k}: {a} FA / {stream_hours(ma):.2f} h = {f_:.3f} FA/h")
    else:
        print(f"[{label}] NO cutoff meets ambient<=0.5 FA/h and tts<=2%; frontier:")
        for r in sorted(table, key=lambda r: -r["recall"])[:5]:
            print(f"  cut={r['cutoff']:.2f} recall={r['recall']:.2%} "
                  f"hardFA={r['hard_fa']:.2%} ttsFA={r['tts_fa']:.2%} "
                  f"ambFA/h(flat)={r['amb_fa_per_h']:.3f} "
                  f"ambFA/h(gap)={r['amb_fa_per_h_gap']:.3f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

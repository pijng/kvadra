#!/usr/bin/env python3
"""Pick a cutoff from tflite_streaming_roc.txt, write the v2 manifest, and
copy the quantized streaming model into wakeword/models/<name>/.

Example:
    python export.py --roc work/train/kvadra/tflite_stream_state_internal_quant/tflite_streaming_roc.txt \
        --tflite work/train/kvadra/tflite_stream_state_internal_quant/stream_state_internal_quant.tflite \
        --name kvadra-v0 --max-faph 0.5
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
OUT = WORK / "out"


def parse_roc(path: Path):
    auc = None
    rows = []
    for line in path.read_text().splitlines():
        m = re.match(r"AUC ([0-9.]+)", line)
        if m:
            auc = float(m.group(1))
        m = re.match(r"Cutoff ([0-9.]+): frr=([0-9.]+); faph=([0-9.]+)", line)
        if m:
            rows.append((float(m.group(1)), float(m.group(2)), float(m.group(3))))
    return auc, rows


def choose(rows, max_faph: float):
    viable = [r for r in rows if r[2] <= max_faph]
    if viable:
        # lowest cutoff = highest recall among those within the FA budget
        return min(viable, key=lambda r: r[0]), True
    # best trade-off: minimise faph, then frr
    return min(rows, key=lambda r: (r[2], r[1])), False


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--roc", type=Path, required=True)
    ap.add_argument("--tflite", type=Path, required=True)
    ap.add_argument("--name", default="kvadra-v0")
    ap.add_argument("--max-faph", type=float, default=0.5)
    ap.add_argument("--arena", type=int, default=30000)
    ap.add_argument("--cutoff", type=float, default=None,
                    help="override cutoff from the ROC table (e.g. 0.5)")
    ap.add_argument("--author", default="waveshare")
    ap.add_argument("--website", default="https://github.com/")
    args = ap.parse_args()

    auc, rows = parse_roc(args.roc)
    if not rows:
        raise SystemExit(f"no cutoffs in {args.roc}")
    (cutoff, frr, faph), within = choose(rows, args.max_faph)
    if args.cutoff is not None:
        cutoff = args.cutoff
        nearest = min(rows, key=lambda r: abs(r[0] - cutoff))
        frr, faph = nearest[1], nearest[2]
        print(f"AUC={auc} cutoff OVERRIDE={cutoff:.2f} "
              f"(ROC nearest {nearest[0]:.2f}: frr={frr:.4f} faph={faph:.3f})")
    else:
        print(f"AUC={auc} chosen cutoff={cutoff:.2f} frr={frr:.4f} faph={faph:.3f} "
              f"(within {args.max_faph} FA/h: {within})")

    OUT.mkdir(parents=True, exist_ok=True)
    model_out = OUT / "kvadra.tflite"
    shutil.copy2(args.tflite, model_out)
    manifest = {
        "type": "micro",
        "wake_word": "Квадра",
        "author": args.author,
        "website": args.website,
        "model": "kvadra.tflite",
        "trained_languages": ["ru"],
        "version": 2,
        "micro": {
            "probability_cutoff": round(cutoff, 2),
            "feature_step_size": 10,
            "sliding_window_size": 5,
            "tensor_arena_size": args.arena,
            "minimum_esphome_version": "2024.7.0",
        },
    }
    (OUT / "kvadra.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")

    dest = HERE / "models" / args.name
    dest.mkdir(parents=True, exist_ok=True)
    shutil.copy2(model_out, dest / "kvadra.tflite")
    shutil.copy2(OUT / "kvadra.json", dest / "kvadra.json")
    shutil.copy2(args.roc, dest / "tflite_streaming_roc.txt")
    print(f"wrote {model_out} ({model_out.stat().st_size} B) and {OUT/'kvadra.json'}")
    print(f"copied to {dest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

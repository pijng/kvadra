#!/usr/bin/env bash
# Stage 2: build the dataset end to end.
#
#   1. QA the stage-1 smoke set (Vosk, restricted grammar)
#   2. generate 20k positives (10 voices) + 17.6k hard negatives
#   3. QA filter, cap 1500/voice, split by speaker (train/val/test)
#   4. augmented positive features (3.2 s clips, RIR + FMA background)
#   5. negative sources -> 10 ms uint16 RaggedMmap
#   6. print stats and disk usage
#
# All caches stay inside wakeword/work.  Re-running skips finished steps.
# Aborts if free disk space would drop below 3 GB.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$HERE"
WORK="$HERE/work"
PY="$WORK/venv/bin/python"
export HF_HOME="$WORK/cache/hf"
export HF_DATASETS_CACHE="$WORK/cache/hf/datasets"
export TORCH_HOME="$WORK/cache/torch"
export PIP_CACHE_DIR="$WORK/cache/pip"
mkdir -p "$WORK/cache/hf" "$WORK/audio" "$WORK/features"

step() { echo; echo "== $(date +%H:%M:%S) $*"; }
free_gb() { df -k "$WORK" | awk 'NR==2{printf "%.1f", $4/1024/1024}'; }
guard_disk() {
    local g; g=$(free_gb)
    echo "  free: ${g} GB"
    if awk -v g="$g" 'BEGIN{exit !(g < 3)}'; then
        echo "STOP: free disk below 3 GB"
        exit 7
    fi
}

[ -x "$PY" ] || { echo "run ./setup.sh first"; exit 1; }
[ -f "$WORK/voices/silero_ru_selected.txt" ] || { echo "run ./voices.sh first"; exit 1; }
[ -d "$WORK/models/vosk-model-small-ru-0.22" ] || { echo "Vosk model missing: $WORK/models/vosk-model-small-ru-0.22"; exit 1; }
guard_disk

step "QA smoke set (stage 1 clips)"
if [ -d "$WORK/smoke" ]; then
    "$PY" qa_positives.py --dir "$WORK/smoke" --mode positive \
        --manifest "$WORK/cache/qa_smoke_stage2.csv" --jobs 8 || true
fi

step "Generate positives (2000/voice) and hard negatives (220/voice/phrase)"
if [ "$(find "$WORK/audio/pos_split" -name '*.wav' 2>/dev/null | wc -l)" -lt 14500 ] &&    [ "$(find "$WORK/audio/positives" -name '*.wav' 2>/dev/null | wc -l)" -lt 20000 ]; then
    "$PY" gen_dataset.py positives --count 2000 --jobs 8
fi
if [ "$(find "$WORK/audio/hard_accepted" -name '*.wav' 2>/dev/null | wc -l)" -lt 11000 ] &&    [ "$(find "$WORK/audio/hard_raw" -name '*.wav' 2>/dev/null | wc -l)" -lt 17600 ]; then
    "$PY" gen_dataset.py hard --count 220 --jobs 8
fi
if [ ! -d "$WORK/features/speech_tts/training/speech_tts_mmap" ] && [ ! -d "$WORK/audio/tts_neg/training" ]; then
    "$PY" gen_tts_negatives.py --texts sentences_ru.txt --repeat 1 --jobs 8
fi
if [ "$(find "$WORK/audio/ctx_raw" -name '*.wav' 2>/dev/null | wc -l)" -lt 3000 ]; then
    rm -rf "$WORK/audio/ctx_raw"; mkdir -p "$WORK/audio/ctx_raw"
    while IFS= read -r t; do
        "$PY" gen_positives.py --text "$t" --count 75 --out "$WORK/audio/ctx_raw" >/dev/null 2>&1 &
    done < context_phrases.txt
    wait
fi
if [ "$(find "$WORK/audio/near_raw" -name '*.wav' 2>/dev/null | wc -l)" -lt 7000 ]; then
    rm -rf "$WORK/audio/near_raw"; mkdir -p "$WORK/audio/near_raw"
    while IFS= read -r t; do
        "$PY" gen_positives.py --text "$t" --count 100 --out "$WORK/audio/near_raw" >/dev/null 2>&1 &
    done < near_phrases.txt
    wait
fi
guard_disk

step "QA filter + speaker-disjoint split (test=dmitri+karina, val=gamat)"
if [ ! -d "$WORK/audio/pos_split/training" ] || [ "$(find "$WORK/audio/pos_split" -name '*.wav' | wc -l)" -lt 14500 ]; then
    rm -rf "$WORK/audio/pos_split"
    for split in training validation testing; do
        "$PY" qa_positives.py --dir "$WORK/audio/positives/$split" --mode positive \
            --max-per-key 1500 --split-root "$WORK/audio/pos_split" \
            --manifest "$WORK/cache/qa_pos_$split.csv" --jobs 8
    done
fi
if [ "$(find "$WORK/audio/hard_accepted" -name '*.wav' 2>/dev/null | wc -l)" -lt 11000 ]; then
    rm -rf "$WORK/audio/hard_accepted" "$WORK/audio/hard_split"
    "$PY" qa_positives.py --dir "$WORK/audio/hard_raw" --mode negative \
        --max-per-key 150 --accepted-dir "$WORK/audio/hard_accepted" \
        --split-root "$WORK/audio/hard_split" \
        --manifest "$WORK/cache/qa_hard.csv" --jobs 8
fi
# context positives / near-miss sentences (v1)
"$PY" qa_positives.py --dir "$WORK/audio/ctx_raw" --mode positive --max-per-key 400 \
    --split-root "$WORK/audio/pos_split" --manifest "$WORK/cache/qa_ctx.csv" --jobs 8 || true
"$PY" qa_positives.py --dir "$WORK/audio/near_raw" --mode negative --max-per-key 100 \
    --accepted-dir "$WORK/audio/hard_accepted" --split-root "$WORK/audio/hard_split" \
    --manifest "$WORK/cache/qa_near.csv" --jobs 8 || true
guard_disk

step "Augmented positive features (10 ms, 3.2 s, 8 shards)"
if [ "$(find "$WORK/features/positives" -name '*_mmap' 2>/dev/null | wc -l)" -lt 9 ]; then
    run() { "$PY" features_positives.py --splits "$1" --shard-index "$2" --shards "$3"; }
    run training 0 6 & run training 1 6 & run training 2 6 &
    run training 3 6 & run training 4 6 & run training 5 6 &
    run validation 0 1 &
    run testing 0 2 & run testing 1 2 &
    wait
fi
guard_disk

step "Negative sources"
"$PY" negatives.py --source rir,background
SKIP_DOWNLOADS="${SKIP_DOWNLOADS:-0}"
if [ "$SKIP_DOWNLOADS" = "1" ]; then
    echo "  SKIP_DOWNLOADS=1: only local sources"
    NEG_SOURCES="ruls fleurs fma tts hard"
else
    NEG_SOURCES="common_voice golos ruls fleurs fma audioset tts hard"
fi
for src in $NEG_SOURCES; do
    echo "  -- $src"
    "$PY" negatives.py --source "$src" || echo "  WARNING: $src failed"
    guard_disk
done

step "Feature inventory"
"$PY" - <<'PYEOF'
from pathlib import Path
from mmap_ninja.ragged import RaggedMmap

root = Path("work/features")
total = 0
for d in sorted(root.rglob("*_mmap")):
    r = RaggedMmap(str(d))
    frames = sum(x.shape[0] for x in r)
    total += frames
    print(f"  {str(d):70s} clips={len(r):6d} hours={frames/100/3600:6.2f}")
print(f"  TOTAL frames={total} hours={total/100/3600:.2f}")
PYEOF

step "Disk"
du -sh "$WORK" "$WORK/venv" "$WORK/audio" "$WORK/features" "$WORK/voices" 2>/dev/null
guard_disk
echo
echo "done."

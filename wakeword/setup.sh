#!/usr/bin/env bash
# Stage 1: create the training stand.
#
#   wakeword/work/venv                 Python 3.11 venv
#   wakeword/work/src/micro-wake-word  pinned microWakeWord checkout
#   wakeword/work/voices               TTS voices / models (see voices.sh)
#   wakeword/work/smoke                smoke-test clips
#
# Idempotent: re-running reuses the venv/checkout and only fixes what is
# missing.  Safe to run after pulling the repo.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK="$HERE/work"
VENV="$WORK/venv"
PY="$VENV/bin/python"
SRC="$WORK/src/micro-wake-word"
REPO="https://github.com/OHF-Voice/micro-wake-word.git"
COMMIT="4665173cd35f1cff9a61e06fc427f124766c488e"   # 2026-07-06 "Pin dependencies (#98)"
PYTHON="${PYTHON:-python3.11}"

mkdir -p "$WORK/src" "$WORK/voices" "$WORK/cache"

step() { echo; echo "== $*"; }

step "venv ($PYTHON)"
if [ ! -x "$PY" ]; then
    "$PYTHON" -m venv "$VENV"
fi
"$PY" -m pip install -q -U pip setuptools wheel

step "Python dependencies"
"$PY" -m pip install -q -r "$HERE/requirements.txt"

step "microWakeWord @ $COMMIT"
if [ ! -d "$SRC/.git" ]; then
    git clone -q "$REPO" "$SRC"
fi
git -C "$SRC" fetch -q origin "$COMMIT" 2>/dev/null || true
git -C "$SRC" checkout -q --detach "$COMMIT"
"$PY" -m pip install -q --no-deps -e "$SRC"

step "Verify imports (TensorFlow must be CPU)"
"$PY" - "$SRC" <<'PYEOF'
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import tensorflow as tf
import numpy as np
import pymicro_features
import soundfile, scipy, piper, torch

devs = [d.device_type for d in tf.config.list_physical_devices()]
print(f"  tensorflow         {tf.__version__}  devices={devs}")
print(f"  numpy              {np.__version__}")
print(f"  pymicro-features   {pymicro_features.__version__ if hasattr(pymicro_features,'__version__') else '2.x'}")
print(f"  soundfile          {soundfile.__version__}")
print(f"  scipy              {scipy.__version__}")
print(f"  piper-tts          {getattr(piper, '__version__', '1.8.0')}")
print(f"  torch              {torch.__version__}  mps={torch.backends.mps.is_available()}")
import ai_edge_litert
print(f"  ai-edge-litert     ok")
if devs != ["CPU"]:
    sys.exit(f"unexpected TF devices: {devs} (macOS arm64 wheel should be CPU-only)")
PYEOF

step "Versions"
"$PY" -m pip list --format=freeze 2>/dev/null | grep -iE \
    '^(tensorflow|ai-edge-litert|numpy|pymicro-features|piper-tts|torch|soundfile|scipy|audiomentations|datasets|mmap.ninja|webrtcvad)' \
    | sed 's/^/  /'
echo "  microwakeword      $(git -C "$SRC" rev-parse --short HEAD)"

step "Disk"
du -sh "$WORK" "$VENV" "$SRC" 2>/dev/null | sed 's/^/  /'
echo
echo "done. next: ./voices.sh && ./work/venv/bin/python gen_positives.py --count 20 --out work/smoke"

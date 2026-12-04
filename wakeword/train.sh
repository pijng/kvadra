#!/usr/bin/env bash
# Train + quantize + evaluate «Квадра» with microWakeWord MixedNet.
#
#   ./train.sh 1000      # short timing/loss check (config work/train/kvadra_smoke.yaml)
#   ./train.sh 10000     # full run (train.yaml)
#
# Resumable: --restore_checkpoint 1 picks up best_weights/last_weights.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$HERE"
PY="$HERE/work/venv/bin/python"
STEPS="${1:-10000}"

export TF_CPP_MIN_LOG_LEVEL=2
export CUDA_VISIBLE_DEVICES=-1

if [ "$STEPS" = "10000" ]; then
    CONFIG="train.yaml"
else
    CONFIG="work/train/kvadra_smoke.yaml"
    mkdir -p work/train
    "$PY" - "$STEPS" <<'PYEOF'
import sys, yaml
steps = int(sys.argv[1])
cfg = yaml.safe_load(open("train.yaml"))
cfg["train_dir"] = "work/train/kvadra_smoke"
cfg["training_steps"] = [steps]
cfg["eval_step_interval"] = max(100, min(500, steps // 4))
yaml.safe_dump(cfg, open("work/train/kvadra_smoke.yaml", "w"), sort_keys=False)
PYEOF
fi

echo "config=$CONFIG steps=$STEPS start=$(date +%H:%M:%S)"
"$PY" run_train.py \
    --training_config="$CONFIG" \
    --train 1 \
    --restore_checkpoint 1 \
    --test_tf_nonstreaming 0 \
    --test_tflite_nonstreaming 0 \
    --test_tflite_nonstreaming_quantized 0 \
    --test_tflite_streaming 0 \
    --test_tflite_streaming_quantized 1 \
    --use_weights best_weights \
    mixednet \
    --pointwise_filters "64,64,64,64" \
    --repeat_in_block "1,1,1,1" \
    --mixconv_kernel_sizes '[5], [7,11], [9,15], [23]' \
    --residual_connection "0,0,0,0" \
    --first_conv_filters 32 \
    --first_conv_kernel_size 5 \
    --stride 3
echo "done=$(date +%H:%M:%S)"

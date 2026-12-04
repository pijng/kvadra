#!/usr/bin/env bash
# Download the TTS voices used for synthetic positives.
#
#   work/voices/ru_RU-{denis,dmitri}-medium.onnx(.json)   Piper, 22.05 kHz, CC0
#   work/voices/v5_cis_base*.pt                            Silero, 24 kHz, MIT
#   work/voices/licenses/                                  license texts
#   work/voices/silero_ru_selected.txt                     chosen ru_* speakers
#
# Idempotent: completed files are skipped, partial downloads resume.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK="$HERE/work"
VOICES="$WORK/voices"
PY="$WORK/venv/bin/python"
LIC="$VOICES/licenses"
HF_PIPER="https://huggingface.co/rhasspy/piper-voices/resolve/main/ru/ru_RU"
SILERO_OFFICIAL="https://models.silero.ai/models/tts/ru/v5_cis_base.pt"
SILERO_MIRROR="https://huggingface.co/adeshkin/silero-models-v5-cis-base-nostress/resolve/main/v5_cis_base_nostress.pt"

mkdir -p "$VOICES" "$LIC"
[ -x "$PY" ] || { echo "run ./setup.sh first ($PY missing)"; exit 1; }

size() { wc -c < "$1" 2>/dev/null | tr -d ' '; }

# download <url> <dest> <min-bytes>
download() {
    local url="$1" dest="$2" min="$3"
    if [ -f "$dest" ] && [ "$(size "$dest")" -ge "$min" ]; then
        echo "  ok      $(basename "$dest") ($(du -h "$dest" | cut -f1))"
        return 0
    fi
    echo "  get     $url"
    if ! curl -sSL --fail --retry 3 --connect-timeout 15 -C - -o "$dest" "$url"; then
        echo "  FAILED  $url"
        return 1
    fi
    if [ "$(size "$dest")" -lt "$min" ]; then
        echo "  FAILED  $(basename "$dest") is only $(size "$dest") bytes"
        return 1
    fi
    echo "  done    $(basename "$dest") ($(du -h "$dest" | cut -f1))"
}

echo "== Piper voices (CC0)"
for v in denis dmitri; do
    for ext in onnx onnx.json; do
        f="ru_RU-$v-medium.$ext"
        download "$HF_PIPER/$v/medium/$f" "$VOICES/$f" $([ "$ext" = onnx ] && echo 60000000 || echo 1000)
    done
    # model card (dataset + license info)
    curl -sSL --max-time 30 -o "$LIC/piper-$v-MODEL_CARD" \
        "https://huggingface.co/rhasspy/piper-voices/raw/main/ru/ru_RU/$v/medium/MODEL_CARD" || true
done

echo
echo "== Silero v5_cis_base (MIT)"
if [ -f "$VOICES/v5_cis_base.pt" ]; then
    echo "  ok      v5_cis_base.pt ($(du -h "$VOICES/v5_cis_base.pt" | cut -f1))"
elif [ -f "$VOICES/v5_cis_base_nostress.pt" ] && [ "$(size "$VOICES/v5_cis_base_nostress.pt")" -ge 50000000 ]; then
    echo "  ok      v5_cis_base_nostress.pt (MIT mirror, $(du -h "$VOICES/v5_cis_base_nostress.pt" | cut -f1))"
else
    # The official host is occasionally unreachable (TLS handshake timeout,
    # independent HTTP proxies also report the origin down).  Fall back to the
    # MIT-licensed mirror of the *same* v5 CIS base checkpoint, in its
    # v5_cis_base_nostress variant (identical for Russian: stress marks are
    # still required for Slavic words).
    if ! download "$SILERO_OFFICIAL" "$VOICES/v5_cis_base.pt" 50000000; then
        echo "  note    official models.silero.ai unreachable; using MIT HF mirror"
        rm -f "$VOICES/v5_cis_base.pt"
        download "$SILERO_MIRROR" "$VOICES/v5_cis_base_nostress.pt" 50000000
    fi
fi
curl -sSL --max-time 30 -o "$LIC/LICENSE_SILERO_CIS.txt" \
    "https://raw.githubusercontent.com/snakers4/silero-models/master/LICENSE_CIS" || true

echo
echo "== Selected Silero speakers"
SEL="$VOICES/silero_ru_selected.txt"
if [ ! -f "$SEL" ]; then
    cat > "$SEL" <<'EOF'
# Selected ru_* Silero v5 CIS base speakers (4 male + 4 female, f0 108-224 Hz).
# Re-pick with: python gen_positives.py --select-silero 8
ru_igor
ru_dmitriy
ru_gamat
ru_albina
ru_zhadyra
ru_ekaterina
ru_karina
ru_zhazira
EOF
    echo "  wrote $SEL"
fi

echo
"$PY" "$HERE/gen_positives.py" --list-voices
echo
du -sh "$VOICES" | sed 's/^/voices: /'

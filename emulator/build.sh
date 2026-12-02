#!/usr/bin/env bash
# Build the board emulator: Espressif QEMU at the pinned commit + patches/ + src/ (our device models).
#
#   emulator/build.sh               fetch (first run), patch, configure (first run), build
#   emulator/build.sh --clean       remove build/ and qemu-src/ first
#   emulator/build.sh --save-patch  record edits made in qemu-src/ into patches/, then build
#
# Upstream files are changed only through patches/. To change them: edit qemu-src/, run
# --save-patch. A clean qemu-src/ gets the patches applied; an edited one is left alone.
#
# Result: emulator/build/qemu-system-xtensa
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$here/qemu-src"
build="$here/build"
venv="$here/.venv"
read -r repo sha < "$here/qemu.pin"

patch="$here/patches/0001-esp32s3-amoled216.patch"
mode="${1:-}"
if [[ "$mode" == "--clean" ]]; then
    rm -rf "$build" "$src"
fi

# meson/ninja from a private venv: a stray ninja on PATH (e.g. depot_tools) must not win
if [[ ! -x "$venv/bin/ninja" ]]; then
    python3 -m venv "$venv"
    "$venv/bin/pip" install -q ninja meson
fi
export PATH="$venv/bin:$PATH"

# Upstream source at the pinned commit
if [[ "$(git -C "$src" rev-parse HEAD 2>/dev/null || true)" != "$sha" ]]; then
    rm -rf "$src"
    git init -q "$src"
    git -C "$src" remote add origin "$repo"
    git -C "$src" fetch -q --depth 1 origin "$sha"
    git -C "$src" checkout -q FETCH_HEAD
fi

if [[ "$mode" == "--save-patch" ]]; then
    git -C "$src" diff > "$patch"
    echo "saved: $patch"
elif git -C "$src" diff --quiet; then
    git -C "$src" apply "$patch"
elif ! cmp -s <(git -C "$src" diff) "$patch"; then
    echo "note: qemu-src/ has edits not in patches/ (record them with --save-patch)" >&2
fi

# Our device models, linked into the tree
ln -sfn "$here/src/hw/amoled216" "$src/hw/amoled216"
ln -sfn "$here/src/include/hw/amoled216" "$src/include/hw/amoled216"

if [[ ! -f "$build/build.ninja" ]]; then
    mkdir -p "$build"
    (cd "$build" && "$src/configure" --target-list=xtensa-softmmu \
        --enable-gcrypt --enable-sdl --disable-werror --disable-docs --disable-capstone \
        --disable-vnc --disable-strip --disable-slirp --disable-gnutls --disable-nettle)
fi
ninja -C "$build" qemu-system-xtensa
echo "built: $build/qemu-system-xtensa"

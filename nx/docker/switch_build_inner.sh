#!/bin/sh
set -e
SRC_DIR=/src
BUILD_DIR="${TKDR_BUILD_DIR:-/src/build/switch}"
GEN_DIR="${TKDR_GEN_DIR:-$SRC_DIR/build/gen}"
OUT_NRO="${TKDR_OUT_NRO:-tkdr-nx.nro}"
# Preserve existing release tkdr-nx.nro when building a tagged variant
if [ "$OUT_NRO" != "tkdr-nx.nro" ] && [ -f "$BUILD_DIR/tkdr-nx.nro" ]; then
    cp -p "$BUILD_DIR/tkdr-nx.nro" "$BUILD_DIR/.tkdr-nx.nro.keep"
fi
ICON_OPT=""
if [ -n "${TKDR_ICON:-}" ] && [ -f "$TKDR_ICON" ]; then
    ICON_OPT="-DTKDR_NRO_ICON=$TKDR_ICON"
fi
cmake -S "$SRC_DIR" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DGEN_DIR="$GEN_DIR" \
    -DTKDR_GIT_HASH="${TKDR_GIT_HASH:-sin-hash}" \
    $ICON_OPT
cmake --build "$BUILD_DIR" -j"$(nproc)"
if [ "$OUT_NRO" != "tkdr-nx.nro" ]; then
    mv -f "$BUILD_DIR/tkdr-nx.nro" "$BUILD_DIR/$OUT_NRO"
    if [ -f "$BUILD_DIR/.tkdr-nx.nro.keep" ]; then
        mv -f "$BUILD_DIR/.tkdr-nx.nro.keep" "$BUILD_DIR/tkdr-nx.nro"
    fi
fi
if [ "${TKDR_NO_SYMS:-0}" != "1" ]; then
    NM=/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm
    if [ -x "$NM" ]; then
        "$NM" -C --defined-only "$BUILD_DIR/tkdr.elf" > "$BUILD_DIR/tkdr.syms.txt"
        cp "$BUILD_DIR/tkdr.syms.txt" "$BUILD_DIR/tkdr-${TKDR_GIT_HASH:-sin-hash}.syms.txt"
    fi
fi
ls -lh "$BUILD_DIR/$OUT_NRO" "$BUILD_DIR/tkdr.elf"

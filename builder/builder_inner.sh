#!/bin/sh
set -e

EBOOT_SHA1="b9a0e3292738a833f4f8077e3959c3a0652c42cd"
SRC_DIR="/src"
WORK_DIR="/work"
EBOOT_FILE="/eboot/tkpsp.elf"

if [ ! -f "$EBOOT_FILE" ]; then
    echo "ERROR: decrypted EBOOT not mounted at $EBOOT_FILE" >&2
    exit 1
fi

mkdir -p "$WORK_DIR/gen" "$WORK_DIR/build"

# Cache key: EBOOT SHA-1 + all recompiler sources/tables
RECOMP_HASH=$(cat "$SRC_DIR"/recomp/*.py "$SRC_DIR"/recomp/*.json | sha1sum | cut -d' ' -f1)
STAMP="${EBOOT_SHA1}-${RECOMP_HASH}"

if [ "$(cat "$WORK_DIR/gen/.stamp" 2>/dev/null)" != "$STAMP" ] || [ ! -f "$WORK_DIR/gen/image.bin" ] || [ ! -f "$WORK_DIR/gen/sources.cmake" ]; then
    echo "[2/4] Recompiling MIPS -> C and image.bin..."
    rm -rf "$WORK_DIR/gen"
    mkdir -p "$WORK_DIR/gen"
    PYTHONPATH="$SRC_DIR" python3 -m recomp.emit "$EBOOT_FILE" "$WORK_DIR/gen" | tail -n 5
    echo "$STAMP" > "$WORK_DIR/gen/.stamp"
else
    echo "[2/4] Reusing cached recompiled C and image.bin"
fi

echo "[3/4] Compiling Nintendo Switch .nro with devkitA64..."
export TKDR_BUILD_DIR="$WORK_DIR/build"
export TKDR_GEN_DIR="$WORK_DIR/gen"
export TKDR_OUT_NRO="tkdr-nx.nro"
export TKDR_NO_SYMS="1"
export TKDR_GIT_HASH="${TKDR_GIT_HASH:-release}"
if [ -f /eboot/icon.in ]; then
    echo "  Converting icon to 256x256 JPEG..."
    gcc -O2 -I"$SRC_DIR/third_party/stb" -o /tmp/img2icon "$SRC_DIR/builder/img2icon.c" -lm
    /tmp/img2icon /eboot/icon.in "$WORK_DIR/icon.jpg"
    export TKDR_ICON="$WORK_DIR/icon.jpg"
elif [ -f /eboot/icon.jpg ]; then
    export TKDR_ICON="/eboot/icon.jpg"
fi

tr -d '\r' < "$SRC_DIR/nx/docker/switch_build_inner.sh" | sh

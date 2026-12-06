#!/usr/bin/env bash
set -euo pipefail

DOCKER_IMAGE="devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282"
TOOLS_IMAGE="tkdr-nx-tools:4"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT_DIR="$REPO_ROOT/build/sd"
T5_DIR=""
T5_EBOOT=""
T5_DATA=""
T5_MUSIC=""
ISO=""
EBOOT=""
TEXPACK=""
THREADS=8

usage() {
    cat <<'EOF'
Usage: builder/add_t5.sh [--out <dir>]
         [--t5-dir <NPUB30009/USRDIR> [--iso <game.iso>]]
         [--t5-eboot <EBOOT.elf> --t5-data <T55DATA1.BIN>]
         [--t5-music <at3_dir> [--iso <game.iso>]]
         [--texpack <pack.zip_or_dir>] [--threads <n>]
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT_DIR="${2:-}"; shift 2 ;;
        --t5-dir) T5_DIR="${2:-}"; shift 2 ;;
        --t5-eboot) T5_EBOOT="${2:-}"; shift 2 ;;
        --t5-data) T5_DATA="${2:-}"; shift 2 ;;
        --t5-music) T5_MUSIC="${2:-}"; shift 2 ;;
        --iso) ISO="${2:-}"; shift 2 ;;
        --eboot) EBOOT="${2:-}"; shift 2 ;;
        --texpack) TEXPACK="${2:-}"; shift 2 ;;
        --threads) THREADS="${2:-8}"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

if [ -z "$T5_DIR" ] && [ -z "$T5_EBOOT" ] && [ -z "$T5_DATA" ] && [ -z "$T5_MUSIC" ] && [ -z "$TEXPACK" ]; then
    usage
    exit 0
fi

if ! docker info >/dev/null 2>&1; then
    echo "ERROR: Docker daemon is not running." >&2
    exit 1
fi

host_path() {
    case "$(uname -s)" in
        MINGW*|MSYS*) cygpath -w "$1" ;;
        *) printf '%s\n' "$1" ;;
    esac
}

DOCKER_USER_ARGS=()
if [ "$(uname -s)" = "Linux" ]; then
    DOCKER_USER_ARGS=(-u "$(id -u):$(id -g)")
fi

ensure_tools_image() {
    if ! docker image inspect "$TOOLS_IMAGE" >/dev/null 2>&1; then
        echo "[builder] Building local tools image ($TOOLS_IMAGE with ffmpeg)..."
        MSYS_NO_PATHCONV=1 docker build -t "$TOOLS_IMAGE" -f "$(host_path "$REPO_ROOT/builder/Dockerfile.tools")" "$(host_path "$REPO_ROOT/builder")"
    fi
}

SD_APP_DIR="$OUT_DIR/switch/tkdr-nx"
mkdir -p "$SD_APP_DIR"
REPO_HOST="$(host_path "$REPO_ROOT")"

WANT_MUSIC_FROM_DATA=0
if [ -n "$T5_DIR" ]; then
    [ -d "$T5_DIR" ] || { echo "ERROR: directory not found: $(basename "$T5_DIR")" >&2; exit 1; }
    if [ -f "$T5_DIR/EBOOT.elf" ]; then
        T5_EBOOT="$T5_DIR/EBOOT.elf"
    elif [ -f "$T5_DIR/EBOOT.BIN.elf" ]; then
        T5_EBOOT="$T5_DIR/EBOOT.BIN.elf"
    else
        echo "ERROR: EBOOT.elf (or EBOOT.BIN.elf) not found in T5 folder. Decrypt EBOOT.BIN in RPCS3 first." >&2
        exit 1
    fi
    [ -f "$T5_DIR/T55DATA1.BIN" ] || { echo "ERROR: T55DATA1.BIN not found in T5 folder." >&2; exit 1; }
    T5_DATA="$T5_DIR/T55DATA1.BIN"
    WANT_MUSIC_FROM_DATA=1
fi

if [ -n "$T5_EBOOT" ] || [ -n "$T5_DATA" ]; then
    [ -n "$T5_EBOOT" ] && [ -n "$T5_DATA" ] || { echo "ERROR: both EBOOT.elf and T55DATA1.BIN are required." >&2; exit 1; }
    [ -f "$T5_EBOOT" ] || { echo "ERROR: file not found: $(basename "$T5_EBOOT")" >&2; exit 1; }
    [ -f "$T5_DATA" ] || { echo "ERROR: file not found: $(basename "$T5_DATA")" >&2; exit 1; }
    ELF_HDR="$(od -An -tx1 -N6 "$T5_EBOOT" 2>/dev/null | tr -d ' \n')"
    [ "$ELF_HDR" = "7f454c460202" ] || { echo "ERROR: '$(basename "$T5_EBOOT")' is not a decrypted big-endian PS3 ELF64." >&2; exit 1; }
    RIFF_HDR="$(dd if="$T5_DATA" bs=2048 skip=87434 count=1 2>/dev/null | dd bs=4 count=1 2>/dev/null || true)"
    [ "$RIFF_HDR" = "RIFF" ] || { echo "ERROR: '$(basename "$T5_DATA")' does not match Tekken 5 DR (NPUB30009) T55DATA1.BIN." >&2; exit 1; }

    STAGES_OUT="$SD_APP_DIR/stages/t5"
    mkdir -p "$STAGES_OUT"
    T5_IN="$(mktemp -d)"
    trap 'rm -rf "$T5_IN"' EXIT
    ln "$T5_EBOOT" "$T5_IN/EBOOT.elf" 2>/dev/null || cp "$T5_EBOOT" "$T5_IN/EBOOT.elf"
    ln "$T5_DATA" "$T5_IN/T55DATA1.BIN" 2>/dev/null || cp "$T5_DATA" "$T5_IN/T55DATA1.BIN"
    echo "[T5 Stages] Extracting 15 classic Tekken 5 stages..."
    ensure_tools_image
    MSYS_NO_PATHCONV=1 docker run --rm \
        "${DOCKER_USER_ARGS[@]}" \
        -v "${REPO_HOST}:/src:ro" \
        -v "$(host_path "$T5_IN"):/t5in:ro" \
        -v "$(host_path "$STAGES_OUT"):/t5out" \
        "$TOOLS_IMAGE" \
        python3 /src/nx/tools/t5stages/extract.py --eboot /t5in/EBOOT.elf --data /t5in/T55DATA1.BIN --all --out /t5out

    MHO_ISO="$ISO"
    [ -n "$MHO_ISO" ] || [ ! -f "$SD_APP_DIR/game.iso" ] || MHO_ISO="$SD_APP_DIR/game.iso"
    if [ -n "$MHO_ISO" ] && [ -n "$EBOOT" ] && [ -f "$MHO_ISO" ] && [ -f "$EBOOT" ]; then
        echo "[T5 Stages] Generating TDR stage patch packs (tdr_*.pak: cracks, walls, weather fixes)..."
        ln "$MHO_ISO" "$T5_IN/game.iso" 2>/dev/null || cp "$MHO_ISO" "$T5_IN/game.iso"
        cp "$EBOOT" "$T5_IN/psp_eboot.bin"
        MSYS_NO_PATHCONV=1 docker run --rm \
            "${DOCKER_USER_ARGS[@]}" \
            -e "TKDR_ISO=/t5in/game.iso" \
            -e "TKDR_PSP_ELF=/t5in/psp_eboot.bin" \
            -e "TKDR_PS3_DIR=/t5in" \
            -v "${REPO_HOST}:/src:ro" \
            -v "$(host_path "$T5_IN"):/t5in:ro" \
            -v "$(host_path "$STAGES_OUT"):/t5out" \
            "$TOOLS_IMAGE" \
            python3 /src/nx/tools/t5stages/mho_pack.py --out /t5out
    fi
    rm -rf "$T5_IN"
    trap - EXIT
    echo "[T5 Stages] Done -> $STAGES_OUT"
fi

# 2. Tekken 5 Music
if [ "$WANT_MUSIC_FROM_DATA" = "1" ] || [ -n "$T5_MUSIC" ]; then
    if [ -z "$ISO" ]; then
        [ -f "$SD_APP_DIR/game.iso" ] && ISO="$SD_APP_DIR/game.iso" || { echo "ERROR: --iso <game.iso> required." >&2; exit 1; }
    fi
    [ -f "$ISO" ] || { echo "ERROR: ISO not found: $(basename "$ISO")" >&2; exit 1; }
    ensure_tools_image

    MUSIC_OUT="$SD_APP_DIR/music/t5"
    mkdir -p "$MUSIC_OUT"
    WORK_M="$(mktemp -d)"
    trap 'rm -rf "$WORK_M"' EXIT
    ln "$ISO" "$WORK_M/game.iso" 2>/dev/null || cp "$ISO" "$WORK_M/game.iso"
    mkdir -p "$WORK_M/at3"

    if [ "$WANT_MUSIC_FROM_DATA" = "1" ]; then
        ln "$T5_DATA" "$WORK_M/T55DATA1.BIN" 2>/dev/null || cp "$T5_DATA" "$WORK_M/T55DATA1.BIN"
        echo "[T5 Music] Extracting .at3 tracks from T55DATA1.BIN..."
        MSYS_NO_PATHCONV=1 docker run --rm "${DOCKER_USER_ARGS[@]}" -v "${REPO_HOST}:/src:ro" -v "$(host_path "$WORK_M"):/w" "$TOOLS_IMAGE" \
            python3 /src/nx/tools/t5music/extract_at3.py --data /w/T55DATA1.BIN --out /w/at3
    else
        [ -d "$T5_MUSIC" ] || { echo "ERROR: directory not found: $(basename "$T5_MUSIC")" >&2; exit 1; }
        cp "$T5_MUSIC"/*.at3 "$WORK_M/at3/"
    fi

    echo "[T5 Music] Converting 20 tracks to .npsf inside Docker..."
    MSYS_NO_PATHCONV=1 docker run --rm \
        "${DOCKER_USER_ARGS[@]}" \
        -v "${REPO_HOST}:/src:ro" \
        -v "$(host_path "$WORK_M"):/w" \
        -v "$(host_path "$MUSIC_OUT"):/out" \
        "$TOOLS_IMAGE" \
        sh -c "tr -d '\r' < /src/builder/t5music_inner.sh | sh"
    rm -rf "$WORK_M"
    trap - EXIT
    echo "[T5 Music] Done -> $MUSIC_OUT"
fi

# 3. HD Texture Pack (.zip, .7z, or directory)
if [ -n "$TEXPACK" ]; then
    PACK_DIR=""
    UNZIP_TMP=""
    if [ -f "$TEXPACK" ]; then
        UNZIP_TMP="$(mktemp -d)"
        trap 'rm -rf "$UNZIP_TMP"' EXIT
        echo "[Textures] Extracting texture pack archive..."
        case "$(printf '%s' "$TEXPACK" | tr '[:upper:]' '[:lower:]')" in
            *.7z)
                ensure_tools_image
                MSYS_NO_PATHCONV=1 docker run --rm "${DOCKER_USER_ARGS[@]}" -v "$(host_path "$TEXPACK"):/in.7z:ro" -v "$(host_path "$UNZIP_TMP"):/u" "$TOOLS_IMAGE" \
                    7z x -y -o/u /in.7z >/dev/null
                ;;
            *.zip)
                MSYS_NO_PATHCONV=1 docker run --rm "${DOCKER_USER_ARGS[@]}" -v "$(host_path "$TEXPACK"):/in.zip:ro" -v "$(host_path "$UNZIP_TMP"):/u" "$DOCKER_IMAGE" \
                    python3 -m zipfile -e /in.zip /u
                ;;
            *)
                echo "ERROR: Texture pack file must be .zip, .7z, or a folder." >&2
                exit 1
                ;;
        esac
        INI_PATH="$(find "$UNZIP_TMP" -name textures.ini -type f | head -n 1 || true)"
        [ -n "$INI_PATH" ] || { echo "ERROR: Invalid texture pack archive: textures.ini not found." >&2; exit 1; }
        PACK_DIR="$(dirname "$INI_PATH")"
    elif [ -d "$TEXPACK" ]; then
        if [ -f "$TEXPACK/textures.ini" ]; then
            PACK_DIR="$TEXPACK"
        elif [ -f "$TEXPACK/ULUS10139/textures.ini" ]; then
            PACK_DIR="$TEXPACK/ULUS10139"
        else
            echo "ERROR: Invalid texture pack folder: textures.ini not found." >&2
            exit 1
        fi
    else
        echo "ERROR: Texture pack not found: $(basename "$TEXPACK")" >&2
        exit 1
    fi

    TEX_OUT="$SD_APP_DIR/textures/ULUS10139"
    mkdir -p "$TEX_OUT"
    echo "[Textures] Converting PPSSPP PNG pack to BC7 .dds ($THREADS threads)..."
    MSYS_NO_PATHCONV=1 docker run --rm \
        "${DOCKER_USER_ARGS[@]}" \
        -v "${REPO_HOST}:/src:ro" \
        -v "$(host_path "$PACK_DIR"):/in:ro" \
        -v "$(host_path "$TEX_OUT"):/out" \
        "$DOCKER_IMAGE" \
        sh -c "set -e; gcc -O2 -pthread -o /tmp/png2dds /src/nx/tools/texpack/png2dds.c /src/third_party/bc7enc/bc7enc.c -lm; /tmp/png2dds /in /out $THREADS 0"
    if [ -n "$UNZIP_TMP" ]; then
        rm -rf "$UNZIP_TMP"
        trap - EXIT
    fi
    echo "[Textures] Done -> $TEX_OUT"
fi

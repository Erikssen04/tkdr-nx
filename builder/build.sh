#!/usr/bin/env bash
set -euo pipefail

DOCKER_IMAGE="devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282"
EXPECTED_ISO_SHA1="8193a65dee49685db49284408c89bdb35324bc32"
EXPECTED_EBOOT_SHA1="b9a0e3292738a833f4f8077e3959c3a0652c42cd"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT_DIR=""
WORK_DIR=""
LINK_ISO=0
CLEAN=0
ISO=""
EBOOT=""
ICON=""
T5_DIR=""
TEXPACK=""

usage() {
    cat <<'EOF'
Usage: builder/build.sh --iso <path> --eboot <path> [--icon <icon.jpg|png>] [--t5-dir <NPUB30009/USRDIR>] [--texpack <pack.zip|.7z|dir>] [--out <dir>] [--work <dir>] [--link-iso] [--clean]
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --iso) ISO="${2:-}"; shift 2 ;;
        --eboot) EBOOT="${2:-}"; shift 2 ;;
        --icon) ICON="${2:-}"; shift 2 ;;
        --t5-dir) T5_DIR="${2:-}"; shift 2 ;;
        --texpack) TEXPACK="${2:-}"; shift 2 ;;
        --out) OUT_DIR="${2:-}"; shift 2 ;;
        --work) WORK_DIR="${2:-}"; shift 2 ;;
        --link-iso) LINK_ISO=1; shift ;;
        --clean) CLEAN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

if [ -z "$ISO" ] || [ -z "$EBOOT" ]; then
    usage >&2
    exit 1
fi

[ -n "$OUT_DIR" ] || OUT_DIR="$REPO_ROOT/build/sd"
[ -n "$WORK_DIR" ] || WORK_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/tkdr-nx-builder"

echo "tkdr-nx local builder (Switch .nro) - Unofficial fan project, requires your own USA copy."
echo ""

if [ ! -f "$ISO" ]; then
    echo "ERROR: ISO file not found: $(basename "$ISO")" >&2
    exit 1
fi
if [ ! -f "$EBOOT" ]; then
    echo "ERROR: EBOOT file not found: $(basename "$EBOOT")" >&2
    exit 1
fi

ISO_NAME="$(basename "$ISO")"
EBOOT_NAME="$(basename "$EBOOT")"

# Check CSO / encrypted EBOOT magic before hashing
ISO_MAGIC="$(dd if="$ISO" bs=4 count=1 2>/dev/null | tr -d '\0' || true)"
if [ "$ISO_MAGIC" = "CISO" ]; then
    echo "ERROR: '$ISO_NAME' is a compressed CSO image. Decompress it to a standard .iso first (e.g. with tools/cso2iso.py)." >&2
    exit 1
fi

EBOOT_MAGIC_HEX="$(od -An -tx1 -N4 "$EBOOT" 2>/dev/null | tr -d ' \n')"
if [ "$EBOOT_MAGIC_HEX" = "7e505350" ]; then
    echo "ERROR: '$EBOOT_NAME' is still encrypted (~PSP). Dump the decrypted EBOOT with PPSSPP: Settings -> Tools -> Developer tools -> Dump decrypted EBOOT.BIN on game boot." >&2
    exit 1
fi
if [ "$EBOOT_MAGIC_HEX" != "7f454c46" ]; then
    echo "ERROR: '$EBOOT_NAME' is not a valid ELF executable. Provide the decrypted ULUS-10139 EBOOT." >&2
    exit 1
fi

sha1_of() {
    if command -v sha1sum >/dev/null 2>&1; then
        sha1sum "$1" | awk '{print tolower($1)}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 1 "$1" | awk '{print tolower($1)}'
    else
        echo "ERROR: neither sha1sum nor shasum found." >&2
        exit 1
    fi
}

echo "[1/4] Verifying ISO & EBOOT ($ISO_NAME, $EBOOT_NAME)..."
ISO_SHA1="$(sha1_of "$ISO")"
if [ "$ISO_SHA1" != "$EXPECTED_ISO_SHA1" ]; then
    echo "ERROR: ISO SHA-1 mismatch ($ISO_SHA1). Expected Tekken: Dark Resurrection ULUS-10139 (USA) v1.00 ($EXPECTED_ISO_SHA1)." >&2
    exit 1
fi

EBOOT_SHA1="$(sha1_of "$EBOOT")"
if [ "$EBOOT_SHA1" != "$EXPECTED_EBOOT_SHA1" ]; then
    echo "ERROR: EBOOT SHA-1 mismatch ($EBOOT_SHA1). Expected decrypted ULUS-10139 v1.00 EBOOT ($EXPECTED_EBOOT_SHA1)." >&2
    exit 1
fi
echo "  SHA-1 OK"

if ! command -v docker >/dev/null 2>&1; then
    echo "Docker is not installed."
    if [ "$(uname -s)" = "Linux" ] && command -v curl >/dev/null 2>&1; then
        printf "Install Docker Engine automatically now? [y/N] "
        read -r ans
        case "$ans" in
            y|Y|yes|YES)
                if ! curl -fsSL https://get.docker.com | sudo sh; then
                    echo "Official Docker script failed; falling back to distro package..."
                    sudo rm -f /etc/apt/sources.list.d/docker.list || true
                    if command -v apt-get >/dev/null 2>&1; then
                        sudo apt-get update && sudo apt-get install -y docker.io
                    elif command -v dnf >/dev/null 2>&1; then
                        sudo dnf install -y docker
                    elif command -v pacman >/dev/null 2>&1; then
                        sudo pacman -S --noconfirm docker
                    else
                        echo "ERROR: Could not install Docker automatically." >&2
                        exit 1
                    fi
                fi
                sudo usermod -aG docker "$USER" || true
                sudo systemctl enable --now docker || true
                echo "Docker installed. If permission denied occurs below, log out/in or run: newgrp docker"
                ;;
            *)
                echo "ERROR: Docker is required. Install Docker and re-run." >&2
                exit 1
                ;;
        esac
    elif [ "$(uname -s)" = "Darwin" ] && command -v brew >/dev/null 2>&1; then
        printf "Install Docker Desktop via Homebrew now? [y/N] "
        read -r ans
        case "$ans" in
            y|Y|yes|YES)
                brew install --cask docker
                open -a Docker || true
                echo "Waiting for Docker Desktop to start..."
                for _ in $(seq 1 30); do docker info >/dev/null 2>&1 && break; sleep 2; done
                ;;
            *)
                echo "ERROR: Docker is required. Install Docker Desktop and re-run." >&2
                exit 1
                ;;
        esac
    else
        echo "ERROR: Docker not found. Install Docker Desktop (https://www.docker.com/products/docker-desktop/) and re-run." >&2
        exit 1
    fi
fi
if ! docker info >/dev/null 2>&1; then
    echo "ERROR: Docker daemon is not running. Start Docker and wait until it is ready." >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
# Check free disk space (~2.5 GB = 2621440 KB)
FREE_KB="$(df -Pk "$OUT_DIR" | awk 'NR==2 {print $4}')"
if [ -n "$FREE_KB" ] && [ "$FREE_KB" -lt 2621440 ]; then
    echo "ERROR: Not enough free disk space in output directory (at least 2.5 GB recommended)." >&2
    exit 1
fi

if [ "$CLEAN" = "1" ] && [ -d "$WORK_DIR" ]; then
    echo "[builder] Cleaning build cache..."
    rm -rf "$WORK_DIR"
fi
mkdir -p "$WORK_DIR"

GIT_HASH="release"
if command -v git >/dev/null 2>&1; then
    if GH="$(git -C "$REPO_ROOT" rev-parse --short HEAD 2>/dev/null)"; then
        GIT_HASH="$GH"
        if [ -n "$(git -C "$REPO_ROOT" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
            GIT_HASH="${GIT_HASH}-dirty"
        fi
    fi
fi

TEMP_EBOOT_DIR="$(mktemp -d)"
cleanup() {
    rm -rf "$TEMP_EBOOT_DIR"
}
trap cleanup EXIT

cp "$EBOOT" "$TEMP_EBOOT_DIR/tkpsp.elf"
if [ -z "$ICON" ] && [ -f "$REPO_ROOT/local/icon.jpg" ]; then
    ICON="$REPO_ROOT/local/icon.jpg"
fi
if [ -n "$ICON" ]; then
    [ -f "$ICON" ] || { echo "ERROR: Icon file not found: $(basename "$ICON")" >&2; exit 1; }
    ICON_MAGIC_HEX="$(od -An -tx1 -N4 "$ICON" 2>/dev/null | tr -d ' \n')"
    case "$ICON_MAGIC_HEX" in
        ffd8ff*|89504e47) cp "$ICON" "$TEMP_EBOOT_DIR/icon.in" ;;
        *) echo "ERROR: '$(basename "$ICON")' is not a valid JPEG or PNG image." >&2; exit 1 ;;
    esac
fi

if ! docker image inspect "$DOCKER_IMAGE" >/dev/null 2>&1; then
    echo "[builder] Downloading devkitA64 Docker image (first run, ~1.5 GB)..."
    docker pull "$DOCKER_IMAGE"
fi

# Convert paths for Docker on Windows Git Bash / MSYS2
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

REPO_HOST="$(host_path "$REPO_ROOT")"
WORK_HOST="$(host_path "$WORK_DIR")"
EBOOT_HOST="$(host_path "$TEMP_EBOOT_DIR")"

START_TS="$(date +%s)"
if ! MSYS_NO_PATHCONV=1 docker run --rm \
    "${DOCKER_USER_ARGS[@]}" \
    -e "TKDR_GIT_HASH=$GIT_HASH" \
    -v "${REPO_HOST}:/src:ro" \
    -v "${WORK_HOST}:/work" \
    -v "${EBOOT_HOST}:/eboot:ro" \
    -w /work \
    "$DOCKER_IMAGE" \
    sh -c "tr -d '\r' < /src/builder/builder_inner.sh | sh"; then
    rm -rf "$WORK_DIR/build"
    echo "ERROR: Docker build failed." >&2
    exit 1
fi

echo "[4/4] Packaging SD card folder..."
SD_APP_DIR="$OUT_DIR/switch/tkdr-nx"
mkdir -p "$SD_APP_DIR/logs"

cp "$WORK_DIR/build/tkdr-nx.nro" "$SD_APP_DIR/tkdr-nx.nro"
cp "$WORK_DIR/gen/image.bin" "$SD_APP_DIR/image.bin"
cp "$REPO_ROOT/nx/release/config.txt" "$SD_APP_DIR/config.txt"

rm -f "$SD_APP_DIR/game.iso"
if [ "$LINK_ISO" = "1" ] && ln "$ISO" "$SD_APP_DIR/game.iso" 2>/dev/null; then
    echo "  game.iso: hardlinked (~1.63 GB)"
else
    echo "  game.iso: copying ~1.63 GB (this may take a moment)..."
    cp "$ISO" "$SD_APP_DIR/game.iso"
fi

if [ -n "$T5_DIR" ] || [ -n "$TEXPACK" ]; then
    ADD_ARGS=(--out "$OUT_DIR")
    [ -n "$T5_DIR" ] && ADD_ARGS+=(--t5-dir "$T5_DIR" --iso "$ISO" --eboot "$EBOOT")
    [ -n "$TEXPACK" ] && ADD_ARGS+=(--texpack "$TEXPACK")
    "$SCRIPT_DIR/add_t5.sh" "${ADD_ARGS[@]}"
fi

END_TS="$(date +%s)"
ELAPSED=$((END_TS - START_TS))
echo ""
echo "Done in ${ELAPSED}s!"
echo "SD card folder ready at: $SD_APP_DIR"
echo "Copy the 'switch' folder to the root of your Switch SD card (sdmc:/switch/tkdr-nx/)."

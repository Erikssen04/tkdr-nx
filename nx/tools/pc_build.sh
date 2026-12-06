#!/bin/bash
# F0.1: build nativa de PC en Docker. Uso (desde la raiz del repo, en Git Bash): nx/tools/pc_build.sh
# Necesita local/ULUS10139_tkpsp.BIN. La copia de trabajo vive en el volumen Docker "tkdr-work".
set -e
cd "$(dirname "$0")/../.."
export MSYS_NO_PATHCONV=1
docker image inspect tkdr-pc >/dev/null 2>&1 || docker build -t tkdr-pc -f nx/docker/Dockerfile.pc nx/docker
docker run --rm -v "$(cygpath -w "$PWD"):/src:ro" -v "$(cygpath -w "$PWD/local"):/game-in:ro" \
  -v tkdr-work:/work tkdr-pc sh -c "tr -d '\r' < /src/nx/docker/pc_build_inner.sh | sh"

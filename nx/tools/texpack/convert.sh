#!/bin/bash
# A4b: convierte el pack HD (PNG) a BC7 (.dds) una vez, en el contenedor tkdr-pc.
# Uso (desde la raiz del repo, en Git Bash): nx/tools/texpack/convert.sh [entrada] [salida] [hilos] [uber]
#   por defecto: local/textures/ULUS10139 -> local/textures_bc7/ULUS10139, 8 hilos, uber 0
# La salida se copia a la SD como sdmc:/switch/tkdr-nx/textures/ULUS10139/ (en lugar del pack PNG).
set -e
cd "$(dirname "$0")/../../.."
IN=${1:-local/textures/ULUS10139}
OUT=${2:-local/textures_bc7/ULUS10139}
mkdir -p "$OUT"
export MSYS_NO_PATHCONV=1
docker image inspect tkdr-pc >/dev/null 2>&1 || docker build -t tkdr-pc -f nx/docker/Dockerfile.pc nx/docker
docker run --rm -v "$(cygpath -w "$PWD"):/src:ro" -v "$(cygpath -w "$PWD/$IN"):/in:ro" \
  -v "$(cygpath -w "$PWD/$OUT"):/out" tkdr-pc sh -c \
  "gcc -O2 -pthread -o /tmp/png2dds /src/nx/tools/texpack/png2dds.c /src/third_party/bc7enc/bc7enc.c -lm && \
   /tmp/png2dds /in /out ${3:-8} ${4:-0}"

#!/bin/bash
# Ejecuta la build de PC (volumen tkdr-work) en el contenedor, headless.
#   nx/tools/pc_run.sh <nombre_ejecucion> [VAR=valor ...]
# Salidas en local/f0/<nombre>/ (log.txt y shots/). Ejemplo:
#   nx/tools/pc_run.sh boot RUN_SECONDS=40 'INPUT=10:START'
#   nx/tools/pc_run.sh fight RUN_SECONDS=82 INPUTFILE=nx/tools/inputs/10_quickbattle_combate.txt
set -e
cd "$(dirname "$0")/../.."
export MSYS_NO_PATHCONV=1
name=$1; shift
out=local/f0/$name; rm -rf "$out"; mkdir -p "$out/shots"
envs=(-e HEADLESS=1 -e FPS=1 -e SHOTS=/out/shots)
for kv in "$@"; do
  case "$kv" in
    INPUTFILE=*) kv="INPUT=$(tr -d '\r\n' < "${kv#INPUTFILE=}")" ;;
    INPUT2FILE=*) kv="INPUT2=$(tr -d '\r\n' < "${kv#INPUT2FILE=}")" ;;  # F3.7: player 2's script
  esac
  envs+=(-e "$kv")
done
docker run --rm "${envs[@]}" -v "$(cygpath -w "$PWD/local"):/game-in:ro" -v "$(cygpath -w "$PWD/$out"):/out" \
  -v tkdr-work:/work -w /work tkdr-pc sh -c \
  "cd /work && build/native/tkdr build/gen/image.bin '/game-in/Tekken - Dark Resurrection.iso'" > "$out/log.txt" 2>&1 || true
echo "log: $out/log.txt  shots: $(ls "$out/shots" | wc -l)"

#!/bin/bash
# F0.2: ejecuta la build de PC con la ruta GPU (glr) en una ventana virtual (Xvfb + llvmpipe) y mide la CPU por hilo.
#   nx/tools/pc_run_gl.sh <nombre> <segundos_totales> <inicio_medida> <duracion_medida> [VAR=valor ...]
# Salidas en local/f0/<nombre>/: log.txt (FPS=1 + contadores glr/ge), cpu.txt (cpu_probe) y gl_shots/.
set -e
cd "$(dirname "$0")/../.."
export MSYS_NO_PATHCONV=1
name=$1 total=$2 mstart=$3 mdur=$4; shift 4
out=local/f0/$name; rm -rf "$out"; mkdir -p "$out/gl_shots"
envs=(-e FPS=1 -e HIDDEN_WINDOW=1 -e GL_SHOTS=/out/gl_shots)
for kv in "$@"; do
  case "$kv" in
    INPUTFILE=*) kv="INPUT=$(tr -d '\r\n' < "${kv#INPUTFILE=}")" ;;
    INPUT2FILE=*) kv="INPUT2=$(tr -d '\r\n' < "${kv#INPUT2FILE=}")" ;;
  esac
  envs+=(-e "$kv")
done
docker run --rm "${envs[@]}" -v "$(cygpath -w "$PWD/local"):/game-in:ro" -v "$(cygpath -w "$PWD/$out"):/out" \
  -v "$(cygpath -w "$PWD/nx/docker"):/nxd:ro" -v tkdr-work:/work -w /work tkdr-pc sh -c "
    Xvfb :99 -screen 0 1280x720x24 >/dev/null 2>&1 & sleep 1; export DISPLAY=:99
    timeout $total build/native/tkdr build/gen/image.bin '/game-in/Tekken - Dark Resurrection.iso' > /out/log.txt 2>&1 &
    TP=\$!; sleep 1; PID=\$(pidof tkdr)
    python3 /nxd/cpu_probe.py \$PID $mstart $mdur > /out/cpu.txt 2>&1
    wait \$TP" || true
echo "log: $out/log.txt  cpu: $out/cpu.txt  shots: $(ls "$out/gl_shots" | wc -l)"

#!/bin/sh
# Se ejecuta DENTRO del contenedor tkdr-pc (lo lanza nx/tools/pc_build.sh).
#   /src     = el repo (solo lectura)       /game-in = carpeta con el EBOOT descifrado
#   /work    = volumen persistente con la copia de trabajo, el C generado y build/native
set -e
EBOOT_SHA1=b9a0e3292738a833f4f8077e3959c3a0652c42cd
mkdir -p /work && cd /work
rsync -a --checksum --delete --exclude=/build --exclude=/ms0 --exclude=/game --exclude=/local --exclude=/.git \
      --exclude=/third_party/ffmpeg /src/ /work/
find tools nx -name '*.sh' -exec sed -i 's/\r$//' {} +
mkdir -p game
cp /game-in/ULUS10139_tkpsp.BIN game/tkpsp.elf
echo "$EBOOT_SHA1  game/tkpsp.elf" | sha1sum -c -
# regenerar el C solo si cambian el EBOOT o el recompilador (si no, ninja recompila todo)
STAMP=$(cat game/tkpsp.elf recomp/*.py recomp/*.json | sha1sum | cut -d' ' -f1)
if [ "$(cat build/gen/.stamp 2>/dev/null)" != "$STAMP" ]; then
  python3 -m recomp.emit game/tkpsp.elf build/gen | tail -3
  echo "$STAMP" > build/gen/.stamp
else
  echo "C generado al dia (stamp $STAMP)"
fi
# FFmpeg solo nativo (la linea del objetivo web necesita emcc)
sed '/^EXTRA="--cc=emcc/,/emconfigure$/d' tools/build_ffmpeg.sh > tools/build_ffmpeg_native.sh
sed -i 's/^EXTRA="" build native env/EXTRA="--disable-libdrm --disable-vaapi --disable-vdpau" build native env/' tools/build_ffmpeg_native.sh
grep -q disable-libdrm tools/build_ffmpeg_native.sh
sh tools/build_ffmpeg_native.sh
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS_RELEASE="-O2" >/dev/null
ninja -C build/native
ls -la build/native/tkdr build/gen/image.bin

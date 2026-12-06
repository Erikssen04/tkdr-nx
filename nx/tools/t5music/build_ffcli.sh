#!/bin/bash
# B12b: the small FFmpeg that convert.sh needs (ATRAC3plus .at3 -> PCM), built in the PC volume at /work/build/ffcli
# (pc_build.sh's rsync deletes anything else outside /work/build). Run from the repo root in Git Bash, once:
#   nx/tools/t5music/build_ffcli.sh
set -e
cd "$(dirname "$0")/../../.."
export MSYS_NO_PATHCONV=1
docker run --rm -v tkdr-work:/work tkdr-pc sh -c '
  set -e
  [ -x /work/build/ffcli/ffmpeg ] && { echo "ya esta: /work/build/ffcli/ffmpeg"; exit 0; }
  src=$(ls -d /work/third_party/ffmpeg/ffmpeg-* | head -1)
  rm -rf /tmp/ffb && mkdir -p /tmp/ffb && cd /tmp/ffb
  "$src/configure" --disable-everything --disable-doc --disable-network --disable-autodetect --disable-ffplay \
    --disable-ffprobe --enable-ffmpeg --enable-decoder=atrac3p --enable-demuxer=wav --enable-muxer=pcm_s16le \
    --enable-encoder=pcm_s16le --enable-protocol=file --enable-protocol=pipe --enable-filter=aresample \
    --enable-filter=aformat --enable-filter=anull --enable-swresample >/dev/null
  make -j"$(nproc)" ffmpeg >/dev/null
  mkdir -p /work/build/ffcli && cp ffmpeg /work/build/ffcli/
  /work/build/ffcli/ffmpeg -hide_banner -version | head -1'

#!/bin/bash
# B12: Tekken 5 stage music (ATRAC3plus .at3 from T5DR) -> NPSF files for STAGE BGM = ORIGINAL.
# Matches files by prefix t5_NN_*.at3 (works with both raw offset-named files like t5_02_0AB48800.at3
# and renamed files like t5_02_dragons nest.at3).
# Output: local/music/t5/<disc offset of the TDR track>.npsf; copy the folder
# local/music to the SD card next to the .nro (sdmc:/switch/tkdr-nx/music/t5/...). Run from the repo root in Git Bash:
#   nx/tools/t5music/convert.sh
# Needs the PC build volume (tkdr-work) with the small ffmpeg: nx/tools/t5music/build_ffcli.sh (once).
set -e
cd "$(dirname "$0")/../../.."
export MSYS_NO_PATHCONV=1
mkdir -p local/music/t5
# disc offset of the TDR track | T5 prefix | stage (TDR / T5)
TABLE='
5366E000|t5_02_|17 Western Gate / Dragons Nest
5C7E9800|t5_02_|Western Gate (2nd copy)
53F9E800|t5_03_|18 Autumn Temple / Burning Temple
54A03000|t5_04_|19 Meteor Shower / Waterfall
553AC800|t5_05_|20 Ghetto Pit / Urban Jungle
55A81000|t5_06_|21 City Lights / City at Sunset
561BA800|t5_07_|22 Great Plains / Moonlit Wilderness
564FA000|t5_08_|23 Galleon / Pirates Cove
5D11B000|t5_08_|Galleon (2nd copy)
56D9C800|t5_09_|24 All Hallows Eve / Secret Garden
57673000|t5_10_|25 Winter Palace / Cathedral
57CCC800|t5_11_|26 Festival / Acid Rain
5D9BD800|t5_11_|Festival (2nd copy)
5833A000|t5_12_|27 Aurora Australis / Polar Paradise
5E026000|t5_12_|Aurora Australis (2nd copy)
58929800|t5_13_|28 Heavens Gate / Hells Gate
58FA1000|t5_14_|29 Space Colony / Final Frontier
594F5800|t5_15_|30 Pool Party / Poolside
5B560000|t5_17_|35 Inferno / Final Stage
5ED52000|t5_17_|Inferno (2nd copy)
'
AT3_SUB="${AT3_SUB:-t5_music}"
[ -d "local/t5_music_renamed" ] && [ ! -d "local/t5_music" ] && AT3_SUB="t5_music_renamed"
docker run --rm -v "$(cygpath -w "$PWD/local"):/game-in" -v "$(cygpath -w "$PWD/nx/tools/t5music"):/t:ro" \
  -v tkdr-work:/work tkdr-pc sh -c "
    set -e
    gcc -O2 -o /tmp/npsf_enc /t/npsf_enc.c -lm
    echo \"$TABLE\" | grep -E \"^(${ONLY:-.})\" | while IFS='|' read off prefix name; do
      [ -n \"\$off\" ] || continue
      at3=\$(ls /game-in/$AT3_SUB/\${prefix}*.at3 2>/dev/null | head -n 1)
      [ -n \"\$at3\" ] || { echo \"ERROR: missing \${prefix}*.at3 in /game-in/$AT3_SUB\" >&2; exit 1; }
      set -- \$(python3 /t/at3info.py \"\$at3\")
      # 48 kHz -> 44.1 kHz: priming, length and loop scaled
      skip=\$(( \$1 * 441 / 480 )); len=\$(( \$2 * 441 / 480 )); loop=\$3
      [ \$loop -ge 0 ] && loop=\$(( loop * 441 / 480 ))
      /work/build/ffcli/ffmpeg -nostdin -hide_banner -v error -y -i \"\$at3\" -af aresample=44100 \
        -f s16le -ac 2 /tmp/t.pcm 2>/dev/null
      /tmp/npsf_enc '/game-in/Tekken - Dark Resurrection.iso' \$off /tmp/t.pcm \$skip \$len \$loop \
        /game-in/music/t5/\$off.npsf
      echo \"  (\$name)\"
    done"
ls -la local/music/t5 | tail -n +2

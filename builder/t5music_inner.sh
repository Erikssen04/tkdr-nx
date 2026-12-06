#!/bin/sh
set -e

gcc -O2 -o /tmp/npsf_enc /src/nx/tools/t5music/npsf_enc.c -lm

TABLE="
5366E000|t5_02|17 Western Gate / Dragons Nest
5C7E9800|t5_02|Western Gate (2nd copy)
53F9E800|t5_03|18 Autumn Temple / Burning Temple
54A03000|t5_04|19 Meteor Shower / Waterfall
553AC800|t5_05|20 Ghetto Pit / Urban Jungle
55A81000|t5_06|21 City Lights / City at Sunset
561BA800|t5_07|22 Great Plains / Moonlit Wilderness
564FA000|t5_08|23 Galleon / Pirates Cove
5D11B000|t5_08|Galleon (2nd copy)
56D9C800|t5_09|24 All Hallows Eve / Secret Garden
57673000|t5_10|25 Winter Palace / Cathedral
57CCC800|t5_11|26 Festival / Acid Rain
5D9BD800|t5_11|Festival (2nd copy)
5833A000|t5_12|27 Aurora Australis / Polar Paradise
5E026000|t5_12|Aurora Australis (2nd copy)
58929800|t5_13|28 Heavens Gate / Hells Gate
58FA1000|t5_14|29 Space Colony / Final Frontier
594F5800|t5_15|30 Pool Party / Poolside
5B560000|t5_17|35 Inferno / Final Stage
5ED52000|t5_17|Inferno (2nd copy)
"

printf '%s\n' "$TABLE" | while IFS="|" read -r off pfx desc; do
    [ -n "$off" ] || continue
    at3=$(ls -1 /w/at3/${pfx}_*.at3 2>/dev/null | head -n 1 || true)
    if [ -z "$at3" ] || [ ! -f "$at3" ]; then
        echo "ERROR: missing ${pfx}_*.at3" >&2
        exit 1
    fi
    set -- $(python3 /src/nx/tools/t5music/at3info.py "$at3")
    skip=$(( $1 * 441 / 480 ))
    len=$(( $2 * 441 / 480 ))
    loop=$3
    [ "$loop" -ge 0 ] && loop=$(( loop * 441 / 480 ))
    ffmpeg -nostdin -hide_banner -v error -y -i "$at3" -af aresample=44100 -f s16le -ac 2 /tmp/t.pcm 2>/dev/null
    /tmp/npsf_enc /w/game.iso "$off" /tmp/t.pcm "$skip" "$len" "$loop" "/out/${off}.npsf"
    echo "  ($desc)"
done

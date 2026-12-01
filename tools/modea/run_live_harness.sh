#!/bin/sh
# THE LIVE SOUND ON A PANEL (0.76.0-rc4 release gate): the REAL MODE L
# receiver and pump and the REAL ENGINE v4, extracted verbatim from
# main/mp3_player.c, against tools/modea/live_harness.c's DAC model, a
# sender off TSF, a network and a decoder that marks every sample - each
# panel must play each sample at its due (the ground truth read off the
# DAC model), through crystal error, marker noise, loss, a re-anchor and
# the cast's end. Exit status: 0 = all scenarios pass.
# usage (from the repo root): sh tools/modea/run_live_harness.sh [-v]
command -v python3 >/dev/null 2>&1 || { echo "need python3"; exit 2; }
command -v cc >/dev/null 2>&1 || { echo "need a C compiler (cc)"; exit 2; }
[ -f main/mp3_player.c ] && [ -f main/whm_live_audio.h ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
# (rc6) --src FILE: the same scenarios on another release's player (the
# gate runs rc5's: the new scenarios must fail there)
SRC=main/mp3_player.c
if [ "$1" = "--src" ]; then SRC=$2; shift 2; fi
python3 -I tools/modea/extract_live.py "$SRC" > "$OUT/live_extract.inc" || { echo "extract failed"; exit 2; }
grep -q "WHM_LV_E_MUTED = -6," main/whm_media.h || { echo "whm_media.h's WHM_LV_E_MUTED is not -6: update live_harness.c"; exit 2; }
grep -q "^#define WHM_LIVE_AHEAD_MS   1500 " main/whm_media.h || { echo "whm_media.h's WHM_LIVE_AHEAD_MS is not 1500: update live_harness.c"; exit 2; }
cc -O2 -std=gnu11 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
   -I"$OUT" -Imain -o "$OUT/harness" tools/modea/live_harness.c -lm || { echo "harness compile failed"; exit 2; }
"$OUT/harness" "$@"

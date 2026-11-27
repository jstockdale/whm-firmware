#!/bin/sh
# LAW 1 on REAL MP3s (0.73.3 release gate): the SHIPPED playback path
# (track_open / refill / pump) and engine, extracted verbatim from
# main/mp3_player.c, decode synthetic MP3s made here with ffmpeg; after
# every pump() the engine's content counter must equal the frames actually
# consumed from the file. Six scenarios per file: on time, late join 3 s and
# 45 s, resume 1:30 (conductor and follower, two skip costs), and a 200 ms
# physical step drop. Adapted from the 2026-11-27 adversarial review's h3.
# usage (repo root): sh tools/modea/run_law1_harness.sh [-v]
# exit 0 = no violation
command -v python3 >/dev/null 2>&1 || { echo "need python3"; exit 2; }
command -v cc >/dev/null 2>&1 || { echo "need a C compiler (cc)"; exit 2; }
command -v ffmpeg >/dev/null 2>&1 || {
    echo "need ffmpeg with libmp3lame (macOS: brew install ffmpeg;"
    echo "Debian/Ubuntu: sudo apt install ffmpeg)"; exit 2; }
ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libmp3lame || {
    echo "this ffmpeg lacks libmp3lame - install a full build"; exit 2; }
[ -f main/mp3_player.c ] && [ -f main/minimp3.h ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
python3 -I tools/modea/extract_engine.py main/mp3_player.c > "$OUT/engine_extract.inc" || { echo "extract (engine) failed"; exit 2; }
python3 -I tools/modea/extract_playback.py main/mp3_player.c > "$OUT/play_extract.inc" || { echo "extract (playback) failed"; exit 2; }
cc -O1 -std=gnu11 -w -I"$OUT" -Imain -o "$OUT/law1" tools/modea/law1_harness.c -lm || { echo "harness compile failed"; exit 2; }
mkdir -p "$OUT/media"
# 150 s of pink noise + a 330 Hz tone: synthetic, no rights attached. LAME
# exercises the bit reservoir (CBR and VBR, Info tag or not, MPEG-1 and
# MPEG-2); shine (no reservoir) is a control and optional.
SRC="-f lavfi -i anoisesrc=d=150:c=pink:r=44100:a=0.25:seed=20261127 -f lavfi -i sine=f=330:d=150:sample_rate=44100 -filter_complex [0][1]amix=inputs=2,aformat=channel_layouts=stereo"
F=""
mk() { n=$1; shift; ffmpeg -hide_banner -loglevel error -y $SRC "$@" -id3v2_version 0 "$OUT/media/$n" && F="$F $n"; }
mk lame_cbr128_info.mp3   -c:a libmp3lame -b:a 128k || { echo "ffmpeg encode failed"; exit 2; }
mk lame_cbr128_noinfo.mp3 -c:a libmp3lame -b:a 128k -write_xing 0
mk lame_vbr4_info.mp3     -c:a libmp3lame -q:a 4
mk lame_vbr4_noinfo.mp3   -c:a libmp3lame -q:a 4 -write_xing 0
mk lame_22k_cbr64.mp3     -ar 22050 -c:a libmp3lame -b:a 64k
if ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libshine; then
    mk shine_cbr128.mp3 -c:a libshine -b:a 128k
fi
"$OUT/law1" "$OUT/media" $F "$@"

#!/bin/sh
# THE LIVE SOUND'S DECODER (0.76.0-rc4 release gate): components/opus built
# here as the panel builds it (fixed point, the pseudo-stack, hardening;
# components/opus/CMakeLists.txt's definitions), with main/whm_la_pkt.c.
#  1. the packet framing check against libopus's own parser (1,000,000
#     random packets, every verdict and length the same)
#  2. real streams - ffmpeg's libopus encoding synthetic sound (no rights
#     attached) the ways a sender may: CELT 128 and 160 kbit/s (WebCodecs'
#     choice at those rates), 64 kbit/s, and voice (SILK, hybrid) - every
#     packet through the door and the decoder, the PCM against ffmpeg's own
#     decode (SNR >= 60 dB), the pseudo-stack's high water (< 32 KB of the
#     120 KB the panel allocates), concealment with packets lost
#  3. a fuzz of what the door passes, under AddressSanitizer
# usage (repo root): sh tools/audio/run_opus_test.sh     exit 0 = pass
for d in cc python3 ffmpeg; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d (ffmpeg with libopus: macOS brew install ffmpeg; Debian/Ubuntu apt install ffmpeg)"; exit 2; }
done
ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libopus || { echo "this ffmpeg lacks libopus - install a full build"; exit 2; }
[ -f components/opus/CMakeLists.txt ] && [ -f main/whm_la_pkt.c ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
O=components/opus
SRCS=$(python3 -I - "$O/CMakeLists.txt" << 'PY'
import re, sys
t = open(sys.argv[1]).read()
srcs = t[t.index("SRCS"):t.index("INCLUDE_DIRS")]
print(" ".join(re.findall(r'"([^"]+\.c)"', srcs)))
PY
) || exit 2
DEFS="-DOPUS_BUILD -DFIXED_POINT -DDISABLE_FLOAT_API -DNONTHREADSAFE_PSEUDOSTACK -DENABLE_HARDENING -DCUSTOM_SUPPORT -DPACKAGE_VERSION=\"1.5.2\" -DWHM_OPUS_SCRATCH_HOOK"
INC="-I$O/include -I$O/whm -I$O/celt -I$O/silk -I$O/src -Imain"
build() {   # $1 = binary, $2 = extra flags
    for f in $SRCS; do
        cc -O2 -w $2 $DEFS $INC -c "$O/$f" -o "$OUT/$(echo "$f" | tr / _).o" || { echo "build: $f"; return 1; }
    done
    cc -O2 -Wall $2 $DEFS $INC -c main/whm_la_pkt.c -o "$OUT/pkt.o" &&
    cc -O2 -Wall $2 $DEFS $INC -c tools/audio/opus_test.c -o "$OUT/test.o" &&
    cc $2 -o "$OUT/$1" "$OUT/test.o" "$OUT/pkt.o" $(for f in $SRCS; do printf '%s ' "$OUT/$(echo "$f" | tr / _).o"; done) -lm
}
build opus_test "" || exit 2
R=0
echo "--- 1. the framing check"
"$OUT/opus_test" frame 1000000 || R=1
echo "--- 2. real streams"
SRC="-f lavfi -i anoisesrc=d=12:c=pink:r=48000:a=0.2:seed=20261130 -f lavfi -i sine=f=440:d=12:sample_rate=48000 -f lavfi -i sine=f=2500:d=12:sample_rate=48000 -filter_complex [0][1][2]amix=inputs=3,aformat=channel_layouts=stereo"
enc() { n=$1; shift
    ffmpeg -hide_banner -loglevel error -y $SRC -c:a libopus -frame_duration 20 "$@" "$OUT/$n.ogg" &&
    ffmpeg -hide_banner -loglevel error -y -c:a libopus -i "$OUT/$n.ogg" -f s16le -ac 2 -ar 48000 "$OUT/$n.s16" &&
    "$OUT/opus_test" decode "$OUT/$n.ogg" "$OUT/$n.s16" "$n" || R=1; }
enc celt128 -b:a 128k -application audio
enc celt160 -b:a 160k -application audio
enc celt64 -b:a 64k -application audio
enc voip32 -b:a 32k -application voip
enc lowdelay -b:a 128k -application lowdelay
echo "--- 2b. (0.76.0-rc8) one channel, as MODE L decodes: a stereo stream whose channels differ"
ST="-f lavfi -i sine=f=440:d=12:sample_rate=48000 -f lavfi -i sine=f=2500:d=12:sample_rate=48000 -f lavfi -i anoisesrc=d=12:c=pink:r=48000:a=0.1:seed=7 -filter_complex [1][2]amix=inputs=2[r];[0][r]join=inputs=2:channel_layout=stereo"
for kb in 128 160; do
    ffmpeg -hide_banner -loglevel error -y $ST -c:a libopus -frame_duration 20 -b:a ${kb}k -application audio "$OUT/st$kb.ogg" &&
    "$OUT/opus_test" mono "$OUT/st$kb.ogg" "stereo $kb kbps" || R=1
done
echo "--- 3. fuzz, under AddressSanitizer"
if build opus_asan "-fsanitize=address,undefined -fno-omit-frame-pointer -g"; then
    ASAN_OPTIONS=detect_leaks=0 "$OUT/opus_asan" fuzz 200000 || R=1
else
    echo "  (no AddressSanitizer here - skipped)"; R=1
fi
[ $R = 0 ] && echo "OPUS: ALL PASS" || echo "OPUS: FAILED"
exit $R

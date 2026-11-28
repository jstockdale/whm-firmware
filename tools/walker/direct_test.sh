#!/bin/sh
# THE DIRECT WRITE (0.74.2-rc5): the walker drawing straight into the
# driver's bit planes (wk_px -> whm_direct_px, main/display_hal.h) puts the
# same glass up as the walker drawing pixel by pixel through the driver.
#   usage (repo root): sh tools/walker/direct_test.sh [scratch dir]
# Builds the two-panel walker harness once and runs each scenario twice:
# pixel by pixel, and with HX_DIRECT=1 - the harness then hands the walker
# bit planes in the driver's layout (8 planes, an identity gamma table: they
# hold the exact colour), every other write goes into them in order, and
# the glass is read back out of them after each frame. Both panels' glass
# is hashed every frame (HX_FBHASH); the two runs' hashes must be the same
# lines, and both runs pixel-perfect between the panels. Scenarios: day,
# dusk, dawn, the synth sky, midnight's show, the fireworks test, New
# Year's, and the Matrix palette (its per-pixel seam ends in the same write).
# Exit 0 = identical; 1 = a frame differs; 2 = build.
SP=${1:-$(mktemp -d)}
mkdir -p "$SP" || exit 2
HX_ONLY=NONE HX_KEEP="$SP/walker_dx" sh tools/walker/run_walker_harness.sh main 1 \
    > "$SP/dx_build.txt" 2>&1 && [ -x "$SP/walker_dx" ] ||
    { echo "harness build failed (see $SP/dx_build.txt)"; exit 2; }
R=0
one() {   # $1 scenario, $2 label, then env assignments for both runs
    s=$1; lab=$2; shift 2
    rm -f "$SP/dx_a.txt" "$SP/dx_b.txt"
    env "$@" HX_ONLY="$s" HX_FBHASH="$SP/dx_a.txt" TZ=UTC "$SP/walker_dx" 120 \
        > "$SP/dx_run_a.txt" 2>&1
    ra=$?
    env "$@" HX_ONLY="$s" HX_DIRECT=1 HX_FBHASH="$SP/dx_b.txt" TZ=UTC \
        "$SP/walker_dx" 120 > "$SP/dx_run_b.txt" 2>&1
    rb=$?
    n=$(wc -l < "$SP/dx_a.txt" 2>/dev/null || echo 0)
    if [ "$ra" = 0 ] && [ "$rb" = 0 ] && [ "$n" -gt 0 ] &&
       cmp -s "$SP/dx_a.txt" "$SP/dx_b.txt"; then
        echo "DIRECT $lab: $n frames of both panels, the same glass"
    else
        echo "DIRECT $lab: DIFFERENT (exit $ra/$rb, $n frames; see $SP)"
        R=1
    fi
}
for s in FIELD-LAN DUSK-2000 DAWN-0600 SYNTH-0330 MIDNIGHT FWTEST NYE; do
    one "$s" "$s"
done
one FIELD-LAN "FIELD-LAN + Matrix palette" HX_MX=20
echo "THE DIRECT WRITE: $([ $R = 0 ] && echo 'THE SAME GLASS' || echo 'DIFFERENT GLASS')"
exit $R

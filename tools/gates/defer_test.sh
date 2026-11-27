#!/bin/sh
# THE CONSOLE, LATER (0.74.2, FS-5) - release gate for main/whm_defer.c.
# The real file on the host, its drain task a real thread (under
# ThreadSanitizer when the compiler has it): a console that keeps up gets
# every line, whole and in order - with another task printing straight to
# the console at the same time, no line lands inside another; one that
# stalls loses whole lines only, and the note counts them.
#   usage (repo root): sh tools/gates/defer_test.sh
SRC=${1:-main}
for d in cc python3; do command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }; done
[ -f "$SRC/whm_defer.c" ] || { echo "DEFER: no $SRC/whm_defer.c (the console prints in the frame)"; exit 1; }
T=$(mktemp -d) || exit 2
trap 'rm -rf "$T"' EXIT
D=tools/gates/defer
SAN=-fsanitize=thread
echo 'int main(void){return 0;}' > "$T/x.c"
cc $SAN -o "$T/x" "$T/x.c" 2> /dev/null && "$T/x" 2> /dev/null || SAN=""
cc -O1 -g $SAN -I $D/inc -I "$SRC" -o "$T/t" $D/defer_test.c $D/rtos.c "$SRC/whm_defer.c" -lpthread ||
    { echo "DEFER: build failed"; exit 2; }
R=0
"$T/t" fast > "$T/fast.out" 2> "$T/fast.err" || R=1
python3 -I $D/defer_check.py "$T/fast.out" "$T/fast.err" fast || R=1
"$T/t" mix > "$T/mix.out" 2> "$T/mix.err" || R=1
python3 -I $D/defer_check.py "$T/mix.out" "$T/mix.err" mix || R=1
{ "$T/t" slow 2> "$T/slow.err" || echo "exit $?" >> "$T/slow.err"; } | { sleep 2; cat; } > "$T/slow.out"
python3 -I $D/defer_check.py "$T/slow.out" "$T/slow.err" slow || R=1
if grep -q "ThreadSanitizer" "$T/fast.err" "$T/mix.err" "$T/slow.err"; then
    echo "DEFER: ThreadSanitizer reported a race"; R=1
fi
[ -n "$SAN" ] || echo "DEFER: (no ThreadSanitizer here - ran without it)"
exit $R

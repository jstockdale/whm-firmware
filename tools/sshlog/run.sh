#!/bin/sh
# SSH LOG TEE (0.74.2-rc7): see sshlog_test.c. From the repo root:
#     sh tools/sshlog/run.sh [srcdir]     (srcdir: components/whssh)
# Exit 0 = pass; 1 = a case failed (or this tree has no whssh_log_nowait); 2 = deps.
SRC=${1:-components/whssh}
H=tools/sshlog
command -v cc > /dev/null 2>&1 || { echo "need cc"; exit 2; }
[ -f "$SRC/whssh_log.c" ] && [ -f "$H/sshlog_test.c" ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
if ! cc -std=gnu11 -O1 -g -Wall -I "$H/stubinc" -I "$SRC/include" \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -o "$OUT/t" "$H/sshlog_test.c" "$SRC/whssh_log.c" > "$OUT/b.txt" 2>&1; then
    grep -q "whssh_log_nowait" "$OUT/b.txt" && { echo "  FAIL  this tree has no whssh_log_nowait - the display task waits like any other"; echo "SSH LOG TEE: FAILURES"; exit 1; }
    cat "$OUT/b.txt"; echo "build failed"; exit 2
fi
"$OUT/t"

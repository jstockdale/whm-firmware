#!/bin/sh
# THE SSH KEYS (0.74.2-rc8): see sshkeys_test.c. From the repo root:
#     sh tools/sshkeys/run.sh [srcdir]      (srcdir: components/whssh)
# Builds the panel's real wh_ssh.c (its wolfSSH branch) for the host twice -
# ASan + UBSan for the races, ThreadSanitizer for the lock - and runs both.
# An older tree has no WHSSH_SD_ROOT seam; its one '#define WHSSH_SD_ROOT'
# line is wrapped in #ifndef in a copy (nothing else is changed) so the test
# can point it at a temp dir.
# SSHKEYS_UBSAN=recover: UBSan reports and goes on instead of stopping - to
# see every case on a tree older than rc8, whose base64 decoder shifts a
# signed int past its range (rc8 fixed it; the default stops at the report).
# Exit 0 = every case passes; 1 = a case failed; 2 = a dependency or build.
SRC=${1:-components/whssh}
H=tools/sshkeys
for d in cc python3; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }
done
[ -f "$SRC/wh_ssh.c" ] && [ -f "$H/sshkeys_test.c" ] || { echo "run from the repo root"; exit 2; }
echo "source: $SRC"
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
mkdir -p "$OUT/src" "$OUT/sd"
cp "$SRC/wh_ssh.c" "$SRC/wh_lineedit.c" "$SRC/wh_conlog.c" "$OUT/src/" || exit 2
python3 -I - "$OUT/src/wh_ssh.c" << 'PY' || exit 2
import sys
p = sys.argv[1]
s = open(p).read()
if "#ifndef WHSSH_SD_ROOT" not in s:
    old = '#define WHSSH_SD_ROOT "/sdcard/"\n'
    if s.count(old) != 1:
        sys.exit("no WHSSH_SD_ROOT define to wrap")
    s = s.replace(old, '#ifndef WHSSH_SD_ROOT\n' + old + '#endif\n')
    open(p, "w").write(s)
    print("(an older tree: the SD root define wrapped in #ifndef in a copy)")
PY
# the socket calls wh_ssh.c makes go to the test's network
REN="-Dsocket=t_socket -Dsetsockopt=t_setsockopt -Dbind=t_bind -Dlisten=t_listen \
     -Daccept=t_accept -Dsend=t_send -Drecv=t_recv -Dshutdown=t_shutdown \
     -Dclose=t_close -Dgetpeername=t_getpeername"
CF="-std=gnu11 -O1 -g -Wall -Wno-unused-function -DWH_HAVE_WOLFSSH \
    -DWHSSH_SD_ROOT=\"$OUT/sd/\" -I $H/stubinc -I $SRC/include -I $OUT/src"
build() {   # build <name> <sanitizer flags>
    # shellcheck disable=SC2086
    cc $CF $REN $2 -fno-omit-frame-pointer -o "$OUT/$1" "$H/sshkeys_test.c" \
        "$OUT/src/wh_lineedit.c" "$OUT/src/wh_conlog.c" -lpthread > "$OUT/$1.b" 2>&1 ||
        { cat "$OUT/$1.b"; echo "build failed ($1)"; exit 2; }
}
UBR="-fno-sanitize-recover=all"
[ "${SSHKEYS_UBSAN:-}" = recover ] && UBR=""
build races "-fsanitize=address,undefined $UBR"
build threads "-fsanitize=thread"
R=0
# each case boots the module again, and wh_ssh_start() reserves its crypto
# arena and makes its mutexes once per boot, never freed (a panel boots
# once): LeakSanitizer off; ASan and UBSan stay on, and any report fails
ASAN_OPTIONS=detect_leaks=0 "$OUT/races" races || R=1
rm -rf "$OUT/sd"; mkdir -p "$OUT/sd"
TSAN_OPTIONS="halt_on_error=1 exitcode=66 report_signal_unsafe=0" "$OUT/threads" threads > "$OUT/t.txt" 2>&1
T=$?
cat "$OUT/t.txt" | grep -v '^    |' | head -40
if [ $T -eq 66 ]; then
    echo "  FAIL  ThreadSanitizer: the key store (or its lock) is used by two tasks unguarded"
    R=1
elif [ $T -ne 0 ]; then
    R=1
fi
[ $R = 0 ] && echo "SSH KEYS: ALL PASS" || echo "SSH KEYS: FAILURES"
exit $R

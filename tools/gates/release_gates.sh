#!/usr/bin/env bash
# WHM panel firmware - release gates (run from the repo root after a build).
#   bash tools/gates/release_gates.sh
# Every gate probes a CURE, not a symptom; each new gate is proven to FAIL
# on the code it was written against before it is trusted (see the commit
# that adds it). Persisted in 0.73.2: until then the suite lived in shell
# history, which is how a sender/door mismatch shipped twice unseen.

SP=${SP:-$(mktemp -d)}            # scratch for harness output
R=0
need() { command -v "$1" > /dev/null 2>&1 || { echo "MISSING dependency: $1"; R=2; }; }
for d in python3 strings sha256sum cc sh grep git; do need "$d"; done
[ -f version.txt ] && [ -f main/sync.c ] || { echo "run from the repo root"; R=2; }
[ -f build/whm_bringup.bin ] || { echo "no build/whm_bringup.bin - build first"; R=2; }
if [ "$R" = 2 ]; then echo "GATES: NOT RUN (dependencies)"; exit 2; fi
V=$(cat version.txt)
g() { if eval "$2"; then echo "PASS  $1"; else echo "FAIL  $1"; R=1; fi; }

g "version $V in binary (version.txt sole source)" \
  '[ "$(strings build/whm_bringup.bin | grep -c "^$V\$")" -ge 1 ]'

# ---- 0.73.2: the door and the stager ---------------------------------
g "DOOR: every sender's ver is admitted by the rx door" 'python3 -I - <<PY
import re, sys
s = open("main/sync.c").read()
m = re.findall(r"if \(rbuf\[4\] < (\d+) \|\| rbuf\[4\] > (\d+)\)", s)
if len(m) != 1: sys.exit("door gate not found exactly once")
lo, hi = int(m[0][0]), int(m[0][1])
vers = [int(v) for v in re.findall(r"(?:\.|->)ver\s*=(?!=)\s*(\d+)", s)]
bad = [v for v in vers if not lo <= v <= hi]
if not vers or bad: sys.exit("senders outside door %d..%d: %s" % (lo, hi, bad))
PY'
g "MODE B: underrun silence goes through the stager" 'python3 -I - <<PY
import sys
s = open("main/mp3_player.c").read()
i = s.index("static void bf_pump_task(void *arg)")
d = 0; body = None
for j in range(s.index("{", i), len(s)):
    if s[j] == "{": d += 1
    elif s[j] == "}":
        d -= 1
        if d == 0: body = s[i:j]; break
sys.exit(0 if body and "whm_audio_spk_write(" not in body and "eng_emit(NULL, 192)" in body else 1)
PY'

# ---- 0.73.1: three handlers, one clock, one bound ----------------------
g "B-1: 10/33/11 handlers at top level" 'python3 -I - <<PY
import sys
s = open("main/sync.c").read()
i = s.index("if (rbuf[5] == 9 && (n == (int)sizeof(whm_wkb_t)")
d = 0; blk = None
for j, ch in enumerate(s[i:], i):
    if ch == "{": d += 1
    elif ch == "}":
        d -= 1
        if d == 0: blk = s[i:j]; break
bad = [t for t in ("rbuf[5] == 10", "rbuf[5] == 33", "rbuf[5] == 11") if t in blk]
sys.exit(1 if bad or "whm_ui_wkb_rx" not in blk else 0)
PY'
g "B-1: each handler still present once" \
  '[ $(grep -c "if (rbuf\[5\] == 10 &&" main/sync.c) = 1 ] && [ $(grep -c "if (rbuf\[5\] == 33 &&" main/sync.c) = 1 ] && [ $(grep -c "if (rbuf\[5\] == 11 && (n ==" main/sync.c) = 1 ]'
g "FS-9: no uptime stamps for matrix" \
  '! grep -q "s_mx_t0 = esp_timer_get_time()" main/ui.c && ! grep -q "esp_timer_get_time() - s_mx_t0" main/ui.c && ! grep -q "int64_t mt = t - s_mx_t0" main/ui.c'
g "B-6: bound precedes the write" 'python3 -I - <<PY
import sys
s = open("components/whssh/wh_ssh.c").read()
f = s[s.index("static void authkeys_add_line"):]; f = f[:f.index("\n}\n")]
sys.exit(0 if f.index("s_nkeys >= SSH_MAX_KEYS") < f.index("memcpy(s_keys[s_nkeys].blob") and "unreachable" not in f else 1)
PY'

# ---- 0.73.0: Mode A v4 -------------------------------------------------
g "HARNESS: real engine, 18 runs" \
  'sh tools/modea/run_engine_harness.sh > "$SP/harness.txt" 2>&1 && grep -q "HARNESS: ALL PASS" "$SP/harness.txt"'
g "law1: follower counts SOURCE" \
  'grep -q "s_e.content += frames;            /\* law 1" main/mp3_player.c && ! grep -q "s_fs_content += oi" main/mp3_player.c'
g "law2: position never set from ref" \
  '! grep -Eq "content[[:space:]]*=[[:space:]]*(due|bf_due|s_due_fn)" main/mp3_player.c && ! grep -aq "mode A: hard resync" build/whm_bringup.bin'
g "law3a/3b: stager + Q32 resampler" \
  'grep -q "int whole = s_stage_n - s_stage_n % desc;" main/mp3_player.c && grep -q "int ii = (int)(pq >> 32);" main/mp3_player.c'
g "phantom master + sealed type-4" \
  'grep -q "whm_mp3_on_play_pkt(pl.from" main/sync.c && grep -q "seal_rx(rbuf, n, (int)sizeof(whm_play_t), \"play\")" main/sync.c'
g "grammar + executor promotion" \
  'grep -q "if (argc >= 4 && !mp3_track_arg(argv\[3\], &n))" main/console.c && grep -q "whm_sync_exec_ctx(org, sizeof(org), &bc)" main/console.c'
g "help strings in binary" \
  'grep -aq "mp3 fleet play \[n\]" build/whm_bringup.bin && grep -aq "conducts this one" build/whm_bringup.bin'

# ---- standing laws -----------------------------------------------------
g "secrecy: README + help table clean" \
  '[ "$(grep -ci "neo\|knock\|rabbit\|red pill" README.md)" = 0 ] && [ "$(grep -i "neo\|knock\|rabbit\|red pill" main/console.c | grep -c "{ \"")" = 0 ]'
g "wh-link r11 SHA + verify.sh" \
  '[ "$(sha256sum docs/wh-link-spec/wh_link.h | cut -d" " -f1)" = 6413f0d0918279cabdb500632540a9bb0f69be2335364d81a640dcbb6f6b55e3 ] && bash docs/wh-link-spec/verify.sh > /dev/null 2>&1'
g "whlink component verify" 'bash components/whlink/verify.sh > /dev/null 2>&1'

echo "GATES: $([ $R = 0 ] && echo ALL PASS || echo FAILURES)"
exit $R

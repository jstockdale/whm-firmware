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
for d in python3 strings sha256sum cc ld nm objcopy sh grep git ffmpeg; do need "$d"; done
# the page and tool tests need Playwright + Pillow; inside an exported IDF
# shell 'python3' is IDF's venv, so take the first interpreter that has them
PYW=""
for p in python3 /usr/local/bin/python3 /usr/bin/python3; do
    "$p" -c "import playwright.sync_api, PIL" 2> /dev/null && { PYW=$p; break; }
done
[ -n "$PYW" ] || { echo "MISSING dependency: a python3 with playwright + Pillow (pip install playwright pillow; a Chromium for Playwright)"; R=2; }
[ -f version.txt ] && [ -f main/sync.c ] || { echo "run from the repo root"; R=2; }
[ -f build/whm_bringup.bin ] || { echo "no build/whm_bringup.bin - build first"; R=2; }
if [ "$R" = 2 ]; then echo "GATES: NOT RUN (dependencies)"; exit 2; fi
V=$(cat version.txt)
g() { if eval "$2"; then echo "PASS  $1"; else echo "FAIL  $1"; R=1; fi; }

g "version $V in binary (version.txt sole source)" \
  '[ "$(strings build/whm_bringup.bin | grep -c "^$V\$")" -ge 1 ]'

# ---- 0.74.1: the video path, end to end (the video review's 19 findings) --
# behavioural - each run against 0.74.0 (d78c73d) and failed there:
g "VIDEO: real panels draw every live frame on its due grid line (2-3 panels, LAN/DTIM/loss), .whm, routing, upload, peers, hostile, races, ASan" \
  'sh tools/video/run_video_harness.sh main > "$SP/video.txt" 2>&1'
g "VIDEO PAGE: plain http says why and points at --serve; on localhost camera + screen reach the panel" \
  '"$PYW" -I tools/video/browser_test.py > "$SP/page.txt" 2>&1'
g "VIDEO TOOLS: whmcast stops on a refusal, paces, clamps, uploads; whmconv keeps GIF timing" \
  '"$PYW" -I tools/video/tools_test.py > "$SP/tools.txt" 2>&1'
# structural - the cure is present where the behaviour lives, and the
# harness's UI loop is held to ui.c's own media lines:
g "UI: media applied at the loop head; tick, flip, then SD work - as the harness runs it" 'python3 -I - <<PY
import sys
s = open("main/ui.c").read()
f = s[s.index("void whm_ui_task(void *arg)"):]
poll = "if (s_mode != M_BOOT) whm_media_poll();"
b = f[f.index("if (p == P_MEDIA) {"):]
b = b[:b.index("continue;")]
seq = ["ui_frame_wait_div(1);", "whm_media_tick(tf);", "ui_present(tf);", "whm_media_after_present();"]
pos = [b.index(x) for x in seq]
h = open("tools/video/vx_ui.c").read()
ok = (f.index(poll) < f.index("ui_mode_t mode = s_mode;") and pos == sorted(pos)
      and poll in h and all(x in h for x in seq))
sys.exit(0 if ok else 1)
PY'
g "B-5/SEAL: whole-MTU static rx buffer; type 15 sealed and size-exact at the door" \
  'grep -q "static uint8_t rbuf\[1536\];" main/sync.c && grep -q "seal_rx(rbuf, n, base, \"live\")" main/sync.c && grep -q "(n != base && n != base + 16)) {" main/sync.c && grep -q "int n = seal_tx(ob, (int)sizeof(\*f) + pl);" main/sync.c'
g "UNICAST: peers learned from announces; type 15 fans out to them" \
  'grep -q "upeer_note(p.name, from.sin_addr.s_addr);" main/sync.c && grep -q "int np = whm_sync_upeers(pe, PEER_MAX), nd = np;" main/sync.c'
g "#12/#5: strip index loaded before use; media through the pattern-hold path" \
  'grep -q "uint8_t whm_ui_strip_idx(void) { wander_load(); return s_w_idx; }" main/ui.c && grep -q "(void)whm_ui_pattern_set(\"media\");" main/ui.c'
g "#15/#16: fleet play from exec_at; one media verb; .whm in the manifest; uploads only in the window" \
  'grep -q "int64_t base = whm_sync_exec_at();" main/whm_media.c && grep -q "return whm_media_cmd(argc, argv);" main/console.c && grep -q "strcasecmp(dot, \".whm\") != 0)) continue;" main/http_svc.c && grep -q "if (!whm_http_upload_open(NULL))" main/http_svc.c'
# ---- end 0.74.1 -----------------------------------------------------------

# ---- 0.74.0: the walker in lockstep (Round F1) -------------------------
# behavioural - run against 0.73.3 and failed there:
g "WALKER: frame wait survives clock loss; two real panels draw in lockstep" \
  'sh tools/walker/run_walker_harness.sh main 400 > "$SP/walker.txt" 2>&1'
g "FS-7: the shadow sim restores everything it can write" \
  'python3 -I tools/gates/walker_shadow_check.py > "$SP/shadow.txt" 2>&1'
# structural - the cure is present where the behaviour lives:
g "FS-1/FS-2: one step definition; the whole future pose on the wire" \
  'grep -q "wk_advance_one(fts, n);   /\* the live loop" main/ui.c && grep -q "uint32_t fstep = s_wk_steps - 1;" main/ui.c && grep -q "fut.vx, fut.vy, fut.spd, fut.sdir," main/ui.c'
g "CAM BELT: posted by rx, compared at its step by the render task" \
  'grep -q "whm_ui_cam_set(a10, s10, c10);" main/sync.c && grep -q "if (s_w_n > 1) wk_cam_belt();" main/ui.c && ! grep -q "s_cam_acc = (double)c;" main/ui.c && grep -q "s_cam_done,         /\* increments in cam \*/" main/ui.c'
g "FS-3: one clock per frame wait; no stranded fleet deadline" 'python3 -I - <<PY
import sys
s = open("main/ui.c").read()
f = s[s.index("static int64_t ui_frame_wait_div(int div)"):]; f = f[:f.index("\n}\n")]
q = open("main/sync.c").read()
ok = ("if (tsf2 != tsf || t2 < t - per) break;" in f and "give_up" in f
      and "return (t2 / per) * per;" in f
      and "if (s_fq[i].at > now + 30000000LL) {" in q)
sys.exit(0 if ok else 1)
PY'
g "SEIZE: no step of the world is ever skipped" \
  '! grep -q "s_wk_steps = want;" main/ui.c'
g "RESPAWN: the whole walker, fire, hammock and control block" 'python3 -I - <<PY
import sys
s = open("main/ui.c").read()
f = s[s.index("static void wk_respawn(int64_t t, uint8_t n)"):]; f = f[:f.index("\n}\n")]
ok = all(x in f for x in ("memset(&s_wk, 0, sizeof(s_wk));", "s_fire_done = false;",
                          "s_ham_ax = s_ham_bx = 0.0f;", "memset(&s_wkc, 0, sizeof(s_wkc));"))
sys.exit(0 if ok else 1)
PY'
g "B-11: inputs keep their window; the render task re-stamps the late" \
  'grep -q "s_wki\[ii\].anchor != s_wk_anchor" main/ui.c && grep -q "s_wkc.until = s_wki\[ii\].stamp + 300;" main/ui.c && grep -q "s_wki\[ii\].step < s_wk_steps)" main/ui.c'
g "FS-10/FS-13: re-entry listens first; RE-ANCHOR can fire" \
  'grep -q "re-entry - listening for the owner" main/ui.c && grep -q "bool rollover = s_wk_anchor >= 0 && anchor == s_wk_anchor + 1;" main/ui.c'
g "MP3 FLEET VOL: one signed line, the broadcast copy sets locally" \
  'grep -q "if (!strcmp(fv, \"vol\")) return mp3_fleet_vol(" main/console.c && grep -q "if (bcast) {" main/console.c && grep -aq "mp3 fleet vol <0-100>" build/whm_bringup.bin'

# ---- 0.73.3: the DJ crash and the adversarial review -------------------
# behavioural - each run against the code it cures and failed there:
g "STACK: mp3, DJ and console tasks fit with 1 KB (compiled code)" \
  'python3 -I tools/gates/stackcheck.py > "$SP/stack.txt" 2>&1'
g "LAW 1 on real MP3s (shipped playback path, 48 runs)" \
  'sh tools/modea/run_law1_harness.sh > "$SP/law1.txt" 2>&1'
g "FAULT SUITE: beacon loss, clock jumps, joins (two real engines)" \
  'sh tools/modea/faults/run_fault_suite.sh > "$SP/faults.txt" 2>&1'
# structural - the cure is present where the behaviour lives:
g "DJ: one speaker owner (tune in idle; player preempts; pump owns its own)" 'python3 -I - <<PY
import sys
s = open("main/mp3_player.c").read()
def body(sig):
    i = s.index(sig); j = s.index("\n}\n", i); return s[i:j]
pump = body("static void bf_pump_task(void *arg)")
tc = body("static void track_close(void)")
rx = body("void whm_mp3_b_on_pkt(")
ok = ("if (whm_audio_spk_open(rate, 2, s_vol) != ESP_OK)" in pump
      and tc.index("bf_preempt();") < tc.index("whm_audio_spk_close();")
      and "s_state != WHM_MP3_STOPPED || show || whm_audio_spk_busy()" in rx
      and "s_bf.cli_live || s_bf.pump_live" in rx
      and "int16_t buf[" not in pump)
sys.exit(0 if ok else 1)
PY'
g "DJ: the stream carries its own rate; no premature announce" \
  'grep -q "memcpy(hb + 20, &hz, 4);" main/mp3_player.c && grep -q "memcpy(&hz, hdr + 20, 4);" main/mp3_player.c && ! grep -q "whm_sync_djb_send(true, 48000" main/console.c'
g "F2: a real frame that decodes to nothing still counts (law 1)" \
  'grep -q "} else if (fi.hz > 0 && s_eng_mode != ENG_OFF && s_e.armed) {" main/mp3_player.c'
g "F3: a walk-out survives the conductor's auto-advance" \
  'grep -q "(start_tsf == s_ma_left.epoch || (flags & WHM_PLAY_F_NEXT))" main/mp3_player.c && grep -q "s_ma.cont ? WHM_PLAY_F_NEXT : 0" main/mp3_player.c && grep -q "WHM_PLAY_F_NEXT   0x04" main/sync.h'
g "F4/F20: clock jumps end the show; no far-future downbeat" \
  'grep -q "t <= 0 || eng_clock_jumped(t) || t < s_e.servo_at)" main/mp3_player.c && grep -q "if (left > MA_AHEAD_MAX_US)" main/mp3_player.c && grep -q "start_tsf > now + MA_AHEAD_MAX_US" main/mp3_player.c && grep -q "        ma_fault_check();" main/mp3_player.c'
g "F5: a stale beacon unlocks (S lost)" \
  'grep -q "if (esp_timer_get_time() - rx > MA_BCN_STALE_US) {" main/mp3_player.c && grep -q "sh.beacons ? \"S lost\" : \"S lock..\"" main/ui.c'
g "F6/F7: fleet STOP reaches solo units; STOP/PAUSE only while fresh" \
  'grep -q "start_tsf < now - MA_FRESH_US || start_tsf > now + MA_FRESH_US" main/mp3_player.c && grep -A3 "} else if (!(flags & WHM_PLAY_F_PAUSE)) {" main/mp3_player.c | grep -q "post(OP_SESSION_END, 2);"'
g "F8: tap-2 pauses a solo unit before any fleet resume" 'python3 -I - <<PY
import sys
s = open("main/mp3_player.c").read()
f = s[s.index("void whm_mp3_ui_toggle(void)"):]; f = f[:f.index("\n}\n")]
sys.exit(0 if f.index("else if (s_state != WHM_MP3_STOPPED)") < f.index("else if (paused)") else 1)
PY'
g "F21: no hashing on a console stack; scan outside the fleet verb" \
  '! grep -qE "whm_http_media_lookup\([a-z_]" main/mp3_player.c && grep -q "if (whm_mp3_count() == 0) whm_mp3_scan();   /\* HERE" main/console.c'
g "F23: one atomic packet sequence" \
  '! grep -q "\.seq = ++s_cmd_seq" main/sync.c && grep -q "static uint32_t next_seq(void)" main/sync.c'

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

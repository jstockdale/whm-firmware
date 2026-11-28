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

# ---- 0.74.2: the walker to the pixel, the write token, the 0.74.1 review --
# behavioural - the WALKER, VIDEO, VIDEO PAGE and VIDEO TOOLS gates (above
# and below) carry the new cases; each was run against 0.74.1 (fae5567)
# and failed there: walker FLIPLINE (FS-5), the FAST/EGG/SYNTH-RIDE runs;
# video upload (401, preflight, 507, card full mid-write, quoted fleet
# name), peers (a bare announce can't move a name; a replayed verified
# copy fails its tag), lead, takeover A/B (one lane), routing (text comes
# back), in-draw SD reads, blip (a TSF dropout holds the frame); tools:
# the token over ssh, the preflight, a 401 that refetches; the page: #t=.
g "DEFER: the display task's console - every line whole and in order when the console keeps up; when it stalls, whole lines dropped and counted (host threads, TSan)" \
  'sh tools/gates/defer_test.sh > "$SP/defer.txt" 2>&1'
g "HASHCACHE (#6): a replaced file's old hash never survives - hc_drop drops every line of the name, whatever its length (host, ASan)" \
  'sh tools/gates/hashcache_test.sh > "$SP/hashcache.txt" 2>&1'
g "DRAW AT -O2 (rc3): main and the HUB75 driver build at -O2 with fp-contract off (no fused multiply-adds in the sim) and no strict aliasing; the rest of IDF as configured" \
  'python3 -I - <<PY
import json, shlex, sys
cc = json.load(open("build/compile_commands.json"))
def flags(suffix):
    for e in cc:
        if e["file"].endswith(suffix):
            a = shlex.split(e["command"])
            return [x for x in a if x.startswith(("-O", "-ffp-contract", "-fno-strict-aliasing"))]
    return None
ok = True
for f in ("main/ui.c", "main/sync.c", "src/platforms/gdma/gdma_dma.cpp"):
    fl = flags(f)
    o = [x for x in (fl or []) if x.startswith("-O")]
    ok &= bool(fl) and o[-1:] == ["-O2"] and "-ffp-contract=off" in fl and "-fno-strict-aliasing" in fl
t = flags("FreeRTOS-Kernel/tasks.c") or []
ok &= [x for x in t if x.startswith("-O")][-1:] == ["-Og"]
sys.exit(0 if ok else 1)
PY'
g "THE WAITS SLEEP (rc4, #7): the frame wait, the flip's wait and the splice hold nap on the display task's own hardware alarm, its interrupt set up on core 1 (the task pinned there; since rc7 its handle kept, for the SSH tee); behaviour: walker FLIPLINE (spun <= 0.6 ms a wait, the splice hold asleep)" \
  'grep -q "ui_nap_until(esp_timer_get_time() + left,    /\* the bulk (#7) \*/" main/ui.c && grep -q "ui_nap_until(esp_timer_get_time() + left, UI_NAP_SPIN_US);" main/ui.c && grep -q "ui_nap_until(rel, 0);" main/ui.c && grep -q "ui_nap_init();                 /\* here: the wake.s interrupt on core 1 \*/" main/ui.c && grep -q "xSemaphoreGiveFromISR(s_un_sem, &woke);" main/ui.c && ! grep -q "vTaskDelay(pdMS_TO_TICKS((uint32_t)((left - 2000)" main/ui.c && grep -A5 "xTaskCreatePinnedToCore(whm_ui_task" main/bringup_main.c | grep -q "&ui_task, 1);"'
g "THE SCENE IN FOUR + [B] (rc4): [P] splits the pixels into sky, back, land and fig; walk bench times the primitives on the display task; uniform areas go to the driver as rects (pixel-identical: HX_FBHASH)" \
  'grep -q "\"tx\", \"sky\", \"back\", \"land\", \"fig\", \"diag\", \"ovl\" };" main/ui.c && grep -q "wp_switch(WP_LAND);" main/ui.c && grep -q "if (s_bench_req) {              /\* .walk bench. (rc4): once, here \*/" main/ui.c && grep -q "whm_ui_walk_bench();" main/console.c && grep -q "static void wk_rect(int x, int y, int w, int h, uint8_t r, uint8_t g," main/ui.c && grep -q "HX_FBHASH" tools/walker/driver.c'
g "THE FRAME'S BUDGET (rc3): every walker frame is timed in stages, [P] prints them beside [W]; the ledger's lines are off pat_walker's frame" \
  'grep -q "wp_begin(s_fw_woke);               /\* the frame.s budget (rc3) \*/" main/ui.c && grep -q "wp_end(dr > 0 ? (uint32_t)dr : 0u, now0);" main/ui.c && grep -q "static __attribute__((noinline)) void wk_diag_lines(uint32_t want, float cam)" main/ui.c && grep -q "wk_diag_lines(want, cam);" main/ui.c'
# structural - the cure is present where the behaviour lives:
g "FS-5: the walker draws ahead of its line and flips AT it; the display task's console never holds a frame" \
  'grep -q "int64_t tf = ui_frame_wait_ex(1, UI_AHEAD_US);" main/ui.c && grep -q "ui_present_ex(tf, true);" main/ui.c && grep -q "if (at_line) ui_line_wait(t);" main/ui.c && grep -q "if (!whm_defer_stdout())" main/ui.c && grep -q "stdout = f;                         /\* this task.s, and only this task.s \*/" main/whm_defer.c'
g "W10 FAST PATH: inputs, WORLD, keyframes and matrix go to every peer by unicast (+ a broadcast net); oracle, wkparams, dayclock and NYE stay broadcast; nothing in sync.c spins" 'python3 -I - <<PY
import sys
s = open("main/sync.c").read()
def body(sig):
    i = s.index(sig); j = s.index("\n}\n", i); return s[i:j]
fast = ["esp_err_t whm_sync_world_send(", "esp_err_t whm_sync_mx_send(",
        "esp_err_t whm_sync_walk_input_send(", "esp_err_t whm_sync_wkb_send("]
slow = ["esp_err_t whm_sync_oracle_send(", "esp_err_t whm_sync_wkparams_send(",
        "esp_err_t whm_sync_dayclock_send(", "esp_err_t whm_sync_nye_send("]
f = body("static void send_fast(")
ok = (all("send_fast(" in body(x) for x in fast)
      and not any("send_fast(" in body(x) for x in slow)
      and "int np = upeer_ips(ip, PEER_MAX);" in f
      and "int np3 = upeer_ips(ip3, PEER_MAX), nu3 = 0;" in body("esp_err_t whm_sync_fleet_send_to(")
      and "esp_rom_delay_us" not in s)
sys.exit(0 if ok else 1)
PY'
g "W10 LEAD: the fleet lead follows the measured one-way delay - 3 x the worst p95 + 40 ms, 120 ms floor, never above the set lead" \
  'grep -q "uint32_t l = worst \* 100u \* 3u + 40000u;" main/sync.c && grep -q "if (l < LEAD_MIN_US) l = LEAD_MIN_US;" main/sync.c && grep -q "if (l > cap) l = cap;" main/sync.c && grep -q "static uint32_t fleet_lead_us(void) { return lead_eff_us(NULL, 0); }" main/sync.c'
g "#3 VERIFIED COPY: the announce is sealed over itself and its source address; only a verified copy moves a name" \
  'grep -q "if (ann_tag(vb, ANNV_LEN, me_ip, vb + ANNV_LEN))" main/sync.c && grep -q "if (rbuf\[5\] == 1 && n == ANNV_LEN + 16) {" main/sync.c'
g "TOKEN: http token at the panel (USB or ssh), never over the fleet link; ssh runs one line and returns its status" \
  'grep -q "{ \"http\",       \"http \[token \[new\]\]\"" main/console.c && grep -A2 "^static int cmd_http(int argc, char \*\*argv)" main/console.c | grep -q "if (whm_sync_exec_ctx(NULL, 0, NULL)) {" && grep -q "if (wolfSSH_GetSessionType(ssh) == WOLFSSH_SESSION_EXEC) {" components/whssh/wh_ssh.c && grep -q ": esp_console_run(line, &rc);" components/whssh/wh_ssh.c && grep -q "wolfSSH_stream_exit(ssh, rc);" components/whssh/wh_ssh.c'
g "NAMES: a fleet line quotes what IDF splits (spaces, quotes, backslashes, empty) and refuses what will not fit" \
  'grep -q "static bool line_add_arg(char \*line, size_t n, const char \*a)" main/console.c && grep -q "if (!line_add_arg(line, sizeof(line), argv\[i\])) {" main/console.c && grep -q "bool q = !a\[0\] || strpbrk(a, \" \\\\\"\\\\\\\\\") != NULL;" main/console.c'
g "#11/#6: seal failures said once per 10 s; the manifest holds 64 and a re-upload replaces its hash" \
  'grep -q "static void seal_say(int kind, const char \*fmt, const char \*what)" main/sync.c && grep -q "#define MEDIA_MAX 64" main/http_svc.c && grep -q "static void hc_drop(const char \*nm2)" main/http_svc.c'
g "W11: the night ride and walk stats; the hidden asks reach the sim as inputs" \
  'grep -q "(!s_wk.turn_cd && !s_wk_pure && r % 2400 == 41 &&" main/ui.c && grep -q "if (a == 9) {                                /\* walk ride \*/" main/ui.c && grep -q "void whm_ui_walk_seen(void)" main/ui.c && grep -q "whm_ui_walk_seen();" main/console.c'

# ---- 0.74.1: the video path, end to end (the video review's 19 findings) --
# behavioural - each run against 0.74.0 (d78c73d) and failed there:
# rc4: walker-in, tsf-cmd and lead-loss (the 0.74.2 review's #5, #4, #8,
# from its own harness) - each fails on rc2 (da54063), passes from rc3.
g "VIDEO: real panels draw every live frame on its due grid line (2-3 panels, LAN/DTIM/loss), .whm, routing, upload, peers, hostile, races, ASan; walker inputs at the door, signed lines after a router reboot, a lost unicast copy at the adapted lead" \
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
g "UNICAST: peers learned from announces (a verified copy moves a name, a bare one only refreshes); type 15 fans out to them" \
  'grep -q "upeer_note(p.name, from.sin_addr.s_addr, false, 0);" main/sync.c && grep -q "upeer_note(vp.name, from.sin_addr.s_addr, true," main/sync.c && grep -q "int np = upeer_ips(ip, PEER_MAX), nd = np;" main/sync.c'
g "THE GROUND HOLDS (rc5; the owner, 17:25: he walked off a platform into mid air and didn't fall): a user-driven walker falls off an edge, takes the long jump at an open gap's lip ('walk to' a point in the gap stops at its rim), jumps from a platform; behaviour: walker GROUND (the 17:24 bench window replayed, six hours driven: never two steps in WALK on nothing, no 'walk to' bounce)" \
  'grep -q "bool held = wk_support(s_wk.x, ufy);" main/ui.c && grep -q "if ((s_wkc.jump && held) || lip) {" main/ui.c && grep -q "s_wk.st = WK_FALL;       /\* off the edge \*/" main/ui.c && grep -q "static int ground_test(void)" tools/walker/driver.c && grep -q "^void hx_ground_fuzz(int64_t a0, int nwin, uint32_t seed, hx_ground_t \*o)" tools/walker/unit.c'
g "HUB75 FAST PATHS (rc5): the driver is vendored - components/esp-hub75 is esp-hub75 0.3.6 as published (registry checksums) plus whm-fastpath.diff, and its row-wise fill, single-pixel path and the walker's direct write leave every word of both DMA buffers as the published driver does (host, every call compared; a planted bug caught)" \
  'sh tools/hub75/run.sh > "$SP/hub75.txt" 2>&1 && grep -q "^HUB75 FAST PATHS: THE SAME WORDS" "$SP/hub75.txt" && ! grep -q "esphome/esp-hub75:" main/idf_component.yml && grep -q "idf_component_get_property(whm_hub75_lib esp-hub75 COMPONENT_LIB)" CMakeLists.txt && ! grep -q "esphome/esp-hub75" dependencies.lock'
g "THE DIRECT WRITE (rc5): the walker writes its pixels straight into the frame's bit planes (asked for once a frame, cleared by the flip); behaviour: the two-panel harness drawn through bit planes hashes like the walker drawn pixel by pixel, frame for frame, day to New Year's and the Matrix palette" \
  'grep -q "whm_direct_px(&whm_direct_now, x, y, r, g, b);" main/ui.c && grep -q "whm_display_direct();              /\* (rc5) this frame.s draw buffer:" main/ui.c && grep -A3 "^extern \"C\" void whm_display_flip(void)" main/display_hal.cpp | grep -q "whm_direct_now.ok = 0;" && sh tools/walker/direct_test.sh "$SP/direct" > "$SP/direct.txt" 2>&1'
g "THE PARALLAX ON THE ABSOLUTE WORLD (rc5; the owner, 18:27: the whole scene jerked at the 10-minute turn): sky, wonders, birds and trees placed from the absolute camera (exact, mod each layer's period, floor); behaviour: walker SKYTURN (one absolute camera counted in two windows draws the same layers)" \
  'grep -q "static inline float wk_pbase(int i, float cam, int idx)" main/ui.c && [ "$(grep -c "wk_pbase(PAR_" main/ui.c)" -ge 7 ] && grep -q "double tb = 0.7 \* wk_cam_at_abs(cam) + 64.0 \* (double)idx;" main/ui.c && ! grep -q "float base = cam \* 0.0" main/ui.c && grep -q "static int sky_turn_test(void)" tools/walker/driver.c'
# ---- 0.74.2-rc6: the fleet pulls together, the result line, the curtain --
g "THE FLEET PULLS TOGETHER (rc6; the owner, 19:06: with two panels one OTA times out): /fw hands each request to a stream task (async request, the image mapped) - three at once, the next told 503 + Retry-After, the server free meanwhile; the image alone to a panel that asks (X-WHM-FW-Len), the whole slot to the rest; the client retries (busy, no answer, cut short; re-erases only after writes), reads the answer headers through its event handler, compares the whole version, refuses https; behaviour: tools/ota (the client against a scripted source), video fw-serve" \
  'grep -q "if (!j || httpd_req_async_handler_begin(r, &copy) != ESP_OK) {" main/http_svc.c && grep -q "#define FW_STREAMS      3" main/http_svc.c && grep -q "httpd_resp_set_hdr(r, \"Retry-After\", \"5\");" main/http_svc.c && grep -q "esp_partition_mmap(run, 0, md.image_len, ESP_PARTITION_MMAP_DATA, &p," main/http_svc.c && grep -q "if (!fw_prepare()) return fw_serve_here(r, image);" main/http_svc.c && ! grep -q "esp_partition_read(run, off, buf, want)" main/http_svc.c && grep -q "esp_http_client_set_header(h, \"X-WHM-FW-Want\", \"image\");" main/ota.c && grep -q "#define OTA_TRIES    4" main/ota.c && ! grep -q "esp_http_client_get_header(h," main/ota.c && grep -q "if (pf && ad && strcmp(pf, mine) == 0) {" main/console.c && sh tools/ota/run.sh > "$SP/ota.txt" 2>&1 && grep -q "^OTA CLIENT: ALL PASS" "$SP/ota.txt" && grep -q "s_fw_busy < FW_STREAMS" main/http_svc.c'
g "THE RESULT LINE (rc6; the owner, 19:33: have the panel send its results line to the console): a fleet line from another panel runs with stdout teed (line-buffered); its last line and return code go back to the sender (type 19, sealed, to it alone, deduped) and print there; ota and reboot send it first; the source logs each media file it sends; behaviour: video media-pull (a fleet line and a console line copy five files byte for byte, the sender hears the result, a line to all gets every answer)" \
  'grep -q "if (rbuf\[5\] == 19 && (n == (int)sizeof(whm_fres_t) ||" main/sync.c && grep -q "if (!seal_rx(rbuf, n, (int)sizeof(whm_fres_t), \"fleet result\"))" main/sync.c && grep -q "setvbuf(tee, cap.lb, _IOLBF, sizeof(cap.lb));" main/sync.c && grep -q "whm_sync_fleet_result_now(0);       /\* (rc6) the sender hears it now \*/" main/ota.c && grep -q "whm_sync_fleet_result_now(0);   /\* (rc6) the sender hears it first \*/" main/console.c && grep -q "printf(\"media: sent %s (%ld KB%s) to %s in %ld ms\\\\n\", fn," main/http_svc.c && grep -q "\"fleet_exec_task\": \[\"fres_write\"\]" tools/gates/stackcheck.py && sh tools/video/run_video_harness.sh main media-pull fw-serve > "$SP/video_rc6.txt" 2>&1'
g "THE CURTAIN (rc6; the owner, 18:46: hide the reset by having him walk off screen): the window's last stretch winds down, then he walks off the nearest edge; the turn happens offstage; the respawn is in the wings and he walks on; a show leaves the curtain 30 s; behaviour: walker CURTAIN (1-8 panels, day, night, the synth sky, the nightly, New Year's: none of his pixels at any turn or respawn)" \
  'grep -q "static int wk_curtain(int64_t ts, uint8_t n)" main/ui.c && grep -q "const int cur = wk_curtain(t, n);        /\* THE CURTAIN (rc6) \*/" main/ui.c && grep -q "s_wk.x = wk_cam(t) - 12.0f;" main/ui.c && grep -q "#define WK_HOLD_PAD_US 30000000LL" main/ui.c && grep -q "\"wk_end_ui:m_end\"" tools/gates/walker_shadow_check.py && HX_ONLY=CURTAIN sh tools/walker/run_walker_harness.sh main 10 > "$SP/curtain.txt" 2>&1 && grep -q "^CURTAIN: HE IS OFFSTAGE AT EVERY TURN" "$SP/curtain.txt"'
# ---- 0.74.2-rc7: the glide, the sender, three panels, the bench's bugs ---
# behavioural - each new check was run against rc6 (24599ac) and failed
# there; the three-panel runs are new coverage, not a cure, and rc6 passes
# them - they were proven against planted bugs instead: a hand-off cut at
# strip 2 (fails: no B>C, no C>B) and a divergence on the third panel alone
# (fails: 193 frames out of step; every two-panel run passes it). A bug all
# panels share draws the same on each and is beyond any cross-check - a
# third planted bug PASSED them (rc8, the rc7 audit's I-7, which rc7 left
# out): the third panel drawing the first panel's part of the world
# ('s_w_idx % 2' in pat_walker's offset) - each panel renders strip 2 with
# that same code, so the cross-render compares wrong with wrong.
g "THE GLIDE (rc7; the owner, 18:27: the whole scene jerked at the turn): in a window's last 3.5 s the camera glides onto the next window's start - each step an even share of what is left, at most 10 px a step - and he rides along, offstage; behaviour: walker CURTAIN (the land at every turn within 0.01 px of an even camera's at walk speeds 1, 1.5, 0.5, 0 and -0.5, across the nightly and New Year's; at -2 the predicted 739.82 px jump past the glide's 1,060)" \
  'grep -q "double g = wk_cam_glide(s + 1);            /\* (rc7) THE GLIDE \*/" main/ui.c && grep -q "uint32_t last = (uint32_t)((span_us + WK_TICK_US - 1) / WK_TICK_US) - 2u;" main/ui.c && grep -q "s_wk.x += (float)g;                    /\* he rides along \*/" main/ui.c && HX_ONLY=CURTAIN sh tools/walker/run_walker_harness.sh main 10 > "$SP/glide.txt" 2>&1 && grep -q "^CURTAIN: HE IS OFFSTAGE AT EVERY TURN, AND THE CAMERA LANDS ON THE NEXT WINDOW.S START" "$SP/glide.txt"'
g "THREE PANELS (rc7): the walker harness runs three real panels - the middle one takes him from each side and hands him to each; consoles on all three; the middle one away for 300 s; the nightly; behaviour: walker THREE-* (lockstep, each panel drawing every other strip pixel for pixel, both bezels crossed both ways; a divergence planted on the third panel alone fails here and passes every two-panel run)" \
  'grep -q "^for U in 0 1 2; do" tools/walker/run_walker_harness.sh && grep -q "three = g_ho\[0\]\[1\] && g_ho\[1\]\[2\] && g_ho\[2\]\[1\] && g_ho\[1\]\[0\];" tools/walker/driver.c && HX_ONLY=THREE sh tools/walker/run_walker_harness.sh main 400 > "$SP/three.txt" 2>&1 && [ "$(grep -c "^THREE-.* | PIXEL-PERFECT$" "$SP/three.txt")" = 6 ]'
g "THE SENDER (rc7; the owner, 20:51: get the network sends off the display task): its keyframes, params, oracle, WORLD, dayclock, NYE and life edges go through an 8-slot ring to whm_net_tx, which seals and sends them; the display task never waits on the network; behaviour: video sender (eleven at once: eight out in order, three dropped and counted, each sealed as the panel seals); stack: net_tx_task" \
  'grep -q "xTaskCreatePinnedToCoreWithCaps(net_tx_task, \"whm_net_tx\", 4096," main/sync.c && grep -q "^    whm_sync_tx_here();" main/ui.c && grep -q "(\"net_tx_task\", " tools/gates/stackcheck.py && sh tools/video/run_video_harness.sh main sender > "$SP/video_sender.txt" 2>&1'
g "THE SSH TEE NEVER STALLS THE DISPLAY TASK (rc7; the 0.74.1 review #17): a display-task log line takes the tee lock without waiting (or goes to USB only, counted); behaviour: tools/sshlog (a held lock: the display task passes at once, another task still waits its 20 ms)" \
  'grep -q "whssh_log_nowait(ui_task);" main/bringup_main.c && grep -q "TickType_t wait = s_nowait && xTaskGetCurrentTaskHandle() == s_nowait" components/whssh/whssh_log.c && sh tools/sshlog/run.sh > "$SP/sshlog.txt" 2>&1'
g "UNSIGNED LINES (rc7; B-2, interim): an unsigned fleet line runs only what shows, plays or reads; anything else is refused, counted, and its sender hears rc 77; behaviour: video unsigned (sync media, secure, fleet ota, Wifi join, screen bootmode refused; pattern and sync run; a signed line still runs anything)" \
  'grep -q "bool refused = !s_exec_sig && !fleet_unsigned_ok(fl);" main/sync.c && grep -q "#define WHM_FRES_REFUSED 77" main/sync.c && sh tools/video/run_video_harness.sh main unsigned > "$SP/video_unsigned.txt" 2>&1'
g "THE WALKER API TAKES THE TOKEN (rc7): /walk/<verb> needs the write token (header or ?t=), as casts and uploads do; the /walk page carries it; behaviour: video walk-token, VIDEO PAGE (/walk sends it)" \
  'grep -A4 "^static esp_err_t h_walk_api(httpd_req_t \*r)" main/http_svc.c | grep -q "if (!tok_ok(r))" && sh tools/video/run_video_harness.sh main walk-token > "$SP/video_walktok.txt" 2>&1'
g "THE ELECTION WAITS FOR THE NETWORK (rc7; the rc6 bench: One made itself anchor 8 s after boot, before its Wi-Fi, and the fleet logged BAD TAG): no election off the network (60 s if never on it); a new conductor mints only after its claim has stood 3 s; one stepping down keeps its key until the anchor's keywrap; behaviour: video boot-net, boot-same, boot-cross" \
  'grep -q "#define ELECT_NET_WAIT_US 60000000LL" main/sync.c && grep -q "esp_timer_get_time() - s_cond_since >= CLAIM_HOLD_US) {" main/sync.c && sh tools/video/run_video_harness.sh main boot-net boot-same boot-cross > "$SP/video_boot.txt" 2>&1'
g "A FULL QUEUE SAYS SO; WHAT STATUS SAYS (rc7): a fleet line past the 4 waiting is DROPPED, said, counted, and its sender hears rc 75; a result line carries what the line printed, not the panel timestamp; status reads a peer version whole (11) and a conductor names itself; behaviour: video dropped, status" \
  'grep -q "fleet: DROPPED .%s. - %d lines were already" main/sync.c && grep -q "if (s_role == WHM_SYNC_CONDUCTOR) my_name(anchor16, 16);" main/sync.c && grep -q "strlcpy(f12, s_peers\[k\].fw, 12);" main/sync.c && sh tools/video/run_video_harness.sh main dropped status > "$SP/video_dropped.txt" 2>&1'
g "THE PULLS NAME THEIR PANEL; RESULT LINES NUMBER AFRESH (rc7; the rc6 bench: /fw and media logged to ?, and after an OTA the sender took new answers for old ones): an IPv4 client on the v6 listener is named by its v4 address; a panel numbers its result lines from a random start each boot; behaviour: video fw-serve, media-pull" \
  'grep -q "static const uint8_t k_v4mapped\[12\]" main/http_svc.c && grep -q "if (!s_fres_seq) s_fres_seq = esp_random();" main/sync.c && sh tools/video/run_video_harness.sh main fw-serve media-pull > "$SP/video_rc7.txt" 2>&1'
g "OTA READS THE ANSWER TO ITS END (rc7; the rc6 bench: the source logged recv error 104 for every panel that pulled): with the image in, the client closed with the end of the chunked answer unread - a TCP reset; now it reads on to the end (2 s at most) before it closes; behaviour: tools/ota" \
  'grep -q "esp_http_client_set_timeout_ms(h, 2000);" main/ota.c && sh tools/ota/run.sh > "$SP/ota7.txt" 2>&1 && grep -q "^OTA CLIENT: ALL PASS" "$SP/ota7.txt"'
g "THE DJ TASKS FREE THEIR STACKS (rc7): a task created WithCaps ends with vTaskDeleteWithCaps (four in mp3_player.c leaked their PSRAM stacks), and the reverse; behaviour: tools/gates/withcaps_check.py (every task in main/ and components/)" \
  'python3 -I tools/gates/withcaps_check.py > "$SP/withcaps.txt" 2>&1'
g "FLASH.SH NAMES ITS BOARD (rc7; with PORT unset it flashed /dev/ttyACM0, whichever board that was): the one board on USB, an Espressif one first; several: nothing flashed, each named; behaviour: tools/gates/flash_port_test.sh (six cases, a fake /dev)" \
  'sh tools/gates/flash_port_test.sh dist-flash/flash.sh > "$SP/flashport.txt" 2>&1'
# ---- 0.74.2-rc8: the audit of rc1-rc7, the SSH keys, the fleet key -------
# behavioural - each new check was run against rc7 (1af1760) and failed
# there, except where a line says it tests rc7's own rule (then it fails
# on rc6 - 24599ac - and passes on rc7); each was also proven against
# planted bugs (the commit lists them)
g "THE SSH KEYS ARE READ AS EACH CLIENT CONNECTS (rc8; the owner: there were keys saved to the sd card but they did not load on boot): read after accept(), before the handshake - not when the listener began waiting (after a boot, before /sdcard mounted: the first connection after every boot was refused); one lock for every reload, lookup and count; the boot line says the card may not be mounted yet; with keys on the card, ssh addkey (NVS) says NVS keys are not used; bare ssh reads them now; behaviour: tools/sshkeys (the real wh_ssh.c on the host: the boot race, a key added to and one taken off the card while the listener waits, the console counts, NVS as fallback; ASan + UBSan, and ThreadSanitizer over 4,000 reloads against 4,000 handshakes)" \
  'grep -q "static SemaphoreHandle_t s_keys_lock;" components/whssh/wh_ssh.c && grep -q "read again as each client connects" components/whssh/wh_ssh.c && sh tools/sshkeys/run.sh > "$SP/sshkeys.txt" 2>&1 && grep -q "^SSH KEYS: ALL PASS" "$SP/sshkeys.txt"'
g "THE FLEET KEY IS READ WHOLE; NO KEYWRAP BEFORE THE MINT (rc8; the rc7 audit's M-8, and an rc7 regression found writing its test): the key and its flag are read and written only under one spinlock, the hashing on a copy (the receiver copied a new key over the live one while other tasks sealed with it); an anchor wraps no key until it has one (rc7's mint hold let a keyless anchor wrap its unset key - zeros - and members took it); behaviour: video fresh-keys (three panels boot keyless: each member takes one key, the minted one), boot-same (no 'updated', no copy failing its tag); static: tools/gates/fleetkey_check.py" \
  'python3 -I tools/gates/fleetkey_check.py > "$SP/fleetkey.txt" 2>&1 && grep -q "if (tick % 3 == 1 && kf_get(wk)) {" main/sync.c && sh tools/video/run_video_harness.sh main fresh-keys boot-same > "$SP/video_keys.txt" 2>&1'
g "THE REPEATS WAIT ASIDE (rc8; the rc7 audit's M-10): the NYE beacon's later copies wait beside the sender's ring, not at its head (every packet behind it went 80 ms late, every 5 s of the New Year's show); behaviour: video sender (a packet queued behind the beacon leaves at once; its three copies stay 40 ms apart)" \
  'grep -q "^static void rep_due(void)" main/sync.c && sh tools/video/run_video_harness.sh main sender > "$SP/video_sender8.txt" 2>&1'
g "THE ELECTION'S OTHER BRANCHES (rc8 tests of rc7's rule - the rc7 audit: untested): a panel never on the network elects after 60 s, not before, and mints 3 s later; 90 s off the network (a router reboot), no panel elects, and back on the fleet has the same anchor and key; behaviour: video boot-alone, router-off (fail on rc6)" \
  'sh tools/video/run_video_harness.sh main boot-alone router-off > "$SP/video_elect8.txt" 2>&1'
g "HANDS ON THE GLIDE (rc8 tests of rc7's glide - the rc7 audit: one replica, no inputs): two panels at walk speed 0.5, turns at 300 s and 900 s with inputs from both consoles inside each glide; a speed change and walk auto inside it - the camera still lands on the next window's start (no glide: 144 px); USER mode inside it - the glide stands down, by design; strict on LAN and the fast path, and behind a DTIM AP a rollback through the glide; behaviour: walker GLIDE-LAN, GLIDE-FAST, GLIDE-DTIM (fail on rc6)" \
  'grep -q "static const input_t k_in_glide\[\] = {" tools/walker/driver.c && HX_ONLY=GLIDE sh tools/walker/run_walker_harness.sh main 10 > "$SP/glide8.txt" 2>&1 && [ "$(grep -c "^GLIDE-.* | PIXEL-PERFECT$" "$SP/glide8.txt")" = 3 ]'
g "A STALE ANNOUNCE COPY SAYS WHY (rc8; the rc7 audit's M-7: the rc7 bench logged one with no way to tell its cause): no shared clock, more than 2 s off ours, or not after the last copy - with the TSFs; behaviour: video peers (a copy sent twice from its panel's own address)" \
  'grep -q "typedef struct { int why; int64_t tsf, now, last; } ann_why_t;" main/sync.c && sh tools/video/run_video_harness.sh main peers > "$SP/video_peers8.txt" 2>&1'
g "#12/#5: strip index loaded before use; media through the pattern-hold path" \
  'grep -q "uint8_t whm_ui_strip_idx(void) { wander_load(); return s_w_idx; }" main/ui.c && grep -q "(void)whm_ui_pattern_set(\"media\");" main/ui.c'
g "#15/#16: fleet play from exec_at; one media verb; .whm in the manifest; frames and uploads need the write token (0.74.2: the window is gone)" \
  'grep -q "int64_t base = whm_sync_exec_at();" main/whm_media.c && grep -q "return whm_media_cmd(argc, argv);" main/console.c && grep -q "strcasecmp(dot, \".whm\") != 0)) continue;" main/http_svc.c && grep -A2 "^static esp_err_t h_frame(httpd_req_t \*req)" main/http_svc.c | grep -q "if (!tok_ok(req))" && grep -q "if (!tok_ok(r)) { \*why = TOK_REFUSAL; return \"401 Unauthorized\"; }" main/http_svc.c && ! grep -q "whm_http_upload_open" main/http_svc.c'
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
g "WORLD (0.74.2; the camera belt retired): the owner's whole world, judged byte for byte at its step by the render task" \
  'grep -q "wk_world_judge(n);             /\* the owner.s world, exactly \*/" main/ui.c && grep -q "if (memcmp(mine, &s_wld_in.w, sizeof(wk_world_t)) == 0) {" main/ui.c && grep -q "(void)anchor; (void)step; (void)c;" main/ui.c && ! grep -q "s_cam_acc = (double)c;" main/ui.c'
g "FS-3: one clock per frame wait; no stranded fleet deadline (0.74.2 R10: judged only on a valid TSF)" 'python3 -I - <<PY
import sys
s = open("main/ui.c").read()
f = s[s.index("static int64_t ui_frame_wait_ex(int div, int64_t ahead)"):]; f = f[:f.index("\n}\n")]
q = open("main/sync.c").read()
ok = ("if (tsf2 != tsf || t2 < t - per) break;" in f and "give_up" in f
      and "return (t2 / per) * per;" in f
      and "static int64_t ui_frame_wait_div(int div) { return ui_frame_wait_ex(div, 0); }" in s
      and "if (tsf_ok && s_fq[i].at > now + 30000000LL) {" in q)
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
g "B-11: inputs keep their window; a late one re-runs the past into its own step (0.74.2), only one older than the kept past applies late" \
  'grep -q "s_wki\[ii\].anchor != s_wk_anchor)" main/ui.c && grep -q "s_wkc.until = s_wki\[ii\].stamp + 300;" main/ui.c && grep -q "if (s_wk_steps <= want && wk_rollback(n))   /\* a late input: re-run \*/" main/ui.c && grep -q "!wk_ring_get(s_wki\[ii\].step))" main/ui.c'
g "FS-10/FS-13: re-entry listens first; RE-ANCHOR can fire (a held window rolls over at its own end)" \
  'grep -q "re-entry - listening for the owner" main/ui.c && grep -A1 "bool rollover = s_wk_anchor >= 0 &&" main/ui.c | grep -q "anchor == wk_window_of(wk_window_end(s_wk_anchor));"'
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
  '[ $(grep -c "if (rbuf\[5\] == 10 &&" main/sync.c) = 1 ] && [ $(grep -c "if (rbuf\[5\] == 33 &&" main/sync.c) = 1 ] && [ $(grep -c "if (rbuf\[5\] == 11 &&" main/sync.c) = 1 ] && [ $(grep -c "if (rbuf\[5\] == 18 &&" main/sync.c) = 1 ]'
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
  '[ "$(grep -ci "neo\|knock\|rabbit\|red pill\|night ride\|motorcycle\|walk ride\|walk base\|light trail" README.md)" = 0 ] && [ "$(grep -i "neo\|knock\|rabbit\|red pill\|\bride\b\|\bbase\b" main/console.c | grep -c "{ \"")" = 0 ]'
g "wh-link r11 SHA + verify.sh" \
  '[ "$(sha256sum docs/wh-link-spec/wh_link.h | cut -d" " -f1)" = 6413f0d0918279cabdb500632540a9bb0f69be2335364d81a640dcbb6f6b55e3 ] && bash docs/wh-link-spec/verify.sh > /dev/null 2>&1'
g "whlink component verify" 'bash components/whlink/verify.sh > /dev/null 2>&1'

echo "GATES: $([ $R = 0 ] && echo ALL PASS || echo FAILURES)"
exit $R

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
for d in python3 strings sha256sum cc g++ ld nm objcopy sh grep git ffmpeg node; do need "$d"; done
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
      and "int np3 = upeer_ips(ip3, PEER_MAX), nu3 = 0;" in body("static esp_err_t fleet_send(const char *target, const char *line, bool self)\n{")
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
g "VIDEO: real panels draw every live frame on its due grid line (2-3 panels, LAN/DTIM/loss), .whm, routing, upload, peers, hostile, races, ASan; walker inputs at the door, signed lines after a router reboot, a lost unicast copy at the adapted lead; (rc3) JPEG frames at 30 fps, the bench's air at 15 fps, every frame drawn in its panel's colour mode; (rc4) no reply held for a delayed ACK, the sound beside the frames on one clock (plain LAN and the bench's air), the sound's refusals; (0.76.0-rc8) each panel its own strip, at 20 and 30 fps" \
  'sh tools/video/run_video_harness.sh main > "$SP/video.txt" 2>&1'
g "VIDEO PAGE: plain http says why and points at --serve; on localhost camera + screen reach the panel; (rc2) a source is previewed until Start, Stop and Start again work, a 401, 400 or 413 stops the cast; the crop and zoom decide the frame the panel gets (1 and 3 panels, Fill, Fit, a drag, the wheel, the slider); (rc3) the page's JPEG encoder writes libjpeg-turbo's bytes; JPEG 90 by default, the quality slider, lossless, kept across a reload; a late fan-out said; (rc4) the cast in a worker, frames from the track; the sound to the panel (decoded at the file's own level and pitch), its local copy delayed to the panels' due, plain http says why it has none, an old panel's 404 turns it off; (rc5) DTS 5.1 and AC-3 films via --serve: converted, the panel gets the film's sound at its level, the film's clock, a seek; an Opus film as it is; no ffmpeg: the page says the browser decodes no sound; (rc6) every sound bundle fills the panel's two datagrams; (rc7) the page via --serve on a fleet that takes direct frames: whmcast sends every panel its frames and sound itself; (0.76.0-rc8) the strips through --serve: each panel its own 64 columns, coded by the page" \
  '"$PYW" -I tools/video/browser_test.py > "$SP/page.txt" 2>&1'
g "VIDEO TOOLS: whmcast stops on a refusal, paces, clamps, uploads; whmconv keeps GIF timing; (rc3) whmcast casts JPEG 90 4:4:4, --quality, --codec rle, says a late fan-out; (rc4) a file's sound in bundles on the frames' clock, --sound off, a file with none, an old panel's 404; --serve forwards the sound; (rc5) --serve's /media/*: a lent file read as ffmpeg reads it (ranges, a suffix, 416), the probe (AC-3, DTS 5.1, AAC), the remux from a time (the picture copied, stereo Opus, the film's clock), closed by its page, only its own page (Origin, Host); (rc6) the file's sound in bundles that fill two datagrams; (rc7) the direct lane: every panel its frames and sound from whmcast itself (due at the ingest's tsf, via it, its seq), the relay for a panel before rc7, --relay, an ingest before rc7, a member refusing the token, a member that stops hearing the ingest mid-cast; (rc8) each panel its own strip (its 64 columns, the pixels the whole frame's, a canvas two panels wide, a panel before rc8: whole frames), a panel that stalls 1 s (what passed its due dropped, not sent late; each panel's figures), a name looked up once" \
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
g "UNSIGNED LINES (rc7; B-2 - and since rc9 none at all): rc7 ran an unsigned fleet line only if it showed, played or read; rc9 runs none - each is refused at the door, counted, said once per 10 s, and answered with nothing (its sender is whoever it claims to be); the exec task refuses a line without the mark too; behaviour: video unsigned (nine lines - shows, reads, settings, from a stranger and as a panel - none queued or run; a signed line from a console still runs; one signed 12.5 s ago is a replay)" \
  'grep -q "            if (n != 284) {" main/sync.c && grep -q "bool refused = !s_exec_sig;" main/sync.c && ! grep -q "fleet_unsigned_ok" main/sync.c && sh tools/video/run_video_harness.sh main unsigned > "$SP/video_unsigned.txt" 2>&1'
g "THE WALKER API TAKES THE TOKEN (rc7): /walk/<verb> needs the write token (header or ?t=), as casts and uploads do; the /walk page carries it; behaviour: video walk-token, VIDEO PAGE (/walk sends it)" \
  'grep -A4 "^static esp_err_t h_walk_api(httpd_req_t \*r)" main/http_svc.c | grep -q "if (!tok_ok(r))" && sh tools/video/run_video_harness.sh main walk-token > "$SP/video_walktok.txt" 2>&1'
g "THE ELECTION WAITS FOR THE NETWORK (rc7; the rc6 bench: One made itself anchor 8 s after boot, before its Wi-Fi, and the fleet logged BAD TAG): no election off the network (60 s if never on it); a new conductor mints only after its claim has stood 3 s; one stepping down keeps its key until the anchor's keywrap; behaviour: video boot-net, boot-same, boot-cross" \
  'grep -q "#define ELECT_NET_WAIT_US 60000000LL" main/sync.c && grep -q "if (!kf_have() && nw0 - s_cond_since >= CLAIM_HOLD_US &&" main/sync.c && sh tools/video/run_video_harness.sh main boot-net boot-same boot-cross > "$SP/video_boot.txt" 2>&1'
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
  'python3 -I tools/gates/fleetkey_check.py > "$SP/fleetkey.txt" 2>&1 && grep -q "if ((tick % 3 == 1 || now_w) && kf_get(wk)) {" main/sync.c && sh tools/video/run_video_harness.sh main fresh-keys boot-same > "$SP/video_keys.txt" 2>&1'
g "THE REPEATS WAIT ASIDE (rc8; the rc7 audit's M-10): the NYE beacon's later copies wait beside the sender's ring, not at its head (every packet behind it went 80 ms late, every 5 s of the New Year's show); behaviour: video sender (a packet queued behind the beacon leaves at once; its three copies stay 40 ms apart)" \
  'grep -q "^static void rep_due(void)" main/sync.c && sh tools/video/run_video_harness.sh main sender > "$SP/video_sender8.txt" 2>&1'
g "THE ELECTION'S OTHER BRANCHES (rc8 tests of rc7's rule - the rc7 audit: untested): a panel never on the network elects after 60 s, not before, and mints 3 s later; 90 s off the network (a router reboot), no panel elects, and back on the fleet has the same anchor and key; behaviour: video boot-alone, router-off (fail on rc6)" \
  'sh tools/video/run_video_harness.sh main boot-alone router-off > "$SP/video_elect8.txt" 2>&1'
g "HANDS ON THE GLIDE (rc8 tests of rc7's glide - the rc7 audit: one replica, no inputs): two panels at walk speed 0.5, turns at 300 s and 900 s with inputs from both consoles inside each glide; a speed change and walk auto inside it - the camera still lands on the next window's start (no glide: 144 px); USER mode inside the second - until rc9 the glide stood down there (83.8 px), since rc9 it lands too (the curtain wins, below); strict on LAN and the fast path, and behind a DTIM AP a rollback through the glide; behaviour: walker GLIDE-LAN, GLIDE-FAST, GLIDE-DTIM (fail on rc6)" \
  'grep -q "static const input_t k_in_glide\[\] = {" tools/walker/driver.c && HX_ONLY=GLIDE sh tools/walker/run_walker_harness.sh main 10 > "$SP/glide8.txt" 2>&1 && [ "$(grep -c "^GLIDE-.* | PIXEL-PERFECT$" "$SP/glide8.txt")" = 3 ]'
g "A STALE ANNOUNCE COPY SAYS WHY (rc8; the rc7 audit's M-7: the rc7 bench logged one with no way to tell its cause): no shared clock, more than 2 s off ours, or not after the last copy - with the TSFs; behaviour: video peers (a copy sent twice from its panel's own address)" \
  'grep -q "typedef struct { int why; int64_t tsf, now, last; } ann_why_t;" main/sync.c && sh tools/video/run_video_harness.sh main peers > "$SP/video_peers8.txt" 2>&1'
# ---- 0.74.2-rc9: every fleet line signed; no udp packet changes a setting -
# (the owner: "make sure we sign all of the fleet commands and yes we
# absolutely should not let just any udp packet change settings"; and the
# curtain wins near the turn). Behavioural - each new check was run against
# rc8 (93bacd3) and failed there (the commit lists each failure), and each
# was proven against planted bugs
g "APPROVED PINS (rc9, B-3 and the exchange-key hole): an IDENT is pending until a person approves it ('keys approve', or the anchor's signed line); fleet lines run, and keywraps go and come, only for approved pins; an approved pin's exchange key changes only by a signed IDENT from its own key (rc8 replaced it from any IDENT carrying the pinned key - the forger then read the anchor's wraps, or had a member adopt its key); pending identities live in RAM (8; an IDENT flood wrote rc8's NVS); pins keyed by a hash of the name (B-8: rc8 cut long names to one shared key); rc8's pins kept as approved at the first rc9 boot and listed; behaviour: tools/pinstore (the real crypto_id.c: rules, migration, rollback copies, the 10/s verify budget - ASan + UBSan; ThreadSanitizer over IDENTs, approvals and lookups at once), video xpk-swap, tofu-name, keys, flood, long-names" \
  'grep -q "int r = whm_pin_ident(idr.name, idr.pk, idr.xpk, rbuf," main/sync.c && grep -q "            if (!whm_pin_get(c.from, ppk)) {" main/sync.c && grep -q "if (kf_have() && !from_anchor) continue;" main/sync.c && ! grep -q "whm_pinx_put\|whm_pin_put" main/sync.c && sh tools/pinstore/run.sh > "$SP/pinstore.txt" 2>&1 && grep -q "^PIN STORE TESTS: ALL PASS" "$SP/pinstore.txt" && sh tools/video/run_video_harness.sh main xpk-swap tofu-name keys flood long-names > "$SP/video_pins9.txt" 2>&1'
g "THE STATE PLANE SEALED, STRICT ONCE KEYED (rc9): a panel with the fleet key drops every unsealed state packet unless 'secure strict off' (mode auto by default, a new NVS key: rc8's grace is not carried over); the life edge, DJ and NYE packets - unsealed until rc9 - are sealed by their senders and checked; behaviour: video state-sealed (walk input, life edge, NYE, DJ: unsealed refused, sealed taken, the anchor's own NYE sealed), walker-in, hostile (an unsealed fragment drawn only after 'secure strict off')" \
  'grep -q "return s_sec_mode == 1 || (s_sec_mode == 0 && kf_have());" main/sync.c && grep -q "if (!seal_rx(rbuf, n, (int)sizeof(whm_nye_t), \"NYE\")) continue;" main/sync.c && grep -q "if (!seal_rx(rbuf, n, (int)sizeof(whm_djb_t), \"DJ\")) continue;" main/sync.c && sh tools/video/run_video_harness.sh main state-sealed walker-in hostile > "$SP/video_strict9.txt" 2>&1'
g "CLAIMS AND THE CLOCK FROM VERIFIED COPIES (rc9, B-4): a keyed panel elects from, and takes the wall and sky clock from, verified announce copies alone; a bare announce adds a name but changes nothing a verified copy spoke for, and never evicts one; and (an rc8 defect found writing it) a member takes an elected anchor's clock at all - rc8 compared the role byte whole, bit 7 included; behaviour: video claim-spoof (12 s of a forged anchor at prio 255: nothing moves), clock-spoof (the member's sky clock is the anchor's, and an hour-off forgery leaves it)" \
  'grep -q "int64_t seen = keyed ? s_peers\[i\].v_us : s_peers\[i\].last_us;" main/sync.c && grep -q "(p->role & 0x7F) != WHM_SYNC_CONDUCTOR) return;" main/sync.c && grep -q "if (!ver && kf_have()) return;         /\* (rc9, B-4): see note_peer \*/" main/sync.c && sh tools/video/run_video_harness.sh main claim-spoof clock-spoof > "$SP/video_claims9.txt" 2>&1'
g "THE FIRMWARE IS THE FLEET'S (rc9, B-16b): /fw serves an approved panel whose verified copy came from the asking address in the last 20 s, or the write token (rc9's ota sends it to fleet panels only); rc8 served the image - and the secrets compiled into it - to any LAN host; behaviour: video fw-auth (a stranger 401, a wrong token 401, the token 200, an rc8-style panel by address 200), fw-serve" \
  'grep -q "if (!whm_sync_peer_ok(peer_ip4(r)) && !tok_ok(r)) {" main/http_svc.c && grep -q "if (whm_sync_fleet_host(url) && whm_sync_http_token(tok, sizeof(tok))) {" main/ota.c && sh tools/video/run_video_harness.sh main fw-auth fw-serve > "$SP/video_fw9.txt" 2>&1'
g "THE WATCH'S BRIDGE SIGNS AND SEALS (rc9; the owner: the bridge signs and seals for an authorized app): over the paired link, the watch's walk input is sealed with the fleet key by its panel, its fleet line signed by its panel (the verbs its lines could always run), and nothing else it sends reaches the LAN; the sorting is sync.c's (whm_sync_tunnel_rx), where the harness drives it whole - in the BLE glue, a planted bug passing a walk input on unsealed went unseen; behaviour: video bridge" \
  'grep -q "        switch (whm_sync_tunnel_rx(m->payload, (int)m->len, c3.target," main/whlink_glue.c && grep -q "        return whm_sync_tunnel_state(p, len) ? WHM_TUN_SEALED : WHM_TUN_BADSIZE;" main/sync.c && grep -q "            c3.kind = 1;" main/whlink_glue.c && grep -q "            whm_sync_tunnel_line(c.target\[0\] ? c.target : NULL, c.line);" main/whlink_glue.c && sh tools/video/run_video_harness.sh main bridge > "$SP/video_bridge9.txt" 2>&1 && grep -q "ok    an IDENT, a 40 B walk input, a 100 B line: none sent on" "$SP/video_bridge9.txt"'
g "A NEW KEY ON DEMAND (rc9): 'secure rekey' and 'keys forget' on the anchor mint a new fleet key and wrap it at once to the approved panels it hears - the forgotten one keeps the old key, and its packets fail every tag; a member's is refused; the http token changes with it; behaviour: video rekey, keys" \
  'grep -q "^esp_err_t whm_sync_rekey(const char \*why)" main/sync.c && grep -q "whm_sync_rekey(\"keys forget\");" main/console.c && sh tools/video/run_video_harness.sh main rekey > "$SP/video_rekey9.txt" 2>&1'
g "THE CURTAIN WINS NEAR THE TURN (rc9; the owner's choice): the exit walks him off the glass whoever has him - USER mode, 10 s after any walk input, stood the curtain and the glide down until rc9 (on the glass at the turn; at walk speed 0.5 a 299.97 px jump); in the wind-down the user still steers; behaviour: walker CURTAIN (four USER cases: walk to the middle, stop, jump, walk to the middle inside the glide - offstage at every turn, the camera lands) and GLIDE (both turns land)" \
  'grep -q "        if (s_wkc.mode == 1 && cur != WK_CUR_EXIT) {" main/ui.c && grep -q "    if (s_wk_anchor < 0 || s_wks.kind || s_fw_hold)" main/ui.c && grep -q "USER mode into the turn, 8 panels" tools/walker/driver.c && HX_ONLY=CURTAIN sh tools/walker/run_walker_harness.sh main 10 > "$SP/curtain9.txt" 2>&1 && grep -q "^CURTAIN: HE IS OFFSTAGE AT EVERY TURN" "$SP/curtain9.txt" && [ "$(grep -c "^CURTAIN USER mode.*| PASS$" "$SP/curtain9.txt")" = 4 ]'
g "THE ANCHOR'S KEYS LINES LEAVE FROM A TASK OF THEIR OWN (rc9): a signed send needs 2.7 KB of stack, which the 4 KB console tasks have not to spare under 'keys'; the stack gate measures the new task" \
  'grep -q "(\"keys_tx_task\", " tools/gates/stackcheck.py && grep -q "keys_tell(1, nm, pk, NULL);" main/console.c'
g "A NAME ONLY PENDING MINTS NO KEY (rc9, found writing the bench): 'keys forget' on the anchor mints a new fleet key - and the fleet a new write token - only for an APPROVED pin; a name only heard never had the key (the first rc9 build rekeyed for any name forgotten, a stray pending one included); behaviour: video keys (a pending Stray forgotten: the key unchanged), pinstore forget (the store says pending or approved)" \
  'grep -q "        if (anchor && was == WHM_FORGOT_APPROVED && strcasecmp(nm, me)) {" main/console.c && grep -q "^int whm_pin_forget(const char \*name)" main/crypto_id.c && sh tools/video/run_video_harness.sh main keys > "$SP/video_forget9.txt" 2>&1 && grep -q "ok    .keys forget Stray. (only pending) on the anchor" "$SP/video_forget9.txt"'
g "THIS PANEL'S OWN KEY IS NO ONE'S APPROVAL (rc9): rc8 pinned every IDENT it heard, its own broadcast among them - each rc8 panel pinned its own name; the first rc9 boot keeps rc8's pins but not that one (its rc9 keys erased, rc8's copy left), and says so; behaviour: pinstore self-pin" \
  'grep -q "        if (ok && !memcmp(pn.pk, s_pk, 32)) {" main/crypto_id.c && sh tools/pinstore/run.sh > "$SP/pinstore_self9.txt" 2>&1 && grep -q "^--- self-pin" "$SP/pinstore_self9.txt" && ! sed -n "/^--- self-pin/,/^--- review-again/p" "$SP/pinstore_self9.txt" | grep -q FAIL'
g "ONE LINE FOR THE BENCH (rc9): 'status brief' prints one key=value line - version, uptime, why it last started, role, anchor, key, strict, pins, heap, the timeline, the link, what it shows - and 'sync status' ends on the trust line, unsigned count first: a fleet line's answer is the last line printed, so 'fleet status brief' and 'fleet sync status' bring every panel's back; behaviour: video unsigned (the anchor asks Two: its trust line comes back)" \
  'grep -q "    printf(\"brief: fw=%.16s up=%lld rst=%s role=%s anchor=%s key=%d \"" main/console.c && grep -q "\"status \[brief\]\"" main/console.c && grep -q "^void whm_ui_showing(char \*out, size_t n)" main/ui.c && grep -q "    printf(\"trust:  unsigned=%u not approved=%u bad signature=%u replay=%u \"" main/sync.c && sh tools/video/run_video_harness.sh main unsigned > "$SP/video_brief9.txt" 2>&1 && grep -q "ok    .fleet @Two sync status. on" "$SP/video_brief9.txt"'
g "THE BENCH RUN (rc9; the owner: design a bench run to exercise more of our code features): tools/bench/whm_bench.py drives the anchor on USB and the fleet over UDP and HTTP - its EdDSA (BLAKE2b) matches the firmware's Monocypher; tools/bench/test_bench.py runs it against a model of the fleet: clean, a lost answer, a laptop that hears nothing, the anchor elsewhere - no FAIL; 12 planted faults (unsigned lines run, replays run, an exchange key adopted unsigned, wraps to a pending name, a pending forget rekeying, a bare claim taken, an address moved, unsealed state taken, /fw open, the token over the fleet, pins lost in a reboot, a wrong version) - each caught by its own checks and no others; the real console class over a pty" \
  'python3 -I tools/bench/test_bench.py > "$SP/bench_tool9.txt" 2>&1 && grep -q "^BENCH TOOL TESTS: ALL PASS" "$SP/bench_tool9.txt" && grep -q "^VERSION = \"$(cat version.txt)\"" tools/bench/whm_bench.py'
# ---- 0.74.2-rc10: the home row balanced; the music screen as one display -
# (the owner: "Make the status indicators look balanced on the screen", and
# "allow the user to choose ... whether the music display text area is used
# as one big display or not" - "a music mode that uses the display as one
# big screen"). Behavioural - each check was run against rc9 (7b0a9a8) and
# failed there (81 of the simulator's checks; the commit lists them), and
# 30 bugs planted in rc10 were each caught
g "THE SCREEN SIMULATOR (rc10): tools/screens draws the home and music screens and the text line with the real ui.c and gfx5x7.c on the host - one process per panel, side by side on one fleet clock, against an oracle (the same code drawing the whole strip on one glass) - and runs console.c's own 'mp3' verb, extracted at build time; a frame that reaches anything outside ui.c it does not model fails" \
  'sh tools/screens/run_screens.sh main > "$SP/screens10.txt" 2>&1 && grep -q "^SCREENS: [0-9]* checks passed, 0 failed$" "$SP/screens10.txt"'
g "THE HOME ROW BALANCED (rc10): SD, RTC, IMU and T with 3 px of glass either side and 4, 3 and 3 px between them - even to the eye (C's open side and T's centred stem show it more than a straight stroke does); rc9's x left 8, 4 and 2 px and ran T's crossbar off the glass; each dot under the middle of its label; behaviour: screens HOME (8 checks)" \
  'grep -q "    health_dot(18, \"RTC\", rtc);" main/ui.c && grep -q "    health_dot(56, \"T\", env);" main/ui.c && [ "$(grep -c "^PASS HOME" "$SP/screens10.txt")" -ge 8 ] && ! grep -q "^FAIL HOME" "$SP/screens10.txt"'
g "THE MUSIC SCREEN AS ONE DISPLAY (rc10): 'mp3 span on' - in a fleet show the music text is one display across the strip 'wander' sets; 'mp3 layout wall' - one screen across it, the art on its first panel; every element a pure function of the frame's fleet-clock line and the show (its downbeat and position, now in whm_mp3_show_t), never the unit's own player; nothing drawn before the downbeat, or before the unit has the show's track open; solo, a strip of 1, no fleet clock: each panel its own, as span off; saved; 'mp3 status' says the look and why; behaviour: screens MUSIC (strips of 2, 3 and 5: the panels are the oracle at every phase of the scroll; the pace; the bar and the readout on the show's clock; late joiners; a lagging player; the pause; past the end) and CONSOLE" \
  'grep -q "^static __attribute__((noinline)) bool mus_span_get(mus_span_t \*sp)" main/ui.c && grep -q "    sp->draw = sh.here && (sp->run || !sh.active);" main/ui.c && grep -q "    o->here = cur >= 0 && cur < s_count && o->track\[0\] &&" main/mp3_player.c && grep -q "    if (!strcmp(v, \"span\")) {             /\* (rc10) \*/" main/console.c && [ "$(grep -c "^PASS MUSIC" "$SP/screens10.txt")" -ge 100 ] && [ "$(grep -c "^PASS CONSOLE" "$SP/screens10.txt")" -ge 12 ] && ! grep -q "^FAIL MUSIC\|^FAIL CONSOLE" "$SP/screens10.txt"'
g "A SCALE-2 BLOCK AT A SEAM (rc10, found writing the one display): gfx_char drew nothing of a block that started left of the glass - at scale 2, 'text --span' lost the column at x = 0 right of every seam it straddled (rc9 too); now the part on the glass is drawn; behaviour: screens TEXT (2 and 3 panels, scale 1 and 2, 200 scroll steps: the panels are the oracle)" \
  'grep -q "                if (px < 0) { pw += px; px = 0; }" main/gfx5x7.c && [ "$(grep -c "^PASS TEXT" "$SP/screens10.txt")" -ge 4 ] && ! grep -q "^FAIL TEXT" "$SP/screens10.txt"'
g "THE BENCH SETS EACH PANEL'S MUSIC LOOK AND PUTS IT BACK (rc10): F05-F10 read every panel's look, set span and the wall fleet-wide, check the one display in a show (--music) and restore each panel's own; in the model: span ignored, the look not put back, no one display in the show - each caught by its own check" \
  'grep -q "    def music_look(self):" tools/bench/whm_bench.py && grep -q "\"not-one-display\": {\"F08\"}" tools/bench/test_bench.py && grep -q "^BENCH TOOL TESTS: ALL PASS" "$SP/bench_tool9.txt" && grep -q "ok    not-one-display    FAIL F08" "$SP/bench_tool9.txt" && grep -q "ok    span-ignored       FAIL F06" "$SP/bench_tool9.txt" && grep -q "ok    layout-sticks      FAIL F10" "$SP/bench_tool9.txt"'
# ---- end 0.74.2-rc10 ------------------------------------------------------
# ---- 0.74.2-rc11: the help table whole; no setting read every frame; the
# virtual panel (the owner: "make sure we updated our help docs with the new
# commands"; "can we just build a simulator or emulator for the panels and
# their mcu?"). Behavioural - each was run against rc10 (0bc6e64) and failed
# there: help_check 42 words 'help' did not list; the smoke run read
# 'ntp_en' 1093 times (14 s on its screens)
g "THE HELP TABLE LISTS WHAT EACH VERB TAKES (rc11): every word a verb's handler compares its sub-command against - read from its source, the handlers in whm_media.c and ui.c too - is in its 'help' line, or is an alias or a retired word the check names with its reason, or one the source marks hidden; rc10's 'mp3' line had no layout, span, overlay, status, scan, dj or diag, 'ble' no enable, disable, feed or forget, 'text' no --speed (42 words)" \
  'python3 -I tools/gates/help_check.py . > "$SP/help11.txt" 2>&1 && grep -q "^help_check: every one of the [0-9]* words" "$SP/help11.txt"'
g "NO SETTING READ EVERY FRAME (rc11): timesync.c keeps ntp_en and the NTP interval in RAM - read once, changed only by its own setters (whm_timesync_enable, whm_timesync_set_interval); kept only when NVS answered (the value, or no such key): a read that failed otherwise is asked again, never kept until the next boot; rc10 asked the NVS broker for them on every frame of every info screen (the status bar twice, the home screen once more: 2 to 9 round trips a frame - a flash read and two task switches each); behaviour: the VIRTUAL PANEL gate's NVS budget" \
  'grep -q "^static volatile int8_t s_en_cache = -1;" main/timesync.c && grep -q "    s_en_cache = on ? 1 : 0;" main/timesync.c && grep -q "    s_ivl_cache = minutes;" main/timesync.c && grep -q "^    return e == ESP_OK || e == ESP_ERR_NVS_NOT_FOUND;" main/timesync.c && grep -q "^        if (cfg_answered(e)) s_en_cache = c;" main/timesync.c && grep -q "^    if (cfg_answered(e)) s_ivl_cache = ivl;" main/timesync.c'
g "A VIRTUAL PANEL (rc11): tools/vfleet builds the release's own main/*.c for this computer over a runtime that plays ESP-IDF and the board (FreeRTOS on threads, NVS on a file with IDF's semantics, the glass, the SD card, the clocks, IDF's own HTTP server and console) - one panel from a fresh flash boots through app_main; 'help', status, mem tasks, sysinfo, wifi, sd, tsf and keys answer as on the panel; the home, clock, net and auto screens draw; no NVS key is read more than the clock screen's 3-second refresh allows (rc10: ntp_en 1093 times); 'ntp off|on' and 'ntp interval' change what 'ntp' says; no crash; it powers off clean; then it boots again with NTP off and 45 minutes saved and the first read of each failing (VFLEET_NVS_FAIL): 'ntp' still comes to say disabled and 45 min" \
  'python3 -I tools/vfleet/smoke.py > "$SP/vsmoke11.txt" 2>&1 && grep -q "^vsmoke: PASS" "$SP/vsmoke11.txt"'
# ---- end 0.74.2-rc11 ------------------------------------------------------
# ---- 0.74.2-rc12: the higher prio is the anchor; a timestamped line is one
# write; the main task's stack measured (the owner: "Lets fix the issues we
# found in rc12 please" - the virtual fleet's findings at rc11). Behavioural
# - each was run against rc11 (f8daf87) and failed there: video elect-prio
# (Three the anchor, as on the virtual fleet), elect-prio-late, prio-takeover,
# prio-relay and prio-netdrop (no member ever took over); lts_test (nbf 2,508
# lines of 15,000 split, lbf 907 - '[ts] brief: ...', the D27 shape);
# lts_check (86 two-write calls). prio-equal, prio-pin and prio-keyless pass
# on rc11 (it never takes over): they guard the takeover against taking too
# much - planted in rc12, 9 of 9 election faults caught, 8 of 8 lts_check
g "THE HIGHER PRIO IS THE ANCHOR (rc12; the virtual fleet at rc11: powered up together, Three was the anchor in every run - its name hashed to the shortest wait - though One had been made it with 'sync anchor', prio 200; and no member ever took over a live anchor, whatever its prio): the election's wait falls 20 ms for each step of prio (3 s + 20 ms a step below 255 + up to 2 s from the name); a member whose prio is above the live anchor's, holding the fleet key, on the network and not pinned to it by 'sync follow', claims after 10 s + 20 ms a step below 255, on the fleet's own key, and the anchor steps down; equal prios keep their anchor; the pin is 'sync follow's alone (rc11 read the anchor a member followed as its pin - a taker would step down for the anchor it took over from); behaviour: video elect-prio, elect-prio-late, prio-takeover, prio-relay, prio-netdrop, prio-equal, prio-pin, prio-keyless (the harness console runs the tree's own cmd_sync)" \
  'grep -q "        if (s_prio > bp && net && kf_have() && !pinned) {" main/sync.c && grep -q "^#define PREEMPT_HOLD_US 10000000LL" main/sync.c && grep -q "        s_promote_at = now + 3000000LL + (int64_t)(255 - s_prio) \* 20000LL" main/sync.c && grep -q "        bool a_pin = strncmp(an, s_pin_name, 16) == 0;" main/sync.c && grep -q "(\"sync\", False)" tools/video/extract_cmd.py && sh tools/video/run_video_harness.sh main elect-prio elect-prio-late prio-takeover prio-relay prio-netdrop prio-equal prio-pin prio-keyless > "$SP/video_elect12.txt" 2>&1'
g "A TIMESTAMPED LINE IS ONE WRITE (rc12; the virtual fleet's bench at rc11 failed D27 once in four runs: a member's fleet result printed its time, One's own 'status brief' landed after it - '[ts] brief: ...' - and the bench, reading ^brief:, saw none): whm_ltsf writes the stamp and the line holding the task's stdout (flockfile), whm_lts_begin/_end a line in pieces; no whm_lts() is left; every whm_ltsf format ends the line; a begin/end region holds only printf and say_held, ends the line and closes in its block; behaviour: tools/gates/lts_test.sh (the tree's own functions, five threads on one console stream, unbuffered with a yield after every piece and line-buffered: 15,000 lines whole, twice)" \
  'python3 -I tools/gates/lts_check.py . > "$SP/lts12.txt" 2>&1 && sh tools/gates/lts_test.sh > "$SP/lts12_test.txt" 2>&1 && grep -q "^LTS TESTS: ALL PASS" "$SP/lts12_test.txt"'
# ---- end 0.74.2-rc12 ------------------------------------------------------
# ---- 0.74.2-rc13: a panel without the key waits for its fleet's (the owner:
# "fix approved" - the split found on the virtual fleet at rc12). Behavioural
# - each was run against rc12 (4167faa) and failed there: video keyless-join
# (One minted a second key - 658 samples of two anchors on two keys),
# keyless-anchor (701), key-settle (2 members counted down as they took the
# key). Planted in rc13, 6 of 7 caught; not caught, as expected: the mint's
# own check (a belt - the step-down runs first in the same tick). rc7's
# ELECTION WAITS FOR THE NETWORK gate reads the mint's line as rc13 wrote
# it (the claim's 3 s hold is in it still)
g "A PANEL WITHOUT THE KEY WAITS FOR ITS FLEET'S (rc13; the virtual fleet at rc12: an anchor that rebooted alone, back without the key, minted one of its own while its members elected on theirs - two anchors, two keys, once in 11 reboots; rc11 had the same race): a panel without the fleet key that hears verified copies from approved panels neither claims, nor keeps a claim, nor mints - 30 s at most - until its fleet's anchor wraps it the key; an anchor on the network mints only once it has listened there 6 s; a member's first 2 s with a new key elect no one (each said 'no anchor heard' as it took the key); behaviour: video keyless-join, keyless-anchor, key-settle; the reboot itself: vfleet.py reboot" \
  'grep -q "^#define KWAIT_MAX_US    30000000LL" main/sync.c && grep -q "                if (whm_pin_approved(kn)) s_keyed_heard_ms = ms_now();" main/sync.c && grep -q "^    if (kf_have() && key_settling())" main/sync.c && grep -q "^#define MINT_LISTEN_US   6000000LL" main/sync.c && sh tools/video/run_video_harness.sh main keyless-join keyless-anchor key-settle > "$SP/video_kwait13.txt" 2>&1'
# ---- end 0.74.2-rc13 ------------------------------------------------------
# ---- 0.75.0-rc1 (the owner, 13:48: "Lets cut 0.75.0 on this next release
# cycle"): what the rc13 bench found, and the input lag. Behavioural - each
# run against rc13 (e698c27) and failed there:
# - every answer goes twice (13:18, "rc14 changes are approved" - Two's
#   answer to the first 'fleet status brief' after One's reboot never
#   came): video answer-twice - rc13, each answer one copy; with the first
#   answer's unicast copy given up, Three's answer never printed (1 of 2).
#   Its 'none waits' check passes on rc13 by design: it guards the ring
#   against a second copy that would hold the exec task. Planted, 7 of 7
#   caught: the second copy inline (a nap on the exec task: the fourth of
#   four lines due together ran +93 ms late), no flush in the loop, a new
#   number on the copy, no gap, the receive task's copy once, the sender's
#   filter gone (printed twice), rc13's send. The reboot path (both
#   copies, then whatever waits, before 'reboot' or 'ota' restarts the
#   panel) has no harness: structural here, and the virtual fleet's
#   'fleet @Two reboot';
# - an input takes the next frame (13:35, "use our rollback implementation
#   to reduce input lag ... 33ms instead of 25ms is fine"): the walker
#   harness now draws each frame 8 ms before its line, as a panel does
#   (until 0.75.0 just after it - 8 ms more for an input to reach the other
#   panel than a panel gives it), types each input at any phase in the
#   frame, and times 'walk lat' as a panel does - with rc13's stamp it
#   measures what the rc13 bench did (medians 35-73 ms a run; the bench
#   44-57). INPUTLAT-FAST, 600 inputs from one panel: rc13, median 49.7
#   ms, max 73.4 - NOT ONE FRAME; 0.75.0, 27.3 and 50.6, the sender never
#   re-running its own input (WK_INPUT_LEAD_US past the draw-ahead, a
#   static assert), the other panel healed within STRICT_HEAL_US (100 ms)
#   of the one input it heard after drawing its step;
# - 'walk speed' says the speed asked for (13:35, "the rest of your
#   proposed fixes are approved" - rc13 said "slewing to 1.00x" for 1.5):
#   the bench's E13 and its model's planted fault speed-says-old;
# - the event task's stack (13:48, "A15 task stack change approved"): 2304
#   B left 356 B never used on the panels (the bench's A15) - 2816 B;
# - the Matrix palette, one time a frame (the owner: "Include the fix"): with
#   frames drawn ahead the DIRECT gate's Matrix run came out one frame of
#   844 px apart - on rc13's firmware too: the palette read the wall clock
#   pixel by pixel as the frame drew, and turned its mode mid-draw. A new
#   run, MATRIX-LAN, cross-renders every frame through the whole show (on,
#   its text, the colour wipe, off): rc13, 30 of 3600 frames apart (853 px
#   at most); 0.75.0, none. Planted, 6 of 8 caught: the pixel's, the
#   shimmer's and the overlay's wall clock, no frame line, no turns, rc13's
#   clock; not caught: the wall clock read at the frame's start alone (the
#   turns' check, the wipe's stamp) - there the two panels' moments are
#   0.1-0.3 ms apart, and no step of the show fell between them.
g "EVERY ANSWER GOES TWICE (0.75.0; the rc13 bench: Two's answer to the first 'fleet status brief' after One's reboot never reached One, though Two ran the next line and answered it): a panel's answer to another panel's fleet line goes twice, the same bytes 30 ms apart, each copy with tx_dgram's ENOMEM back-off; the sender's filter (rc6) prints the first copy that comes; the second copy waits in a ring the exec task's loop sends, so a line due behind an answered one is not held back; a line that reboots the panel sends both, and whatever waits, before it goes; the receive task's 'dropped' answer goes twice at once; behaviour: video answer-twice, dropped, media-pull" \
  'grep -q "^#define FRES_AGAIN_US 30000" main/sync.c && grep -q "^        fres_again_flush(false);       /\* (0.75.0) answers. second copies \*/" main/sync.c && grep -q "^    fres_again_flush(true);" main/sync.c && grep -q "^    fres_send(c, s_exec_origin, s_fres_line, rc, FRES_NAP);" main/sync.c && grep -q "^            if (dup7) continue;" main/sync.c && sh tools/video/run_video_harness.sh main answer-twice dropped media-pull > "$SP/video_fres14.txt" 2>&1'
g "AN INPUT TAKES THE NEXT FRAME (0.75.0; the owner relaxed the law to 33 ms - one frame - for an input typed at a panel, the rollback healing a panel that hears it after drawing its step): an input from a panel's console, /walk, a pad or the watch is stamped for the first step that starts 10 ms after it (the frame is drawn 8 ms ahead); a fleet line keeps 1-2 steps after its deadline; the walker harness draws 8 ms ahead as the panels do; its 600 inputs (INPUTLAT-FAST) keep a median walk lat of 33 ms and none above 52, and the panel that took each never re-runs it; a strict run heals within 100 ms of an input; the panel keeps the last 64 inputs' walk lat and the bench's E10 times 66 (a median over six missed 33 ms one run in four by chance), its model's slow-input failing E10 alone; behaviour: INPUTLAT and the strict input runs - the fast path, a plain LAN, by three, the glide" \
  'grep -q "^#define WK_INPUT_LEAD_US 10000LL" main/ui.c && grep -q "^        lead = WK_INPUT_LEAD_US;            /\* (0.75.0) typed here: the" main/ui.c && grep -q "^    int64_t lead = WK_TICK_US + 1;          /\* a fleet line: 1-2 steps \*/" main/ui.c && grep -q "^_Static_assert(WK_INPUT_LEAD_US >= UI_AHEAD_US + 1000," main/ui.c && grep -q "^#define UI_AHEAD_US 8000LL" main/ui.c && grep -q "^#define HX_AHEAD_US 8000LL" tools/walker/driver.c && grep -q "^#define HX_INPUT_LAW_MS 33.0" tools/walker/driver.c && grep -q "^#define STRICT_HEAL_US 100000" tools/walker/driver.c && for s in INPUTLAT INPUT-FAST LAN-INPUT RACE-FAST SPEEDS-FAST THREE-FAST GLIDE-FAST; do HX_ONLY=$s sh tools/walker/run_walker_harness.sh main 400; done > "$SP/input75.txt" 2>&1 && [ "$(grep -c " | walk lat n=.* | PIXEL-PERFECT$" "$SP/input75.txt")" = 7 ] && grep -q "^INPUTLAT-FAST seed 1 .* walk lat n=600 .*(ONE FRAME: A never re-ran its own input) | PIXEL-PERFECT$" "$SP/input75.txt" && ! grep -q "NOT PIXEL-PERFECT" "$SP/input75.txt" && grep -q "^#define WHM_LAT_N 64" main/sync.c && grep -q "ok    slow-input         FAIL E10" "$SP/bench_tool9.txt"'
g "WALK SPEED SAYS THE SPEED ASKED FOR (0.75.0; rc13 printed the target before the change applied at its step: \"slewing to 1.00x\" for 1.5): the clamped speed asked for, the tip only at the panel's own console; the bench's E13 checks every panel's answer, and its model's planted fault (speed-says-old) fails E13 alone" \
  'grep -q "^        printf(\"walk: slewing to %.2fx%s\\\\n\", v, whm_sync_exec_at() > 0 ? \"\"" main/console.c && grep -q "\"speed-says-old\": {\"E13\"}," tools/bench/test_bench.py && grep -q "^BENCH TOOL TESTS: ALL PASS" "$SP/bench_tool9.txt" && grep -q "ok    speed-says-old     FAIL E13" "$SP/bench_tool9.txt"'
g "THE EVENT TASK'S STACK (0.75.0; the rc13 bench's A15: the default event loop's task - the Wi-Fi and IP handlers - left 356 B of 2304 never used): 2816 B, in sdkconfig, sdkconfig.defaults and the build's own config" \
  'grep -q "^CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE=2816$" sdkconfig && grep -q "^CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE=2816$" sdkconfig.defaults && grep -q "^#define CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE 2816$" build/config/sdkconfig.h'
g "THE MATRIX PALETTE, ONE TIME A FRAME (0.75.0; drawn ahead as the panels draw, the walker harness found its glass apart between two panels - rc13 too): every pixel of a frame reads the frame's own line, and its turns (on, its text, the colour wipe, off) happen at the frame's start; behaviour: MATRIX-LAN, the whole show cross-rendered on every frame, and the DIRECT gate's Matrix run" \
  'grep -q "^static int64_t mx_frame(void) { return s_mx_ft ? s_mx_ft : mx_now(); }" main/ui.c && grep -q "^    s_mx_ft = t;                       /\* (0.75.0) the palette.s clock \*/" main/ui.c && grep -q "^    mx_turns();                        /\* ... and its turns, here \*/" main/ui.c && ! grep -q "int64_t mt = mx_now() - s_mx_t0" main/ui.c && grep -q "^DIRECT FIELD-LAN + Matrix palette: .* the same glass$" "$SP/direct.txt" && HX_ONLY=MATRIX sh tools/walker/run_walker_harness.sh main 400 > "$SP/matrix75.txt" 2>&1 && grep -q "^MATRIX-LAN .* glass 0/3600 differ .* the palette.s modes drawn 0x1f/0x1f, last 0/0 .* | PIXEL-PERFECT$" "$SP/matrix75.txt"'
# ---- end 0.75.0-rc1 -------------------------------------------------------
# ---- 0.76.0-rc1: the fireplace (the owner: "Can we add this as a pattern
# ... Naomi Most's fireplace"; "So I think Naomi's server is the way to go.
# Can we also support a mode where multiple streams are shown on multiple
# panels? Or one where we rotate through all the live torrents"; "approved.
# please implement. be thorough and meticulous"; "i would like our
# simulations to be pixel perfect"). 'pattern fire': her furnace on the
# panels, fed by her server's /api/torrents (the pull request offered to
# her - tools/fire/naomi/srv-api-torrents) through one panel and the fleet
# beacon (type 34) to the rest. The checks run main/fire_core.c unchanged
# on this computer (tools/fire/fire_host.c), her own furnace.js in node,
# her own server over a stand-in Transmission, and the virtual fleet.
# The live series (tools/fire/series) come from the owner's Transmission,
# names replaced, sizes rounded, the progress of the two-torrent run
# rebuilt from its rates (it reported none) - tools/fire/series/README.md.
FB="$SP/fire"; mkdir -p "$FB"
g "THE FIRE BUILDS ON THIS COMPUTER (0.76.0): fire_core.c - the model and the picture, no ESP-IDF - with the harness, at -O2 with fp-contract off as the panels build main, warnings as errors; and again with FIRE_REF (the plain path every fast path is checked against)" \
  'cc -std=gnu11 -O2 -ffp-contract=off -Wall -Wextra -Werror -Imain -o "$FB/fire_host" tools/fire/fire_host.c main/fire_core.c main/gfx5x7.c -lm && cc -std=gnu11 -O2 -ffp-contract=off -Wall -Wextra -Werror -DFIRE_REF -Imain -o "$FB/fire_host_ref" tools/fire/fire_host.c main/fire_core.c main/gfx5x7.c -lm'
g "ONE FIRE ACROSS THE STRIP (0.76.0): each panel draws only its 64 columns, yet its slice is the whole strip drawn at once - strips of 1 to 4, every setting (one/each, span, frame, names, rotate off/7/20), off the frame grid; her seven demo scenarios and the three live series; behaviour: fire_host seams (none apart)" \
  '"$FB/fire_host" seams demo 4 0 120 4 > "$FB/seams_demo.txt" 2>&1 && grep -q "slices apart 0$" "$FB/seams_demo.txt" && for s in one two three; do "$FB/fire_host" seams series:tools/fire/series/$s 4 0 134 2 > "$FB/seams_$s.txt" 2>&1 && grep -q "slices apart 0$" "$FB/seams_$s.txt" || exit 1; done'
g "THE SAME SNAPSHOTS DRAW THE SAME FIRE (0.76.0): two panels - one hears every beacon, the other loses 30% of them (both copies), hears some twice, some late, some out of order: wherever it holds what the first holds its glass is the first's, pixel for pixel; and a panel that joins late draws the first's glass within 11 s (with no loss); the demo and the live series, each and one, rotating; behaviour: fire_host same" \
  'for sc in demo series:tools/fire/series/two series:tools/fire/series/three; do for o in each one "each rot=7"; do "$FB/fire_host" same $sc 3 400 134 0.3 -1 $o > "$FB/same.txt" 2>&1 && grep -q "glass apart 0;" "$FB/same.txt" && "$FB/fire_host" same $sc 3 400 134 0 45 $o > "$FB/join.txt" 2>&1 && grep -q "apart after 11 s 0$" "$FB/join.txt" || exit 1; done; done'
g "THE DEMO IS THE SAME LATE (0.76.0): her scenarios, made up on every panel from the fleet clock, come out the same whether a panel has run them since boot or starts them now (its memo afresh); behaviour: fire_host memo" \
  '"$FB/fire_host" memo 5000 400 > "$FB/memo.txt" 2>&1 && grep -q ": 0 differ$" "$FB/memo.txt"'
g "THE FAST PATHS DRAW THE PLAIN PICTURE (0.76.0): every frame of the demo and the live series, each and one, drawn by the panels' build and by FIRE_REF's plain path - the same pixels" \
  'for sc in demo series:tools/fire/series/three; do for o in each one; do rm -rf "$FB/ab1" "$FB/ab2"; mkdir -p "$FB/ab1" "$FB/ab2"; "$FB/fire_host" render "$FB/ab1" $sc 3 30 60 6 $o > /dev/null && "$FB/fire_host_ref" render "$FB/ab2" $sc 3 30 60 6 $o > /dev/null && diff -rq "$FB/ab1" "$FB/ab2" > /dev/null || exit 1; done; done'
g "THE FLAMES ARE HERS (0.76.0): her own furnace.js (tools/fire/naomi, unmodified) draws 16,380 cases - vigor, peers, progress, width and frame swept - on a recording canvas the size of a panel's furnace; fire_core.c draws the same numbers; every flame and coal cell compared: the coal identical, a flame cell apart only where a value sits within float precision of a palette step (her doubles, our floats); behaviour: tools/fire/fidelity.mjs | fire_host fidelity" \
  'node tools/fire/fidelity.mjs 2> "$FB/fid_js.txt" | "$FB/fire_host" fidelity > "$FB/fidelity.txt" 2>&1'
g "THE PARSER TAKES ANYTHING (0.76.0): fire_parse reads what the network says - her answers and hand-made edge cases, mutated (bytes and bits flipped, tokens dropped in, ranges cut, doubled, spliced, cut short), 2 million inputs each in a buffer exactly its length, then the source step over the rows and a frame now and then - under AddressSanitizer and UndefinedBehaviorSanitizer: nothing found, every row sane (the count in range, names NUL-ended printable ASCII, progress 0-1, rates not negative); behaviour: tools/fire/fuzz_parse.c" \
  'cc -std=gnu11 -O1 -g -fno-omit-frame-pointer -ffp-contract=off -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all -Wall -Wextra -Werror -Imain -o "$FB/fuzz_parse" tools/fire/fuzz_parse.c main/fire_core.c main/gfx5x7.c -lm && "$FB/fuzz_parse" 2000000 tools/fire/series/one/t-030.json tools/fire/series/two/t-060.json tools/fire/series/three/t-100.json > "$FB/fuzz.txt" 2>&1 && grep -q "; problems 0$" "$FB/fuzz.txt"'
g "HER SERVER, EVERY TORRENT AT ONCE (0.76.0; the pull request offered to her, tools/fire/naomi/srv-api-torrents): /api/torrents over a stand-in Transmission (the session-id handshake, Basic auth) - every field, ?active and its bad values, the smoothing once a fetch, one torrent-get a second however many ask, a daemon 2 s slow answering four requests with one call in 2 s (the cache counted from the answer: rc1 found it counted from the request - four calls, 8 s - on the owner's busy Transmission), the daemon down and back, a torrent removed; and /api/progress word for word as her original server; behaviour: tools/fire/test_api_torrents.py" \
  'python3 -I tools/fire/test_api_torrents.py tools/fire/naomi/srv-api-torrents tools/fire/fake_transmission.py tools/fire/naomi/srv-758f0c0 > "$FB/api.txt" 2>&1 && grep -q "^API-TORRENTS: ALL PASS" "$FB/api.txt"'
g "A PATTERN, NOT A SCREEN (0.76.0; the owner: reached through the pattern command): P_FIRE is named fire, drawn ahead of its line on the fleet clock as the walker is, and appears nowhere in the screens' rotation or the cycle tour; the beacon (type 34) is taken once, sealed and size-exact, and never from this panel's own name; the poller waits 7 s for her server (a busy Transmission answered 6.6 s late on the owner's), embers after 20 s with no answer, a source counted as polling for 12 s; Naomi's MIT notice whole in fire_core.c" 'python3 -I - <<PY
import re, sys
ui = open("main/ui.c").read()
fire = open("main/fire.c").read()
core = open("main/fire_core.c").read()
sync = open("main/sync.c").read()
ok = '"'"'"media", "fire"};'"'"' in ui and "whm_fire_frame(tf, s_fw_tsf, fi, fn);" in ui
scr = ui[ui.index("static const char *k_scr_names[SCR_COUNT]"):]
scr = scr[:scr.index("};")]
ok = ok and "fire" not in scr and "P_FIRE" not in ui[ui.index("if (cycle_stage < 8) {"):ui.index("if (cycle_stage < 8) {") + 2000]
ok = ok and sync.count("if (rbuf[5] == 34) {") == 1 and "seal_rx(rbuf, n, (int)sizeof(fire_wire_t), \"fire\")" in sync
ok = ok and "strncmp((const char *)rbuf + offsetof(fire_wire_t, from), me34, 16) != 0" in sync
ok = ok and "#define HTTP_WAIT_MS 7000" in fire and "#define STALE_US 20000000LL" in fire and "#define FRESH_US 12000000LL" in fire
ok = ok and "Permission is hereby granted, free of charge" in core and "Naomi Most" in core
sys.exit(0 if ok else 1)
PY'
if sudo -n true 2> /dev/null; then
g "THE FIRE, END TO END (0.76.0): three virtual panels running this release, her patched server over the stand-in Transmission (five torrents, three live): One polls, the others follow - the same snapshots on every panel; each, one across the strip, rotation; a second source defers; Transmission down: the fire holds 15 s, embers by 25 s, back; her server gone: embers; her original server: /api/progress, one torrent; hers again: /api/torrents after its minute; the demo; Transmission answering 5 s late for 30 s: the fire holds on every panel; no crash; behaviour: tools/vfleet/vfleet.py fire" \
  'sudo -n python3 tools/vfleet/vfleet.py fire > "$FB/vfire.txt" 2>&1 && grep -q " - ALL PASS$" "$FB/vfire.txt"'
else
echo "SKIP  THE FIRE, END TO END (0.76.0): the virtual fleet needs root for its network namespace - run 'sudo python3 tools/vfleet/vfleet.py fire'"
fi
# ---- end 0.76.0-rc1 -------------------------------------------------------
# ---- 0.76.0-rc2: the fire cheaper, the same picture (the owner: "approved
# try to cut the expensive parts but remain identical on the draw"). The
# body drawn once and copied, each spark's and puff's spawn worked out once
# per slot rather than every frame, floor and ceil without libm; the fire
# drawn 10 ms ahead of its line (rc1: 8 - its frame took 9-12 ms in 'fire
# one' on the bench); 'fire time' says where a frame goes; the source's
# numbering goes on across a restart. golden.c draws rc1's own fire_core.c
# (from the history, its names prefixed) against this one, frame for frame;
# it was proven on planted faults - each part of the caches' keys dropped,
# the smoke's window one column short, the ring walk off by one - each
# found apart (the AUDIT's rc2 section).
if git cat-file -e 46d8c59:main/fire_core.c 2> /dev/null; then
g "THE DRAW IS rc1's (0.76.0-rc2; the owner: remain identical on the draw): rc1's fire_core.c from the history (46d8c59) built beside this one, its names prefixed rc1_, at -O2 with fp-contract off; every frame drawn both ways from the same snapshots - a panel's life (60 Hz, a beacon a second, every scene, mode and setting, strips of 1 and 3, each panel), the harness's way (every panel in turn, the whole strip), the clock jumping, beacons lost, late and doubled, a source restarting, another at the same moments or the same numbers at other moments, a source silent past the ratchet's 20 s: not one byte apart; behaviour: tools/fire/golden.c" \
  'R1="$FB/rc1" && rm -rf "$R1" && mkdir -p "$R1" && git show 46d8c59:main/fire_core.c > "$R1/fire_core.c" && git show 46d8c59:main/fire_core.h > "$R1/fire_core.h" && DEFS=$(grep -oE "\bfire_[a-z0-9_]+[[:space:]]*\(" "$R1/fire_core.h" | sed "s/[ (]//g" | sort -u | sed "s/.*/-D&=rc1_&/") && cc -std=gnu11 -O2 -ffp-contract=off -c -I"$R1" $DEFS -o "$R1/fire_core_rc1.o" "$R1/fire_core.c" && cc -std=gnu11 -O2 -ffp-contract=off -Wall -Wextra -Werror -Imain -o "$R1/golden" tools/fire/golden.c main/fire_core.c main/gfx5x7.c "$R1/fire_core_rc1.o" -lm && "$R1/golden" 8 1 > "$R1/golden.txt" 2>&1 && grep -q ": 0 apart$" "$R1/golden.txt"'
else
echo "SKIP  THE DRAW IS rc1's (0.76.0-rc2): needs the repository's history (46d8c59: rc1's fire_core.c)"
fi
g "THE FIRE'S LEAD (0.76.0-rc2): its frame starts 10 ms ahead of its line (the walker's 8), both leaving the 5.5 ms splice hold and 1 ms before the next line (asserted); the flip's wait takes the lead its frame wait used, so a 10 ms lead is not taken for a jumped clock" \
  'grep -q "^#define FIRE_AHEAD_US 10000LL" main/ui.c && grep -q "int64_t tf = ui_frame_wait_ex(1, FIRE_AHEAD_US);" main/ui.c && grep -q "^_Static_assert(FIRE_AHEAD_US + UI_SPLICE_HOLD_US + 1000 <= FRAME_US," main/ui.c && grep -q "^_Static_assert(UI_AHEAD_US + UI_SPLICE_HOLD_US + 1000 <= FRAME_US," main/ui.c && grep -q "int64_t rel = esp_timer_get_time() + UI_SPLICE_HOLD_US;" main/ui.c && grep -q "if (left > s_fw_ahead + 1000) { s_ln_lost++; return; }  /\* jumped \*/" main/ui.c && [ "$(grep -c "s_fw_ahead = ahead;" main/ui.c)" = 2 ] && ! grep -q "UI_AHEAD_US + 1000) { s_ln_lost" main/ui.c'
g "WHERE A FRAME GOES, AND THE NUMBERING (0.76.0-rc2): fire_core times its stages on a clock the panel gives it (none on this computer: the pixels untouched); 'fire time' prints each stage's mean and worst in one line under the fleet answer's 159 characters, a setting starting the window afresh; the source keeps its snapshot numbers across a restart (rc1 began again at 1: the bench read seq=20-8); behaviour: the virtual fleet's F12, F13" \
  'grep -q "fire_core_clock(esp_timer_get_time);" main/fire.c && grep -q "if (!strcmp(v, \"time\")) { say_time(); return 0; }" main/fire.c && grep -q "fire \[status|brief|settings|time|" main/console.c && grep -q "    out->seq = (src->last.seq ? src->last.seq : src->seq0) + 1;" main/fire_core.c && grep -q "uint32_t sq = s_srcst.last.seq ? s_srcst.last.seq : s_srcst.seq0;" main/fire.c && grep -q "        s_srcst.seq0 = sq;" main/fire.c && grep -q "fire time: n=%u ms all %.1f/%.1f" main/fire.c'
# (rc2) THE FIRST CAST ON THE PANELS (the owner, 20:14: "our one and three
# units crashed during the video playback"): One and Three panicked within
# 20 s of a cast, again and again - LoadProhibited in
# xTaskRemoveFromEventList under the Wi-Fi API's mutex, from lv_put. 0.74.1
# read the TSF inside the live lane's critical section; a task may not
# take a mutex there. The host model stubbed the read without its mutex,
# so it never saw it: the video harness and the virtual panel now refuse
# a TSF read inside a critical section, and crit_check reads every one.
# Proven on 0.74.1's whm_media.c (0102614): crit_check names the TSF read;
# the harness aborts four e2e scenarios (task One/httpd) - the AUDIT.
g "THE CLOCK OUTSIDE THE LOCK (0.76.0-rc2; One and Three panicked in the first cast on the panels): the live lane reads the TSF and this panel's name before its critical section, never in it; nothing in any of the firmware's critical sections may block (crit_check reads all of them); the video harness and the virtual panel end a panel that reads the TSF inside one; behaviour: VIDEO (every scenario, the fix in), and crit_check on 0.74.1's lane fails" \
  'python3 -I tools/gates/crit_check.py main/*.c > "$SP/crit.txt" 2>&1 && grep -q "    const int64_t tnow = whm_wifi_tsf_now();" main/whm_media.c && grep -q "        if (grid_ceil(s->due) < tnow) {" main/whm_media.c && grep -q "    const bool local = !strncmp(from, whm_sync_node_name(), 16);" main/whm_media.c && grep -q "hv_may_block(\"the TSF read" tools/video/stubs.c && grep -q "vf_may_block(\"the TSF read" tools/vfleet/rt/vf_net.c && git show 0102614:main/whm_media.c > "$SP/media_0741.c" 2> /dev/null && ! python3 -I tools/gates/crit_check.py "$SP/media_0741.c" > "$SP/crit_old.txt" 2>&1 && grep -q "whm_wifi_tsf_now() inside a critical section" "$SP/crit_old.txt"'
g "THE /live PAGE (0.76.0-rc2; the owner: a stop button and never a start button; choose the crop): k_live_page in http_svc.c is main/live_page.html, written by tools/video/live_page_gen.py - a source is previewed, then Start and Stop casting; the crop and zoom chosen over it (Fill, Fit, a drag, the wheel or a pinch, the slider), 1 to 4 panels or any W x H; the strip shown as it hangs; behaviour: VIDEO PAGE" \
  'python3 -I tools/video/live_page_gen.py --check > "$SP/livegen.txt" 2>&1'
# ---- end 0.76.0-rc2 -------------------------------------------------------
# ---- 0.76.0-rc3: the frame rate and the colour (the owner, 21:59: "we are
# only getting 2fps why?", "the panels two and three sometimes lose our
# display feed too"; 22:05: "the higher quality side of things (90)", "our
# color fidelity on our panels is only ok"). rc2 sent RLE (~4 B a pixel of
# video, 48 KB a frame for three panels) and fanned each frame out before
# it replied: ~410 ms on the bench's air, the frame rate, and the 400 ms
# due budget overrun - the other panels dropped frames late. rc3: JPEG
# frames (quality 90, 4:4:4), decoded by the panels; the fan-out on a task
# of its own; ordered dither below the panels' 7-bit step.
# Proven on 0.76.0-rc2 (dd34a13): the video harness's bench-air fails there
# (RLE, 2.4 fps taken, Two and Three 16% - the owner's numbers); the JPEG,
# colour and PSRAM-stack gates have no rc2 code to run (no decoder, no
# dither, no sender task) - the last is proven by --plant (one planted
# direct NVS call: it fails, naming it).
g "THE PANELS DECODE JPEG (0.76.0-rc3): main/whm_jpeg.c - baseline, 1 or 3 components, 4:4:4/4:2:2/4:2:0, restarts - decodes every window the panels crop the same bytes as libjpeg-turbo for 4:4:4 and greyscale (sizes 1x1 to 512x64, quality 10-100, restart intervals), bounded for subsampled chroma; refuses progressive and CMYK at the door; 300,000 mutated frames under ASan and UBSan; and the page's encoder (tools/video/jpeg_enc.c) writes libjpeg-turbo's bytes (quality 1-100, noise, saturated, flat); behaviour: tools/video/jpeg_test.py" \
  '"$PYW" -I tools/video/jpeg_test.py > "$SP/jpeg.txt" 2>&1 && grep -q "^JPEG: ALL PASS" "$SP/jpeg.txt"'
g "THE DARK END OF THE COLOUR (0.76.0-rc3): main/whm_color.c holds the panel driver's own CIE 1931 table at 7 bits (the build's), input for input; its 4 x 4 ordered dither shows only the two levels either side of the light asked for and averages it to 0.06 of a level (the plain table: 0.50), the same bytes every time, its phase the strip's; the panel checks the driver's live table before it dithers (BCM-adjusted: off, said); 'media dither on|off', kept in NVS; behaviour: tools/video/color_test.c, the harness's colour check (every frame of every scenario in the mode its panel is in)" \
  'grep -q "^#define CONFIG_HUB75_BIT_DEPTH 7$" build/config/sdkconfig.h && grep -q "^#define CONFIG_HUB75_GAMMA_MODE 1$" build/config/sdkconfig.h && cc -std=gnu11 -O2 -Wall -Wextra -Werror -Imain -c main/whm_color.c -o "$SP/whm_color.o" && g++ -std=gnu++17 -O2 -Wall -Wextra -Werror -Icomponents/esp-hub75/src -Icomponents/esp-hub75/include -Itools/video/stubinc -Imain -x c++ tools/video/color_test.c -x none "$SP/whm_color.o" -o "$SP/color_test" && "$SP/color_test" > "$SP/color.txt" 2>&1 && grep -q "s_dither_ok = memcmp(lv, whm_color_levels(), sizeof(lv)) == 0;" main/whm_media.c && grep -q "if (s_dither && dither_ok()) whm_color_dither64(s_dec, xoff);" main/whm_media.c && grep -q "whm_settings_set_u8(\"m_dither\", s_dither ? 1 : 0);" main/whm_media.c && grep -q "|live|dither \[on|off\]|sound|trim \[ms\]|txbench\", \"P1: .whm player" main/console.c'
g "THE WIRE, LAYOUT 4 (0.76.0-rc3): a type-15 fragment carries its frame's coding in flags bit 0, every other bit 0; the door takes layout 4 only (rc2's 3, an unknown flag: dropped and counted, 'mixed firmware' said); a frame that will not decode keeps the last one up and is counted; behaviour: VIDEO hostile (layout 3, flag 0x02, a JPEG-flagged frame that is no JPEG)" \
  'grep -q "^#define T15_LVER 4$" main/sync.c && grep -q "(fr.flags & ~T15_F_ENC) ||" main/sync.c && grep -q "    f->flags = enc;" main/sync.c && grep -q "(uint8_t)(fr.flags & T15_F_ENC), fr.frag_i," main/sync.c && grep -q "st_drop(WHM_LV_E_DECODE);" main/whm_media.c'
g "THE LIVE SENDER (0.76.0-rc3; the owner: 2 fps, the other panels losing the feed): a cast's fan-out runs on whm_live_tx (core 0, PSRAM stack, priority 10); httpd receives the next frame while it sends, stamps the due only once the frame before is out (its 400 ms its own fan-out's), replies to a JPEG frame at once and to an RLE frame after its fan-out (rc2's pace for the lossless frames, whose fan-out is their whole budget); 'media status' gives the upload, the wait and the fan-out; behaviour: VIDEO bench-air (the bench's measured air, 15 fps asked of three panels: JPEG q90 15 fps at 3.6 KB a frame, 14.8 at 7 KB - about the air's most - every frame taken on every panel; rc2: 2.4 fps, 16% on the others)" \
  'grep -q "if (xTaskCreatePinnedToCoreWithCaps(live_tx_task, \"whm_live_tx\", 4096," main/sync.c && grep -q "uint8_t \*buf = whm_sync_live_take(1000, &slot);" main/http_svc.c && grep -q "bool idle = whm_sync_live_idle(1000);    /\* the frame before: out \*/" main/http_svc.c && grep -A2 "    if (enc == WHM_LIVE_ENC_RLE) {" main/http_svc.c | grep -q "        (void)whm_sync_live_idle(1000);" && grep -q "(\"live_tx_task\", " tools/gates/stackcheck.py && [ "$(grep -c "whm_sync_live_give(slot," main/http_svc.c)" = 1 ] && grep -q "fan-out: %lu sent, the last in" main/whm_media.c'
g "A PSRAM STACK NEVER REACHES THE FLASH (0.76.0-rc3; the stack gate's deepest path for the new sender ran into NVS - the settings broker's, it proved): no task the firmware creates with a PSRAM stack reaches an NVS, partition, flash or OTA call in the compiled code but through the settings broker; and the walk finds one planted (--plant)" \
  'python3 -I tools/gates/psram_stack_check.py > "$SP/psram.txt" 2>&1 && ! python3 -I tools/gates/psram_stack_check.py --plant > "$SP/psram_plant.txt" 2>&1 && grep -q "reaches nvs_get_str: live_tx_task > nvs_get_str" "$SP/psram_plant.txt"'
g "JPEG AT THE INGEST (0.76.0-rc3): POST /stream/frame?e=jpeg|rle (rle without e, as before; anything else 400); a frame bound by its coding (JPEG w*h*4 + 2 KB, RLE w*h*4; 413 says so), checked whole before it is taken; the page and whmcast send JPEG at quality 90 by default (the page: a slider, 'lossless'; whmcast: --quality, --codec rle) and say when the panel reports its fan-out late; behaviour: VIDEO e2e-jpeg-3, VIDEO PAGE, VIDEO TOOLS" \
  'grep -q "if (!strcmp(v, \"jpeg\")) enc = WHM_LIVE_ENC_JPEG;" main/http_svc.c && grep -q "uint32_t cap = whm_media_frame_max(enc, (uint16_t)w, (uint16_t)hh);" main/http_svc.c && grep -q "if (!whm_media_frame_check(enc, buf, (uint32_t)len, (uint16_t)w," main/http_svc.c && grep -q "&e=\${e}" main/live_page.html && grep -q "ap.add_argument(\"--codec\", choices=(\"jpeg\", \"rle\"), default=\"jpeg\"," tools/whmcast.py && python3 -I tools/video/live_page_gen.py --check > /dev/null'
# ---- end 0.76.0-rc3 -------------------------------------------------------
# ---- 0.76.0-rc4: the sound, the replies' stall, SSH back (the owner: "ssh
# is failing on this build"; "we are doing a lot better on the rc3 tests";
# "can we also support streaming sound from the /live video page?"; "and
# we should support playing the audio / sound from the browser in sync").
# rc3's bench took ~6 fps of 15 whatever the frame: httpd's replies went in
# pieces and lwIP's Nagle held each tail for the client's delayed ACK. rc3
# put 12 KB of tables in internal RAM, and SSH's handshake failed (-1033).
# Proven on 0.76.0-rc3 (6e0aa01): the video harness's reply-stall fails
# there (15.0 of 30 fps, 30 of 30 replies held); the map gate fails on its
# build (the tables in .dram0.bss, 57.0 KB of static internal RAM); the
# sound's gates have no rc3 code to run (no endpoint, no type 20, no MODE
# L) - the live harness's replay check fails on MODE L as first written
# (the replays taken and the stream kept alive: the AUDIT).
g "THE REPLIES WITHOUT NAGLE'S STALL (0.76.0-rc4; rc3's bench: ~6 fps of 15, ~160 ms a request): the stream lanes set TCP_NODELAY first thing, on every reply, refusals too ((0.76.0-rc7) and GET /stream/peers, (rc8) GET /stream/status, (rc9) GET /stream/clock); whmcast's --serve proxy and the test panel disable Nagle too; an RLE frame's reply waits out the Wi-Fi driver's queue of its datagrams (its depth asserted against the build's); behaviour: VIDEO reply-stall (30 fps asked, 30 taken, no reply held; rc3: 15, every one)" \
  'grep -q "^static void stream_nodelay(httpd_req_t \*r)" main/http_svc.c && grep -q "(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));" main/http_svc.c && [ "$(grep -c "^    stream_nodelay(req);" main/http_svc.c)" = 5 ] && grep -A2 "^static esp_err_t h_clock(httpd_req_t \*req)" main/http_svc.c | grep -q "^    stream_nodelay(req);" && grep -A2 "^static esp_err_t h_peers(httpd_req_t \*req)" main/http_svc.c | grep -q "^    stream_nodelay(req);" && grep -A2 "^static esp_err_t h_status(httpd_req_t \*req)" main/http_svc.c | grep -q "^    stream_nodelay(req);" && grep -A2 "^static esp_err_t h_audio(httpd_req_t \*req)" main/http_svc.c | grep -q "^    stream_nodelay(req);" && grep -A2 "^static esp_err_t h_frame(httpd_req_t \*req)" main/http_svc.c | grep -q "^    stream_nodelay(req);" && grep -q "_Static_assert(CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM == WHM_TX_QUEUE," main/http_svc.c && grep -A2 "    if (enc == WHM_LIVE_ENC_RLE) {" main/http_svc.c | grep -q "        rle_air_tail();" && grep -q "disable_nagle_algorithm = True" tools/whmcast.py && grep -q "disable_nagle_algorithm = True" tools/video/fake_panel.py && sh tools/video/run_video_harness.sh main reply-stall > "$SP/video_stall.txt" 2>&1'
g "THE SOUND AT THE INGEST (0.76.0-rc4): POST /stream/audio takes 1..10 Opus packets of exactly 20 ms at 48 kHz (each framed as libopus parses it), with the frames' token and one casting client; the lane's sender rule and a mute refuse it (409); a bundle due under 60 ms away is refused late (503); the reply says how far ahead it is due ((0.76.0-rc7) a direct bundle's due is the ingest's); behaviour: VIDEO sound-refuse (every refusal, the late one, a jump re-anchors)" \
  'grep -q ".uri = \"/stream/audio\", .method = HTTP_POST," main/http_svc.c && grep -q "^#define LA_MIN_LEAD_US 60000LL" main/http_svc.c && grep -q "if (!whm_la_bundle_ok(s_ab, (int)len, (int)npk))" main/http_svc.c && grep -q "int g = whm_media_live_audio_gate(me);" main/http_svc.c && grep -q "int64_t due = member ? (int64_t)ddue : whm_media_live_stamp_audio(pts);" main/http_svc.c && sh tools/video/run_video_harness.sh main sound-refuse > "$SP/video_sndref.txt" 2>&1'
g "ONE LANE, ONE CLOCK (0.76.0-rc4): the frames and the sound map their pts onto one anchor, so a picture and a sound captured together are due together on every panel; frames alone keep rc3's rules; a bundle is not held to the frames' window while frames come; behaviour: VIDEO sound, sound-air (15 fps of JPEG and the sound, plain LAN and the bench's air: every frame on every panel on its line, every packet to every panel's player with the same bytes and due, every frame due with the sound of its instant)" \
  'grep -q "^static int64_t lane_stamp(int64_t pts_us, bool audio)" main/whm_media.c && grep -q "    return lane_stamp((int64_t)pts \* 1000LL, false);" main/whm_media.c && grep -q "    return lane_stamp(pts_us, true);" main/whm_media.c && grep -q "        if ((!audio || !frames) &&" main/whm_media.c && sh tools/video/run_video_harness.sh main sound sound-air > "$SP/video_snd.txt" 2>&1'
g "TYPE 20 AT THE DOOR (0.76.0-rc4): the sound's datagram is exact - 48 B and its packets, sealed (strict once keyed), layout 1, 1..10 whole 20 ms packets, the framing checked - and its own echo dropped; the sender sends it before frames and between a frame's fragments; the receive buffer holds the largest; behaviour: VIDEO sound-refuse (unsealed, layout 2, npk 0 and 11, a plen that lies, a cut, a 10 ms packet, a bad tag: each refused; the control taken)" \
  'grep -q "^#define T20_LVER 1$" main/sync.c && grep -q "_Static_assert(sizeof(whm_aud_t) == 48, \"sound wire layout 1\");" main/sync.c && grep -q "if (!seal_rx(rbuf, n, base, \"sound\")) { s_t20_door++; continue; }" main/sync.c && grep -q "if (!whm_la_bundle_ok(rbuf + sizeof(ah), ah.plen, ah.npk)) {" main/sync.c && grep -q "_Static_assert(sizeof(whm_aud_t) + WHM_LIVE_FRAG_PAY + 16 <= 1536," main/sync.c && grep -q "            (void)live_audio_flush();      /\* (rc4) the sound first \*/" main/sync.c && grep -q "        sp->aud_us += live_audio_flush();" main/sync.c'
g "THE LIVE SOUND ON A PANEL (0.76.0-rc4): MODE L - the real receiver, pump and ENGINE v4 from mp3_player.c on a model DAC - plays each sample at its due: 21 us with exact crystals, under 1 ms with the DAC and the sender 50-150 ppm off, 2% of bundles lost, a re-anchor; under 3 ms with +-4 ms of marker noise; the first sample on its due to the sample (the DAC-paced start); every packet handed in stored, late or a duplicate, once, and every one lost or late concealed once (the stream's end not counted); a replay after the cast is counted late, starts nothing and keeps nothing alive; the pump ends with the cast; behaviour: tools/modea/run_live_harness.sh" \
  'sh tools/modea/run_live_harness.sh > "$SP/live.txt" 2>&1 && grep -q "^LIVE SOUND HARNESS: ALL PASS" "$SP/live.txt" && [ "$(grep -c "replayed .*| PASS$" "$SP/live.txt")" = 3 ]'
g "ONE OWNER OF THE SPEAKER (0.76.0-rc4): the cast's sound tunes in only while the player is idle (no mp3, show or DJ set; media status says busy and why) and the player takes the speaker back before it opens anything; a muted sender's sound stops at once; the pump's stack in PSRAM, measured; behaviour: the live harness (the pump ends), STACK, A PSRAM STACK NEVER REACHES THE FLASH" \
  'grep -q "    la_preempt();                     /\* (rc4) and the cast.s sound \*/" main/mp3_player.c && grep -q "    if (s_state != WHM_MP3_STOPPED) return \"mp3 playing\";" main/mp3_player.c && grep -q "            s_la.on = false;              /\* .media stop. here: silent now," main/mp3_player.c && grep -q "(\"la_pump_task\", " tools/gates/stackcheck.py && grep -q "if (xTaskCreatePinnedToCoreWithCaps(la_pump_task, \"la_pump\", LA_PUMP_STACK," main/mp3_player.c && grep -q "                                        MALLOC_CAP_SPIRAM) != pdPASS) {" main/mp3_player.c'
g "THE DECODER IS UPSTREAM'S (0.76.0-rc4): components/opus holds libopus 1.5.2's decoder unmodified - every file's SHA-256 the tag's, as WHM-VENDOR.md lists them - built fixed point with hardening; the panel's framing check agrees with libopus's parser on a million random packets; real streams (CELT 64-160 kbit/s, SILK, low delay) decode to ffmpeg's samples (SNR 60 dB and more), lost packets concealed; 200,000 random packets the door passes, under ASan and UBSan; behaviour: tools/audio/run_opus_test.sh" \
  'sed -n "s/^    \([0-9a-f]\{64\}\)  \(.*\)$/\1  \2/p" components/opus/WHM-VENDOR.md > "$SP/opus.sha256" && [ "$(wc -l < "$SP/opus.sha256")" = 116 ] && (cd components/opus && sha256sum -c --quiet "$SP/opus.sha256") > "$SP/opus_sum.txt" 2>&1 && sh tools/audio/run_opus_test.sh > "$SP/opus.txt" 2>&1'
g "THE TABLES IN PSRAM; SSH'S INTERNAL RAM (0.76.0-rc4; the owner: ssh is failing - wolfSSH's ECC step, -1033 - on rc3, which put the decoder's 8 KB and the dither's 4 KB in internal RAM): in the built map whm_jpeg.c's and whm_color.c's tables are in .ext_ram.bss, none in .dram0.bss; the static internal RAM (.dram0.data + .dram0.bss) is at most 47 KB (rc4: 45.0; rc3: 57.0); the dither's table built at boot, not in a frame's line (rc3's first frame: the likely 51.9 ms worst decode)" \
  'grep -q "^#define WHM_JPEG_PSRAM EXT_RAM_BSS_ATTR" main/whm_jpeg.c && grep -q "^#define WHM_COLOR_PSRAM EXT_RAM_BSS_ATTR" main/whm_color.c && grep -q "^    (void)whm_color_levels();" main/bringup_main.c && python3 -I - build/whm_bringup.map <<PY
import re, sys
m = open(sys.argv[1]).read().split("\n")
ext = [i for i, l in enumerate(m) if l.startswith(" .ext_ram.bss.")]
ok = sum(1 for i in ext if i + 1 < len(m) and re.search(r"libmain\.a\(whm_(jpeg|color)\.c\.obj\)", m[i + 1])) == 3
ok &= not any(re.match(r" \.bss\.(s_t|s_tab|s_lvl) .*whm_(jpeg|color)\.c\.obj", l) for l in m)
sz = {k: int(v, 16) for k, v in re.findall(r"^\.dram0\.(data|bss) +0x[0-9a-f]+ +(0x[0-9a-f]+)", "\n".join(m), re.M)}
ok &= set(sz) == {"data", "bss"} and sz["data"] + sz["bss"] <= 47 * 1024
print("static internal RAM: %d B (data %d, bss %d)" % (sz.get("data", 0) + sz.get("bss", 0), sz.get("data", 0), sz.get("bss", 0)))
sys.exit(0 if ok else 1)
PY'
g "WHERE A FAN-OUT'S TIME GOES (0.76.0-rc4; rc3's bench: ~6 ms a datagram, the cause unknown): frame_fan times the seals, the sends (and the slowest), the pauses and the sound between fragments; media status prints it under the fan-out" \
  'grep -q "        sp->seal_us += (uint32_t)(t2 - t);" main/sync.c && grep -q "            if (one > sp->send_max_us) sp->send_max_us = one;" main/sync.c && grep -q "                sp->nap_us += (uint32_t)(t3 - t2);" main/sync.c && grep -q "the last.s time: seals %.1f ms, sendto %.1f ms (the slowest " main/whm_media.c'
# ---- end 0.76.0-rc4 -------------------------------------------------------
# ---- 0.76.0-rc5: a film's sound the browser cannot decode (the owner: "ok its
# working but no sound" - a film whose sound is DTS 5.1; "can we please make
# the page support that"). Chrome on Linux decodes no DTS, AC-3, E-AC-3 or
# TrueHD; it plays the picture and drops the sound without a word, and the
# page sent the panels silence. Proven on 0.76.0-rc4 (83a29ae): with rc4's
# page and whmcast the browser test's rc5 checks fail (the panel's sound
# RMS 0 for the DTS and the AC-3 films - the owner's symptom), and the
# tools test's 19 rc5 checks fail (rc4's --serve has no /media/*).
g "THE SOUND A BROWSER CANNOT DECODE (0.76.0-rc5): via whmcast --serve the page asks what a picked file holds and, for sound outside AAC/MP3/Opus/Vorbis/FLAC, lends whmcast the file (each read ffmpeg makes asked of the page, nothing copied) and plays its remux from a time - the picture copied, the sound stereo Opus with the file's own clock, a float downmix and a -0.5 dBFS limiter, its look-ahead compensated; /media/* only for its own page; without ffmpeg the page says the browser decodes no sound; behaviour: VIDEO PAGE, VIDEO TOOLS" \
  'grep -q "^BROWSER_SOUND = {\"aac\", \"mp3\", \"opus\", \"vorbis\", \"flac\"}" tools/whmcast.py && grep -q "\"-copyts\", \"-i\", self.url(f), \"-map\", \"0:v:0?\", \"-map\", \"0:a:%d\" % a, \"-c:v\", \"copy\"," tools/whmcast.py && grep -q "\"aformat=channel_layouts=stereo,alimiter=limit=0.944:level=0:latency=1\"" tools/whmcast.py && grep -q "whmcast --serve lends files only to its own page" tools/whmcast.py && grep -q "^MEDIA_IDLE_S = 30 " tools/whmcast.py && grep -q "^async function probe(f){" main/live_page.html && grep -q "^async function lend(c){" main/live_page.html && grep -q "This browser decodes no sound from this file" main/live_page.html && python3 tools/video/live_page_gen.py --check > /dev/null'
# ---- end 0.76.0-rc5 -------------------------------------------------------
# ---- 0.76.0-rc6: the panels' sound in lockstep, the fan-out measured (the
# owner: "the audio is not in sync between our three panels it is slightly
# out of sync ... can we make sure they are in lockstep?"; "now are topping
# out at about 8-10fps. Can we hit 15fps+ without sacrificing quality?").
# MODE L measured where the DAC was when its pump came back from a write -
# late by however long the pump waited for a core, so a busier panel played
# early - and a pump kept from the DAC for the whole ring let it play
# descriptors of silence, every one leaving that panel 5 ms late for ~12 s.
# Proven on 0.76.0-rc5 (5d3842b): the live harness's rc6 scenarios on rc5's
# player (sh tools/modea/run_live_harness.sh --src <rc5's main/mp3_player.c,
# beside its sync.h>) fail all 12 - a pump woken up to 12 ms late after 15%
# of its writes plays 1.35-1.63 ms early (rc6: -21 us, the harness's own
# half-sample), 4 ms after 5% 116-129 us early; kept from the DAC 30-45 ms
# once in 2 s, 26-33 steps and 31-82 ms off (rc6: under 1.1 ms through 66-
# 125 dry descriptors) - and the browser and tools tests' packing checks
# fail on rc5's page and whmcast (five packets a bundle: a full datagram
# and one packet alone).
g "THE SOUND AT THE DAC'S OWN INSTANT (0.76.0-rc6): the I2S DMA's end-of-descriptor interrupt counts the descriptors and stamps the newest, registered before the channel's first enable; MODE L counts the driver's free buffers (ends - written - dry, the start's learned) and measures at the newest end with the buffers still to play then - not on waking; rc5's way only when the counts are not known; behaviour: the live harness's busy scenarios (a pump woken up to 12 ms late: the mean error -21 us, rc5 +1.35-1.63 ms)" \
  'grep -q "^static bool dac_sent(i2s_chan_handle_t h, i2s_event_data_t \*e, void \*u)$" main/audio_test.c && grep -q "    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(s_tx, &dac_cbs, NULL)," main/audio_test.c && grep -q "            dk_wrote(whole / desc);       /\* (rc6) MODE L.s DAC count \*/" main/mp3_player.c && grep -q "    if (fl && s_eng_mode == ENG_FOLLOW_L) la_measure();   /\* (rc6) the DAC.s" main/mp3_player.c && grep -q "    if (used > s_dk.f0) s_dk.f0 = used;  /\* F >= 0: F0 at least this \*/" main/mp3_player.c && sh tools/modea/run_live_harness.sh > "$SP/live6.txt" 2>&1 && [ "$(grep -c "^busy.*| PASS$" "$SP/live6.txt")" = 9 ] && python3 -I - main/audio_test.c <<PY
import sys
s = open(sys.argv[1]).read()
sys.exit(0 if s.index("i2s_channel_register_event_callback(s_tx") < s.index("i2s_channel_enable(s_tx)") else 1)
PY'
g "A DRY DESCRIPTOR MADE UP AT ONCE (0.76.0-rc6): the driver's queue overflowing (it drops the buffer the DMA starts, unwritten) is counted; MODE L makes each up at once - the stager's late leftover first, then the source - and restarts its average after; the opening silence's own dry not counted as the stream's; media status and the [L] line say how many; behaviour: the live harness (kept 30-45 ms from the DAC once in 2 s: under 1.1 ms through 66-125 dry descriptors; rc5 31-82 ms off)" \
  'grep -q "^static bool dac_dry(i2s_chan_handle_t h, i2s_event_data_t \*e, void \*u)$" main/audio_test.c && grep -q "    if (s_eng_mode == ENG_FOLLOW_L) la_dry_check();   /\* (rc6) \*/" main/mp3_player.c && grep -q "    if (s_stage && s_stage_n > 0) {" main/mp3_player.c && grep -q "        s_dk.dry_seen = s_dk.dry_now;     /\* the queue the driver kept from" main/mp3_player.c && grep -q "descriptors played unwritten (5 ms each, made up " main/mp3_player.c && [ "$(grep -c "^\(kept\|both\).*| PASS$" "$SP/live6.txt")" = 6 ]'
g "THE PUMP'S PLACE (0.76.0-rc6): the live sound's pump runs at 10 on either core - above the receiver (8), level with the live sender (they share core 0 a tick at a time), below the display (11: the owner's floor, render above every app task) - so it runs on core 1 between frames and waits at most a tick, not a frame's fan-out" \
  'grep -q "^#define LA_PUMP_PRIO    10$" main/mp3_player.c && grep -q "^#define LA_PUMP_CORE    tskNO_AFFINITY$" main/mp3_player.c && grep -q "                                        NULL, LA_PUMP_PRIO, NULL, LA_PUMP_CORE," main/mp3_player.c && grep -q "11 /\* THE FLOOR (owner): render above every" main/bringup_main.c && grep -q "live_tx_task, \"whm_live_tx\", 4096," main/sync.c && grep -q "                                        NULL, 10, &s_lvq_task, 0," main/sync.c'
g "ONE LINE OF SOUND FOR THE FLEET; THE TRIM (0.76.0-rc6): media sound prints the sound in one line (a fleet line answers with the last line printed) - on time, worst, ppm, steps, dry, decode, how late the pump woke, the trim; media trim [ms] keeps a panel's trim (-50..50 ms) in NVS and moves its due and its start by it" \
  'grep -q "    if (!strcmp(v, \"sound\")) { whm_la_sound_line(); return 0; }" main/whm_media.c && grep -q "    if (!strcmp(v, \"trim\")) return whm_la_trim_cmd(argc, argv);" main/whm_media.c && grep -q "    return ri + (now - rt - s_la_trim_us) \* WHM_LA_RATE / 1000000LL;" main/mp3_player.c && grep -q "        int64_t owe = ((due0 + s_la_trim_us - t1) \* WHM_LA_RATE + 500000) /" main/mp3_player.c && grep -q "whm_settings_set_u32(\"la_trim_us\", (uint32_t)us)" main/mp3_player.c'
g "THE TRANSPORT BENCH (0.76.0-rc6; the fan-out ~6 ms a datagram, the radio keeping up): media txbench sends type-251 datagrams (every panel passes the type by) to the fresh peers from a task where the live sender runs - sealed and not, small, two and four fragments in one sendto, two tasks at once - and says what a 9.6 KB frame would take each way; refused while a cast comes in" \
  'grep -q "^#define TXB_TYPE   251$" main/sync.c && grep -q "    if (xTaskCreatePinnedToCoreWithCaps(txb_task, \"whm_txb\", 4096, &j, 10, NULL, 0," main/sync.c && grep -q "            printf(\"txbench: a cast is coming in - stop it first (the bench \"" main/whm_media.c && ! grep -q "rbuf\[5\] == 251" main/sync.c'
g "THE SOUND IN FULL DATAGRAMS (0.76.0-rc6): the page and whmcast send as many packets as fill the panel's two datagrams (1400 B of whole packets each), at most 10 - every datagram costs the fan-out the same; behaviour: VIDEO PAGE, VIDEO TOOLS (every bundle full)" \
  'grep -q "^function aFit(){let d=1,o=0,k=0;for(const p of A.q){const l=2+p.b.length;" main/live_page.html && grep -q "^if(fit<10&&A.q.length<=fit)return;" main/live_page.html && grep -q "                if o + ln > 1400 and o > 0:" tools/whmcast.py && grep -q "^#define WHM_LIVE_FRAG_PAY   1400 " main/whm_media.h && python3 tools/video/live_page_gen.py --check > /dev/null'
# ---- end 0.76.0-rc6 -------------------------------------------------------
# ---- 0.76.0-rc7: the direct lane (the owner: "Can we do the fan-out
# ourselves and send each frame data directly to each panel rather than
# relaying it through the anchor? Would that work better?" - "it makes no
# sense to relay the frame content in this case"). The ingest stays the
# fleet's clock and sends nothing on; whmcast (and its --serve proxy for the
# page) sends every panel the bytes itself. Proven on 0.76.0-rc6 (1f00a08):
# video direct fails 8 of its 9 checks there (One relays: 7.1 fps taken of
# the 20 asked, 1026 type-15 sent; no /stream/peers; Two takes a due and a
# via as an ingest of its own) - the rc7 tree: 20.0 fps and 30.0 of 30,
# every frame on every panel on its line, no datagram of the lane sent; and
# the tools and page tests' rc7 checks need firmware and whmcast both.
g "THE INGEST ONLY STAMPS (0.76.0-rc7): POST /stream/frame or /stream/audio with direct=1 stamps the due on the lane's line as ever, keeps the ingest's own copy, sends nothing on (no type-15, no type-20) and replies the due as a TSF and the frame's seq; media status says how many; behaviour: video direct (the bench's air and upload, 11.3 KB frames, the sound beside: rc6's relay 7.2 fps of 20; direct 20.0 of 20 and 30.0 of 30, every frame on every panel on its line, every packet to every player with the ingest's due, 0 datagrams)" \
  'grep -q "    if (dflag) {                             /\* (rc7) the sender sends it on \*/" main/http_svc.c && grep -q "                 \"queued; direct: nothing sent on\\\\n\", (unsigned long)sq," main/http_svc.c && grep -q "    int dg = member || dflag ? 0 :          /\* (rc7) direct: nothing sent on \*/" main/http_svc.c && grep -q "    else if (dflag) snprintf(tail, sizeof(tail), \"tsf %lld, direct: nothing sent on\"," main/http_svc.c && grep -q "            printf(\"        direct: %lu of them stamped here and sent to every panel by \"" main/whm_media.c && sh tools/video/run_video_harness.sh main direct > "$SP/video_direct7.txt" 2>&1'
g "A PANEL THE SENDER SENDS TO (0.76.0-rc7): a frame with due (the ingest's TSF), via (the ingest's name) and seq - a bundle with due and via - goes into the ring as the ingest's lane would have brought it: its sender the via, its seq, its due; so the lane's one sender, its mute and its tie-break hold as for a relayed frame, and it sends nothing on ((0.76.0-rc8) a strip's first column with it: THE STRIPS); via must be a panel this one hears now ((0.76.0-rc9) or itself: whmcast stamps the dues and sends the ingest its frames too - THE SENDER KEEPS THE CLOCK; rc7/rc8 refused it), or 409: whmcast relays then, a frame needs its seq and no direct=1 (400); a bundle may come with less than 60 ms ahead, only one already due is refused" \
  'grep -q "        int drc = whm_media_live_direct(via, (uint32_t)dseq, enc, (uint16_t)w," main/http_svc.c && grep -q "    int rc = lv_put(f16, seq, enc, 0, fn, fn, w, h, x0, len, due, data, len);" main/whm_media.c && [ "$(grep -c "^    if (member && !via_known(via))           /\* (rc7) \*/$" main/http_svc.c)" = 2 ] && grep -q "    if (!strncmp(via, whm_sync_node_name(), 16)) return true;" main/http_svc.c && grep -q "    const char \*me = member ? via : whm_sync_node_name();   /\* (rc7) whose lane \*/" main/http_svc.c && grep -q "    if (member ? due < now : due < now + LA_MIN_LEAD_US) {" main/http_svc.c && grep -q "^    { \"direct\",      \"e2e\", s_direct," tools/video/scen.c'
g "WHOM TO SEND TO (0.76.0-rc7): GET /stream/peers (the token) answers this panel's name, its firmware and its fresh peers' names and addresses - whmcast's list, and its check that every panel takes direct frames (an older one answers 404: the ingest relays then); the server's twelfth handler ((0.76.0-rc8) and the panel's strip; GET /stream/status the thirteenth; (0.76.0-rc9) GET /stream/clock the fourteenth, the last)" \
  'grep -q "    httpd_uri_t u12 = { .uri = \"/stream/peers\", .method = HTTP_GET," main/http_svc.c && grep -q "    cfg.max_uri_handlers = 14;" main/http_svc.c && [ "$(grep -c "^    httpd_register_uri_handler(s_srv, &u" main/http_svc.c)" -le 14 ] && grep -q "    o += snprintf(b + o, DRAIN_BUF - o, \"me %s\\\\nfw %s\\\\nstrip %u\\\\n\"," main/http_svc.c'
g "WHMCAST SENDS TO EVERY PANEL (0.76.0-rc7): whmcast and its --serve proxy ask the ingest for its peers and each peer for its own; when every one answers, each frame and bundle goes to the ingest with direct=1, then to every other panel with the reply's due, via the ingest, its seq - a connection and a queue each, at most 2 frames (8 bundles) behind ((0.76.0-rc8) each waits while its due can be met: WHMCAST HARDENED); a panel before rc7, --relay, an ingest before rc7, a member that refuses or stops hearing the ingest: the ingest relays (from the next frame), and whmcast says why; behaviour: VIDEO TOOLS, VIDEO PAGE" \
  'grep -q "            tail = \"&due=%s&via=%s&seq=%s\" % (m.group(2), self.me, m.group(1))" tools/whmcast.py && grep -q "        return path + \"&direct=1\" if self.direct else path" tools/whmcast.py && grep -q "                (fl.sound if snd else fl.frame)(self.path, body, txt)" tools/whmcast.py && grep -q "                self.fleet.fail(back)" tools/whmcast.py'
g "THE DIRECT LANE ON THE VIRTUAL FLEET (0.76.0-rc7): three virtual panels running this release, tools/whmcast.py as the owner runs it, over the LAN's real sockets and the firmware's own HTTP server: a busy clip at 15 fps with its sound, direct - whmcast takes at least 80% of the frames, every panel draws at least 90% of them and takes the sound, One stamps every one and fans none out, Two and Three are sent theirs by whmcast - then relayed (--relay): One fans them out, nothing direct" \
  'sudo -n python3 tools/vfleet/vfleet.py cast > "$FB/vcast.txt" 2>&1 && grep -q " - ALL PASS$" "$FB/vcast.txt"'
# ---- end 0.76.0-rc7 -------------------------------------------------------
# ---- 0.76.0-rc8: the cast hardened (the owner, on rc7's bench: "it works
# but we need to harden it and make it more stable and more performant";
# "also ssh is not working from the test script but it works fine when i do
# it from the command line" - then One closed every ssh connection). rc7's
# bench: One took 9.9 fps of 20 with its sound (54 of 100 bundles late at
# it), its uploads 34-44 ms (Two's 19-26); 99-529 dry descriptors; whmcast
# dropped a frame whenever two newer came (1-2% behind a stall) and a name
# lookup failing mid-cast stopped it. Proven on 0.76.0-rc7 (cf4a1dd): see
# the AUDIT (each behavioural check below fails or cannot build there).
g "THE STRIPS (0.76.0-rc8): on the direct lane each panel is sent only its own 64 columns - POST /stream/frame with x (the strip's first column) draws the strip at the panel's columns (the slot keeps x; the dither stays at the panel's own); a strip that does not hold this panel's first column is 409, x out of range or a strip on the relay 400 (a relayed frame is every panel's, whole); GET /stream/peers says the panel's strip; behaviour: VIDEO strips (the bench's air and upload, the sound beside: every frame on every panel on its line at 20 and 30 fps, each its own columns, a strip a third of the frame, the refusals)" \
  'grep -q "        if (sx > xoff || sx + w <= xoff) {" main/http_svc.c && grep -q "            return refuse(req, \"400 Bad Request\", \"a strip (x=) goes only \"" main/http_svc.c && grep -q "                  (unsigned)whm_ui_strip_idx());   /\* (rc8) its columns: 64 x strip \*/" main/http_svc.c && grep -q "        if (whm_jpeg_crop(p, len, w, h, xoff - x0, s_dec) != 0) {" main/whm_media.c && grep -q "        decode_crop(p, len, w, h, xoff - x0, s_dec);" main/whm_media.c && grep -q "^                        s->x0 == x0;$" main/whm_media.c && grep -q "^    { \"strips\",      \"e2e\", s_strips," tools/video/scen.c && sh tools/video/run_video_harness.sh main strips > "$SP/video_strips8.txt" 2>&1'
g "WHMCAST AND THE PAGE SEND STRIPS (0.76.0-rc8): when every panel says its strip, whmcast sends each only its columns (the ingest its own with direct=1, the others with its due and seq); a JPEG strip over the bound goes RLE, a panel whose columns are off the canvas is sent nothing, a panel before rc8 (no strip said) means whole frames for every panel, --whole asks for them; the page through --serve codes each strip alone and sends them in one POST /stream/strips (whole frames when a panel serves it, or when whmcast says so: 409); behaviour: VIDEO TOOLS, VIDEO PAGE and THE DIRECT LANE ON THE VIRTUAL FLEET (strips: One 0, Two 1, Three 2)" \
  'grep -q "^def strip_frame(raw, w, h, x, codec, quality, pts, whole=False):" tools/whmcast.py && grep -q "        self.strips = (not WHOLE and self.strip is not None and" tools/whmcast.py && grep -q "                elif mb.strip in strips:" tools/whmcast.py && grep -q "            if u.path == \"/stream/strips\":       # (rc8) each panel its own strip" tools/whmcast.py && grep -qF "function strips(d,w,h,ss){const parts=[];let tot=0;" main/live_page.html && grep -qF "if(C.ss){body=strips(d,w,h,C.ss);path=" main/http_svc.c && grep -qF "{headers:hdrs()});if(!r.ok)throw 0;" main/http_svc.c && grep -q "^  ok    (rc8) strips: every panel is sent only its 64 columns" "$SP/tools.txt" && grep -q "^  ok    (rc8) ...each strip.s pixels are its columns of the whole frame" "$SP/tools.txt" && grep -q "^  ok    (rc8) a canvas two panels wide" "$SP/tools.txt" && grep -q "^  ok    (rc8) a panel that does not say its strip" "$SP/tools.txt" && grep -q "^  ok    (rc8) strips via --serve:" "$SP/page.txt" && grep -q "^vfleet: PASS  strips: whmcast says so - each panel its own strip" "$FB/vcast.txt"'
g "ONE CHANNEL DECODED (0.76.0-rc8): MODE L asks libopus for one channel - a stereo stream mixed in the frequency domain, one inverse transform where there were two - and gives each sample to both of the DAC's slots; the one channel is the two decoded and averaged (40 dB and more; 48 at 128 kbit/s, 73 at 160), and faster on the host (11-15% there in these runs; the panel's own figure: media sound); behaviour: tools/audio/run_opus_test.sh 2b (stereo streams whose channels differ), the live harness's la_widen" \
  'grep -q "^#define LA_DEC_CH 1$" main/mp3_player.c && grep -q "        s_la.dec = opus_decoder_create(WHM_LA_RATE, LA_DEC_CH, &e);   /\* (rc8) \*/" main/mp3_player.c && grep -B1 "^                la_widen(s_la.pcm, n);    /\* (rc8) the one channel to both \*/" main/mp3_player.c | grep -q "^            } else if (LA_DEC_CH == 1) {$" && grep -q "^#define LA_DEC_CH 2" tools/modea/live_harness.c && [ "$(grep -c "^  ok    stereo 1[26][08] kbps: " "$SP/opus.txt")" = 6 ] && grep -q "^OPUS: ALL PASS" "$SP/opus.txt" && grep -q "^la_widen: 960 samples to both channels | PASS (0 wrong)$" "$SP/live.txt"'
g "THE CAST'S UPLOADS (0.76.0-rc8): the panels' TCP window 8 segments (11.5 KB; it was 4 - a 9.6 KB frame took two round trips and more, and with 4 in flight a lost segment seldom drew the three duplicate ACKs a fast retransmit needs), the receive mailbox 12 and the out-of-order queue 8 to match, SACK; in the defaults and the built config, the window within the Wi-Fi's receive buffers (the bench measures: whmcast's upload figures)" \
  'grep -q "^CONFIG_LWIP_TCP_WND_DEFAULT=11520$" sdkconfig.defaults && grep -q "^CONFIG_LWIP_TCP_RECVMBOX_SIZE=12$" sdkconfig.defaults && grep -q "^CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS=8$" sdkconfig.defaults && grep -q "^CONFIG_LWIP_TCP_SACK_OUT=y$" sdkconfig.defaults && grep -q "^#define CONFIG_LWIP_TCP_WND_DEFAULT 11520$" build/config/sdkconfig.h && grep -q "^#define CONFIG_LWIP_TCP_RECVMBOX_SIZE 12$" build/config/sdkconfig.h && grep -q "^#define CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS 8$" build/config/sdkconfig.h && grep -q "^#define CONFIG_LWIP_TCP_SACK_OUT 1$" build/config/sdkconfig.h && grep -q "^#define CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP 1$" build/config/sdkconfig.h && [ "$(( $(sed -n "s/^#define CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM //p" build/config/sdkconfig.h) * 1436 ))" -ge 11520 ]'
g "SSH SAYS WHY (0.76.0-rc8; the owner's One closed every ssh connection during the key exchange after one session, its free internal RAM 18 KB, and nothing said why): a refused connection - wolfSSH_new or the key exchange failing - is kept with the internal RAM (free, largest block) and the PSRAM at that instant, and the ssh command says the last one and how many; accept() failing (no socket free) is counted and said; a session ends with the peer closing first (our FIN after 1.5 s if not), so ssh <panel> <line> no longer ends closed by remote host; in the built image" \
  'grep -q "^static void fail_note(const char \*what, int err)$" components/whssh/wh_ssh.c && grep -q "    if (!ssh) { fail_note(\"wolfSSH_new failed\", 0); return; }" components/whssh/wh_ssh.c && grep -q "        fail_note(\"handshake failed\", wolfSSH_get_error(ssh));   /\* (rc8) \*/" components/whssh/wh_ssh.c && grep -q "            if (!s_accept_fails++ || s_accept_fails % 50 == 0)" components/whssh/wh_ssh.c && [ "$(grep -c "^ *sock_linger_close(fd);$" components/whssh/wh_ssh.c)" = 3 ] && [ "$(grep -A1 "^ *wolfSSH_stream_exit(ssh, " components/whssh/wh_ssh.c | grep -c "^ *sock_linger_close(fd);$")" = 3 ] && strings build/whm_bringup.bin | grep -q "last refused: %s (%d) at up %lu s, %u in all" && strings build/whm_bringup.bin | grep -q "accept() failed %u times, the last errno %d"'
g "THE COUNTERS OVER HTTP (0.76.0-rc8; the owner: ssh from the test script failed where his own worked): GET /stream/status (the token) answers the panel's media status and media sound - the bench test reads every panel's counters that way, and the token from One's USB console; the server's thirteenth handler ((0.76.0-rc9) GET /stream/clock the fourteenth, its last); behaviour: VIDEO strips (Two's status over HTTP with the token: its live, frames, ingest and direct lines; 401 without)" \
  'grep -q "    httpd_uri_t u13 = { .uri = \"/stream/status\", .method = HTTP_GET," main/http_svc.c && grep -q "^    whm_media_status_text();$" main/http_svc.c && grep -q "^void whm_media_status_text(void)$" main/whm_media.c && [ "$(grep -c "^    httpd_register_uri_handler(s_srv, &u" main/http_svc.c)" = 14 ] && grep -q "^  ok    GET /stream/status: Two.s .media status. over HTTP with the token" "$SP/video_strips8.txt"'
g "WHMCAST HARDENED (0.76.0-rc8; rc7's bench: a frame or bundle was dropped whenever two newer came - 1-2% behind a stall of 100 ms - and a name lookup failing mid-cast stopped the cast): a frame or bundle waits for its panel while its due can still be met (the ingest's reply says how far ahead) and goes once it has passed, said as past due before they went; a request retried only while it can still be on time; each panel's upload times and the due left as it took each frame said at the end; the panel's name looked up once and the address kept (again only after it stops answering, one try); a frame's strips go with direct=1 as decided for it, though a member's refusal turned the lane to the relay meanwhile (through the lane's path the ingest refused the strip, 400, and whmcast ended the cast); behaviour: VIDEO TOOLS (a panel stalling 1 s: what passed its due dropped, the others unharmed; the lookup said once; a refusal while the strips are coded: the cast goes on, relayed)" \
  'grep -q "^DUE_MARGIN = 0.03 " tools/whmcast.py && grep -q "^                if time.monotonic() > deadline:   # its due passed while it waited$" tools/whmcast.py && grep -q "^                            retry=time.monotonic() < deadline - 0.05)$" tools/whmcast.py && grep -q "^def addr_of(hostport, fresh=False):$" tools/whmcast.py && ! grep -q "^FRAMES_BEHIND\|^SOUND_BEHIND" tools/whmcast.py && grep -q "^  ok    (rc8) a panel that stalls 1 s:" "$SP/tools.txt" && grep -q "^  ok    (rc8) whmcast looks the panel.s name up once" "$SP/tools.txt" && grep -q "^            post = path + \"&direct=1\"$" tools/whmcast.py && grep -q "                code, txt = p.req(\"POST\", path + \"&direct=1\", body=b, headers=hd)" tools/whmcast.py && grep -q "^    tries = 1 if ip else 3 " tools/whmcast.py && grep -q "^  ok    (rc8) a member refusing while a frame.s strips are coded" "$SP/tools.txt"'
g "THE SOCKETS (0.76.0-rc8, found looking into the owner's ssh refusals): lwIP's sockets 16 (it was 10) - held from boot the web server's 3, the fleet's UDP socket, the listeners of ssh and the DJ (6), so 4 were left for the web server's clients (a cast's frames and sound, the page, a test), an ssh session, the fire's poll (up to 7 s of every 8 while its server is down) and a fetch; with none free lwIP closes a new connection as it accepts it (ssh: Connection closed by ... port 22). In the defaults and the built config: at least the boot's 6, the web server's 7 clients, an ssh session, the fire's poll and a fetch (15); the web server's own bound (its clients + 3) within it" \
  'grep -q "^CONFIG_LWIP_MAX_SOCKETS=16$" sdkconfig.defaults && n=$(sed -n "s/^#define CONFIG_LWIP_MAX_SOCKETS //p" build/config/sdkconfig.h) && [ "$n" -ge 15 ] && [ "$n" -le "$(sed -n "s/^#define CONFIG_LWIP_MAX_ACTIVE_TCP //p" build/config/sdkconfig.h)" ] && grep -q "^    int ls = socket(AF_INET, SOCK_STREAM, 0);$" main/mp3_player.c && grep -q "^    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);$" main/sync.c && grep -q "^        lfd = socket(AF_INET, SOCK_STREAM, 0);$" components/whssh/wh_ssh.c && [ "$(grep -rho "[^_a-z]socket(AF_INET\|[^_a-z]socket(PF_INET" main components/whssh | wc -l)" = 3 ] && ! grep -q "cfg.max_open_sockets" main/http_svc.c'
# ---- end 0.76.0-rc8 -------------------------------------------------------
# ---- 0.76.0-rc9: the sender keeps the clock (the owner, on rc8's bench:
# "ssh is still not responding ... the panels cut out more than i would
# like ... improve and harden our architecture ... adaptive encoding? ... a
# monitoring script or instrumentation run"; then "continue and fix
# everything you can"). rc8's bench: One the lane's one timestamp - its
# upload stalls (worst 1.3 s) made the sender skip 50-220 frames a cast, its
# 5-11 re-anchors a cast each started every panel's sound over; One's ssh
# key exchange failing in wolfSSL's ESP32 big-number hardware ("failed to
# calculate mp_mod()", "calculate r_inv failed", -1033). Proven on
# 0.76.0-rc8 (21a0823): video stamped fails 6 of its 10 checks there (no
# /stream/clock, One refuses its own name as via, a 2 s bundle taken; One
# stamping re-anchored 17 times through a 1 s stall and 3 through 300 ms -
# rc9: once, at the start); rc8's binary carries both error strings and
# none of the new lines; the tools, page and virtual fleet rc9 checks need
# rc9's whmcast and firmware both (see the AUDIT).
g "THE SENDER KEEPS THE CLOCK (0.76.0-rc9): GET /stream/clock (the token) answers the panel's TSF, at once (its fourteenth handler, no Nagle); whmcast and its --serve proxy stamp every due on the fleet's clock themselves and send every panel - One too, its own name the via - its strip on its own connection and queue, a lead ahead (800 ms; the page 600 - (0.76.0-rc10) THE CUSHION: what the panels' ring holds), so a stall delays only that panel's copies; a bundle further ahead than the sound's slots reach (1.5 s) is refused; behaviour: VIDEO stamped (One's uploads stalled 1 s: Two and Three draw all 160, every packet to their players, One all but what its stall made late, nothing re-anchors; 30 fps: 240 of 240 everywhere)" \
  'grep -q "^static esp_err_t h_clock(httpd_req_t \*req)$" main/http_svc.c && grep -q "    snprintf(b, sizeof(b), \"tsf %lld\\\\nslots %d\\\\nahead %d\\\\n\", (long long)t," main/http_svc.c && grep -q "    httpd_uri_t u14 = { .uri = \"/stream/clock\", .method = HTTP_GET," main/http_svc.c && grep -q "    if (due > now + WHM_LIVE_AHEAD_MS \* 1000LL) {   /\* (rc9) the slots. reach \*/" main/http_svc.c && grep -q "^class Clock:$" tools/whmcast.py && grep -q "^def cast_stamped(p, fleet, frames, w, h, fps, tok, codec, quality, snd_src, host):$" tools/whmcast.py && grep -q "^    def stamp_frame(self, per, due, meta):$" tools/whmcast.py && grep -q "^    def page_due(self, pts_us, audio):$" tools/whmcast.py && grep -q "^    { \"stamped\"," tools/video/scen.c && sh tools/video/run_video_harness.sh main stamped > "$SP/video_stamped9.txt" 2>&1 && grep -q "^  ok    GET /stream/clock: One.s TSF, between the request.s two ends" "$SP/video_stamped9.txt" && grep -q "^  ok    rc9, One stalled 1 s: the sender kept its pace" "$SP/video_stamped9.txt" && grep -q "^  ok    rc9: One a member like the others" "$SP/video_stamped9.txt" && grep -q "^  ok    rc9: nothing re-anchors" "$SP/video_stamped9.txt" && grep -q "^  ok    a bundle further ahead than the sound.s slots reach is refused (503)" "$SP/video_stamped9.txt" && grep -q "^  ok    rc9 at 30 fps: every frame on every panel on its line" "$SP/video_stamped9.txt"'
g "THE INGEST RIDES OUT A STALL (0.76.0-rc9): when One stamps (--clock ingest, the page straight to One, a panel before rc9) a late frame keeps the lane's line - a run of 8 late stamps re-anchors, not one - and a pts jump that lands on the line (the frames a sender skipped behind a stall, pts kept true) keeps it too; a seek still re-anchors (VIDEO restart); media status says why it re-anchored and what it rode out; behaviour: VIDEO stamped (One stamping, its uploads stalled 1 s and 300 ms: anchored once, at the start; rc8: 17 and 3 times, every one starting the sound over)" \
  'grep -q "^#define LIVE_LATE_RUN  8 " main/whm_media.c && grep -q "^            if (++s_in.late_run >= LIVE_LATE_RUN) {$" main/whm_media.c && grep -q "^            LOCK(); s_st.jump_kept++; UNLOCK();$" main/whm_media.c && grep -q "^        LOCK(); s_st.reanchors++; s_st.re_why\[why\]++; UNLOCK();$" main/whm_media.c && strings build/whm_bringup.bin | grep -q "late stamps ridden out %lu, pts jumps kept %lu" && grep -q "^  ok    One stamping, its uploads stalled 1 s: anchored once, at the start (1)" "$SP/video_stamped9.txt" && grep -q "^  ok    One stamping, its uploads stalled 300 ms: anchored once (1)" "$SP/video_stamped9.txt"'
g "WHMCAST ADAPTS AND MEASURES (0.76.0-rc9): stamped, each panel's JPEG quality follows its link (down 10 when a frame reaches it with under 40% of the lead left, passes its due in the queue, or its uploads stay slow - one step a frame coded after the last step, so one stall's backlog costs one step; up 3 after a second of good ones; --qmin the floor, --quality the ceiling; a frame over the panel's byte cap coded once more, 25 lower), the --serve proxy codes the page's frames again for a panel that needs it; TCP_INFO after every request (round trip, retransmissions, the panel's window); --log a CSV row for every frame and bundle to every panel; --clock ingest is rc8's way; a panel before rc9: One stamps and whmcast says why; behaviour: VIDEO TOOLS and VIDEO PAGE rc9 checks, and the virtual fleet's cast (stamped, strips and whole; --clock ingest; relayed)" \
  'grep -q "^    def adapt(self, upload_ms, left_ms, nbytes, dropped=False, seq=None):$" tools/whmcast.py && grep -q "^def tcp_info(sock):$" tools/whmcast.py && grep -q "^def page_fit(mb, path, body):$" tools/whmcast.py && grep -q "^def code_for(mb, raw, w, h, codec, pts, whole):$" tools/whmcast.py && grep -q "^def log_open(path):$" tools/whmcast.py && grep -q "^  ok    (rc9) stamped: every panel (One too) is sent its strip with whmcast.s due, via One, one seq for all" "$SP/tools.txt" && grep -q "^  ok    (rc9) One stalls 1 s: Two and Three are sent all 30 frames" "$SP/tools.txt" && grep -q "^  ok    (rc9) adaptive quality: Two.s slow link takes its quality down to --qmin (quality 40\.\." "$SP/tools.txt" && grep -q "^  ok    (rc9) one stall is not a slow link: Two stalled 1 s" "$SP/tools.txt" && grep -q "^            if seq is None or seq >= self.seq_step:  # coded after the last step$" tools/whmcast.py && grep -q "^  ok    (rc9) a panel before rc9: One stamps, as in rc8, and whmcast says why" "$SP/tools.txt" && grep -q "^  ok    (rc9) --clock ingest: rc8.s way on an rc9 fleet" "$SP/tools.txt" && grep -q "^  ok    (rc9) --log: a CSV row for every frame and bundle to every panel" "$SP/tools.txt" && grep -q "^  ok    (rc9) the page through --serve, stamped: every panel (One too) its strip" "$SP/page.txt" && grep -q "^vfleet: PASS  strips: stamped by whmcast - every panel, One too, was sent its frames" "$FB/vcast.txt" && grep -q "^vfleet: PASS  direct: stamped by whmcast - every panel, One too, was sent its frames" "$FB/vcast.txt" && grep -q "^vfleet: PASS  ingest: One stamped every one and fanned none out" "$FB/vcast.txt"'
g "THE KEY EXCHANGE IN SOFTWARE (0.76.0-rc9; One's ssh: \"failed to calculate mp_mod()\", \"calculate r_inv failed\", the handshake -1033): wolfSSL's big-number maths in software (NO_WOLFSSL_ESP32_CRYPT_RSA_PRI on every component - no MP_MUL/MULMOD/EXPTMOD hardware), so the ESP32 RSA unit's path is not in the binary; the crypto arena's free, largest and least-ever in the ssh status and in each refusal's line" \
  'grep -q "^idf_build_set_property(COMPILE_DEFINITIONS \"NO_WOLFSSL_ESP32_CRYPT_RSA_PRI\" APPEND)$" CMakeLists.txt && python3 -I -c "import json, sys; cc = json.load(open(\"build/compile_commands.json\")); w = [e for e in cc if \"/wolfssl\" in e[\"file\"]]; sys.exit(0 if w and all(\"-DNO_WOLFSSL_ESP32_CRYPT_RSA_PRI\" in e[\"command\"] for e in w) else 1)" && ! strings build/whm_bringup.bin | grep -q "calculate r_inv failed" && ! strings build/whm_bringup.bin | grep -q "failed to calculate mp_mod()" && strings build/whm_bringup.bin | grep -q "crypto arena: %lu B free (largest %lu), least %lu" && strings build/whm_bringup.bin | grep -q "; the crypto arena %u B free (largest %u, least %u)" && grep -q "^static bool wolf_arena_info(uint32_t \*fr, uint32_t \*big, uint32_t \*mn)$" components/whssh/wh_ssh.c'
g "THE PANEL'S LINE (0.76.0-rc9): media status (and GET /stream/status) prints the panel's own line - its uptime, internal RAM free, least-ever and largest block, PSRAM free, RSSI - and every allocation that failed (internal or PSRAM, counted by IDF's failed-allocation hook; the last one's size, caps and caller); tools/whm_watch.py reads it every second beside a cast and flags RAM, failed allocations and re-anchors (with why); behaviour: the virtual fleet's cast, whm_watch beside it (every panel drew them, no second cut, every panel answering, its RAM said)" \
  'grep -q "^static void panel_line(void)$" main/whm_media.c && grep -q "^static void alloc_failed(size_t n, uint32_t caps, const char \*fn)$" main/whm_media.c && grep -q "^        s_af_hooked = heap_caps_register_failed_alloc_callback(alloc_failed) == ESP_OK;$" main/whm_media.c && strings build/whm_bringup.bin | grep -q "^panel: up %lu s; internal RAM %u B free (least %u, largest %u); PSRAM %u KB free; RSSI %d$" && strings build/whm_bringup.bin | grep -q "allocations failed: %lu internal, %lu PSRAM" && grep -q "^    \"panel\": (r\"^panel: up (\\\\d+) s; internal RAM" tools/whm_watch.py && grep -q "^REWHY = " tools/whm_watch.py && python3 -I -m py_compile tools/whm_watch.py && grep -q "^vfleet: PASS  strips: tools/whm_watch.py, beside it, saw every panel draw them, no second cut, every panel answering, its RAM said" "$FB/vcast.txt"'
g "THE RING AND THE SOUND'S SLOTS (0.76.0-rc9): the live ring holds a lead of up to 1 s at 30 fps (WHM_LIVE_SLOTS 34, in PSRAM - internal RAM untouched), the sound's slots 96 (1.92 s: past the 1.5 s a bundle may come ahead, asserted at build), whmcast's --lead no more than the ring holds ((0.76.0-rc10) the slots and the ahead limit the panels say: THE CUSHION)" \
  'grep -q "^#define WHM_LIVE_LEAD_MAX_MS 1000$" main/whm_media.h && grep -q "^#define WHM_LIVE_SLOTS      (WHM_LIVE_LEAD_MAX_MS \* WHM_LIVE_MAX_FPS / 1000 + 4)$" main/whm_media.h && grep -q "^EXT_RAM_BSS_ATTR static lv_slot_t s_sl\[WHM_LIVE_SLOTS\];$" main/whm_media.c && a=$(nm build/whm_bringup.elf | awk "\$3 == \"s_sl\" { print \$1 }") && case "$a" in 3c*|3d*) true;; *) false;; esac && grep -q "^#define LA_SLOTS        96 " main/mp3_player.c && grep -q "^_Static_assert((LA_SLOTS - WHM_LA_POST_MAX) \* 20 > WHM_LIVE_AHEAD_MS,$" main/mp3_player.c && grep -q "^LEAD_MAX_MS = 1400 " tools/whmcast.py'
# ---- end 0.76.0-rc9 -------------------------------------------------------
# ---- 0.76.0-rc10: the cushion, the holds, ssh's memory (the owner, on rc9's
# probe: "implement rc10 and fix our bugs. we would like to maximize
# performance and quality both" - "be thorough and meticulous"). rc9's
# probe (whm-probe-rc9-003556): every panel's replies held 1.0-1.5 s at a
# time (2-5 s now and then), all three panels at once, the watcher's too,
# with or without a cast; rc9's 800 ms lead lost every frame behind a hold
# (34-153 of 400 a panel in 8 of 9 runs; the motion clip 400 of 400), and
# its adaptive quality took each hold for a slow link (35 in every run but
# one). ssh worked on One and Two, but each handshake took the panels'
# internal RAM from 43 KB to 10 KB: wolfCrypt_Init's memory tracker
# replaced the crypto arena's allocators. Proven on 0.76.0-rc9 (9e77199):
# the sshkeys test's two rc10 checks fail there, the tools test's six, the
# page test's one (its frames 859 ms ahead: 600 and the sound's ~260).
g "THE CRYPTO ARENA REALLY USED (0.76.0-rc10; rc9's probe: one ssh to each panel took its internal RAM from 43 KB to 10 KB, rc8's One to 1 KB - the hardware maths' allocations failing, \"failed to calculate mp_mod()\"): WOLFSSL_TRACK_MEMORY makes wolfCrypt_Init's first call install wolfSSL's memory tracker as the allocators (pvPortMalloc: internal RAM), and wolfSSH_Init made it after the crypto arena's were set - replacing them; now wolfCrypt_Init first, then the arena's, then wolfSSH_Init (its wolfCrypt_Init a no-op past the first), checked with wolfSSL_GetAllocators and said by 'ssh'; behaviour: SSH KEYS (a stand-in wolfCrypt_Init that installs a tracker as the real one does: the arena's allocators stay)" \
  'grep -q "^#include <wolfssl/wolfcrypt/wc_port.h>   /\* (rc10) wolfCrypt_Init, first \*/$" components/whssh/wh_ssh.c && grep -A1 "^    if (wolfCrypt_Init() != 0) { ESP_LOGE(TAG, \"wolfCrypt_Init failed\"); return; }$" components/whssh/wh_ssh.c | grep -q "^    wolfSSL_SetAllocators(wh_wolf_malloc, wh_wolf_free, wh_wolf_realloc);$" && grep -A1 "^    wolfSSL_SetAllocators(wh_wolf_malloc, wh_wolf_free, wh_wolf_realloc);$" components/whssh/wh_ssh.c | grep -q "^    if (wolfSSH_Init() != WS_SUCCESS)" && [ "$(grep -c "wolfSSL_SetAllocators(" components/whssh/wh_ssh.c)" = 1 ] && grep -q "        s_alloc_arena = wolfSSL_GetAllocators(&m, &f, &r) == 0 && m == wh_wolf_malloc &&" components/whssh/wh_ssh.c && grep -q "^idf_build_set_property(COMPILE_DEFINITIONS \"WOLFSSL_TRACK_MEMORY\" APPEND)$" CMakeLists.txt && strings build/whm_bringup.bin | grep -q "wolfSSL allocates there (rc10)" && grep -q "^  ok    (rc10) wolfSSL allocates in the crypto arena after wh_ssh_start" "$SP/sshkeys.txt" && grep -q "^  ok    (rc10) .ssh. says wolfSSL allocates in the crypto arena" "$SP/sshkeys.txt"'
g "THE CUSHION (0.76.0-rc10; rc9's probe: replies held 1.0-1.5 s, rc9's 800 ms lead lost every frame behind a hold): GET /stream/clock also says the panel's ring (slots) and the furthest ahead a due may be; whmcast's lead for a file is as far as the ring holds at the fps (4 slots spare), never past the ahead limit less 200 ms, at most 1300 ms - 1300 at 10-20 fps, 1000 at 30; the sound its own 1300 (its slots reach 1.5 s); the page's 1000 (the ring at 30 fps; --lead 600 for a camera); a panel that does not say its ring is taken as rc9's (34, 1500); behaviour: VIDEO TOOLS (the leads, and both reaching every panel that far ahead; a smaller ring sets the fleet's), VIDEO PAGE (the page's frames 1000 ms ahead), the virtual fleet's cast (every panel said its ring, the lead fits it)" \
  'grep -q "    snprintf(b, sizeof(b), \"tsf %lld\\\\nslots %d\\\\nahead %d\\\\n\", (long long)t," main/http_svc.c && grep -q "             WHM_LIVE_SLOTS, WHM_LIVE_AHEAD_MS);" main/http_svc.c && grep -q "^LEAD_CAP_MS = 1300 " tools/whmcast.py && grep -q "^SOUND_LEAD_MS = 1300 " tools/whmcast.py && grep -q "^PAGE_LEAD_MS = 1000 " tools/whmcast.py && grep -q "^RING_SLOTS = 34 " tools/whmcast.py && grep -q "^AHEAD_MS = 1500 " tools/whmcast.py && grep -q "^    def fit_lead(self, fps, want_ms):$" tools/whmcast.py && grep -q "^#define WHM_LIVE_SLOTS      (WHM_LIVE_LEAD_MAX_MS \* WHM_LIVE_MAX_FPS / 1000 + 4)$" main/whm_media.h && grep -q "^  ok    (rc10) the lead fits the panels. ring: 1300 ms at 10 fps" "$SP/tools.txt" && grep -q "^  ok    (rc10) ...at 30 fps 1000 ms" "$SP/tools.txt" && grep -q "^  ok    (rc10) ...a panel whose ring is smaller (20 slots)" "$SP/tools.txt" && grep -q "^  ok    (rc10) ...an rc9 panel (it does not say its ring)" "$SP/tools.txt" && grep -q "^  ok    (rc10) the page through --serve: its frames reach every panel 1000 ms ahead" "$SP/page.txt" && grep -q "^vfleet: PASS  strips: (rc10) every panel said its ring (34 frames, 1500 ms ahead)" "$FB/vcast.txt"'
g "A HOLD IS NOT A SLOW LINK (0.76.0-rc10; rc9's probe: the quality fell to 35 in every run but one, 98-150 frames a panel coded again smaller - each hold, and every frame behind it, taken for a slow link): an upload over 300 ms and 6 x the panel's usual is a hold - it moves no quality, no byte cap, no average, nor do the frames coded before it ended; the byte cap from a fit of the uploads not held (latency + bytes / bandwidth: what goes in 80% of an interval after the latency; none while the sizes do not vary) - rc9 divided the bytes by the whole upload, latency and all; the figures count the holds; behaviour: VIDEO TOOLS (every panel held 1 s at once, twice: every frame reaches every panel, the quality stays 90 - rc9: 26 of 30 and 70; the cap 6250 B from 15 ms + 4 ms a KB at 20 fps; a slow link still steps down, one stall one step at most)" \
  'grep -q "^    HOLD_MS = 300 " tools/whmcast.py && grep -q "^                self.hold_seq = fl.seq            # nor do the frames coded before it ended$" tools/whmcast.py && grep -q "^        if seq is not None and seq <= self.hold_seq:$" tools/whmcast.py && grep -q "^    def fit_link(self, iv):$" tools/whmcast.py && ! grep -q "bpms" tools/whmcast.py && grep -q "^  ok    (rc10) every panel held 1 s at once, twice: every frame reached every panel" "$SP/tools.txt" && grep -q "^  ok    (rc10) the byte cap from the link: 15 ms + 4 ms a KB at 20 fps" "$SP/tools.txt" && grep -q "^  ok    (rc9) adaptive quality: Two.s slow link takes its quality down to --qmin" "$SP/tools.txt" && grep -q "^  ok    (rc9) one stall is not a slow link" "$SP/tools.txt"'
g "THE PAGE'S ANCHOR FROM ITS FRAMES (0.76.0-rc10, found testing THE CUSHION): --serve anchored the page's timeline on whichever came first; a sound bundle comes ~200 ms and more after its first packet's pts, so an anchor it set put every frame after it ~220 ms further ahead than the lead (1224 ms of 1000 - at 30 fps 37 frames of the ring's 34 slots; rc9: 859 of 600), under the 300 ms that re-anchors; now an anchor the sound sets is provisional and the first frame sets it again when it is over 30 ms off; behaviour: VIDEO PAGE (the frames 1000 ms ahead, +-30)" \
  'grep -q "^            if abs(obs - lead) > (30000 if g.get(\"prov\") else 300000):$" tools/whmcast.py && grep -q "^            g\[\"prov\"\] = True                          # the sound set it: until a frame comes$" tools/whmcast.py && grep -q "^  ok    (rc10) the page through --serve: its frames reach every panel 1000 ms ahead, the frames setting the anchor" "$SP/page.txt"'
# ---- end 0.76.0-rc10 ------------------------------------------------------
g "#12/#5: strip index loaded before use; media through the pattern-hold path" \
  'grep -q "uint8_t whm_ui_strip_idx(void) { wander_load(); return s_w_idx; }" main/ui.c && grep -q "(void)whm_ui_pattern_set(\"media\");" main/ui.c'
g "#15/#16: fleet play from exec_at; one media verb; .whm in the manifest; frames and uploads need the write token (0.74.2: the window is gone)" \
  'grep -q "int64_t base = whm_sync_exec_at();" main/whm_media.c && grep -q "return whm_media_cmd(argc, argv);" main/console.c && grep -q "strcasecmp(dot, \".whm\") != 0)) continue;" main/http_svc.c && grep -A3 "^static esp_err_t h_frame(httpd_req_t \*req)" main/http_svc.c | grep -q "if (!tok_ok(req))" && grep -q "if (!tok_ok(r)) { \*why = TOK_REFUSAL; return \"401 Unauthorized\"; }" main/http_svc.c && ! grep -q "whm_http_upload_open" main/http_svc.c'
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
g "THE MAIN TASK'S STACK (rc12; the virtual fleet's A15 found no gate measured it): IDF's main_task and app_main, which never returns (telemetry every 5 s), fit the build's CONFIG_ESP_MAIN_TASK_STACK_SIZE with 1 KB to spare" \
  'grep -q "(\"main_task\", " tools/gates/stackcheck.py && grep -q "^PASS  main_task " "$SP/stack.txt"'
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

"""Worst-case stack depth of the mp3 / DJ tasks, and of every task that runs
mp3 console verbs, measured from the COMPILED code (0.73.3).

Why: bf_pump ran a 4 KB stack with a 2,304 B buffer on it - a 2,352 B frame
before its first call - and any printf the engine reached added 1.7-2.7 KB:
5,024 B on 4,096. Every DJ follower that stepped rebooted. Nobody had
measured. This gate measures.

Method (Xtensa windowed ABI): a function's frame is the immediate of its
`entry a1, N`; call edges are the R_XTENSA_ASM_EXPAND relocations of the
assembler's l32r+callx8 pairs (static callees appear as .text.<name>);
function-pointer calls are followed only through EXTRA below, named from
the sources. Abort paths are excluded (they run once, on the way down);
logging is NOT. Duplicate static names keep the largest frame.

usage (repo root, after a build): python3 -I tools/gates/stackcheck.py
exit 0 = every task fits with MARGIN bytes to spare (interrupt frame,
FPU save area, slack).

AN ESTIMATE, NOT A BOUND (0.74.2-rc8, the rc7 audit's I-5): a call made
through a pointer counts only where EXTRA names it, a cycle is cut where
the walk meets it, IDF's own error logs are not followed, and interrupt
frames are left to MARGIN. On the rc7 bench whm_sync_tx (announce_task)
used 2,520 B of its 4,096 ('mem tasks' high-water) where this printed a
worst of 2,416 B - on a member, where the path it named (the anchor's key
wrap) does not run: the 1,024 B MARGIN covered the gap. What it misses
there is not found yet. Compare its figures with 'mem tasks' on hardware.
"""
import glob, os, re, shutil, subprocess, sys

MARGIN = 1024

# (entry function, file the size is created in, regex capturing the size)
TASKS = [
    ("bf_pump_task",    "main/mp3_player.c", r'xTaskCreateWithCaps\(bf_pump_task,\s*"bf_pump",\s*(\w+)'),
    ("bf_client_task",  "main/mp3_player.c", r'xTaskCreateWithCaps\(bf_client_task,\s*"bf_cli",\s*(\w+)'),
    ("dj_server_task",  "main/mp3_player.c", r'xTaskCreateWithCaps\(dj_server_task,\s*"dj_srv",\s*(\w+)'),
    # 0.76.0-rc4: the live sound's pump - the Opus decoder (libopus, its
    # pseudo-stack in PSRAM: no VLA frames) and the engine
    ("la_pump_task",    "main/mp3_player.c", r'xTaskCreate(?:PinnedToCore)?WithCaps\(la_pump_task,\s*"la_pump",\s*(\w+)'),
    ("player_task",     "main/mp3_player.c", r'xTaskCreatePinnedToCore\(player_task,\s*"whm_mp3",\s*(\w+)'),
    ("fleet_exec_task", "main/sync.c",       r'xTaskCreate\(fleet_exec_task,\s*"fleet_exec",\s*(\w+)'),
    ("whm_repl_task",   "main/console.c",    r'xTaskCreatePinnedToCore\(whm_repl_task,\s*"whm_repl",\s*(\w+)'),
    ("wl_exec_task",    "main/whlink_glue.c", r'xTaskCreate\(wl_exec_task,\s*"wl_exec",\s*(\w+)'),
    ("ssh_task",        "components/whssh/wh_ssh.c", r'wh_task_start_\("ssh",\s*ssh_task,\s*(\w+)'),
    # 0.74.2 (the 0.74.1 review's #8): the tasks the media and walker code
    # run on - the display task, the sync receiver, the display task's
    # console drain - and, below, every HTTP handler on the httpd task
    ("whm_ui_task",     "main/bringup_main.c", r'xTaskCreatePinnedToCore\(whm_ui_task,\s*"whm_ui",\s*(\w+)'),
    ("recv_task",       "main/sync.c",       r'xTaskCreatePinnedToCore\(recv_task,\s*"whm_sync_rx",\s*(\w+)'),
    ("dq_task",         "main/whm_defer.c",  r'xTaskCreateWithCaps\(dq_task,\s*"whm_cout",\s*(\w+)'),
    # rc6: the fleet's firmware, one stream task per pulling panel
    ("fw_stream_task",  "main/http_svc.c",   r'xTaskCreatePinnedToCoreWithCaps\(fw_stream_task,\s*"fw_tx",\s*(\w+)'),
    # rc7: the sender - the display task's packets, sealed and sent here
    ("net_tx_task",     "main/sync.c",       r'xTaskCreatePinnedToCoreWithCaps\(net_tx_task,\s*"whm_net_tx",\s*(\w+)'),
    ("announce_task",   "main/sync.c",       r'xTaskCreateWithCaps\(announce_task,\s*"whm_sync_tx",\s*(\w+)'),
    # rc9: the anchor's signed 'keys' lines, from a task of their own
    ("keys_tx_task",    "main/sync.c",       r'xTaskCreatePinnedToCoreWithCaps\(keys_tx_task,\s*"whm_keys_tx",\s*(\w+)'),
    # 0.76.0-rc3: the live sender - a cast's fan-out, off httpd
    ("live_tx_task",    "main/sync.c",       r'xTaskCreatePinnedToCoreWithCaps\(live_tx_task,\s*"whm_live_tx",\s*(\w+)'),
    # 0.76.0-rc11: the stream - a cast's records, taken off httpd (THE STREAM)
    ("push_task",       "main/http_svc.c",   r'xTaskCreatePinnedToCoreWithCaps\(\s*push_task,\s*"push_rx",\s*(\w+)'),
    # 0.76.0-rc6: 'media txbench' - its sender and its second sender
    ("txb_task",        "main/sync.c",       r'xTaskCreatePinnedToCoreWithCaps\(txb_task,\s*"whm_txb",\s*(\w+)'),
    ("txb_helper",      "main/sync.c",       r'xTaskCreatePinnedToCoreWithCaps\(txb_helper,\s*"whm_txb2",\s*(\w+)'),
    # rc12: the main task - IDF's main_task, which calls app_main; app_main
    # never returns (telemetry every 5 s). Its size is the build's own
    # config (ESP_TASK_MAIN_STACK). Until rc12 no gate measured it (the
    # virtual fleet's A15 found the gap; on the bench at rc7 'mem tasks'
    # showed 2,156 B of its 4,608 left)
    ("main_task",       "build/config/sdkconfig.h", r'#define CONFIG_ESP_MAIN_TASK_STACK_SIZE (\d+)'),
]
# the httpd task: IDF's server loop up to the handler call (httpd_uri calls
# uri->handler), then each handler http_svc.c registers
HTTPD_SIZE = ("main/http_svc.c", r'cfg\.stack_size = (\d+);')
HTTPD_PRE = ["httpd_thread", "httpd_server", "httpd_sess_enum",
             "httpd_process_session", "httpd_sess_process", "httpd_req_new",
             "httpd_parse_req", "httpd_uri"]
HTTPD_REG = re.compile(r'\.handler = (h_\w+)')
CONSOLE_TASKS = {"fleet_exec_task", "whm_repl_task", "wl_exec_task", "ssh_task"}

EXTRA = {   # function-pointer edges, from the sources
    "esp_codec_dev_write": ["_i2s_data_write"],
    "esp_codec_dev_open": ["_i2s_data_open", "_i2s_data_set_fmt", "_i2s_data_enable",
                           "es8311_open", "es8311_set_fs", "es8311_enable", "es8311_start"],
    "esp_codec_dev_close": ["_i2s_data_close", "_i2s_data_enable", "es8311_close", "es8311_enable"],
    "esp_codec_dev_set_out_vol": ["es8311_set_vol"],
    "es8311_write_reg": ["_i2c_ctrl_write_reg"],
    "es8311_read_reg": ["_i2c_ctrl_read_reg"],
    "_write_r": ["esp_vfs_write"],
    # an unbuffered stream's write (and a write the size of a full buffer)
    # goes straight to the stream's writer: fcwriter for a cookie stream -
    # the SSH channels are unbuffered (rc6; until then only the flush path)
    "__sfvwrite_r": ["__swrite", "fcwriter"],
    "__swrite": ["_write_r"],
    "__sprint_r": ["__sfvwrite_r"],
    # the console's command table: EVERY verb (0.74.2 review #9 - this was
    # the mp3 and media verbs only), read from console.c's k_cmds below
    # 0.74.2 (review #8): newlib stdio -> VFS -> FAT -> SDMMC, as the media
    # code and the uploads use them (from the review's own extension)
    "__srefill_r": ["__sread"], "__sread": ["_read_r"], "_read_r": ["esp_vfs_read"],
    "esp_vfs_read": ["vfs_fat_read"],
    "_fseeko_r": ["__sseek"], "_fseek_r": ["_fseeko_r"], "__sseek": ["_lseek_r"],
    "_lseek_r": ["esp_vfs_lseek"], "esp_vfs_lseek": ["vfs_fat_lseek"],
    "_fopen_r": ["_open_r"], "_open_r": ["esp_vfs_open"], "esp_vfs_open": ["vfs_fat_open"],
    "_fclose_r": ["__sclose"], "__sclose": ["_close_r"], "_close_r": ["esp_vfs_close"],
    "esp_vfs_close": ["vfs_fat_close"],
    "_fstat_r": ["esp_vfs_fstat"], "esp_vfs_fstat": ["vfs_fat_fstat"],
    "_stat_r": ["esp_vfs_stat"], "esp_vfs_stat": ["vfs_fat_stat"],
    "_unlink_r": ["esp_vfs_unlink"], "esp_vfs_unlink": ["vfs_fat_unlink"],
    "_rename_r": ["esp_vfs_rename"], "esp_vfs_rename": ["vfs_fat_rename"],
    "opendir": ["vfs_fat_opendir"], "readdir": ["vfs_fat_readdir"],
    "ff_disk_read": ["ff_sdmmc_read"], "ff_disk_write": ["ff_sdmmc_write"],
    "ff_disk_ioctl": ["ff_sdmmc_ioctl"], "ff_disk_status": ["ff_sdmmc_status"],
    "sdmmc_send_cmd": ["sdmmc_host_do_transaction"],
    # a write may be a file's (an upload), not only the console's
    "esp_vfs_write": ["uart_write", "console_write", "usb_serial_jtag_write",
                      "vfs_fat_write"],
    # a stream's writes and flushes go through its own writer: for a
    # fopencookie stream that is fcwriter, which calls the cookie's - per
    # task, below (0.74.2 review #9: nothing reached fcwriter before)
    "__sflush_r": ["__swrite", "fcwriter"],
    "_vfprintf_r": ["__sprint_r"],
    # ESP_LOG's print pointer: the SSH log tee is installed at boot
    # (whssh_log_hook_init), and formats every line a second time
    "esp_log": ["esp_log_va", "vprintf", "tee_vprintf"],
    "esp_log_va": ["vprintf", "tee_vprintf"],
    "esp_log_writev": ["vprintf", "tee_vprintf"],
    "esp_log_write": ["esp_log_writev"],
    # rc6: esp_http_client's transport is called through the transport's
    # own pointers (tcp_transport/transport_ssl.c) - until rc6 nothing past
    # esp_transport_connect/read/write was counted: 'sync media', 'ota',
    # the mp3 pulls - every HTTP client path ended there. Plain TCP only:
    # every URL the firmware builds is http://, and 'ota' refuses https
    # (rc6) - TLS's certificate checks measured 4,432 B on fleet_exec
    "esp_transport_connect": ["tcp_connect"],
    "esp_transport_read": ["tcp_read"],
    "esp_transport_write": ["tcp_write"],
    "esp_transport_poll_read": ["base_poll_read"],
    "esp_transport_poll_write": ["base_poll_write"],
    "esp_transport_close": ["base_close"],
    "esp_transport_destroy": ["base_destroy"],
}
# the cookie writers a task's own streams have: the display task's deferred
# stdout (whm_defer.c), the SSH session's channel (wh_ssh.c - an exec'd or
# shell line's stdout and stderr). Every other task writes the console VFS.
WRITERS = {"whm_ui_task": ["dq_write"],
           "ssh_task": ["ssh_cookie_write_raw", "ssh_cookie_write"],
           # rc6: a fleet line from another panel runs with stdout teed
           "fleet_exec_task": ["fres_write"]}
DEAD = {"__assert_func", "abort", "esp_system_abort", "panic_abort",
        "esp_panic_handler", "__stack_chk_fail", "_esp_error_check_failed",
        # newlib's printf for an UNBUFFERED stream with a file descriptor
        # (a 2nd formatter and its 1 KB buffer on the stack): _vfprintf_r
        # calls it only when the stream is written unbuffered AND its _file
        # is >= 0 (rc6, in the linked image: l16si _file, bltz - before the
        # call). None is: IDF fopen()s stdout and stderr and __smakebuf_r
        # buffers them at their first write, at boot (LINE-buffered: the
        # console VFS fstat reports S_IFCHR, usb_serial_jtag_vfs.c); SD
        # files are fully buffered; stdin is _IONBF but only read; the SSH
        # channels (wh_ssh.c) are _IONBF fopencookie streams, whose _file is
        # -1 (_fopencookie_r stores it). ionbf_check() fails the gate on any
        # other _IONBF or setbuf in main/ or components/. Until rc6 this
        # said stdin was the only _IONBF in the tree. IDF 5.5.2, esp-14.2.0.
        "__sbprintf"}
# every _IONBF in main/ and components/, by file and line text (rc6)
IONBF_OK = {("main/console.c", "setvbuf(stdin, NULL, _IONBF, 0);"),
            ("components/whssh/wh_ssh.c", "setvbuf(chan, NULL, _IONBF, 0);")}

HDR = re.compile(r"^([0-9a-f]{8}) <([^>]+)>:$")
ENT = re.compile(r"^\s*[0-9a-f]+:\s+entry\s+a1,\s*(0x[0-9a-f]+|\d+)")
EXP = re.compile(r"R_XTENSA_ASM_EXPAND\s+([A-Za-z_.$][\w.$]*)")


def die(msg):
    print("STACKCHECK: " + msg)
    sys.exit(2)


def ionbf_check(root="."):
    """DEAD's __sbprintf holds while no stream written through a file
    descriptor is unbuffered: an _IONBF or setbuf() not in IONBF_OK fails"""
    srcs = []
    for d in ("main", "components"):
        srcs += glob.glob(os.path.join(root, d, "**", "*.[ch]"), recursive=True)
    for path in sorted(srcs):
        rel = os.path.relpath(path, root).replace(os.sep, "/")
        with open(path, errors="replace") as f:
            for i, line in enumerate(f, 1):
                t = line.strip()
                if ("_IONBF" in t and (rel, t) not in IONBF_OK) or \
                        re.search(r"\bsetbuf(fer)?\s*\(", t):
                    die(f"{rel}:{i}: '{t}' - an unbuffered stream: newlib's "
                        "__sbprintf (DEAD) is live for one written through a "
                        "file descriptor; measure it, or name it in IONBF_OK")
    ssh = open(os.path.join(root, "components/whssh/wh_ssh.c")).read()
    n = ssh.count("setvbuf(chan, NULL, _IONBF, 0);")
    if n != ssh.count("FILE *chan = fopencookie(ssh, \"w\","):
        die("wh_ssh.c: an unbuffered 'chan' that is not a fopencookie stream")
    return n


def find_objdump():
    od = shutil.which("xtensa-esp32s3-elf-objdump")
    if od:
        return od
    hits = sorted(glob.glob(os.path.expanduser(
        "~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-objdump")))
    if hits:
        return hits[-1]
    die("xtensa-esp32s3-elf-objdump not found - source the IDF export.sh "
        "(it puts the toolchain on PATH) or install ESP-IDF 5.5.2")


def archives():
    if not os.path.isfile("build/whm_bringup.map"):
        die("no build/whm_bringup.map - build the firmware first")
    arcs = sorted(glob.glob("build/esp-idf/**/*.a", recursive=True))
    tool = sorted(set(re.findall(r"(/[^\s()]*/lib(?:c|m|gcc)\.a)",
                                 open("build/whm_bringup.map").read())))
    if not arcs or not tool:
        die("no archives found under build/ or in the link map")
    return arcs + tool


# OUR LOGGING, NOT IDF'S ERROR TAILS (0.74.2-rc4, review #9). With ESP_LOG's
# print pointer followed (above), every IDF driver's error log - deep in an
# SD write or a cache-alignment check - added a second formatter to every
# path: no 4 KB console task could pass, though those logs fire only when
# the driver is failing. The rule: a log call from our own code (main and
# our components) is followed; one from IDF's or newlib's internals is not.
OURS = ("libmain.a", "libwhssh.a", "libwhlink.a", "libwhpad.a")
LOGS = {"esp_log", "esp_log_va", "esp_log_write", "esp_log_writev"}


def parse(objdump, arcs):
    fr, calls = {}, {}
    mine = set()
    cur = None
    for a in arcs:
        out = subprocess.run([objdump, "-dr", "--no-show-raw-insn", a],
                             capture_output=True, text=True, errors="replace").stdout
        ours = os.path.basename(a) in OURS
        for line in out.splitlines():
            m = HDR.match(line)
            if m:
                cur = m.group(2)
                calls.setdefault(cur, set())
                if ours:
                    mine.add(cur)
                continue
            if cur is None:
                continue
            e = ENT.match(line)
            if e:
                v = int(e.group(1), 0)
                if fr.get(cur) is None or v > fr[cur]:
                    fr[cur] = v
                continue
            x = EXP.search(line)
            if x:
                t = x.group(1)
                if t.startswith(".text."):
                    t = t[6:]
                if not t.startswith("."):
                    calls[cur].add(t)
    for k, v in EXTRA.items():
        calls.setdefault(k, set()).update(t for t in v if t in fr or t in calls)
    for g, cs in calls.items():                  # IDF's own log calls
        if g not in mine and g not in LOGS:
            cs -= LOGS
    return fr, calls


def stack_size(path, rx):
    src = open(path).read()
    m = re.search(rx, src)
    if not m:
        die(f"task creation not found in {path}: {rx}")
    tok = m.group(1)
    if tok.isdigit():
        return int(tok)
    d = re.search(r"#define\s+%s\s+(\d+)" % re.escape(tok), src)
    if not d:
        die(f"{tok} is not a numeric #define in {path}")
    return int(d.group(1))


# ORDER (0.74.2-rc3): the walk cuts a cycle where it meets it, and what a
# cut hides depends on the order the callees are tried - with Python's
# randomized string hashing, the same build gave 3,840 B on one run and
# 4,256 B on the next for the display task. Every chain is now walked in
# fixed orders (sorted, reversed, six seeded shuffles) and the deepest is
# kept: the same answer every run, and the cut hides less.
ORDERS = 8


def ordered(xs, k):
    xs = sorted(xs)
    if k == 1:
        xs.reverse()
    elif k > 1:
        import random
        random.Random(k).shuffle(xs)
    return xs


def console_verbs():
    src = open("main/console.c").read()
    i = src.find("static const cmd_ent_t k_cmds[] = {")
    if i < 0:
        die("console.c: the k_cmds table not found")
    j = src.find("\n};", i)
    verbs = sorted(set(re.findall(r"\b(cmd_\w+)\s*\}", src[i:j])))
    if len(verbs) < 20:
        die("console.c: only %d verbs read from k_cmds" % len(verbs))
    return verbs


def main():
    ionbf_check()
    objdump = find_objdump()
    fr, calls = parse(objdump, archives())
    verbs = console_verbs()
    missing = [v for v in verbs if v not in fr]
    if missing:
        die("console verbs not in the compiled objects: " + " ".join(missing))
    calls.setdefault("esp_console_run", set()).update(verbs)
    sys.setrecursionlimit(100000)

    def to(root, target):
        """deepest frame sum on a path root -> target (target excluded)"""
        best = None
        for k in range(ORDERS):
            r = to1(root, target, k)
            if r is not None and (best is None or r[0] > best[0]):
                best = r
        return best

    def to1(root, target, k):
        memo, onpath = {}, set()

        def go(g):
            if g == target:
                return (0, [])
            if g in memo:
                return memo[g]
            if g in onpath or g in DEAD:
                return None
            onpath.add(g)
            best = None
            for c in ordered(calls.get(g, ()), k):
                d = go(c)
                if d is not None and (best is None or d[0] > best[0]):
                    best = d
            onpath.discard(g)
            r = None if best is None else (
                (fr.get(g) or 0) + best[0], [(g, fr.get(g) or 0)] + best[1])
            memo[g] = r
            return r
        return go(root)

    def chain(root, allow_console):
        best = (0, [])
        for k in range(ORDERS):
            r = chain1(root, allow_console, k)
            if r[0] > best[0]:
                best = r
        return best

    def chain1(root, allow_console, k):
        memo, onpath = {}, set()

        def go(g):
            if g in memo:
                return memo[g]
            if g in onpath or g in DEAD:
                return (0, [])
            if g == "esp_console_run" and not allow_console:
                return (fr.get(g) or 0, [(g, fr.get(g) or 0)])
            onpath.add(g)
            best = (0, [])
            for c in ordered(calls.get(g, ()), k):
                d = go(c)
                if d[0] > best[0]:
                    best = d
            onpath.discard(g)
            r = ((fr.get(g) or 0) + best[0], [(g, fr.get(g) or 0)] + best[1])
            memo[g] = r
            return r
        return go(root)

    def writers(task):
        calls["fcwriter"] = set(w for w in WRITERS.get(task, ())
                                if w in fr or w in calls)

    bad = 0
    for fn, path, rx in TASKS:
        if fn not in fr:
            die(f"{fn} not found in the compiled objects")
        writers(fn)
        size = stack_size(path, rx)
        if fn in CONSOLE_TASKS:           # the mp3 verbs, via the console
            pre = to(fn, "esp_console_run")
            if pre is None:
                die(f"{fn} never reaches esp_console_run")
            sub, sp = chain("esp_console_run", True)
            tot, p = pre[0] + sub, pre[1] + sp
        else:
            tot, p = chain(fn, False)
        ok = tot + MARGIN <= size
        bad += not ok
        print(f"{'PASS' if ok else 'FAIL'}  {fn:<16} worst {tot:>6} B + {MARGIN} margin "
              f"vs stack {size:>6} B  ({size - tot:+d})  via "
              + " > ".join(n for n, _ in p[:6]) + (" > ..." if len(p) > 6 else ""))
    writers("httpd")
    hsize = stack_size(*HTTPD_SIZE)
    for f in HTTPD_PRE:
        if f not in fr:
            die(f"httpd prefix {f} not found in the compiled objects")
    pre = sum(fr.get(f) or 0 for f in HTTPD_PRE)
    hs = sorted(set(HTTPD_REG.findall(open(HTTPD_SIZE[0]).read())))
    if not hs:
        die("no registered handlers found in " + HTTPD_SIZE[0])
    for h in hs:
        if h not in fr:
            die(f"handler {h} not found in the compiled objects")
        sub, sp = chain(h, False)
        tot = pre + sub
        ok = tot + MARGIN <= hsize
        bad += not ok
        print(f"{'PASS' if ok else 'FAIL'}  httpd>{h:<10} worst {tot:>6} B + {MARGIN} margin "
              f"vs stack {hsize:>6} B  ({hsize - tot:+d})  via httpd ({pre} B) > "
              + " > ".join(n for n, _ in sp[:5]) + (" > ..." if len(sp) > 5 else ""))
    print("STACKCHECK: " + ("ALL PASS" if not bad else f"{bad} TASK(S) OVER BUDGET"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()

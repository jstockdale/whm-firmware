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
"""
import glob, os, re, shutil, subprocess, sys

MARGIN = 1024

# (entry function, file the size is created in, regex capturing the size)
TASKS = [
    ("bf_pump_task",    "main/mp3_player.c", r'xTaskCreateWithCaps\(bf_pump_task,\s*"bf_pump",\s*(\w+)'),
    ("bf_client_task",  "main/mp3_player.c", r'xTaskCreateWithCaps\(bf_client_task,\s*"bf_cli",\s*(\w+)'),
    ("dj_server_task",  "main/mp3_player.c", r'xTaskCreateWithCaps\(dj_server_task,\s*"dj_srv",\s*(\w+)'),
    ("player_task",     "main/mp3_player.c", r'xTaskCreatePinnedToCore\(player_task,\s*"whm_mp3",\s*(\w+)'),
    ("fleet_exec_task", "main/sync.c",       r'xTaskCreate\(fleet_exec_task,\s*"fleet_exec",\s*(\w+)'),
    ("whm_repl_task",   "main/console.c",    r'xTaskCreatePinnedToCore\(whm_repl_task,\s*"whm_repl",\s*(\w+)'),
    ("wl_exec_task",    "main/whlink_glue.c", r'xTaskCreate\(wl_exec_task,\s*"wl_exec",\s*(\w+)'),
    ("ssh_task",        "components/whssh/wh_ssh.c", r'wh_task_start_\("ssh",\s*ssh_task,\s*(\w+)'),
]
CONSOLE_TASKS = {"fleet_exec_task", "whm_repl_task", "wl_exec_task", "ssh_task"}

EXTRA = {   # function-pointer edges, from the sources
    "esp_codec_dev_write": ["_i2s_data_write"],
    "esp_codec_dev_open": ["_i2s_data_open", "_i2s_data_set_fmt", "_i2s_data_enable",
                           "es8311_open", "es8311_set_fs", "es8311_enable", "es8311_start"],
    "esp_codec_dev_close": ["_i2s_data_close", "_i2s_data_enable", "es8311_close", "es8311_enable"],
    "esp_codec_dev_set_out_vol": ["es8311_set_vol"],
    "es8311_write_reg": ["_i2c_ctrl_write_reg"],
    "es8311_read_reg": ["_i2c_ctrl_read_reg"],
    "esp_vfs_write": ["uart_write", "console_write", "usb_serial_jtag_write"],
    "_write_r": ["esp_vfs_write"],
    "__sfvwrite_r": ["__swrite"],
    "__swrite": ["_write_r"],
    "__sprint_r": ["__sfvwrite_r"],
    # the console's command table: this gate covers the mp3 and media verbs
    "esp_console_run": ["cmd_mp3", "cmd_media"],
}
DEAD = {"__assert_func", "abort", "esp_system_abort", "panic_abort",
        "esp_panic_handler", "__stack_chk_fail", "_esp_error_check_failed",
        # newlib's UNBUFFERED-stream printf (a 2nd formatter on the stack).
        # Unreachable here: the console VFS fstat reports S_IFCHR
        # (usb_serial_jtag_vfs.c), so __smakebuf_r makes stdout/stderr
        # LINE-buffered; SD files are fully buffered; the only setvbuf in
        # the tree is stdin _IONBF (input). Checked against IDF 5.5.2.
        "__sbprintf"}

HDR = re.compile(r"^([0-9a-f]{8}) <([^>]+)>:$")
ENT = re.compile(r"^\s*[0-9a-f]+:\s+entry\s+a1,\s*(0x[0-9a-f]+|\d+)")
EXP = re.compile(r"R_XTENSA_ASM_EXPAND\s+([A-Za-z_.$][\w.$]*)")


def die(msg):
    print("STACKCHECK: " + msg)
    sys.exit(2)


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


def parse(objdump, arcs):
    fr, calls = {}, {}
    cur = None
    for a in arcs:
        out = subprocess.run([objdump, "-dr", "--no-show-raw-insn", a],
                             capture_output=True, text=True, errors="replace").stdout
        for line in out.splitlines():
            m = HDR.match(line)
            if m:
                cur = m.group(2)
                calls.setdefault(cur, set())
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


def main():
    objdump = find_objdump()
    fr, calls = parse(objdump, archives())
    sys.setrecursionlimit(100000)

    def to(root, target):
        """deepest frame sum on a path root -> target (target excluded)"""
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
            for c in calls.get(g, ()):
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
            for c in calls.get(g, ()):
                d = go(c)
                if d[0] > best[0]:
                    best = d
            onpath.discard(g)
            r = ((fr.get(g) or 0) + best[0], [(g, fr.get(g) or 0)] + best[1])
            memo[g] = r
            return r
        return go(root)

    bad = 0
    for fn, path, rx in TASKS:
        if fn not in fr:
            die(f"{fn} not found in the compiled objects")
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
    print("STACKCHECK: " + ("ALL PASS" if not bad else f"{bad} TASK(S) OVER BUDGET"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()

"""A task whose stack is in PSRAM must never reach a flash operation
(0.76.0-rc3).

Why: a flash read, write or erase turns the cache off, and with it PSRAM -
the task's own stack. IDF asserts first (spi_flash/cache_utils.c,
esp_task_stack_is_sane_cache_disabled): the panel reboots. Twice this tree
learned it on the bench (wh_ssh.c, THE BRIDGE'S TOLL: the SSH task's stack
went to PSRAM and 'status' read NVS). In rc3 the stack gate's deepest path
for the new live sender ran live_tx_task > live_out > whm_settings_get_str >
nvs_open: the fan-out asked NVS for the panel's name once a frame - the
httpd task had done that safely until then. Nothing measured it; this does.

Method: stackcheck.py's call graph of the COMPILED code (the windowed-ABI
call relocations, its EXTRA function-pointer edges, its DEAD abort paths),
walked from every task the sources create WithCaps with MALLOC_CAP_SPIRAM.
A reachable function that is a flash operation's entry - NVS, a partition
or flash read/write/erase, spi_flash_*, OTA - fails the gate, with its path.

THE BROKER (settings.c, 0.55.x): every whm_settings_* call from any task
but the 'nvs_broker' (an internal 3 KB stack) is queued to the broker, which
does the NVS work - its direct path (use_direct()) runs only on the broker
or before whm_settings_init (app_main's first act; these tasks start long
after). So the walk does not follow whm_settings_* into NVS (BROKERED). The
one exception the gate cannot see: a string longer than VAL_MAX (144 B) to
set, or a get into a buffer larger than that, goes direct from any task;
settings.c prints OVERSIZE for the set, and no PSRAM task's call is that
large (the names here are 16 B).

AN ESTIMATE, NOT A PROOF (as stackcheck.py's): a call through a pointer is
followed only where EXTRA names it. A path that is in the graph but cannot
run (a branch the task never takes) fails it too: name it in ALLOW below,
with the reason it cannot run.

usage (repo root, after a build): python3 -I tools/gates/psram_stack_check.py [--plant]
exit 0 = no PSRAM-stack task reaches a flash operation. --plant proves the
walk: it adds one call, live_tx_task -> nvs_get_str, to the graph read from
the build, and must then fail (exit 1) naming it.
"""
import glob, os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import stackcheck  # noqa: E402

FLASH = re.compile(r"^(nvs_\w+|esp_partition_(read|write|erase)\w*|"
                   r"esp_flash_(read|write|erase)\w*|spi_flash_\w+|"
                   r"esp_ota_\w+|bootloader_flash_\w+)$")
# (task, the flash function, why the path cannot run) - none yet
ALLOW = set()
# the brokered API: from these, NVS is the broker task's (see THE BROKER)
BROKERED = re.compile(r"^whm_settings_(get|set)_\w+$|^whm_settings_erase$")
DIRECT = re.compile(r"^(nvs_\w+|d_(get|set)_\w+|d_erase)$")

CREATE = re.compile(r"xTaskCreate(?:PinnedToCore)?WithCaps\s*\(\s*\(?\s*"
                    r"(?:TaskFunction_t\s*\)\s*)?(\w+)\s*,(.*?)\)\s*(?:!=|;|\))",
                    re.S)


def psram_tasks(root="."):
    out = []
    files = []
    for d in ("main", "components"):
        files += glob.glob(os.path.join(root, d, "**", "*.c"), recursive=True)
    for f in sorted(files):
        if "/managed_components/" in f:
            continue
        s = stackcheck_strip(open(f, errors="replace").read())
        for m in CREATE.finditer(s):
            if "MALLOC_CAP_SPIRAM" in m.group(2):
                out.append((m.group(1), os.path.relpath(f, root)))
    return out


def stackcheck_strip(s):
    s = re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), s, flags=re.S)
    return re.sub(r"//[^\n]*", "", s)


def main():
    tasks = psram_tasks()
    if len(tasks) < 5:
        print("PSRAMSTACK: only %d PSRAM-stack tasks found - wrong root?" % len(tasks))
        return 2
    objdump = stackcheck.find_objdump()
    fr, calls = stackcheck.parse(objdump, stackcheck.archives())
    if "--plant" in sys.argv:                 # the proof: one direct NVS call
        calls.setdefault("live_tx_task", set()).add("nvs_get_str")
        print("PSRAMSTACK: planted live_tx_task -> nvs_get_str")
    bad = 0
    for fn, src in tasks:
        if fn not in fr and fn not in calls:
            print("PSRAMSTACK: %s (%s) not in the compiled objects" % (fn, src))
            return 2
        calls["fcwriter"] = set(w for w in stackcheck.WRITERS.get(fn, ())
                                if w in fr or w in calls)
        prev = {fn: None}
        q = [fn]
        hits = []
        while q:
            g = q.pop(0)
            for c in sorted(calls.get(g, ())):
                if c in prev or c in stackcheck.DEAD:
                    continue
                if BROKERED.match(g) and DIRECT.match(c):
                    continue                  # the broker's, not this task's
                prev[c] = g
                if FLASH.match(c):
                    hits.append(c)
                    continue                  # its own callees: flash too
                q.append(c)
        real = [h for h in hits if (fn, h) not in {(a, b) for a, b, _ in ALLOW}]
        if not real:
            print("PASS  %-16s %-18s reaches %5d functions, no flash operation"
                  % (fn, src, len(prev)))
            continue
        bad += 1
        for h in real[:4]:
            p, g = [], h
            while g is not None:
                p.append(g)
                g = prev[g]
            print("FAIL  %-16s %-18s reaches %s: %s" % (fn, src, h, " > ".join(reversed(p))))
        if len(real) > 4:
            print("      ... and %d more" % (len(real) - 4))
    print("PSRAMSTACK: %s" % ("ALL PASS" if not bad else "%d TASK%s FAILED" % (bad, "S" if bad > 1 else "")))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

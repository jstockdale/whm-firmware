"""A task created WithCaps must end with vTaskDeleteWithCaps (0.74.2-rc7).

xTaskCreateWithCaps / xTaskCreatePinnedToCoreWithCaps allocate the task's
stack and TCB themselves (PSRAM here) and create it static; a plain
vTaskDelete() never frees them - the DJ's three tasks left 6-14 KB of
PSRAM behind per panel at the end of every session until rc7. The other
way round is worse: vTaskDeleteWithCaps() on a task the kernel allocated
asserts (xTaskGetStaticBuffers). So, per task entry function, from the
sources: how it was created, and every way its body ends.

usage (repo root): python3 -I tools/gates/withcaps_check.py [root]
exit 0 = every task ends the way it was created.
"""
import glob, os, re, sys

CREATE = re.compile(r"\b(xTaskCreate(?:PinnedToCore)?(WithCaps)?)\s*\(\s*"
                    r"\(?\s*(?:TaskFunction_t\s*\)\s*)?([A-Za-z_]\w*)")
DEL_PLAIN = re.compile(r"\bvTaskDelete\s*\(")
DEL_CAPS = re.compile(r"\bvTaskDeleteWithCaps\s*\(")


def strip_comments(s):
    s = re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), s, flags=re.S)
    return re.sub(r"//[^\n]*", "", s)


def body_of(src, fn):
    m = re.search(r"\b(?:static\s+)?void\s+" + re.escape(fn) +
                  r"\s*\(\s*void\s*\*\s*\w*\s*\)\s*\{", src)
    if not m:
        return None
    i, depth = m.end(), 1
    while i < len(src) and depth:
        depth += {"{": 1, "}": -1}.get(src[i], 0)
        i += 1
    return src[m.end():i - 1]


def main(root="."):
    files = []
    for d in ("main", "components"):
        files += glob.glob(os.path.join(root, d, "**", "*.c"), recursive=True)
    srcs = {f: strip_comments(open(f, errors="replace").read()) for f in files}
    made = {}                       # task fn -> set of "caps"/"plain"
    for f, s in srcs.items():
        for m in CREATE.finditer(s):
            made.setdefault(m.group(3), set()).add(
                "caps" if m.group(2) else "plain")
    bad = 0
    if not any("caps" in v for v in made.values()):
        print("WITHCAPS: no task created WithCaps found - wrong root?")
        return 2
    for fn in sorted(made):
        kinds = made[fn]
        body = None
        for s in srcs.values():
            body = body_of(s, fn)
            if body is not None:
                break
        if body is None:
            continue                 # an IDF entry or a wrapper's argument
        plain = len(DEL_PLAIN.findall(body))
        caps = len(DEL_CAPS.findall(body))
        ok = not ("caps" in kinds and plain) and not ("plain" in kinds and caps) \
            and len(kinds) == 1
        bad += not ok
        print(f"{'PASS' if ok else 'FAIL'}  {fn:<22} created {'/'.join(sorted(kinds)):<10}"
              f" ends: vTaskDelete x{plain}, vTaskDeleteWithCaps x{caps}")
    print("WITHCAPS: " + ("ALL PASS" if not bad else f"{bad} TASK(S) END THE WRONG WAY"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "."))

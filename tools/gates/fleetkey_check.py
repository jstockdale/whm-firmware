"""THE KEY, READ WHOLE (0.74.2-rc8; the rc7 audit's M-8).

In main/sync.c the fleet key s_kf and its flag s_kf_have are touched only by
their declarations and by kf_get / kf_set / kf_have, each of which holds
s_kf_mux for the whole of its access; every other use goes through them.
Until rc8 the receiver copied a new key over the live one in place while the
sender, announce, receive, console and httpd tasks hashed with it.

A static check (the panel's tasks are not run here): it reads the source with
comments and string literals blanked out.

usage (repo root): python3 -I tools/gates/fleetkey_check.py [main/sync.c]
exit 0 = so; 1 = a use outside the helpers, or a helper without the lock
(each printed).
"""
import re
import sys

HELPERS = ("kf_get", "kf_set", "kf_have")


def blank(s):
    """comments and string/char literals to spaces; offsets and newlines kept"""
    out, i, n = [], 0, len(s)
    while i < n:
        if s.startswith("/*", i):
            j = s.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", s[i:j]))
            i = j
        elif s.startswith("//", i):
            j = s.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif s[i] in "\"'":
            q, j = s[i], i + 1
            while j < n and s[j] != q:
                j += 2 if s[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(q + re.sub(r"[^\n]", " ", s[i + 1:j - 1]) + q)
            i = j
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "main/sync.c"
    code = blank(open(path).read())
    fails = []

    def line_of(pos):
        return code.count("\n", 0, pos) + 1

    spans = []                       # (enter, exit) of each helper's lock
    for name in HELPERS:
        m = re.search(r"static\s+\w+\s+" + name + r"\s*\(", code)
        if not m:
            fails.append(f"no {name}() - the key has no reader/writer that locks")
            continue
        i = code.index("{", m.end())
        depth = 0
        for j in range(i, len(code)):
            depth += {"{": 1, "}": -1}.get(code[j], 0)
            if depth == 0:
                break
        b = code[i:j + 1]
        en, ex = "portENTER_CRITICAL(&s_kf_mux);", "portEXIT_CRITICAL(&s_kf_mux);"
        if b.count(en) != 1 or b.count(ex) != 1 or b.index(en) > b.index(ex) or \
                "return" in b[b.index(en):b.index(ex)]:
            fails.append(f"{name}() (line {line_of(m.start())}): not one {en} ... {ex} "
                         "with no return between")
            continue
        spans.append((i + b.index(en), i + b.index(ex)))
    decls = [(m.start(), m.end()) for m in re.finditer(
        r"static uint8_t s_kf\[32\];|static bool s_kf_have\b", code)]
    if len(decls) != 2:
        fails.append("the declarations 'static uint8_t s_kf[32];' and "
                     "'static bool s_kf_have' not found once each")
    if not re.search(r"static portMUX_TYPE s_kf_mux = portMUX_INITIALIZER_UNLOCKED;", code):
        fails.append("no 'static portMUX_TYPE s_kf_mux = portMUX_INITIALIZER_UNLOCKED;'")
    for m in re.finditer(r"\bs_kf(?:_have)?\b", code):
        p = m.start()
        if any(a <= p < b for a, b in spans + decls):
            continue
        ln = line_of(p)
        fails.append(f"line {ln}: {m.group(0)} used outside the lock of kf_get/kf_set/kf_have: "
                     + code.split("\n")[ln - 1].strip())
    if fails:
        for f in fails:
            print("FLEET KEY: " + f)
        return 1
    print(f"FLEET KEY: s_kf and s_kf_have only in {', '.join(HELPERS)} (each under s_kf_mux)")
    return 0


sys.exit(main())

#!/usr/bin/env python3
"""Walker shadow-sim snapshot completeness (0.74.0, FS-7).

The owner's keyframes come from a SHADOW sim: snapshot the world, run K
future steps through wk_advance_one(), capture the promise, restore. Any
state that wk_advance_one() can write and the restore misses leaks the
future into the present (FS-7: a 'walk to <x>' seen first by the shadow
cleared the live seek - he stopped ~4 px short).

This gate reads main/ui.c (comments and strings stripped), takes every
function reachable from wk_advance_one(), collects every file-scope
static it writes (assignment, ++/--, memset/memcpy/strlcpy destination,
or its address handed to a callee), and requires each one to be
  - restored by the shadow block in pat_walker, or
  - written only under an `if (!s_wk_shadowing ...)` guard, or
  - on the short PURE list below (a cache of a pure function).
A function-local `static` in any reachable function is hidden state the
shadow cannot restore: it fails the gate unless listed as pure.

Usage: python3 -I tools/gates/walker_shadow_check.py [main/ui.c]
Exit 0 = complete; 1 = a leak (listed); 2 = the code moved (anchors gone).
"""
import re
import sys

PURE = {
    # chunk cache: each slot's content is a pure function of its id
    "s_wch",
}
PURE_LOCAL_STATICS = {        # "func:name"
    # 0.74.2-rc5: the wall clock's last answer - c_tm is gmtime_r(c_loc),
    # handed out only when asked for c_loc again: a memo of a pure function
    "wk_wall_tm:c_loc", "wk_wall_tm:c_tm",
    # 0.74.2-rc6 (THE CURTAIN): the window's end for (anchor, sky clock,
    # test show) - m_end is wk_hold_of() of the keys it is kept with, and
    # handed out only when asked for the same keys: a memo of a pure function
    "wk_end_ui:m_a", "wk_end_ui:m_off", "wk_end_ui:m_t0", "wk_end_ui:m_t1",
    "wk_end_ui:m_end", "wk_end_ui:m_tz",
}
# calls outside ui.c that write nothing the sim or the fleet can see
# (libm, reads of a clock, memset through a pointer into a PURE cache);
# any other outside call must sit under the !s_wk_shadowing guard
PURE_EXTERN = {
    "fabsf", "floorf", "lroundf", "roundf", "sqrtf", "sinf", "cosf",
    "fmodf", "fminf", "fmaxf", "memset", "memcpy", "gmtime_r",
    "fabs",              # 0.74.2-rc7: the glide's camera is a double
    # 0.74.2: no clock reads in the step any more (the sky clock is read
    # by wk_sky_prime() before the sim); esp_timer_get_time, gettimeofday
    # and localtime_r left this list - a clock read in the step is a leak
}
NOT_CALLS = {"if", "for", "while", "switch", "return", "sizeof",
             "__typeof__", "typeof", "__builtin_expect"}

SRC = sys.argv[1] if len(sys.argv) > 1 else "main/ui.c"


def strip(src):
    """Blank comments, string and char literals; keep offsets/newlines."""
    out = list(src)
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
        elif c == '"' or c == "'":
            q = c
            j = i + 1
            while j < n and src[j] != q:
                j += 2 if src[j] == "\\" else 1
            for k in range(i + 1, min(j, n)):
                if out[k] != "\n":
                    out[k] = " "
            i = j + 1
        else:
            i += 1
    return "".join(out)


def match_brace(s, i):
    """s[i] == '{' -> index of the matching '}'."""
    d = 0
    for j in range(i, len(s)):
        if s[j] == "{":
            d += 1
        elif s[j] == "}":
            d -= 1
            if d == 0:
                return j
    raise ValueError("unbalanced")


def functions(s):
    """name -> (body_start, body_end) for every top-level definition."""
    out = {}
    d = 0
    i = 0
    n = len(s)
    while i < n:
        c = s[i]
        if c == "{":
            if d == 0:
                head = s[max(0, i - 400):i]
                m = re.search(r"\b([A-Za-z_]\w*)\s*\(([^;{}()]|\([^()]*\))*\)\s*$",
                              head)
                if m and m.group(1) not in ("if", "for", "while", "switch"):
                    j = match_brace(s, i)
                    out[m.group(1)] = (i, j)
                    i = j + 1
                    continue
            d += 1
        elif c == "}":
            d -= 1
        i += 1
    return out


def file_statics(s, fns):
    """Names declared at file scope (outside every function body)."""
    mask = list(s)
    for a, b in fns.values():
        for k in range(a, b + 1):
            if mask[k] != "\n":
                mask[k] = " "
    top = "".join(mask)
    names = set()
    for m in re.finditer(r"\bs_[a-z0-9_]+\b", top):
        names.add(m.group(0))
    return names


LV = r"(s_[a-z0-9_]+)((?:\s*\[[^\]]*\]|\s*\.\s*\w+|\s*->\s*\w+)*)"
ASSIGN = re.compile(r"(?<![\w.>])" + LV +
                    r"\s*(=(?!=)|\+=|-=|\*=|/=|%=|\|=|&=|\^=|<<=|>>=)")
INCDEC = re.compile(r"(?:\+\+|--)\s*" + LV + r"|(?<![\w.>])" + LV +
                    r"\s*(?:\+\+|--)")
MEMDST = re.compile(r"\b(?:memset|memcpy|memmove|strlcpy|strlcat|strcpy)"
                    r"\s*\(\s*&?\s*(s_[a-z0-9_]+)")
ADDR = re.compile(r"(?<![&\w)\]])&(?!&)\s*(s_[a-z0-9_]+)")


def guarded(body_text, pos):
    """True if pos sits inside a block whose if-condition contains
    !s_wk_shadowing (walk outward through enclosing braces)."""
    d = 0
    k = pos
    while k > 0:
        k -= 1
        ch = body_text[k]
        if ch == "}":
            d += 1
        elif ch == "{":
            if d == 0:
                pre = body_text[max(0, k - 300):k]
                m = re.search(r"\bif\s*\((.*)\)\s*$", pre, re.S)
                if m and "!s_wk_shadowing" in m.group(1):
                    return True
            else:
                d -= 1
    return False


def _arrays(s, fns):
    """file-scope statics declared as arrays (name followed by '[')."""
    spans = sorted(fns.values())
    top, last = [], 0
    for x, y in spans:
        top.append(s[last:x])
        last = y + 1
    top.append(s[last:])
    t = "".join(top)
    return set(re.findall(r"\b(s_[a-z0-9_]+)\s*\[", t))


def main():
    raw = open(SRC).read()
    s = strip(raw)
    fns = functions(s)
    if "pat_walker" not in fns:
        print("anchor gone: no function pat_walker() in %s" % SRC)
        return 2
    statics = file_statics(s, fns)
    arrays = _arrays(s, fns)

    # the shadow block in pat_walker: what it RUNS is what it can leak
    a, b = fns["pat_walker"]
    pw = s[a:b + 1]
    i = pw.find("s_wk_shadowing = true")
    j = pw.find("s_wk_shadowing = false", i)
    if i < 0 or j < 0:
        print("anchor gone: shadow block (s_wk_shadowing = true/false)")
        return 2
    loop = pw[i + len("s_wk_shadowing = true"):j]   # the bracket itself
                                                     # is the control
    roots = sorted({m.group(1) for m in
                    re.finditer(r"\b([A-Za-z_]\w*)\s*\(", loop)
                    if m.group(1) in fns})
    if not roots:
        print("anchor gone: the shadow loop calls no ui.c function")
        return 2

    reach, todo = set(), list(roots)
    while todo:
        f = todo.pop()
        if f in reach:
            continue
        reach.add(f)
        fa, fb = fns[f]
        for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", s[fa:fb]):
            g = m.group(1)
            if g in fns and g not in reach:
                todo.append(g)

    writes = {}        # name -> list of (func, guarded)
    hidden = []        # function-local statics in reachable functions
    bodies = [(f, s[fns[f][0]:fns[f][1] + 1]) for f in sorted(reach)]
    bodies.append(("<the shadow loop itself>", loop))
    for f, body in bodies:
        if f in fns:
            for m in re.finditer(r"\bstatic\s+(?!const\b)[^;=(]*?\b([A-Za-z_]\w*)"
                                 r"\s*(?:\[[^\]]*\])?\s*[;=]", body):
                key = "%s:%s" % (f, m.group(1))
                if key not in PURE_LOCAL_STATICS:
                    hidden.append(key)
        hits = []
        for m in ASSIGN.finditer(body):
            hits.append((m.group(1), m.start()))
        for m in INCDEC.finditer(body):
            hits.append((m.group(1) or m.group(3), m.start()))
        for m in MEMDST.finditer(body):
            hits.append((m.group(1), m.start()))
        for m in ADDR.finditer(body):        # any address taken: may write
            hits.append((m.group(1), m.start()))
        for m in re.finditer(r"[(,]\s*(s_[a-z0-9_]+)\s*(?=[,)])", body):
            if m.group(1) in arrays:         # an array handed to a call
                hits.append((m.group(1), m.start()))
        for name, pos in hits:
            if name not in statics:
                continue
            writes.setdefault(name, []).append((f, guarded(body, pos)))

    macros = set(re.findall(r"#\s*define\s+([A-Za-z_]\w*)\s*\(", raw))
    outside = []       # side-effecting calls out of ui.c, unguarded
    for f, body in bodies:
        for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", body):
            g = m.group(1)
            if (g in fns or g in macros or g in NOT_CALLS or
                    g in PURE_EXTERN):
                continue
            if not guarded(body, m.start()):
                outside.append("%s() in %s" % (g, f))

    k = pw.find("whm_sync_wkb_send", j)
    blk = pw[max(0, i - 3000):k if k > 0 else j + 3000]
    after = pw[j:k if k > 0 else j + 3000]
    restored = set()
    saved = set()
    if "wk_world_load" in fns and "wk_world_save" in fns:
        # 0.74.2: the shadow saves and restores THE WORLD RECORD - the same
        # record the rollback ring keeps and the WORLD packet carries; what
        # it restores is what wk_world_load() assigns, what it saves is
        # what wk_world_save() reads
        if not re.search(r"\bwk_world_save\s*\(", blk[:blk.find(
                "s_wk_shadowing = true")]) or \
           not re.search(r"\bwk_world_load\s*\(", after):
            print("anchor gone: the shadow must wk_world_save() before "
                  "and wk_world_load() after its loop")
            return 2
        la, lb = fns["wk_world_load"]
        for m in re.finditer(r"(?<![\w.>])(s_[a-z0-9_]+)\s*=\s*w->", s[la:lb]):
            restored.add(m.group(1))
        for m in re.finditer(r"memcpy\s*\(\s*(s_[a-z0-9_]+)\s*,\s*w->",
                             s[la:lb]):
            restored.add(m.group(1))
        sa, sb = fns["wk_world_save"]
        for m in re.finditer(r"w->\w+\s*=\s*(s_[a-z0-9_]+)\b", s[sa:sb]):
            saved.add(m.group(1))
        for m in re.finditer(r"memcpy\s*\(\s*w->\w+\s*,\s*(s_[a-z0-9_]+)",
                             s[sa:sb]):
            saved.add(m.group(1))
    else:
        for m in re.finditer(r"(?<![\w.>])(s_[a-z0-9_]+)\s*=\s*(?:sv_\w+|save)\b",
                             after):
            restored.add(m.group(1))
        for m in re.finditer(r"memcpy\s*\(\s*(s_[a-z0-9_]+)\s*,\s*sv_", after):
            restored.add(m.group(1))
        for m in re.finditer(r"=\s*(s_[a-z0-9_]+)\s*[;,]", blk):
            saved.add(m.group(1))
        for m in re.finditer(r"memcpy\s*\(\s*sv_\w+\s*,\s*(s_[a-z0-9_]+)", blk):
            saved.add(m.group(1))

    bad = []
    for name in sorted(writes):
        sites = writes[name]
        if name in restored or name in PURE:
            continue
        if all(g for _, g in sites):
            continue
        funcs = sorted({f for f, g in sites if not g})
        bad.append("%s (written in %s)" % (name, ", ".join(funcs)))
    unsaved = sorted(r for r in restored if r not in saved)

    print("the shadow runs %s -> %d functions" % (", ".join(roots), len(reach)))
    print("statics written: %s" % ", ".join(sorted(writes)))
    print("restored by the shadow: %s" % ", ".join(sorted(restored)))
    rc = 0
    if bad:
        print("LEAK: written by the shadow, never restored or guarded:")
        for x in bad:
            print("  " + x)
        rc = 1
    if outside:
        print("SIDE EFFECT outside ui.c, not under !s_wk_shadowing: " +
              ", ".join(sorted(set(outside))))
        rc = 1
    if hidden:
        print("HIDDEN STATE: function-local statics the shadow can't "
              "restore: " + ", ".join(hidden))
        rc = 1
    if unsaved:
        print("RESTORED BUT NEVER SAVED: " + ", ".join(unsaved))
        rc = 1
    print("SHADOW SNAPSHOT: %s" % ("COMPLETE" if rc == 0 else "INCOMPLETE"))
    return rc


if __name__ == "__main__":
    sys.exit(main())

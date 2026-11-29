#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""A TIMESTAMPED LINE IS ONE WRITE (0.74.2-rc12, a release gate).

Until rc11 a timestamped console line was two writes: whm_lts() printed
the time, then the caller's printf the line - and another task's line
could land between them ('[12:00:01.234] brief: fw=...': the virtual
fleet's bench read One's 'status brief' as '?', D27). rc12: whm_ltsf()
writes the stamp and the line holding the task's stdout (flockfile); a
line written in pieces holds it from whm_lts_begin() (which writes the
stamp) to whm_lts_end().

This reads main/*.c and fails on:
  - whm_lts( - the two-write call - anywhere;
  - a whm_ltsf whose format is not a string literal ending in a newline
    (a line left open takes the next writer's text into it);
  - a whm_lts_begin() whose whm_lts_end() is not later in the same block;
    or, between them, anything but printf(...) and say_held(...) calls
    and if/else on conditions that call nothing (a return or a break
    would leave the stream held; a call that waits on another task, while
    this one holds the console, could deadlock against that task's
    printf); or a region whose last write does not end the line;
  - whm_ltsf, whm_lts_begin or whm_lts_end (sync.c) not holding the stream
    across the stamp and the line.
usage: python3 tools/gates/lts_check.py [repo]    exit 0: all whole
"""
import glob
import os
import re
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else "."
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
KEYWORDS_OUT = re.compile(r"\b(return|break|continue|goto)\b")
ALLOWED = {"printf", "say_held", "sizeof", "if"}


def strip(src):
    """comments blanked (newlines kept, so line numbers hold); string and
    character literals kept as they are"""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if src.startswith("/*", i):
            j = src.index("*/", i + 2) + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif c in "\"'":
            j = i + 1
            while src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1])
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def nolits(s):
    """s with each string and character literal emptied ("" and '')"""
    out, i = [], 0
    while i < len(s):
        c = s[i]
        if c in "\"'":
            j = i + 1
            while s[j] != c:
                j += 2 if s[j] == "\\" else 1
            out.append(c + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def literals(s):
    """the string literals of s (in order), or None if s holds anything else"""
    out, i = [], 0
    while True:
        while i < len(s) and s[i].isspace():
            i += 1
        if i == len(s):
            return out if out else None
        if s[i] != '"':
            return None
        j = i + 1
        while s[j] != '"':
            j += 2 if s[j] == "\\" else 1
        out.append(s[i + 1:j])
        i = j + 1


def call_args(s, i):
    """i at a call's '(': (index after its ')', the text of its first
    argument)"""
    depth, j, first_end = 0, i, None
    while j < len(s):
        c = s[j]
        if c in "\"'":
            k = j + 1
            while s[k] != c:
                k += 2 if s[k] == "\\" else 1
            j = k + 1
            continue
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return j + 1, s[i + 1:first_end if first_end is not None else j]
        elif c == "," and depth == 1 and first_end is None:
            first_end = j
        j += 1
    raise ValueError("unbalanced call")


def split_stmts(s):
    """s cut at each ';' outside literals and parentheses"""
    out, cur, i, depth = [], [], 0, 0
    while i < len(s):
        c = s[i]
        if c in "\"'":
            j = i + 1
            while s[j] != c:
                j += 2 if s[j] == "\\" else 1
            cur.append(s[i:j + 1])
            i = j + 1
            continue
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        if c == ";" and depth == 0:
            out.append("".join(cur))
            cur = []
        else:
            cur.append(c)
        i += 1
    out.append("".join(cur))
    return out


def line_no(s, i):
    return s.count("\n", 0, i) + 1


def ends_line(stmt):
    """does this statement's write end the line: say_held(...) or a printf
    whose format literal ends in a newline"""
    m = re.match(r"\s*(say_held|printf)\s*\(", stmt)
    if not m:
        return False
    if m.group(1) == "say_held":
        return True
    _, fmt = call_args(stmt, stmt.index("(", m.start(1)))
    lit = literals(fmt)
    return bool(lit) and "".join(lit).endswith("\\n")


bad, n_f, n_r = [], 0, 0
for path in sorted(glob.glob(os.path.join(ROOT, "main", "*.c")) +
                   glob.glob(os.path.join(ROOT, "main", "*.h"))):
    rel = os.path.relpath(path, ROOT)
    s = strip(open(path).read())
    for m in re.finditer(r"\bwhm_lts\s*\(", s):
        bad.append("%s:%d: whm_lts( - the two-write call" % (rel, line_no(s, m.start())))
    for m in re.finditer(r"\bwhm_ltsf\s*\(", s):
        pre = s[max(0, m.start() - 5):m.start()]
        if pre.endswith("void "):
            continue                                  # its definition, its prototype
        _, fmt = call_args(s, m.end() - 1)
        lit = literals(fmt)
        n_f += 1
        if not lit or not "".join(lit).endswith("\\n"):
            bad.append("%s:%d: whm_ltsf's format is not a literal ending in a newline (%s)"
                       % (rel, line_no(s, m.start()), fmt.strip()[:60]))
    for m in re.finditer(r"\bwhm_lts_begin\s*\(\s*\)\s*;", s):
        n_r += 1
        e = s.find("whm_lts_end", m.end())
        if e < 0:
            bad.append("%s:%d: whm_lts_begin() with no whm_lts_end()" % (rel, line_no(s, m.start())))
            continue
        body = s[m.end():e]
        where = "%s:%d" % (rel, line_no(s, m.start()))
        if not re.match(r"\s*\(\s*\)\s*;", s[e + len("whm_lts_end"):]):
            bad.append("%s: whm_lts_end not called as whm_lts_end();" % where)
        depth, low = 0, 0
        for c in nolits(body):
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                low = min(low, depth)
        if depth or low < 0:
            bad.append("%s: whm_lts_end() is not in the same block as whm_lts_begin()" % where)
        code = nolits(body)
        if KEYWORDS_OUT.search(code):
            bad.append("%s: '%s' between whm_lts_begin and whm_lts_end" %
                       (where, KEYWORDS_OUT.search(code).group(1)))
        for c in CALL.finditer(code):
            if c.group(1) not in ALLOWED:
                bad.append("%s: %s() called holding the console (only printf and say_held)" %
                           (where, c.group(1)))
        # each if's condition calls nothing (CALL above saw 'if' itself)
        for c in re.finditer(r"\bif\s*\(", code):
            _, cond = call_args(code, c.end() - 1)
            if CALL.search(cond):
                bad.append("%s: an if's condition calls %s() holding the console" %
                           (where, CALL.search(cond).group(1)))
        stmts = [x for x in split_stmts(body) if x.strip()]
        last = stmts[-1] if stmts else ""
        last = re.sub(r"^\s*(\}|\{|else\b)*\s*", "", last)
        last = re.sub(r"^\s*if\s*\([^;]*?\)\s*", "", last)
        if not ends_line(last + ";"):
            bad.append("%s: the region's last write does not end the line (%s)" %
                       (where, last.strip()[:60]))

# the three in sync.c: the stream held across the stamp and the line
src = open(os.path.join(ROOT, "main", "sync.c")).read()


def body_of(fn):
    m = re.search(r"\n(?:static )?void %s\([^)]*\)\n\{\n" % re.escape(fn), src)
    if not m:
        return None
    return src[m.end():src.index("\n}\n", m.end())]


f = body_of("whm_ltsf")
order = ("flockfile(f);", "lts_stamp(f);", "vfprintf(f, fmt, ap);", "funlockfile(f);")
if not f or not all(x in f for x in order) or \
        [f.index(x) for x in order] != sorted(f.index(x) for x in order) or \
        "FILE *f = stdout;" not in f:
    bad.append("main/sync.c: whm_ltsf does not lock stdout, stamp, write the line, unlock - in that order")
b, e = body_of("whm_lts_begin"), body_of("whm_lts_end")
if not b or "flockfile(stdout);" not in b or "lts_stamp(stdout);" not in b or \
        b.index("flockfile(stdout);") > b.index("lts_stamp(stdout);"):
    bad.append("main/sync.c: whm_lts_begin does not lock stdout and then stamp")
if not e or e.strip() != "funlockfile(stdout);":
    bad.append("main/sync.c: whm_lts_end is not funlockfile(stdout) alone")

for x in bad:
    print("lts_check: " + x)
if bad:
    print("lts_check: %d problem(s)" % len(bad))
    sys.exit(1)
print("lts_check: every timestamped line is one write - %d whm_ltsf calls, %d begin/end regions"
      % (n_f, n_r))

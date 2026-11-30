#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""THE HELP TABLE LISTS WHAT EACH VERB TAKES (0.74.2-rc11, a release gate).

console.c's k_cmds[] is what 'help' prints - one syntax line per verb.
Every word a verb's handler compares its sub-command against
(strcmp(argv[1], "x"), strcmp(v, "x"), ...: the handler's own words, read
from its source, the handlers in other files too) must appear in that
line, or be listed below as hidden on purpose or as an alias, with the
reason. Until rc11 'help' said 'mp3 [list|play n|...|fleet vol n|help]' -
no layout or overlay, nor rc10's span and wall, no status, dj, diag; 'ble'
without enable/disable/feed/forget; 'text' without --speed (rc10: 42 words
of 11 verbs).

  python3 tools/gates/help_check.py [repo]      exit 0: every word listed
"""
import os
import re
import sys

# words a handler takes that 'help' leaves out on purpose: aliases and
# retired words (a word the source marks hidden needs no entry here)
HIDDEN = {
    ("walk", "left"): "an alias of l",
    ("walk", "right"): "an alias of r",
    ("pattern", "stop"): "an alias of off",
    ("screen", "prev"): "an alias of back (ui.c)",
    ("mp3", "toggle"): "an alias of pause (pause, resume and toggle all toggle)",
    ("mp3", "?"): "an alias of help",
    ("media", "recv"): "retired in 0.74.2 - it only says uploads take the token now",
}
# handlers outside console.c: (file, function, the variable holding the word)
EXTERNAL = {
    "whm_media_cmd": ("main/whm_media.c", ("v",)),
    "whm_ui_screen_set": ("main/ui.c", ("name",)),
}
WORD_VARS = ("argv[1]", "v", "sub", "fv", "argv[fi]", "argv[2]", "argv[3]", "av[1]", "av[2]")


def body_of(src, fn):
    m = re.search(r"\n(?:static )?(?:[A-Za-z_][\w ]*?[\s\*]+)%s\s*\([^)]*\)\s*\{" % re.escape(fn), src)
    if not m:
        return None
    end = src.find("\n}\n", m.end())
    return src[m.end():end if end > 0 else len(src)]


def words(body, extra=()):
    out = set()
    for var, lit in re.findall(r'str(?:case)?cmp\(\s*([^,()]+(?:\[[^\]]*\])?)\s*,\s*"([^"]*)"\s*\)', body):
        if (var.strip() in WORD_VARS or var.strip() in extra) and lit:
            out.add(lit)
    return out


def marked_hidden(body):
    """the words whose comparison line is followed, within three lines, by
    a comment that says the branch is hidden"""
    out = set()
    lines = body.split("\n")
    for i, ln in enumerate(lines):
        if "strcmp" not in ln:
            continue
        near = "\n".join(lines[i:i + 4]).lower()
        if re.search(r"/\*[^*]*\bhidden\b", near):
            out |= set(re.findall(r'"([^"]+)"', ln))
    return out


def main():
    repo = sys.argv[1] if len(sys.argv) > 1 else "."
    with open(os.path.join(repo, "main", "console.c")) as f:
        src = f.read()
    tbl = src[src.index("static const cmd_ent_t k_cmds[]"):]
    tbl = tbl[:tbl.index("};")]
    rows = re.findall(r'\{\s*"(\w+)",\s*"((?:[^"\\]|\\.)*)"(?:\s*"(?:[^"\\]|\\.)*")*\s*,\s*'
                      r'"((?:[^"\\]|\\.)*)"(?:\s*"(?:[^"\\]|\\.)*")*\s*,\s*(\w+)\s*\}', tbl)
    if len(rows) < 40:
        print("help_check: read only %d rows of k_cmds[] - the table's shape changed?" % len(rows))
        return 2
    bad = []
    checked = 0
    used_hidden = set()
    n_secret = [0]
    for verb, syntax, desc, fn in rows:
        if not syntax:
            continue                       # empty syntax: a hidden verb ('fw')
        body = body_of(src, fn)
        if body is None:                   # (0.76.0) a verb of its own file:
            for name in sorted(os.listdir(os.path.join(repo, "main"))):   # fire.c's
                if name.endswith(".c") and name != "console.c":
                    with open(os.path.join(repo, "main", name)) as f:
                        body = body_of(f.read(), fn)
                    if body is not None:
                        break
        if body is None:
            bad.append("%s: no handler %s()" % (verb, fn))
            continue
        # a handler that hands the line to another file's function: that
        # function's words too (its own variable names)
        ext_words = set()
        for ext, (path, evars) in EXTERNAL.items():
            if re.search(r"\b%s\s*\(\s*argv\[1\]" % ext, body) or \
               re.search(r"return\s+%s\s*\(\s*argc" % ext, body):
                with open(os.path.join(repo, path)) as f:
                    ext_words |= words(body_of(f.read(), ext) or "", evars)
        # the mp3 verb's helpers: its whole family of mp3_* functions
        if verb == "mp3":
            for helper in sorted(set(re.findall(r"\b(mp3_\w+)\s*\(", body))):
                hb = body_of(src, helper)
                if hb:
                    body += hb
        toks = set(re.findall(r"[A-Za-z0-9_?-]+", syntax))
        taken = words(body) | ext_words
        secret = marked_hidden(body) & taken
        n_secret[0] += len(secret)
        taken -= secret
        for (hv, hw) in HIDDEN:
            if hv == verb:
                used_hidden.add((hv, hw)) if hw in taken and hw not in toks else None
        for w in sorted(taken):
            checked += 1
            if w in toks or (verb, w) in HIDDEN:
                continue
            bad.append("%s: takes '%s', 'help' does not say so (%s)" % (verb, w, syntax))
    for (verb, w), why in sorted(HIDDEN.items()):
        print("  left out: %s %s - %s" % (verb, w, why))
        if (verb, w) not in used_hidden:
            bad.append("%s: '%s' is in HIDDEN but the handler does not take it, or 'help' lists it - "
                       "drop it from HIDDEN" % (verb, w))
    if bad:
        print("help_check: FAIL")
        for b in bad:
            print("  " + b)
        return 1
    print("help_check: every one of the %d words the handlers take is in 'help' (%d verbs; %d more "
          "marked hidden in the source)" % (checked, len(rows), n_secret[0]))
    return 0


if __name__ == "__main__":
    sys.exit(main())

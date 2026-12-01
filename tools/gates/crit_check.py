#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""crit_check.py - nothing that may block inside a critical section
(0.76.0-rc2).

On the panel portENTER_CRITICAL is a spinlock with this core's interrupts
off: a task may not block there, nor take or give a FreeRTOS mutex. 0.74.1's
live lane read the TSF inside one (esp_wifi_get_tsf_time takes the Wi-Fi
API's mutex), and the first cast on the panels panicked two of them over
and over. This reads every critical section in the given files - portENTER_
CRITICAL / taskENTER_CRITICAL and any macro defined as one (whm_media.c's
LOCK) - from its enter to its exit, an exit inside a deeper block than its
enter (UNLOCK(); return ...) being a way out of a section that goes on -
and lists each call in it that is
not on the list of calls known not to block (string and memory helpers, and
this firmware's own helpers read and found pure). Comments and strings are
left out.
usage: python3 tools/gates/crit_check.py main/*.c     exit 0: none; 1: listed"""
import re
import sys

PURE = {
    # C and its library: no lock, no wait
    "memcpy", "memset", "memmove", "memcmp", "strlcpy", "strncpy", "strcmp", "strncmp",
    "strcasecmp", "strncasecmp", "strlen", "strnlen", "llabs", "abs", "sizeof", "offsetof",
    # ESP-IDF's: the timer's counter read (ISR-safe, no lock)
    "esp_timer_get_time",
    # this firmware's own, read: arithmetic and table walks only
    "st_drop", "st_shown", "pick_slot", "grid_ceil", "pin_find", "pend_find", "reg_build", "hexw",
    "nv_key", "crypto_blake2b", "crypto_wipe", "sky_round_s", "wks_dur",
    # (0.76.0-rc3) sync.c's live sender: which of its two buffers is free
    "lvq_free",
}
KEYWORDS = {"if", "for", "while", "switch", "return", "do", "else", "case"}


def strip(src):
    """the source with comments and string/char literals blanked (lines kept)"""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(c + " " * (j - i - 1) + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


NSECT = [0]


def check(path):
    raw = open(path, encoding="utf-8", errors="replace").read()
    src = strip(raw)
    enter = set(re.findall(r"#define\s+(\w+)\(\)\s+(?:do\s*\{\s*)?(?:port|task)ENTER_CRITICAL", raw))
    leave = set(re.findall(r"#define\s+(\w+)\(\)\s+(?:do\s*\{\s*)?(?:port|task)EXIT_CRITICAL", raw))
    E = re.compile(r"\b(?:(?:port|task)ENTER_CRITICAL\w*\s*\(|%s)" %
                   "|".join([re.escape(m) + r"\s*\(\s*\)" for m in enter] or ["(?!x)x"]))
    X = re.compile(r"\b(?:(?:port|task)EXIT_CRITICAL\w*\s*\(|%s)" %
                   "|".join([re.escape(m) + r"\s*\(\s*\)" for m in leave] or ["(?!x)x"]))
    found, stack, bd = [], [], 0       # the locks held: the brace depth each was taken at
    tok = re.compile(r"[{}]|\b([A-Za-z_]\w*)\s*\(")
    for i, ln in enumerate(src.split("\n")):
        if ln.lstrip().startswith("#"):
            continue
        pos = 0
        while pos < len(ln):
            e, x, t = E.search(ln, pos), X.search(ln, pos), tok.search(ln, pos)
            m = min([q for q in (e, x, t) if q], key=lambda q: (q.start(), q is t), default=None)
            if not m:
                break
            if m is e:
                stack.append(bd)
                NSECT[0] += 1
            elif m is x:
                # an exit deeper than its enter is a way out of a section
                # that goes on (UNLOCK(); return ...): the section stays
                if stack and bd <= stack[-1]:
                    stack.pop()
            elif m.group(0) == "{":
                bd += 1
            elif m.group(0) == "}":
                bd -= 1
                while stack and bd < stack[-1]:
                    stack.pop()            # its block closed (never in this tree)
            elif stack:
                nm = m.group(1)
                if nm not in PURE and nm not in KEYWORDS:
                    found.append("%s:%d: %s() inside a critical section" % (path, i + 1, nm))
            pos = m.end()
    return found


def main():
    bad = []
    for p in sys.argv[1:]:
        bad += check(p)
    for b in bad:
        print(b)
    print("crit_check: %d file(s), %d critical sections, %s" % (len(sys.argv) - 1, NSECT[0],
                                         "nothing that may block" if not bad else
                                         "%d call(s) to look at" % len(bad)))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()

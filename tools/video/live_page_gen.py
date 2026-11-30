#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""live_page_gen.py - the panel's /live page, from its source (0.76.0-rc2;
@JSLACK@ 0.76.0-rc3).

main/live_page.html is the page as written; the firmware serves it from
k_live_page in main/http_svc.c, a C string this writes from that file:
its first HTML comment and its lines that start with // are left out,
each line's indentation goes, and @MAXW@, @MAXH@, @MAXFPS@, @JSLACK@ become
whm_media.h's limits (WHM_MEDIA_MAX_W, WHM_MEDIA_MAX_H, WHM_LIVE_MAX_FPS,
WHM_LIVE_JPEG_SLACK - a JPEG frame's bytes may be w*h*4 + that).

  python3 tools/video/live_page_gen.py           # write k_live_page
  python3 tools/video/live_page_gen.py --check   # exit 1 if it differs
Run from the repo root."""
import re
import sys

HTML = "main/live_page.html"
C = "main/http_svc.c"
HEAD = "static const char k_live_page[] =\n"
MACROS = {"@MAXW@": "WHM_MEDIA_MAX_W", "@MAXH@": "WHM_MEDIA_MAX_H",
          "@MAXFPS@": "WHM_LIVE_MAX_FPS", "@JSLACK@": "WHM_LIVE_JPEG_SLACK"}


def literal(line):
    """one line of the page as a C string literal (its newline kept)"""
    s = line.replace("\\", "\\\\").replace('"', '\\"')
    if "??" in s:
        s = s.replace("??", "?\\?")        # no trigraphs, whatever the standard
    for k, m in MACROS.items():
        s = s.replace(k, '" S(%s) "' % m)
    return '"%s\\n"' % s


def generate():
    page = open(HTML, encoding="utf-8").read()
    page = re.sub(r"\A(<!doctype html>\n)<!--.*?-->\n", r"\1", page, count=1, flags=re.S)
    out = []
    for ln in page.split("\n"):
        t = ln.strip()
        if not t or t.startswith("//"):
            continue
        if not t.isascii():                    # entities in the HTML, \u in the JS
            sys.exit("live_page_gen: not ASCII: %r" % t[:60])
        out.append(literal(t))
    left = [k for k in MACROS if any(k in o for o in out)]
    if left:
        sys.exit("live_page_gen: %s not replaced" % left)
    return HEAD + "\n".join(out) + ";\n"


def main():
    src = open(C, encoding="utf-8").read()
    i = src.index(HEAD)
    j = src.index('";\n', i) + 3                 # the page's last line
    new = src[:i] + generate() + src[j:]
    if "--check" in sys.argv:
        ok = new == src
        print("live_page_gen: k_live_page %s main/live_page.html" %
              ("is" if ok else "is NOT"))
        sys.exit(0 if ok else 1)
    if new != src:
        open(C, "w", encoding="utf-8").write(new)
    print("live_page_gen: k_live_page written (%d bytes of page)" %
          len(generate().encode()))


if __name__ == "__main__":
    main()

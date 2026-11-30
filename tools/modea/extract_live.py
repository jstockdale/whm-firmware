"""Extract MODE L (the live sound, 0.76.0-rc4) with the engine it drives,
VERBATIM from main/mp3_player.c, for tools/modea/live_harness.c: the Mode A
section (the engine's state), MODE L, and ENGINE v4. Fails loudly on a
missing or ambiguous marker - the harness must never silently test
something other than the shipped code.
usage: python3 -I tools/modea/extract_live.py main/mp3_player.c > live_extract.inc
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from extract_engine import flag_defines  # noqa: E402 - sync.h's WHM_PLAY_F_*

SECTIONS = (
    ("/* ================= MODE A v4", "/* ================= MODE B: DJ streaming"),
    ("/* ================= MODE L: the live lane's sound", "/* ================= ENGINE v4"),
    ("/* ================= ENGINE v4", "static int16_t *s_pcm;"),
)


def main():
    src = open(sys.argv[1]).read()
    out = []
    for a, b in SECTIONS:
        if src.count(a) != 1 or src.count(b) != 1 or src.index(a) > src.index(b):
            sys.exit(f"extract_live: marker problem: {a!r} .. {b!r}")
        out.append(src[src.index(a):src.index(b)])
    sys.stdout.write(flag_defines(sys.argv[1]) + "\n" + "\n".join(out))


if __name__ == "__main__":
    main()

"""Extract the Mode A v4 engine VERBATIM from main/mp3_player.c for the host
harness. Fails loudly if a marker is missing or ambiguous - the harness must
never silently test something other than the shipped code.
usage: python3 -I tools/modea/extract_engine.py main/mp3_player.c > engine_extract.inc
"""
import sys

SECTIONS = (
    ("/* ================= MODE A v4", "/* ================= MODE B: DJ streaming"),
    ("/* ================= ENGINE v4", "static int16_t *s_pcm;"),
)

def main():
    src = open(sys.argv[1]).read()
    out = []
    for a, b in SECTIONS:
        if src.count(a) != 1 or src.count(b) != 1 or src.index(a) > src.index(b):
            sys.exit(f"extract_engine: marker problem: {a!r} .. {b!r}")
        out.append(src[src.index(a):src.index(b)])
    sys.stdout.write("\n".join(out))

if __name__ == "__main__":
    main()

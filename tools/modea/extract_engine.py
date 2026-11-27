"""Extract the Mode A v4 engine VERBATIM from main/mp3_player.c for the host
harness. Fails loudly if a marker is missing or ambiguous - the harness must
never silently test something other than the shipped code.
usage: python3 -I tools/modea/extract_engine.py main/mp3_player.c > engine_extract.inc
"""
import os, sys

SECTIONS = (
    ("/* ================= MODE A v4", "/* ================= MODE B: DJ streaming"),
    ("/* ================= ENGINE v4", "static int16_t *s_pcm;"),
)

def flag_defines(c_path):
    """The engine re-announces with WHM_PLAY_F_* flags (0.73.3). They are
    copied verbatim from sync.h - which the host cannot include (esp_err.h)
    - so the harness can never drift from the firmware's values."""
    h = os.path.join(os.path.dirname(os.path.abspath(c_path)), "sync.h")
    lines = [l for l in open(h).read().splitlines()
             if l.startswith("#define WHM_PLAY_F_")]
    if len(lines) < 3:
        sys.exit("extract_engine: WHM_PLAY_F_* defines not found in sync.h")
    return "\n".join(l.split("/*")[0].rstrip() for l in lines) + "\n"

def main():
    src = open(sys.argv[1]).read()
    out = []
    for a, b in SECTIONS:
        if src.count(a) != 1 or src.count(b) != 1 or src.index(a) > src.index(b):
            sys.exit(f"extract_engine: marker problem: {a!r} .. {b!r}")
        out.append(src[src.index(a):src.index(b)])
    sys.stdout.write(flag_defines(sys.argv[1]) + "\n".join(out))

if __name__ == "__main__":
    main()

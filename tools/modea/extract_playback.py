"""Extract the playback section (track_close/refill/track_open/pump) of
main/mp3_player.c VERBATIM for the law-1 harness, renaming its calls to
mp3dec_decode_frame( as H_decode( so the harness can count every frame
consumed from the file (the ground truth). Adapted from the 2026-11-27
adversarial review's extract3.py. Fails loudly if a marker is missing or
the decode-call count changes - the harness must never silently test
something other than the shipped code.
usage: python3 -I tools/modea/extract_playback.py main/mp3_player.c > play_extract.inc
"""
import sys

PLAY = ("/* -------------------------------------------------------------- playback */",
        "/* ================= SESSION (player task only)")


def main():
    src = open(sys.argv[1]).read()
    a, b = PLAY
    if src.count(a) != 1 or src.count(b) != 1 or src.index(a) > src.index(b):
        sys.exit("extract_playback: marker problem: %r .. %r" % (a, b))
    play = src[src.index(a):src.index(b)]
    n = play.count("mp3dec_decode_frame(")
    if n != 3:
        sys.exit("extract_playback: expected 3 decode calls (prime, skip, "
                 "decode), found %d - update the harness" % n)
    sys.stdout.write(play.replace("mp3dec_decode_frame(", "H_decode("))


if __name__ == "__main__":
    main()

"""Extract whm_mp3_a_on_beacon() (the rx-task beacon filter) verbatim from
main/mp3_player.c for the fault suite. From the adversarial review's
extract2.py; the engine itself comes from tools/modea/extract_engine.py.
usage: python3 -I tools/modea/faults/extract_beacon.py main/mp3_player.c > beacon_extract.inc
"""
import sys

def main():
    src = open(sys.argv[1]).read()
    key = "void whm_mp3_a_on_beacon("
    if src.count(key) != 1:
        sys.exit("extract_beacon: marker problem")
    i = src.index(key)
    j = src.index("\n}\n", i) + 3
    sys.stdout.write(src[i:j])

if __name__ == "__main__":
    main()

"""Holds defer_test's output to the deferred console's promises."""
import re, sys
out, err, mode = sys.argv[1], sys.argv[2], sys.argv[3]
m = re.search(r"wrote (\d+) dropped (\d+)", open(err).read())
if not m:
    sys.exit("DEFER %s: no report from the test" % mode)
wrote, dropped = int(m.group(1)), int(m.group(2))
lines = open(out, encoding="utf-8", errors="replace").read().split("\n")
if lines and lines[-1] == "":
    lines.pop()
pad = ("abcdefghijklmnopqrstuvwxyz" * 8)
seen, last, noted, bad = 0, -1, 0, []
for l in lines:
    n = re.fullmatch(r"\[console: (\d+) line\(s\) of the display task's output "
                     r"dropped - the console wasn't keeping up\]", l)
    if n:
        noted += int(n.group(1)); continue
    if l in ("partial-line-joined", "END"):
        seen += 1; continue
    if mode == "mix" and re.fullmatch(r"X\d{5} the other task, whole", l):
        continue
    k = re.fullmatch(r"L(\d{5}) (.*)", l)
    if not k:
        bad.append(l[:60]); continue
    i = int(k.group(1))
    if i <= last or k.group(2) != pad[:(i * 7) % 200]:
        bad.append(l[:60]); continue
    last = i; seen += 1
ok = not bad and seen + dropped == wrote and noted == dropped
if mode == "slow":
    ok = ok and dropped > 0                       # the stall must show
print("DEFER %-4s | %d written, %d delivered whole and in order, %d dropped, "
      "the note says %d | %s%s" % (mode, wrote, seen, dropped, noted,
      "PASS" if ok else "FAIL", ("  bad: %r" % bad[:3]) if bad else ""))
sys.exit(0 if ok else 1)

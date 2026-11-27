"""Cut hc_get / hc_put / hc_drop out of main/http_svc.c, unmodified but
for the card paths (pointed at a scratch dir), for the host test."""
import re, sys
src, card = sys.argv[1], sys.argv[2]
s = open(src).read()
out = []
for sig in ("static bool hc_get(", "static void hc_put(", "static void hc_drop("):
    i = s.find(sig)
    if i < 0:
        sys.exit("HASHCACHE: %s not found in %s" % (sig.strip("("), src))
    j = s.index("\n}\n", i) + 3
    out.append(s[i:j])
body = "\n".join(out).replace("/sdcard/.whmhash", card + "/.whmhash")
print("#include <stdbool.h>\n#include <stdio.h>\n#include <stdlib.h>\n"
      "#include <string.h>\n#include <unistd.h>\n" + body)

/* THE HASH CACHE (0.74.2 review #6) - host test of http_svc.c's sidecar:
   a replaced file's old hash must not survive hc_drop, other names must,
   and the newest line for a name wins. The real functions, cut out
   mechanically (extract.py), the card a scratch directory. */
#include <stdio.h>
#include <string.h>
#include "hc_cut.c"
#define H(c) c c c c c c c c c c c c c c c c c c c c c c c c c c c c c c c c \
             c c c c c c c c c c c c c c c c c c c c c c c c c c c c c c c c
int main(void)
{
    char out[65];
    int bad = 0;
    hc_put("Song A.mp3", 4000, H("1"));
    hc_put("other.whm", 77, H("2"));
    hc_put("Song B (live).mp3", 4000, H("3"));
    hc_drop("Song A.mp3");                  /* a same-size replacement */
    if (hc_get("Song A.mp3", 4000, out)) {
        printf("HASHCACHE | the replaced file's old hash survives hc_drop "
               "(sha %.8s...) | FAIL\n", out); bad++;
    }
    if (!hc_get("other.whm", 77, out) || strcmp(out, H("2"))) {
        printf("HASHCACHE | hc_drop took another name's line | FAIL\n"); bad++;
    }
    if (!hc_get("Song B (live).mp3", 4000, out) || strcmp(out, H("3"))) {
        printf("HASHCACHE | hc_drop took a name that only shares a size | FAIL\n");
        bad++;
    }
    hc_put("Song A.mp3", 4000, H("4"));
    hc_put("Song A.mp3", 4000, H("5"));      /* appended, never dropped */
    if (!hc_get("Song A.mp3", 4000, out) || strcmp(out, H("5"))) {
        printf("HASHCACHE | the newest line for a name does not win | FAIL\n");
        bad++;
    }
    if (!bad) printf("HASHCACHE | a replaced file's hash is forgotten, other "
                     "names kept, the newest line wins | PASS\n");
    return bad ? 1 : 0;
}

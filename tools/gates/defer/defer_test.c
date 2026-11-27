/* THE CONSOLE, LATER - host test of main/whm_defer.c (0.74.2, FS-5).
   The real file, compiled for the host; the drain task a real thread.
   usage: defer_test fast > out      (a console that keeps up)
          defer_test slow | (sleep 2; cat) > out   (one that stalls)
   It writes a known set of lines through the deferred stdout, waits for
   the drain, and reports on stderr: "wrote N dropped D". The checker
   (defer_check.py) holds the output to: every line whole, in order, and
   delivered + dropped = written, with the drop note saying how many. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "whm_defer.h"
static const char k_pad[] =
    "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnop"
    "qrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdef"
    "ghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuv";
int main(int argc, char **argv)
{
    int slow = argc > 1 && !strcmp(argv[1], "slow");
    if (!whm_defer_stdout()) { fprintf(stderr, "FAIL: no defer\n"); return 2; }
    if (whm_defer_stdout()) { fprintf(stderr, "FAIL: a second writer\n"); return 2; }
    long wrote = 0;
    for (int i = 0; i < 3000; i++) {             /* lengths 7..206 */
        printf("L%05d %.*s\n", i, (i * 7) % 200, k_pad);
        wrote++;
        if (!slow && i % 10 == 9) usleep(1000);
    }
    printf("partial-"); printf("line-"); printf("joined\n");   /* one line */
    wrote++;
    printf("END\n");
    wrote++;
    sleep(slow ? 6 : 2);                          /* the drain catches up */
    fprintf(stderr, "wrote %ld dropped %u\n", wrote, whm_defer_dropped());
    return 0;
}

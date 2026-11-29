/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* A TIMESTAMPED LINE IS ONE WRITE (0.74.2-rc12) - the host test.
 *
 * The tree's own stamp functions (extracted from main/sync.c by
 * tools/gates/lts_test.sh: lts_stamp, whm_ltsf, whm_lts_begin, whm_lts_end;
 * an rc11 tree's whm_lts) write to one console stream shared by threads, as
 * a panel's tasks share the console's FILE: two threads write stamped lines
 * in one call (whm_ltsf), one writes stamped lines in three pieces
 * (whm_lts_begin, three printfs, whm_lts_end), two write plain lines - the
 * console task's 'brief:' (printf) and IDF's logger (one vprintf a line).
 *
 *   nbf: the stream unbuffered, and every write that does not end a line
 *        yields the processor - the scheduler at its worst, another task
 *        run right there;
 *   lbf: the stream line-buffered (the console's own buffering): pieces
 *        wait in the FILE's buffer for their newline, any task's.
 *
 * Every line must come out whole: a stamp with its own line, or a plain
 * line - never one inside another - and every line written must be there,
 * in its thread's order. An rc11 tree (whm_lts() only) runs its own call
 * pattern, whm_lts(); printf(...), and fails.
 *   usage: lts_test nbf|lbf      exit 0: every line whole */
#define _GNU_SOURCE
#include <pthread.h>
#include <regex.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if HAVE_LTSF
void whm_ltsf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void whm_lts_begin(void);
void whm_lts_end(void);
#else
void whm_lts(void);
#endif

#define N 3000                        /* lines a thread */
static char *g_buf;
static size_t g_n, g_cap;
static int g_yield;

/* the console: glibc calls this holding the stream's lock */
static ssize_t con_write(void *ck, const char *b, size_t n)
{
    (void)ck;
    if (g_n + n > g_cap) {
        g_cap = (g_n + n) * 2;
        g_buf = realloc(g_buf, g_cap);
        if (!g_buf) abort();
    }
    memcpy(g_buf + g_n, b, n);
    g_n += n;
    if (g_yield && n && b[n - 1] != '\n')
        for (int i = 0; i < 4; i++) sched_yield();
    return (ssize_t)n;
}

static void *t_one(void *a)           /* a line in one call */
{
    int id = (int)(intptr_t)a;
    for (int i = 0; i < N; i++) {
#if HAVE_LTSF
        whm_ltsf("F%d %06d the line, whole\n", id, i);
#else
        whm_lts();
        printf("F%d %06d the line, whole\n", id, i);
#endif
    }
    return NULL;
}

static void *t_pieces(void *a)        /* a line in three pieces */
{
    int id = (int)(intptr_t)a;
    for (int i = 0; i < N; i++) {
#if HAVE_LTSF
        whm_lts_begin();
#else
        whm_lts();
#endif
        printf("B%d %06d in", id, i);
        printf(" three");
        printf(" pieces\n");
#if HAVE_LTSF
        whm_lts_end();
#endif
    }
    return NULL;
}

static void logv(const char *fmt, ...)  /* IDF's logger: one vprintf */
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

static void *t_plain(void *a)         /* 'brief:' and a log line */
{
    int id = (int)(intptr_t)a;
    for (int i = 0; i < N; i++) {
        if (i & 1) printf("brief: P%d %06d fw=x up=1\n", id, i);
        else logv("I (%d) whm_sync: P%d %06d heard\n", i, id, i);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "nbf";
    FILE *con = fopencookie(NULL, "w", (cookie_io_functions_t){ .write = con_write });
    if (!con) return 2;
    if (!strcmp(mode, "nbf")) {
        setvbuf(con, NULL, _IONBF, 0);
        g_yield = 1;
    } else {
        static char lb[512];
        setvbuf(con, lb, _IOLBF, sizeof(lb));
    }
    stdout = con;                      /* every thread's console */
    pthread_t t[5];
    pthread_create(&t[0], NULL, t_one, (void *)(intptr_t)1);
    pthread_create(&t[1], NULL, t_one, (void *)(intptr_t)2);
    pthread_create(&t[2], NULL, t_pieces, (void *)(intptr_t)3);
    pthread_create(&t[3], NULL, t_plain, (void *)(intptr_t)4);
    pthread_create(&t[4], NULL, t_plain, (void *)(intptr_t)5);
    for (int i = 0; i < 5; i++) pthread_join(t[i], NULL);
    fflush(con);

    regex_t rf, rb, rp, rl;
    regcomp(&rf, "^\\[[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3}\\] F([12]) ([0-9]{6}) the line, whole$",
            REG_EXTENDED);
    regcomp(&rb, "^\\[[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3}\\] B(3) ([0-9]{6}) in three pieces$",
            REG_EXTENDED);
    regcomp(&rp, "^brief: P([45]) ([0-9]{6}) fw=x up=1$", REG_EXTENDED);
    regcomp(&rl, "^I \\([0-9]+\\) whm_sync: P([45]) ([0-9]{6}) heard$", REG_EXTENDED);
    long next[6] = { 0 }, bad = 0, whole = 0;
    char first_bad[200] = "";
    char *p = g_buf, *end = g_buf + g_n;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char line[256];
        size_t k = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, p, k);
        line[k] = 0;
        p += len + (nl ? 1 : 0);
        regmatch_t m[3];
        int ok = 0, id = 0;
        long seq = -1;
        if (!regexec(&rf, line, 3, m, 0) || !regexec(&rb, line, 3, m, 0) ||
            !regexec(&rp, line, 3, m, 0) || !regexec(&rl, line, 3, m, 0)) {
            id = line[m[1].rm_so] - '0';
            seq = strtol(line + m[2].rm_so, NULL, 10);
            ok = 1;
        }
        long want = next[id];
        if (ok && seq == want) {
            next[id] = seq + 1;
            whole++;
        } else {
            if (!bad) snprintf(first_bad, sizeof(first_bad), "%.190s", line);
            bad++;
            if (ok && seq > want) next[id] = seq + 1;   /* a line lost before it */
        }
    }
    long missing = 0;
    for (int id = 1; id <= 5; id++) missing += next[id] < N ? N - next[id] : 0;
    /* stdout is the console under test: the report goes to stderr */
    fprintf(stderr, "lts %s: %ld lines whole, %ld not (e.g. '%s'), %ld missing, of %d\n", mode,
            whole, bad, first_bad, missing, 5 * N);
    return bad || missing || whole != 5 * N ? 1 : 0;
}

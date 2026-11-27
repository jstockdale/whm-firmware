/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* whm_defer.c - one task's console output, printed later (whm_defer.h).
   The ring has ONE writer (the task whose stdout it is) and ONE reader
   (whm_cout), so it needs no lock: each side owns its index and publishes
   it with release/acquire. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE                    /* fopencookie (IDF defines it) */
#endif
#include "whm_defer.h"
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"

#define DQ_N 4096u                     /* ring bytes: ~20 diag lines */
EXT_RAM_BSS_ATTR static char s_ring[DQ_N];
EXT_RAM_BSS_ATTR static char s_lbuf[384];   /* the writer's line buffer */
static uint32_t s_head, s_tail;        /* free-running byte counts */
static uint32_t s_drop;                /* writes (lines) that didn't fit */
static TaskHandle_t s_task;
static FILE *s_out;                    /* the console stdout the writer had */

static ssize_t dq_write(void *cookie, const char *b, size_t n)
{
    (void)cookie;
    uint32_t h = s_head;                               /* only I move it */
    uint32_t t = __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE);
    if (n > DQ_N - (h - t)) {                          /* no room: drop */
        __atomic_add_fetch(&s_drop, 1u, __ATOMIC_RELAXED);
        return (ssize_t)n;                             /* never an error */
    }
    uint32_t o = h % DQ_N, k = DQ_N - o;
    if (k > n) k = (uint32_t)n;
    memcpy(s_ring + o, b, k);
    memcpy(s_ring, b + k, n - k);
    __atomic_store_n(&s_head, h + (uint32_t)n, __ATOMIC_RELEASE);
    xTaskNotifyGive(s_task);
    return (ssize_t)n;
}

static size_t dq_utoa(char *p, uint32_t v)   /* no printf on this stack */
{
    char t[10];
    size_t n = 0;
    do { t[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    for (size_t i = 0; i < n; i++) p[i] = t[n - 1 - i];
    return n;
}

static void dq_task(void *arg)
{
    (void)arg;
    static char out[256];
    uint32_t told = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
        bool any = false;
        for (;;) {
            uint32_t t = s_tail;                       /* only I move it */
            uint32_t h = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
            if (h == t) break;
            uint32_t n = h - t;
            if (n > sizeof(out)) n = sizeof(out);
            uint32_t o = t % DQ_N, k = DQ_N - o;
            if (k > n) k = n;
            memcpy(out, s_ring + o, k);
            memcpy(out + k, s_ring, n - k);
            __atomic_store_n(&s_tail, t + n, __ATOMIC_RELEASE);
            fwrite(out, 1, n, s_out);                  /* may wait: fine */
            any = true;
        }
        uint32_t d = __atomic_load_n(&s_drop, __ATOMIC_RELAXED);
        if (d != told) {
            static const char a[] = "[console: ";
            static const char z[] = " line(s) of the display task's output "
                                    "dropped - the console wasn't keeping "
                                    "up]\n";
            char m[sizeof(a) + 10 + sizeof(z)];
            size_t k = sizeof(a) - 1;
            memcpy(m, a, k);
            k += dq_utoa(m + k, d - told);
            memcpy(m + k, z, sizeof(z) - 1);
            k += sizeof(z) - 1;
            fwrite(m, 1, k, s_out);
            told = d;
            any = true;
        }
        if (any) fflush(s_out);
    }
}

bool whm_defer_stdout(void)
{
    if (s_task) return false;                      /* one writer, ever */
    static const cookie_io_functions_t io = { .write = dq_write };
    FILE *f = fopencookie(NULL, "w", io);
    if (!f) return false;
    setvbuf(f, s_lbuf, _IOLBF, sizeof(s_lbuf));
    s_out = stdout;
    if (xTaskCreatePinnedToCore(dq_task, "whm_cout", 2560, NULL, 3, &s_task,
                                tskNO_AFFINITY) != pdPASS) {
        s_task = NULL;
        fclose(f);
        return false;
    }
    stdout = f;                         /* this task's, and only this task's */
    return true;
}

uint32_t whm_defer_dropped(void)
{
    return __atomic_load_n(&s_drop, __ATOMIC_RELAXED);
}

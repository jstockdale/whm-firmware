/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: stdio.h - stdout, one per task, as newlib's.
 *
 * On the device every task has its own stdout: newlib's reent, IDF gives
 * each task one (`stdout` is the running task's _REENT->_stdout - the
 * console's FILE until that task sets its own). glibc's is one for the
 * whole process. The firmware sets its own twice: the display task's
 * console deferral (whm_defer.c: "this task's, and only this task's") and
 * a fleet line's captured answer (sync.c) - with glibc's, every task's
 * output went there while it was set. Here, for the firmware's sources and
 * IDF's, `stdout` is the running task's (rt/vf_rtos.c), and printf,
 * vprintf, puts and putchar write to it. The runtime's own sources
 * (VF_RUNTIME) see glibc's as it is. */
#pragma once
#include_next <stdio.h>

#if !defined(VF_RUNTIME)
FILE **vf_task_stdout(void);
int vf_puts(const char *s);

#undef stdout
#define stdout (*vf_task_stdout())

#undef printf
#define printf(...) fprintf(stdout, __VA_ARGS__)
#undef vprintf
#define vprintf(fmt, ap) vfprintf(stdout, (fmt), (ap))
#undef puts
#define puts(s) vf_puts(s)
#undef putchar
#define putchar(c) fputc((c), stdout)
#endif

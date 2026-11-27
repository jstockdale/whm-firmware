/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
/* THE CONSOLE, LATER (0.74.2, FS-5): a task's printf without the wait.
   The UI task printed straight to the console, between its draw and its
   flip. The console blocks its writer whenever its buffer is full - 50 ms
   once per fill when the USB host reads slowly or not at all - and every
   task's printf shares one stdout lock, so a long 'status' printing to a
   slow host held the UI's next line, and the flip behind it.
   whm_defer_stdout() gives the CALLING task its own stdout: line-buffered,
   and every line goes into a ring and nowhere else - a write never waits;
   a line that doesn't fit is dropped and counted. A low-priority task
   prints the ring to the console, in order, and says when lines were
   dropped. Other tasks' output is untouched. Returns false (and leaves
   stdout as it was) if the ring's task can't start. One task only: the
   ring has one writer. */
bool whm_defer_stdout(void);
/* lines dropped since boot (the console wasn't keeping up) */
uint32_t whm_defer_dropped(void);

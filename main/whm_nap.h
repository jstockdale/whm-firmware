/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdint.h>
/* A sub-tick wait that BLOCKS (0.74.2). esp_rom_delay_us() spins at the
   caller's priority: during a live fan-out the httpd task (5) spun through
   every pacing gap and ENOMEM backoff, starving fleet_exec (4), the TSF
   task (3) and IDLE on that core (0.74.1 review #9). whm_nap_us() arms a
   one-shot esp_timer and sleeps on a semaphore instead; the core is free
   meanwhile. Waits under 50 us, and any wait before whm_nap_init() (or if
   the timer cannot be armed), still spin. Callers are tasks, never ISRs;
   two napping tasks take turns. */
void whm_nap_init(void);
void whm_nap_us(uint32_t us);

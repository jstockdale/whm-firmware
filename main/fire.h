/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* fire.h - THE FIREPLACE ON A PANEL (0.76.0): 'pattern fire'. Naomi
 * Most's fireplace (fire_core.c: the model, the picture), fed from her
 * server's /api/torrents by one panel and the fleet beacon to the rest.
 * docs/FIRE.md. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* settings from NVS; the poller if this panel has a source */
void whm_fire_init(void);
/* this panel's frame for the line t (the display task, drawn ahead of its
   line); fleet_clock: t is on the TSF; idx of n: its place on the strip */
void whm_fire_frame(int64_t t, bool fleet_clock, uint8_t idx, uint8_t n);
/* the console verb */
int whm_fire_cmd(int argc, char **argv);
/* a fire beacon off the fleet link (sync.c, sealed and not this panel's
   own): its sender and len == sizeof(fire_wire_t) */
void whm_fire_rx(const void *wire, int len);

#ifdef __cplusplus
}
#endif

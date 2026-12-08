/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_check.h"
#ifdef __cplusplus
extern "C" {
#endif

esp_err_t whm_wifi_start(void);

/* runtime control (persists to NVS, applies immediately, no reboot) */
esp_err_t whm_wifi_join(const char *ssid, const char *pass);
esp_err_t whm_wifi_softap(const char *ssid, const char *pass); /* NULLs -> Kconfig defaults */
esp_err_t whm_wifi_clear(void);

/* introspection */
bool    whm_wifi_is_sta(void);
bool    whm_wifi_connected(void);
void    whm_wifi_status_print(void);
/* (0.76.0-rc11) THE AIR: what this panel's own transmissions did (the Wi-Fi
   driver's per-frame result), the aggregation it runs with, and Bluetooth's
   share of the radio - one line ("  air: ...") for 'wifi air', 'media
   status' and GET /stream/status; 'wifi ampdu tx|rx on|off' (next boot);
   'wifi stats' (the driver's own counters, to the console) */
void    whm_wifi_air_line(void);
void    whm_wifi_air_counts(uint32_t *ok, uint32_t *fail);
int     whm_wifi_ampdu_cmd(int argc, char **argv);
int     whm_wifi_width_cmd(int argc, char **argv);   /* (rc12) wifi width [20|40] */
void    whm_wifi_driver_stats(void);
int     whm_wifi_scan_print(void);          /* returns AP count, -1 on error */
int64_t whm_wifi_tsf_now(void);
const char *whm_wifi_ssid(void);
int     whm_wifi_rssi(void);                 /* 127 when n/a */
/* (0.76.0-rc16) ONE ACCESS POINT (wifi_tsf.c): the radio this station is on
   - its address's last two bytes, 0 when on none (or not a station); a move
   to the radio another panel names, if it is heard from here (false: not
   started - off the network, moving already, or already there); and what
   happened: moves made, moves that could not be, disconnects and the last
   one's reason (the driver's), the channel, whether the join is pinned */
uint16_t whm_wifi_ap16(void);
bool    whm_wifi_move_to(uint16_t ap16);
void    whm_wifi_ap_stats(uint32_t *moves, uint32_t *fails, uint32_t *disc, uint8_t *reason,
                          uint8_t *chan, bool *pinned);
esp_err_t whm_wifi_ip_str(char *out, size_t out_len);
esp_err_t whm_wifi_ip4(uint32_t *ip, uint32_t *mask);   /* net order */
int     whm_wifi_ap_stations(void);          /* -1 when not SoftAP */
bool    whm_wifi_drift(double *ppm);
const char *whm_wifi_ap_default_psk(void);

#ifdef __cplusplus
}
#endif

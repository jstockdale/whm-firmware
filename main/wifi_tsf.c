/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * wifi_tsf.c - WiFi manager + TSF clock observation.
 *
 * Credential precedence:
 *   1. NVS (set at runtime via the console: `wifi join` / `wifi ap`)
 *   2. Kconfig compile-time defaults (WHM_WIFI_SSID, ...)
 *   3. SoftAP fallback (WHM_SOFTAP_SSID)
 *
 * Runtime switching is first-class: `wifi join`/`wifi ap` reconfigure the
 * running stack without a reboot. Both default netifs (STA + AP) are created
 * once at start; mode changes only flip esp_wifi mode/config.
 *
 * Power save stays OFF always (TSF accuracy + streaming latency).
 *
 * TSF observer: samples esp_wifi_get_tsf_time() every 2s and computes the
 * drift vs the local crystal in ppm. In STA mode this is the AP-vs-us clock
 * offset that 802.11 corrects continuously - the number the whole sync
 * design rests on. Latest snapshot is queryable from the console (`tsf`).
 */
#include "wifi_tsf.h"
#include "settings.h"
#include "timesync.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_private/wifi.h"         /* (rc11) esp_wifi_set_tx_done_cb */
#include "whlink.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "sdkconfig.h"

static const char *TAG = "whm_wifi";

typedef enum { WHM_MODE_SOFTAP = 0, WHM_MODE_STA = 1 } whm_wifi_mode_t;

static whm_wifi_mode_t s_desired = WHM_MODE_SOFTAP;
static volatile bool s_connected = false;
static esp_netif_t *s_netif_sta = NULL;
static esp_netif_t *s_netif_ap = NULL;
static char s_cur_ssid[33] = "";

/* latest TSF drift snapshot for the console */
static volatile int64_t s_last_tsf = 0;
static volatile double s_last_ppm = 0.0;
static volatile bool s_ppm_valid = false;

static wifi_interface_t tsf_if(void)
{
    return (s_desired == WHM_MODE_STA) ? WIFI_IF_STA : WIFI_IF_AP;
}

/* (0.76.0-rc12) TWENTY MEGAHERTZ. An ESP32-S3 station takes a 40 MHz
   channel when the access point offers one (Espressif's default), and the
   owner's gateway offered it on 2.4 GHz: channel 11 and, below it, 7 -
   across every neighbour on 6. His rc11 probes: every panel's downlink held
   0.3-2.5 s at a time, all three at the same instant, released together on
   the gateway's beacon beat, the panels alive and sending throughout (the
   forensics and the audit of 2026-12-01: the gateway holding what it has
   for them - waiting, most likely, for both halves of the wide channel).
   A panel needs 1 Mbit/s of the 72 that 20 MHz carries. So it asks for 20
   MHz, as a station and as an access point, whatever is offered; 'wifi
   width 40' (saved, from the next boot) for a test. */
static uint8_t s_bw40;              /* NVS w_bw40: 1 = take 40 MHz where offered */
static uint32_t s_chan_chg, s_bcn_to;   /* home channel changes, beacon timeouts */
static void pin_width(wifi_interface_t ifx)
{
    esp_err_t e = esp_wifi_set_bandwidth(ifx, s_bw40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
    if (e != ESP_OK)
        ESP_LOGW(TAG, "the channel width was not set (%s)", esp_err_to_name(e));
}

/* (0.76.0-rc16) ONE ACCESS POINT. The fleet's clock is the TSF of the
 * access point a panel has joined, and a network name served by two radios
 * (a mesh, an extender, a second access point) has two of them. The owner's
 * split (2026-12-08): One on one radio, Two and Three on another after a
 * power cycle, their clocks 310 s apart - one fleet key, two anchors. A
 * panel joined the first radio that answered its scan (the driver's fast
 * scan), not the strongest: Two and Three sat beside One (-47 dBm) on a
 * radio they heard at -65. Now:
 *  - the join scans every channel and takes the strongest radio of the name;
 *  - the panel knows the radio it is on (its address's last two bytes are
 *    its word for it: whm_wifi_ap16, in the verified announce);
 *  - whm_wifi_move_to() joins the radio another panel names (sync.c: the
 *    fleet's best-ranked panel's), if this panel hears it: a scan of the
 *    name, then a join pinned to that address. A pinned join that fails
 *    three times running goes back to the strongest radio (the fleet's
 *    may be gone).
 * Nothing is saved: a boot joins the strongest and moves if it must. */
#define MOVE_MIN_RSSI  (-85)           /* a radio weaker than this is not moved to */
#define PIN_TRIES      3               /* failed pinned joins before any radio will do */
static uint8_t s_bssid[6];             /* the radio joined (while s_have_ap) */
static volatile bool s_have_ap;
static volatile uint8_t s_ap_chan;
static volatile bool s_pin;            /* the join is pinned to one radio (a move) */
static volatile uint8_t s_pin_fails;
static volatile bool s_moving;
static volatile uint32_t s_moves, s_move_fails, s_disc;
static volatile uint8_t s_disc_reason;

uint16_t whm_wifi_ap16(void)
{
    if (s_desired != WHM_MODE_STA || !s_have_ap) return 0;
    uint16_t v = (uint16_t)((s_bssid[4] << 8) | s_bssid[5]);
    return v ? v : 0xFFFF;             /* 0 is 'not said' on the wire */
}

void whm_wifi_ap_stats(uint32_t *moves, uint32_t *fails, uint32_t *disc, uint8_t *reason,
                       uint8_t *chan, bool *pinned)
{
    if (moves) *moves = s_moves;
    if (fails) *fails = s_move_fails;
    if (disc) *disc = s_disc;
    if (reason) *reason = s_disc_reason;
    if (chan) *chan = s_have_ap ? s_ap_chan : 0;
    if (pinned) *pinned = s_pin;
}

static void move_task(void *arg)
{
    uint16_t want = (uint16_t)(uintptr_t)arg;
    wifi_scan_config_t sc = { 0 };
    sc.ssid = (uint8_t *)s_cur_ssid;   /* this network's radios alone */
    wifi_ap_record_t *recs = NULL, hit;
    memset(&hit, 0, sizeof(hit));
    uint16_t n = 0;
    bool found = false;
    esp_err_t e = esp_wifi_scan_start(&sc, true);
    if (e == ESP_OK) {
        esp_wifi_scan_get_ap_num(&n);
        if (n > 12) n = 12;
        recs = calloc(n ? n : 1, sizeof(*recs));
        if (recs && esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
            for (int i = 0; i < n; i++) {
                uint16_t v = (uint16_t)((recs[i].bssid[4] << 8) | recs[i].bssid[5]);
                if (!v) v = 0xFFFF;
                if (v != want || strncmp((const char *)recs[i].ssid, s_cur_ssid, 32) != 0)
                    continue;
                if (!found || recs[i].rssi > hit.rssi) hit = recs[i];
                found = true;
            }
        } else {
            esp_wifi_clear_ap_list();
            n = 0;
        }
    }
    wifi_config_t cfg;
    if (found && hit.rssi >= MOVE_MIN_RSSI && s_desired == WHM_MODE_STA &&
        esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
        memcpy(cfg.sta.bssid, hit.bssid, 6);
        cfg.sta.bssid_set = 1;
        cfg.sta.channel = hit.primary;
        ESP_LOGW(TAG, "moving to the fleet's access point ..:%02x:%02x (channel %u, %d dBm) "
                 "from ..:%02x:%02x", (unsigned)hit.bssid[4], (unsigned)hit.bssid[5],
                 (unsigned)hit.primary, (int)hit.rssi, (unsigned)s_bssid[4],
                 (unsigned)s_bssid[5]);
        s_pin = true;
        s_pin_fails = 0;
        s_moves++;
        esp_wifi_set_config(WIFI_IF_STA, &cfg);
        esp_wifi_disconnect();         /* the event's handler joins again: pinned */
    } else {
        s_move_fails++;
        if (e != ESP_OK)
            ESP_LOGW(TAG, "no move to the fleet's access point ..:%02x:%02x: the scan failed (%s)",
                     (unsigned)(want >> 8), (unsigned)(want & 255), esp_err_to_name(e));
        else if (found)
            ESP_LOGW(TAG, "no move to the fleet's access point ..:%02x:%02x: too weak here "
                     "(%d dBm; %d at least)", (unsigned)(want >> 8), (unsigned)(want & 255),
                     (int)hit.rssi, MOVE_MIN_RSSI);
        else
            ESP_LOGW(TAG, "no move to the fleet's access point ..:%02x:%02x: not heard from "
                     "here (%u of this network's radios heard)", (unsigned)(want >> 8),
                     (unsigned)(want & 255), (unsigned)n);
    }
    free(recs);
    s_moving = false;
    vTaskDelete(NULL);
}

bool whm_wifi_move_to(uint16_t ap16)
{
    if (s_desired != WHM_MODE_STA || !s_connected || s_moving || !ap16 ||
        ap16 == whm_wifi_ap16())
        return false;
    s_moving = true;
    if (xTaskCreatePinnedToCore(move_task, "whm_apmove", 4096,
                                (void *)(uintptr_t)ap16, 3, NULL, 0) != pdPASS) {
        s_moving = false;
        return false;
    }
    return true;
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_desired == WHM_MODE_STA) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        /* (rc16) the radio joined */
        wifi_event_sta_connected_t *c = (wifi_event_sta_connected_t *)data;
        memcpy(s_bssid, c->bssid, 6);
        s_ap_chan = c->channel;
        s_have_ap = true;
        s_pin_fails = 0;
        ESP_LOGI(TAG, "on access point ..:%02x:%02x, channel %u%s", (unsigned)c->bssid[4],
                 (unsigned)c->bssid[5], (unsigned)c->channel,
                 s_pin ? " (the fleet's: pinned)" : "");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        if (s_connected) whm_timesync_net_down();
        bool was_on = s_have_ap;       /* a drop; else a join that failed */
        s_connected = false;
        s_have_ap = false;
        s_disc++;
        s_disc_reason = d->reason;
        if (s_desired == WHM_MODE_STA) {
            /* (rc16) with the driver's reason: until rc16 it went unsaid
               (the 2 Dec probe: two drops, the cause unread) */
            ESP_LOGW(TAG, "STA disconnected (reason %u), retrying", (unsigned)d->reason);
            /* a pinned join that fails PIN_TRIES times running lets go:
               the fleet's radio may be gone for good. Three, so a radio
               that restarts (the 2 Dec probe: gone ~7 s, two joins failed)
               is come back to, not left */
            if (s_pin && !was_on && ++s_pin_fails >= PIN_TRIES) {
                wifi_config_t cfg;
                if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
                    ESP_LOGW(TAG, "the fleet's access point ..:%02x:%02x does not answer - "
                             "joining the strongest", (unsigned)cfg.sta.bssid[4],
                             (unsigned)cfg.sta.bssid[5]);
                    cfg.sta.bssid_set = 0;
                    cfg.sta.channel = 0;
                    esp_wifi_set_config(WIFI_IF_STA, &cfg);
                }
                s_pin = false;
                s_pin_fails = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        s_connected = true;
        ESP_LOGI(TAG, "STA got IP: " IPSTR, IP2STR(&e->ip_info.ip));
        whm_timesync_net_up();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "SoftAP: station joined");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "SoftAP: station left");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_HOME_CHANNEL_CHANGE) {
        /* (rc12) the access point moved, or changed its width: until rc12
           this went by unsaid (the audit, S3) */
        wifi_event_home_channel_change_t *e = (wifi_event_home_channel_change_t *)data;
        s_chan_chg++;
        ESP_LOGW(TAG, "the channel changed: %u (%s) -> %u (%s)", (unsigned)e->old_chan,
                 e->old_snd == WIFI_SECOND_CHAN_NONE ? "20 MHz" : "40 MHz",
                 (unsigned)e->new_chan,
                 e->new_snd == WIFI_SECOND_CHAN_NONE ? "20 MHz" : "40 MHz");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_BEACON_TIMEOUT) {
        s_bcn_to++;
        ESP_LOGW(TAG, "no beacon from the access point (the driver's timeout)");
    }
}

static esp_err_t apply_sta(const char *ssid, const char *pass)
{
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass ? pass : "", sizeof(cfg.sta.password));
    /* (rc16) the strongest radio of the name, not the first to answer */
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    s_pin = false;
    s_pin_fails = 0;

    s_desired = WHM_MODE_STA;
    s_connected = false;
    strlcpy(s_cur_ssid, ssid, sizeof(s_cur_ssid));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set_mode");
    pin_width(WIFI_IF_STA);          /* (rc12) before the start, and the join */
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "set_config");
    esp_wifi_disconnect();          /* harmless if not connected */
    esp_wifi_connect();
    ESP_LOGI(TAG, "STA mode, joining \"%s\"", ssid);
    return ESP_OK;
}

static esp_err_t apply_softap(const char *ssid, const char *pass)
{
    wifi_config_t cfg = {0};
    /* SSID precedence: explicit arg > node name > Kconfig default */
    char node[17] = "";
    const char *use_ssid;
    if (ssid && ssid[0]) {
        use_ssid = ssid;
    } else if (whm_settings_get_str("node", node, sizeof(node)) == ESP_OK &&
               node[0]) {
        use_ssid = node;
    } else {
        use_ssid = CONFIG_WHM_SOFTAP_SSID;
    }
    const char *use_pass = pass ? pass : CONFIG_WHM_SOFTAP_PASSWORD;

    strlcpy((char *)cfg.ap.ssid, use_ssid, sizeof(cfg.ap.ssid));
    strlcpy((char *)cfg.ap.password, use_pass, sizeof(cfg.ap.password));
    cfg.ap.ssid_len = strlen(use_ssid);
    cfg.ap.channel = 6;
    cfg.ap.max_connection = 6;
    cfg.ap.authmode = strlen(use_pass) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    s_desired = WHM_MODE_SOFTAP;
    if (s_connected) whm_timesync_net_down();
    s_connected = false;
    strlcpy(s_cur_ssid, use_ssid, sizeof(s_cur_ssid));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "set_mode");
    pin_width(WIFI_IF_AP);           /* (rc12) its own network too: 20 MHz */
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &cfg), TAG, "set_config");
    ESP_LOGI(TAG, "SoftAP mode, SSID \"%s\" (%s)", use_ssid,
             cfg.ap.authmode == WIFI_AUTH_OPEN ? "open" : "WPA2");
    return ESP_OK;
}

/* ------------------------------------------------------------------ public */

esp_err_t whm_wifi_join(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;
    whm_settings_set_u8("wifi_mode", WHM_MODE_STA);
    whm_settings_set_str("wifi_ssid", ssid);
    whm_settings_set_str("wifi_pass", pass ? pass : "");
    return apply_sta(ssid, pass);
}

const char *whm_wifi_ap_default_psk(void)
{
    return CONFIG_WHM_SOFTAP_PASSWORD;
}

esp_err_t whm_wifi_softap(const char *ssid, const char *pass)
{
    whm_settings_set_u8("wifi_mode", WHM_MODE_SOFTAP);
    if (ssid && ssid[0]) whm_settings_set_str("wifi_ssid", ssid);
    else whm_settings_erase("wifi_ssid");
    if (pass) whm_settings_set_str("wifi_pass", pass);
    else whm_settings_erase("wifi_pass");
    return apply_softap(ssid, pass);
}

esp_err_t whm_wifi_clear(void)
{
    whm_settings_erase("wifi_mode");
    whm_settings_erase("wifi_ssid");
    whm_settings_erase("wifi_pass");
    ESP_LOGI(TAG, "saved WiFi settings cleared; compile-time defaults apply on next boot");
    return ESP_OK;
}

bool whm_wifi_is_sta(void) { return s_desired == WHM_MODE_STA; }
bool whm_wifi_connected(void) { return s_connected; }

void whm_wifi_status_print(void)
{
    printf("mode:      %s\n", s_desired == WHM_MODE_STA ? "STA" : "SoftAP");
    printf("ssid:      %s\n", s_cur_ssid);
    if (s_desired == WHM_MODE_STA) {
        printf("connected: %s\n", s_connected ? "yes" : "no");
        if (s_connected) {
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                printf("rssi:      %d dBm  channel: %d\n", ap.rssi, ap.primary);
                printf("ap:        ..:%02x:%02x%s\n", (unsigned)ap.bssid[4],
                       (unsigned)ap.bssid[5], s_pin ? " (the fleet's: pinned)" : "");
            }
            esp_netif_ip_info_t ip;
            if (s_netif_sta && esp_netif_get_ip_info(s_netif_sta, &ip) == ESP_OK) {
                printf("ip:        " IPSTR "\n", IP2STR(&ip.ip));
            }
        }
    } else {
        wifi_sta_list_t stas;
        if (esp_wifi_ap_get_sta_list(&stas) == ESP_OK) {
            printf("stations:  %d\n", stas.num);
        }
        esp_netif_ip_info_t ip;
        if (s_netif_ap && esp_netif_get_ip_info(s_netif_ap, &ip) == ESP_OK) {
            printf("ip:        " IPSTR "\n", IP2STR(&ip.ip));
        }
    }
    int64_t tsf = esp_wifi_get_tsf_time(tsf_if());
    printf("tsf:       %lld us\n", (long long)tsf);
    if (s_ppm_valid) {
        printf("drift:     %+.1f ppm (tsf vs local crystal, 2s window)\n",
               (double)s_last_ppm);
    }
    printf("powersave: OFF (pinned for TSF accuracy)\n");
}

int whm_wifi_scan_print(void)
{
    wifi_mode_t prev;
    esp_wifi_get_mode(&prev);
    bool restore_ap = false;
    if (prev == WIFI_MODE_AP) {
        /* need a STA interface to scan; keep the AP up meanwhile */
        if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
            printf("scan: could not enable APSTA for scanning\n");
            return -1;
        }
        restore_ap = true;
    }

    printf("scanning...\n");
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err != ESP_OK) {
        printf("scan failed: %s\n", esp_err_to_name(err));
        if (restore_ap) esp_wifi_set_mode(WIFI_MODE_AP);
        return -1;
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 20) n = 20;
    wifi_ap_record_t *recs = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
    if (recs) {
        esp_wifi_scan_get_ap_records(&n, recs);
        printf("%-32s %5s %4s %s\n", "SSID", "RSSI", "CH", "AUTH");
        for (int i = 0; i < n; i++) {
            printf("%-32s %5d %4d %s\n",
                   (char *)recs[i].ssid, recs[i].rssi, recs[i].primary,
                   recs[i].authmode == WIFI_AUTH_OPEN ? "open" : "sec");
        }
        free(recs);
    }
    if (restore_ap) esp_wifi_set_mode(WIFI_MODE_AP);
    return n;
}

const char *whm_wifi_ssid(void) { return s_cur_ssid; }

int whm_wifi_rssi(void)
{
    if (s_desired != WHM_MODE_STA || !s_connected) return 127;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 127;
    return ap.rssi;
}

esp_err_t whm_wifi_ip_str(char *out, size_t out_len)
{
    esp_netif_t *nif = (s_desired == WHM_MODE_STA) ? s_netif_sta : s_netif_ap;
    esp_netif_ip_info_t ip;
    if (!nif || esp_netif_get_ip_info(nif, &ip) != ESP_OK) return ESP_FAIL;
    snprintf(out, out_len, IPSTR, IP2STR(&ip.ip));
    return ESP_OK;
}

/* this unit's IPv4 address and netmask, network byte order (0.74.1: the
   unicast peer table keeps only same-subnet sources) */
esp_err_t whm_wifi_ip4(uint32_t *ip, uint32_t *mask)
{
    esp_netif_t *nif = (s_desired == WHM_MODE_STA) ? s_netif_sta : s_netif_ap;
    esp_netif_ip_info_t i;
    if (!nif || esp_netif_get_ip_info(nif, &i) != ESP_OK) return ESP_FAIL;
    *ip = i.ip.addr;
    *mask = i.netmask.addr;
    return ESP_OK;
}

int whm_wifi_ap_stations(void)
{
    if (s_desired != WHM_MODE_SOFTAP) return -1;
    wifi_sta_list_t l;
    if (esp_wifi_ap_get_sta_list(&l) != ESP_OK) return -1;
    return l.num;
}

int64_t whm_wifi_tsf_now(void)
{
    return esp_wifi_get_tsf_time(tsf_if());
}

bool whm_wifi_drift(double *ppm)
{
    if (!s_ppm_valid) return false;
    *ppm = s_last_ppm;
    return true;
}

/* --------------------------------------------------------------- observer */

static void tsf_task(void *arg)
{
    (void)arg;
    int64_t last_tsf = 0, last_et = 0;
    bool have_last = false;
    uint32_t quiet = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(2000));

        int64_t tsf = esp_wifi_get_tsf_time(tsf_if());
        int64_t et = esp_timer_get_time();
        s_last_tsf = tsf;

        if (tsf == 0) {
            s_ppm_valid = false;
            have_last = false;
            if ((quiet++ % 15) == 0) {
                ESP_LOGD(TAG, "TSF: 0 (no beacon yet / not associated)");
            }
            continue;
        }
        if (have_last) {
            int64_t d_tsf = tsf - last_tsf;
            int64_t d_et = et - last_et;
            double ppm = d_et ? ((double)(d_tsf - d_et) / (double)d_et) * 1e6 : 0.0;
            s_last_ppm = ppm;
            s_ppm_valid = true;
            /* log at low rate; `tsf` console command gives it on demand */
            static bool first_logged = false;
            if (!first_logged) {
                first_logged = true;
                ESP_LOGI(TAG, "TSF locked: %lld us, offset %+.1f ppm "
                              "('tsf' for live; periodic lines at debug)",
                         (long long)tsf, ppm);
            } else if ((quiet++ % 5) == 0) {
                ESP_LOGD(TAG, "TSF=%lld us  offset=%+.1f ppm",
                         (long long)tsf, ppm);
            }
        }
        last_tsf = tsf;
        last_et = et;
        have_last = true;
    }
}

/* --------------------------------------------------------------- the air */
/* (0.76.0-rc11) WHAT THIS PANEL'S TRANSMISSIONS DID. The owner's rc9 and
   rc10 probes: of the panels' packets to the computer 1-2% were lost in a
   good run and 10-25% in a bad one, the other direction 0-3% - and nothing
   on the panel said whether its radio had sent them (AUDIT, "0.76.0-rc11").
   The Wi-Fi driver reports every data frame it is done with, sent (the AP
   acknowledged it) or failed (its retries ran out): counted here. With the
   aggregation (A-MPDU) switchable - some APs lose a station's aggregated
   frames - and Bluetooth's state (it shares the radio by time slices), a
   test can say which of them the loss follows: tools/whm_probe (rc11). */
static volatile uint32_t s_tx_ok, s_tx_fail;
static bool s_tx_cb;
static uint8_t s_ampdu_tx = 1, s_ampdu_rx = 1;     /* as this boot runs */

static void tx_done(uint8_t ifidx, uint8_t *data, uint16_t *len, bool ok)
{
    (void)ifidx; (void)data; (void)len;
    if (ok) s_tx_ok++;                  /* the Wi-Fi task's alone */
    else s_tx_fail++;
}

void whm_wifi_air_counts(uint32_t *ok, uint32_t *fail)
{
    if (ok) *ok = s_tx_ok;
    if (fail) *fail = s_tx_fail;
}

void whm_wifi_air_line(void)
{
    uint32_t ok = s_tx_ok, fail = s_tx_fail;
    uint8_t tx = 1, rx = 1;
    (void)whm_settings_get_u8("w_atx", &tx);
    (void)whm_settings_get_u8("w_arx", &rx);
    /* (rc12) the width in use (the driver's word: no second channel is 20
       MHz), the channel, and what the access point did to them since boot */
    uint8_t ch = 0, bw40 = 0;
    wifi_second_chan_t snd = WIFI_SECOND_CHAN_NONE;
    (void)esp_wifi_get_channel(&ch, &snd);
    (void)whm_settings_get_u8("w_bw40", &bw40);
    printf("  air: tx %lu sent, %lu failed%s; ampdu tx %s rx %s%s; bluetooth %s; "
           "rssi %d; %d MHz (ch %u)%s, %lu channel changes, %lu beacon timeouts\n",
           (unsigned long)ok, (unsigned long)fail,
           s_tx_cb ? "" : " (not counted: no driver callback)",
           s_ampdu_tx ? "on" : "off", s_ampdu_rx ? "on" : "off",
           (tx != 0) != (s_ampdu_tx != 0) || (rx != 0) != (s_ampdu_rx != 0)
               ? " (changes at the next boot)" : "",
           whm_whlink_radio_state(), whm_wifi_rssi(),
           snd == WIFI_SECOND_CHAN_NONE ? 20 : 40, (unsigned)ch,
           (bw40 != 0) != (s_bw40 != 0) ? " (the width asked for changes at the next boot)" : "",
           (unsigned long)s_chan_chg, (unsigned long)s_bcn_to);
}

int whm_wifi_width_cmd(int argc, char **argv)
{
    /* argv: wifi width [20|40] */
    if (argc == 3 && (!strcmp(argv[2], "20") || !strcmp(argv[2], "40"))) {
        esp_err_t e = whm_settings_set_u8("w_bw40", argv[2][0] == '4');
        printf(e == ESP_OK ? "wifi: %s MHz asked for - saved, from the next boot "
               "('reboot')\n" : "wifi: could not save it (%s)\n",
               e == ESP_OK ? argv[2] : esp_err_to_name(e));
        return e == ESP_OK ? 0 : 1;
    }
    if (argc != 2) {
        printf("usage: wifi width        the width in use (the air: line)\n"
               "       wifi width 20|40  ask for 20 MHz (the default) or take 40 where\n"
               "                         the access point offers it (next boot)\n");
        return 1;
    }
    whm_wifi_air_line();
    return 0;
}

int whm_wifi_ampdu_cmd(int argc, char **argv)
{
    /* argv: wifi ampdu [tx|rx on|off] */
    if (argc == 4 && (!strcmp(argv[2], "tx") || !strcmp(argv[2], "rx")) &&
        (!strcmp(argv[3], "on") || !strcmp(argv[3], "off"))) {
        esp_err_t e = whm_settings_set_u8(argv[2][0] == 't' ? "w_atx" : "w_arx",
                                          !strcmp(argv[3], "on"));
        printf(e == ESP_OK ? "wifi: ampdu %s %s - saved, from the next boot "
               "('reboot')\n" : "wifi: could not save it (%s %s)\n", argv[2], argv[3]);
        return e == ESP_OK ? 0 : 1;
    }
    if (argc != 2) {
        printf("usage: wifi ampdu            what this boot runs with\n"
               "       wifi ampdu tx on|off  aggregate what this panel sends (next boot)\n"
               "       wifi ampdu rx on|off  take aggregates from the AP (next boot)\n");
        return 1;
    }
    whm_wifi_air_line();
    return 0;
}

void whm_wifi_driver_stats(void)
{
    printf("wifi: the driver's own counters follow (its log lines)\n");
    esp_err_t e = esp_wifi_statis_dump(0xFFFFFFFFu);
    if (e != ESP_OK) printf("wifi: none (%s)\n", esp_err_to_name(e));
}

/* ------------------------------------------------------------------- start */

esp_err_t whm_wifi_start(void)
{
    /* nvs already initialized by whm_settings_init() in app_main */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif_sta = esp_netif_create_default_wifi_sta();
    s_netif_ap = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    /* (rc11) the aggregation, as 'wifi ampdu tx|rx on|off' saved it (on) */
    (void)whm_settings_get_u8("w_atx", &s_ampdu_tx);
    (void)whm_settings_get_u8("w_arx", &s_ampdu_rx);
    (void)whm_settings_get_u8("w_bw40", &s_bw40);    /* (rc12) 0: 20 MHz */
    if (!s_ampdu_tx) init_cfg.ampdu_tx_enable = 0;
    if (!s_ampdu_rx) init_cfg.ampdu_rx_enable = 0;
    if (!s_ampdu_tx || !s_ampdu_rx)
        printf("wifi: ampdu tx %s rx %s ('wifi ampdu')\n", s_ampdu_tx ? "on" : "OFF",
               s_ampdu_rx ? "on" : "OFF");
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        on_wifi_event, NULL, NULL));

    /* decide initial mode: NVS overrides Kconfig; SoftAP is the floor */
    uint8_t mode = 0xFF;
    char ssid[33] = "", pass[65] = "";
    bool have_nvs_mode = (whm_settings_get_u8("wifi_mode", &mode) == ESP_OK);
    whm_settings_get_str("wifi_ssid", ssid, sizeof(ssid));
    whm_settings_get_str("wifi_pass", pass, sizeof(pass));

    /* wifi must be started before set_config on some paths? No: set mode/config
       then start is the canonical order; events drive connect. */
    if (have_nvs_mode && mode == WHM_MODE_STA && ssid[0]) {
        apply_sta(ssid, pass);
    } else if (have_nvs_mode && mode == WHM_MODE_SOFTAP) {
        apply_softap(ssid[0] ? ssid : NULL, pass[0] ? pass : NULL);
    } else if (strlen(CONFIG_WHM_WIFI_SSID) > 0) {
        apply_sta(CONFIG_WHM_WIFI_SSID, CONFIG_WHM_WIFI_PASSWORD);
    } else {
        apply_softap(NULL, NULL);
    }

    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    s_tx_cb = esp_wifi_set_tx_done_cb(tx_done) == ESP_OK;    /* (rc11) the air */
    ESP_LOGI(TAG, "WiFi power save: DISABLED (required for TSF accuracy)");

    xTaskCreatePinnedToCore(tsf_task, "whm_tsf", 3072, NULL, 3, NULL, 0);
    return ESP_OK;
}

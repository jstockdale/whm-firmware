/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/*
 * console.c - interactive REPL over USB-Serial-JTAG (this board's only
 * exposed console; UART0's default pins are repurposed for I2S/SD here).
 *
 * Commands:
 *   wifi status                 mode, ssid, ip, rssi, tsf, drift
 *   wifi join <ssid> [pass]     save to NVS + connect now (no reboot)
 *   wifi ap [ssid] [pass]       switch to SoftAP (defaults if omitted)
 *   wifi clear                  forget saved credentials
 *   wifi scan                   list nearby APs
 *   tsf                         TSF value + drift snapshot
 *   sensors                     one-shot IMU / temp+RH / RTC
 *   sysinfo                     heap, uptime, reset reason, versions
 *   sd info|bench|ls            card status / throughput / root listing
 *   audio test                  tone burst + mic RMS (on demand)
 *   brightness <0-255>          live + persisted display brightness
 *   pattern <name>              hold a test pattern; 'cycle' resumes tour
 *   log <error|warn|info|debug> background log verbosity
 *   reboot
 */
#include "whpad.h"
#include "whssh.h"
#include "fire.h"            /* (0.76.0) the fire verb */
#include "console.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "esp_console.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "freertos/FreeRTOS.h"
#include "esp_attr.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_idf_version.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "sdkconfig.h"

#ifndef WHM_VERSION_STR
#define WHM_VERSION_STR "dev"
#endif

#include "wifi_tsf.h"
#include "nvs_flash.h"
#include "ota.h"
#include "sensors_test.h"
#include "storage_test.h"
#include "audio_test.h"
#include "display_hal.h"
#include "ui.h"
#include "mp3_player.h"
#include "whm_media.h"
#include "tz_table.h"
#include "sync.h"
#include "crypto_id.h"
#include "esp_app_desc.h"
#include "whlink.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "http_svc.h"
#include "wifi_tsf.h"
#include "nvs_flash.h"
#include "ota.h"

static void prompt_refresh(void);
#include <ctype.h>
#include "settings.h"
#include "timesync.h"

static const char *TAG = "whm_con";

/* ----------------------------------------------------------------- wifi */

static int cmd_wifi(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        whm_wifi_status_print();
        return 0;
    }
    if (strcmp(argv[1], "join") == 0) {
        if (argc < 3) {
            printf("usage: wifi join <ssid> [password]\n");
            return 1;
        }
        const char *pass = (argc >= 4) ? argv[3] : "";
        esp_err_t err = whm_wifi_join(argv[2], pass);
        printf(err == ESP_OK ? "joining \"%s\" (saved)\n" : "join failed: %s\n",
               err == ESP_OK ? argv[2] : esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "ap") == 0) {
        const char *ssid = (argc >= 3) ? argv[2] : NULL;
        const char *pass = (argc >= 4) ? argv[3] : NULL;
        esp_err_t err = whm_wifi_softap(ssid, pass);
        printf(err == ESP_OK ? "SoftAP up (saved)\n" : "ap failed: %s\n",
               err == ESP_OK ? "" : esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "clear") == 0) {
        whm_wifi_clear();
        printf("cleared; compile-time defaults apply on next boot\n");
        return 0;
    }
    if (strcmp(argv[1], "scan") == 0) {
        int n = whm_wifi_scan_print();
        if (n >= 0) printf("%d network(s)\n", n);
        return n >= 0 ? 0 : 1;
    }
    /* (0.76.0-rc11) the air: this panel's transmissions, its aggregation */
    if (strcmp(argv[1], "air") == 0) { whm_wifi_air_line(); return 0; }
    if (strcmp(argv[1], "ampdu") == 0) return whm_wifi_ampdu_cmd(argc, argv);
    if (strcmp(argv[1], "stats") == 0) { whm_wifi_driver_stats(); return 0; }
    if (strcmp(argv[1], "width") == 0) return whm_wifi_width_cmd(argc, argv);   /* (rc12) */
    printf("usage: wifi <status|join|ap|clear|scan|air|ampdu|stats|width>\n");
    return 1;
}

/* ------------------------------------------------------------------ tsf */

static int cmd_tsf(int argc, char **argv)
{
    (void)argc; (void)argv;
    int64_t tsf = whm_wifi_tsf_now();
    printf("tsf: %lld us (%s)\n", (long long)tsf,
           whm_wifi_is_sta() ? "STA - disciplined to AP beacons"
                             : "SoftAP - we are the beacon source");
    double ppm;
    if (whm_wifi_drift(&ppm)) {
        printf("drift vs local crystal: %+.1f ppm over last 2s window\n", ppm);
    } else {
        printf("drift: no estimate yet (need two samples with association)\n");
    }
    return 0;
}

/* -------------------------------------------------------------- sensors */

static int cmd_sensors(int argc, char **argv)
{
    (void)argc; (void)argv;
    float ax, ay, az, gx, gy, gz, t, rh;
    char ts[32];
    if (whm_sensors_read_imu(&ax, &ay, &az, &gx, &gy, &gz) == ESP_OK) {
        printf("imu:  accel[m/s2] %+.2f %+.2f %+.2f  gyro[rad/s] %+.3f %+.3f %+.3f\n",
               ax, ay, az, gx, gy, gz);
    } else {
        printf("imu:  unavailable\n");
    }
    if (whm_sensors_read_th(&t, &rh) == ESP_OK) {
        printf("env:  %.1f C  %.0f %%RH\n", t, rh);
    } else {
        printf("env:  unavailable\n");
    }
    if (whm_sensors_read_rtc(ts, sizeof(ts)) == ESP_OK) {
        printf("rtc:  %s\n", ts);
    } else {
        printf("rtc:  unavailable\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ ntp */

static int cmd_ntp(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        whm_timesync_status_print();
        return 0;
    }
    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
        bool on = argv[1][1] == 'n';
        esp_err_t err = whm_timesync_enable(on);
        if (err != ESP_OK) { printf("failed: %s\n", esp_err_to_name(err)); return 1; }
        printf("ntp %s (saved)%s\n", on ? "enabled" : "disabled",
               on ? " - syncs when the board is a station with an IP" : "");
        return 0;
    }
    if (strcmp(argv[1], "server") == 0) {
        if (argc < 3) { printf("usage: ntp server <host|clear>\n"); return 1; }
        const char *host = strcmp(argv[2], "clear") == 0 ? NULL : argv[2];
        esp_err_t err = whm_timesync_set_server(host);
        if (err != ESP_OK) { printf("failed: %s\n", esp_err_to_name(err)); return 1; }
        printf("ntp server: %s (saved)\n", host ? host : "pool.ntp.org (default)");
        return 0;
    }
    if (strcmp(argv[1], "interval") == 0) {
        if (argc < 3) { printf("usage: ntp interval <minutes 1-1440>\n"); return 1; }
        int m = atoi(argv[2]);
        esp_err_t err = whm_timesync_set_interval((uint16_t)m);
        if (err != ESP_OK) { printf("out of range (1-1440)\n"); return 1; }
        printf("ntp interval: %d min (saved)\n", m);
        return 0;
    }
    if (strcmp(argv[1], "sync") == 0) {
        esp_err_t err = whm_timesync_force();
        if (err == ESP_ERR_INVALID_STATE) { printf("ntp is disabled ('ntp on' first)\n"); return 1; }
        if (err == ESP_ERR_WIFI_NOT_CONNECT) { printf("no STA network - join one first ('wifi join ...')\n"); return 1; }
        printf("sync requested; watch for 'SNTP sync' in the log\n");
        return 0;
    }
    printf("usage: ntp [status|on|off|server <host|clear>|interval <min>|sync]\n");
    return 1;
}

static void tz_apply_echo(const char *label, const char *posix)
{
    esp_err_t err = label ? whm_timesync_set_tz_named(label, posix)
                          : whm_timesync_set_tz(posix);
    if (err == ESP_ERR_INVALID_ARG) {
        printf("not a usable POSIX TZ string: '%s'\n", posix);
        printf("try 'tz list', a city ('tz auckland'), a region "
               "('tz pacific'),\nor classic POSIX: tz PST8PDT,M3.2.0,M11.1.0\n");
        return;
    }
    if (err != ESP_OK) { printf("failed: %s\n", esp_err_to_name(err)); return; }
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    printf("tz applied: %s%s%s\n", label ? label : "",
           label ? " - " : "", whm_timesync_tz());
    if (lt.tm_year + 1900 >= 2025) {
        printf("local now:  %04d-%02d-%02d %02d:%02d:%02d (RTC updated)\n",
               lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
               lt.tm_hour, lt.tm_min, lt.tm_sec);
    } else {
        printf("(system time unknown - RTC left alone; sync or 'rtc set')\n");
    }
}

static bool ci_contains(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t k = 0;
        while (k < nl && p[k] &&
               tolower((unsigned char)p[k]) ==
                   tolower((unsigned char)needle[k])) {
            k++;
        }
        if (k == nl) return true;
    }
    return false;
}

static int cmd_tz(int argc, char **argv)
{
    if (argc < 2) {
        const char *lbl = whm_timesync_tz_label();
        if (lbl[0]) printf("tz: %s (%s)\n", lbl, whm_timesync_tz());
        else printf("tz: %s\n", whm_timesync_tz());
        printf("usage: tz <city|region>   e.g. tz pacific, tz auckland\n");
        printf("       tz list | tz clear | tz <POSIX string>\n");
        return 0;
    }
    if (strcmp(argv[1], "clear") == 0) {
        whm_timesync_set_tz(NULL);
        printf("tz cleared (UTC)\n");
        return 0;
    }
    if (strcmp(argv[1], "list") == 0) {
        for (int i = 0; i < k_tz_count; i++) {
            printf("  %-13s %-24s %s\n", k_tz_table[i].alias,
                   k_tz_table[i].place, k_tz_table[i].posix);
        }
        return 0;
    }
    /* exact alias */
    for (int i = 0; i < k_tz_count; i++) {
        if (strcasecmp(argv[1], k_tz_table[i].alias) == 0) {
            tz_apply_echo(k_tz_table[i].alias, k_tz_table[i].posix);
            return 0;
        }
    }
    /* substring over alias + place */
    int hits[8], nh = 0;
    for (int i = 0; i < k_tz_count && nh < 8; i++) {
        if (ci_contains(k_tz_table[i].alias, argv[1]) ||
            ci_contains(k_tz_table[i].place, argv[1])) {
            hits[nh++] = i;
        }
    }
    if (nh == 1) {
        tz_apply_echo(k_tz_table[hits[0]].alias, k_tz_table[hits[0]].posix);
        return 0;
    }
    if (nh > 1) {
        printf("ambiguous - did you mean:\n");
        for (int i = 0; i < nh; i++) {
            printf("  tz %-13s (%s)\n", k_tz_table[hits[i]].alias,
                   k_tz_table[hits[i]].place);
        }
        return 1;
    }
    /* no table match: treat as raw POSIX */
    tz_apply_echo(NULL, argv[1]);
    return 0;
}

/* ------------------------------------------------------------------ rtc */

static int cmd_rtc(int argc, char **argv)
{
    if (argc < 2) {
        char ts[32];
        if (whm_sensors_read_rtc(ts, sizeof(ts)) == ESP_OK) {
            printf("rtc: %s\n", ts);
        } else {
            printf("rtc: unavailable\n");
        }
        printf("set with: rtc set YYYY-MM-DD HH:MM:SS (local time; "
               "NTP overwrites on next sync when enabled)\n");
        return 0;
    }
    if (strcmp(argv[1], "set") == 0 && argc == 4) {
        unsigned y, mo, d, h, mi, s;
        if (sscanf(argv[2], "%u-%u-%u", &y, &mo, &d) == 3 &&
            sscanf(argv[3], "%u:%u:%u", &h, &mi, &s) == 3) {
            esp_err_t err = whm_sensors_set_rtc((uint16_t)y, (uint8_t)mo,
                                                (uint8_t)d, (uint8_t)h,
                                                (uint8_t)mi, (uint8_t)s);
            if (err == ESP_OK) {
                printf("rtc set to %04u-%02u-%02u %02u:%02u:%02u\n",
                       y, mo, d, h, mi, s);
                return 0;
            }
            printf("rtc set failed: %s\n", esp_err_to_name(err));
            return 1;
        }
    }
    printf("usage: rtc [set YYYY-MM-DD HH:MM:SS]\n");
    return 1;
}

/* -------------------------------------------------------------- sysinfo */

static int cmd_sysinfo(int argc, char **argv)
{
    (void)argc; (void)argv;
    int64_t up = esp_timer_get_time();
    printf("whm:      %s\n", WHM_VERSION_STR);
    printf("idf:      %s\n", esp_get_idf_version());
    printf("uptime:   %lld.%03llds\n", (long long)(up / 1000000),
           (long long)((up / 1000) % 1000));
    printf("reset:    %d\n", (int)esp_reset_reason());
    printf("heap:     internal %u KB free (largest %u KB, min-ever %u KB), "
           "psram %u KB free\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
                      / 1024),
           (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)
                      / 1024),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    printf("display:  %ux%u %s\n", whm_display_width(), whm_display_height(),
           whm_display_running() ? "running" : "stopped");
    return 0;
}

/* ------------------------------------------------------------------- sd */

static int cmd_sd(int argc, char **argv)
{
    const char *sub = argc >= 2 ? argv[1] : "info";
    if (strcmp(sub, "info") == 0) {
        if (!whm_storage_mounted()) whm_storage_mount();
        whm_storage_info();
        return 0;
    }
    if (strcmp(sub, "mount") == 0) {
        if (whm_storage_mounted()) {
            printf("already mounted\n");
            return 0;
        }
        return whm_storage_mount() == ESP_OK ? 0 : 1;
    }
    if (strcmp(sub, "unmount") == 0) {
        return whm_storage_unmount() == ESP_OK ? 0 : 1;
    }
    if (strcmp(sub, "format") == 0) {
        /* Fat-finger-proof, not adversary-proof, by design: a numeric code
         * you must read off this output. No expiry (walk away and come
         * back), but the code is BOUND TO THE CARD SERIAL captured at
         * challenge time - a swapped or remounted-different card cancels,
         * so a stale code can never format the wrong card. Cleared by use,
         * a wrong code, or reboot. */
        static char code[8] = "";
        static uint32_t code_serial = 0;

        if (argc >= 3) {
            if (!code[0]) {
                printf("no pending confirmation - run 'sd format' first\n");
                return 1;
            }
            uint32_t serial_now = 0;
            if (!whm_storage_mounted()) whm_storage_mount();
            if (whm_storage_card_serial(&serial_now) != ESP_OK ||
                serial_now != code_serial) {
                code[0] = '\0';
                printf("card changed or removed since the challenge - "
                       "cancelled; run 'sd format' again\n");
                return 1;
            }
            if (strcmp(argv[2], code) != 0) {
                code[0] = '\0';
                printf("code mismatch - cancelled; run 'sd format' to "
                       "start over\n");
                return 1;
            }
            int midx;
            if (whm_mp3_state(&midx) != WHM_MP3_STOPPED) {
                code[0] = '\0';
                printf("music is playing from this card - 'mp3 stop' "
                       "first\n");
                return 1;
            }
            code[0] = '\0';
            printf("formatting - this can take a minute or two on large or "
                   "slow cards...\n");
            int64_t t0 = esp_timer_get_time();
            esp_err_t err = whm_storage_format();
            if (err == ESP_OK) {
                printf("done in %llds\n",
                       (long long)((esp_timer_get_time() - t0) / 1000000));
                whm_mp3_invalidate();
                printf("(media library cleared - add files, then "
                       "'mp3 scan')\n");
                whm_storage_info();
                return 0;
            }
            printf("format failed: %s\n", esp_err_to_name(err));
            return 1;
        }

        if (!whm_storage_mounted() && whm_storage_mount() != ESP_OK) {
            printf("no card to format\n");
            return 1;
        }
        if (whm_storage_card_serial(&code_serial) != ESP_OK) {
            printf("cannot read card identity\n");
            return 1;
        }
        char desc[64];
        whm_storage_card_desc(desc, sizeof(desc));
        snprintf(code, sizeof(code), "%04lu",
                 (unsigned long)(esp_random() % 10000UL));
        printf("!!! DESTRUCTIVE: this ERASES EVERYTHING on the card and\n");
        printf("!!! reformats the ENTIRE card as FAT (all partitions gone).\n");
        printf("card: %s\n", desc);
        printf("to proceed, type exactly:  sd format %s\n", code);
        printf("(code valid until used, a wrong code, card change, or "
               "reboot)\n");
        return 0;
    }
    if (strcmp(sub, "bench") == 0) {
        if (!whm_storage_mounted() && whm_storage_mount() != ESP_OK) {
            printf("no card\n");
            return 1;
        }
        return whm_storage_benchmark() == ESP_OK ? 0 : 1;
    }
    if (strcmp(sub, "ls") == 0) {
        if (!whm_storage_mounted() && whm_storage_mount() != ESP_OK) {
            printf("no card\n");
            return 1;
        }
        char path[128];
        const char *arg = argc >= 3 ? argv[2] : "/sdcard";
        if (arg[0] == '/') strlcpy(path, arg, sizeof(path));
        else snprintf(path, sizeof(path), "/sdcard/%s", arg);
        return whm_storage_ls(path) == ESP_OK ? 0 : 1;
    }
    printf("usage: sd <info|mount|unmount|bench|ls [path]|format>\n");
    return 1;
}

/* ---------------------------------------------------------------- audio */

static int cmd_audio(int argc, char **argv)
{
    (void)argc; (void)argv;
    return whm_audio_test() == ESP_OK ? 0 : 1;
}

/* ----------------------------------------------------------- brightness */

static int cmd_brightness(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: brightness <0-255>\n");
        return 1;
    }
    int v = atoi(argv[1]);
    if (v < 0 || v > 255) {
        printf("out of range 0-255\n");
        return 1;
    }
    whm_display_set_brightness((uint8_t)v);
    whm_settings_set_u8("bright", (uint8_t)v);
    printf("brightness %d (saved)\n", v);
    if (v > 180) {
        printf("note: solid white near full brightness approaches ~4A on this panel\n");
    }
    return 0;
}

/* -------------------------------------------------------------- pattern */

static int cmd_pattern(int argc, char **argv)
{
    if (argc < 2) {
        const char *cur;
        if (whm_ui_pattern_active(&cur)) {
            printf("pattern: %s (running - 'pattern off' resumes screens)\n",
                   cur);
        } else {
            printf("pattern: off\n");
        }
        printf("usage: pattern <%s|off>\n", whm_ui_pattern_names());
        return 0;
    }
    if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "stop") == 0) {
        whm_ui_pattern_off();
        return 0;
    }
    if (!whm_ui_pattern_set(argv[1])) {
        printf("unknown pattern; one of: %s (or off)\n",
               whm_ui_pattern_names());
        return 1;
    }
    return 0;
}

static int cmd_screen(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: screen <%s>\n", whm_ui_screen_names());
        return 1;
    }
    if (strcmp(argv[1], "list") == 0) {
        printf("%s\n", whm_ui_screen_names());
        return 0;
    }
    if (strcmp(argv[1], "bootmode") == 0) {
        if (argc < 3 || (strcmp(argv[2], "home") && strcmp(argv[2], "auto"))) {
            printf("usage: screen bootmode <home|auto>\n");
            return 1;
        }
        whm_settings_set_u8("boot_auto", strcmp(argv[2], "auto") == 0 ? 1 : 0);
        printf("boot mode: %s (saved)\n", argv[2]);
        return 0;
    }
    if (!whm_ui_screen_set(argv[1])) {
        printf("unknown screen; one of: %s\n", whm_ui_screen_names());
        return 1;
    }
    return 0;
}

/* ----------------------------------------------------------------- name */

static int cmd_name(int argc, char **argv)
{
    char name[17] = "";
    if (argc < 2) {
        if (whm_settings_get_str("node", name, sizeof(name)) == ESP_OK && name[0]) {
            printf("node name: %s\n", name);
        } else {
            printf("node name: (unset, shows WHM)\n");
        }
        return 0;
    }
    if (strcmp(argv[1], "clear") == 0) {
        whm_settings_erase("node");
        printf("node name cleared\n");
        whm_ui_name_dirty();
        prompt_refresh();
        whm_sync_name_refresh();
        if (whm_wifi_ap_stations() >= 0) whm_wifi_softap(NULL, NULL);
        return 0;
    }
    size_t n = strlen(argv[1]);
    if (n < 1 || n > 16) {
        printf("1-16 chars\n");
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        char c = argv[1][i];
        if (!isalnum((unsigned char)c) && c != '-') {
            printf("letters, digits, hyphen only (this becomes the mDNS "
                   "hostname and SoftAP SSID)\n");
            return 1;
        }
    }
    whm_settings_set_str("node", argv[1]);
    printf("node name: %s (saved)\n", argv[1]);
    whm_ui_name_dirty();                    /* home screen, live */
    prompt_refresh();                       /* this console, next line */
    whm_sync_name_refresh();                /* mDNS hostname + instance */
    printf("  mdns: %s.local\n", argv[1]);
    if (whm_wifi_ap_stations() >= 0) {      /* SoftAP SSID IS the name */
        whm_wifi_softap(NULL, NULL);
        printf("  SoftAP restarted as '%s' - members must rejoin\n",
               argv[1]);
    }
    return 0;
}

/* ------------------------------------------------------------------ log */

static int cmd_log(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: log <error|warn|info|debug>\n");
        return 1;
    }
    esp_log_level_t lvl;
    if (strcmp(argv[1], "error") == 0) lvl = ESP_LOG_ERROR;
    else if (strcmp(argv[1], "warn") == 0) lvl = ESP_LOG_WARN;
    else if (strcmp(argv[1], "info") == 0) lvl = ESP_LOG_INFO;
    else if (strcmp(argv[1], "debug") == 0) lvl = ESP_LOG_DEBUG;
    else { printf("unknown level\n"); return 1; }
    esp_log_level_set("*", lvl);
    printf("log level: %s\n", argv[1]);
    return 0;
}

/* --------------------------------------------------------------- reboot */

static int cmd_reboot(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("rebooting...\n");
    fflush(stdout);
    whm_sync_fleet_result_now(0);   /* (rc6) the sender hears it first */
    vTaskDelay(pdMS_TO_TICKS(100)); /* ...on the air before the restart */
    esp_restart();
    return 0;   /* unreached */
}

/* ----------------------------------------------------------------- mp3 */

/* ------------------------------------------------------------------ mp3
 * ONE MODEL (0.73): solo verbs act on THIS unit; 'mp3 fleet ...' verbs
 * act on the whole fleet as one sample-synced show (Mode A), conducted
 * by whoever issued them. v3 had three grammars that disagreed - README
 * 'mp3 fleet play <n>', code 'mp3 fleet <n>' (so the README form parsed
 * 'play' as track 0, as did 'mp3 fleet next'), bench 'fleet play <n>' -
 * and 'fleet mp3 play 3' ran N solo plays that drifted apart. */
static void mp3_usage(void)
{
    printf(
"mp3 - music from /sdcard/media\n"
"  THIS UNIT (solo):\n"
"    mp3 [status]            now playing; show role and sync quality\n"
"    mp3 list | scan         numbered tracks (scan re-reads the card)\n"
"    mp3 play [n]            play track n (default: current, else first)\n"
"    mp3 next | prev | pause | stop\n"
"    mp3 vol <0-100>         volume (saved)\n"
"    mp3 spread [on|off]     the stereo across the panels (saved): on, this\n"
"                            unit plays its share of the two channels by\n"
"                            its place in the strip ('wander') - the left\n"
"                            end the left, the right end the right, the\n"
"                            middle both; off, both mixed, on every unit\n"
"  THE WHOLE FLEET (Mode A: sample-synced; this unit conducts):\n"
"    mp3 fleet play [n]      start track n on every unit together\n"
"    mp3 fleet next | prev   move every unit to the next/previous track\n"
"    mp3 fleet pause         pause every unit (the spot is remembered)\n"
"    mp3 fleet resume        resume every unit from that spot\n"
"    mp3 fleet stop          stop every unit (solo ones too)\n"
"    mp3 fleet vol <0-100>   set every unit's volume (each saves it)\n"
"    mp3 fleet spread on|off the stereo across the panels, on every unit\n"
"    mp3 fleet [status]      conductor, sync error, servo, beacons\n"
"  NOTES:\n"
"    'fleet mp3 play|next|prev' = 'mp3 fleet ...': the sender conducts.\n"
"    'fleet mp3 stop' stops every unit; 'fleet mp3 pause|resume' act on\n"
"    the show if one is playing, on each unit solo otherwise.\n"
"    A solo verb on a unit that is in a show takes that unit out of\n"
"    the show (until the conductor's next 'mp3 fleet' verb); on the\n"
"    conductor it ends the show for everyone.\n"
"    Followers that boot or join late hear the show (re-announced\n"
"    every 5 s) and catch up on their own.\n"
"  THE SCREEN (each unit's own, saved; 'fleet mp3 ...' sets every unit):\n"
"    mp3 layout full|art|info|wall   the music screen's layout; wall: in\n"
"                            a show, one screen across the strip - the\n"
"                            art on its first panel, the info across the\n"
"                            rest (solo: full)\n"
"    mp3 span on|off         in a show, the music text is one display\n"
"                            across the strip ('wander' sets it); solo,\n"
"                            each panel its own. Every panel of the strip\n"
"                            shows it on the music screen:\n"
"                            'fleet screen music'\n"
"    mp3 overlay on|off      the art layout's text strip\n"
"  ALSO: mp3 dj [n|stop] (Mode B stream; idle units tune in)\n"
"        mp3 diag on|off (1 Hz [A])\n");
}

/* (rc10) the music screen's look and whether this unit draws the strip's
   one display now - its own frame: the line's buffer stays off cmd_mp3's */
static __attribute__((noinline)) void mp3_look(void)
{
    char b[176];
    whm_ui_music_look(b, sizeof(b));
    printf("%s\n", b);
}

static bool mp3_track_arg(const char *s, int *out)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!s[0] || !end || *end || v < 0 || v > 9999) return false;
    *out = (int)v;
    return true;
}

static void mp3_status(void)
{
    const char *names[] = {"stopped", "playing", "paused"};
    int idx;
    whm_mp3_state_t st = whm_mp3_state(&idx);
    if (idx >= 0) {
        char t[48], a[48];
        whm_mp3_track_info(idx, t, sizeof(t), a, sizeof(a));
        uint32_t pos, dur;
        whm_mp3_progress(&pos, &dur);
        printf("mp3: %s [%d] %s - %s  %lu:%02lu/%lu:%02lu  vol %u\n",
               names[st], idx, t, a[0] ? a : "?",
               (unsigned long)(pos / 60), (unsigned long)(pos % 60),
               (unsigned long)(dur / 60), (unsigned long)(dur % 60),
               (unsigned)whm_mp3_vol());
    } else {
        printf("mp3: %s (%d track(s) indexed)\n", names[st],
               whm_mp3_count());
    }
    whm_mp3_show_t sh;
    whm_mp3_show(&sh);
    if (sh.active && sh.master) {
        printf("show: CONDUCTING '%s' - beaconing phase at 2 Hz\n", sh.track);
    } else if (sh.active && sh.awaiting) {
        printf("show: following %s - waiting for the next track\n",
               sh.conductor);
    } else if (sh.active && !sh.locked && sh.beacons) {
        printf("show: following %s '%s' - BEACON LOST %d ms ago, holding "
               "%+.0f ppm (not locked)\n", sh.conductor, sh.track,
               (int)sh.beacon_age_ms, (double)sh.ppm);
    } else if (sh.active && !sh.locked) {
        printf("show: following %s '%s' - waiting for its first beacon\n",
               sh.conductor, sh.track);
    } else if (sh.active) {
        printf("show: following %s | err %+.2f ms | servo %+.0f ppm | "
               "steps %u | beacon %d ms ago\n", sh.conductor,
               sh.err_us / 1000.0, (double)sh.ppm, (unsigned)sh.steps,
               (int)sh.beacon_age_ms);
    } else if (sh.paused) {
        printf("show: paused '%s' at %d:%02d - 'mp3 fleet resume'\n",
               sh.track, (int)(sh.paused_pos_us / 60000000LL),
               (int)(sh.paused_pos_us / 1000000LL % 60));
    } else {
        printf("show: none - 'mp3 fleet play [n]' starts one ('mp3 help')\n");
    }
    char dj[17];
    uint32_t dj_hz = 0;
    if (whm_mp3_dj_active()) {
        printf("dj: ON AIR - streaming on :7778\n");
    } else if (whm_mp3_b_listening(dj, sizeof(dj), &dj_hz)) {
        printf("dj: listening to %s at %lu Hz ('mp3 stop' leaves)\n", dj,
               (unsigned long)dj_hz);
    }
}

/* its own frame (0.73.3): the two 48 B title buffers used to sit in
   cmd_mp3's frame under every fleet verb - console stack budget */
static __attribute__((noinline)) void mp3_list(bool rescan)
{
    if (whm_mp3_count() == 0 || rescan) whm_mp3_scan();
    for (int i = 0; i < whm_mp3_count(); i++) {
        char t[48], a[48];
        whm_mp3_track_info(i, t, sizeof(t), a, sizeof(a));
        printf("  %2d: %s%s%s\n", i, t, a[0] ? " - " : "",
               a[0] ? a : "");
    }
    if (!whm_mp3_count()) printf("  (none - drop .mp3 into /sdcard/media)\n");
}

static int mp3_fleet_verb(const char *verb, int arg)
{
    if (whm_mp3_count() == 0) whm_mp3_scan();   /* HERE, not inside
                                                    whm_mp3_fleet: the scan
                                                    returns before that
                                                    frame is pushed (stack,
                                                    0.73.3) */
    char msg[128];                              /* longest message ~110 */
    esp_err_t e = whm_mp3_fleet(verb, arg, msg, sizeof(msg));
    if (msg[0]) printf("%s\n", msg);
    if (e == ESP_OK && strcmp(verb, "stop") && strcmp(verb, "pause"))
        whm_ui_screen_set("music");
    return e == ESP_OK ? 0 : 1;
}

/* the show's big struct lives and dies in THIS frame, before the guard
   calls into whm_mp3_fleet (0.73.3, console stack budget) */
static __attribute__((noinline)) bool mp3_show_role(bool *master, char *who,
                                                    size_t n)
{
    whm_mp3_show_t sh;
    whm_mp3_show(&sh);
    *master = sh.master;
    strlcpy(who, sh.conductor, n);
    return sh.active;
}

/* a solo verb on a unit in a show: say what happens before it does */
static void mp3_solo_guard(void)
{
    bool master;
    char who[17];
    if (!mp3_show_role(&master, who, sizeof(who))) return;
    if (master) {
        char m[112];
        if (whm_mp3_fleet("stop", -1, m, sizeof(m)) == ESP_OK) {
            printf("mp3: this unit was conducting - the show stops on every "
                   "unit; this one goes solo\n");
        } else {                          /* 0.73.3 (F18): say what DIDN'T
                                             happen */
            printf("mp3: this unit was conducting, but the STOP was not "
                   "sent (%s) - followers lose its beacon and stop at the "
                   "end of the track\n", m);
        }
    } else {
        printf("mp3: leaving %s's show - this unit goes solo "
               "('mp3 fleet ...' acts on the whole fleet)\n", who);
    }
}

static bool mp3_is_transport(const char *v)
{
    return !strcmp(v, "play") || !strcmp(v, "next") ||
           !strcmp(v, "prev") || !strcmp(v, "stop") ||
           !strcmp(v, "pause") || !strcmp(v, "resume") ||
           !strcmp(v, "toggle");
}

/* Which BROADCAST lines ('fleet mp3 ...') become the SHOW (0.73.3, F6 +
   F19). play/next/prev always do: the sender conducts. stop never needs
   to: every unit stops itself at the deadline, solo ones included (the
   conductor's own stop ends its show), exactly as before v4. pause /
   resume / toggle do only when it is a show that would pause or resume
   - a unit with no show in play acts solo, as before v4. 'fleet mp3
   fleet <x>' promotes its transport verbs only; status and help run on
   every unit. */
static bool mp3_bcast_is_show(int argc, char **argv)
{
    const char *v = argc >= 2 ? argv[1] : "status";
    if (!strcmp(v, "fleet")) {
        const char *fv = argc >= 3 ? argv[2] : "status";
        int n;
        return mp3_is_transport(fv) || mp3_track_arg(fv, &n);
    }
    if (!strcmp(v, "play") || !strcmp(v, "next") || !strcmp(v, "prev"))
        return true;
    if (!strcmp(v, "pause") || !strcmp(v, "resume") ||
        !strcmp(v, "toggle")) {
        whm_mp3_show_t sh;
        whm_mp3_show(&sh);
        return sh.active || sh.paused;
    }
    return false;                         /* stop, vol, list, ... */
}

/* 'mp3 fleet vol <n>' (0.74.0, the owner's ask): every unit's volume, at
   one deadline. Rides the signed fleet line as the solo verb - 'mp3 vol
   n' - so every firmware that knows 'mp3 vol' obeys it, the sender
   included (the send self-defers). Volume is per unit and not part of
   the show, so any unit may issue it, as any unit may conduct. A copy
   that arrived as a broadcast ('fleet mp3 fleet vol n') reaches every
   unit already: it sets this one only, never re-broadcasts (N x N). */
static int __attribute__((noinline)) mp3_fleet_vol(const char *arg,
                                                   bool bcast)
{
    int vv;
    if (!arg || !mp3_track_arg(arg, &vv) || vv > 100) {
        printf("mp3 fleet vol <0-100>  (this unit: %u)\n",
               (unsigned)whm_mp3_vol());
        return arg ? 1 : 0;
    }
    if (bcast) {
        whm_mp3_set_vol((uint8_t)vv);
        printf("mp3 vol: %d (saved)\n", vv);
        return 0;
    }
    char line[16] = "mp3 vol ";          /* digits by hand: no printf
                                            engine on this stack */
    char *p = line + 8;
    if (vv >= 100) *p++ = '1';
    if (vv >= 10) *p++ = (char)('0' + (vv / 10) % 10);
    *p++ = (char)('0' + vv % 10);
    *p = 0;
    if (whm_sync_fleet_send_to(NULL, line) != ESP_OK) {
        whm_mp3_set_vol((uint8_t)vv);
        printf("mp3 fleet vol: fleet send failed (sync off?) - set on this "
               "unit only: %d\n", vv);
        return 1;
    }
    printf("mp3 fleet vol: %d on every unit at one deadline (each saves "
           "it)\n", vv);
    return 0;
}

/* (0.76.0-rc15) 'mp3 spread': this unit's word on the music's two channels */
static void mp3_spread_say(void)
{
    int l, r;
    uint8_t i, n;
    whm_mp3_spread_share(&l, &r, &i, &n);
    if (!whm_mp3_spread())
        printf("mp3 spread: off - every unit plays both channels mixed\n");
    else if (n < 2)
        printf("mp3 spread: on - this unit is not in a strip ('wander <i> <n>'): "
               "it plays both channels mixed\n");
    else
        printf("mp3 spread: on - this unit, %u of %u in the strip, plays %d%% of "
               "the left and %d%% of the right\n", (unsigned)i + 1, (unsigned)n, l, r);
}

/* 'mp3 fleet spread on|off' (0.76.0-rc15): every unit's, as 'mp3 fleet vol'
   - the signed fleet line 'mp3 spread on|off', the sender included; a copy
   that arrived as a broadcast sets this unit only */
static int __attribute__((noinline)) mp3_fleet_spread(const char *arg,
                                                      bool bcast)
{
    int on = !arg ? -1 : strcmp(arg, "on") == 0 ? 1
           : strcmp(arg, "off") == 0 ? 0 : -1;
    if (on < 0) {
        printf("mp3 fleet spread <on|off>  (this unit: %s)\n",
               whm_mp3_spread() ? "on" : "off");
        return arg ? 1 : 0;
    }
    if (bcast) {
        whm_mp3_set_spread(on == 1);
        mp3_spread_say();
        return 0;
    }
    if (whm_sync_fleet_send_to(NULL, on ? "mp3 spread on"
                                        : "mp3 spread off") != ESP_OK) {
        whm_mp3_set_spread(on == 1);
        printf("mp3 fleet spread: fleet send failed (sync off?) - set on this "
               "unit only: %s\n", on ? "on" : "off");
        return 1;
    }
    printf("mp3 fleet spread: %s on every unit (each saves it)\n",
           on ? "on" : "off");
    return 0;
}

static int cmd_mp3(int argc, char **argv)
{
    const char *v = argc >= 2 ? argv[1] : "status";
    /* A BROADCAST fleet line ('fleet mp3 ...') runs on every unit at one
       deadline. Its transport verbs mean the SHOW: the sender conducts,
       everyone else follows the sender's beacon. Volume, layout, list
       etc. still run everywhere as typed. */
    char org[17] = "";
    bool bc = false;
    if (whm_sync_exec_ctx(org, sizeof(org), &bc) && bc &&
        mp3_bcast_is_show(argc, argv)) {
        if (strcasecmp(org, whm_sync_node_name()) != 0) {
            printf("mp3: %s conducts this one - following its show\n", org);
            return 0;
        }
        if (strcmp(v, "fleet") != 0) {
            int n = -1;
            if (!strcmp(v, "play") && argc >= 3 && !mp3_track_arg(argv[2], &n)) {
                printf("mp3: '%s' is not a track number ('mp3 list')\n",
                       argv[2]);
                return 1;
            }
            const char *fv = v;
            if (!strcmp(v, "toggle"))
                fv = whm_mp3_show_brief(NULL, NULL, NULL, NULL, NULL)
                         ? "pause" : "resume";
            return mp3_fleet_verb(fv, n);
        }
    }
    if (!strcmp(v, "status")) {
        mp3_status();
        mp3_look();                       /* after: one frame at a time */
        return 0;
    }
    if (!strcmp(v, "help") || !strcmp(v, "?")) { mp3_usage(); return 0; }
    if (!strcmp(v, "scan") || !strcmp(v, "list")) {
        mp3_list(!strcmp(v, "scan"));
        return 0;
    }
    if (!strcmp(v, "fleet")) {
        const char *fv = argc >= 3 ? argv[2] : "status";
        if (!strcmp(fv, "status")) { mp3_status(); return 0; }
        if (!strcmp(fv, "help")) { mp3_usage(); return 0; }
        int n = -1;
        if (mp3_track_arg(fv, &n)) {          /* pre-0.73 'mp3 fleet 3' */
            return mp3_fleet_verb("play", n);
        }
        if (!strcmp(fv, "play")) {
            if (argc >= 4 && !mp3_track_arg(argv[3], &n)) {
                printf("mp3 fleet play: '%s' is not a track number "
                       "('mp3 list')\n", argv[3]);
                return 1;
            }
            return mp3_fleet_verb("play", n);
        }
        if (!strcmp(fv, "next") || !strcmp(fv, "prev") ||
            !strcmp(fv, "pause") || !strcmp(fv, "resume") ||
            !strcmp(fv, "stop")) {
            return mp3_fleet_verb(fv, -1);
        }
        if (!strcmp(fv, "vol")) return mp3_fleet_vol(argc >= 4 ? argv[3]
                                                               : NULL, bc);
        if (!strcmp(fv, "spread"))        /* (rc15) */
            return mp3_fleet_spread(argc >= 4 ? argv[3] : NULL, bc);
        printf("mp3 fleet: unknown '%s'\n", fv);
        mp3_usage();
        return 1;
    }
    if (!strcmp(v, "layout") && argc < 3) { mp3_look(); return 0; }
    if (!strcmp(v, "layout")) {
        uint8_t lay = strcmp(argv[2], "full") == 0 ? 0
                    : strcmp(argv[2], "art") == 0 ? 1
                    : strcmp(argv[2], "info") == 0 ? 2
                    : strcmp(argv[2], "wall") == 0 ? 3 : 0xFF;
        if (lay == 0xFF) {
            printf("mp3 layout <full|art|info|wall>\n");
            return 1;
        }
        whm_ui_music_layout(lay, -1);
        printf("music layout: %s (saved)\n", argv[2]);
        mp3_look();
        return 0;
    }
    if (!strcmp(v, "spread")) {           /* (rc15) the music's two channels */
        int8_t on = argc < 3 ? -1
                  : strcmp(argv[2], "on") == 0 ? 1
                  : strcmp(argv[2], "off") == 0 ? 0 : -2;
        if (on == -2) { printf("mp3 spread <on|off>\n"); return 1; }
        if (on >= 0) whm_mp3_set_spread(on == 1);
        mp3_spread_say();
        return 0;
    }
    if (!strcmp(v, "span")) {             /* (rc10) */
        int8_t on = argc < 3 ? -1
                  : strcmp(argv[2], "on") == 0 ? 1
                  : strcmp(argv[2], "off") == 0 ? 0 : -2;
        if (on == -2) { printf("mp3 span <on|off>\n"); return 1; }
        if (on >= 0) {
            whm_ui_music_span(on == 1);
            printf("music span: %s (saved)\n", on ? "on" : "off");
        }
        mp3_look();
        return 0;
    }
    if (!strcmp(v, "overlay") && argc >= 3) {
        int8_t ov = strcmp(argv[2], "on") == 0 ? 1
                  : strcmp(argv[2], "off") == 0 ? 0 : -1;
        if (ov < 0) { printf("mp3 overlay <on|off>\n"); return 1; }
        whm_ui_music_layout(0xFF, ov);
        printf("art overlay: %s (saved)\n", argv[2]);
        return 0;
    }
    if (!strcmp(v, "dj")) {
        if (argc >= 3 && strcmp(argv[2], "stop") == 0) {
            whm_mp3_dj_stop();
            whm_sync_djb_send(false, 48000, 2, "");
            printf("dj: stopped (followers released)\n");
            return 0;
        }
        int n = 0;
        if (argc >= 3 && !mp3_track_arg(argv[2], &n)) {
            printf("mp3: '%s' is not a track number ('mp3 list')\n",
                   argv[2]);
            return 1;
        }
        mp3_solo_guard();                 /* 0.73.3 (F18): a conductor that
                                             starts a DJ set ends its show
                                             for everyone, like any solo
                                             verb */
        if (whm_mp3_dj_start(n) != ESP_OK) {
            printf("dj: start failed\n");
            return 1;
        }
        /* no announce from here (0.73.3): the track has not opened yet,
           so s_hz and the title would be the PREVIOUS track's - and a
           follower tunes on the first announce it hears. The DJ server
           announces as soon as the tee is live, then every 2 s. */
        printf("dj: serving track %d on :7778 - followers tune in when the "
               "first announce goes out\n", n);
        return 0;
    }
    if (!strcmp(v, "diag")) {
        bool on = !(argc >= 3 && strcmp(argv[2], "off") == 0);
        whm_mp3_diag(on);
        printf("mode A diag: %s (1 Hz [A] line while in a show)\n",
               on ? "on" : "off");
        return 0;
    }
    if (!strcmp(v, "vol") && argc >= 3) {
        int vv;
        if (!mp3_track_arg(argv[2], &vv) || vv > 100) {
            printf("mp3 vol <0-100>\n");
            return 1;
        }
        whm_mp3_set_vol((uint8_t)vv);
        printf("mp3 vol: %d (saved)\n", vv);
        return 0;
    }
    if (!strcmp(v, "play")) {
        int n = -1;
        if (argc >= 3 && !mp3_track_arg(argv[2], &n)) {
            printf("mp3 play: '%s' is not a track number ('mp3 list')\n",
                   argv[2]);
            return 1;
        }
        if (whm_mp3_count() == 0) whm_mp3_scan();
        if (whm_mp3_count() == 0) { printf("no tracks\n"); return 1; }
        if (n >= whm_mp3_count()) {
            printf("mp3 play: no track %d (0-%d; 'mp3 list')\n", n,
                   whm_mp3_count() - 1);
            return 1;
        }
        mp3_solo_guard();
        whm_mp3_play(n);
        whm_ui_screen_set("music");
        return 0;
    }
    if (!strcmp(v, "stop")) { mp3_solo_guard(); whm_mp3_stop(); return 0; }
    if (!strcmp(v, "pause") || !strcmp(v, "resume") ||
        !strcmp(v, "toggle")) {
        mp3_solo_guard();
        whm_mp3_toggle();
        return 0;
    }
    if (!strcmp(v, "next")) { mp3_solo_guard(); whm_mp3_next(); return 0; }
    if (!strcmp(v, "prev")) { mp3_solo_guard(); whm_mp3_prev(); return 0; }
    printf("mp3: unknown '%s'\n", v);
    mp3_usage();
    return 1;
}

/* ------------------------------------------------------------------ ota */

static int cmd_ota(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        whm_ota_status_print();
        return 0;
    }
    /* '@' TOLERANCE (bench: 'fleet ota @One.local' leaked the
       fleet-addressing sugar into every node's argv - the guard
       compared "@One" vs "One" and MISSED, then HTTP got a
       garbage hostname. Normalize once, for guard AND url. */
    const char *host = (argv[1][0] == '@') ? argv[1] + 1 : argv[1];
    bool force = (argc >= 3 && strcmp(argv[2], "force") == 0);
    char hn[32];
    strlcpy(hn, host, sizeof(hn));
    char *dot = strstr(hn, ".local");
    if (dot) *dot = 0;
    const char *me = whm_sync_node_name();
    if (me && strcasecmp(hn, me) == 0) {
        printf("ota: I am the source - skipping (the source "
               "never re-flashes from itself)\n");
        return 0;
    }
    /* VERSION-AWARE SKIP (owner design): the announce gossip
       already carries every peer's fw - if the SOURCE runs what
       I run, there is nothing to pull. 'force' bypasses this
       check only; the source-guard above is absolute. Unknown
       peer or raw-IP source: cannot verify, proceed. */
    if (!force) {
        /* THE WHOLE VERSION (rc6): this compared 8 characters - every
           0.74.2 release candidate was "0.74.2-r", so a panel on rc3 took
           an rc5 source for its own version and skipped. The announce
           carries 11 (fw[12]): compare mine cut the same way */
        const char *pf = whm_sync_peer_fw(hn);
        const esp_app_desc_t *ad = esp_app_get_description();
        char mine[12];
        if (ad) strlcpy(mine, ad->version, sizeof(mine));
        if (pf && ad && strcmp(pf, mine) == 0) {
            printf("ota: already at %s (source %s runs the same) "
                   "- skipping; 'ota %s force' re-pulls\n",
                   ad->version, hn, host);
            return 0;
        }
    }
    return whm_ota_from_url(host) == ESP_OK ? 0 : 1;
}

/* -------------------------------------------------------------- factory */

static int cmd_factory(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "confirm") == 0) {
        printf("erasing ALL settings (NVS) and rebooting...\n");
        vTaskDelay(pdMS_TO_TICKS(200));
        nvs_flash_erase();
        esp_restart();
    }
    printf("factory confirm   - erase every saved setting (name, wifi,\n");
    printf("                    sync mode/prio, volume, layouts, all of\n");
    printf("                    it) and reboot fresh. No undo.\n");
    return 0;
}

/* --------------------------------------------------------------- oracle */

static int cmd_oracle(int argc, char **argv)
{
    (void)argc; (void)argv;
    whm_ui_screen_set("oracle");
    whm_ui_oracle_ask();
    printf("consulting the oracle...\n");
    return 0;
}

/* ---------------------------------------------------------------- fleet */

/* one argument back onto a console line, quoted so that every unit splits
   it exactly as this one did (0.74.2): 'fleet media play "My Clip.whm"'
   lost its quotes in the join and ran 'media play My Clip.whm' (two
   arguments) everywhere. esp_console_split_argv opens a quote only at the
   start of an argument and inside one honours \" and \\ - so an argument
   with a space, a quote or a backslash, or an empty one, travels as
   "..." with those two escaped. False if it does not fit. */
static bool line_add_arg(char *line, size_t n, const char *a)
{
    size_t o0 = strlen(line), o = o0;
    bool q = !a[0] || strpbrk(a, " \"\\") != NULL;
    size_t need = (o ? 1 : 0) + (q ? 2 : 0) + strlen(a);
    for (const char *p = a; q && *p; p++) need += *p == '"' || *p == '\\';
    if (o0 + need + 1 > n) return false;        /* line untouched */
    if (o) line[o++] = ' ';
    if (q) line[o++] = '"';
    for (; *a; a++) {
        if (q && (*a == '"' || *a == '\\')) line[o++] = '\\';
        line[o++] = *a;
    }
    if (q) line[o++] = '"';
    line[o] = 0;
    return true;
}

static int cmd_fleet(int argc, char **argv)
{
    if (whm_sync_role() != WHM_SYNC_CONDUCTOR) {
        printf("fleet: this node is a follower - only the anchor/"
               "conductor commands the fleet\n");
        printf("       ('sync anchor' to claim, or run this from the "
               "anchor's console)\n");
        return 1;
    }
    if (argc < 2) {
        printf("usage: fleet <console line>  (runs on every node, "
               "including this one)\n");
        return 1;
    }
    const char *target = NULL;
    int first = 1;
    if (argv[1][0] == '@' && argv[1][1]) {
        target = argv[1] + 1;
        first = 2;
        if (argc < 3) {
            printf("usage: fleet @<node> <console line>\n");
            return 1;
        }
    }
    if (strcmp(argv[first], "fleet") == 0) {
        printf("no recursive fleet\n");
        return 1;
    }
    char line[160] = "";
    for (int i = first; i < argc; i++) {
        if (!line_add_arg(line, sizeof(line), argv[i])) {
            printf("fleet: the line is too long (%u bytes max)\n",
                   (unsigned)sizeof(line) - 1);
            return 1;
        }
    }
    esp_err_t err = whm_sync_fleet_send_to(target, line);
    if (err != ESP_OK) printf("fleet send failed (sync off?)\n");
    /* self-defer now happens inside send with the packet's own
       exec_at - one timestamp, two consumers, zero divergence */
    if (!target) {
        return err == ESP_OK ? 0 : 1;
    }
    printf("sent to %s\n", target);
    return err == ESP_OK ? 0 : 1;
}

/* ---------------------------------------------------------------- clock */


/* the verb lives with the player (whm_media.c, 0.74.1): play/stop/live
   only post to the UI task, 'fleet media play' starts from the line's
   shared deadline (uploads take the write token - 'http token')  */
static int cmd_media(int argc, char **argv)
{
    return whm_media_cmd(argc, argv);
}

/* (rc9) strict is auto unless set: sealed state only, once this panel has
   the fleet key (sync.c, sec_strict_now); 'secure rekey' mints a new key
   on the anchor and wraps it to the approved panels at once */
static int cmd_secure(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "strict") == 0) {
        int m = !strcmp(argv[2], "on") ? 1 : !strcmp(argv[2], "off") ? 2
              : !strcmp(argv[2], "auto") ? 0 : -1;
        if (m < 0) {
            printf("usage: secure strict on|off|auto\n");
            return 1;
        }
        whm_sync_secure_set_mode(m);
        printf("secure: strict %s (saved)\n",
               m == 1 ? "ON - unsealed state packets dropped, key or not"
               : m == 2 ? "OFF - unsealed state packets taken, even with the "
                          "fleet key ('secure strict auto' to undo)"
                        : "auto - unsealed state packets dropped once this "
                          "panel has the fleet key (the default)");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "rekey") == 0) {
        if (whm_sync_rekey("secure rekey") != ESP_OK) {
            printf("secure rekey: only the anchor mints the fleet key - run "
                   "it there\n");
            return 1;
        }
        return 0;
    }
    if (argc >= 2) {
        printf("usage: secure [strict on|off|auto] [rekey]\n");
        return 1;
    }
    bool st; bool kf = whm_sync_secure_status(&st);
    int m = whm_sync_secure_mode();
    printf("secure: fleet key %s | strict %s%s\n",
           kf ? "PRESENT" : "absent (the anchor mints; keywraps go to the "
                            "panels it approved)",
           m == 1 ? "ON" : m == 2 ? "OFF (grace, by 'secure strict off')"
                    : "auto", m == 0 ? (st ? " - on (keyed)"
                                           : " - off until the key comes") : "");
    printf("        fleet lines: signed by an approved panel, or refused "
           "('keys')\n");
    return 0;
}

/* THE WRITE TOKEN (0.74.2): POST /stream/frame and PUT /media/<f> need it.
   'http token' prints it alone on one line, so a script can take it:
   TOKEN=$(ssh one.local http token). Never over the fleet link: a fleet
   line's output stays on each panel, and a line from the link must not
   replace anyone's token. */
static int cmd_http(int argc, char **argv)
{
    if (whm_sync_exec_ctx(NULL, 0, NULL)) {
        printf("http: not over the fleet link - run it at the panel "
               "(USB, or: ssh <panel> http token)\n");
        return 1;
    }
    bool tok = argc >= 2 && strcmp(argv[1], "token") == 0;
    if (argc >= 2 && !tok) {
        printf("usage: http [token [new]]\n");
        return 1;
    }
    if (tok && argc >= 3) {
        if (strcmp(argv[2], "new") != 0) {
            printf("usage: http token [new]\n");
            return 1;
        }
        if (!whm_sync_http_token_new()) {
            bool st9;
            if (whm_sync_secure_status(&st9))
                printf("http token: this panel uses the fleet's token (from "
                       "the fleet key) - it changes only with the key\n");
            else
                printf("http token: could not store a new token (NVS)\n");
            return 1;
        }
    }
    char t[25];
    if (!whm_sync_http_token(t, sizeof(t))) {
        printf("http token: unavailable (NVS)\n");
        return 1;
    }
    if (tok) {
        printf("%s\n", t);
        return 0;
    }
    bool st;
    bool kf = whm_sync_secure_status(&st);
    printf("http: port 80 - GET / /manifest /media/<f> /live /walk /fw\n"
           "  writes need the token: POST /stream/frame, PUT /media/<f>,\n"
           "  and (rc7) the walker's GET /walk/<verb>\n"
           "  (header 'Authorization: Bearer <token>', or ?t=<token>)\n"
           "token: %s\n"
           "  'http token' prints it; 'http token new' replaces a panel's "
           "own\n",
           kf ? "the fleet's (from the fleet key - every member takes it)"
              : "this panel's own (no fleet key yet)");
    return 0;
}

/* THE APPROVED PINS (0.74.2-rc9; crypto_id.c). 'keys' lists this panel's
   identity, the pins it approved and the identities it heard but does not
   trust. Approving, at a console - USB, SSH, or the paired watch's
   CONSOLE - trusts a name's key on this panel; on the anchor it also tells
   the fleet, as signed lines every member runs only from its own anchor
   (the owner: "for now anchor only"), and hands the newly approved panel
   the rest of the list. Forgetting an approved pin on the anchor tells the
   fleet too, and mints a new fleet key that only the panels still approved
   receive (a name only pending never had the key: no new one). A new
   panel approves its anchor itself, first: until then it trusts no one's
   lines or keywraps. */
static void keys_own_name(char *me, size_t n)
{
    me[0] = 0;
    whm_settings_get_str("node", me, n);
    if (!me[0]) strlcpy(me, "whm", n);
}
/* the anchor passes a change on (sync.c, whm_sync_keys_tell: the signed
   lines go out from a task of their own) */
static void keys_tell(int verb, const char *name, const uint8_t *pk,
                      const char *to)
{
    if (whm_sync_keys_tell(verb, name, pk, to) != ESP_OK)
        printf("keys: could not tell the fleet (no memory, or sync off) - "
               "'keys push' to try again\n");
}
static int cmd_keys(int argc, char **argv)
{
    if (!whm_id_ready()) {
        printf("keys: the identity is not loaded yet (booting)\n");
        return 1;
    }
    char me[17];
    keys_own_name(me, sizeof(me));
    char org[17] = "";
    bool fleet = whm_sync_exec_ctx(org, sizeof(org), NULL);
    bool change = argc >= 3 && (!strcmp(argv[1], "approve") ||
                                !strcmp(argv[1], "forget"));
    if (fleet && (change || (argc >= 2 && !strcmp(argv[1], "push")))) {
        /* over the fleet: only from this panel's anchor (and push not) */
        if (!change || !whm_sync_exec_from_anchor()) {
            printf("keys: refused - over the fleet a '%s' runs only from "
                   "this panel's anchor (%s sent it; the anchor is %s)\n",
                   argv[1], org, whm_sync_anchor_name());
            return 1;
        }
    }
    bool anchor = !fleet && whm_sync_role() == WHM_SYNC_CONDUCTOR;
    if (change && !strcmp(argv[1], "approve")) {
        const char *nm = argv[2], *key = argc >= 4 ? argv[3] : NULL;
        if (!strcasecmp(nm, me)) {
            printf("keys: %s is this panel (nothing to approve)\n", nm);
            return 0;
        }
        uint8_t pk[32];
        int r = whm_pin_approve(nm, key, fleet, pk,
                                fleet ? " - by the anchor" : "");
        if (r < 0) return 1;
        if (anchor && r == 0) {           /* the fleet, then the newcomer */
            printf("keys: telling the fleet, and handing %s this panel's list "
                   "(signed lines; a member takes them from its anchor - %s "
                   "takes them once it has approved this panel: 'keys approve "
                   "%s <fp>' there, then 'keys push @%s' here)\n", nm, nm, me,
                   nm);
            keys_tell(1, nm, pk, NULL);
        }
        return 0;
    }
    if (change && !strcmp(argv[1], "forget")) {
        const char *nm = argv[2];
        if (fleet && !strcasecmp(nm, org)) {
            printf("keys: refused - the anchor cannot make this panel forget "
                   "the anchor itself over the fleet ('keys forget %s' here, "
                   "at a console)\n", nm);
            return 1;
        }
        /* (rc9) a name only heard - pending, never approved here - was
           never given the fleet key: dropping it mints no new one (a new
           key changes the fleet's HTTP token too) */
        int was = whm_pin_forget(nm);
        const char *by = fleet ? " - by the anchor" : "";
        if (was == WHM_FORGOT_NONE)
            printf("keys: no pin or pending identity named %s\n", nm);
        else if (was == WHM_FORGOT_PENDING)
            printf("keys: %s dropped from pending%s - heard, never approved "
                   "here, so it never had the fleet key: no new key (it "
                   "comes back while it keeps announcing)\n", nm, by);
        else
            printf("keys: %s forgotten%s\n", nm, by);
        if (anchor && was == WHM_FORGOT_APPROVED && strcasecmp(nm, me)) {
            printf("keys: a new fleet key for the panels still approved, and "
                   "telling the fleet\n");
            whm_sync_rekey("keys forget");        /* first: the key goes */
            keys_tell(2, nm, NULL, NULL);
        }
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "push")) {
        if (!anchor) {
            printf("keys push: only the anchor hands out its list - run it "
                   "there\n");
            return 1;
        }
        const char *to = argc >= 3 ? argv[2] : NULL;
        if (to && to[0] == '@') to++;
        keys_tell(3, NULL, NULL, to && to[0] ? to : NULL);
        return 0;
    }
    if (argc >= 2) {
        printf("usage: keys [approve <name> [fp|key]] [forget <name>] "
               "[push [@name]]\n");
        return 1;
    }
    char fp[17], hx[65];
    whm_id_fp(whm_id_pk(), fp);
    whm_id_hex(whm_id_pk(), hx);
    printf("me: %s fp %s\npk: %s\n", me, fp, hx);
    printf("approved (%d of %d) - their signed lines run here; keywraps go "
           "to and come from them:\n", whm_pin_count(), WHM_PIN_MAX);
    whm_pin_info_t pi;
    for (int i = 0; whm_pin_at(i, &pi); i++) {
        whm_id_fp(pi.pk, fp);
        printf("  %-15s fp %s  exchange key: %s\n", pi.name, fp,
               !pi.x ? "none yet (its next signed IDENT brings it)"
               : pi.xs ? "signed" : "stored (rc8; its signed IDENT "
                                    "confirms it)");
    }
    printf("pending (%d) - heard, NOT trusted; compare each fp with 'keys' "
           "on that panel itself:\n", whm_pend_count());
    int64_t now = esp_timer_get_time();
    whm_pend_info_t pe;
    for (int i = 0; whm_pend_at(i, &pe); i++) {
        whm_id_fp(pe.pk, fp);
        printf("  %-15s fp %s  heard %lux, last %lds ago, %s\n"
               "      keys approve %s %s\n", pe.name, fp,
               (unsigned long)pe.heard,
               (long)((now - pe.last_us) / 1000000),
               pe.xst == WHM_XS_SIGNED ? "signed"
               : pe.xst == WHM_XS_DISPUTED
                   ? "unsigned, exchange keys DISAGREE"
                   : "unsigned (rc8)", pe.name, fp);
    }
    return 0;
}

/* (rc9) ONE LINE, FOR THE BENCH. A fleet line's answer is the last line
   the panel printed (sync.c, THE RESULT LINE: 159 characters at most), so
   'fleet status brief' brings back, from every panel: its version, uptime
   in seconds, why it last started (upper case: a crash or a power fault),
   its role and whom it follows, the fleet key and strict mode, its pins
   (approved/pending), its internal heap now and at worst (KB), the
   timeline, the link, and what it shows - key=value, the most needed
   first, so a long anchor name cuts the end, not the version */
static const char *rst_word(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:    return "power";
    case ESP_RST_EXT:        return "pin";
    case ESP_RST_SW:         return "sw";
    case ESP_RST_PANIC:      return "PANIC";
    case ESP_RST_INT_WDT:    return "INT-WDT";
    case ESP_RST_TASK_WDT:   return "TASK-WDT";
    case ESP_RST_WDT:        return "WDT";
    case ESP_RST_DEEPSLEEP:  return "sleep";
    case ESP_RST_BROWNOUT:   return "BROWNOUT";
    case ESP_RST_SDIO:       return "sdio";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "EFUSE";
    case ESP_RST_PWR_GLITCH: return "GLITCH";
    case ESP_RST_CPU_LOCKUP: return "LOCKUP";
    default:                 return "unknown";
    }
}
static int __attribute__((noinline)) status_brief(void)
{
    char mo[16], ro[16], an[16], sh[24];
    uint8_t pr;
    bool st;
    whm_sync_status_brief(mo, ro, &pr, an);
    bool kf = whm_sync_secure_status(&st);
    whm_ui_showing(sh, sizeof(sh));
    printf("brief: fw=%.16s up=%lld rst=%s role=%s anchor=%s key=%d "
           "strict=%d pins=%d/%d heap=%u/%u tsf=%d rssi=%d show=%s\n",
           esp_app_get_description()->version,
           (long long)(esp_timer_get_time() / 1000000),
           rst_word(esp_reset_reason()), ro, an, kf ? 1 : 0, st ? 1 : 0,
           whm_pin_count(), whm_pend_count(),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)
                      / 1024),
           whm_wifi_tsf_now() > 0 ? 1 : 0, whm_wifi_rssi(), sh);
    return 0;
}

static int cmd_status(int argc, char **argv)
{
    /* any other word prints the whole status, as before rc9 */
    if (argc >= 2 && strcmp(argv[1], "brief") == 0) return status_brief();
    const esp_app_desc_t *ad = esp_app_get_description();
    int64_t up = esp_timer_get_time() / 1000000;
    printf("status: %s | fw %s | up %lldh%02lldm\n",
           whm_sync_node_name(), ad->version,
           (long long)(up / 3600), (long long)((up / 60) % 60));
    char mo[16], ro[16], an[16];
    uint8_t pr;
    whm_sync_status_brief(mo, ro, &pr, an);
    printf("sync:   mode %s | role %s | prio %u | anchor %s\n",
           mo, ro, pr, an);
    /* fleet fw breakdown from announce gossip - (rc7) the whole version
       the announce carries, 11 characters, compared with mine cut the same
       way: at 8, every 0.74.2 rc read "0.74.2-" and "(!=me)" */
    char fws[4][12]; int cnt[4] = {0}, nfw = 0, npeer = 0;
    char pn[16], pf[12]; uint32_t age; uint8_t prole;
    char mine[12];
    strlcpy(mine, ad->version, sizeof(mine));
    for (int i = 0; whm_sync_peer_iter(i, pn, pf, &age, &prole);
         i++) {
        npeer++;
        int f = -1;
        for (int k = 0; k < nfw; k++)
            if (strcmp(fws[k], pf) == 0) f = k;
        if (f < 0 && nfw < 4) { strlcpy(fws[nfw], pf, sizeof(fws[0]));
                                f = nfw++; }
        if (f >= 0) cnt[f]++;
    }
    printf("fleet:  %d peer%s heard", npeer, npeer == 1 ? "" : "s");
    for (int k = 0; k < nfw; k++)
        printf(" | %s x%d%s", fws[k], cnt[k],
               strcmp(fws[k], mine) ? " (!=me)" : "");
    printf("\n");
    for (int i = 0; whm_sync_peer_iter(i, pn, pf, &age, &prole);
         i++)
        printf("  peer: %-12s fw %-11s %-9s %lus ago\n", pn, pf,
               (prole & 0x80) ? "anchor" :
               (prole & 0x7F) == 1 ? "leader" :
               (prole & 0x7F) == 2 ? "member" : "off",
               (unsigned long)(age / 1000));
    uint32_t wst; int wown; float wc, wx;
    whm_ui_walk_status(&wst, &wown, &wc, &wx);
    printf("walker: step %lu | %s | cam %.2f | x %.2f\n",
           (unsigned long)wst, wown ? "OWNER" : "viewer",
           (double)wc, (double)wx);
    char wl[96];
    whm_whlink_status_line(wl, sizeof(wl));
    printf("whlink: %s\n", wl);
    {
        char fp2[17]; whm_id_fp(whm_id_pk(), fp2);
        bool st9; bool kf9 = whm_sync_secure_status(&st9);
        printf("ident:  fp %s | pins %d approved, %d pending | seal %s%s\n",
               fp2, whm_pin_count(), whm_pend_count(),
               kf9 ? "keyed" : "unkeyed", st9 ? " STRICT" : "");
    }
    {
        char nowp[64];
        whm_mp3_now_title(nowp, sizeof(nowp));
        whm_mp3_show_t sh;
        whm_mp3_show(&sh);
        if (!sh.active) {
            printf("audio:  %s | %s\n", nowp,
                   whm_mp3_state(NULL) == WHM_MP3_PLAYING ? "solo" : "idle");
        } else if (sh.master) {
            printf("audio:  %s | CONDUCTING the fleet show\n", nowp);
        } else if (!sh.locked || sh.awaiting) {
            printf("audio:  %s | following %s | %s\n", nowp, sh.conductor,
                   sh.awaiting ? "awaiting next track"
                               : "awaiting first beacon");
        } else {
            printf("audio:  %s | following %s | err %+.2f ms | servo "
                   "%+.0f ppm | steps %u\n", nowp, sh.conductor,
                   sh.err_us / 1000.0, (double)sh.ppm, (unsigned)sh.steps);
        }
    }
    multi_heap_info_t ii;
    heap_caps_get_info(&ii, MALLOC_CAP_INTERNAL);
    printf("mem:    int %uK free (min %uK, largest %uK)\n",
           (unsigned)(ii.total_free_bytes / 1024),
           (unsigned)(ii.minimum_free_bytes / 1024),
           (unsigned)(ii.largest_free_block / 1024));
    char ip[20] = "-";
    whm_wifi_ip_str(ip, sizeof(ip));
    printf("net:    %s | rssi %d | tsf %s\n", ip,
           whm_wifi_rssi(),
           whm_wifi_tsf_now() > 0 ? "locked" : "-");
    return 0;
}

static int cmd_clock(int argc, char **argv)
{
    if (argc >= 2 && (strcmp(argv[1], "12") == 0 ||
                      strcmp(argv[1], "24") == 0)) {
        uint8_t v24 = (argv[1][0] == '2') ? 1 : 0;
        whm_settings_set_u8("clk24", v24);
        printf("clock: %u-hour display (saved)\n", v24 ? 24 : 12);
        return 0;
    }
    if (argc < 2) {
        uint8_t v24 = 1;
        whm_settings_get_u8("clk24", &v24);
        printf("clock: %u-hour display ('clock 12|24' to set)\n",
               v24 ? 24 : 12);
    }
    if (argc >= 3 && strcmp(argv[1], "label") == 0) {
        if (strcmp(argv[2], "off") == 0) {
            whm_settings_set_str("clk_lbl", "-");
            printf("clock label: off\n");
        } else if (strcmp(argv[2], "tz") == 0) {
            whm_settings_erase("clk_lbl");
            printf("clock label: timezone name\n");
        } else {
            char lbl[16] = "";
            for (int i = 2; i < argc && strlen(lbl) < 12; i++) {
                if (lbl[0]) strlcat(lbl, " ", sizeof(lbl));
                strlcat(lbl, argv[i], sizeof(lbl));
            }
            whm_settings_set_str("clk_lbl", lbl);
            printf("clock label: \"%s\"\n", lbl);
        }
        return 0;
    }
    char lbl[16] = "";
    whm_settings_get_str("clk_lbl", lbl, sizeof(lbl));
    printf("clock label: %s\n",
           lbl[0] == '-' ? "off" : lbl[0] ? lbl : "(timezone name)");
    printf("usage: clock label <text> | clock label tz | clock label off\n");
    printf("world-clock recipe: tz tokyo + clock label tz, per unit\n");
    return 0;
}

/* ------------------------------------------------------------------ vol */

static int cmd_hud(int argc, char **argv)
{
    bool on = !(argc >= 2 && strcmp(argv[1], "off") == 0);
    whm_ui_hud(on);
    whm_settings_set_u8("hud", on ? 1 : 0);
    printf("hud: %s (strip-identity corner tags; persisted)\n",
           on ? "on" : "off");
    return 0;
}

static int cmd_walk(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "diag") == 0) {
        bool on = argc < 3 || strcmp(argv[2], "on") == 0;
        if (argc > 3 || (argc == 3 && !on && strcmp(argv[2], "off") != 0)) {
            printf("usage: walk diag [on|off]\n");
            return 1;
        }
        whm_ui_walk_diag(on);
        printf("walker diag: %s (the 1 Hz [W] and [P] lines while the "
               "walker runs; saved)\n", on ? "on" : "off");
        return 0;
    }
    if (argc >= 2) {
        uint8_t act = 255;
        if (!strcmp(argv[1], "lat")) {
            uint16_t med, p95, mx; uint8_t n2;
            whm_sync_lat_stats(&med, &p95, &mx, &n2);
            printf("walk lat: n=%u median=%ums p95=%ums max=%ums "
                   "(input sent here -> applied here; law: <=33ms "
                   "median, one frame)\n", n2, med, p95, mx);
            whm_sync_owd_stats(&med, &p95, &mx, &n2);
            printf("net:      n=%u median=%u.%ums p95=%u.%ums max=%u.%ums "
                   "(one-way, fleet lines + keyframes heard here, on the "
                   "shared TSF)\n", n2, med / 10, med % 10, p95 / 10,
                   p95 % 10, mx / 10, mx % 10);
            return 0;
        }
        if (!strcmp(argv[1], "stats")) {           /* 0.74.2 */
            whm_ui_walk_seen();
            return 0;
        }
        if (!strcmp(argv[1], "bench")) {           /* 0.74.2-rc4 */
            whm_ui_walk_bench();
            printf("walk bench: the display task times its primitives at "
                   "its next frame - one [B] line (that frame comes ~0.1 s "
                   "late)\n");
            return 0;
        }
        if (!strcmp(argv[1], "ride") || !strcmp(argv[1], "base")) {
            /* hidden (0.74.2): the owner's asks - a fleet-wide input, at
               one step on every panel */
            bool ride = argv[1][0] == 'r';
            uint32_t ex = whm_ui_walk_send(ride ? 9 : 10, 0.0f);
            printf("walk: %s @step %lu\n", ride
                   ? "saddle up - he rides at his next step on the ground"
                   : "the door - he climbs to the top and jumps at the first "
                     "edge with clear air below", (unsigned long)ex);
            return 0;
        }
        if (!strcmp(argv[1], "auto")) act = 0;
        else if (!strcmp(argv[1], "left") || !strcmp(argv[1], "l")) act = 1;
        else if (!strcmp(argv[1], "right") || !strcmp(argv[1], "r")) act = 2;
        else if (!strcmp(argv[1], "stop")) act = 3;
        else if (!strcmp(argv[1], "jump")) act = 4;
        else if (!strcmp(argv[1], "to") && argc >= 3) {
            uint32_t ex2 = whm_ui_walk_send(5, strtof(argv[2], NULL));
            printf("walk: seek %s @step %lu\n", argv[2],
                   (unsigned long)ex2);
            return 0;
        }
        if (act != 255) {
            uint32_t ex = whm_ui_walk_send(act, 0.0f);
            printf("walk: %s @step %lu (fleet-wide, ~<=33ms)\n",
                   argv[1], (unsigned long)ex);
            return 0;
        }
    }
    float cur, tgt;
    if (argc >= 3 && strcmp(argv[1], "pure") == 0) {
        whm_ui_walk_pure(strcmp(argv[2], "on") == 0);
        printf("walk: pure mode %s (rewards + ambient rituals "
               "stripped for bisection)\n", argv[2]);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "speed") == 0) {
        /* (0.75.0) the speed asked for, as whm_ui_walk_send clamps it: the
           change is an input that applies at its step, so the target read
           back here was still the old one ('walk speed 1.5' said "slewing
           to 1.00x" - the rc13 bench). The tip only where it helps: not on
           a panel running 'fleet walk speed' itself */
        float v = strtof(argv[2], NULL);
        whm_ui_walk_speed(v);
        if (!(v >= -2.0f)) v = -2.0f;          /* NaN included */
        if (v > 2.0f) v = 2.0f;
        printf("walk: slewing to %.2fx%s\n", v, whm_sync_exec_at() > 0 ? ""
               : " (tip: 'fleet walk speed' keeps panels lock-step)");
        return 0;
    }
    whm_ui_walk_speed_get(&cur, &tgt);
    uint32_t fok, fsn, fst;
    whm_ui_walk_stats(&fok, &fsn, &fst);
    printf("walk: refs ok=%lu snap=%lu stale=%lu\n",
           (unsigned long)fok, (unsigned long)fsn,
           (unsigned long)fst);
    printf("walk: %.2fx (target %.2fx), cam=%.2f - "
           "'walk speed <-2..2>', 0 pauses, negative reverses\n",
           cur, tgt, whm_ui_walk_cam());
    return 0;
}

static int cmd_fw(int argc, char **argv)   /* hidden: fireworks test */
{
    if (argc < 2) { whm_ui_fw_test(0, 0); printf("fw: off\n"); return 0; }
    if (strcmp(argv[1], "sparkle") == 0) {
        int sec = argc >= 3 ? atoi(argv[2]) : 10;
        whm_ui_fw_sparkle(sec);
        printf("fw: sparkle %ds - background bursts over the live "
               "scene (render-layer only)\n", sec);
        return 0;
    }
    if (strcmp(argv[1], "test") == 0) {
        int fast = argc >= 3 && strcmp(argv[2], "fast") == 0;
        whm_ui_fw_test(1, fast);
        whm_ltsf("fw: nightly show armed%s on every panel (chair at 2 s, "
                 "shells from 8 s)\n", fast ? " (10x)" : "");
    } else if (strcmp(argv[1], "nye") == 0) {
        int fast = argc >= 3 && strcmp(argv[2], "fast") == 0;
        whm_ui_fw_test(2, fast);
        printf("fw: NYE spectacular armed%s on every panel - the full "
               "arc from now\n", fast ? " (10x)" : "");
    } else { whm_ui_fw_test(0, 0); printf("fw: off\n"); }
    return 0;
}

static int cmd_vol(int argc, char **argv)
{
    if (argc < 2) {
        printf("vol: %u (beep/chime/tone; 'mp3 vol' is separate)\n",
               (unsigned)whm_audio_sys_vol());
        return 0;
    }
    int v = atoi(argv[1]);
    if (whm_audio_set_sys_vol((uint8_t)v) != ESP_OK) {
        printf("usage: vol <1-100>\n");
        return 1;
    }
    printf("vol: %d (saved)\n", v);
    whm_audio_tone_async(660, 160);        /* audible confirmation */
    return 0;
}

/* ---------------------------------------------------------------- tones */

static int cmd_chime(int argc, char **argv)
{
    (void)argc; (void)argv;
    whm_audio_chime_async();
    return 0;
}

static int cmd_tone(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: tone <hz> [ms]   (40-12000 Hz, 20-5000 ms)\n");
        printf("       e.g. tone 440 300\n");
        return 1;
    }
    float hz = strtof(argv[1], NULL);
    int ms = argc >= 3 ? atoi(argv[2]) : 300;
    if (whm_audio_tone_async(hz, ms) != ESP_OK) {
        printf("out of range: 40-12000 Hz, 20-5000 ms\n");
        return 1;
    }
    return 0;
}

/* --------------------------------------------------------------- wander */

static int cmd_wander(int argc, char **argv)
{
    uint8_t idx, n;
    uint16_t spd;
    whm_ui_wander_get(&idx, &n, &spd);
    if (argc < 2) {
        printf("wander: panel %u of %u, %u px/s\n", (unsigned)(idx + 1),
               (unsigned)n, (unsigned)spd);
        printf("usage: wander <idx> <n> [px_per_s]   (idx 0-based)\n");
        printf("       wander go                     (start the pattern)\n");
        return 0;
    }
    if (strcmp(argv[1], "go") == 0) {
        whm_ui_pattern_set("wander");
        return 0;
    }
    if (argc >= 3) {
        int i = atoi(argv[1]), nn = atoi(argv[2]);
        int sp = argc >= 4 ? atoi(argv[3]) : spd;
        if (whm_ui_wander_set((uint8_t)i, (uint8_t)nn,
                              (uint16_t)sp) != ESP_OK) {
            printf("range: idx < n, n 1-8, speed 5-240\n");
            return 1;
        }
        printf("wander: panel %d of %d, %d px/s (saved)\n", i + 1, nn, sp);
        return 0;
    }
    printf("usage: wander <idx> <n> [px_per_s] | wander go\n");
    return 1;
}

/* ----------------------------------------------------------------- sync */

static int cmd_mem(int argc, char **argv)
{
    (void)argc; (void)argv;
    multi_heap_info_t ii, ip;
    heap_caps_get_info(&ii, MALLOC_CAP_INTERNAL);
    heap_caps_get_info(&ip, MALLOC_CAP_SPIRAM);
    printf("mem: internal free=%u KB largest=%u KB min-ever=%u KB\n",
           (unsigned)(ii.total_free_bytes / 1024),
           (unsigned)(ii.largest_free_block / 1024),
           (unsigned)(ii.minimum_free_bytes / 1024));
    printf("mem: psram    free=%u KB largest=%u KB min-ever=%u KB\n",
           (unsigned)(ip.total_free_bytes / 1024),
           (unsigned)(ip.largest_free_block / 1024),
           (unsigned)(ip.minimum_free_bytes / 1024));
    printf("mem: int-dma  free=%u KB largest=%u KB (i2s/display "
           "allocate here)\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DMA |
               MALLOC_CAP_INTERNAL) / 1024),
           (unsigned)(heap_caps_get_largest_free_block(
               MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) / 1024));
    if (argc >= 2 && strcmp(argv[1], "tasks") == 0) {
        UBaseType_t n = uxTaskGetNumberOfTasks();
        TaskStatus_t *ts = heap_caps_malloc(n * sizeof(*ts),
                                            MALLOC_CAP_SPIRAM);
        if (!ts) ts = malloc(n * sizeof(*ts));
        if (!ts) { printf("mem: alloc failed\n"); return 1; }
        n = uxTaskGetSystemState(ts, n, NULL);
        printf("mem: %u tasks (stack high-water = bytes never "
               "used; small = tight)\n", (unsigned)n);
        for (UBaseType_t i = 0; i < n; i++) {
            UBaseType_t hw = 0, j = i;   /* selection: tightest first */
            for (UBaseType_t k2 = i; k2 < n; k2++)
                if (ts[k2].usStackHighWaterMark <
                    ts[j].usStackHighWaterMark) j = k2;
            TaskStatus_t tmp = ts[i]; ts[i] = ts[j]; ts[j] = tmp;
            printf("  %-16s hw=%5u B prio=%u\n",
                   ts[i].pcTaskName,
                   (unsigned)(ts[i].usStackHighWaterMark *
                              sizeof(StackType_t)),
                   (unsigned)ts[i].uxCurrentPriority);
            (void)hw;
        }
        free(ts);
    }
    return 0;
}

static int cmd_ble(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "pair") == 0) {
        uint32_t secs = 120;
        if (argc >= 3) secs = (uint32_t)atoi(argv[2]);
        if (!secs) secs = 120;
        whm_whlink_pair_window(secs);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "enable") == 0) {
        nvs_handle_t h2;
        if (nvs_open("whlink", NVS_READWRITE, &h2) == ESP_OK) {
            nvs_set_u8(h2, "fuse", 0);
            nvs_set_u8(h2, "disable", 0);
            nvs_commit(h2);
            nvs_close(h2);
        }
        printf("ble: enabled (fuse + disable cleared) - reboot to "
               "init\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "disable") == 0) {
        nvs_handle_t h3;
        if (nvs_open("whlink", NVS_READWRITE, &h3) == ESP_OK) {
            nvs_set_u8(h3, "disable", 1);
            nvs_commit(h3);
            nvs_close(h3);
        }
        printf("ble: DISABLED persistently - takes effect next "
               "boot; 'ble enable' reverses\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "status") == 0)
        argc = 1;                        /* alias: fall to status */
    if (argc >= 2 && strcmp(argv[1], "feed") == 0) {
        whm_whlink_feed(argc >= 3 && strcmp(argv[2], "on") == 0);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "forget") == 0) {
        whm_whlink_forget();
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "off") == 0) {
        whm_whlink_off();
        return 0;
    }
    whm_whlink_status_print();
    printf("usage: ble                 link status\n");
    printf("       ble pair [secs]    open pairing window (adv)\n");
    printf("       ble off            close window / drop link\n");
    printf("       ble forget         erase the bond\n"
           "       ble enable|disable persistent on/off (next boot)\n");
    printf("       ble feed on|off    tunnel fleet 2/7/9 to peer\n");
    return 0;
}

static int cmd_sync(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        whm_sync_status_print();
        if (argc < 2) {
            if (argc == 1) {
                printf("        ('sync help' for options)\n");
                return 0;   /* bare 'sync' = status only */
            }
            printf("usage: sync auto              join elections\n");
            printf("       sync anchor            claim now (prio>=200)\n");
            printf("       sync follow [name]     member; name = pin\n");
            printf("       sync prio <0-255>      election weight: the higher claims first and takes over\n");
            printf("       sync conduct|join <n>  own-SoftAP flock (no "
                   "elections)\n");
            printf("       sync media <host>      pull tracks from a "
                   "node\n");
            printf("       sync discover | off\n");
        }
        return 0;
    }
    if (strcmp(argv[1], "conduct") == 0) {
        return whm_sync_conduct() == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "auto") == 0) {
        return whm_sync_auto() == ESP_OK ? 0 : 1;
    }
    /* STRICT (0.74.2 review #17): 'adapt <anything but off>' turned it on,
       and 'sync lead adapt' with no word set the lead to atoi("adapt") -
       100 ms. Only the words and numbers it says it takes. */
    if (strcmp(argv[1], "lead") == 0 && argc >= 3 &&
        strcmp(argv[2], "adapt") == 0) {
        bool on = argc >= 4 && strcmp(argv[3], "on") == 0;
        if (argc != 4 || (!on && strcmp(argv[3], "off") != 0)) {
            printf("usage: sync lead adapt on|off\n");
            return 1;
        }
        whm_sync_set_lead_adapt(on);
        printf("fleet lead: adaptive %s (saved)%s\n", on ? "ON" : "off",
               on ? " - the configured lead is its ceiling" : "");
        return 0;
    }
    if (strcmp(argv[1], "lead") == 0 && argc >= 3) {
        char *e = NULL;
        long ms = strtol(argv[2], &e, 10);
        if (argc != 3 || !e || *e || ms < 100 || ms > 1000) {
            printf("usage: sync lead <ms> (100-1000) | sync lead adapt "
                   "on|off\n");
            return 1;
        }
        whm_sync_set_lead_ms((uint32_t)ms);
        printf("fleet lead set (saved; with 'sync lead adapt on' it is "
               "the ceiling)\n");
        return 0;
    }
    if (strcmp(argv[1], "prio") == 0 && argc >= 3) {
        int v = atoi(argv[2]);
        if (v < 0 || v > 255) { printf("prio 0-255 (0 = never anchor)\n");
                                return 1; }
        whm_sync_set_prio((uint8_t)v);
        printf("sync prio: %d (saved)\n", v);
        return 0;
    }
    if (strcmp(argv[1], "anchor") == 0) {
        return whm_sync_anchor() == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "follow") == 0) {
        return whm_sync_follow(argc >= 3 ? argv[2] : NULL) == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "join") == 0 && argc >= 3) {
        return whm_sync_join(argv[2]) == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "off") == 0) {
        return whm_sync_off() == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "media") == 0 && argc >= 3) {
        {
            char me2[17] = "";
            whm_settings_get_str("node", me2, sizeof(me2));
            char hb[24];
            const char *hh = argv[2];
            while (*hh == '@') hh++;
            strlcpy(hb, hh, sizeof(hb));
            char *dot = strstr(hb, ".local");
            if (dot) *dot = 0;
            if (me2[0] && strcasecmp(hb, me2) == 0) {
                printf("sync media: that's me - nothing to pull\n");
                return 0;
            }
        }
        return whm_media_sync(argv[2]) == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "discover") == 0) {
        whm_sync_discover_print();
        return 0;
    }
    printf("usage: sync [status|discover|media <host>] | conduct | "
           "join <name> | anchor | follow [name] | prio <n> | off\n");
    return 1;
}

/* ----------------------------------------------------------------- life */

static int cmd_life(int argc, char **argv)
{
    if (argc < 2) {
        printf("life palette: %s\n",
               whm_ui_life_pal_name(whm_ui_life_get_pal()));
        printf("usage: life <pal|next|reset>  pals: classic blue green red rainbow purple ember prism\n");
        printf("(on the life screen: 2TAP cycles palette, HOLD reseeds)\n");
        return 0;
    }
    if (strcmp(argv[1], "next") == 0) {
        whm_ui_life_set_pal((whm_ui_life_get_pal() + 1) %
                            whm_ui_life_pal_count());
        printf("life palette: %s\n",
               whm_ui_life_pal_name(whm_ui_life_get_pal()));
        return 0;
    }
    if (strcmp(argv[1], "reset") == 0) {
        whm_ui_life_reseed();
        printf("reseeded\n");
        return 0;
    }
    for (int i = 0; i < whm_ui_life_pal_count(); i++) {
        if (strcmp(argv[1], whm_ui_life_pal_name(i)) == 0) {
            whm_ui_life_set_pal(i);
            whm_ui_screen_set("life");
            printf("life palette: %s\n", whm_ui_life_pal_name(i));
            return 0;
        }
    }
    printf("usage: life <pal|next|reset>  pals: classic blue green red rainbow purple ember prism\n");
    return 1;
}

/* ---------------------------------------------------------------- timer */

static bool parse_duration(const char *s, uint32_t *out_s)
{
    unsigned m = 0, sec = 0;
    if (strchr(s, ':')) {
        if (sscanf(s, "%u:%u", &m, &sec) != 2 || sec > 59) return false;
        *out_s = m * 60 + sec;
    } else {
        if (sscanf(s, "%u", &sec) != 1) return false;
        *out_s = sec;
    }
    return *out_s >= 1 && *out_s <= 5999;
}

static int cmd_timer(int argc, char **argv)
{
    if (argc < 2) {
        uint32_t rem, tot;
        int st;
        whm_timer_status(&rem, &tot, &st);
        const char *names[] = {"idle", "running", "paused", "DONE"};
        uint32_t def = whm_timer_get_default();
        printf("timer:   %02lu:%02lu of %02lu:%02lu (%s)\n",
               (unsigned long)(rem / 60), (unsigned long)(rem % 60),
               (unsigned long)(tot / 60), (unsigned long)(tot % 60),
               names[st & 3]);
        printf("default: %02lu:%02lu (NVS; 'timer default <v>' changes it)\n",
               (unsigned long)(def / 60), (unsigned long)(def % 60));
        printf("usage:   timer start|stop|pause|reset|set <mm:ss|s>|"
               "default <mm:ss|s>\n");
        printf("         stop keeps a custom duration; reset restores "
               "the default\n");
        return 0;
    }
    if (strcmp(argv[1], "stop") == 0) { whm_timer_stop(); return 0; }
    if (strcmp(argv[1], "start") == 0) { whm_timer_start(); whm_ui_screen_set("timer"); return 0; }
    if (strcmp(argv[1], "pause") == 0) { whm_timer_pause(); return 0; }
    if (strcmp(argv[1], "reset") == 0) { whm_timer_reset(); return 0; }
    uint32_t v;
    if (strcmp(argv[1], "set") == 0 && argc >= 3 && parse_duration(argv[2], &v)) {
        whm_timer_set(v);
        whm_ui_screen_set("timer");
        printf("timer set to %02lu:%02lu (one-off)\n",
               (unsigned long)(v / 60), (unsigned long)(v % 60));
        return 0;
    }
    if (strcmp(argv[1], "default") == 0 && argc >= 3 && parse_duration(argv[2], &v)) {
        whm_timer_set_default(v);
        printf("default timer: %02lu:%02lu (saved)\n",
               (unsigned long)(v / 60), (unsigned long)(v % 60));
        return 0;
    }
    printf("usage: timer [start|pause|reset|set <mm:ss|s>|default <mm:ss|s>]\n");
    return 1;
}

static int cmd_stopwatch(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        bool run;
        int64_t el = whm_watch_elapsed_us(&run);
        uint32_t cs = (uint32_t)(el / 10000);
        printf("stopwatch: %02lu:%02lu.%02lu (%s)\n",
               (unsigned long)(cs / 6000), (unsigned long)((cs / 100) % 60),
               (unsigned long)(cs % 100), run ? "running" : "stopped");
        printf("usage:     stopwatch start|stop|reset\n");
        return 0;
    }
    if (strcmp(argv[1], "start") == 0) { whm_watch_start(); whm_ui_screen_set("stopwatch"); return 0; }
    if (strcmp(argv[1], "stop") == 0) { whm_watch_stop(); return 0; }
    if (strcmp(argv[1], "reset") == 0) { whm_watch_reset(); return 0; }
    printf("usage: stopwatch [start|stop|reset]\n");
    return 1;
}

/* ----------------------------------------------------------------- text */

static int cmd_text(int argc, char **argv)
{
    bool span = false, over = false, band = false;
    uint8_t size = 0, scroll = 0, pos = 2;
    uint16_t speed = 30;
    int fi = 1;
    for (; fi < argc && strncmp(argv[fi], "--", 2) == 0; fi++) {
        if (strcmp(argv[fi], "--span") == 0) span = true;
        else if (strcmp(argv[fi], "--over") == 0) over = true;
        else if (strcmp(argv[fi], "--band") == 0) band = true;
        else if (strcmp(argv[fi], "--pos") == 0 && fi + 1 < argc) {
            const char *v = argv[++fi];
            pos = strcmp(v, "top") == 0 ? 0
                : strcmp(v, "mid") == 0 ? 1 : 2;
        }
        else if (strcmp(argv[fi], "--size") == 0 && fi + 1 < argc) {
            const char *v = argv[++fi];
            size = strcmp(v, "auto") == 0 ? 0 : (uint8_t)atoi(v);
            if (size > 2) size = 0;
        } else if (strcmp(argv[fi], "--scroll") == 0 && fi + 1 < argc) {
            const char *v = argv[++fi];
            scroll = strcmp(v, "off") == 0 ? 1
                   : strcmp(v, "read") == 0 ? 2
                   : strcmp(v, "bounce") == 0 ? 3
                   : strcmp(v, "loop") == 0 ? 4 : 0;
        } else if (strcmp(argv[fi], "--speed") == 0 && fi + 1 < argc) {
            int v = atoi(argv[++fi]);
            if (v >= 5 && v <= 120) speed = (uint16_t)v;
        } else {
            printf("usage: text [--over] [--band] [--pos top|mid|bottom] "
                   "[--span] [--size 1|2|auto] "
                   "[--scroll auto|off|read|bounce|loop] [--speed n] "
                   "<msg>\n");
            printf("  local by default; 'fleet text ...' mirrors; "
                   "'fleet text --span ...' spans the strip\n");
            return 1;
        }
    }
    whm_ui_text_cfg(span, size, scroll, speed);
    argc -= (fi - 1);
    argv += (fi - 1);
    if (argc < 2) {
        printf("usage: text [--flags] <message>  ('text clear' exits)\n");
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "clear") == 0) {
        if (whm_ui_overlay_active()) {
            whm_ui_overlay(NULL, 0, 0, 0, 0, false, 0);
            printf("overlay cleared\n");
        } else {
            whm_ui_text_clear();
        }
        return 0;
    }
    char msg[128] = "";
    size_t n = 0;
    for (int i = 1; i < argc && n + 1 < sizeof(msg); i++) {
        n += (size_t)snprintf(msg + n, sizeof(msg) - n, "%s%s",
                              i > 1 ? " " : "", argv[i]);
    }
    if (over) {
        whm_ui_overlay(msg, span, size, scroll, speed, band, pos);
        printf("overlay on (rides above any screen/pattern) - "
               "'text clear' removes\n");
        return 0;
    }
    whm_ui_show_text(msg);
    printf("showing on panel - BOOT button or 'text clear' to exit\n");
    return 0;
}

/* ------------------------------------------------------------- registry */

typedef struct {
    const char *cmd;
    const char *syntax;
    const char *desc;
    esp_console_cmd_func_t fn;
} cmd_ent_t;

static int cmd_help(int argc, char **argv);

static int cmd_pad(int argc, char **argv)
{
    char buf[128];
    if (argc >= 2 && !strcmp(argv[1], "pair")) {
        int secs = argc >= 3 ? atoi(argv[2]) : 60;
        int r = whpad_pair(secs);
        if (r < 0) printf("pad: BLE is down - 'ble enable' first\n");
        else if (r > 0) printf("pad: already paired ('pad forget')\n");
        else printf("pad: pairing window %ds - hold the pad's "
                    "pair button\n", secs);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "forget")) {
        whpad_forget();
        printf("pad: forgotten\n");
        return 0;
    }
    whpad_status(buf, sizeof buf);
    fputs(buf, stdout);
    return 0;
}

static int cmd_ssh_row(int argc, char **argv)
{
    /* one help system, one dispatch: the ssh verb is a first-class
       k_cmds row (the side-door esp_console registration made
       `help ssh` a liar - dispatch saw it, help didn't). */
    void row_out(void *x, const char *s) { (void)x; fputs(s, stdout); }
    wh_ssh_cmd(row_out, NULL, argv, argc);
    return 0;
}

static const cmd_ent_t k_cmds[] = {
    { "help",       "help [cmd]",                     "this list",                     cmd_help },
    { "wifi",       "wifi status|scan|join <ssid> [pw]|ap [ssid] [pw]|clear|air|ampdu [tx|rx on|off]|stats|width [20|40]",
                                                      "wifi control (NVS)",            cmd_wifi },
    { "tsf",        "tsf",                            "TSF clock + drift ppm",         cmd_tsf },
    { "sensors",    "sensors",                        "IMU / temp+RH / RTC one-shot",  cmd_sensors },
    { "rtc",        "rtc [set Y-M-D H:M:S]",          "hardware clock (local time)",   cmd_rtc },
    { "ntp",        "ntp [status|on|off|server <host|clear>|interval <min>|sync]",
                                                      "SNTP -> RTC discipline",        cmd_ntp },
    { "tz",         "tz [<city|region>|<posix>|list|clear]", "timezone for RTC/clock",  cmd_tz },
    { "sysinfo",    "sysinfo",                        "heap, uptime, versions",        cmd_sysinfo },
    { "sd",         "sd info|mount|unmount|bench|ls|format",
                                                      "card ops; format = full-card, confirmed", cmd_sd },
    { "audio",      "audio",                          "tone + mic RMS test",           cmd_audio },
    { "brightness", "brightness <0-255>",             "live + saved",                  cmd_brightness },
    { "screen",     "screen <name>|next|back|auto|list|bootmode <home|auto>",
                                                      "info screens",                  cmd_screen },
    { "pattern",    "pattern <name|off> (walker, wander, fire, ...)",       "validation patterns",           cmd_pattern },
    { "fire",       "fire [status|brief|settings|time|one|each|rotate <s>|off|span on|off|frame on|off|names on|off|source <url>|off|demo [name]|off|maxrate <MB/s>|help]",
                                                      "Naomi Most's fireplace: torrents as fire ('pattern fire')", whm_fire_cmd },
    { "name",       "name [id|clear]",                "node identity (prompt, SSID)",  cmd_name },
    { "ota",        "ota <host|url> [force] | status", "over-the-air update (staged)", cmd_ota },
    { "factory",    "factory confirm",                "erase all settings + reboot",   cmd_factory },
    { "oracle",     "oracle",                         "consult the eight ball",        cmd_oracle },
    { "fleet",      "fleet [@node] <console line>",   "run a command fleet-wide or on one node",   cmd_fleet },
    { "media",      "media list|status|play <f> [loop|once]|stop|live|dither [on|off]|sound|trim [ms]|txbench", "P1: .whm player, live lane", cmd_media },
    { "http",       "http [token [new]]",             "HTTP: the write token (casts, uploads)", cmd_http },
    { "secure",     "secure [strict on|off|auto] [rekey]", "state-plane seal status/enforce", cmd_secure },
    { "keys",       "keys [approve <name> [fp]] [forget <name>] [push [@name]]", "identity, approved pins, pending", cmd_keys },
    { "status",     "status [brief]",                 "fleet + software state (see sysinfo for hw); brief: one line", cmd_status },
    { "clock",      "clock 12|24 | clock label <text>|tz|off", "12-24h display / the label above the face", cmd_clock },
    { "vol",        "vol [1-100]",                    "beep/chime/tone volume",        cmd_vol },
                { "hud",        "hud [on|off]", "strip corner tags 1/2 2/2", cmd_hud },
{ "walk",       "walk [l|r|stop|jump|to <x>|auto|speed <x>|diag [on|off]|lat|stats|bench|pure on|off]", "drive the walker (P1) / scroll", cmd_walk },
{ "fw",         "",                               "",                                  cmd_fw },  /* hidden */
    { "chime",      "chime",                          "play the boot chime",           cmd_chime },
    { "tone",       "tone <hz> [ms]",                 "play one note",                 cmd_tone },
    { "wander",     "wander <idx> <n> [spd] | go",    "cross-panel sprite (P2b)",      cmd_wander },
    { "sync",       "sync [status|auto|anchor|follow [name]|prio <n>|lead <ms>|lead adapt on|off|media <host>|conduct|join <n>|discover|off]", "fleet link (WHM-LINK.md)", cmd_sync },
    { "mem",        "mem [tasks]",                    "heap audit (+per-task stack high-water)", cmd_mem },
    { "pad",        "pad [pair [secs]|forget]",       "BLE gamepad -> walker (Xbox/8BitDo/HOGP)", cmd_pad },
    { "ssh",        "ssh [keys|addkey [sd] <t> <b64>|rmkey <n>|newkey]",
                                                      "SSH server (pubkey-only, :22) status + keys", cmd_ssh_row },
    { "ble",        "ble [status|pair [secs]|off|forget|feed on|off|enable|disable]", "wh-link BLE (pair window/status)", cmd_ble },
    { "life",       "life [pal|next|reset]",          "game-of-life colors",           cmd_life },
    { "mp3",        "mp3 [status|list|scan|play [n]|next|prev|pause|stop|vol <n>|spread [on|off]|layout full|art|info|wall|span on|off|overlay on|off|dj [n|stop]|diag on|off|fleet play [n]|next|prev|pause|resume|stop|vol <n>|spread on|off|status|help]",
                                                      "music; 'mp3 help': solo vs fleet show, the screen", cmd_mp3 },
    { "timer",      "timer [start|stop|pause|reset|set <mm:ss>|default <mm:ss>]",
                                                      "countdown; beeps + grabs screen", cmd_timer },
    { "stopwatch",  "stopwatch [status|start|stop|reset]", "no-arg = status",          cmd_stopwatch },
    { "text",       "text [--over|--band|--pos top|mid|bottom|--span|--size 1|2|auto|--scroll auto|off|read|bounce|loop|--speed <n>] <msg>|clear", "show a message on the panel", cmd_text },
    { "log",        "log error|warn|info|debug",      "background log level",          cmd_log },
    { "reboot",     "reboot",                         "restart the board",             cmd_reboot },
};
#define N_CMDS (sizeof(k_cmds) / sizeof(k_cmds[0]))

static int cmd_help(int argc, char **argv)
{
    if (argc >= 2) {
        for (size_t i = 0; i < N_CMDS; i++) {
        if (!k_cmds[i].syntax || !k_cmds[i].syntax[0]) continue;
                                     /* empty syntax = hidden command */
            if (strcmp(argv[1], k_cmds[i].cmd) == 0) {
                printf("%s\n  %s\n",
                       k_cmds[i].syntax ? k_cmds[i].syntax : "",
                       k_cmds[i].desc ? k_cmds[i].desc : "");
                return 0;
            }
        }
        printf("unknown command '%s'\n", argv[1]);
        return 1;
    }
    printf("commands:\n");
    for (size_t i = 0; i < N_CMDS; i++) {
        if (strlen(k_cmds[i].syntax) <= 33) {
            printf("  %-33s %s\n", k_cmds[i].syntax,
                   k_cmds[i].desc ? k_cmds[i].desc : "");
        } else {
            printf("  %s\n  %33s %s\n", k_cmds[i].syntax, "",
                   k_cmds[i].desc ? k_cmds[i].desc : "");
        }
    }
    printf("(up/down = history, ctrl-c = clear line; logs are quiet - "
           "'log debug' streams telemetry)\n");
    return 0;
}

/* ------------------------------------------------------------ line editor
 *
 * In-house replacement for linenoise's editing loop. Rationale (verified in
 * IDF source): linenoiseEdit() calls getColumns() on EVERY prompt, which
 * issues two ESC[6n cursor-position queries plus cursor jumps; under
 * forwarding terminals (miniterm) the replies race user keystrokes and the
 * parser eats typed characters. No API disables it short of dumb mode,
 * which loses history. This editor interrogates the terminal never:
 * up/down history (16 deep), backspace, ctrl-c, fixed behavior on any
 * transport. Tab-complete is deliberately dropped for now (roadmap).
 */

#define HIST_N 16
#define WHM_LINE_MAX 256

static const char *s_prompt = "whm> ";

/* Pure-ASCII redraw - no ANSI in either direction (some forwarding
 * terminals print device-side escapes literally, so ESC[K never erased and
 * long->short history recalls left tails on screen). We track how many
 * characters the current line occupies; a redraw reprints, blanks the
 * delta with spaces, then backspaces the cursor home. Caveat: backspace
 * does not cross a terminal line-wrap, so lines longer than the terminal
 * width may misalign until Enter. */
static size_t s_rendered = 0;

/* Full-line redraw with the cursor left at column pos - still zero ANSI:
 * reprint, blank the delta, then walk backspaces from the rightmost
 * column reached to the cursor. */
static void redraw_line(const char *line, int len, int pos)
{
    size_t pl = strlen(s_prompt);
    size_t cur = pl + (size_t)len;
    printf("\r%s%s", s_prompt, line);
    size_t endcol = cur;
    for (size_t i = cur; i < s_rendered; i++) { putchar(' '); endcol++; }
    for (size_t i = endcol; i > pl + (size_t)pos; i--) putchar('\b');
    s_rendered = cur;
    fflush(stdout);
}

static void put_prompt_line(const char *line)
{
    redraw_line(line, (int)strlen(line), (int)strlen(line));
}

static void whm_repl_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "REPL task running (USB-Serial-JTAG)");
    printf("\n==== WHM console - type 'help' ====\n");
    static char line[WHM_LINE_MAX];
    EXT_RAM_BSS_ATTR static char hist[HIST_N][WHM_LINE_MAX];  /* PSRAM
                                     (0.74.2: internal heap for BLE) */
    static char stash[WHM_LINE_MAX];
    int len = 0, pos = 0, h_count = 0, h_head = 0, h_browse = -1;

    printf("\nWHM console - up/down for history, ctrl-c clears the line, "
           "'help' lists commands\n");
    put_prompt_line("");

    while (1) {
        int ch = fgetc(stdin);
        if (ch == EOF) {
            static int eofs = 0;
            if (++eofs == 5) {
                ESP_LOGE(TAG, "stdin EOF storm - USJ read path dead?");
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (ch == 0x1b) {                       /* escape sequence */
            int c1 = fgetc(stdin);
            if (c1 != '[') continue;            /* bare ESC or alt-key: drop */
            int fin;
            do { fin = fgetc(stdin); } while (fin >= '0' && fin <= '9') ;
            while (fin == ';') { do { fin = fgetc(stdin); } while (fin >= '0' && fin <= '9'); }
            if (fin == 'A') {                   /* up */
                if (h_count == 0) continue;
                if (h_browse == -1) {
                    strlcpy(stash, line, sizeof(stash));
                    h_browse = 0;
                } else if (h_browse < h_count - 1) {
                    h_browse++;
                } else {
                    continue;
                }
                strlcpy(line, hist[(h_head - 1 - h_browse + HIST_N) % HIST_N],
                        sizeof(line));
                len = strlen(line);
                pos = len;
                put_prompt_line(line);
            } else if (fin == 'B') {            /* down */
                if (h_browse < 0) continue;
                h_browse--;
                if (h_browse < 0) strlcpy(line, stash, sizeof(line));
                else strlcpy(line,
                             hist[(h_head - 1 - h_browse + HIST_N) % HIST_N],
                             sizeof(line));
                len = strlen(line);
                pos = len;
                put_prompt_line(line);
            }
            else if (fin == 'C') {              /* right */
                if (pos < len) { putchar(line[pos]); pos++; fflush(stdout); }
            } else if (fin == 'D') {            /* left */
                if (pos > 0) { putchar('\b'); pos--; fflush(stdout); }
            } else if (fin == 'H') {            /* home */
                while (pos > 0) { putchar('\b'); pos--; }
                fflush(stdout);
            } else if (fin == 'F') {            /* end */
                while (pos < len) { putchar(line[pos]); pos++; }
                fflush(stdout);
            } else if (fin == '~') {            /* delete-forward (ESC[3~) */
                if (pos < len) {
                    memmove(line + pos, line + pos + 1, (size_t)(len - pos));
                    len--;
                    redraw_line(line, len, pos);
                }
            }
            continue;
        }

        if (ch == 0x7f || ch == 0x08) {         /* backspace */
            if (pos > 0) {
                memmove(line + pos - 1, line + pos, (size_t)(len - pos) + 1);
                len--;
                pos--;
                if (pos == len) {               /* fast path at end */
                    printf("\b \b");
                    if (s_rendered) s_rendered--;
                    fflush(stdout);
                } else {
                    redraw_line(line, len, pos);
                }
            }
            continue;
        }

        if (ch == 0x03) {                       /* ctrl-c */
            printf("^C\n");
            len = 0; pos = 0; line[0] = 0; h_browse = -1;
            s_rendered = 0;                     /* fresh row */
            put_prompt_line("");
            continue;
        }

        if (ch == '\n' || ch == '\r') {
            printf("\n");
            fflush(stdout);
            if (len > 0) {
                int last = (h_head - 1 + HIST_N) % HIST_N;
                if (h_count == 0 || strcmp(hist[last], line) != 0) {
                    strlcpy(hist[h_head], line, sizeof(hist[0]));
                    h_head = (h_head + 1) % HIST_N;
                    if (h_count < HIST_N) h_count++;
                }
                int ret = 0;
                /* shell-style chaining: ; && || at top level (quote-
                 * aware). ';' always runs the next segment; '&&' only on
                 * success (ret==0, no error); '||' only on failure. */
                esp_err_t err = ESP_OK;
                {
                    char *seg = line;
                    char op_prev = ';';
                    int last_rc = 0;
                    esp_err_t last_err = ESP_OK;
                    char *p = line;
                    bool q = false;
                    bool done_any = false;
                    for (;; p++) {
                        char ch2 = *p;
                        char op_next = 0;
                        int oplen = 0;
                        if (ch2 == '"') q = !q;
                        if (!q) {
                            if (ch2 == ';') { op_next = ';'; oplen = 1; }
                            else if (ch2 == '&' && p[1] == '&') {
                                op_next = 'A'; oplen = 2;
                            } else if (ch2 == '|' && p[1] == '|') {
                                op_next = 'O'; oplen = 2;
                            }
                        }
                        if (op_next || ch2 == 0) {
                            char saved = *p;
                            *p = 0;
                            char *s2 = seg;
                            while (*s2 == ' ') s2++;
                            bool ok_prev = (last_err == ESP_OK &&
                                            last_rc == 0);
                            bool run = (op_prev == ';') ||
                                       (op_prev == 'A' && ok_prev) ||
                                       (op_prev == 'O' && !ok_prev);
                            if (*s2 && run) {
                                if (whm_ui_egg_line(s2)) {
                                    last_err = ESP_OK; ret = 0;
                                } else {
                                    last_err =
                                        esp_console_run(s2, &ret);
                                }
                                last_rc = ret;
                                done_any = true;
                                if (last_err == ESP_ERR_NOT_FOUND) {
                                    printf("unknown command - 'help' "
                                           "lists them\n");
                                }
                            } else if (*s2 && !run) {
                                last_rc = last_rc;   /* skipped: rc holds */
                            }
                            *p = saved;
                            if (ch2 == 0) break;
                            op_prev = op_next;
                            seg = p + oplen;
                            p += oplen - 1;
                        }
                    }
                    ret = last_rc;
                    /* segment loop already reported NOT_FOUND */
                    err = (last_err == ESP_ERR_NOT_FOUND) ? ESP_OK
                                                          : last_err;
                    (void)done_any;
                }
                if (err == ESP_ERR_NOT_FOUND) {
                    printf("unknown command - 'help' lists them\n");
                } else if (err != ESP_OK && err != ESP_ERR_INVALID_ARG) {
                    printf("console error: %s\n", esp_err_to_name(err));
                }
            }
            len = 0; pos = 0; line[0] = 0; h_browse = -1;
            s_rendered = 0;                     /* fresh row */
            put_prompt_line("");
            continue;
        }

        if (ch == 0x01) {                       /* ctrl-a: home */
            while (pos > 0) { putchar('\b'); pos--; }
            fflush(stdout);
            continue;
        }
        if (ch == 0x05) {                       /* ctrl-e: end */
            while (pos < len) { putchar(line[pos]); pos++; }
            fflush(stdout);
            continue;
        }
        if (ch == '\t') continue;              /* no completion v1 */

        if (ch >= 0x20 && ch <= 0x7e && len < WHM_LINE_MAX - 1) {
            if (pos == len) {                   /* fast path at end */
                line[len++] = (char)ch;
                line[len] = 0;
                pos = len;
                putchar(ch);
                s_rendered++;
                fflush(stdout);
            } else {
                memmove(line + pos + 1, line + pos, (size_t)(len - pos) + 1);
                line[pos] = (char)ch;
                len++;
                pos++;
                redraw_line(line, len, pos);
            }
        }
    }
}

static char s_prompt_store[24] = "whm> ";

static void prompt_refresh(void)
{
    char node[17] = "";
    whm_settings_get_str("node", node, sizeof(node));
    snprintf(s_prompt_store, sizeof(s_prompt_store), "%s> ",
             node[0] ? node : "whm");
}

esp_err_t whm_console_start(void)
{
    prompt_refresh();
    s_prompt = s_prompt_store;

    esp_console_config_t ccfg = ESP_CONSOLE_CONFIG_DEFAULT();
    ccfg.max_cmdline_length = WHM_LINE_MAX;
    ccfg.max_cmdline_args = 12;
    ESP_RETURN_ON_ERROR(esp_console_init(&ccfg), TAG, "console init");

    for (size_t i = 0; i < N_CMDS; i++) {
        const esp_console_cmd_t cc = {
            .command = k_cmds[i].cmd,
            .help = k_cmds[i].desc,
            .func = k_cmds[i].fn,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&cc));
    }

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_vfs_set_rx_line_endings(ESP_LINE_ENDINGS_CR);
    usb_serial_jtag_vfs_set_tx_line_endings(ESP_LINE_ENDINGS_CRLF);
    usb_serial_jtag_driver_config_t dcfg = {
        .rx_buffer_size = 256,
        .tx_buffer_size = 512,
    };
    ESP_RETURN_ON_ERROR(usb_serial_jtag_driver_install(&dcfg), TAG, "usj drv");
    usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
#else
#error "WHM console requires USB-Serial-JTAG (UART0 pins are I2S/SD)"
#endif

    BaseType_t trc = xTaskCreatePinnedToCore(whm_repl_task, "whm_repl",
                                             4096, NULL, 4, NULL, 0);
    if (trc != pdPASS) {
        ESP_LOGE(TAG, "REPL task creation FAILED (rc=%d) - no console",
                 (int)trc);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "console ready (in-house editor: history/arrows, no "
                  "terminal probing)");
    return ESP_OK;
}

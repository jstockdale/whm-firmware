/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE SCREEN SIMULATOR (0.74.2-rc10): the driver. One process is ONE
 * panel; tools/screens/check.py runs one per panel of a strip, gives each
 * the same world, and stitches what they drew. Commands on stdin, one a
 * line:
 *   w <key> <value>           the world (sx.h); a string runs to the end
 *   s u8|u32|str <key> <val>  a setting already stored (as NVS holds it)
 *   ui wander <idx> <n> <spd> | ui layout <lay> <ovl> | ui span <0|1>
 *      | ui textcfg <span> <size> <scroll> <speed> | ui text <msg>
 *                             ui.c's own entry points
 *   f <screen> <entering> <t> <tsf>   one frame of the screens line: t is
 *                             the frame's line time (us); tsf 1: the line
 *                             is on the fleet clock (whm_wifi_tsf_now()
 *                             reads t at the draw), 0: no fleet clock
 *   x <t> <tsf>               one frame of the text line
 *   c mp3 <words>             console.c's own 'mp3' verb (extracted at
 *                             build time): "C <rc> <unexpected> <bytes>\n"
 *                             then what it printed
 *   g u8|u32|str <key>        a stored setting, back: "V <value>|none"
 *   look <tsf>                whm_ui_music_look() with the fleet clock at
 *                             tsf: "L <line>"
 *   glass <w>                 the glass w px wide (64: a panel's) - only
 *                             as check.py's oracle: one glass the width
 *                             of a whole strip
 * Replies on stdout: a frame is "F <unexpected calls> <w>\n" then w x 64
 * RGB, row-major; anything else "OK\n" or "ERR <why>\n". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include "sx.h"
#include "ui.h"
#include "settings.h"

void sx_setup(void);
void sx_screens(const char *scr, bool entering, int64_t t, bool tsf_line);
void sx_text(int64_t t, bool tsf_line);
int sx_cmd_mp3(int argc, char **argv);       /* console.c's, extracted */

static void art_fill(unsigned seed)
{
    /* a deterministic picture: two crossing gradients and a ring, keyed by
       the seed - every panel given the same seed holds the same art */
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            uint8_t *p = &g_sx.art[(y * 64 + x) * 3];
            int dx = x - 32, dy = y - 32, rr = dx * dx + dy * dy;
            p[0] = (uint8_t)((x * 4 + seed * 37) & 255);
            p[1] = (uint8_t)((y * 4 + seed * 91) & 255);
            p[2] = (uint8_t)((rr > 380 && rr < 520) ? 250 : (seed * 53) & 127);
        }
}

static int64_t num(const char *s) { return s ? strtoll(s, NULL, 0) : 0; }

static bool world(const char *k, const char *v)
{
    sx_world_t *w = &g_sx;
#define I(name, field) if (!strcmp(k, name)) { w->field = num(v); return true; }
#define B(name, field) if (!strcmp(k, name)) { w->field = num(v) != 0; return true; }
#define S(name, field) if (!strcmp(k, name)) { \
        snprintf(w->field, sizeof(w->field), "%s", v); return true; }
    I("upoff", up_off) I("walloff", wall_off) I("tsf", tsf)
    B("sd", sd) B("sdm", sd_maint) B("imu", imu) B("env", env) B("rtc", rtc)
    B("sta", sta) B("con", con) S("ip", ip) S("ssid", ssid)
    I("ts", ts) B("flock", flockwall) I("role", role) I("cage", cage)
    I("apsta", ap_sta) I("brole", b_role) I("bfresh", b_fresh)
    I("bstale", b_stale) I("baage", b_aage)
    I("mst", mst) I("midx", midx) I("mcount", mcount)
    S("title", title) S("artist", artist) S("fname", fname)
    I("pos", pos) I("dur", dur)
    B("show.active", show.active) B("show.master", show.master)
    B("show.awaiting", show.awaiting) B("show.locked", show.locked)
    B("show.paused", show.paused) S("show.track", show.track)
    S("show.conductor", show.conductor) I("show.err", show.err_us)
    I("show.beacons", show.beacons) I("show.ppos", show.paused_pos_us)
    I("show.bage", show.beacon_age_ms)
    S("me", me) B("line.ctx", line_ctx) B("line.bc", line_bc)
    S("line.org", line_org)
    if (!strcmp(k, "show.ppm")) { w->show.ppm = strtof(v, NULL); return true; }
#if SX_SHOW_EPOCH
    I("show.epoch", show.epoch) I("show.start", show.start_us)
    B("show.here", show.here)
#endif
    if (!strcmp(k, "art")) {
        unsigned seed = (unsigned)num(v);
        w->art_on = seed != 0;
        if (seed) art_fill(seed);
        return true;
    }
#undef I
#undef B
#undef S
    return false;
}

static void ok(void) { fputs("OK\n", stdout); fflush(stdout); }
static void err(const char *why) { printf("ERR %s\n", why); fflush(stdout); }

static void frame_out(void)
{
    printf("F %u %d\n", g_sx_unexpected, g_gw);
    fwrite(g_fb, 1, (size_t)g_gw * 64 * 3, stdout);
    fflush(stdout);
}

static void clocks(int64_t t, bool tsf)
{
    g_sx.up = t + g_sx.up_off;
    g_sx.wall = t + g_sx.wall_off;
    g_sx.tsf = tsf ? t : 0;
    g_sx_unexpected = 0;
}

int main(void)
{
    static char line[512];
    memset(&g_sx, 0, sizeof(g_sx));
    g_sx.cage = -1;
    sx_settings_reset();
    sx_setup();
    while (fgets(line, sizeof(line), stdin)) {
        size_t L = strlen(line);
        while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
        char *cmd = strtok(line, " ");
        if (!cmd) continue;
        if (!strcmp(cmd, "w")) {
            char *k = strtok(NULL, " "), *v = strtok(NULL, "");
            if (!k) { err("w <key> <value>"); continue; }
            if (world(k, v ? v : "")) ok(); else err(k);
        } else if (!strcmp(cmd, "s")) {
            char *ty = strtok(NULL, " "), *k = strtok(NULL, " "),
                 *v = strtok(NULL, "");
            if (!ty || !k || !v) { err("s <type> <key> <value>"); continue; }
            if (!strcmp(ty, "u8")) whm_settings_set_u8(k, (uint8_t)num(v));
            else if (!strcmp(ty, "u32")) whm_settings_set_u32(k, (uint32_t)num(v));
            else whm_settings_set_str(k, v);
            ok();
        } else if (!strcmp(cmd, "ui")) {
            char *c = strtok(NULL, " ");
            if (!c) { err("ui <call>"); continue; }
            if (!strcmp(c, "wander")) {
                int i = (int)num(strtok(NULL, " ")), n = (int)num(strtok(NULL, " "));
                int sp = (int)num(strtok(NULL, " "));
                if (whm_ui_wander_set((uint8_t)i, (uint8_t)n, (uint16_t)sp) == ESP_OK)
                    ok();
                else err("wander refused");
            } else if (!strcmp(c, "layout")) {
                int l = (int)num(strtok(NULL, " ")), o = (int)num(strtok(NULL, " "));
                whm_ui_music_layout((uint8_t)l, (int8_t)o);
                ok();
#if SX_SPAN
            } else if (!strcmp(c, "span")) {
                whm_ui_music_span(num(strtok(NULL, " ")) != 0);
                ok();
#endif
            } else if (!strcmp(c, "textcfg")) {
                int sp = (int)num(strtok(NULL, " ")), sz = (int)num(strtok(NULL, " "));
                int sc = (int)num(strtok(NULL, " ")), spd = (int)num(strtok(NULL, " "));
                whm_ui_text_cfg(sp != 0, (uint8_t)sz, (uint8_t)sc, (uint16_t)spd);
                ok();
            } else if (!strcmp(c, "text")) {
                char *m = strtok(NULL, "");
                whm_ui_show_text(m ? m : "");
                ok();
            } else {
                err(c);
            }
        } else if (!strcmp(cmd, "f")) {
            char *scr = strtok(NULL, " ");
            char *en = strtok(NULL, " "), *ts = strtok(NULL, " "),
                 *tf = strtok(NULL, " ");
            if (!scr || !en || !ts || !tf) { err("f <screen> <entering> <t> <tsf>"); continue; }
            int64_t t = num(ts);
            bool tsf = num(tf) != 0;
            clocks(t, tsf);
            sx_screens(scr, num(en) != 0, t, tsf);
            frame_out();
        } else if (!strcmp(cmd, "x")) {
            char *ts = strtok(NULL, " "), *tf = strtok(NULL, " ");
            if (!ts || !tf) { err("x <t> <tsf>"); continue; }
            int64_t t = num(ts);
            bool tsf = num(tf) != 0;
            clocks(t, tsf);
            sx_text(t, tsf);
            frame_out();
        } else if (!strcmp(cmd, "g")) {        /* a stored setting, back */
            char *ty = strtok(NULL, " "), *k = strtok(NULL, " ");
            if (!ty || !k) { err("g <type> <key>"); continue; }
            uint8_t v8 = 0;
            uint32_t v32 = 0;
            char sv[96];
            esp_err_t e = !strcmp(ty, "u8") ? whm_settings_get_u8(k, &v8)
                        : !strcmp(ty, "u32") ? whm_settings_get_u32(k, &v32)
                        : whm_settings_get_str(k, sv, sizeof(sv));
            if (e != ESP_OK) printf("V none\n");
            else if (!strcmp(ty, "u8")) printf("V %u\n", (unsigned)v8);
            else if (!strcmp(ty, "u32")) printf("V %u\n", (unsigned)v32);
            else printf("V %s\n", sv);
            fflush(stdout);
#if SX_SPAN
        } else if (!strcmp(cmd, "look")) {     /* 'mp3 status''s look line */
            g_sx.tsf = num(strtok(NULL, " "));
            char b[200];
            whm_ui_music_look(b, sizeof(b));
            printf("L %s\n", b);
            fflush(stdout);
#endif
        } else if (!strcmp(cmd, "c")) {        /* a console line: mp3 ... */
            char *av[16];
            int ac = 0;
            char *w;
            while (ac < 16 && (w = strtok(NULL, " "))) av[ac++] = w;
            g_sx_unexpected = 0;
            sx_capture(true);
            int rc = ac && !strcmp(av[0], "mp3") ? sx_cmd_mp3(ac, av) : -1;
            sx_capture(false);
            size_t n;
            const char *out = sx_captured(&n);
            printf("C %d %u %zu\n", rc, g_sx_unexpected, n);
            fwrite(out, 1, n, stdout);
            fflush(stdout);
        } else if (!strcmp(cmd, "glass")) {
            int gw = (int)num(strtok(NULL, " "));
            if (gw < 64 || gw > SX_GW_MAX || gw % 64) { err("glass 64..512"); continue; }
            g_gw = gw;
            sx_setup();                     /* ui.c reads its W again */
            ok();
        } else if (!strcmp(cmd, "q")) {
            break;
        } else {
            err(cmd);
        }
    }
    return 0;
}

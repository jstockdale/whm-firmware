/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* http_svc.c - WHM P2c file service.
 *
 * Server (port 80, every node):
 *   GET /            tiny status stub (future web-UI front door)
 *   GET /manifest    JSON [{"n":name,"s":size,"h":sha256hex}, ...]
 *   GET /media/<f>   the file; honors a single Range: bytes=a[-b]
 *   PUT /media/<f>   store a .whm/.mp3 - with the write token (0.74.2)
 *   GET /upload?n=&s= the same checks as a PUT, no body (whmcast asks first)
 *   GET /live        the live-cast page; POST /stream/frame (token) ingests
 *                    one RLE frame and fans it out as type-15 (docs/MEDIA.md)
 *   The write token: 'http token' on the panel (USB or ssh), sent as
 *   'Authorization: Bearer <token>' or ?t=<token>.
 *
 * Client:
 *   whm_media_sync(host) - diff remote manifest against local media and
 *   pull what's missing or different, with .part resume.
 *
 * The sha256 manifest is CACHED: hashing tens of MB of MP3s per request
 * would be seconds of SD churn. Built lazily, invalidated on card events
 * via whm_http_media_dirty().
 */
#include <stdio.h>
#include <limits.h>                  /* (rc12) HTTP_ANY is INT_MAX */
#include "esp_attr.h"
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "cJSON.h"
#include "mbedtls/sha256.h"
#include "whm_board.h"
#include "settings.h"
#include "storage_test.h"
#include "mp3_player.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_image_format.h"
#include "http_svc.h"
#include "whm_media.h"
#include "whm_live_audio.h"
#include "sync.h"
#include "ui.h"
#include "wifi_tsf.h"
#include "esp_random.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

static const char *TAG = "whm_http";

static void url_enc(const char *in, char *out, size_t olen)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < olen; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' ||
            c == '_' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

/* a name as it arrives (0.74.2 review #13): still percent-encoded, so a
   valid 63-byte name can take 189 characters - the 96-byte buffers turned
   such names into 400s here and 404s for every pulling panel. A raw name
   that doesn't fit is refused, never truncated into another name. */
#define RAW_NAME 192
static void url_dec(char *s)
{
    char *w = s;
    while (*s) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) &&
            isxdigit((unsigned char)s[2])) {
            int hi = s[1] <= '9' ? s[1] - '0' : (s[1] | 32) - 'a' + 10;
            int lo = s[2] <= '9' ? s[2] - '0' : (s[2] | 32) - 'a' + 10;
            *w++ = (char)((hi << 4) | lo);
            s += 3;
        } else {
            *w++ = *s++;
        }
    }
    *w = 0;
}

static const char *host_clean(const char *host)
{
    while (*host == '@' || *host == ' ') host++;   /* fleet-@ habit */
    return host;
}

/* the manifest lists up to 64 files, .mp3 and .whm together (0.74.2: 24
   in 0.74.1 - with 24 tracks and three clips, three tracks never
   replicated, silently). More are logged, never silently cut. */
#define MEDIA_MAX 64
typedef struct {
    char name[64];
    long size;
    char sha[65];
} media_ent_t;

EXT_RAM_BSS_ATTR static media_ent_t s_ents[MEDIA_MAX];
static int s_ent_n = 0;
static bool s_dirty = true;
static httpd_handle_t s_srv = NULL;
static char s_dir[80];

void whm_http_media_dirty(void)
{
    s_dirty = true;
}

static const char *media_dir(void)
{
    struct stat st;
    snprintf(s_dir, sizeof(s_dir), "%s/media", WHM_SD_MOUNT);
    if (stat(s_dir, &st) == 0 && S_ISDIR(st.st_mode)) return s_dir;
    if (mkdir(s_dir, 0777) == 0) {
        ESP_LOGI(TAG, "created %s", s_dir);
        /* adopt strays: any .mp3 living at card root moves in */
        DIR *d = opendir(WHM_SD_MOUNT);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                const char *dot = strrchr(e->d_name, '.');
                if (!dot || strcasecmp(dot, ".mp3") != 0) continue;
                /* the two paths on the heap (0.74.2 review #9): media_dir
                   is on every console and httpd path that touches the
                   card, and these made it a 480 B frame */
                char *a = malloc(2 * 176);
                if (!a) break;
                char *b = a + 176;
                snprintf(a, 176, "%s/%.90s", WHM_SD_MOUNT, e->d_name);
                snprintf(b, 176, "%s/%.90s", s_dir, e->d_name);
                if (rename(a, b) == 0) {
                    ESP_LOGI(TAG, "migrated %s -> /media", e->d_name);
                }
                free(a);
            }
            closedir(d);
            whm_mp3_invalidate();
        }
        return s_dir;
    }
    ESP_LOGW(TAG, "mkdir %s failed - using card root", s_dir);
    snprintf(s_dir, sizeof(s_dir), "%s", WHM_SD_MOUNT);
    return s_dir;
}

static bool sha256_file(const char *path, char out[65])
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t *buf = malloc(8192);
    if (!buf) { fclose(f); return false; }
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    size_t n;
    while ((n = fread(buf, 1, 8192, f)) > 0) {
        mbedtls_sha256_update(&c, buf, n);
    }
    uint8_t d[32];
    mbedtls_sha256_finish(&c, d);
    mbedtls_sha256_free(&c);
    free(buf);
    fclose(f);
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
    out[64] = 0;
    return true;
}


/* ---- sidecar hash cache: /sdcard/.whmhash lines "sha|size|name" -
   first boot hashes once (30-50s for 5 tracks in the field); every
   boot after resolves instantly. Size+name keyed; edit a file and
   it re-hashes. */
static bool hc_get(const char *nm2, long sz2, char *sha_out)
{
    FILE *f = fopen("/sdcard/.whmhash", "r");
    if (!f) return false;
    char ln[200]; bool hit = false;
    while (fgets(ln, sizeof(ln), f)) {
        char *p1 = strchr(ln, '|'); if (!p1) continue;
        char *p2 = strchr(p1 + 1, '|'); if (!p2) continue;
        *p1 = 0; *p2 = 0;
        char *nl = strchr(p2 + 1, '\n'); if (nl) *nl = 0;
        if (atol(p1 + 1) == sz2 && strcmp(p2 + 1, nm2) == 0) {
            /* the LAST line wins (0.74.2): a new file's hash is appended,
               so it beats any stale line hc_drop could not remove */
            strlcpy(sha_out, ln, 65); hit = true;
        }
    }
    fclose(f);
    return hit;
}
static void hc_put(const char *nm2, long sz2, const char *sha_in)
{
    FILE *f = fopen("/sdcard/.whmhash", "a");
    if (!f) return;
    fprintf(f, "%s|%ld|%s\n", sha_in, sz2, nm2);
    fclose(f);
}
/* forget every cached hash of a name (0.74.2): a stored or pulled file
   replaces the old one, and a same-size replacement must not keep its
   hash - hc_get matches name and size only. Rewrites the sidecar without
   the name's lines. */
static void hc_drop(const char *nm2)
{
    static const char *const P = "/sdcard/.whmhash", *const T = "/sdcard/.whmhash.t";
    FILE *f = fopen(P, "r");
    if (!f) return;
    FILE *o = fopen(T, "w");
    if (!o) { fclose(f); return; }
    enum { HC_LN = 200 };
    char *ln = malloc(HC_LN);                /* off the 4 KB stacks */
    if (!ln) { fclose(f); fclose(o); unlink(T); return; }
    bool drop = false, ok = true;
    /* HC_LN, not sizeof(ln) - that is a pointer's 4 bytes: fgets read 3
       at a time and no name ever matched (0.74.2 review #6) */
    while (fgets(ln, HC_LN, f)) {
        const char *p1 = strchr(ln, '|');
        const char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
        size_t nl = p2 ? strcspn(p2 + 1, "\n") : 0;
        if (p2 && nl == strlen(nm2) && !memcmp(p2 + 1, nm2, nl)) {
            drop = true;
            continue;
        }
        if (fputs(ln, o) < 0) ok = false;
    }
    free(ln);
    fclose(f);
    if (fclose(o) != 0) ok = false;
    if (drop && ok) {
        unlink(P);
        if (rename(T, P) != 0) unlink(T);
    } else {
        unlink(T);
    }
}
static void manifest_build(void)
{
    if (!s_dirty) return;
    /* the path off the stack (0.74.2 review #9: a 624 B frame on the
       console's 'sync media' path) */
    char *path = malloc(160);
    if (!path) return;          /* the old list stands; built next time */
    s_ent_n = 0;
    const char *dir = media_dir();
    DIR *d = opendir(dir);
    if (!d) { s_dirty = false; free(path); return; }
    struct dirent *e;
    int over = 0;
    while ((e = readdir(d))) {
        const char *dot = strrchr(e->d_name, '.');
        if (!dot || (strcasecmp(dot, ".mp3") != 0 &&
                     strcasecmp(dot, ".whm") != 0)) continue;   /* 0.74.1 */
        if (strlen(e->d_name) >= 64) continue;
        snprintf(path, 160, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (s_ent_n >= MEDIA_MAX) { over++; continue; }
        media_ent_t *m = &s_ents[s_ent_n];
        memset(m, 0, sizeof(*m));
        strlcpy(m->name, e->d_name, sizeof(m->name));
        m->size = (long)st.st_size;
        if (hc_get(m->name, m->size, m->sha)) {
            /* sidecar hit: skip the 5-10s hash */
        } else {
            ESP_LOGI(TAG, "hashing %s (%ld bytes)...", m->name,
                     m->size);
            if (!sha256_file(path, m->sha)) m->sha[0] = 0;
            else hc_put(m->name, m->size, m->sha);
        }
        s_ent_n++;
    }
    closedir(d);
    free(path);
    s_dirty = false;
    ESP_LOGI(TAG, "manifest: %d file(s)", s_ent_n);
    if (over)
        printf("manifest: %d more media file(s) not listed (the manifest "
               "holds %d) - they do not replicate\n", over, MEDIA_MAX);
}

/* ---------------------------------------------------------- handlers */

#define S_(x) #x
#define S(x) S_(x)
/* The live-cast page. Screen share and camera exist only in a SECURE
   context (https, or http://localhost); a panel serves plain http, so the
   page says so and points at 'whmcast.py --serve', which serves this same
   page on localhost and forwards the frames here. Every refusal from the
   panel is shown, with its status and reason (0.74.1).
   (0.76.0-rc2) Its source is main/live_page.html - a source picked first,
   the crop and zoom chosen over it, then Start and Stop casting; the
   string below is written from it by tools/video/live_page_gen.py (edit
   the .html, run that; the gates check the two agree). */
static const char k_live_page[] =
"<!doctype html>\n"
"<meta charset=utf-8><meta name=viewport content=\"width=device-width,initial-scale=1\">\n"
"<title>WHM live</title>\n"
"<style>\n"
":root{color-scheme:dark;--bg:#111;--pn:#1b1b1b;--ln:#333;--fg:#e8e8e8;--dim:#8a8a8a;--ok:#6c6;--bad:#f66;--warn:#fb4;--acc:#4af}\n"
"*{box-sizing:border-box}\n"
"body{margin:0;padding:12px;font:14px/1.4 system-ui,sans-serif;background:var(--bg);color:var(--fg)}\n"
"h1{font-size:18px;margin:0 0 10px;display:flex;gap:10px;align-items:center;flex-wrap:wrap}\n"
"#pill{font-size:12px;padding:2px 10px;border-radius:10px;background:#333;color:var(--fg)}\n"
"section{background:var(--pn);border:1px solid var(--ln);border-radius:8px;padding:10px;margin:0 0 10px;max-width:760px}\n"
"h2{font-size:12px;text-transform:uppercase;letter-spacing:.06em;color:var(--dim);margin:0 0 8px}\n"
".row{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin:4px 0}\n"
"button,select,input{font:inherit;color:var(--fg);background:#262626;border:1px solid #444;border-radius:6px;padding:5px 10px}\n"
"button:hover:enabled{border-color:#666}\n"
"button:disabled{opacity:.4}\n"
"button.on{border-color:var(--acc);color:var(--acc)}\n"
"input[type=number]{width:5.5em}\n"
"input[type=range]{padding:0;border:0;background:none;flex:1;min-width:120px}\n"
"#go{font-size:16px;font-weight:600;padding:8px 22px;border-color:var(--ok);color:var(--ok)}\n"
"#go.stop{border-color:var(--bad);color:var(--bad)}\n"
"canvas{display:block;max-width:100%;background:#000;border-radius:4px}\n"
"#pv{touch-action:none;cursor:move}\n"
"#ov{width:100%;background:none}\n"
".note{color:var(--warn);font-size:13px}\n"
".dim{color:var(--dim);font-size:13px}\n"
"#er{color:var(--bad);font-size:13px;min-height:1.2em}\n"
"#it{width:17em;font-family:monospace}\n"
"label{display:inline-flex;gap:4px;align-items:center}\n"
".hide{display:none}\n"
".off{position:absolute;width:1px;height:1px;opacity:0;pointer-events:none}\n"
"</style>\n"
"<h1>WHM live <span id=host class=dim></span> <span id=pill>idle</span></h1>\n"
"<section>\n"
"<h2>1 &middot; Source</h2>\n"
"<div class=row>\n"
"<button id=bfb>Video or image file&hellip;</button><input type=file id=bf accept=\"video/*,image/*\" class=hide>\n"
"<button id=bs>Share screen</button>\n"
"<button id=bc>Camera</button><select id=cam class=hide></select>\n"
"</div>\n"
"<div id=dk class=\"row hide\"><span class=dim>or a film in <b id=dkn></b>, read by whmcast itself &ndash; one still downloading too</span>\n"
"<select id=dks style=\"max-width:420px\"></select><button id=dkp>Play it</button><button id=dkr title=\"list the folder again\">List again</button></div>\n"
"<div id=sc class=note></div>\n"
"<div id=fc class=\"row hide\">\n"
"<button id=pp>Pause</button><input type=range id=seek min=0 max=1000 value=0>\n"
"<span id=tm class=dim></span><label><input type=checkbox id=lp checked> loop</label>\n"
"</div>\n"
"<div id=fsn class=dim></div>\n"
"</section>\n"
"<section>\n"
"<h2>2 &middot; Panels</h2>\n"
"<div class=row>\n"
"<select id=pre>\n"
"<option value=64>1 panel &middot; 64&times;64</option>\n"
"<option value=128>2 panels &middot; 128&times;64</option>\n"
"<option value=192 selected>3 panels &middot; 192&times;64</option>\n"
"<option value=256>4 panels &middot; 256&times;64</option>\n"
"<option value=0>custom&hellip;</option>\n"
"</select>\n"
"<span id=cust class=hide>W <input id=iw type=number min=1 value=192> H <input id=ih type=number min=1 value=64></span>\n"
"<label>fps <input id=ifps type=number min=1 value=15></label>\n"
"</div>\n"
"<div class=dim>The fleet shows one frame across the strip: each panel its own 64 columns, left to right.</div>\n"
"<div class=row><span class=dim>picture</span>\n"
"<select id=enc><option value=jpeg selected>JPEG</option><option value=rle>lossless (RLE)</option></select>\n"
"<span id=qr><span class=dim>quality</span> <input type=range id=q min=50 max=100 value=90 style=\"max-width:220px\"> <span id=qv>90</span></span>\n"
"</div>\n"
"<div class=dim id=en></div>\n"
"<div class=row><span class=dim>sound</span>\n"
"<label><input type=checkbox id=sp checked> on the panels</label>\n"
"<label><input type=checkbox id=sh checked> here, in step with them</label>\n"
"<select id=sbr><option value=128000 selected>Opus 128 kbps</option><option value=160000>Opus 160 kbps</option></select>\n"
"<label><input type=checkbox id=mic> the camera's microphone</label>\n"
"<label title=\"each panel its own mix by its place in the strip: the left end the left channel, the right end the right, the middle both\"><input type=checkbox id=spx> stereo across the panels</label>\n"
"</div>\n"
"<div class=row><span class=dim>volume</span><input type=range id=svol min=0 max=100 value=100 style=\"max-width:220px\"> <span id=svolv>100</span>\n"
"<span class=dim>the cast's sound, on the panels and here</span></div>\n"
"<div class=row><span class=dim>panel speakers: max</span> <b id=hv>&ndash;</b>\n"
"<input id=hvi type=number min=0 max=100 step=1 style=\"width:5em\" title=\"0-100\">\n"
"<button id=hvs>Set</button>\n"
"<span class=dim id=hvn>the panels' own saved level, the ceiling &middot; the volume slider works under it</span></div>\n"
"<div class=row id=shr><span class=dim>here: earlier</span><input type=range id=sof min=-400 max=400 value=0 style=\"max-width:220px\"><span class=dim>later</span>\n"
"<span id=sofv class=dim>0 ms</span></div>\n"
"<div class=dim id=sn></div>\n"
"</section>\n"
"<section>\n"
"<h2>3 &middot; Crop and zoom</h2>\n"
"<canvas id=pv width=640 height=360></canvas>\n"
"<div class=row>\n"
"<span class=dim>zoom</span><input type=range id=z min=0 max=1000 value=0>\n"
"<button id=bfill title=\"the frame filled, the edges cut\">Fill</button>\n"
"<button id=bfit title=\"the whole picture, black bars\">Fit</button>\n"
"<button id=bctr>Center</button>\n"
"</div>\n"
"<div class=dim>Drag the box to move it, its corner to size it; the wheel or a pinch zooms. <span id=cr></span></div>\n"
"</section>\n"
"<section>\n"
"<h2>4 &middot; What the panels show</h2>\n"
"<canvas id=ov width=192 height=64></canvas>\n"
"<div class=row style=\"margin-top:8px\">\n"
"<button id=go disabled>Start casting</button>\n"
"<span id=st class=dim>pick a source</span>\n"
"</div>\n"
"<div id=er></div>\n"
"<div class=row><span class=dim>write token</span>\n"
"<input id=it placeholder=\"'http token' on a panel\" autocomplete=off spellcheck=false>\n"
"<span class=dim>kept in this browser &middot; USB or ssh: <code>http token</code> &middot; whmcast --serve adds it</span></div>\n"
"</section>\n"
"<video id=v muted playsinline class=off></video><img id=im class=off alt=\"\">\n"
"<canvas id=fc2 class=hide></canvas>\n"
"<script id=encsrc type=text/x-whm-shared>\n"
"\"use strict\";\n"
"const ZZ=[0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,\n"
"35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63];\n"
"const QL=[16,11,10,16,24,40,51,61,12,12,14,19,26,58,60,55,14,13,16,24,40,57,69,56,14,17,22,29,51,87,80,62,\n"
"18,22,37,56,68,109,103,77,24,35,55,64,81,104,113,92,49,64,78,87,103,121,120,101,72,92,95,98,112,100,103,99];\n"
"const QC=[17,18,24,47,99,99,99,99,18,21,26,66,99,99,99,99,24,26,56,99,99,99,99,99,47,66,99,99,99,99,99,99].concat(Array(32).fill(99));\n"
"const hx=s=>s.match(/../g).map(x=>parseInt(x,16)),V12=[0,1,2,3,4,5,6,7,8,9,10,11];\n"
"const HT=[[[0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0],V12],\n"
"[[0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,125],hx('01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718191a25262728292a3435363738393a434445464748494a535455565758595a636465666768696a737475767778797a838485868788898a92939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae1e2e3e4e5e6e7e8e9eaf1f2f3f4f5f6f7f8f9fa')],\n"
"[[0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0],V12],\n"
"[[0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,119],hx('000102031104052131061241510761711322328108144291a1b1c109233352f0156272d10a162434e125f11718191a262728292a35363738393a434445464748494a535455565758595a636465666768696a737475767778797a82838485868788898a92939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae2e3e4e5e6e7e8e9eaf2f3f4f5f6f7f8f9fa')]];\n"
"const HC=HT.map(([b,v])=>{const c=new Uint16Array(256),l=new Uint8Array(256);let code=0,k=0;   // jpeg_make_c_derived_tbl\n"
"for(let n=1;n<=16;n++){for(let i=0;i<b[n-1];i++,k++){c[v[k]]=code;l[v[k]]=n;code++}code<<=1}return[c,l]});\n"
"function qtab(q,base){q=q<=0?1:q>100?100:q;const s=q<50?Math.floor(5000/q):200-q*2;   // jpeg_set_quality\n"
"return base.map(b=>{const t=Math.floor((b*s+50)/100);return t<=0?1:t>255?255:t})}\n"
"function recip(q){const R=[],C=[],S=[];for(let i=0;i<64;i++){const d=q[i]<<3;let r=16+31-Math.clz32(d);   // compute_reciprocal\n"
"let fq=Math.floor(2**r/d),c=d>>>1;const fr=2**r%d;if(fr===0){fq>>>=1;r--}else if(fr<=d>>>1)c++;else fq++;\n"
"R.push(fq);C.push(c);S.push(r)}return[R,C,S]}\n"
"function fdct(d){for(let pass=0;pass<2;pass++)for(let c=0;c<8;c++){const o=pass?c:c*8,s=pass?8:1;   // jpeg_fdct_islow\n"
"const t0=d[o]+d[o+7*s],t7=d[o]-d[o+7*s],t1=d[o+s]+d[o+6*s],t6=d[o+s]-d[o+6*s];\n"
"const t2=d[o+2*s]+d[o+5*s],t5=d[o+2*s]-d[o+5*s],t3=d[o+3*s]+d[o+4*s],t4=d[o+3*s]-d[o+4*s];\n"
"const t10=t0+t3,t13=t0-t3,t11=t1+t2,t12=t1-t2,z=(t12+t13)*4433;\n"
"if(!pass){d[o]=(t10+t11)<<2;d[o+4*s]=(t10-t11)<<2;d[o+2*s]=(z+t13*6270+1024)>>11;d[o+6*s]=(z+t12*-15137+1024)>>11}\n"
"else{d[o]=(t10+t11+2)>>2;d[o+4*s]=(t10-t11+2)>>2;d[o+2*s]=(z+t13*6270+16384)>>15;d[o+6*s]=(z+t12*-15137+16384)>>15}\n"
"const z5=(t4+t6+t5+t7)*9633,z1=(t4+t7)*-7373,z2=(t5+t6)*-20995,z3=(t4+t6)*-16069+z5,z4=(t5+t7)*-3196+z5;\n"
"const sh=pass?15:11,rd=1<<(sh-1);\n"
"d[o+7*s]=(t4*2446+z1+z3+rd)>>sh;d[o+5*s]=(t5*16819+z2+z4+rd)>>sh;\n"
"d[o+3*s]=(t6*25172+z2+z3+rd)>>sh;d[o+s]=(t7*12299+z1+z4+rd)>>sh}}\n"
"const QK={};   // (rc4) a quality's tables, once\n"
"function qk(q){if(!QK[q]){const ql=qtab(q,QL),qc=qtab(q,QC);QK[q]=[ql,qc,[recip(ql),recip(qc)]]}return QK[q]}\n"
"function jpegEnc(d,w,h,q,cap){const[ql,qc,D]=qk(q);\n"
"let o=new Uint8Array(8192),n=0,acc=0,nb=0;\n"
"const p8=v=>{if(n>=o.length){const x=new Uint8Array(o.length*2);x.set(o);o=x}o[n++]=v&255},p16=v=>{p8(v>>8);p8(v)};\n"
"const bits=(code,size)=>{acc=(acc<<size)|(code&((1<<size)-1));nb+=size;   // emit_bits: whole bytes, 0xFF stuffed\n"
"while(nb>=8){nb-=8;const c=(acc>>nb)&255;p8(c);if(c===255)p8(0)}acc&=(1<<nb)-1};\n"
"p16(0xFFD8);[0xFF,0xE0,0,16,74,70,73,70,0,1,1,0,0,1,0,1,0,0].forEach(p8);\n"
"for(const[id,t]of[[0,ql],[1,qc]]){p16(0xFFDB);p16(67);p8(id);for(let i=0;i<64;i++)p8(t[ZZ[i]])}\n"
"p16(0xFFC0);p16(17);p8(8);p16(h);p16(w);p8(3);for(let c=0;c<3;c++){p8(c+1);p8(0x11);p8(c?1:0)}\n"
"[0x00,0x10,0x01,0x11].forEach((cid,k)=>{const[b,v]=HT[k];let m=0;for(const x of b)m+=x;\n"
"p16(0xFFC4);p16(19+m);p8(cid);b.forEach(p8);for(let i=0;i<m;i++)p8(v[i])});\n"
"p16(0xFFDA);p16(12);[3,1,0,2,0x11,3,0x11,0,63,0].forEach(p8);\n"
"const last=[0,0,0],B=[new Int32Array(64),new Int32Array(64),new Int32Array(64)],Q=new Int32Array(64);\n"
"const nbits=v=>32-Math.clz32(v);\n"
"for(let by=0;by<h;by+=8)for(let bx=0;bx<w;bx+=8){\n"
"for(let y=0;y<8;y++){const sy=by+y<h?by+y:h-1;for(let x=0;x<8;x++){const sx=bx+x<w?bx+x:w-1,i=(sy*w+sx)*4;\n"
"const r=d[i],g=d[i+1],b=d[i+2];   // rgb_ycc_convert, SCALEBITS 16\n"
"B[0][y*8+x]=((19595*r+38470*g+7471*b+32768)>>16)-128;\n"
"B[1][y*8+x]=((-11059*r-21709*g+32768*b+8421375)>>16)-128;\n"
"B[2][y*8+x]=((32768*r-27439*g-5329*b+8421375)>>16)-128}}\n"
"for(let c=0;c<3;c++){fdct(B[c]);const[R,C,S]=D[c?1:0];\n"
"for(let i=0;i<64;i++){const v=B[c][i];Q[i]=v<0?-(((-v+C[i])*R[i])>>>S[i]):((v+C[i])*R[i])>>>S[i]}   // quantize\n"
"const[dc,dl]=HC[c?2:0],[ac,al]=HC[c?3:1];   // encode_one_block\n"
"let t=Q[0]-last[c],t2=t;last[c]=Q[0];if(t<0){t=-t;t2--}let k=nbits(t);bits(dc[k],dl[k]);if(k)bits(t2&((1<<k)-1),k);\n"
"let r=0;for(let j=1;j<64;j++){t=Q[ZZ[j]];if(!t){r++;continue}while(r>15){bits(ac[0xF0],al[0xF0]);r-=16}\n"
"t2=t;if(t<0){t=-t;t2--}k=nbits(t);const sy=(r<<4)+k;bits(ac[sy],al[sy]);bits(t2&((1<<k)-1),k);r=0}\n"
"if(r>0)bits(ac[0],al[0])}\n"
"if(cap&&n>cap)return null}\n"
"if(nb)bits(0x7F,8-nb);p16(0xFFD9);\n"
"return cap&&n>cap?null:o.slice(0,n)}\n"
"function rle(d,w,h){const o=[];for(let y=0;y<h;y++){let x=0;while(x<w){\n"
"const i=(y*w+x)*4,r=d[i],g=d[i+1],b=d[i+2];let n=1;\n"
"while(x+n<w&&n<255){const j=i+n*4;if(d[j]!==r||d[j+1]!==g||d[j+2]!==b)break;n++}\n"
"o.push(n,r,g,b);x+=n}}return new Uint8Array(o)}\n"
"function rects(W,H,cx,cy,cw,w,h){const a=w/h,x0=cx-cw/2,y0=cy-cw/a/2,ch=cw/a;\n"
"const ix=Math.max(0,x0),iy=Math.max(0,y0),ix1=Math.min(W,x0+cw),iy1=Math.min(H,y0+ch);\n"
"if(!(ix1>ix&&iy1>iy))return null;\n"
"return{sx:ix,sy:iy,sw:ix1-ix,sh:iy1-iy,dx:(ix-x0)*w/cw,dy:(iy-y0)*h/ch,dw:(ix1-ix)*w/cw,dh:(iy1-iy)*h/ch}}\n"
"</script>\n"
"<script id=wsrc type=text/x-whm-worker>\n"
"\"use strict\";\n"
"let C={},run=false,T0=0,k=0,vR=null,vF=null,vT=0,grabWait=null,nok=0,nbad=0,hist=[],rttMin=1e9,lats=[],TM=[0,0,0];\n"
"const now=()=>performance.timeOrigin+performance.now();\n"
"const say=(m,tr)=>postMessage(m,tr||[]);\n"
"const OC=new OffscreenCanvas(1,1),ox=OC.getContext('2d',{willReadFrequently:true});\n"
"function hdrs(){return C.tok?{'Authorization':'Bearer '+C.tok}:{}}\n"
"async function post(path,body){const ac=new AbortController(),tm=setTimeout(()=>ac.abort(),5000);\n"
"const t0=now();try{const r=await fetch(C.origin+path,{method:'POST',body,headers:hdrs(),signal:ac.signal});\n"
"const t=(await r.text()).trim(),t1=now();if(r.ok&&t1-t0<rttMin)rttMin=t1-t0;return{st:r.status,ok:r.ok,t,t1}}\n"
"finally{clearTimeout(tm)}}\n"
"function noteLat(t,t1,tcap){const m=t.match(/due \\+(-?\\d+) ms/);if(!m)return;\n"
"lats.push(t1-Math.min(rttMin,200)/2+(+m[1])-tcap);if(lats.length>9)lats.shift();\n"
"const s=[...lats].sort((a,b)=>a-b);say({t:'lat',ms:s[s.length>>1]})}\n"
"async function lane(){C.ss=null;C.spr=[];\n"
"try{const r=await fetch(C.origin+'/stream/lane',{headers:hdrs()});if(!r.ok)throw 0;   // whole frames, and said\n"
"const j=await r.json(),w=C.w;C.spr=Array.isArray(j.spread)?j.spread:[];   // (rc14) the strips to mix for\n"
"if(j.direct&&j.strips&&j.strips.length&&j.ingest!==null&&64*j.ingest<w)C.ss=j.strips.filter(i=>64*i<w)}catch(x){}\n"
"say({t:'lane',ss:C.ss,spr:C.spr})}\n"
"function crop(d,w,h,x,sw){const c=new Uint8ClampedArray(sw*h*4);\n"
"for(let y=0;y<h;y++)c.set(d.subarray((y*w+x)*4,(y*w+x+sw)*4),y*sw*4);return c}\n"
"function strips(d,w,h,ss){const parts=[];let tot=0;\n"
"for(const i of ss){const x=64*i,sw=Math.min(64,w-x),c=crop(d,w,h,x,sw);\n"
"let j=C.enc==='jpeg'?jpegEnc(c,sw,h,C.q,sw*h*4+C.jslack):null;const b=j||rle(c,sw,h);\n"
"const hd=new Uint8Array(9),dv=new DataView(hd.buffer);dv.setUint16(0,x,true);dv.setUint16(2,sw,true);\n"
"hd[4]=j?1:0;dv.setUint32(5,b.length,true);parts.push(hd,b);tot+=9+b.length}\n"
"const o=new Uint8Array(tot);let n=0;for(const p of parts){o.set(p,n);n+=p.length}return o}\n"
"async function grab(){const{w,h}=C;\n"
"if(vR){if(!vF)return null;const r=rects(vF.displayWidth,vF.displayHeight,C.cx,C.cy,C.cw,w,h),tc=vT;\n"
"if(!r)return{bmp:null,tcap:tc};\n"
"const f=vF.clone();   // pull() may close vF while the bitmap is made: this one is ours\n"
"try{const b=await createImageBitmap(f,Math.round(r.sx),Math.round(r.sy),Math.max(1,Math.round(r.sw)),Math.max(1,Math.round(r.sh)),\n"
"{resizeWidth:Math.max(1,Math.round(r.dw)),resizeHeight:Math.max(1,Math.round(r.dh)),resizeQuality:'high'});\n"
"return{bmp:b,dx:r.dx,dy:r.dy,tcap:tc}}finally{f.close()}}\n"
"return await new Promise(res=>{grabWait=res;say({t:'grab'})})}\n"
"async function pull(rd){for(;;){let x;try{x=await rd.read()}catch(e){break}if(x.done)break;\n"
"if(vF)vF.close();vF=x.value;vT=now()}}\n"
"async function vloop(){if(!run)return;\n"
"const f=C.fps,w=C.w,h=C.h;\n"
"const tg=now();let g=null;try{g=await grab()}catch(e){say({t:'err',text:'frame: '+e})}\n"
"const te=now();\n"
"if(run&&g&&(g.bmp||g.rgba)){\n"
"if(OC.width!==w||OC.height!==h){OC.width=w;OC.height=h}\n"
"let d;if(g.rgba)d=new Uint8ClampedArray(g.rgba);\n"
"else{ox.fillStyle='#000';ox.fillRect(0,0,w,h);ox.drawImage(g.bmp,Math.round(g.dx),Math.round(g.dy));g.bmp.close();\n"
"d=ox.getImageData(0,0,w,h).data}\n"
"const pts=Math.max(0,Math.round(g.tcap-T0));let e=C.enc,body,path;\n"
"if(C.ss){body=strips(d,w,h,C.ss);path=`/stream/strips?h=${h}&pts=${pts}`}   // (rc8)\n"
"else{body=e==='jpeg'?jpegEnc(d,w,h,C.q,w*h*4+C.jslack):null;\n"
"if(!body){e='rle';body=rle(d,w,h)}path=`/stream/frame?w=${w}&h=${h}&pts=${pts}&e=${e}`}\n"
"const tp=now();\n"
"say({t:'px',d:d.buffer,w,h},[d.buffer]);\n"
"try{const r=await post(path,body);\n"
"if(r.st===409&&C.ss&&r.t.startsWith('whole frames')){C.ss=null;say({t:'lane',ss:null,text:r.t})}else\n"
"if(r.ok){nok++;hist.push(now());while(hist.length&&hist[0]<now()-2000)hist.shift();\n"
"const ms=[te-tg,tp-te,r.t1-tp];for(let i=0;i<3;i++)TM[i]=TM[i]?TM[i]*.9+ms[i]*.1:ms[i];   // the frame's time, smoothed\n"
"say({t:'ok',n:nok,fps:hist.length/2,kb:body.length/1024,e,text:r.t,tm:TM});if(!C.sp)noteLat(r.t,r.t1,g.tcap)}\n"
"else{nbad++;say({t:'ref',n:nbad,st:r.st,text:r.t});if(r.st===401||r.st===400||r.st===413){stopAll('REFUSED HTTP '+r.st+': '+r.t);return}}}\n"
"catch(x){nbad++;say({t:'ref',n:nbad,st:0,text:'error: '+x})}}\n"
"if(!run)return;\n"
"k++;const t=now();let due=T0+k*1000/f;\n"
"if(due<t){k=Math.ceil((t-T0)*f/1000);due=T0+k*1000/f}\n"
"setTimeout(vloop,Math.max(0,due-t))}\n"
"let A=null,laneP=null;\n"
"function aStart(port,rate){aStop();\n"
"const a=A={port,rate,F0:-1,E:[],busy:false,sid:(Math.random()*4294967296)>>>0,offs:[],ok:0,late:0,bad:0,last:''};\n"
"(laneP||Promise.resolve()).then(()=>{if(A!==a)return;\n"
"const sp=C.spx&&C.spr&&C.spr.length>=2?C.spr:null,n=sp?sp.length:1;\n"
"for(let r=0;r<n;r++){const p=sp?2*r/(n-1)-1:0,e={x:sp?sp[r]:null,ga:(1-p)/2,gb:(1+p)/2,q:[],n:0,skip:312,enc:null};\n"
"e.enc=new AudioEncoder({output:(ch,meta)=>aOut(e,ch,meta),error:x=>{A&&(A.last='the encoder: '+x);aSay()}});a.E.push(e)}\n"
"const cfg={codec:'opus',sampleRate:rate,numberOfChannels:sp?1:2,bitrate:sp?96000:C.sbr,opus:{frameDuration:20000,complexity:10,application:'audio'}};\n"
"AudioEncoder.isConfigSupported(cfg).then(s=>{if(A!==a)return;if(!s.supported){a.last='this browser has no Opus encoder at '+rate+' Hz';aSay();return}\n"
"for(const e of a.E)e.enc.configure(cfg);port.onmessage=e=>aIn(e.data);aSay()}).catch(x=>{A&&(A.last=''+x);aSay()})})}\n"
"function aStop(){if(!A)return;try{A.port.onmessage=null;A.port.close()}catch(e){}for(const e of A.E)try{e.enc.close()}catch(x){}A=null}\n"
"function aClk(ct,pa){if(!A)return;A.offs.push(pa-ct*1000);if(A.offs.length>8)A.offs.shift()}\n"
"const aOff=()=>Math.min(...A.offs);\n"
"function aIn(m){if(!A||!A.E.length||A.E[0].enc.state!=='configured'||!run)return;\n"
"if(A.F0<0)A.F0=m.f;const n=m.L.length,ts=Math.round((m.f-A.F0)/A.rate*1e6);\n"
"for(const e of A.E){let d,nc=2;\n"
"if(e.x===null){d=new Float32Array(n*2);d.set(m.L,0);d.set(m.R,n)}\n"
"else{nc=1;d=new Float32Array(n);const ga=e.ga,gb=e.gb,L=m.L,R=m.R;for(let k=0;k<n;k++)d[k]=ga*L[k]+gb*R[k]}\n"
"e.enc.encode(new AudioData({format:'f32-planar',sampleRate:A.rate,numberOfFrames:n,numberOfChannels:nc,timestamp:ts,data:d}))}}\n"
"function aOut(e,ch,meta){if(!A)return;const ds=meta&&meta.decoderConfig&&meta.decoderConfig.description;\n"
"if(ds){const v=new Uint8Array(ds.buffer||ds,ds.byteOffset||0);if(v.length>=12&&v[0]===79&&v[4]===72)e.skip=v[10]|v[11]<<8}\n"
"const b=new Uint8Array(ch.byteLength);ch.copyTo(b);\n"
"e.q.push({i:e.n++,ts:ch.timestamp,b});aSend()}\n"
"function aFit(q){let d=1,o=0,k=0;for(const p of q){const l=2+p.b.length;\n"
"if(o+l>1400&&o>0){if(d===2)break;d++;o=0}o+=l;k++;if(k===10)break}return k}\n"
"function aBody(take){let len=0;for(const p of take)len+=2+p.b.length;\n"
"const body=new Uint8Array(len);let o=0;for(const p of take){body[o]=p.b.length&255;body[o+1]=p.b.length>>8;body.set(p.b,o+2);o+=2+p.b.length}return body}\n"
"async function aSend(){if(!A||A.busy||!A.offs.length||!C.sp||!A.E.length)return;\n"
"const a=A,E=a.E,sp=E[0].x!==null,have=Math.min(...E.map(e=>e.q.length));\n"
"if(have>60)for(const e of E)e.q.splice(0,have-60);   // over 1.2 s behind: late anyway\n"
"let fit;\n"
"if(sp){if(have<10)return;fit=10}\n"
"else{fit=aFit(E[0].q);if(fit<10&&E[0].q.length<=fit)return}   // the two datagrams not full yet\n"
"const takes=E.map(e=>e.q.splice(0,fit)),t0=takes[0][0],n=fit;\n"
"const tcap=a.F0/a.rate*1000+t0.ts/1000+aOff();   // the first sample's capture instant (absolute ms)\n"
"const pts=Math.round((tcap-T0)*1000);if(pts<0){aSay();return}\n"
"a.busy=true;\n"
"try{const rs=await Promise.all(E.map((e,k)=>post(`/stream/audio?sid=${a.sid}&s=${t0.i*960}&pts=${pts}&n=${n}&skip=${e.skip}`\n"
"+(sp?'&x='+e.x:''),aBody(takes[k]))));\n"
"const r=rs.find(x=>!x.ok)||rs[0];\n"
"if(r.ok){a.ok++;a.last=r.t;noteLat(r.t,r.t1,tcap)}\n"
"else{a.bad++;if(/late/.test(r.t))a.late++;a.last='REFUSED HTTP '+r.st+': '+r.t;\n"
"if(r.st===401||r.st===400||r.st===404||r.st===413){C.sp=false;say({t:'snoff',why:r.st===404?\n"
"'this panel\\'s firmware takes no sound (0.76.0-rc4 and later do)':a.last})}}}\n"
"catch(x){a.bad++;a.last='error: '+x}\n"
"a.busy=false;aSay();if(A===a)aSend()}\n"
"function aSay(){if(A)say({t:'snd',ok:A.ok,bad:A.bad,late:A.late,last:A.last,q:A.E.length?A.E[0].q.length:0,spread:A.E.length&&A.E[0].x!==null?A.E.length:0})}\n"
"function stopAll(why){run=false;if(vR){vR.cancel().catch(()=>{});vR=null}if(vF){vF.close();vF=null}aStop();say({t:'stopped',why})}\n"
"onmessage=e=>{const m=e.data;\n"
"if(m.t==='cfg'){Object.assign(C,m.c);return}\n"
"if(m.t==='start'){run=true;T0=m.t0;k=0;nok=0;nbad=0;hist=[];lats=[];laneP=lane();laneP.then(()=>{if(run)vloop()});return}\n"
"if(m.t==='stop'){stopAll('');return}\n"
"if(m.t==='vstream'){if(vR)vR.cancel().catch(()=>{});vR=m.readable.getReader();pull(vR);return}\n"
"if(m.t==='vnone'){if(vR){vR.cancel().catch(()=>{});vR=null}if(vF){vF.close();vF=null}return}\n"
"if(m.t==='frame'){const f=grabWait;grabWait=null;if(f)f(m.g);return}\n"
"if(m.t==='aport'){aStart(m.port,m.rate);return}\n"
"if(m.t==='astop'){aStop();return}\n"
"if(m.t==='clk'){aClk(m.ct,m.pa);return}};\n"
"</script>\n"
"<script id=wksrc type=text/x-whm-worklet>\n"
"class Tap extends AudioWorkletProcessor{constructor(){super();this.p=null;this.n=0;this.L=new Float32Array(960);this.R=new Float32Array(960);this.f=0;\n"
"this.port.onmessage=e=>{this.p=e.data.port}}\n"
"process(ins){const i=ins[0];if(!this.p||!i||!i.length)return true;const l=i[0],r=i[1]||i[0],m=l.length;\n"
"for(let k=0;k<m;k++){if(!this.n)this.f=currentFrame+k;this.L[this.n]=l[k];this.R[this.n]=r[k];\n"
"if(++this.n===960){this.p.postMessage({f:this.f,L:this.L,R:this.R},[this.L.buffer,this.R.buffer]);\n"
"this.L=new Float32Array(960);this.R=new Float32Array(960);this.n=0}}return true}}\n"
"registerProcessor('whm-tap',Tap);\n"
"</script>\n"
"<script>\n"
"\"use strict\";\n"
"const MAXW=" S(WHM_MEDIA_MAX_W) ",MAXH=" S(WHM_MEDIA_MAX_H) ",MAXFPS=" S(WHM_LIVE_MAX_FPS) ",JSLACK=" S(WHM_LIVE_JPEG_SLACK) ",PW=64;\n"
"const $=i=>document.getElementById(i);\n"
"const{jpegEnc,rle,rects}=new Function($('encsrc').textContent+';return{jpegEnc,rle,rects}')();   // here too: the preview, the tests\n"
"const V=$('v'),IM=$('im'),PV=$('pv'),OV=$('ov'),FC=$('fc2');\n"
"const pvx=PV.getContext('2d'),ovx=OV.getContext('2d'),fcx=FC.getContext('2d',{willReadFrequently:true});\n"
"fcx.imageSmoothingEnabled=true;fcx.imageSmoothingQuality='high';   // the source scaled down well\n"
"$('host').textContent=location.host;\n"
"$('iw').max=MAXW;$('ih').max=MAXH;$('ifps').max=MAXFPS;\n"
"const W=new Worker(URL.createObjectURL(new Blob([$('encsrc').textContent,'\\n',$('wsrc').textContent],{type:'text/javascript'})));\n"
"let tok='';\n"
"function rt(){const m=location.hash.match(/t=([0-9a-fA-F]{24})/);\n"
"if(m){tok=m[1];history.replaceState(null,'',location.pathname);try{localStorage.setItem('whm_tok',tok)}catch(e){}}\n"
"else{try{tok=tok||localStorage.getItem('whm_tok')||''}catch(e){}}\n"
"$('it').value=tok;cfg();hvAsk()}\n"
"$('it').onchange=()=>{tok=$('it').value.trim();try{localStorage.setItem('whm_tok',tok)}catch(e){};cfg();hvAsk()};\n"
"function pill(t,c){const p=$('pill');p.textContent=t;p.style.background=c}\n"
"function st(t,c){$('st').textContent=t;$('st').style.color=c||''}\n"
"function sn(t){$('sn').textContent=t}\n"
"const cl=(v,a,b,d)=>{v=Math.round(+v);return isNaN(v)?d:v<a?a:v>b?b:v};\n"
"let src=null,kind='',stream=null;\n"
"const md=navigator.mediaDevices;\n"
"if(!window.isSecureContext||!md||!md.getUserMedia){\n"
"$('bs').disabled=$('bc').disabled=true;\n"
"$('sc').textContent='Share screen and Camera need a secure context (https:// or http://localhost); this page is '\n"
"+location.origin+'. On your computer run: python3 tools/whmcast.py --host '+location.hostname\n"
"+' --serve 8090 - then open http://localhost:8090/live. A video or image file works here.'}\n"
"const SND=window.isSecureContext&&'AudioEncoder' in window&&'AudioWorkletNode' in window;\n"
"if(!SND){for(const i of['sp','sh','sbr','mic','sof','svol'])$(i).disabled=true;$('sp').checked=$('sh').checked=false;\n"
"sn('Sound needs a secure page (the browser\\'s Opus encoder and AudioWorklet): on your computer run '\n"
"+'whmcast.py --serve and open http://localhost:<port>/live. The picture works here.')}\n"
"function sw(){return kind==='img'?IM.naturalWidth:V.videoWidth}\n"
"function sh(){return kind==='img'?IM.naturalHeight:V.videoHeight}\n"
"function endStream(){if(stream){stream.getTracks().forEach(t=>t.stop());stream=null}}\n"
"function ready(k){kind=k;src=k==='img'?IM:V;$('go').disabled=false;\n"
"$('fc').classList.toggle('hide',k!=='file');fitNew=true;\n"
"if(!run){pill('preview','#246');st('ready - set the crop, then Start casting')}else{wire();soundStop();soundStart()}\n"
"if(SND&&(k==='screen'||k==='cam')&&!(stream&&stream.getAudioTracks().length))\n"
"sn(k==='screen'?'This share has no sound: in the picker, choose a tab and tick its audio (Chrome shares a tab\\'s sound; '\n"
"+'a window\\'s or the whole screen\\'s only on Windows and ChromeOS).':'No sound: tick \"the camera\\'s microphone\", then Camera.');\n"
"else if(SND)sn('')}\n"
"$('bfb').onclick=()=>$('bf').click();\n"
"$('bf').onchange=async e=>{const f=e.target.files[0];if(!f)return;endStream();e.target.value='';lendStop();fsn('');\n"
"const u=URL.createObjectURL(f);\n"
"if(f.type.startsWith('image/')){V.removeAttribute('src');V.srcObject=null;\n"
"IM.onload=()=>ready('img');IM.src=u;return}\n"
"V.srcObject=null;const pr=SND?await probe(f):null;   // (rc5) what its sound is, where whmcast can say\n"
"if(pr&&pr.convert&&conv){V.loop=false;V.onloadeddata=()=>{V.onloadeddata=null;ready('file')};convSrc(0);\n"
"const a=pr.audio[pr.a]||{};fsn('This file\\'s sound is '+(a.codec||'?').toUpperCase()+(a.ch?' ('+a.ch+' channels)':'')\n"
"+', which this browser cannot decode: whmcast converts it on this computer as it plays (the picture as it is, the sound '\n"
"+pr.to+'). Seeking restarts the conversion.');return}\n"
"noSnd=pr&&pr.ok&&!pr.audio.length?2:0;if(noSnd)fsn('This file has no sound.');\n"
"V.src=u;V.loop=$('lp').checked;V.onloadeddata=()=>ready('file');V.play().catch(()=>{})};\n"
"let conv=null,hello=null,noSnd=0,seekT=0,seeking=false;\n"
"function fsn(t){$('fsn').textContent=t}\n"
"async function mediaHello(){if(hello===null){try{const r=await fetch('/media/hello');hello=r.ok?await r.json():false}\n"
"catch(e){hello=false}}return hello}\n"
"function lendStop(){if(conv){const id=conv.id;conv=null;fetch('/media/close?id='+id,{method:'POST'}).catch(()=>{})}}\n"
"async function lend(c){while(conv===c){let j;    // whmcast's reads, answered in turn (one connection)\n"
"try{j=await(await fetch('/media/need?id='+c.id)).json()}catch(e){await new Promise(r=>setTimeout(r,500));continue}\n"
"if(j.end){if(conv===c){conv=null;fsn('whmcast closed this file (idle, or whmcast ended): pick it again.')}return}\n"
"for(const q of j.q||[]){if(conv!==c)return;\n"
"try{await fetch('/media/give?id='+c.id+'&q='+q.q,{method:'POST',body:c.f.slice(q.off,q.off+q.len)})}catch(e){}}}}\n"
"async function probe(f){const h=await mediaHello();if(!h||!h.ffmpeg)return null;\n"
"try{const r=await fetch('/media/open',{method:'POST',headers:{'Content-Type':'application/json'},\n"
"body:JSON.stringify({size:f.size,name:f.name})});if(!r.ok)return null;\n"
"const c={id:(await r.json()).id,f};conv=c;lend(c);\n"
"const p=await(await fetch('/media/probe?id='+c.id)).json();\n"
"if(conv!==c)return null;if(!p.ok||!p.convert)lendStop();else c.p=p;return p}catch(e){lendStop();return null}}\n"
"async function diskList(){const h=await mediaHello();if(!h||!h.dir)return;\n"
"$('dk').classList.remove('hide');$('dkn').textContent=h.dir;\n"
"try{const j=await(await fetch('/media/dir')).json(),sel=$('dks'),was=sel.value;sel.innerHTML='';\n"
"for(const f of j.files||[]){const o=new Option(f.name+' \\u00b7 '+(f.size/1048576).toFixed(0)+' MB'+(f.growing?' \\u00b7 downloading':''),f.name);sel.add(o)}\n"
"if(was)sel.value=was;if(!sel.options.length)sel.add(new Option('no films there',''))}catch(e){}}\n"
"$('dkr').onclick=diskList;\n"
"$('dkp').onclick=async()=>{const name=$('dks').value;if(!name)return;endStream();lendStop();fsn('whmcast opens it...');\n"
"V.srcObject=null;noSnd=0;\n"
"try{const r=await fetch('/media/open',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({disk:name})});\n"
"if(!r.ok){fsn('whmcast does not open it: '+(await r.text()).slice(0,120));return}\n"
"const c={id:(await r.json()).id,disk:true,have:null};conv=c;\n"
"const p=await(await fetch('/media/probe?id='+c.id)).json();if(conv!==c)return;\n"
"if(!p.ok){lendStop();fsn('whmcast cannot read this file yet'+(p.why?': '+p.why:'')+' - an MP4 with its index at the end starts only once it is whole.');return}\n"
"c.p=p;V.loop=false;V.onloadeddata=()=>{V.onloadeddata=null;ready('file')};convSrc(0);diskHave(c);\n"
"const a=p.audio[p.a]||{};\n"
"fsn('Read from the disk by whmcast'+(p.growing?' while it downloads - it plays on as more arrives, and seeks within what is there':'')\n"
"+'. '+(p.nosound?'It has no sound.':'Its sound, '+(a.codec||'?').toUpperCase()+(a.ch?' ('+a.ch+' channels)':'')\n"
"+(p.copy?', as it is.':', converted to '+p.to+' as it plays.')))}catch(e){lendStop();fsn('whmcast did not answer: '+e)}};\n"
"async function diskHave(c){while(conv===c){try{const r=await fetch('/media/have?id='+c.id);\n"
"if(r.status===404){if(conv===c){conv=null;fsn('whmcast closed this film (idle, or whmcast ended): pick it again.')}return}\n"
"if(r.ok)c.have=await r.json()}catch(e){}await new Promise(r=>setTimeout(r,2000))}}\n"
"function diskTo(){const c=conv,h=c&&c.disk&&c.have;if(!h||!h.growing||!h.size||!c.p||!c.p.duration)return 0;\n"
"return Math.min(1,h.have/h.size)*c.p.duration}\n"
"function convSrc(t){if(!conv||!conv.p)return;seeking=true;clkFix=0;V.src='/media/play?id='+conv.id+'&t='+Math.max(0,t).toFixed(3)\n"
"+'&a='+conv.p.a;V.play().then(()=>{$('pp').textContent='Pause'}).catch(()=>{})}\n"
"let clkFix=0;\n"
"function convClock(){if(!conv||!conv.p||clkFix>=3||!V.buffered.length)return;const b=V.buffered.start(0);\n"
"if(b-V.currentTime>1){clkFix++;V.currentTime=b+0.05}}\n"
"V.addEventListener('loadeddata',()=>{convClock();seeking=false});\n"
"const dur=()=>isFinite(V.duration)&&V.duration>0?V.duration:conv&&conv.p?conv.p.duration:0;\n"
"async function cap(fn,k){try{const s=await fn();endStream();lendStop();fsn('');stream=s;V.removeAttribute('src');V.srcObject=s;\n"
"V.onloadeddata=()=>ready(k);V.play().catch(()=>{});\n"
"s.getVideoTracks()[0].addEventListener('ended',()=>{if(run)stop('the '+(k==='cam'?'camera':'screen share')+' ended')})}\n"
"catch(e){st('capture failed: '+e,'var(--bad)')}}\n"
"$('bs').onclick=()=>cap(()=>md.getDisplayMedia({video:true,audio:SND?{suppressLocalAudioPlayback:true}:false,\n"
"systemAudio:'include',selfBrowserSurface:'exclude'}),'screen');\n"
"$('bc').onclick=async()=>{const mic=SND&&$('mic').checked;\n"
"await cap(()=>md.getUserMedia({video:$('cam').value?{deviceId:{exact:$('cam').value}}:true,\n"
"audio:mic?{echoCancellation:false,noiseSuppression:false,autoGainControl:false}:false}),'cam');\n"
"if(mic&&$('sh').checked){$('sh').checked=false;gain();sn('The microphone: not played here (it would hear itself).')}\n"
"try{const ds=(await md.enumerateDevices()).filter(d=>d.kind==='videoinput');\n"
"if(ds.length>1&&!$('cam').options.length){ds.forEach((d,i)=>$('cam').add(new Option(d.label||('camera '+(i+1)),d.deviceId)));\n"
"$('cam').classList.remove('hide')}}catch(e){}};\n"
"$('cam').onchange=()=>$('bc').click();\n"
"$('pp').onclick=()=>{if(conv&&conv.p&&V.ended)return convSrc(0);   // (rc5) a live remux: from the start again\n"
"if(V.paused){V.play();$('pp').textContent='Pause'}else{V.pause();$('pp').textContent='Play'}};\n"
"$('lp').onchange=()=>{V.loop=$('lp').checked&&!(conv&&conv.p)};\n"
"$('seek').oninput=()=>{const d=dur();if(!d)return;let t=d*$('seek').value/1000;\n"
"const to=diskTo();if(to&&t>to-5)t=Math.max(0,to-5);   // (rc14) inside what has been downloaded\n"
"if(conv&&conv.p){seeking=true;clearTimeout(seekT);seekT=setTimeout(()=>convSrc(t),200)}else V.currentTime=t};\n"
"V.addEventListener('ended',()=>{if(conv&&conv.p&&$('lp').checked)convSrc(0);else $('pp').textContent='Play'});\n"
"const mmss=t=>isFinite(t)?Math.floor(t/60)+':'+String(Math.floor(t%60)).padStart(2,'0'):'-';\n"
"function size(){const p=+$('pre').value;\n"
"return p?[Math.min(p,MAXW),Math.min(64,MAXH)]:[cl($('iw').value,1,MAXW,192),cl($('ih').value,1,MAXH,64)]}\n"
"$('pre').onchange=()=>{$('cust').classList.toggle('hide',+$('pre').value!==0);aspect();save()};\n"
"$('iw').onchange=$('ih').onchange=()=>{const[w,h]=size();$('iw').value=w;$('ih').value=h;aspect();save()};\n"
"$('ifps').onchange=()=>{$('ifps').value=cl($('ifps').value,1,MAXFPS,15);save();cfg()};\n"
"function encUi(){const j=$('enc').value==='jpeg';$('qr').classList.toggle('hide',!j);$('qv').textContent=$('q').value;\n"
"$('en').textContent=j?'JPEG, 4:4:4: a few KB a frame - it reaches all the panels in time at the full frame rate. '\n"
"+'Lower the quality for less, raise it for finer detail.'\n"
":'Lossless: every pixel exactly, ~4 bytes a pixel of video (3 panels: ~48 KB a frame) - the panel sends each '\n"
"+'frame on to the others in ~0.4 s, so the frame rate drops to ~2 fps and the other panels may miss frames'\n"
"+(SND?'; the sound waits behind each frame and may break up.':'.');cfg()}\n"
"$('enc').onchange=()=>{encUi();save()};$('q').oninput=encUi;$('q').onchange=save;\n"
"let cx=0,cy=0,cw=0,zf=1,fitNew=true;   // zf: the box's width over the filling one\n"
"function A(){const[w,h]=size();return w/h}\n"
"function wFill(){const a=A(),W_=sw(),H=sh();return W_/H>a?H*a:W_}\n"
"function wFit(){const a=A(),W_=sw(),H=sh();return W_/H>a?W_:H*a}\n"
"function clamp(){const W_=sw(),H=sh(),a=A();\n"
"cw=Math.min(Math.max(cw,wFill()/8),wFit());const ch=cw/a;\n"
"cx=cw<=W_?Math.min(Math.max(cx,cw/2),W_-cw/2):W_/2;\n"
"cy=ch<=H?Math.min(Math.max(cy,ch/2),H-ch/2):H/2;\n"
"const r=Math.log(wFit()/cw)/Math.log(wFit()/(wFill()/8));$('z').value=Math.round(1000*(isFinite(r)?r:0));\n"
"zf=cw/wFill();\n"
"$('cr').textContent='box '+Math.round(cw)+'\\u00d7'+Math.round(ch)+' of '+W_+'\\u00d7'+H+' at '+Math.round(cx-cw/2)+','+Math.round(cy-ch/2);cfg()}\n"
"function fill(){cw=wFill();cx=sw()/2;cy=sh()/2;clamp();save()}\n"
"function aspect(){if(!src||!sw())return;cw=wFill()*zf;clamp()}   // the new W:H, the same zoom\n"
"$('bfill').onclick=fill;\n"
"$('bfit').onclick=()=>{cw=wFit();clamp();save()};\n"
"$('bctr').onclick=()=>{cx=sw()/2;cy=sh()/2;clamp();save()};\n"
"$('z').oninput=()=>{const f=wFit(),n=wFill()/8;cw=f*Math.pow(n/f,$('z').value/1000);clamp();save()};\n"
"let ps=1;\n"
"function drawPv(){const W_=sw(),H=sh();if(!W_||!H)return;\n"
"const mw=PV.parentElement.clientWidth-22,s=Math.min(mw/W_,420/H,1e9);\n"
"const pw=Math.max(1,Math.round(W_*s)),ph=Math.max(1,Math.round(H*s));\n"
"if(PV.width!==pw||PV.height!==ph){PV.width=pw;PV.height=ph}ps=s;\n"
"pvx.drawImage(src,0,0,pw,ph);\n"
"const a=A(),bx=(cx-cw/2)*s,by=(cy-cw/a/2)*s,bw=cw*s,bh=cw/a*s;\n"
"pvx.save();pvx.fillStyle='rgba(0,0,0,.6)';pvx.beginPath();pvx.rect(0,0,pw,ph);pvx.rect(bx,by,bw,bh);pvx.fill('evenodd');\n"
"const[w]=size();pvx.setLineDash([5,5]);   // the panels' edges: dark and light dashes\n"
"for(let k=PW;k<w;k+=PW){const x=Math.round(bx+bw*k/w)+.5;\n"
"for(const[c,o]of[['rgba(0,0,0,.7)',0],['rgba(255,255,255,.8)',5]]){pvx.strokeStyle=c;pvx.lineDashOffset=o;\n"
"pvx.beginPath();pvx.moveTo(x,by);pvx.lineTo(x,by+bh);pvx.stroke()}}\n"
"pvx.setLineDash([]);pvx.strokeStyle='#4af';pvx.lineWidth=2;pvx.strokeRect(bx,by,bw,bh);\n"
"pvx.fillStyle='#4af';pvx.fillRect(bx+bw-9,by+bh-9,12,12);pvx.restore()}\n"
"const pts=new Map();let mode='',g0=null;\n"
"function at(e){const r=PV.getBoundingClientRect();return[(e.clientX-r.left)*PV.width/r.width/ps,(e.clientY-r.top)*PV.height/r.height/ps]}\n"
"PV.onpointerdown=e=>{if(!src)return;PV.setPointerCapture(e.pointerId);pts.set(e.pointerId,at(e));\n"
"const[x,y]=at(e),a=A(),x1=cx+cw/2,y1=cy+cw/a/2,hs=14/ps;\n"
"if(pts.size===2){const[p,q]=[...pts.values()];mode='pinch';g0={d:Math.hypot(p[0]-q[0],p[1]-q[1]),cw}}\n"
"else if(Math.abs(x-x1)<hs&&Math.abs(y-y1)<hs){mode='size';g0={x0:cx-cw/2,y0:cy-cw/a/2}}\n"
"else{mode='move';if(Math.abs(x-cx)>cw/2||Math.abs(y-cy)>cw/a/2){cx=x;cy=y;clamp()}g0={dx:cx-x,dy:cy-y}}};\n"
"PV.onpointermove=e=>{if(!pts.has(e.pointerId))return;pts.set(e.pointerId,at(e));const[x,y]=at(e),a=A();\n"
"if(mode==='move'){cx=x+g0.dx;cy=y+g0.dy}\n"
"else if(mode==='size'){const w=Math.max(x-g0.x0,(y-g0.y0)*a);cw=w;cx=g0.x0+w/2;cy=g0.y0+w/a/2}\n"
"else if(mode==='pinch'&&pts.size===2){const[p,q]=[...pts.values()];cw=g0.cw*g0.d/Math.max(1,Math.hypot(p[0]-q[0],p[1]-q[1]))}\n"
"clamp()};\n"
"PV.onpointerup=PV.onpointercancel=e=>{pts.delete(e.pointerId);\n"
"if(!pts.size){mode='';save()}else{const p=[...pts.values()][0];mode='move';g0={dx:cx-p[0],dy:cy-p[1]}}};\n"
"PV.onwheel=e=>{if(!src)return;e.preventDefault();const[x,y]=at(e),f=Math.exp(e.deltaY*.0015),n=Math.min(Math.max(cw*f,wFill()/8),wFit());\n"
"cx=x+(cx-x)*n/cw;cy=y+(cy-y)*n/cw;cw=n;clamp();save()};\n"
"PV.ondblclick=fill;\n"
"function frame(){const[w,h]=size();if(FC.width!==w||FC.height!==h){FC.width=w;FC.height=h}\n"
"fcx.fillStyle='#000';fcx.fillRect(0,0,w,h);\n"
"const r=rects(sw(),sh(),cx,cy,cw,w,h);\n"
"if(r)fcx.drawImage(src,r.sx,r.sy,r.sw,r.sh,r.dx,r.dy,r.dw,r.dh);\n"
"return fcx.getImageData(0,0,w,h).data}\n"
"function drawOv(){const[w,h]=[FC.width,FC.height],n=Math.ceil(w/PW),G=6,k=Math.max(1,Math.floor(1600/(w+G*(n-1))));\n"
"const cw_=w*k+G*(n-1),ch_=h*k;if(OV.width!==cw_||OV.height!==ch_){OV.width=cw_;OV.height=ch_}\n"
"ovx.clearRect(0,0,cw_,ch_);ovx.imageSmoothingEnabled=false;\n"
"for(let p=0;p<n;p++){const sw_=Math.min(PW,w-p*PW);ovx.drawImage(FC,p*PW,0,sw_,h,p*(PW*k+G),0,sw_*k,h*k)}}\n"
"function tick(){if(src&&sw()){if(fitNew){fitNew=false;load()}\n"
"drawPv();if(!run){frame();drawOv()}\n"
"if(kind==='file'&&dur()){convClock();if(!seeking)$('seek').value=Math.round(1000*V.currentTime/dur());\n"
"$('tm').textContent=mmss(V.currentTime)+' / '+mmss(dur())+(diskTo()?' \\u00b7 downloaded to about '+mmss(diskTo()):'');\n"
"if(SND&&!noSnd&&!conv&&V.currentTime>2&&'webkitAudioDecodedByteCount' in V){noSnd=1;\n"
"if(!V.webkitAudioDecodedByteCount)fsn('This browser decodes no sound from this file: it has none, or its sound is '\n"
"+'one this browser cannot decode (DTS, AC-3, E-AC-3 and TrueHD, in Chrome on Linux). whmcast.py --serve converts '\n"
"+'those as it plays (it needs ffmpeg on this computer); or cast the file with whmcast.py --file.')}}}\n"
"requestAnimationFrame(tick)}\n"
"requestAnimationFrame(tick);\n"
"let run=0,nok=0,nbad=0,noBmp=false;\n"
"function cfg(){const[w,h]=size();W.postMessage({t:'cfg',c:{origin:location.origin,tok,w,h,fps:cl($('ifps').value,1,MAXFPS,15),\n"
"enc:$('enc').value,q:cl($('q').value,1,100,90),jslack:JSLACK,cx,cy,cw,sp:SND&&$('sp').checked,sbr:+$('sbr').value,\n"
"spx:$('spx').checked}})}\n"
"function wire(){const tr=stream&&stream.getVideoTracks()[0];\n"
"if(tr&&window.MediaStreamTrackProcessor){try{const p=new MediaStreamTrackProcessor({track:tr});\n"
"W.postMessage({t:'vstream',readable:p.readable},[p.readable]);return}catch(e){}}\n"
"W.postMessage({t:'vnone'})}\n"
"async function grab(){const[w,h]=size(),tcap=performance.timeOrigin+performance.now();\n"
"if(!src||!sw())return{bmp:null,tcap};\n"
"const r=rects(sw(),sh(),cx,cy,cw,w,h);if(!r)return{bmp:null,tcap};\n"
"if(!noBmp){try{const b=await createImageBitmap(src,Math.round(r.sx),Math.round(r.sy),Math.max(1,Math.round(r.sw)),Math.max(1,Math.round(r.sh)),\n"
"{resizeWidth:Math.max(1,Math.round(r.dw)),resizeHeight:Math.max(1,Math.round(r.dh)),resizeQuality:'high'});\n"
"return{bmp:b,dx:r.dx,dy:r.dy,tcap}}catch(e){noBmp=true}}\n"
"const d=frame();return{rgba:d.buffer,tcap}}\n"
"W.onmessage=async e=>{const m=e.data;\n"
"if(m.t==='grab'){const g=await grab();W.postMessage({t:'frame',g},g.bmp?[g.bmp]:g.rgba?[g.rgba]:[]);return}\n"
"if(m.t==='px'){if(FC.width!==m.w||FC.height!==m.h){FC.width=m.w;FC.height=m.h}\n"
"fcx.putImageData(new ImageData(new Uint8ClampedArray(m.d),m.w,m.h),0,0);drawOv();return}\n"
"if(m.t==='lane'){laneSs=m.ss;laneSpr=m.spr||[];sndSay();return}   // (rc8) strips, or the whole frame; (rc14) the strips to mix for\n"
"if(m.t==='ok'){if(!run)return;nok=m.n;\n"
"pill('casting','#264');st('casting: '+m.n+' frames, '+m.fps.toFixed(1)+' fps, '+Math.round(m.kb*10)/10+' KB a frame ('\n"
"+(m.e==='jpeg'?'JPEG '+$('q').value:'lossless')+(laneSs?', each panel its own strip':'')+') - '+m.text+' [here: frame '+m.tm[0].toFixed(1)+' ms, encode '\n"
"+m.tm[1].toFixed(1)+' ms, to the panel and back '+m.tm[2].toFixed(0)+' ms]','var(--ok)');\n"
"const x=m.text.match(/last fan-out: [^,]*, (\\d+) ms, due ([+-]\\d+) ms/);\n"
"const y=m.text.match(/; NO FRAMES TAKEN by (.+)$/);\n"
"if(y){pill('panels quiet','#622');$('st').style.color='var(--bad)'}\n"
"$('er').textContent=y?'NOT SHOWING: no frames taken by '+y[1]+' - the panels\\' Wi-Fi or this computer\\'s? whmcast keeps sending'\n"
":x&&+x[2]<0?'the frames reach the other panels too late (the last went out '+(-x[2])\n"
"+' ms after it was due): they drop them - '+(m.e==='rle'?'use JPEG':'lower the quality or the fps'):'';return}\n"
"if(m.t==='ref'){if(!run)return;nbad=m.n;const t=m.st?'REFUSED HTTP '+m.st+': '+m.text:m.text;\n"
"$('er').textContent=m.n+' refused; last: '+t+(m.st===401?' - paste the token below':'');\n"
"pill('waiting','#640');st('the panel is not taking frames now (it says why below) - still trying','var(--warn)');return}\n"
"if(m.t==='stopped'){if(run&&m.why)stop(m.why);return}\n"
"if(m.t==='snd'){sndSt=m;sndSay();return}\n"
"if(m.t==='snoff'){$('sp').checked=false;sndWhy=m.why;sndSay();return}\n"
"if(m.t==='lat'){setLat(m.ms);return}\n"
"if(m.t==='err'){console.warn('cast worker:',m.text)}};\n"
"W.onerror=e=>{st('the cast worker failed: '+(e.message||e),'var(--bad)')};\n"
"let laneSs=null,laneSpr=[];\n"
"function start(){if(!src||run)return;run=1;nok=0;nbad=0;$('er').textContent='';\n"
"$('go').textContent='Stop casting';$('go').classList.add('stop');pill('casting','#264');\n"
"cfg();wire();W.postMessage({t:'start',t0:performance.timeOrigin+performance.now()});soundStart()}\n"
"function stop(why){run=0;W.postMessage({t:'stop'});soundStop();$('go').textContent='Start casting';$('go').classList.remove('stop');\n"
"pill(src?'preview':'idle',why?'#622':'#246');st((why?'stopped - '+why:'stopped')+' (the panels go back to their screens in 3 s)',why?'var(--bad)':'')}\n"
"$('go').onclick=()=>run?stop():start();\n"
"let ac=null,wkOk=null,srcN=null,elemN=null,tap=null,dly=null,gh=null,vg=null,clkT=0,sndSt=null,lat=0,sndWhy='';\n"
"const vol=()=>($('svol').value/100)**2;\n"
"function gain(){$('svolv').textContent=$('svol').value;if(!ac)return;\n"
"if(vg)vg.gain.setTargetAtTime(vol(),ac.currentTime,0.05);\n"
"if(gh)gh.gain.setTargetAtTime($('sh').checked?1:0,ac.currentTime,0.05)}\n"
"async function soundStart(){if(!SND||(!$('sp').checked&&!$('sh').checked)||srcN)return;\n"
"try{if(!ac){try{ac=new AudioContext({sampleRate:48000,latencyHint:'interactive'})}catch(e){ac=new AudioContext()}\n"
"wkOk=ac.audioWorklet.addModule(URL.createObjectURL(new Blob([$('wksrc').textContent],{type:'text/javascript'})))}\n"
"await wkOk;await ac.resume();if(!run)return;\n"
"let s=null;\n"
"if(kind==='file'){if(!elemN)elemN=ac.createMediaElementSource(V);V.muted=false;s=elemN}\n"
"else if(stream&&stream.getAudioTracks().length)s=ac.createMediaStreamSource(new MediaStream(stream.getAudioTracks()));\n"
"if(!s)return;srcN=s;\n"
"tap=new AudioWorkletNode(ac,'whm-tap',{numberOfInputs:1,numberOfOutputs:1,outputChannelCount:[2],channelCount:2,\n"
"channelCountMode:'explicit',channelInterpretation:'speakers'});\n"
"vg=ac.createGain();vg.gain.value=vol();srcN.connect(vg);\n"
"const z=ac.createGain();z.gain.value=0;vg.connect(tap).connect(z).connect(ac.destination);\n"
"dly=ac.createDelay(3);dly.delayTime.value=lat?Math.max(0,lat/1000):0.45;gh=ac.createGain();gh.gain.value=$('sh').checked?1:0;\n"
"vg.connect(dly).connect(gh).connect(ac.destination);\n"
"const mc=new MessageChannel();tap.port.postMessage({port:mc.port1},[mc.port1]);\n"
"W.postMessage({t:'aport',port:mc.port2,rate:ac.sampleRate},[mc.port2]);\n"
"clk();clkT=setInterval(clk,250);sndSay()}\n"
"catch(e){sn('the sound could not start: '+e)}}\n"
"function clk(){if(ac)W.postMessage({t:'clk',ct:ac.currentTime,pa:performance.timeOrigin+performance.now()})}\n"
"function soundStop(){clearInterval(clkT);W.postMessage({t:'astop'});\n"
"for(const n of[srcN,vg,tap,dly,gh])try{n&&n.disconnect()}catch(e){}\n"
"srcN=vg=tap=dly=gh=null;sndSt=null;if(kind==='file')V.muted=true}\n"
"function outLat(){return ac?((ac.outputLatency||0)+(ac.baseLatency||0))*1000:0}\n"
"function setLat(ms){lat=ms;if(!dly)return;const d=Math.min(2.9,Math.max(0,(ms-outLat()+(+$('sof').value))/1000));\n"
"if(Math.abs(d-dly.delayTime.value)>0.003)dly.delayTime.setTargetAtTime(d,ac.currentTime,0.25);sndSay()}\n"
"function sndSay(){if(!srcN){if(sndWhy)sn('sound: not to the panels - '+sndWhy);return}const s=sndSt;\n"
"sn((SND&&$('sp').checked?'sound to the panels: '+(s?s.ok+' bundles taken'+(s.bad?', '+s.bad+' refused ('+s.late+' late)':'')\n"
"+(s.last&&!/^ok/.test(s.last)?' - '+s.last:''):'starting')\n"
"+($('spx').checked?(s&&s.spread?' (stereo across '+s.spread+' panels)':run&&!(laneSpr&&laneSpr.length>=2)?\n"
"' (stereo across the panels: not here - it needs whmcast --serve and panels showing their strips; every panel plays the mix of both)':''):'')\n"
":'sound: not to the panels'+(sndWhy?' - '+sndWhy:''))\n"
"+' - here: '+($('sh').checked?'delayed '+(dly?Math.round(dly.delayTime.value*1000):'-')+' ms to meet them (this device\\'s output '\n"
"+Math.round(outLat())+' ms)':'off'))}\n"
"$('sp').onchange=()=>{if($('sp').checked)sndWhy='';cfg();if(run&&!srcN)soundStart();sndSay()};\n"
"$('sh').onchange=()=>{gain();if(run&&!srcN)soundStart();sndSay()};\n"
"$('svol').oninput=gain;\n"
"$('sof').oninput=()=>{$('sofv').textContent=(+$('sof').value>0?'+':'')+$('sof').value+' ms';setLat(lat)};\n"
"$('sbr').onchange=()=>{cfg();if(run){soundStop();soundStart()}};\n"
"$('spx').onchange=()=>{cfg();if(run){soundStop();soundStart()}save();sndSay()};   // (rc14) the coders made again\n"
"function hvSay(t,bad){$('hvn').textContent=t;$('hvn').style.color=bad?'var(--bad)':''}\n"
"const HVN=\"the panels' own saved level, the ceiling \\u00b7 the volume slider works under it\";\n"
"async function hvAsk(set){const h=tok?{'Authorization':'Bearer '+tok}:{};\n"
"try{const r=await fetch('/stream/volume'+(set===undefined?'':'?v='+set),{method:set===undefined?'GET':'POST',headers:h});\n"
"const t=(await r.text()).trim(),m=/^vol (\\d+)(?: (\\w+))?/.exec(t);\n"
"if(r.ok&&m){$('hv').textContent=m[1];if(set===undefined||document.activeElement!==$('hvi'))$('hvi').value=m[1];\n"
"hvSay(set===undefined?HVN:m[2]==='fleet'?'set on every panel, and saved there':'set on this panel only (its sync is off)');return}\n"
"hvSay(r.status===401?'paste the write token below to see and set it':r.status===404?\n"
"\"these panels are before 0.76.0-rc12: 'mp3 fleet vol <n>' at a panel's console sets it\":'not set: '+(t||'HTTP '+r.status).slice(0,90),1)}\n"
"catch(e){hvSay('the panel did not answer',1)}}\n"
"$('hvs').onclick=()=>{const v=$('hvi').value.trim();if(!/^\\d+$/.test(v)||+v>100){hvSay('a number, 0 to 100',1);return}hvAsk(+v)};\n"
"$('hvi').onkeydown=e=>{if(e.key==='Enter')$('hvs').onclick()};\n"
"function save(){try{localStorage.setItem('whm_live',JSON.stringify({pre:$('pre').value,w:$('iw').value,h:$('ih').value,\n"
"fps:$('ifps').value,enc:$('enc').value,q:$('q').value,sof:$('sof').value,svol:$('svol').value,sbr:$('sbr').value,spx:$('spx').checked?1:0,\n"
"[kind]:src&&sw()?{x:cx/sw(),y:cy/sh(),z:cw/wFill()}:undefined,...keep()}))}catch(e){}}\n"
"function keep(){try{const o=JSON.parse(localStorage.getItem('whm_live')||'{}');delete o.pre;delete o.w;delete o.h;delete o.fps;\n"
"delete o.enc;delete o.q;delete o.sof;delete o.svol;delete o.sbr;delete o.spx;delete o[kind];return o}catch(e){return{}}}\n"
"function load(){let o={};try{o=JSON.parse(localStorage.getItem('whm_live')||'{}')}catch(e){}\n"
"const c=o[kind];if(c&&isFinite(c.x)&&isFinite(c.z)){cx=c.x*sw();cy=c.y*sh();cw=c.z*wFill();clamp()}else fill()}\n"
"$('sof').onchange=$('svol').onchange=$('sbr').onchange=(f=>()=>{f&&f();save()})($('sbr').onchange);\n"
"(()=>{let o={};try{o=JSON.parse(localStorage.getItem('whm_live')||'{}')}catch(e){}\n"
"if(o.pre!==undefined)$('pre').value=o.pre;if(o.w)$('iw').value=o.w;if(o.h)$('ih').value=o.h;if(o.fps)$('ifps').value=o.fps;\n"
"if(o.enc==='rle'||o.enc==='jpeg')$('enc').value=o.enc;if(o.q)$('q').value=cl(o.q,50,100,90);\n"
"if(o.sof!==undefined)$('sof').value=cl(o.sof,-400,400,0);if(o.svol!==undefined)$('svol').value=cl(o.svol,0,100,100);$('svolv').textContent=$('svol').value;\n"
"if(o.sbr==='128000'||o.sbr==='160000')$('sbr').value=o.sbr;$('spx').checked=o.spx===1;$('sofv').textContent=(+$('sof').value>0?'+':'')+$('sof').value+' ms';\n"
"$('cust').classList.toggle('hide',+$('pre').value!==0);$('ifps').value=cl($('ifps').value,1,MAXFPS,15);size();encUi()})();\n"
"rt();window.addEventListener('hashchange',rt);diskList();\n"
"</script>\n";

static esp_err_t h_live(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, k_live_page, HTTPD_RESP_USE_STRLEN);
}

/* a reply with any status line: the client always learns why */
static esp_err_t send_code(httpd_req_t *r, const char *status,
                           const char *msg)
{
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_sendstr(r, msg);
}

/* one 8 KB PSRAM buffer for the httpd task (it serves one request at a
   time): draining refused bodies, receiving uploads, parsing queries */
#define DRAIN_BUF 8192
static char *drain_buf(void)
{
    static char *b;
    if (!b) b = heap_caps_malloc(DRAIN_BUF, MALLOC_CAP_SPIRAM);
    return b;
}

/* read and drop the whole unread body, THEN answer: a socket closed with
   unread bytes is reset by lwIP, and the reset destroys the reply - the
   client saw "connection reset" and never the reason (0.74.1 review #1:
   0.74.1 drained 1 MiB at most). Bounded by the upload cap and 60 s. */
/* the end of a refused request whose body was not all read: FIN first,
   then read and drop until the client closes (or 1.5 s), so the answer
   is not overtaken by a reset (the ssh tee's sock_linger_close idiom) */
static void linger_close(httpd_req_t *r)
{
    int fd = httpd_req_to_sockfd(r);
    char *b = drain_buf();
    if (fd < 0 || !b) return;
    shutdown(fd, SHUT_WR);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int64_t until = esp_timer_get_time() + 1500000;
    while (esp_timer_get_time() < until) {
        int n = recv(fd, b, DRAIN_BUF, 0);
        if (n == 0) break;                        /* the client closed */
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
    }
}

/* AN UNAUTHENTICATED BODY GETS 10 s (0.74.2 review #14): a 401 drained for
   up to 60 s on the one httpd worker - one client could hold the server,
   request after request. The review asked for a 64 KiB cap; that breaks
   0.74.1 #1's promise to a client that skips the preflight (a refused
   2.6 MB PUT got a reset, not its 401 - the video harness's upload case).
   So: the whole body as before, but 10 s for a request without the token
   (a LAN client sends 64 MiB in less), then the answer and a closing
   linger; a request with the token keeps the 60 s. */
#define UNAUTH_DRAIN_US 10000000LL
static esp_err_t refuse(httpd_req_t *r, const char *status, const char *msg)
{
    size_t left = r->content_len;
    bool unauth = strncmp(status, "401", 3) == 0;
    char *b = drain_buf();
    if (b && left <= WHM_UPLOAD_MAX + 65536u) {
        int tmo = 0;
        int64_t until = esp_timer_get_time() +
                        (unauth ? UNAUTH_DRAIN_US : 60000000LL);
        while (left > 0 && esp_timer_get_time() < until) {
            int n = httpd_req_recv(r, b, left > DRAIN_BUF ? DRAIN_BUF : left);
            if (n == HTTPD_SOCK_ERR_TIMEOUT && ++tmo < 3) continue;
            if (n <= 0) break;
            tmo = 0;
            left -= (size_t)n;
        }
    }
    if (left) httpd_resp_set_hdr(r, "Connection", "close");
    send_code(r, status, msg);
    if (left) {
        linger_close(r);
        return ESP_FAIL;                   /* httpd closes the session */
    }
    return ESP_OK;
}

static bool recv_all(httpd_req_t *r, uint8_t *buf, size_t len)
{
    size_t got = 0;
    int tmo = 0;
    while (got < len) {
        int n = httpd_req_recv(r, (char *)buf + got, len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++tmo < 3) continue;
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

/* THE REPLY STALL (0.76.0-rc4). esp_http_server writes a reply in pieces -
   the status line and headers, a blank line, the body: three send()s or
   more - and never sets TCP_NODELAY. Nagle in lwIP holds every piece after
   the first until the client ACKs that one, and the client delays its ACK
   (Linux 40 ms at least, up to 200; macOS ~100): each reply's tail waited
   for it. The owner's rc3 bench: whmcast cast ~6 fps whatever the frame's
   size - ~160 ms a request while the panel's own work was 1-25 ms (a 2 KB
   frame: 0.8 ms to arrive, 0.1 ms waiting, 22 ms of fan-out after the
   reply). The pattern on a Linux loopback: 44 ms a request, 0.2 ms with
   TCP_NODELAY. Set on the stream lanes' sockets (it stays on for the
   keep-alive session); the file and page handlers keep Nagle - a bulk
   transfer wants it. */
static void stream_nodelay(httpd_req_t *r)
{
    int fd = httpd_req_to_sockfd(r), one = 1;
    if (fd >= 0)
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

/* THE AIR'S TAIL (rc4). The fan-out is "out" when its last sendto returns;
   the Wi-Fi driver still holds up to a TX queue of its datagrams. An RLE
   frame's reply waits for its fan-out (below), and until rc4 the reply
   stall above then gave that queue 40-200 ms to drain before the client's
   next frame. Without the stall the next RLE frame's fan-out started
   behind the tail, and its 400 ms - all of which a 48 KB frame's fan-out
   takes on the bench's air - ran out: the video harness's bench-air, RLE
   row, drawn on the other panels 95% (rc3) -> 16% (rc4 before this).
   So an RLE reply waits out the tail too: the queue's depth at the pace
   this fan-out measured (its time per datagram), at most 100 ms. A JPEG
   frame's fan-out is a fraction of its budget; it does not wait. */
#define WHM_TX_QUEUE 8                /* the driver's static TX buffers */
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
_Static_assert(CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM == WHM_TX_QUEUE,
               "WHM_TX_QUEUE is the driver's TX buffer count");
#endif
static void rle_air_tail(void)
{
    whm_media_stats_t ms;
    whm_media_stats(&ms);
    uint32_t dg = ms.fan_frags * (uint32_t)(ms.fan_peers > 0 ? ms.fan_peers : 1);
    if (!ms.fan_n || !dg) return;
    uint32_t us = ms.fan_us / dg * WHM_TX_QUEUE;
    if (us > 100000) us = 100000;
    vTaskDelay(pdMS_TO_TICKS(us / 1000) + 1);
}

/* the casting client: one at a time, until it idles (like the lane) */
static struct { uint8_t a[16]; int64_t last_us; bool have; } s_cast;
/* (rc11) the stream's task notes it too (THE STREAM, below): one lock */
static portMUX_TYPE s_cast_mux = portMUX_INITIALIZER_UNLOCKED;
static bool cast_other(const uint8_t key[16], int64_t up)
{
    portENTER_CRITICAL(&s_cast_mux);
    bool o = s_cast.have && memcmp(key, s_cast.a, 16) &&
             up - s_cast.last_us < WHM_LIVE_IDLE_MS * 1000LL;
    portEXIT_CRITICAL(&s_cast_mux);
    return o;
}
static void cast_note(const uint8_t key[16], int64_t up)
{
    portENTER_CRITICAL(&s_cast_mux);
    memcpy(s_cast.a, key, 16);
    s_cast.last_us = up;
    s_cast.have = true;
    portEXIT_CRITICAL(&s_cast_mux);
}
static void peer_key(httpd_req_t *r, uint8_t key[16])
{
    memset(key, 0, 16);
    int fd = httpd_req_to_sockfd(r);
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (fd < 0 || getpeername(fd, (struct sockaddr *)&ss, &sl) != 0) return;
    if (ss.ss_family == AF_INET)
        memcpy(key, &((struct sockaddr_in *)&ss)->sin_addr, 4);
    else if (ss.ss_family == AF_INET6)
        memcpy(key, &((struct sockaddr_in6 *)&ss)->sin6_addr, 16);
}
/* (rc6) who asked, for the source's own log lines: a.b.c.d (or "?").
   (rc7) The server's socket is IPv6 (esp_http_server listens on [::] when
   lwIP has IPv6), so an IPv4 client comes back as ::ffff:a.b.c.d - rc6
   looked for a bare IPv4 address only and logged every panel as "?" */
static void peer_str(httpd_req_t *r, char *out, size_t n)
{
    static const uint8_t k_v4mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                            0xff, 0xff };
    uint8_t k[16];
    peer_key(r, k);
    bool v4 = true;
    for (int i = 4; i < 16; i++) v4 &= k[i] == 0;
    const uint8_t *a = v4 ? k : !memcmp(k, k_v4mapped, 12) ? k + 12 : NULL;
    if (a && (a[0] | a[1] | a[2] | a[3]))
        snprintf(out, n, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    else
        strlcpy(out, "?", n);
}

/* (rc9) the client's IPv4, network order (an IPv4-mapped IPv6 one too),
   0 if it has none */
static uint32_t peer_ip4(httpd_req_t *r)
{
    static const uint8_t k_v4mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                            0xff, 0xff };
    uint8_t k[16];
    peer_key(r, k);
    bool v4 = true;
    for (int i = 4; i < 16; i++) v4 &= k[i] == 0;
    const uint8_t *a = v4 ? k : !memcmp(k, k_v4mapped, 12) ? k + 12 : NULL;
    uint32_t ip = 0;
    if (a) memcpy(&ip, a, 4);
    return ip;
}

/* POST /stream/frame?w=&h=&pts= body = one RLE frame. This panel stamps
   the due TSF, posts its own copy for that instant and fans the frame
   out; the reply says what happened, and every refusal says why. */
/* THE WRITE TOKEN (0.74.2): 'Authorization: Bearer <token>', or ?t=<token>
   (the panel's own /live page posts carry it in the query). The token is
   the fleet's (derived from its key) or this panel's; 'http token' prints
   it, at the USB console or `ssh <panel> http token`. Compared in constant
   time. */
static bool tok_ok(httpd_req_t *r)
{
    char want[25], got[64] = "";
    if (!whm_sync_http_token(want, sizeof(want))) return false;
    if (httpd_req_get_hdr_value_str(r, "Authorization", got,
                                    sizeof(got)) == ESP_OK) {
        if (strncasecmp(got, "Bearer ", 7) != 0) got[0] = 0;
        else memmove(got, got + 7, strlen(got + 7) + 1);
    }
    if (!got[0]) {
        char q[192];
        if (httpd_req_get_url_query_str(r, q, sizeof(q)) != ESP_OK ||
            httpd_query_key_value(q, "t", got, sizeof(got)) != ESP_OK)
            got[0] = 0;
    }
    if (strlen(got) != 24) return false;
    uint8_t d = 0;
    for (int i = 0; i < 24; i++)
        d |= (uint8_t)(tolower((unsigned char)got[i]) ^ (unsigned char)want[i]);
    return d == 0;
}
#define TOK_REFUSAL "token required - run 'http token' on the panel (USB, " \
    "or: ssh <panel> http token) and send 'Authorization: Bearer <token>'"

/* (0.76.0-rc7) THE DIRECT LANE. The owner: "Can we do the fan-out ourselves
   and send each frame data directly to each panel rather than relaying it
   through the anchor?" - "it makes no sense to relay the frame content".
   Until rc7 the ingest took a frame over TCP and sent it on as UDP
   datagrams to every other panel, ~6 ms a datagram on the bench (a 9.6 KB
   frame to two peers ~90 ms): the cast's pace. Now the sender (whmcast;
   its --serve proxy for the page) sends every frame and sound bundle to
   every panel itself, and the ingest is only the clock:
     - to the ingest, &direct=1: it stamps the due as ever (one lane, one
       clock), takes its own copy and sends nothing on; its reply carries
       the due as a TSF ("tsf <us>") and the frame's seq;
     - to every other panel, &due=<that tsf>&via=<the ingest's name>&seq=
       <its seq> (a frame) or &due=&via= (a bundle): the panel takes it as
       the ingest's lane would have brought it - the same due, the same
       seq, from the same sender (so 'media stop' there, the lane's one
       sender and its tie-break hold as before) - and sends nothing on.
   Every panel answers GET /stream/peers (the token): its name, firmware
   and the fresh peers' names and addresses - the sender's list, and its
   check that every panel takes direct frames (an older one answers 404:
   the sender relays then). */
static bool q_ll(const char *q, const char *k, long long *out)
{
    char v[24];
    if (httpd_query_key_value(q, k, v, sizeof(v)) != ESP_OK || !v[0]) return false;
    char *e = NULL;
    long long x = strtoll(v, &e, 10);
    if (!e || *e) return false;
    *out = x;
    return true;
}
/* a panel's name as the lane carries it: 1..15 of A-Z a-z 0-9 _ - . */
static bool via_get(const char *q, char out[16])
{
    if (httpd_query_key_value(q, "via", out, 16) != ESP_OK || !out[0]) return false;
    for (const char *c = out; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-' && *c != '.') return false;
    return true;
}
/* a direct frame's ingest is a panel this one hears now (a fresh peer):
   never this panel, never a name a client made up - the lane's sender is
   a panel of the fleet, as a relayed frame's is. (A name only the plain
   announce added counts too, as for the relay's unicast: the token is
   the gate; this keeps a token holder from inventing a lower name that
   would win the lane's tie-break.) */
static bool via_known(const char *via)
{
    /* (0.76.0-rc9) THE SENDER KEEPS THE CLOCK: a sender that stamps every
       due itself names the lane after one panel (its first, One) and sends
       that panel its frames with due, via and seq like every other - via
       may be this panel's own name now (rc7 refused it: the ingest stamped
       its own then). It is no invented name: this panel's lane carries it
       whenever it is the ingest */
    if (!strncmp(via, whm_sync_node_name(), 16)) return true;
    whm_sync_upeer_t pe[8];
    int n = whm_sync_upeers(pe, 8);
    for (int i = 0; i < n; i++)
        if (!strncmp(pe[i].name, via, 16)) return true;
    return false;
}
#define VIA_UNKNOWN "via names no panel this one hears now (its fresh " \
    "peers: 'sync status' there) - the sender sends through the ingest then"
/* GET /stream/peers - who this panel is and whom it would send to */
static esp_err_t h_peers(httpd_req_t *req)
{
    stream_nodelay(req);
    if (!tok_ok(req))
        return refuse(req, "401 Unauthorized", TOK_REFUSAL);
    char *b = drain_buf();
    if (!b) return send_code(req, "503 Service Unavailable", "no memory");
    whm_sync_upeer_t pe[8];
    int n = whm_sync_upeers(pe, 8), o = 0;
    o += snprintf(b + o, DRAIN_BUF - o, "me %s\nfw %s\nstrip %u\n",
                  whm_sync_node_name(), WHM_VERSION_STR,
                  (unsigned)whm_ui_strip_idx());   /* (rc8) its columns: 64 x strip */
    for (int i = 0; i < n && o < DRAIN_BUF - 64; i++) {
        uint8_t a[4];
        memcpy(a, &pe[i].ip, 4);
        char nm[17];
        memcpy(nm, pe[i].name, 16);
        nm[16] = 0;
        o += snprintf(b + o, DRAIN_BUF - o, "peer %s %u.%u.%u.%u %lu\n", nm, a[0], a[1],
                      a[2], a[3], (unsigned long)pe[i].age_ms);
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, b, o);
}

/* (0.76.0-rc8) GET /stream/status (the token): this panel's 'media status'
   and 'media sound', as its console prints them - a test or whmcast reads
   every panel's counters over HTTP, ssh or no ssh (the owner's rc7 bench:
   One's ssh refused, Three's key not on its card). This task's stdout goes
   to the drain buffer for the call (newlib's stdout is per task). */
static esp_err_t h_status(httpd_req_t *req)
{
    stream_nodelay(req);
    if (!tok_ok(req))
        return refuse(req, "401 Unauthorized", TOK_REFUSAL);
    char *b = drain_buf();
    FILE *f = b ? fmemopen(b, DRAIN_BUF - 1, "w") : NULL;
    if (!f) return send_code(req, "503 Service Unavailable", "no memory");
    FILE *old = stdout;
    stdout = f;
    whm_media_status_text();             /* (rc11) the stream's line in it */
    fflush(f);
    stdout = old;
    long n = ftell(f);
    fclose(f);
    if (n < 0) n = 0;
    if (n > DRAIN_BUF - 1) n = DRAIN_BUF - 1;
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, b, n);
}

/* (0.76.0-rc9) GET /stream/clock (the token): this panel's show clock now
   - the Wi-Fi TSF every panel on the AP shares, in us. A sender that stamps
   the dues itself ("The sender keeps the clock", docs/MEDIA.md) asks for it
   often and keeps the answers that came back fastest: the TSF at the
   middle of the request is then known to within half the round trip. As
   short as the server can make it - the fourteenth handler, its last */
static esp_err_t h_clock(httpd_req_t *req)
{
    stream_nodelay(req);
    if (!tok_ok(req))
        return refuse(req, "401 Unauthorized", TOK_REFUSAL);
    int64_t t = whm_wifi_tsf_now();
    if (t <= 0)
        return send_code(req, "503 Service Unavailable",
                         "no show clock (TSF) on this panel - is it on Wi-Fi?");
    /* (0.76.0-rc10) and what the sender may fill: the ring's slots (a
       frame holds one from its arrival until the next is shown) and the
       furthest ahead a due may be - whmcast sets its lead from them */
    /* (0.76.0-rc11) and that it takes a stream (POST /stream/push) */
    char b[96];
    snprintf(b, sizeof(b), "tsf %lld\nslots %d\nahead %d\npush 1\n", (long long)t,
             WHM_LIVE_SLOTS, WHM_LIVE_AHEAD_MS);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, b);
}

/* (0.76.0-rc12) /stream/volume (the token): THE PANELS' OWN SPEAKER LEVEL,
   from the cast page. The owner: "show the user the hardware setting and
   let them adjust it so they don't have to ssh in and type fleet mp3 vol"
   - "the hardware volume control is meant to be the max limit and then the
   user should use the normal volume slider". GET: "vol <0-100>", what this
   panel has saved ('mp3 vol'). POST ?v=<0-100>: every panel takes it at one
   deadline and saves it - the signed fleet line 'mp3 vol <n>', as 'mp3
   fleet vol' sends it (three datagrams 60 ms apart: this worker is ~130 ms
   in it - a setting, pressed, not a slider's stream); with the sync off,
   this panel alone, and the reply says so. The cast's own volume is the
   sender's (the page scales the sound before it encodes it). One handler
   for both methods: the sixteenth */
static esp_err_t h_volume(httpd_req_t *req)
{
    stream_nodelay(req);
    if (!tok_ok(req))
        return refuse(req, "401 Unauthorized", TOK_REFUSAL);
    char b[40];
    if (req->method == HTTP_GET) {
        snprintf(b, sizeof(b), "vol %u\n", (unsigned)whm_mp3_vol());
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, b);
    }
    if (req->method != HTTP_POST)
        return refuse(req, "405 Method Not Allowed", "GET, or POST ?v=<0-100>");
    char q[192];                         /* as tok_ok's: the token may ride in it */
    long long v = -1;
    if (req->content_len ||
        httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        !q_ll(q, "v", &v) || v < 0 || v > 100)
        return refuse(req, "400 Bad Request", "POST /stream/volume?v=<0-100>, no body");
    char line[16];
    snprintf(line, sizeof(line), "mp3 vol %d", (int)v);
    bool fleet = whm_sync_fleet_send_to(NULL, line) == ESP_OK;
    if (!fleet) whm_mp3_set_vol((uint8_t)v);
    snprintf(b, sizeof(b), "vol %d %s\n", (int)v, fleet ? "fleet" : "here");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, b);
}

/* POST /stream/frame?w=&h=&pts=[&e=jpeg|rle] - one live frame (docs/
   MEDIA.md). (0.76.0-rc3) e=jpeg: a baseline JPEG of exactly w x h
   (whm_jpeg.h); e=rle, or no e: row-bounded RLE as before. The frame is
   received into a buffer of the live sender (sync.c) while the frame before
   goes out; once that is out (up to 1 s) its due is stamped, this panel's
   own copy goes into its ring, the buffer to the sender, and the reply
   back: the sender's pace is the fan-out's, and a frame's 400 ms are its
   own fan-out's. */
static esp_err_t h_frame(httpd_req_t *req)
{
    stream_nodelay(req);                 /* every reply, refusals too */
    if (!tok_ok(req))
        return refuse(req, "401 Unauthorized", TOK_REFUSAL);
    char q[224], v[16];
    long w = 128, hh = 64;
    long long pts = -1;
    uint8_t enc = WHM_LIVE_ENC_RLE;
    bool enc_bad = false;
    /* (rc7) the direct lane: direct=1 here, the ingest; due+via+seq, a
       panel the sender sends to itself */
    long long ddue = -1, dseq = -1, dflag = 0;
    char via[16] = "";
    bool member = false, dbad = false;
    /* (0.76.0-rc8) THE STRIPS: x=<column> - the body is columns x..x+w-1
       of the canvas, this panel's own (docs/MEDIA.md, "The strips") */
    long long sx = -1;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK)
            w = strtol(v, NULL, 10);
        if (httpd_query_key_value(q, "x", v, sizeof(v)) == ESP_OK &&
            !q_ll(q, "x", &sx))
            sx = -2;                     /* there, and not a number */
        if (httpd_query_key_value(q, "h", v, sizeof(v)) == ESP_OK)
            hh = strtol(v, NULL, 10);
        if (httpd_query_key_value(q, "pts", v, sizeof(v)) == ESP_OK)
            pts = strtoll(v, NULL, 10);
        if (httpd_query_key_value(q, "e", v, sizeof(v)) == ESP_OK) {
            if (!strcmp(v, "jpeg")) enc = WHM_LIVE_ENC_JPEG;
            else if (strcmp(v, "rle")) enc_bad = true;
        }
        (void)q_ll(q, "direct", &dflag);
        if (q_ll(q, "due", &ddue)) {
            member = true;
            dbad = !via_get(q, via) || !q_ll(q, "seq", &dseq) || dseq < 1 ||
                   dseq > 0xFFFFFFFFLL || ddue <= 0 || dflag;
        }
    }
    size_t len = req->content_len;
    char msg[160];
    if (dbad)
        return refuse(req, "400 Bad Request", "a direct frame takes due (the "
                      "ingest's tsf), via (its name) and seq, and not direct=1");
    if (w < 1 || w > WHM_MEDIA_MAX_W || hh < 1 || hh > WHM_MEDIA_MAX_H)
        return refuse(req, "400 Bad Request", "w must be 1.."
                      S(WHM_MEDIA_MAX_W) " and h 1.." S(WHM_MEDIA_MAX_H));
    if (sx != -1) {                       /* (rc8) a strip */
        if (sx < 0 || sx + w > WHM_MEDIA_MAX_W)
            return refuse(req, "400 Bad Request", "x (the strip's first "
                          "column) must be 0.." S(WHM_MEDIA_MAX_W) " - w");
        if (!member && !dflag)
            return refuse(req, "400 Bad Request", "a strip (x=) goes only "
                          "on the direct lane - a relayed frame is every "
                          "panel's, whole");
        const long xoff = (long)whm_ui_strip_idx() * 64;
        if (sx > xoff || sx + w <= xoff) {
            snprintf(msg, sizeof(msg), "strip mismatch: this strip is "
                     "columns %lld..%lld, this panel shows %ld..%ld (its "
                     "strip %u)", sx, sx + w - 1, xoff, xoff + 63,
                     (unsigned)whm_ui_strip_idx());
            return refuse(req, "409 Conflict", msg);
        }
    }
    if (pts < 0 || pts > 0xFFFFFFFFLL)
        return refuse(req, "400 Bad Request",
                      "pts (ms) missing or out of range");
    if (enc_bad)
        return refuse(req, "400 Bad Request", "e must be jpeg or rle");
    if (!len) return refuse(req, "400 Bad Request", "empty body");
    uint32_t cap = whm_media_frame_max(enc, (uint16_t)w, (uint16_t)hh);
    if (len > cap) {
        snprintf(msg, sizeof(msg), "frame %u B > %u B, the most a %s frame "
                 "of %ld x %ld may be", (unsigned)len, (unsigned)cap,
                 enc == WHM_LIVE_ENC_JPEG ? "JPEG" : "RLE", w, hh);
        return refuse(req, "413 Payload Too Large", msg);
    }
    uint8_t key[16];
    peer_key(req, key);
    int64_t up = esp_timer_get_time();
    if (cast_other(key, up))
        return refuse(req, "409 Conflict", "another client is casting to "
                      "this panel (it frees after 3 s idle)");
    if (member && !via_known(via))           /* (rc7) */
        return refuse(req, "409 Conflict", VIA_UNKNOWN);
    if (whm_wifi_tsf_now() <= 0)
        return refuse(req, "503 Service Unavailable",
                      "no show clock (TSF) on this panel - is it on Wi-Fi?");
    static uint32_t seq;
    if (!seq) seq = esp_random() | 1;
    int slot;
    uint8_t *buf = whm_sync_live_take(1000, &slot);
    if (!buf)
        return refuse(req, "503 Service Unavailable", "no buffer for the "
                      "frame (PSRAM) - retry");
    int64_t u0 = esp_timer_get_time();
    if (!recv_all(req, buf, len)) {
        whm_sync_live_drop(slot);
        return ESP_FAIL;
    }
    int64_t u1 = esp_timer_get_time();
    if (!whm_media_frame_check(enc, buf, (uint32_t)len, (uint16_t)w,
                               (uint16_t)hh)) {
        whm_sync_live_drop(slot);
        return send_code(req, "400 Bad Request", enc == WHM_LIVE_ENC_JPEG
                         ? "the body is not a baseline JPEG of exactly w x h "
                           "(8-bit, 1 or 3 components, one scan; docs/MEDIA.md)"
                         : "the body is not RLE of exactly w x h pixels "
                           "(docs/MEDIA.md)");
    }
    for (int k = 0; k < 50 && !whm_media_live_ready(); k++)
        vTaskDelay(pdMS_TO_TICKS(10));       /* the UI task allocates it */
    if (!whm_media_live_ready()) {
        whm_sync_live_drop(slot);
        return send_code(req, "503 Service Unavailable",
                         "live ring not ready (PSRAM) - retry");
    }
    if (member) {                            /* (rc7) the sender sent it here */
        int drc = whm_media_live_direct(via, (uint32_t)dseq, enc, (uint16_t)w,
                                        (uint16_t)hh, sx > 0 ? (uint16_t)sx : 0,
                                        (int64_t)ddue, buf,
                                        (uint32_t)len);
        whm_sync_live_drop(slot);
        if (drc < 0) {
            if (drc == WHM_LV_E_MUTED)
                return send_code(req, "409 Conflict", "stopped on this panel "
                                 "('media live' there, or pause 3 s)");
            if (drc == WHM_LV_E_SENDER || drc == WHM_LV_E_OTHER) {
                whm_media_stats_t ms;
                whm_media_stats(&ms);
                snprintf(msg, sizeof(msg), "%.15s is casting to the fleet - "
                         "wait until it idles 3 s (one lane)", ms.sender);
                return send_code(req, "409 Conflict", msg);
            }
            if (drc == WHM_LV_E_LATE || drc == WHM_LV_E_AHEAD) {
                snprintf(msg, sizeof(msg), "%s: due %+d ms here", drc ==
                         WHM_LV_E_LATE ? "late" : "too far ahead",
                         (int)((ddue - whm_wifi_tsf_now()) / 1000));
                return send_code(req, "503 Service Unavailable", msg);
            }
            if (drc != WHM_LV_E_DUP) {
                snprintf(msg, sizeof(msg), "frame not queued (%s)",
                         drc == WHM_LV_E_FULL ? "ring full" :
                         drc == WHM_LV_E_NORING ? "no ring" :
                         drc == WHM_LV_E_SHAPE ? "shape" : "clock");
                return send_code(req, "503 Service Unavailable", msg);
            }
        }
        cast_note(key, up);
        whm_media_note_upload(enc, (uint32_t)len, (uint32_t)(u1 - u0), 0);
        snprintf(msg, sizeof(msg), "ok seq %lu, due +%d ms, %s %lu B %s; direct, "
                 "via %s\n", (unsigned long)dseq,
                 (int)((ddue - whm_wifi_tsf_now()) / 1000),
                 enc == WHM_LIVE_ENC_JPEG ? "jpeg" : "rle", (unsigned long)len,
                 drc == WHM_LV_E_DUP ? "had already" : "queued", via);
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, msg);
    }
    int64_t w0 = esp_timer_get_time();
    bool idle = whm_sync_live_idle(1000);    /* the frame before: out */
    uint32_t wait_us = (uint32_t)(esp_timer_get_time() - w0);
    if (!idle) {
        whm_sync_live_drop(slot);
        return send_code(req, "503 Service Unavailable", "the fan-out is "
                         "still sending the frame before (1 s) - retry");
    }
    int64_t due = whm_media_live_stamp((uint32_t)pts);
    uint32_t sq = ++seq;
    int rc = whm_media_live_local(sq, enc, (uint16_t)w, (uint16_t)hh,
                                  sx > 0 ? (uint16_t)sx : 0, due,
                                  buf, (uint32_t)len);
    if (rc < 0) {
        whm_sync_live_drop(slot);
        if (rc == WHM_LV_E_MUTED)
            return send_code(req, "409 Conflict", "stopped on this panel "
                             "('media live' there, or pause 3 s)");
        if (rc == WHM_LV_E_SENDER || rc == WHM_LV_E_OTHER) {
            whm_media_stats_t ms;
            whm_media_stats(&ms);
            snprintf(msg, sizeof(msg), "%.15s is casting to the fleet - cast "
                     "there, or wait until it idles 3 s (one lane)",
                     rc == WHM_LV_E_OTHER ? ms.other : ms.sender);
            return send_code(req, "409 Conflict", msg);
        }
        if (rc == WHM_LV_E_LATE) {           /* (rc9) a stall: the line kept */
            snprintf(msg, sizeof(msg), "late: due %+d ms - it came after a stall; "
                     "the line is kept, the next frame is on time",
                     (int)((due - whm_wifi_tsf_now()) / 1000));
            return send_code(req, "503 Service Unavailable", msg);
        }
        snprintf(msg, sizeof(msg), "frame not queued (%s)",
                 rc == WHM_LV_E_FULL ? "ring full - lower the fps" :
                 rc == WHM_LV_E_NORING ? "no ring" : "clock");
        return send_code(req, "503 Service Unavailable", msg);
    }
    cast_note(key, up);
    whm_media_note_upload(enc, (uint32_t)len, (uint32_t)(u1 - u0), wait_us);
    if (dflag) {                             /* (rc7) the sender sends it on */
        whm_sync_live_drop(slot);
        whm_media_note_direct();
        snprintf(msg, sizeof(msg), "ok seq %lu, due +%d ms, tsf %lld, %s %lu B "
                 "queued; direct: nothing sent on\n", (unsigned long)sq,
                 (int)((due - whm_wifi_tsf_now()) / 1000), (long long)due,
                 enc == WHM_LIVE_ENC_JPEG ? "jpeg" : "rle", (unsigned long)len);
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, msg);
    }
    whm_sync_live_give(slot, sq, enc, (uint16_t)w, (uint16_t)hh,
                       (uint32_t)pts, due, (uint32_t)len);
    /* An RLE frame of video (~48 KB for three panels) takes ~0.4 s to go
       out on the bench's air - its whole due budget. Its reply waits for
       that, as every frame's did until rc3: the sender's next frame then
       comes fresh, its pts now, with the whole budget. Replied at once, it
       would wait here for that fan-out instead, its due stamped from a pts
       0.4 s old - late everywhere but here (the video harness's bench-air:
       rc2's way 16% of the frames on the other panels, this way none). A
       JPEG frame is out in a few ms; it is replied at once, and the next
       one's upload overlaps its air. */
    if (enc == WHM_LIVE_ENC_RLE) {
        (void)whm_sync_live_idle(1000);
        rle_air_tail();
    }
    /* the reply: this frame's queueing, and the last fan-out that finished
       (an RLE frame's, or one with no sender task: this frame's own) */
    whm_media_stats_t ms;
    whm_media_stats(&ms);
    char to[24];
    if (!ms.fan_n) snprintf(to, sizeof(to), "none yet");
    else if (ms.fan_peers > 0) snprintf(to, sizeof(to), "unicast x%ld",
                                        (long)ms.fan_peers);
    else snprintf(to, sizeof(to), "%s", ms.fan_peers == 0 ? "broadcast"
                  : "FAN-OUT FAILED");
    snprintf(msg, sizeof(msg), "ok seq %lu, due +%d ms, %s %lu B queued; "
             "last fan-out: %s, %.0f ms, due %+ld ms\n", (unsigned long)sq,
             (int)((due - whm_wifi_tsf_now()) / 1000),
             enc == WHM_LIVE_ENC_JPEG ? "jpeg" : "rle", (unsigned long)len,
             to, ms.fan_us / 1000.0, (long)ms.fan_margin_ms);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

/* POST /stream/audio?sid=&s=&pts=&n=[&skip=] (0.76.0-rc4; docs/MEDIA.md)
   - the cast's SOUND beside its frames: n (1..10) Opus packets, 48 kHz
   stereo, 20 ms each, as n x (u16 little-endian length, packet). sid: the
   sender's stream (a random 32-bit number per start); s: the stream's
   sample index of the first packet's first sample; pts: that sample's
   time on the frames' clock, in us (the frames' pts is ms on the same
   clock and origin); skip: the encoder's pre-skip (OpusHead; libopus
   312). The bundle is due on the frames' own anchor (whm_media.c ONE
   LANE, ONE CLOCK); this panel plays its copy (mp3_player.c, MODE L) and
   the live sender takes it to the others (type 20). The same token, the
   same one casting client, as /stream/frame. A bundle whose due is under
   60 ms away is refused (503 late: it would be concealed everywhere -
   send smaller ones); the reply says how far ahead it is due, which the
   page plays its own copy by. */
#define LA_MIN_LEAD_US 60000LL
static esp_err_t h_audio(httpd_req_t *req)
{
    stream_nodelay(req);
    if (!tok_ok(req))
        return refuse(req, "401 Unauthorized", TOK_REFUSAL);
    char q[224], v[24];
    long long sid = -1, s0 = -1, pts = -1, npk = 0, skip = 0;
    long long ddue = -1, dflag = 0;           /* (rc7) the direct lane */
    char via[16] = "";
    bool member = false, dbad = false;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        (void)q_ll(q, "direct", &dflag);
        if (q_ll(q, "due", &ddue)) {
            member = true;
            dbad = !via_get(q, via) || ddue <= 0 || dflag;
        }
        if (httpd_query_key_value(q, "sid", v, sizeof(v)) == ESP_OK)
            sid = strtoll(v, NULL, 10);
        if (httpd_query_key_value(q, "s", v, sizeof(v)) == ESP_OK)
            s0 = strtoll(v, NULL, 10);
        if (httpd_query_key_value(q, "pts", v, sizeof(v)) == ESP_OK)
            pts = strtoll(v, NULL, 10);
        if (httpd_query_key_value(q, "n", v, sizeof(v)) == ESP_OK)
            npk = strtoll(v, NULL, 10);
        if (httpd_query_key_value(q, "skip", v, sizeof(v)) == ESP_OK)
            skip = strtoll(v, NULL, 10);
    }
    size_t len = req->content_len;
    char msg[200];
    if (dbad)
        return refuse(req, "400 Bad Request", "a direct bundle takes due (the "
                      "ingest's tsf) and via (its name), and not direct=1");
    if (sid < 0 || sid > 0xFFFFFFFFLL)
        return refuse(req, "400 Bad Request", "sid (the stream, 32-bit) missing");
    if (s0 < 0 || s0 > (1LL << 52))
        return refuse(req, "400 Bad Request",
                      "s (the first sample's index) missing or out of range");
    if (pts < 0 || pts > (1LL << 52))
        return refuse(req, "400 Bad Request",
                      "pts (us, the frames' clock) missing or out of range");
    if (npk < 1 || npk > WHM_LA_POST_MAX)
        return refuse(req, "400 Bad Request", "n (packets) must be 1.."
                      S(WHM_LA_POST_MAX));
    if (skip < 0 || skip > WHM_LA_SKIP_MAX)
        return refuse(req, "400 Bad Request", "skip (the encoder's pre-skip) "
                      "must be 0.." S(WHM_LA_SKIP_MAX));
    if (!len) return refuse(req, "400 Bad Request", "empty body");
    if (len > WHM_LA_BODY_MAX)
        return refuse(req, "413 Payload Too Large", "more than n packets of "
                      "at most " S(WHM_LA_PKT_MAX) " B can be");
    uint8_t key[16];
    peer_key(req, key);
    int64_t up = esp_timer_get_time();
    if (cast_other(key, up))
        return refuse(req, "409 Conflict", "another client is casting to "
                      "this panel (it frees after 3 s idle)");
    if (member && !via_known(via))           /* (rc7) */
        return refuse(req, "409 Conflict", VIA_UNKNOWN);
    if (whm_wifi_tsf_now() <= 0)
        return refuse(req, "503 Service Unavailable",
                      "no show clock (TSF) on this panel - is it on Wi-Fi?");
    EXT_RAM_BSS_ATTR static uint8_t s_ab[WHM_LA_BODY_MAX];   /* httpd's */
    if (!recv_all(req, s_ab, len)) return ESP_FAIL;
    if (!whm_la_bundle_ok(s_ab, (int)len, (int)npk))
        return send_code(req, "400 Bad Request", "the body is not n Opus "
                         "packets of 20 ms at 48 kHz, each a little-endian "
                         "u16 length then the packet (docs/MEDIA.md)");
    const char *me = member ? via : whm_sync_node_name();   /* (rc7) whose lane */
    int g = whm_media_live_audio_gate(me);
    if (g == WHM_LV_E_MUTED)
        return send_code(req, "409 Conflict", "stopped on this panel "
                         "('media live' there, or pause 3 s)");
    if (g) {
        whm_media_stats_t ms;
        whm_media_stats(&ms);
        snprintf(msg, sizeof(msg), "%.15s is casting to the fleet - cast "
                 "there, or wait until it idles 3 s (one lane)", ms.other);
        return send_code(req, "409 Conflict", msg);
    }
    int64_t due = member ? (int64_t)ddue : whm_media_live_stamp_audio(pts);
    int64_t now = whm_wifi_tsf_now();
    if (due <= 0 || now <= 0)
        return send_code(req, "503 Service Unavailable", "no show clock");
    /* (rc7) a direct bundle comes after the ingest stamped it: it may
       arrive with less ahead than 60 ms and still be played (the pump only
       needs a packet before its due) - only one already due is refused */
    if (due > now + WHM_LIVE_AHEAD_MS * 1000LL) {   /* (rc9) the slots' reach */
        snprintf(msg, sizeof(msg), "too far ahead: this sound is due in %+d ms - "
                 "at most %d", (int)((due - now) / 1000), WHM_LIVE_AHEAD_MS);
        return send_code(req, "503 Service Unavailable", msg);
    }
    if (member ? due < now : due < now + LA_MIN_LEAD_US) {
        snprintf(msg, sizeof(msg), "late: this sound is due in %+d ms - "
                 "under %d ms, it would be concealed on every panel (send "
                 "smaller bundles)", (int)((due - now) / 1000),
                 (int)(LA_MIN_LEAD_US / 1000));
        return send_code(req, "503 Service Unavailable", msg);
    }
    cast_note(key, up);
    whm_la_rx(me, (uint32_t)sid, s0, due, (uint16_t)skip, s_ab, (int)len,
              (int)npk);                    /* this panel's own copy */
    int dg = member || dflag ? 0 :          /* (rc7) direct: nothing sent on */
             whm_sync_live_audio_put((uint32_t)sid, s0, due, (uint16_t)skip,
                                     s_ab, (int)len, (int)npk);
    whm_la_stats_t as;
    whm_la_stats(&as);
    static const char *k_st[] = { "off", "starting", "playing", "busy" };
    char tail[64];
    if (member) snprintf(tail, sizeof(tail), "direct, via %s", via);
    else if (dflag) snprintf(tail, sizeof(tail), "tsf %lld, direct: nothing sent on",
                             (long long)due);
    else strlcpy(tail, dg < 0 ? "NOT SENT ON (the sender's queue is full)" :
                       dg == 0 ? "no datagram" : "sent on", sizeof(tail));
    snprintf(msg, sizeof(msg), "ok sound %d packets, due +%d ms; here: %s%s%s"
             "%s; %s\n", (int)npk, (int)((due - now) / 1000),
             k_st[as.state & 3], as.state == 3 ? " (" : "",
             as.state == 3 ? as.busy : "", as.state == 3 ? ")" : "", tail);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

/* ---- (0.76.0-rc11) THE STREAM: POST /stream/push?via=<the lane's name>
   (the token) - a cast's frames and sound to this panel as ONE long upload,
   record after record, and nothing waited for.

   THE STALL IT ENDS (the owner's rc9 and rc10 probes; AUDIT, "0.76.0-rc11").
   Until rc11 every frame and bundle was a request of its own, and whmcast
   sent the next when the reply to the last had come. The panel took the
   frame on time (its reply said the due left); the reply itself did not
   always arrive - on the bench 1-2% of the panel's packets to the computer
   are lost in a good run and 10-25% in a bad one, the other direction 0-3%
   - and a lost reply is sent again only when lwIP's retransmission timer
   fires: 1.0-1.5 s (three 500 ms ticks). Every hold in the probes' logs
   ends on that panel's own 500 ms grid, its frames' and its sound's
   connection released in the same instant, ~1.45 s after it began: a few
   frames, a lost reply, 1.45 s, again - a cast of 400 frames drew 38. No
   lead covers holds that come back to back (the ring's reach is 1.5 s).
   Here the panel answers nothing a frame waits for: what flows back is
   TCP's own ACKs (cumulative - a lost one is covered by the next) and a
   line of counters five times a second, written only if the socket takes
   it at once. A lost packet of the upload is the sender's to resend, and
   Linux does in tens of ms - inside the lead.

   The request: Content-Length as large as the cast may be (whmcast: 1 GiB,
   then a new stream); the body is records, each a 32-byte header (little-
   endian) and its payload:
       0  'W' 'P'      2  kind (1 frame, 2 sound, 0 nothing, 255 the end -
                          its due the TSF at which the cast is over)
       3  0            4  u32 payload bytes       8  i64 due (the TSF, us)
     a frame:  16 u32 seq   20 u32 pts (ms)   24 u16 w   26 u16 h
               28 u16 x (the strip's first column; 0xFFFF: the whole frame)
               30 u8 1 JPEG / 0 RLE          31 0
     a sound:  16 u32 sid   20 u16 skip   22 u16 packets   24 i64 s (the
               first sample's index)
   - what POST /stream/frame and /stream/audio take with due, via and seq
   (the sender keeps the clock: rc9), by the same checks, into the same
   lane. The reply starts at once and never ends while the stream is open:
   "whm-push 1 <name> strip <n>", then every 200 ms that something came
       s <last seq> f <taken> <had already> <late> <ring full> <bad>
         <other> l <frames since the line before, taken or late> <their
         least due left, ms - a late one's is negative> <its mean> a
         <bundles taken> <late> <bad> t <the TSF now>
   (counts since the stream opened), "x <why>" when the lane refuses this sender (at most one a
   second), and "end <why>" as it closes. One stream a panel: the same
   client opening another ends the one before (its connection broke); any
   other client is refused while a cast is on, as ever. It runs on a task
   of its own (a PSRAM stack, as /fw's; made once and kept): the server's
   one task stays free for the status, the clock and every other request. */
#define PUSH_HDR      32
#define PUSH_STACK    5120
#define PUSH_IDLE_US  5000000LL        /* nothing whole this long: it ends */
#define PUSH_TICK_US  200000LL         /* the counters' line */
enum { PK_NOP = 0, PK_FRAME = 1, PK_SOUND = 2, PK_END = 255 };
typedef struct {
    uint32_t f_ok, f_dup, f_late, f_full, f_bad, f_other;
    uint32_t a_ok, a_late, a_bad, a_other;
    uint32_t seq, recs;
    uint64_t bytes;
} push_cnt_t;
typedef struct { httpd_req_t *r; char via[16]; uint8_t key[16]; } push_job_t;
static portMUX_TYPE s_push_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    bool open, stop;
    uint32_t streams;                   /* opened since boot */
    push_cnt_t c;                       /* the open one's, or the last's */
    char who[20], why[40];
} s_push;
/* the stream's own buffer (PSRAM): a bundle's payload, and where a payload
   that is not kept is read away. Never the server's drain buffer - that is
   the server task's, and it writes a status into it meanwhile */
EXT_RAM_BSS_ATTR static uint8_t s_push_buf[WHM_LA_BODY_MAX];

static uint32_t rd32(const uint8_t *p)
{ return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static int64_t rd64(const uint8_t *p)
{ return (int64_t)((uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32); }

typedef struct {
    httpd_req_t *r;
    int fd;
    char via[16];
    uint8_t key[16];
    push_cnt_t c;
    int64_t last_rec_us, last_line_us, last_x_us;
    int32_t left_min;
    int64_t left_sum;
    uint32_t left_n;
    bool dirty;
    char ob[320];                       /* lines the socket has not taken */
    int ob_n;
    uint8_t pre[128];                   /* what the server read past the headers */
    int pre_n, pre_off;
    const char *end;                    /* why it ends (NULL: it goes on) */
} push_t;

/* the lines back: only what the socket takes now - never waited for */
static void push_flush(push_t *p)
{
    while (p->ob_n > 0) {
        int n = send(p->fd, p->ob, (size_t)p->ob_n, MSG_DONTWAIT);
        if (n <= 0) return;             /* full, or gone: the reads will say */
        memmove(p->ob, p->ob + n, (size_t)(p->ob_n - n));
        p->ob_n -= n;
    }
}
static void push_say(push_t *p, const char *line)
{
    int n = (int)strlen(line);
    push_flush(p);
    if (n > (int)sizeof(p->ob) - p->ob_n) return;   /* the counts are since
                                           the start: the next line has them */
    memcpy(p->ob + p->ob_n, line, (size_t)n);
    p->ob_n += n;
    push_flush(p);
}
static void push_tick(push_t *p, bool force)
{
    int64_t up = esp_timer_get_time();
    portENTER_CRITICAL(&s_push_mux);
    s_push.c = p->c;
    bool stop = s_push.stop;
    portEXIT_CRITICAL(&s_push_mux);
    if (stop && !p->end) p->end = "a new stream took its place";
    if (!p->end && up - p->last_rec_us > PUSH_IDLE_US) p->end = "idle";
    if (!force && (!p->dirty || up - p->last_line_us < PUSH_TICK_US)) {
        push_flush(p);
        return;
    }
    char l[200];
    snprintf(l, sizeof(l), "s %lu f %lu %lu %lu %lu %lu %lu l %lu %ld %ld a %lu %lu %lu t "
             "%lld\n", (unsigned long)p->c.seq, (unsigned long)p->c.f_ok,
             (unsigned long)p->c.f_dup, (unsigned long)p->c.f_late,
             (unsigned long)p->c.f_full, (unsigned long)p->c.f_bad,
             (unsigned long)p->c.f_other, (unsigned long)p->left_n,
             (long)(p->left_n ? p->left_min : 0),
             (long)(p->left_n ? p->left_sum / p->left_n : 0),
             (unsigned long)p->c.a_ok, (unsigned long)p->c.a_late,
             (unsigned long)(p->c.a_bad + p->c.a_other),
             (long long)whm_wifi_tsf_now());
    push_say(p, l);
    p->last_line_us = up;
    p->left_n = 0;
    p->left_sum = 0;
    p->dirty = false;
}
/* the lane refuses this sender: said at most once a second */
static void push_x(push_t *p, const char *why)
{
    int64_t up = esp_timer_get_time();
    if (p->last_x_us && up - p->last_x_us < 1000000LL) return;
    p->last_x_us = up;
    char l[160];
    snprintf(l, sizeof(l), "x %.150s\n", why);
    push_say(p, l);
}
/* THE SOCKET ITSELF, not httpd_req_recv: the server's read posts an event
   to the system's event loop for every call (IDF 5.5: an allocation and a
   queue send each, no way to turn it off) and logs a warning for every
   read that times out - and this one times out by design, every 100 ms the
   sender is quiet, to look at the counters' line and the end. What the
   server had read past the headers (its parser reads in blocks of 128
   bytes; it calls a POST's handler once the body's first byte is there) is
   taken from it once, at the start (push_task), and served first.
   > 0: bytes; 0: the sender closed; -1: nothing yet; -2: it broke */
static int push_recv(push_t *p, uint8_t *buf, size_t want)
{
    if (p->pre_off < p->pre_n) {
        size_t n = (size_t)(p->pre_n - p->pre_off);
        if (n > want) n = want;
        memcpy(buf, p->pre + p->pre_off, n);
        p->pre_off += (int)n;
        return (int)n;
    }
    int n = recv(p->fd, buf, want, 0);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : -2;
    return n;
}
/* len bytes into buf (NULL: read and dropped); false: the stream is over
   (p->end says why). The socket's read waits 100 ms at most, so the
   counters' line and the end are looked at between */
static bool push_rd(push_t *p, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        size_t want = len - got;
        if (!buf && want > sizeof(s_push_buf)) want = sizeof(s_push_buf);
        int n = push_recv(p, buf ? buf + got : s_push_buf, want);
        if (n == -1) {
            push_tick(p, false);
            if (p->end) return false;
            continue;
        }
        if (n <= 0) { p->end = n == 0 ? "the sender closed" : "the connection broke"; return false; }
        got += (size_t)n;
        if (got < len) {                /* a long payload: look between */
            push_tick(p, false);
            if (p->end) return false;
        }
    }
    return true;
}
/* a frame's record: h_frame's checks for a frame with due, via and seq */
static bool push_frame(push_t *p, const uint8_t *h, uint32_t len, int64_t due)
{
    uint32_t seq = rd32(h + 16);
    uint16_t w = rd16(h + 24), hh = rd16(h + 26), x = rd16(h + 28);
    uint8_t enc = h[30] == 1 ? WHM_LIVE_ENC_JPEG : WHM_LIVE_ENC_RLE;
    bool whole = x == 0xFFFF;
    const char *x_why = NULL;
    bool bad = h[30] > 1 || !seq || due <= 0 || w < 1 || w > WHM_MEDIA_MAX_W ||
               hh < 1 || hh > WHM_MEDIA_MAX_H ||
               (!whole && (uint32_t)x + w > WHM_MEDIA_MAX_W) ||
               len > whm_media_frame_max(enc, w, hh);
    if (!bad && !whole) {
        const long xoff = (long)whm_ui_strip_idx() * 64;
        if (x > xoff || (long)x + w <= xoff) x_why = "409 strip mismatch: this "
            "panel does not show those columns";
    }
    if (!bad && !x_why && whm_wifi_tsf_now() <= 0)
        x_why = "503 no show clock (TSF) on this panel - is it on Wi-Fi?";
    int slot = -1;
    uint8_t *buf = bad || x_why ? NULL : whm_sync_live_take(200, &slot);
    int64_t u0 = esp_timer_get_time();
    if (!push_rd(p, buf, len)) {        /* its payload, whatever became of it */
        whm_sync_live_drop(slot);
        return false;
    }
    int64_t u1 = esp_timer_get_time();
    p->c.seq = seq;
    if (bad) { p->c.f_bad++; return true; }
    if (x_why) { p->c.f_other++; push_x(p, x_why); return true; }
    if (!buf) { p->c.f_other++; push_x(p, "503 no buffer for the frame (PSRAM)"); return true; }
    if (!whm_media_frame_check(enc, buf, len, w, hh)) {
        whm_sync_live_drop(slot);
        p->c.f_bad++;
        return true;
    }
    for (int k = 0; k < 50 && !whm_media_live_ready(); k++)
        vTaskDelay(pdMS_TO_TICKS(10));       /* the UI task allocates it */
    if (!whm_media_live_ready()) {
        whm_sync_live_drop(slot);
        p->c.f_other++;
        push_x(p, "503 live ring not ready (PSRAM)");
        return true;
    }
    int rc = whm_media_live_direct(p->via, seq, enc, w, hh, whole ? 0 : x, due,
                                   buf, len);
    whm_sync_live_drop(slot);
    if (rc >= 0 || rc == WHM_LV_E_LATE) {   /* how far ahead it came (late: behind) -
                                           the sender's measure of the way here */
        int32_t left = (int32_t)((due - whm_wifi_tsf_now()) / 1000);
        if (!p->left_n || left < p->left_min) p->left_min = left;
        p->left_sum += left;
        p->left_n++;
    }
    if (rc == WHM_LV_E_DUP) p->c.f_dup++;
    else if (rc == WHM_LV_E_LATE) p->c.f_late++;
    else if (rc == WHM_LV_E_FULL) p->c.f_full++;
    else if (rc == WHM_LV_E_SHAPE || rc == WHM_LV_E_MISMATCH) p->c.f_bad++;
    else if (rc < 0) {
        p->c.f_other++;
        push_x(p, rc == WHM_LV_E_MUTED ? "409 stopped on this panel ('media "
               "live' there, or pause 3 s)" :
               rc == WHM_LV_E_SENDER || rc == WHM_LV_E_OTHER ? "409 another "
               "panel is casting to the fleet - wait until it idles 3 s (one lane)" :
               rc == WHM_LV_E_AHEAD ? "503 too far ahead: a due past this "
               "panel's reach" : "503 frame not queued (no ring, or the clock)");
    } else {
        p->c.f_ok++;
        whm_media_note_upload(enc, len, (uint32_t)(u1 - u0), 0);
    }
    if (rc >= 0 || rc == WHM_LV_E_DUP || rc == WHM_LV_E_LATE) cast_note(p->key, esp_timer_get_time());
    return true;
}
/* a sound's record: h_audio's checks for a bundle with due and via */
static bool push_sound(push_t *p, const uint8_t *h, uint32_t len, int64_t due)
{
    uint8_t *s_pb = s_push_buf;
    uint32_t sid = rd32(h + 16);
    uint16_t skip = rd16(h + 20), npk = rd16(h + 22);
    int64_t s0 = rd64(h + 24);
    if (!push_rd(p, s_pb, len)) return false;          /* len <= its size: run() */
    if (due <= 0 || s0 < 0 || s0 > (1LL << 52) || npk < 1 || npk > WHM_LA_POST_MAX ||
        skip > WHM_LA_SKIP_MAX || !whm_la_bundle_ok(s_pb, (int)len, (int)npk)) {
        p->c.a_bad++;
        return true;
    }
    int64_t now = whm_wifi_tsf_now();
    int g = whm_media_live_audio_gate(p->via);
    if (g || now <= 0) {
        p->c.a_other++;
        push_x(p, now <= 0 ? "503 no show clock (TSF) on this panel" :
               g == WHM_LV_E_MUTED ? "409 stopped on this panel ('media live' "
               "there, or pause 3 s)" : "409 another panel is casting to the "
               "fleet - wait until it idles 3 s (one lane)");
        return true;
    }
    if (due < now || due > now + WHM_LIVE_AHEAD_MS * 1000LL) {
        p->c.a_late++;                  /* already due, or past the slots' reach */
        return true;
    }
    whm_la_rx(p->via, sid, s0, due, skip, s_pb, (int)len, (int)npk);
    p->c.a_ok++;
    cast_note(p->key, esp_timer_get_time());
    return true;
}
/* one stream, start to end - on THE task (push_task): the one task that
   ever touches s_p */
static void push_complete_work(void *arg)     /* on the server's task */
{
    httpd_req_async_handler_complete((httpd_req_t *)arg);
}
static void push_run(const push_job_t *j)
{
    EXT_RAM_BSS_ATTR static push_t s_p;
    push_t *p = &s_p;
    memset(p, 0, sizeof(*p));
    p->r = j->r;
    p->fd = httpd_req_to_sockfd(j->r);
    memcpy(p->via, j->via, sizeof(p->via));
    memcpy(p->key, j->key, sizeof(p->key));
    httpd_handle_t hd = p->r->handle;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 }, tv0 = { 0 };
    socklen_t tl = sizeof(tv0);
    getsockopt(p->fd, SOL_SOCKET, SO_RCVTIMEO, &tv0, &tl);
    setsockopt(p->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    p->last_rec_us = esp_timer_get_time();
    {   /* the server's own buffer, once (push_recv) */
        int n = httpd_req_recv(p->r, (char *)p->pre, sizeof(p->pre));
        p->pre_n = n > 0 ? n : 0;
    }
    char l[120];
    snprintf(l, sizeof(l), "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
             "Connection: close\r\n\r\nwhm-push 1 %s strip %u\n",
             whm_sync_node_name(), (unsigned)whm_ui_strip_idx());
    push_say(p, l);
    uint8_t h[PUSH_HDR];
    while (!p->end) {
        if (!push_rd(p, h, PUSH_HDR)) break;
        uint32_t len = rd32(h + 4);
        if (h[0] != 'W' || h[1] != 'P' || h[3] ||
            (h[2] == PK_FRAME ? !len || len > WHM_MEDIA_FRAME_MAX :
             h[2] == PK_SOUND ? !len || len > WHM_LA_BODY_MAX :
             h[2] == PK_NOP || h[2] == PK_END ? len != 0 : true)) {
            p->end = "not a record (the stream is out of step)";
            break;
        }
        p->c.recs++;
        p->c.bytes += PUSH_HDR + len;
        p->last_rec_us = esp_timer_get_time();
        if (h[2] == PK_END) {           /* its due: when the cast is over on
                                           every panel (0: not said) */
            whm_media_live_end(p->via, rd64(h + 8));
            p->end = "the end";
            break;
        }
        if (h[2] == PK_FRAME && !push_frame(p, h, len, rd64(h + 8))) break;
        if (h[2] == PK_SOUND && !push_sound(p, h, len, rd64(h + 8))) break;
        p->last_rec_us = esp_timer_get_time();
        p->dirty = true;
        push_tick(p, false);
    }
    push_tick(p, true);
    snprintf(l, sizeof(l), "end %.100s\n", p->end ? p->end : "?");
    push_say(p, l);
    bool tidy = p->end && !strcmp(p->end, "the end");
    char who[20];
    peer_str(p->r, who, sizeof(who));
    printf("push: %s's stream ended (%s) - %lu frames taken, %lu late, %lu had "
           "already, %lu refused; %lu bundles\n", who, p->end ? p->end : "?",
           (unsigned long)p->c.f_ok, (unsigned long)p->c.f_late,
           (unsigned long)p->c.f_dup,
           (unsigned long)(p->c.f_full + p->c.f_bad + p->c.f_other),
           (unsigned long)p->c.a_ok);
    /* a sender that is still there and still sending (it lost step, or went
       quiet) gets the last lines: FIN first, then read away until it closes
       (1.5 s) - a close with unread bytes is a reset. Not one that is gone,
       or whose next stream waits for this one's end (h_push) */
    bool gone = p->end && (!strcmp(p->end, "the sender closed") ||
                           !strcmp(p->end, "the connection broke") ||
                           !strcmp(p->end, "a new stream took its place"));
    if (!tidy && !gone) {
        shutdown(p->fd, SHUT_WR);
        int64_t until = esp_timer_get_time() + 1500000;
        while (esp_timer_get_time() < until) {
            int n = recv(p->fd, s_push_buf, sizeof(s_push_buf), 0);
            if (n == 0) break;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
        }
    }
    setsockopt(p->fd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
    int fd = p->fd;
    httpd_req_t *r = p->r;
    /* the body's rest is no request: the session is closed, and only then
       is the request given back - both as the server task's own work, in
       that order. Given back from here at once, the server could look at
       the socket again (a sender still flushing records) before the close
       it had queued came up behind an older message: records read as a
       request, the session deleted, its slot taken by a new connection -
       and the close, late, deleting that one (the review of 2026-12-01,
       F7: needs an OTA pull's message in the queue at a stream's end) */
    (void)httpd_sess_trigger_close(hd, fd);
    if (httpd_queue_work(hd, push_complete_work, r) != ESP_OK)
        httpd_req_async_handler_complete(r);
    portENTER_CRITICAL(&s_push_mux);          /* the last thing: the next one may
                                                 start (h_push waits for this) */
    s_push.c = p->c;
    strlcpy(s_push.why, p->end ? p->end : "?", sizeof(s_push.why));
    s_push.open = false;
    s_push.stop = false;
    portEXIT_CRITICAL(&s_push_mux);
}
/* THE task: made at the first stream and kept (its stack is PSRAM's; a
   task that deletes itself needs a helper task from internal RAM each time
   - IDF aborts if it cannot make one - and a stream opens on every cast).
   It sleeps until h_push leaves it a stream (s_push_job) */
static TaskHandle_t s_push_th;
static push_job_t s_push_job;
static bool s_push_job_set;
static void push_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        push_job_t j;
        bool have;
        portENTER_CRITICAL(&s_push_mux);
        have = s_push_job_set;
        j = s_push_job;
        s_push_job_set = false;
        portEXIT_CRITICAL(&s_push_mux);
        if (have) push_run(&j);
    }
}
/* a stream refused: the answer and the close - its body is never read away
   (refuse() reads a refused upload's body, up to 64 MiB and 60 s, so the
   client gets the reason instead of a reset: a stream's sender does not
   stop to listen, and one that named a Content-Length under 64 MiB would
   have held the server's only task for the minute, every 0.25 s again -
   the review of 2026-12-01, F3. whmcast names 1 GiB) */
static esp_err_t push_refuse(httpd_req_t *r, const char *status, const char *msg)
{
    httpd_resp_set_hdr(r, "Connection", "close");
    send_code(r, status, msg);
    linger_close(r);
    return ESP_FAIL;                       /* httpd closes the session */
}

static esp_err_t h_push(httpd_req_t *req)
{
    stream_nodelay(req);
    if (!tok_ok(req))
        return push_refuse(req, "401 Unauthorized", TOK_REFUSAL);
    char q[96], via[16] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK || !via_get(q, via))
        return push_refuse(req, "400 Bad Request", "a stream takes via (the lane's "
                      "name: a panel of the fleet)");
    if (req->content_len < PUSH_HDR)
        return push_refuse(req, "400 Bad Request", "a stream's Content-Length is as "
                      "long as the cast may be (records: docs/MEDIA.md)");
    if (!via_known(via))
        return push_refuse(req, "409 Conflict", VIA_UNKNOWN);
    uint8_t key[16];
    peer_key(req, key);
    int64_t up = esp_timer_get_time();
    if (cast_other(key, up))
        return push_refuse(req, "409 Conflict", "another client is casting to "
                      "this panel (it frees after 3 s idle)");
    /* one stream: this sender's last one ends (its connection broke, or it
       opened the next before the Content-Length ran out) */
    bool mine = false;
    for (int k = 0; k < 150 && !mine; k++) {
        portENTER_CRITICAL(&s_push_mux);
        if (!s_push.open) { s_push.open = mine = true; s_push.stop = false; }
        else s_push.stop = true;
        portEXIT_CRITICAL(&s_push_mux);
        if (!mine) vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!mine)
        return push_refuse(req, "503 Service Unavailable", "the stream before has "
                      "not ended (1.5 s) - retry");
    if (!s_push_th && xTaskCreatePinnedToCoreWithCaps(
            push_task, "push_rx", PUSH_STACK, NULL, 5, &s_push_th, tskNO_AFFINITY,
            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_push_th = NULL;
        portENTER_CRITICAL(&s_push_mux);
        s_push.open = false;
        portEXIT_CRITICAL(&s_push_mux);
        return push_refuse(req, "503 Service Unavailable", "no memory for the "
                      "stream's task");
    }
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        portENTER_CRITICAL(&s_push_mux);
        s_push.open = false;
        portEXIT_CRITICAL(&s_push_mux);
        return push_refuse(req, "503 Service Unavailable", "no memory for the stream");
    }
    char who[20];
    peer_str(req, who, sizeof(who));
    portENTER_CRITICAL(&s_push_mux);
    s_push.streams++;
    memset(&s_push.c, 0, sizeof(s_push.c));
    s_push.why[0] = 0;
    strlcpy(s_push.who, who, sizeof(s_push.who));
    s_push_job.r = copy;
    memcpy(s_push_job.via, via, sizeof(s_push_job.via));
    memcpy(s_push_job.key, key, sizeof(s_push_job.key));
    s_push_job_set = true;
    portEXIT_CRITICAL(&s_push_mux);
    xTaskNotifyGive(s_push_th);
    return ESP_OK;                   /* the stream's task answers */
}
/* 'media status' and GET /stream/status: the stream's line */
void whm_http_push_status_text(void)
{
    push_cnt_t c;
    bool open;
    uint32_t n;
    char who[20], why[40];
    portENTER_CRITICAL(&s_push_mux);
    c = s_push.c; open = s_push.open; n = s_push.streams;
    strlcpy(who, s_push.who, sizeof(who));
    strlcpy(why, s_push.why, sizeof(why));
    portEXIT_CRITICAL(&s_push_mux);
    whm_wifi_air_line();                 /* this panel's transmissions */
    if (!n) { printf("  push: no stream yet (POST /stream/push)\n"); return; }
    printf("  push: %s from %s, streams %lu, records %lu (%llu KB): frames %lu "
           "taken, %lu had already, %lu late, %lu ring full, %lu bad, %lu other; "
           "bundles %lu taken, %lu late, %lu refused%s%s\n", open ? "open" : "closed",
           who, (unsigned long)n, (unsigned long)c.recs,
           (unsigned long long)(c.bytes / 1024), (unsigned long)c.f_ok,
           (unsigned long)c.f_dup, (unsigned long)c.f_late, (unsigned long)c.f_full,
           (unsigned long)c.f_bad, (unsigned long)c.f_other, (unsigned long)c.a_ok,
           (unsigned long)c.a_late, (unsigned long)(c.a_bad + c.a_other),
           why[0] ? "; ended: " : "", why);
}

/* ---- upload: PUT /media/<name> with the write token (0.74.2; 0.74.1 used
   a window opened by 'media recv', which let anyone on the LAN write the
   card for its length). GET /upload?n=<name>&s=<bytes> asks first: the
   same checks, no body - whmcast calls it, so a refusal costs nothing to
   send. */
static bool upload_busy(const char *name)
{
    if (whm_media_busy_name(name)) return true;
    int idx = -1;
    char fn[64];
    return whm_mp3_state(&idx) != WHM_MP3_STOPPED && idx >= 0 &&
           whm_mp3_track_fname(idx, fn, sizeof(fn)) == ESP_OK &&
           strcasecmp(fn, name) == 0;
}

static bool whm_header_ok(const char *path)
{
    uint8_t h[32];
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool ok = fread(h, 1, 32, f) == 32;
    fclose(f);
    if (!ok) return false;
    uint16_t w = (uint16_t)(h[6] | h[7] << 8);
    uint16_t hh = (uint16_t)(h[8] | h[9] << 8);
    return !memcmp(h, "WHMV", 4) && h[4] == 1 && w >= 1 &&
           w <= WHM_MEDIA_MAX_W && hh >= 1 && hh <= WHM_MEDIA_MAX_H;
}

#define NAME_REFUSAL "name: 5..63 bytes ending .whm or .mp3, no / \\ : * ? " \
    "\" < > | (spaces are fine), no leading dot or space"
/* every refusal a PUT of `len` bytes named `name` would meet before its
   first byte is written; NULL = go */
static const char *upload_refusal(httpd_req_t *r, const char *name,
                                  size_t len, const char **why)
{
    *why = NULL;
    if (!tok_ok(r)) { *why = TOK_REFUSAL; return "401 Unauthorized"; }
    if (!whm_media_name_ok(name)) { *why = NAME_REFUSAL;
                                    return "400 Bad Request"; }
    if (!len) { *why = "Content-Length (the size)"; return "411 Length Required"; }
    if (len > WHM_UPLOAD_MAX) { *why = "over 64 MiB"; return "413 Payload Too Large"; }
    if (upload_busy(name)) { *why = "that file is playing here - 'media stop' "
                             "/ 'mp3 stop' first"; return "409 Conflict"; }
    uint32_t tot = 0, fr = 0;
    if (whm_storage_stats(&tot, &fr) != ESP_OK) {
        *why = "no card here ('sd mount')";
        return "503 Service Unavailable";
    }
    /* the replaced file's room comes back, but only after the rename: ask
       for the whole size plus 1 MiB of slack */
    if ((uint64_t)fr * 1048576ULL < (uint64_t)len + 1048576ULL) {
        *why = "the card is full for that size";
        return "507 Insufficient Storage";
    }
    return NULL;
}

static esp_err_t h_upload_check(httpd_req_t *r)
{
    char *q = drain_buf();                 /* the httpd task's alone */
    char name[RAW_NAME] = "", sz[24] = "";
    if (!q || httpd_req_get_url_query_str(r, q, DRAIN_BUF) != ESP_OK ||
        httpd_query_key_value(q, "n", name, sizeof(name)) != ESP_OK) {
        return send_code(r, "400 Bad Request", "GET /upload?n=<name>&s=<bytes>");
    }
    if (httpd_query_key_value(q, "s", sz, sizeof(sz)) != ESP_OK) sz[0] = 0;
    url_dec(name);
    char *e = NULL;
    unsigned long long n = strtoull(sz, &e, 10);
    if (!sz[0] || (e && *e)) n = 0;
    const char *why, *st = upload_refusal(r, name, (size_t)(n > WHM_UPLOAD_MAX
                                          ? WHM_UPLOAD_MAX + 1ULL : n), &why);
    if (st) return send_code(r, st, why);
    return send_code(r, "200 OK", "ok - send the PUT\n");
}

static esp_err_t h_upload(httpd_req_t *r)
{
    char name[RAW_NAME];
    if (strlcpy(name, r->uri + strlen("/media/"), sizeof(name)) >=
        sizeof(name))
        return refuse(r, "400 Bad Request", NAME_REFUSAL);
    char *qm = strchr(name, '?');
    if (qm) *qm = 0;
    url_dec(name);
    size_t len = r->content_len;
    const char *why, *st = upload_refusal(r, name, len, &why);
    if (st) return refuse(r, st, why);
    static char fin[176], tmp[180];   /* the httpd task's alone: off its
                                         stack */
    const char *dir = media_dir();
    snprintf(fin, sizeof(fin), "%.100s/%.63s", dir, name);
    snprintf(tmp, sizeof(tmp), "%.170s.up", fin);
    FILE *f = fopen(tmp, "wb");
    if (!f) return refuse(r, "500 Internal Server Error",
                          "cannot create the file on the card");
    uint8_t *buf = (uint8_t *)drain_buf();
    size_t left = len;
    int tmo = 0;
    bool wr = buf != NULL;                 /* false once a write failed */
    mbedtls_sha256_context hc;
    mbedtls_sha256_init(&hc);
    mbedtls_sha256_starts(&hc, 0);
    while (buf && left > 0) {
        int n = httpd_req_recv(r, (char *)buf, left > DRAIN_BUF ? DRAIN_BUF
                                                                : left);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++tmo < 5) continue;
        if (n <= 0) break;
        tmo = 0;
        left -= (size_t)n;
        /* a failed write (card full) does not stop the READ: the rest of
           the body is taken and dropped, so the client hears the 507 and
           not a reset (0.74.1 review #1) */
        if (wr && fwrite(buf, 1, (size_t)n, f) != (size_t)n) wr = false;
        if (wr) mbedtls_sha256_update(&hc, buf, (size_t)n);
    }
    uint8_t dg[32];
    mbedtls_sha256_finish(&hc, dg);
    mbedtls_sha256_free(&hc);
    if (fclose(f) != 0) wr = false;
    if (left || !wr || !buf) {
        unlink(tmp);
        printf("upload: %s FAILED after %u of %u B%s\n", name,
               (unsigned)(len - left), (unsigned)len,
               left ? " (the client went away)" : " (write failed)");
        if (left) return ESP_FAIL;          /* nothing left to answer */
        return send_code(r, "507 Insufficient Storage",
                         "write failed on the card (full?) - nothing stored");
    }
    size_t nl = strlen(name);
    if (strcasecmp(name + nl - 4, ".whm") == 0 && !whm_header_ok(tmp)) {
        unlink(tmp);
        return send_code(r, "400 Bad Request", "not a .whm (header: magic "
                         "WHMV, version 1, size 1..512 x 1..64)");
    }
    unlink(fin);                             /* FatFs rename won't replace */
    if (rename(tmp, fin) != 0) {
        unlink(tmp);
        return send_code(r, "500 Internal Server Error", "rename failed");
    }
    /* the hash of what was stored, so a same-size replacement is never
       mistaken for the old file (0.74.1 review #6) */
    char sha[65];
    for (int i = 0; i < 32; i++) snprintf(sha + 2 * i, 3, "%02x", dg[i]);
    hc_drop(name);
    hc_put(name, (long)len, sha);
    whm_http_media_dirty();
    if (strcasecmp(name + nl - 4, ".mp3") == 0) whm_mp3_invalidate();
    printf("upload: stored %s (%u B)\n", name, (unsigned)len);
    char msg[112];
    snprintf(msg, sizeof(msg), "stored %.63s %u B\n", name, (unsigned)len);
    return send_code(r, "201 Created", msg);
}

static esp_err_t h_root(httpd_req_t *r)
{
    char node[17] = "whm";
    whm_settings_get_str("node", node, sizeof(node));
    char out[256];
    manifest_build();
    snprintf(out, sizeof(out),
             "WHM node '%s'\nfw %s\nmedia files: %d\n"
             "GET /manifest, GET /media/<file>, GET /live\n"
             "writes need the token ('http token' on the panel)\n",
             node, WHM_VERSION_STR, s_ent_n);
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_send(r, out, HTTPD_RESP_USE_STRLEN);
}

/* ---- R2: walker control - page + API. The page carries the
   Gamepad API lane: a DualSense paired to ANY phone/laptop drives
   the fleet through this very endpoint (the S3 has no BT Classic;
   the browser does the pairing for us). ---- */
static const char WALK_PAGE[] =
"<!doctype html><meta name=viewport content='width=device-width,"
"initial-scale=1'><title>WHM walk</title><body style='margin:0;"
"background:#0b0f14;color:#cfe;font:16px monospace;text-align:"
"center'><h3 style='color:#7fd'>WHM walker</h3>"
"<div style='color:#8ab'>token <input id=it size=26 "
"placeholder=\"'http token' on the panel\" style='font:14px monospace'>"
"</div>"
"<div id=g style='color:#8ab'>no gamepad - buttons work</div>"
"<div id=lt style='color:#586'></div>"
"<div style='display:grid;grid-template-columns:1fr 1fr 1fr;"
"gap:10px;max-width:420px;margin:16px auto'>"
"<button onclick=go('left')>&#9664; left</button>"
"<button onclick=go('stop')>stop</button>"
"<button onclick=go('right')>right &#9654;</button>"
"<button onclick=go('jump')>jump</button>"
"<button onclick=go('auto')>auto</button>"
"<button onclick=go('stop')>halt</button></div>"
"<style>button{padding:22px 8px;font:18px monospace;background:"
"#12202c;color:#7fd;border:1px solid #2a4;border-radius:10px}"
"button:active{background:#2a4;color:#012}</style>"
"<script>"
/* (rc7) the walker API takes the fleet's write token, as casts and uploads
   do: from #t=<token> in the link, or pasted here once (kept in this
   browser, shared with /live) */
"const $=i=>document.getElementById(i);let tok='';"
"function rt(){const m=location.hash.match(/t=([0-9a-fA-F]{24})/);"
"if(m){tok=m[1];history.replaceState(null,'',location.pathname)}"
"else{try{tok=tok||localStorage.getItem('whm_tok')||''}catch(e){}}"
"try{if(m)localStorage.setItem('whm_tok',tok)}catch(e){}$('it').value=tok}"
"rt();window.addEventListener('hashchange',rt);"
"$('it').onchange=()=>{tok=$('it').value.trim();"
"try{localStorage.setItem('whm_tok',tok)}catch(e){}};"
"async function go(v){const t0=performance.now();"
"try{const r=await fetch('/walk/'+v,{headers:tok?{'Authorization':"
"'Bearer '+tok}:{}});"
"$('lt').textContent=r.ok?'rt '+Math.round(performance.now()-t0)+'ms':"
"'REFUSED HTTP '+r.status+(r.status==401?' - paste the token above':'')"
"}catch(e){$('lt').textContent='error: '+e}}"
"let dir=0,b0=0,b9=0;"
"function poll(){const p=(navigator.getGamepads&&"
"navigator.getGamepads()[0]);"
"if(p){document.getElementById('g').textContent=p.id.slice(0,40);"
"const x=p.axes[0]||0,h=(p.axes[9]!==undefined?p.axes[9]:9);"
"let d=0;if(x<-0.35)d=1;else if(x>0.35)d=2;"
"if(d!=dir){go(d==1?'left':d==2?'right':'stop');dir=d}"
"const a=p.buttons[0]&&p.buttons[0].pressed?1:0;"
"if(a&&!b0)go('jump');b0=a;"
"const m=p.buttons[9]&&p.buttons[9].pressed?1:0;"
"if(m&&!b9)go('auto');b9=m}"
"requestAnimationFrame(poll)}poll()"
"</script>";

static esp_err_t h_walk_page(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html");
    return httpd_resp_send(r, WALK_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_walk_api(httpd_req_t *r)
{
    /* (rc7) driving the walker takes the write token, as casts and uploads
       do: until rc7 anyone on the LAN could steer the fleet's walker */
    if (!tok_ok(r))
        return refuse(r, "401 Unauthorized", TOK_REFUSAL);
    char v[16];                           /* past "/walk/", before "?" */
    strlcpy(v, r->uri + 6, sizeof(v));
    v[strcspn(v, "?")] = 0;
    uint8_t act = 255;
    if      (!strcmp(v, "auto"))  act = 0;
    else if (!strcmp(v, "left"))  act = 1;
    else if (!strcmp(v, "right")) act = 2;
    else if (!strcmp(v, "stop"))  act = 3;
    else if (!strcmp(v, "jump"))  act = 4;
    if (act == 255) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "verb?");
        return ESP_FAIL;
    }
    uint32_t ex = whm_ui_walk_send(act, 0.0f);
    char js[64];
    snprintf(js, sizeof js, "{\"ok\":1,\"act\":%u,\"step\":%lu}",
             act, (unsigned long)ex);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_send(r, js, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_manifest(httpd_req_t *r)
{
    manifest_build();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < s_ent_n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "n", s_ents[i].name);
        cJSON_AddNumberToObject(o, "s", (double)s_ents[i].size);
        cJSON_AddStringToObject(o, "h", s_ents[i].sha);
        cJSON_AddItemToArray(arr, o);
    }
    char *js = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!js) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json");
    esp_err_t err = httpd_resp_send(r, js, HTTPD_RESP_USE_STRLEN);
    free(js);
    return err;
}

static esp_err_t h_media(httpd_req_t *r)
{
    char fnbuf[RAW_NAME];
    if (strlcpy(fnbuf, r->uri + strlen("/media/"), sizeof(fnbuf)) >=
        sizeof(fnbuf)) {
        httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "name too long");
        return ESP_OK;
    }
    url_dec(fnbuf);
    const char *fn = fnbuf;
    if (!fn[0] || fn[0] == '.' || strchr(fn, '/') || strchr(fn, '\\')) {
        httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "bad name");
        return ESP_OK;
    }
    char path[168];
    snprintf(path, sizeof(path), "%.80s/%.80s", media_dir(), fn);
    struct stat st;
    if (stat(path, &st) != 0) {
        httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "no such file");
        return ESP_OK;
    }
    long total = (long)st.st_size, from = 0, to = total - 1;
    char rng[48];
    bool partial = false;
    if (httpd_req_get_hdr_value_str(r, "Range", rng, sizeof(rng)) ==
        ESP_OK) {
        long a = 0, b = -1;
        if (sscanf(rng, "bytes=%ld-%ld", &a, &b) >= 1) {
            from = a;
            if (b >= a) to = b;
            if (from < 0 || from >= total) {
                httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "range");
                return ESP_OK;
            }
            if (to >= total) to = total - 1;
            partial = true;
        }
    }
    FILE *f = fopen(path, "rb");
    if (!f) { httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR,
                                  "open"); return ESP_OK; }
    fseek(f, from, SEEK_SET);
    size_t fl = strlen(fn);
    httpd_resp_set_type(r, fl > 4 && !strcasecmp(fn + fl - 4, ".mp3")
                               ? "audio/mpeg" : "application/octet-stream");
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "%ld", to - from + 1);
    if (partial) {
        httpd_resp_set_status(r, "206 Partial Content");
        char cr[64];
        snprintf(cr, sizeof(cr), "bytes %ld-%ld/%ld", from, to, total);
        httpd_resp_set_hdr(r, "Content-Range", cr);
    }
    char *buf = malloc(4096);
    long left = to - from + 1;
    esp_err_t err = ESP_OK;
    int64_t t0 = esp_timer_get_time();
    while (left > 0 && buf) {
        size_t want = left > 4096 ? 4096 : (size_t)left;
        size_t got = fread(buf, 1, want, f);
        if (!got) break;
        if (httpd_resp_send_chunk(r, buf, got) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        left -= (long)got;
    }
    free(buf);
    fclose(f);
    if (err == ESP_OK) httpd_resp_send_chunk(r, NULL, 0);
    /* (rc6) the source says what it sent: 'sync media' runs on the pulling
       panel and prints there - on this console a pull was invisible (the
       owner, 19:20: "nothing seems to have happened") */
    char who[20];
    peer_str(r, who, sizeof(who));
    long want_all = to - from + 1;
    if (left == 0 && err == ESP_OK)
        printf("media: sent %s (%ld KB%s) to %s in %ld ms\n", fn,
               want_all / 1024, partial ? ", resumed" : "", who,
               (long)((esp_timer_get_time() - t0) / 1000));
    else
        printf("media: %s to %s stopped at %ld of %ld KB (%s)\n", fn, who,
               (want_all - left) / 1024, want_all / 1024,
               err != ESP_OK ? "the panel hung up or its link stalled"
                             : "this card's read failed");
    return ESP_OK;
}

/* THE FLEET'S FIRMWARE (0.74.2-rc6; the owner, 19:06: "when we run the ota
   against just one unit in the fleet it works but when we run two one of
   them times out"). Until rc6 this handler streamed the whole 3 MB slot ON
   the HTTP server's one task (esp_http_server runs every handler there):
   a second panel's request waited behind the first stream (~20 s on the
   bench), its client gave up after 15 s, and when the server got to it the
   send failed at 4096 bytes - ECONNRESET (rc4's Two; rc5's run at 19:03).
   Now:
   - the request is handed to a stream task of its own (esp_http_server's
     async request) and the server's task is free at once: up to
     FW_STREAMS panels pull at the same time, one more is told 503 with
     Retry-After and comes back (the rc6 client does);
   - a panel that asks for it (X-WHM-FW-Want: image) gets the app image
     alone - header to appended digest, ~2.0 MB - with its length in
     X-WHM-FW-Len; any other gets the whole slot, as every panel up to rc5
     requires (got == partition size), past the image as 0xFF - what its
     erased slot already holds, outside the image esp_ota_end() checks;
   - the bytes come from a read-only map of the running image, made once
     on the server's task: a stream task runs on a PSRAM stack and must
     not start a flash operation (esp_partition_read would). */
#define FW_STREAMS      3
#define FW_STREAM_STACK 4096
static portMUX_TYPE s_fw_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_fw_busy;                        /* streams in flight */
static const esp_partition_t *s_fw_part;     /* the running slot */
static const uint8_t *s_fw_map;              /* its image, mapped */
static uint32_t s_fw_img;                    /* the image's length */
static const uint8_t k_fw_ff[4096] = { [0 ... 4095] = 0xFF };
typedef struct { httpd_req_t *r; bool image; } fw_job_t;

/* the server's task (it reads flash): the image's length, and its map -
   false without the map (fw_serve_here then serves the old way) */
static bool fw_prepare(void)
{
    if (s_fw_map) return true;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (!run) return false;
    s_fw_part = run;
    esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
    esp_image_metadata_t md;
    if (esp_image_get_metadata(&pos, &md) != ESP_OK || md.image_len < 4096 ||
        md.image_len > run->size) {
        printf("fw: the running image's length is unreadable - serving the "
               "whole slot, one panel at a time\n");
        s_fw_img = 0;
        return false;
    }
    s_fw_img = md.image_len;
    const void *p = NULL;
    esp_partition_mmap_handle_t mh;
    if (esp_partition_mmap(run, 0, md.image_len, ESP_PARTITION_MMAP_DATA, &p,
                           &mh) != ESP_OK || !p) {
        printf("fw: the running image could not be mapped - serving it one "
               "panel at a time\n");
        return false;
    }
    s_fw_map = p;                    /* kept mapped: the running slot never
                                        changes while it runs */
    return true;
}

/* THE OLD WAY, KEPT AS THE FALLBACK: no map, so the bytes are read on the
   server's own task (internal stack: a flash read is allowed there) and it
   serves this panel to the end before the next - as rc5 did, the image
   alone when asked and its length is known */
static esp_err_t fw_serve_here(httpd_req_t *r, bool image)
{
    const esp_partition_t *run = s_fw_part;
    if (!run) return httpd_resp_send_500(r);
    uint32_t total = image && s_fw_img ? s_fw_img : (uint32_t)run->size;
    char len[12];
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "X-WHM-FW", WHM_VERSION_STR);
    if (total < run->size) {
        snprintf(len, sizeof(len), "%lu", (unsigned long)total);
        httpd_resp_set_hdr(r, "X-WHM-FW-Len", len);
    }
    char *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(4096);
    if (!buf) return httpd_resp_send_500(r);
    uint32_t off = 0;
    esp_err_t err = ESP_OK;
    while (off < total) {
        uint32_t n = total - off > 4096 ? 4096 : total - off;
        if (esp_partition_read(run, off, buf, n) != ESP_OK ||
            httpd_resp_send_chunk(r, buf, (ssize_t)n) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        off += n;
    }
    free(buf);
    if (err == ESP_OK) httpd_resp_send_chunk(r, NULL, 0);
    char who[20];
    peer_str(r, who, sizeof(who));
    printf("fw: %s %lu KB (%s) to %s here, the old way\n",
           err == ESP_OK ? "served" : "send FAILED at",
           (unsigned long)(off / 1024),
           total < run->size ? "the image" : "the whole slot", who);
    return ESP_OK;
}

static void fw_release(void)
{
    portENTER_CRITICAL(&s_fw_mux);
    s_fw_busy--;
    portEXIT_CRITICAL(&s_fw_mux);
}

static void fw_stream_task(void *arg)
{
    fw_job_t *j = arg;
    httpd_req_t *r = j->r;
    uint32_t total = j->image ? s_fw_img : (uint32_t)s_fw_part->size;
    char len[12];
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "X-WHM-FW", WHM_VERSION_STR);
    if (j->image) {
        snprintf(len, sizeof(len), "%lu", (unsigned long)s_fw_img);
        httpd_resp_set_hdr(r, "X-WHM-FW-Len", len);   /* sent with the first
                                                         chunk, below */
    }
    uint32_t off = 0;
    esp_err_t err = ESP_OK;
    while (off < total) {
        uint32_t n = total - off > 4096 ? 4096 : total - off;
        const uint8_t *src = k_fw_ff;
        if (off < s_fw_img) {
            if (n > s_fw_img - off) n = s_fw_img - off;
            src = s_fw_map + off;
        }
        if (httpd_resp_send_chunk(r, (const char *)src, (ssize_t)n) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        off += n;
    }
    if (err == ESP_OK) err = httpd_resp_send_chunk(r, NULL, 0);
    char who[20];
    peer_str(r, who, sizeof(who));
    if (err == ESP_OK)
        printf("fw: served %lu KB (%s) to %s\n", (unsigned long)(off / 1024),
               j->image ? "the image" : "the whole slot", who);
    else
        printf("fw: send to %s FAILED at %lu of %lu KB (the panel hung up "
               "or its link stalled)\n", who, (unsigned long)(off / 1024),
               (unsigned long)(total / 1024));
    httpd_req_async_handler_complete(r);
    free(j);
    fw_release();
    vTaskDeleteWithCaps(NULL);
}

static esp_err_t h_fw(httpd_req_t *r)
{
    /* THE IMAGE IS THE FLEET'S (0.74.2-rc9; the rc7 audit's B-16b). /fw
       served this panel's firmware to anyone on the LAN - and the image
       holds what was compiled into it (the SoftAP's password among it). It
       goes now to a panel of this fleet: one approved here whose verified
       announce copy - sealed with the fleet key over its address - came
       from the address asking (an rc8 panel pulling during the upgrade
       sends nothing else), or to a request with the write token (rc9's
       'ota' sends it; a person with 'http token' can too) */
    if (!whm_sync_peer_ok(peer_ip4(r)) && !tok_ok(r)) {
        char who[20];
        peer_str(r, who, sizeof(who));
        printf("fw: refused %s - not an approved panel with the fleet key "
               "here, and no token\n", who);
        return refuse(r, "401 Unauthorized", "the firmware is for this "
                      "fleet's own panels (approved, with the fleet key) - "
                      "or send the write token: 'Authorization: Bearer "
                      "<token>' ('http token' on a panel)");
    }
    char want[8] = "";
    bool image = httpd_req_get_hdr_value_str(r, "X-WHM-FW-Want", want,
                                             sizeof(want)) == ESP_OK &&
                 !strcmp(want, "image");
    if (!fw_prepare()) return fw_serve_here(r, image);
    portENTER_CRITICAL(&s_fw_mux);
    bool room = s_fw_busy < FW_STREAMS;
    if (room) s_fw_busy++;
    portEXIT_CRITICAL(&s_fw_mux);
    if (!room) {
        printf("fw: %d panels pulling already - one more told to come back "
               "in 5 s\n", FW_STREAMS);
        httpd_resp_set_status(r, "503 Service Unavailable");
        httpd_resp_set_hdr(r, "Retry-After", "5");
        return httpd_resp_sendstr(r, "busy: retry in 5 s");
    }
    fw_job_t *j = calloc(1, sizeof(*j));
    httpd_req_t *copy = NULL;
    if (!j || httpd_req_async_handler_begin(r, &copy) != ESP_OK) {
        free(j);
        fw_release();
        return httpd_resp_send_500(r);
    }
    j->r = copy;
    j->image = image;
    if (xTaskCreatePinnedToCoreWithCaps(fw_stream_task, "fw_tx",
                                        FW_STREAM_STACK, j, 5, NULL, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        httpd_req_async_handler_complete(copy);
        free(j);
        fw_release();
        httpd_resp_set_status(r, "503 Service Unavailable");
        httpd_resp_set_hdr(r, "Retry-After", "5");
        return httpd_resp_sendstr(r, "busy: retry in 5 s");
    }
    return ESP_OK;                   /* the stream task answers */
}

esp_err_t whm_http_start(void)
{
    if (s_srv) return ESP_OK;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_uri_handlers = 16;            /* 11 since rc4; (rc7) 12; (rc8) 13; (rc9) 14;
                                             (rc11) 15; (rc12) 16, full */
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    /* 6 KB (0.74.2; 4 KB before): h_upload's worst path mounts the card
       under upload_busy -> whm_mp3_scan, and h_media and h_root measured
       over the margin (0.74.1 review #8) */
    cfg.stack_size = 6144;
    ESP_RETURN_ON_ERROR(httpd_start(&s_srv, &cfg), TAG, "httpd");
    httpd_uri_t u1 = { .uri = "/", .method = HTTP_GET, .handler = h_root };
    httpd_uri_t u2 = { .uri = "/manifest", .method = HTTP_GET,
                       .handler = h_manifest };
    httpd_uri_t u3 = { .uri = "/media/*", .method = HTTP_GET,
                       .handler = h_media };
    httpd_uri_t u4 = { .uri = "/fw", .method = HTTP_GET,
                       .handler = h_fw };
    httpd_uri_t u5 = { .uri = "/live", .method = HTTP_GET,
                       .handler = h_live };
    httpd_uri_t u6 = { .uri = "/stream/frame", .method = HTTP_POST,
                       .handler = h_frame };
    httpd_uri_t u11 = { .uri = "/stream/audio", .method = HTTP_POST,
                        .handler = h_audio };          /* (rc4) the sound */
    httpd_register_uri_handler(s_srv, &u5);
    httpd_register_uri_handler(s_srv, &u6);
    httpd_register_uri_handler(s_srv, &u11);
    httpd_register_uri_handler(s_srv, &u4);
    httpd_register_uri_handler(s_srv, &u1);
    httpd_register_uri_handler(s_srv, &u2);
    httpd_register_uri_handler(s_srv, &u3);
    httpd_uri_t u7 = { .uri = "/walk", .method = HTTP_GET,
                       .handler = h_walk_page };
    httpd_uri_t u8 = { .uri = "/walk/*", .method = HTTP_GET,
                       .handler = h_walk_api };
    httpd_register_uri_handler(s_srv, &u7);
    httpd_register_uri_handler(s_srv, &u8);
    httpd_uri_t u9 = { .uri = "/media/*", .method = HTTP_PUT,
                       .handler = h_upload };
    httpd_register_uri_handler(s_srv, &u9);
    httpd_uri_t u10 = { .uri = "/upload", .method = HTTP_GET,
                        .handler = h_upload_check };
    httpd_register_uri_handler(s_srv, &u10);
    httpd_uri_t u12 = { .uri = "/stream/peers", .method = HTTP_GET,
                        .handler = h_peers };          /* (rc7) the direct lane */
    httpd_register_uri_handler(s_srv, &u12);
    httpd_uri_t u13 = { .uri = "/stream/status", .method = HTTP_GET,
                        .handler = h_status };         /* (rc8) the counters */
    httpd_register_uri_handler(s_srv, &u13);
    httpd_uri_t u14 = { .uri = "/stream/clock", .method = HTTP_GET,
                        .handler = h_clock };          /* (rc9) the sender's clock */
    httpd_register_uri_handler(s_srv, &u14);
    httpd_uri_t u15 = { .uri = "/stream/push", .method = HTTP_POST,
                        .handler = h_push };           /* (rc11) the stream */
    httpd_register_uri_handler(s_srv, &u15);
    httpd_uri_t u16 = { .uri = "/stream/volume", .method = HTTP_ANY,
                        .handler = h_volume };         /* (rc12) the speakers' level */
    httpd_register_uri_handler(s_srv, &u16);
    ESP_LOGI(TAG, "file service on :80 (/, /manifest, /media/<f>, /fw)");
    return ESP_OK;
}

/* The hash we already KNOW for a file - one stat + the sidecar, never a
   SHA-256 and never a manifest rebuild. Mode A followers verify with
   this: v3 called media_lookup from the sync rx task, and the first
   call after boot rebuilt the whole manifest (hashing anything without
   a sidecar) - long enough to miss the 750 ms downbeat. */
/* "<mount>[/media]/<name>" without the printf engine (0.73.3): this runs
   under the mp3 fleet verbs on 4 KB console stacks, and snprintf drags in
   _svfprintf_r's 800 B frame and its float path - the deepest leaf there,
   measured by tools/gates/stackcheck.py. A truncated path is refused, not
   stat()ed. */
static bool media_path(char *out, size_t n, bool in_media, const char *name)
{
    strlcpy(out, WHM_SD_MOUNT, n);
    if (in_media) strlcat(out, "/media", n);
    strlcat(out, "/", n);
    return strlcat(out, name, n) < n;
}

esp_err_t whm_http_media_sha_cached(const char *name, char sha_out[65])
{
    char path[176];
    struct stat st;
    if (!media_path(path, sizeof(path), true, name) ||
        stat(path, &st) != 0) {
        if (!media_path(path, sizeof(path), false, name) ||
            stat(path, &st) != 0)
            return ESP_ERR_NOT_FOUND;
    }
    return hc_get(name, (long)st.st_size, sha_out) ? ESP_OK
                                                   : ESP_ERR_NOT_FOUND;
}

esp_err_t whm_http_media_lookup(const char *name, char sha_out[65],
                                long *size)
{
    manifest_build();
    for (int i = 0; i < s_ent_n; i++) {
        if (strcasecmp(s_ents[i].name, name) == 0) {
            if (sha_out) strlcpy(sha_out, s_ents[i].sha, 65);
            if (size) *size = s_ents[i].size;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

/* ------------------------------------------------------------ client */

static long local_size(const char *name, char sha_out[65], bool want_sha)
{
    for (int i = 0; i < s_ent_n; i++) {
        if (strcmp(s_ents[i].name, name) == 0) {
            if (want_sha) strlcpy(sha_out, s_ents[i].sha, 65);
            return s_ents[i].size;
        }
    }
    return -1;
}

/* the paths, off the stack (0.74.2 review #9): ~800 B of them made pull_one
   a 1.3 KB frame - 'sync media' ran 112 B from the console stack's end */
typedef struct { char part[176], fin[168], url[248], enc[200], rng[40],
                 sha[65]; uint8_t dg[32]; } pull_bufs_t;
static bool pull_one_b(pull_bufs_t *pb, const char *host, const char *name,
                       long rsize, const char *want_sha);
static bool pull_one(const char *host, const char *name, long rsize,
                     const char *want_sha)
{
    pull_bufs_t *pb = heap_caps_malloc(sizeof(*pb), MALLOC_CAP_SPIRAM);
    if (!pb) pb = malloc(sizeof(*pb));
    if (!pb) return false;
    bool ok = pull_one_b(pb, host, name, rsize, want_sha);
    free(pb);
    return ok;
}
static bool pull_one_b(pull_bufs_t *pb, const char *host, const char *name,
                       long rsize, const char *want_sha)
{
    char *part = pb->part, *fin = pb->fin, *url = pb->url, *enc = pb->enc;
    snprintf(fin, sizeof(pb->fin), "%s/%s", media_dir(), name);
    snprintf(part, sizeof(pb->part), "%s.part", fin);
    struct stat st;
    long off = (stat(part, &st) == 0) ? (long)st.st_size : 0;
    if (off > rsize) { unlink(part); off = 0; }
    url_enc(name, enc, sizeof(pb->enc));
    snprintf(url, sizeof(pb->url), "http://%s/media/%s", host_clean(host),
             enc);
    esp_http_client_config_t cc = {
        .url = url,
        .timeout_ms = 8000,
        .buffer_size = 8192,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cc);
    if (!h) return false;
    if (off > 0) {
        char *rng = pb->rng;
        snprintf(rng, sizeof(pb->rng), "bytes=%ld-", off);
        esp_http_client_set_header(h, "Range", rng);
        printf("  resuming %s at %ld\n", name, off);
    }
    bool ok = false;
    do {
        if (esp_http_client_open(h, 0) != ESP_OK) break;
        esp_http_client_fetch_headers(h);
        int status = esp_http_client_get_status_code(h);
        if (status != 200 && status != 206) {
            printf("  %s: http %d\n", name, status);
            break;
        }
        if (status == 200 && off > 0) { off = 0; unlink(part); }
        FILE *f = fopen(part, off ? "ab" : "wb");
        if (!f) break;
        char *buf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM);
        if (!buf) buf = malloc(16384);
        long got = off, mark = off;
        int64_t t0 = esp_timer_get_time();
        int n;
        /* a whole-file pull is hashed on the way in: checked against the
           source's manifest, and cached, so a same-size replacement is
           never taken for the old file (0.74.1 review #6). A resumed
           pull drops the cache line; the manifest re-hashes it. */
        bool hashing = off == 0;
        mbedtls_sha256_context hc;
        mbedtls_sha256_init(&hc);
        mbedtls_sha256_starts(&hc, 0);
        while (buf && (n = esp_http_client_read(h, buf, 16384)) > 0) {
            if (fwrite(buf, 1, n, f) != (size_t)n) { n = -1; break; }
            if (hashing) mbedtls_sha256_update(&hc, (uint8_t *)buf, n);
            got += n;
            if (got - mark >= 524288) {
                printf("  %s: %ld/%ld KB\n", name, got / 1024,
                       rsize / 1024);
                mark = got;
            }
        }
        int64_t dt = esp_timer_get_time() - t0;
        if (got > off && dt > 0) {
            printf("  %s: %ld KB at %ld KB/s\n", name,
                   (got - off) / 1024,
                   (long)(((got - off) * 1000000LL) / dt / 1024));
        }
        free(buf);
        uint8_t *dg = pb->dg;
        mbedtls_sha256_finish(&hc, dg);
        mbedtls_sha256_free(&hc);
        bool wrote = fclose(f) == 0;
        char *sha = pb->sha;
        sha[0] = 0;
        if (hashing)
            for (int i = 0; i < 32; i++)
                snprintf(sha + 2 * i, 3, "%02x", dg[i]);
        if (got == rsize && wrote && hashing && want_sha &&
            strlen(want_sha) == 64 && strcasecmp(sha, want_sha) != 0)
            /* kept: the bytes ARE the source's file - its manifest hash is
               the stale one (a same-size edit on its card) */
            printf("  %s: the source's manifest hash differs from its "
                   "bytes (stale there?) - kept what it served\n", name);
        if (got == rsize && wrote) {
            unlink(fin);
            ok = (rename(part, fin) == 0);
            if (ok) {
                hc_drop(name);
                if (hashing) hc_put(name, rsize, sha);
            }
        } else {
            printf("  %s: partial %ld/%ld (kept .part for resume)\n",
                   name, got, rsize);
        }
    } while (0);
    esp_http_client_cleanup(h);
    return ok;
}

/* the manifest's client, made in its own frame (0.74.2 review #9): the URL
   and the client config (~330 B) sat in whm_media_sync's frame under every
   pull_one of the sync - the console's deepest path */
static __attribute__((noinline)) esp_http_client_handle_t
manifest_client(const char *host)
{
    char url[128];
    snprintf(url, sizeof(url), "http://%s/manifest", host_clean(host));
    esp_http_client_config_t cc = { .url = url, .timeout_ms = 6000 };
    return esp_http_client_init(&cc);     /* it copies the URL */
}

esp_err_t whm_media_sync(const char *host)
{
    esp_http_client_handle_t h = manifest_client(host);
    if (!h) return ESP_FAIL;
    char *js = NULL;
    int len = 0;
    enum { MAN_CAP = 32768 };                /* 64 entries fit with room */
    do {
        if (esp_http_client_open(h, 0) != ESP_OK) break;
        int cl = esp_http_client_fetch_headers(h);
        if (cl <= 0 || cl > MAN_CAP) cl = MAN_CAP;
        js = heap_caps_malloc(cl + 1, MALLOC_CAP_SPIRAM);
        if (!js) js = malloc(cl + 1);
        if (!js) break;
        while (len < cl) {                   /* a read may return part */
            int n = esp_http_client_read(h, js + len, cl - len);
            if (n <= 0) break;
            len += n;
        }
        js[len > 0 ? len : 0] = 0;
    } while (0);
    esp_http_client_cleanup(h);
    if (!js || len <= 0) {
        free(js);
        printf("sync media: no manifest from %s\n", host);
        return ESP_FAIL;
    }
    cJSON *arr = cJSON_Parse(js);
    free(js);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        printf("sync media: bad manifest\n");
        return ESP_FAIL;
    }
    manifest_build();                      /* fresh local view */
    int pulled = 0, skipped = 0, failed = 0, refused = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, "n"));
        cJSON *sj = cJSON_GetObjectItem(it, "s");
        const char *hh = cJSON_GetStringValue(cJSON_GetObjectItem(it, "h"));
        if (!n || !cJSON_IsNumber(sj)) continue;
        /* the remote names our files: basename only, a safe charset, our
           two types (0.74.1) - nothing else is ever pulled */
        if (!whm_media_name_ok(n)) {
            printf("  refused '%.48s' - not a .whm/.mp3 file name a "
                   "panel takes (a path, or : * ? \" < > |)\n", n);
            refused++;
            continue;
        }
        if (sj->valuedouble < 0 || sj->valuedouble > WHM_UPLOAD_MAX) {
            printf("  refused %s - size out of range\n", n);
            refused++;
            continue;
        }
        if (whm_media_busy_name(n)) {
            printf("  skipped %s - playing here\n", n);
            skipped++;
            continue;
        }
        long rs = (long)sj->valuedouble;
        char lsha[65] = "";
        long ls = local_size(n, lsha, true);
        if (ls == rs && hh && lsha[0] && strcmp(hh, lsha) == 0) {
            skipped++;
            continue;
        }
        printf("pulling %s (%ld KB)...\n", n, rs / 1024);
        bool ok = pull_one(host, n, rs, hh);
        if (!ok) {
            printf("  retrying %s once...\n", n);
            ok = pull_one(host, n, rs, hh);  /* .part resume kicks in */
        }
        if (ok) pulled++;
        else failed++;
    }
    if (cJSON_GetArraySize(arr) >= MEDIA_MAX)
        printf("  note: %s listed %d files, its manifest's limit - any "
               "more on its card are not offered\n", host, MEDIA_MAX);
    cJSON_Delete(arr);
    if (pulled) {
        whm_http_media_dirty();
        whm_mp3_invalidate();
    }
    printf("sync media: %d pulled, %d up-to-date, %d failed, %d refused\n",
           pulled, skipped, failed, refused);
    return failed ? ESP_FAIL : ESP_OK;
}

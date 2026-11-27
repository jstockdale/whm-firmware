/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* http_svc.c - WHM P2c file service.
 *
 * Server (port 80, every node):
 *   GET /            tiny status stub (future web-UI front door)
 *   GET /manifest    JSON [{"n":name,"s":size,"h":sha256hex}, ...]
 *   GET /media/<f>   the file; honors a single Range: bytes=a[-b]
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
#include "esp_attr.h"
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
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
#include "http_svc.h"
#include "whm_media.h"
#include "sync.h"
#include "ui.h"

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

#define MEDIA_MAX 24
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
                char a[176], b[176];
                snprintf(a, sizeof(a), "%s/%.90s", WHM_SD_MOUNT,
                         e->d_name);
                snprintf(b, sizeof(b), "%s/%.90s", s_dir, e->d_name);
                if (rename(a, b) == 0) {
                    ESP_LOGI(TAG, "migrated %s -> /media", e->d_name);
                }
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
            strlcpy(sha_out, ln, 65); hit = true; break;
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
static void manifest_build(void)
{
    if (!s_dirty) return;
    s_ent_n = 0;
    const char *dir = media_dir();
    DIR *d = opendir(dir);
    if (!d) { s_dirty = false; return; }
    struct dirent *e;
    while ((e = readdir(d)) && s_ent_n < MEDIA_MAX) {
        const char *dot = strrchr(e->d_name, '.');
        if (!dot || strcasecmp(dot, ".mp3") != 0) continue;
        if (strlen(e->d_name) >= 64) continue;
        media_ent_t pre;
        strlcpy(pre.name, e->d_name, sizeof(pre.name));
        char path[160];
        snprintf(path, sizeof(path), "%s/%s", dir, pre.name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        media_ent_t *m = &s_ents[s_ent_n];
        *m = pre;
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
    s_dirty = false;
    ESP_LOGI(TAG, "manifest: %d file(s)", s_ent_n);
}

/* ---------------------------------------------------------- handlers */

static const char k_live_page[] =
"<!doctype html><meta name=viewport content='width=device-width'>"
"<title>WHM live</title><body style='font-family:monospace;background:#111;color:#eee'>"
"<h3>WHM live-cast</h3>"
"<button id=bs>Share screen</button> <button id=bc>Camera</button> "
"<input type=file id=bf accept='video/*'> "
"W<input id=iw value=128 size=3> H<input id=ih value=64 size=3> "
"fps<input id=ifps value=10 size=2> <button id=bx>Stop</button>"
"<div id=st>idle</div><video id=v autoplay muted playsinline style='width:256px;image-rendering:pixelated'></video>"
"<canvas id=c style='display:none'></canvas><script>"
"let run=0,t0=0;const $=i=>document.getElementById(i);"
"function rle(d,w,h){let o=[];for(let y=0;y<h;y++){let x=0;while(x<w){"
"let i=(y*w+x)*4,r=d[i],g=d[i+1],b=d[i+2],n=1;"
"while(x+n<w&&n<255){let j=(y*w+x+n)*4;if(d[j]!=r||d[j+1]!=g||d[j+2]!=b)break;n++}"
"o.push(n,r,g,b);x+=n}}return new Uint8Array(o)}"
"async function loop(){if(!run)return;const w=+$('iw').value,hh=+$('ih').value;"
"const c=$('c');c.width=w;c.height=hh;const x=c.getContext('2d');"
"x.drawImage($('v'),0,0,w,hh);const d=x.getImageData(0,0,w,hh).data;"
"const pts=Math.round(performance.now()-t0);"
"try{await fetch(`/stream/frame?w=${w}&h=${hh}&pts=${pts}`,"
"{method:'POST',body:rle(d,w,hh)});$('st').textContent='live '+pts+'ms'}"
"catch(e){$('st').textContent='err '+e}"
"setTimeout(loop,1000/(+$('ifps').value||10))}"
"function go(s){$('v').srcObject=s||null;run=1;t0=performance.now();loop()}"
"$('bs').onclick=async()=>go(await navigator.mediaDevices.getDisplayMedia({video:true}));"
"$('bc').onclick=async()=>go(await navigator.mediaDevices.getUserMedia({video:true}));"
"$('bf').onchange=e=>{const v=$('v');v.srcObject=null;"
"v.src=URL.createObjectURL(e.target.files[0]);v.loop=true;run=1;t0=performance.now();loop()};"
"$('bx').onclick=()=>{run=0;$('st').textContent='stopped'};"
"</script>";

static esp_err_t h_live(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, k_live_page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_frame(httpd_req_t *req)
{
    char q[96], v[16];
    uint16_t w = 128, hh = 64; uint32_t pts = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK)
            w = (uint16_t)atoi(v);
        if (httpd_query_key_value(q, "h", v, sizeof(v)) == ESP_OK)
            hh = (uint16_t)atoi(v);
        if (httpd_query_key_value(q, "pts", v, sizeof(v)) == ESP_OK)
            pts = (uint32_t)atol(v);
    }
    int len = req->content_len;
    if (len <= 0 || len > 16384) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "size");
        return ESP_FAIL;
    }
    static uint8_t *buf;
    if (!buf) buf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM);
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, (char *)buf + got, len - got);
        if (r <= 0) return ESP_FAIL;
        got += r;
    }
    static uint16_t seq;
    whm_media_live_local(w, hh, pts, buf, (uint32_t)len);
    whm_ui_pattern_media();
    whm_sync_frame_send(++seq, w, hh, pts, buf, (uint32_t)len);
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

static esp_err_t h_root(httpd_req_t *r)
{
    char node[17] = "whm";
    whm_settings_get_str("node", node, sizeof(node));
    char out[160];
    manifest_build();
    snprintf(out, sizeof(out),
             "WHM node '%s'\nfw %s\nmedia files: %d\n"
             "GET /manifest, GET /media/<file>\n",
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
"async function go(v){const t0=performance.now();"
"try{await fetch('/walk/'+v);"
"document.getElementById('lt').textContent="
"'rt '+Math.round(performance.now()-t0)+'ms'}catch(e){}}"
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
    const char *v = r->uri + 6;           /* past "/walk/" */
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
    uint32_t ex = whm_ui_walk_step() + 1;
    whm_sync_walk_input_send(act, ex, 0.0f);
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
    char fnbuf[96];
    strlcpy(fnbuf, r->uri + strlen("/media/"), sizeof(fnbuf));
    url_dec(fnbuf);
    const char *fn = fnbuf;
    if (!fn[0] || strchr(fn, '/') || strstr(fn, "..")) {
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
    httpd_resp_set_type(r, "audio/mpeg");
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
    return ESP_OK;
}

static esp_err_t h_fw(httpd_req_t *r)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (!run) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "X-WHM-FW", WHM_VERSION_STR);
    char *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(4096);
    if (!buf) return httpd_resp_send_500(r);
    size_t left = run->size;
    size_t off = 0;
    esp_err_t err = ESP_OK;
    while (left > 0) {
        size_t want = left > 4096 ? 4096 : left;
        if (esp_partition_read(run, off, buf, want) != ESP_OK) {
            printf("fw: partition_read FAILED at %u - aborting "
                   "serve\n", (unsigned)off);
            err = ESP_FAIL;
            break;
        }
        if (httpd_resp_send_chunk(r, buf, want) != ESP_OK) {
            printf("fw: send_chunk FAILED at %u (client gone / "
                   "socket timeout / no mem) - aborting serve\n",
                   (unsigned)off);
            err = ESP_FAIL;
            break;
        }
        off += want;
        left -= want;
    }
    free(buf);
    if (err == ESP_OK) {
        httpd_resp_send_chunk(r, NULL, 0);
        printf("fw: served %u KB\n", (unsigned)(off / 1024));
    }
    return ESP_OK;
}

esp_err_t whm_http_start(void)
{
    if (s_srv) return ESP_OK;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_uri_handlers = 12;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.stack_size = 4096;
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
    httpd_register_uri_handler(s_srv, &u5);
    httpd_register_uri_handler(s_srv, &u6);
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

static bool pull_one(const char *host, const char *name, long rsize)
{
    char part[176], fin[168], url[248];
    snprintf(fin, sizeof(fin), "%s/%s", media_dir(), name);
    snprintf(part, sizeof(part), "%s.part", fin);
    struct stat st;
    long off = (stat(part, &st) == 0) ? (long)st.st_size : 0;
    if (off > rsize) { unlink(part); off = 0; }
    char enc[200];
    url_enc(name, enc, sizeof(enc));
    snprintf(url, sizeof(url), "http://%s/media/%s", host_clean(host),
             enc);
    esp_http_client_config_t cc = {
        .url = url,
        .timeout_ms = 8000,
        .buffer_size = 8192,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cc);
    if (!h) return false;
    if (off > 0) {
        char rng[40];
        snprintf(rng, sizeof(rng), "bytes=%ld-", off);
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
        while (buf && (n = esp_http_client_read(h, buf, 16384)) > 0) {
            if (fwrite(buf, 1, n, f) != (size_t)n) { n = -1; break; }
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
        fclose(f);
        if (got == rsize) {
            unlink(fin);
            ok = (rename(part, fin) == 0);
        } else {
            printf("  %s: partial %ld/%ld (kept .part for resume)\n",
                   name, got, rsize);
        }
    } while (0);
    esp_http_client_cleanup(h);
    return ok;
}

esp_err_t whm_media_sync(const char *host)
{
    char url[128];
    snprintf(url, sizeof(url), "http://%s/manifest", host_clean(host));
    esp_http_client_config_t cc = { .url = url, .timeout_ms = 6000 };
    esp_http_client_handle_t h = esp_http_client_init(&cc);
    if (!h) return ESP_FAIL;
    char *js = NULL;
    int len = 0;
    do {
        if (esp_http_client_open(h, 0) != ESP_OK) break;
        int cl = esp_http_client_fetch_headers(h);
        if (cl <= 0 || cl > 8192) cl = 8192;
        js = malloc(cl + 1);
        if (!js) break;
        len = esp_http_client_read(h, js, cl);
        if (len > 0) js[len] = 0;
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
    int pulled = 0, skipped = 0, failed = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, "n"));
        cJSON *sj = cJSON_GetObjectItem(it, "s");
        const char *hh = cJSON_GetStringValue(cJSON_GetObjectItem(it, "h"));
        if (!n || !cJSON_IsNumber(sj)) continue;
        long rs = (long)sj->valuedouble;
        char lsha[65] = "";
        long ls = local_size(n, lsha, true);
        if (ls == rs && hh && lsha[0] && strcmp(hh, lsha) == 0) {
            skipped++;
            continue;
        }
        printf("pulling %s (%ld KB)...\n", n, rs / 1024);
        bool ok = pull_one(host, n, rs);
        if (!ok) {
            printf("  retrying %s once...\n", n);
            ok = pull_one(host, n, rs);      /* .part resume kicks in */
        }
        if (ok) pulled++;
        else failed++;
    }
    cJSON_Delete(arr);
    if (pulled) {
        whm_http_media_dirty();
        whm_mp3_invalidate();
    }
    printf("sync media: %d pulled, %d up-to-date, %d failed\n",
           pulled, skipped, failed);
    return failed ? ESP_FAIL : ESP_OK;
}

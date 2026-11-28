/* THE FLEET PULLS TOGETHER (0.74.2-rc6): main/ota.c, unmodified, against a
 * scripted source and a fake update slot. Each case scripts what the source
 * does on each try (no connection, no answer, busy, the image, the whole
 * slot, a cut-off stream, a bad length...) and checks what the panel did:
 * what it wrote and validated, how often it erased, how long it waited,
 * whether it rebooted into the new image, what its panel showed.
 *   usage: sh tools/ota/run.sh            exit 0 = every case passes
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_err.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/task.h"
#include "ui.h"
#include "sync.h"
#include "ota.h"

#define SLOT (3u << 20)
#define IMG 2024832u
static uint8_t img_byte(uint32_t i) { return i == 0 ? 0xE9 : (uint8_t)((i * 2654435761u) >> 13); }

/* ---- the source, scripted per try ------------------------------------ */
enum { S_NOCONN, S_NOANSWER, S_BUSY, S_IMAGE, S_SLOT, S_CUT, S_RDERR, S_404,
       S_BADLEN, S_CORRUPT, S_401 };
typedef struct { int kind; long cut; const char *retry; } try_t;
static try_t g_script[8];
static int g_ntry, g_try;            /* scripted tries, the next one */
struct esp_http_client {
    esp_http_client_config_t c;
    char url[200], want[16];
    int status, timeout, opened;
    try_t t;
    long body, off;
    int eof;                          /* (rc7) read on to the end of the answer */
};
static int g_tmo_headers, g_tmo_read, g_asked_image, g_bad_url;
static int g_unread;                  /* (rc7) closed with the whole body but not its end */
static char g_last_url[200];
static char g_auth[64];               /* (rc9) the Authorization header the request carried */

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c)
{
    struct esp_http_client *h = calloc(1, sizeof(*h));
    h->c = *c;
    strncpy(h->url, c->url, sizeof(h->url) - 1);
    strncpy(g_last_url, c->url, sizeof(g_last_url) - 1);
    h->timeout = c->timeout_ms;
    return h;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t h, const char *k, const char *v)
{
    if (!strcasecmp(k, "X-WHM-FW-Want")) strncpy(h->want, v, sizeof(h->want) - 1);
    if (!strcasecmp(k, "Authorization")) strncpy(g_auth, v, sizeof(g_auth) - 1);
    return ESP_OK;
}
esp_err_t esp_http_client_get_header(esp_http_client_handle_t h, const char *k, char **v)
{
    (void)h; (void)k;
    *v = NULL;                        /* IDF: the REQUEST's headers only */
    return ESP_OK;
}
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t h, int ms)
{ h->timeout = ms; return ESP_OK; }
esp_err_t esp_http_client_open(esp_http_client_handle_t h, int wl)
{
    (void)wl;
    if (strncmp(h->url, "http://", 7)) g_bad_url++;
    h->t = g_try < g_ntry ? g_script[g_try] : (try_t){ S_NOCONN, 0, NULL };
    g_try++;
    if (!strcmp(h->want, "image")) g_asked_image++;
    if (h->t.kind == S_NOCONN) return ESP_FAIL;
    h->opened = 1;
    return ESP_OK;
}
static void hdr(esp_http_client_handle_t h, const char *k, const char *v)
{
    if (!h->c.event_handler) return;
    char kk[32], vv[32];
    strncpy(kk, k, sizeof(kk)); strncpy(vv, v, sizeof(vv));
    esp_http_client_event_t e = { .event_id = HTTP_EVENT_ON_HEADER, .client = h,
                                  .user_data = h->c.user_data, .header_key = kk,
                                  .header_value = vv };
    h->c.event_handler(&e);
}
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t h)
{
    g_tmo_headers = h->timeout;
    if (h->t.kind == S_NOANSWER) return -ESP_ERR_HTTP_EAGAIN;
    hdr(h, "Content-Type", "application/octet-stream");
    hdr(h, "X-WHM-FW", "0.74.2-rc6");
    char ln[16];
    switch (h->t.kind) {
    case S_BUSY:
        h->status = 503;
        if (h->t.retry) hdr(h, "Retry-After", h->t.retry);
        h->body = 18;
        return 18;
    case S_404: h->status = 404; h->body = 9; return 9;
    case S_401: h->status = 401; h->body = 40; return 40;   /* (rc9) not this fleet's, yet */
    case S_BADLEN:
        h->status = 200; hdr(h, "X-WHM-FW-Len", "999999999"); h->body = IMG; return 0;
    case S_SLOT:                     /* a source up to rc5: chunked, no length */
        h->status = 200; h->body = SLOT; return 0;
    default:                         /* the image, said how long */
        h->status = 200;
        snprintf(ln, sizeof(ln), "%u", IMG);
        hdr(h, "X-WHM-FW-Len", ln);
        h->body = IMG;
        return 0;
    }
}
int esp_http_client_get_status_code(esp_http_client_handle_t h) { return h->status; }
static int g_tmo_end;                 /* (rc7) the timeout of the read that met the end */
int esp_http_client_read(esp_http_client_handle_t h, char *b, int n)
{
    long end = h->body;
    if (h->t.kind == S_CUT || h->t.kind == S_RDERR) end = h->t.cut;
    if (h->off >= end) {
        if (h->t.kind != S_RDERR) { h->eof = 1; g_tmo_end = h->timeout; }
        return h->t.kind == S_RDERR ? -1 : 0;
    }
    g_tmo_read = h->timeout;          /* a read of the body */
    if (n > end - h->off) n = (int)(end - h->off);
    for (int i = 0; i < n; i++) {
        uint32_t at = (uint32_t)(h->off + i);
        b[i] = (char)(at < IMG ? img_byte(at) : 0xFF);
        if (h->t.kind == S_CORRUPT && at == 777777) b[i] ^= 1;
    }
    h->off += n;
    return n;
}
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h)
{
    /* rc6 read exactly the image and closed: the chunked stream's end was
       left in the socket and the close became a reset on the source */
    if (h->opened && h->body > 4096 && h->off == h->body && !h->eof) g_unread++;
    free(h);
    return ESP_OK;
}

/* ---- the slot -------------------------------------------------------- */
static esp_partition_t g_dst = { 0x320000, SLOT, "ota_1" };
static uint8_t *g_slot;
static long g_wr;                     /* bytes written since begin */
static int g_open, g_erases, g_aborts, g_ends, g_boots, g_write_fail_at = -1;
static char g_new_ver[32];
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *s)
{ (void)s; return &g_dst; }
const esp_partition_t *esp_ota_get_running_partition(void) { return NULL; }
const esp_partition_t *esp_ota_get_boot_partition(void) { return NULL; }
esp_err_t esp_ota_begin(const esp_partition_t *p, size_t size, esp_ota_handle_t *h)
{
    (void)p; (void)size;
    if (g_open) { printf("  TEST: begin while a handle is open\n"); return ESP_ERR_INVALID_STATE; }
    memset(g_slot, 0xFF, SLOT);
    g_erases++; g_open = 1; g_wr = 0;
    *h = 7;
    return ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t h, const void *d, size_t n)
{
    if (!g_open || h != 7) return ESP_ERR_INVALID_ARG;
    if (g_write_fail_at >= 0 && g_wr + (long)n > g_write_fail_at) return ESP_FAIL;
    if (g_wr + (long)n > (long)SLOT) return ESP_ERR_INVALID_SIZE;
    memcpy(g_slot + g_wr, d, n);
    g_wr += (long)n;
    return ESP_OK;
}
esp_err_t esp_ota_abort(esp_ota_handle_t h)
{
    if (!g_open || h != 7) { printf("  TEST: abort of no handle\n"); return ESP_ERR_INVALID_ARG; }
    g_open = 0; g_aborts++;
    return ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t h)    /* validation: the image, whole */
{
    if (!g_open || h != 7) return ESP_ERR_INVALID_ARG;
    g_open = 0; g_ends++;
    if (g_wr < (long)IMG) return ESP_ERR_OTA_VALIDATE_FAILED;
    for (uint32_t i = 0; i < IMG; i++)
        if (g_slot[i] != img_byte(i)) return ESP_ERR_OTA_VALIDATE_FAILED;
    strcpy(g_new_ver, "0.74.2-rc6");
    return ESP_OK;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p) { (void)p; g_boots++; return ESP_OK; }
esp_err_t esp_ota_get_partition_description(const esp_partition_t *p, esp_app_desc_t *d)
{
    (void)p;
    memset(d, 0, sizeof(*d));
    strcpy(d->version, g_new_ver[0] ? g_new_ver : "?");
    strcpy(d->project_name, "whm_bringup");
    return ESP_OK;
}
static esp_app_desc_t g_me = { "0.74.2-rc5", "whm_bringup", "18:37:51", "Nov 27 2026" };
const esp_app_desc_t *esp_app_get_description(void) { return &g_me; }

/* ---- the rest of the panel ------------------------------------------- */
static jmp_buf g_reboot;
static long g_waited_ms;
static int g_phase[16], g_nph;
static char g_why[64], g_target[32];
static uint32_t g_total_kb;
static int g_result_now, g_result_before_reboot;
void whm_sync_fleet_result_now(int rc) { (void)rc; g_result_now++; }
/* (rc9) the write token, sent only to a host of this fleet: here a name
   ending ".local" whose first label is a panel's - One, Two, Three */
#define TOKEN "0123456789abcdef01234567"
bool whm_sync_fleet_host(const char *host)
{
    const char *p = strstr(host, "://");
    p = p ? p + 3 : host;
    if (*p == '@') p++;
    return !strncasecmp(p, "one.", 4) || !strncasecmp(p, "two.", 4) ||
           !strncasecmp(p, "three.", 6);
}
bool whm_sync_http_token(char *out, size_t n)
{
    if (n < sizeof(TOKEN)) return false;
    memcpy(out, TOKEN, sizeof(TOKEN));
    return true;
}
void esp_restart(void) { g_result_before_reboot = g_result_now; longjmp(g_reboot, 1); }
void vTaskDelay(TickType_t t) { g_waited_ms += (long)t; }
uint32_t esp_random(void) { static uint32_t s = 1; s = s * 1664525u + 1013904223u; return s >> 8; }
void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }
const char *esp_err_to_name(esp_err_t e) { static char b[16]; snprintf(b, sizeof(b), "err %d", e); return b; }
void whm_ui_ota_begin(const char *cur, const char *inc, uint32_t kb) { (void)cur; (void)inc; g_total_kb = kb; }
void whm_ui_ota_target(const char *inc) { if (inc) strncpy(g_target, inc, sizeof(g_target) - 1); }
void whm_ui_ota_progress(uint32_t kb) { (void)kb; }
void whm_ui_ota_total(uint32_t kb) { g_total_kb = kb; }
void whm_ui_ota_count(uint8_t n) { (void)n; }
void whm_ui_ota_phase(uint8_t ph, const char *why)
{
    if (g_nph < 16) g_phase[g_nph++] = ph;
    if (why) strncpy(g_why, why, sizeof(g_why) - 1);
}

/* ---- the cases ------------------------------------------------------- */
static int g_fail;
#define CHECK(c, ...) do { if (c) printf("  ok    " __VA_ARGS__); \
        else { printf("  FAIL  " __VA_ARGS__); g_fail = 1; } printf("\n"); } while (0)

typedef struct { int rc, rebooted; } out_t;
static out_t run(const char *arg, const try_t *t, int n)
{
    memcpy(g_script, t, sizeof(try_t) * (size_t)n);
    g_ntry = n; g_try = 0;
    g_erases = g_aborts = g_ends = g_boots = g_open = 0;
    g_wr = 0; g_waited_ms = 0; g_nph = 0; g_why[0] = g_target[0] = g_new_ver[0] = 0;
    g_tmo_headers = g_tmo_read = g_asked_image = g_bad_url = g_unread = g_tmo_end = 0;
    g_auth[0] = 0;
    g_result_now = g_result_before_reboot = 0;
    out_t o = { 0, 0 };
    if (setjmp(g_reboot)) { o.rebooted = 1; return o; }
    o.rc = whm_ota_from_url(arg);
    return o;
}
static bool slot_is_image(void)
{
    for (uint32_t i = 0; i < IMG; i++) if (g_slot[i] != img_byte(i)) return false;
    return true;
}
static int had_phase(int p) { for (int i = 0; i < g_nph; i++) if (g_phase[i] == p) return 1; return 0; }

int main(void)
{
    /* line by line: rc5's client leaves its HTTP client and buffer to the
       reboot (here a longjmp), LeakSanitizer ends the run at exit with
       _exit(), and a fully buffered stdout lost the last cases' lines */
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_slot = malloc(SLOT);
    out_t o;
    printf("OTA CLIENT (rc6, rc7): main/ota.c against a scripted source\n");

    o = run("@one.local", (try_t[]){ { S_IMAGE } }, 1);
    CHECK(o.rebooted && g_erases == 1 && g_wr == (long)IMG && slot_is_image() && g_boots == 1 &&
          g_asked_image == 1 && !strcmp(g_last_url, "http://one.local/fw"),
          "an rc6 source: asked for the image, %ld B written, validated, boot set, rebooted "
          "(url %s)", g_wr, g_last_url);
    CHECK(!strcmp(g_target, "0.74.2-rc6") && g_total_kb == (IMG + 1023) / 1024,
          "the panel shows the version coming in ('%s' - rc5 read it from the request: "
          "always '?') and the image's size (%u KB)", g_target, g_total_kb);
    CHECK(g_result_before_reboot == 1,
          "a fleet line's sender hears 'staged' before the panel reboots (rc6)");
    CHECK(g_tmo_headers == 180000 && g_tmo_read == 15000,
          "it waits up to 180 s for the first answer (%d ms), 15 s for each read (%d ms)",
          g_tmo_headers, g_tmo_read);
    CHECK(!g_unread && g_tmo_end == 2000,
          "it reads the answer to its end before it closes, 2 s at most (rc6 left the chunked "
          "end unread: the source logged 'error in recv : 104' for every panel; %d unread)",
          g_unread);

    CHECK(!strcmp(g_auth, "Bearer " TOKEN), "(rc9) to a panel of its fleet it sends the write "
          "token - the source serves /fw to it, or to a panel it knows by address ('%s')", g_auth);

    o = run("http://192.168.1.99/fw", (try_t[]){ { S_IMAGE } }, 1);
    CHECK(o.rebooted && !g_auth[0], "(rc9) to any other host, no token: it is the fleet's and "
          "goes nowhere else (sent '%s')", g_auth);

    o = run("one.local", (try_t[]){ { S_401 }, { S_401 }, { S_IMAGE } }, 3);
    CHECK(o.rebooted && g_erases == 1 && g_try == 3 && g_waited_ms == 5000 + 5000 + 5000,
          "(rc9) 401 twice - the source does not know this panel yet - then the image: it "
          "tried again 5 s later each time, one erase, rebooted (waited %ld ms)", g_waited_ms);

    o = run("one.local", (try_t[]){ { S_SLOT } }, 1);
    CHECK(o.rebooted && g_wr == (long)SLOT && slot_is_image() && !g_unread,
          "a source up to rc5 (the whole slot, no length): all %ld B taken, read to its end, "
          "validated, rebooted", g_wr);

    o = run("one.local", (try_t[]){ { S_BUSY, 0, "5" }, { S_BUSY, 0, "7" }, { S_IMAGE } }, 3);
    CHECK(o.rebooted && g_erases == 1 && g_aborts == 0 && g_waited_ms == 12000 + 5000,
          "busy twice (Retry-After 5, then 7), then the image: one erase, waited %ld ms "
          "(5 s + 7 s, then the 5 s reboot countdown)", g_waited_ms);
    CHECK(had_phase(5), "the panel showed RETRY while it waited");

    o = run("one.local", (try_t[]){ { S_NOANSWER }, { S_NOCONN }, { S_NOCONN }, { S_IMAGE } }, 4);
    CHECK(o.rebooted && g_erases == 1 && g_try == 4,
          "no answer, no connection twice, then the image on the 4th try: one erase, rebooted");

    o = run("one.local", (try_t[]){ { S_CUT, 1000000 }, { S_IMAGE } }, 2);
    CHECK(o.rebooted && g_erases == 2 && g_aborts == 1 && slot_is_image(),
          "cut short at 1,000,000 B, then the image: aborted, erased again (%d erases), "
          "rebooted", g_erases);

    o = run("one.local", (try_t[]){ { S_RDERR, 4096 }, { S_CUT, 2000000 }, { S_IMAGE } }, 3);
    CHECK(o.rebooted && g_erases == 3 && g_aborts == 2,
          "a read error at 4 KB, a cut at 2 MB, then the image: erased three times, rebooted");

    o = run("one.local", (try_t[]){ { S_NOANSWER }, { S_NOANSWER }, { S_NOANSWER },
                                    { S_NOANSWER } }, 4);
    CHECK(!o.rebooted && o.rc != ESP_OK && g_try == 4 && g_boots == 0 && !g_open &&
          had_phase(3) && strstr(g_why, "NO ANSWER"),
          "no answer four times: gives up after 4 tries, boot unchanged, the slot's handle "
          "released, the panel says FAILED '%s'", g_why);

    o = run("one.local", (try_t[]){ { S_404 }, { S_IMAGE } }, 2);
    CHECK(!o.rebooted && g_try == 1 && g_boots == 0 && !g_open && strstr(g_why, "HTTP 404"),
          "HTTP 404: stops at once (no retry), boot unchanged ('%s')", g_why);

    o = run("one.local", (try_t[]){ { S_BADLEN }, { S_IMAGE } }, 2);
    CHECK(!o.rebooted && g_try == 1 && g_wr == 0 && !g_open && strstr(g_why, "BAD LENGTH"),
          "a length this slot can't take: stops before writing a byte ('%s')", g_why);

    o = run("one.local", (try_t[]){ { S_CORRUPT }, { S_IMAGE } }, 2);
    CHECK(!o.rebooted && g_try == 1 && g_ends == 1 && g_boots == 0 && strstr(g_why, "INVALID"),
          "an image that fails validation: no retry, boot unchanged ('%s')", g_why);

    g_write_fail_at = 600000;
    o = run("one.local", (try_t[]){ { S_IMAGE }, { S_IMAGE } }, 2);
    g_write_fail_at = -1;
    CHECK(!o.rebooted && g_try == 1 && !g_open && strstr(g_why, "WRITE"),
          "the slot refuses a write: stops, the handle released ('%s')", g_why);

    o = run("https://one.local/fw", (try_t[]){ { S_IMAGE } }, 1);
    CHECK(!o.rebooted && o.rc == ESP_ERR_NOT_SUPPORTED && g_try == 0 && g_erases == 0,
          "an https URL is refused before anything is erased");

    o = run("http://10.0.0.7/fw", (try_t[]){ { S_BUSY, 0, NULL }, { S_IMAGE } }, 2);
    CHECK(o.rebooted && g_waited_ms == 5000 + 5000 && !g_bad_url,
          "a full URL, and busy without Retry-After: waits 5 s (%ld ms incl. the countdown)",
          g_waited_ms);

    printf("OTA CLIENT: %s\n", g_fail ? "FAILURES" : "ALL PASS");
    return g_fail;
}

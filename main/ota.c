/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* ota.c - over-the-air updates riding the P2c HTTP layer.
 *
 *   ota <url|host>   pull an app image, validate, stage it as the boot
 *                    partition, reboot.
 *   ota status       running partition + version, and what's staged.
 *
 * Host sugar: 'ota one.local' -> http://one.local/fw - any node's /fw
 * endpoint streams its own running image, so one cable-flashed unit seeds
 * the fleet ('fleet ota @one.local': every panel at once).
 *
 * Safety: esp_ota_end performs the full image validation (magic,
 * segments, appended SHA-256) and set_boot happens ONLY after it
 * passes; the staged image's embedded version is printed first so you
 * see what you're about to run. No signing/rollback yet - LAN bench
 * tool; hardening is P4.
 *
 * THE FLEET PULLS TOGETHER (0.74.2-rc6; the owner, 19:06: "when we run the
 * ota against just one unit in the fleet it works but when we run two one
 * of them times out"). The source served one panel at a time, and the
 * panel waiting behind it gave up after 15 s. The source now serves
 * several at once (http_svc.c, h_fw), and a panel here:
 * - asks for the app image alone (X-WHM-FW-Want: image): ~2.0 MB, not the
 *   3 MB slot, its length in X-WHM-FW-Len. A source up to rc5 sends the
 *   whole slot without it - then the whole slot is what must arrive;
 * - waits up to OTA_WAIT_MS for the source's first answer (a source up to
 *   rc5 serves one panel at a time: the queue ahead of this one), and
 *   OTA_IO_MS for the connect and for each read after it;
 * - tries OTA_TRIES times: "busy" (503, Retry-After), no connection or no
 *   answer, a stream cut short - each waits and goes again. The slot is
 *   erased again only when bytes were written to it; a source that sends
 *   a bad length or an image that fails validation ends it at once.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_random.h"
#include "ui.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_client.h"
#include "sync.h"
#include "ota.h"

static const char *TAG = "whm_ota";

#define OTA_TRIES    4
#define OTA_IO_MS    15000        /* the connect; every read once it flows */
#define OTA_WAIT_MS  180000       /* the source's first answer */

enum { PULL_OK, PULL_BUSY, PULL_NOANSWER, PULL_CUT, PULL_FATAL };

/* the source's answer headers. esp_http_client_get_header() reads the
   REQUEST's headers - until rc6 the version the panel showed coming in
   (X-WHM-FW) was never found ("?"): the response's arrive only here */
typedef struct { char fw[16], len[16], again[8]; } ota_hdr_t;
static esp_err_t ota_on_event(esp_http_client_event_t *e)
{
    ota_hdr_t *o = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_HEADER || !o || !e->header_key ||
        !e->header_value)
        return ESP_OK;
    if (!strcasecmp(e->header_key, "X-WHM-FW"))
        strlcpy(o->fw, e->header_value, sizeof(o->fw));
    else if (!strcasecmp(e->header_key, "X-WHM-FW-Len"))
        strlcpy(o->len, e->header_value, sizeof(o->len));
    else if (!strcasecmp(e->header_key, "Retry-After"))
        strlcpy(o->again, e->header_value, sizeof(o->again));
    return ESP_OK;
}

/* one HTTP pull into the open OTA handle. *wrote: bytes written to the
   slot (the caller re-erases before another try if any were); *again_s:
   the source's Retry-After for a 503 */
static int ota_pull(const char *url, const esp_partition_t *dst,
                    esp_ota_handle_t oh, char *buf, long *wrote,
                    int *again_s, char *why, size_t whyn)
{
    *wrote = 0;
    *again_s = 0;
    ota_hdr_t hd;
    memset(&hd, 0, sizeof(hd));
    esp_http_client_config_t cc = { .url = url, .timeout_ms = OTA_IO_MS,
                                    .event_handler = ota_on_event,
                                    .user_data = &hd };
    esp_http_client_handle_t h = esp_http_client_init(&cc);
    if (!h) {
        strlcpy(why, "NO CLIENT", whyn);
        return PULL_NOANSWER;
    }
    int rc = PULL_FATAL;
    do {
        esp_http_client_set_header(h, "X-WHM-FW-Want", "image");
        /* (rc9, B-16b) a panel serves /fw to a panel of its fleet - one it
           approved, whose verified announce copy came from the address
           asking - or to the write token. This panel sends the token, but
           only to a panel of this fleet (whm_sync_fleet_host): it is the
           fleet's, and goes nowhere else */
        {
            char tok[25], ah[40];
            if (whm_sync_fleet_host(url) && whm_sync_http_token(tok, sizeof(tok))) {
                snprintf(ah, sizeof(ah), "Bearer %s", tok);
                esp_http_client_set_header(h, "Authorization", ah);
            }
        }
        if (esp_http_client_open(h, 0) != ESP_OK) {
            printf("ota: connect failed\n");
            strlcpy(why, "CONNECT", whyn);
            rc = PULL_NOANSWER;
            break;
        }
        esp_http_client_set_timeout_ms(h, OTA_WAIT_MS);
        int64_t cl = esp_http_client_fetch_headers(h);
        esp_http_client_set_timeout_ms(h, OTA_IO_MS);
        int status = esp_http_client_get_status_code(h);
        if (cl < 0 || status <= 0) {
            printf("ota: no answer from the source in %d s\n",
                   OTA_WAIT_MS / 1000);
            strlcpy(why, "NO ANSWER", whyn);
            rc = PULL_NOANSWER;
            break;
        }
        if (status == 503) {
            int s = atoi(hd.again);
            *again_s = s >= 1 && s <= 60 ? s : 5;
            printf("ota: the source is busy - it says come back in %d s\n",
                   *again_s);
            strlcpy(why, "BUSY", whyn);
            rc = PULL_BUSY;
            break;
        }
        if (status == 401) {
            /* (rc9) the source does not take this panel yet - its verified
               copy not heard there yet, or another fleet key: try again */
            *again_s = 5;
            printf("ota: the source refused this panel (401: not an approved "
                   "panel there, or another fleet key) - trying again\n");
            strlcpy(why, "REFUSED", whyn);
            rc = PULL_BUSY;
            break;
        }
        if (status != 200) {
            printf("ota: http %d\n", status);
            snprintf(why, whyn, "HTTP %d", status);
            rc = PULL_FATAL;
            break;
        }
        whm_ui_ota_target(hd.fw);
        /* what must arrive: the image, if the source says how long it is;
           else (a source up to rc5) the whole slot, as before */
        long expect = (long)dst->size;
        if (hd.len[0]) {
            char *e = NULL;
            long v = strtol(hd.len, &e, 10);
            if (!e || *e || v < 4096 || v > (long)dst->size) {
                printf("ota: the source's image length '%s' is not one "
                       "this slot can take - stopping\n", hd.len);
                strlcpy(why, "BAD LENGTH", whyn);
                rc = PULL_FATAL;
                break;
            }
            expect = v;
        }
        whm_ui_ota_total((uint32_t)((expect + 1023) / 1024));
        whm_ui_ota_progress(0);
        whm_ui_ota_phase(0, NULL);       /* PULL */
        printf("ota: pulling %ld KB (%s)\n", expect / 1024,
               expect < (long)dst->size ? "the image" : "the whole slot");
        long got = 0, mark = 0;
        int n = 0;
        esp_err_t err = ESP_OK;
        while (got < expect) {
            int want = expect - got > 4096 ? 4096 : (int)(expect - got);
            n = esp_http_client_read(h, buf, want);
            if (n <= 0) break;
            err = esp_ota_write(oh, buf, (size_t)n);
            if (err != ESP_OK) {
                printf("ota: write failed at %ld: %s\n", got,
                       esp_err_to_name(err));
                break;
            }
            got += n;
            *wrote = got;
            whm_ui_ota_progress((uint32_t)(got / 1024));
            if (got - mark >= 262144) {
                printf("ota: %ld/%ld KB\n", got / 1024, expect / 1024);
                mark = got;
            }
        }
        if (err != ESP_OK) {
            strlcpy(why, "WRITE", whyn);
            rc = PULL_FATAL;             /* the slot itself: no retry */
            break;
        }
        if (got != expect) {
            /* a chunked stream that dies looks like EOF; this names it */
            printf("ota: CUT SHORT - %ld of %ld KB (%s) - not validating\n",
                   got / 1024, expect / 1024,
                   n < 0 ? "network error" : "the source stopped");
            snprintf(why, whyn, "CUT %dKB", (int)(got / 1024));
            rc = PULL_CUT;
            break;
        }
        /* (rc7) read the answer to its end: the chunked stream's last
           chunk is still in the socket, and a close with it unread is a
           TCP reset - the source logged "httpd_sock_err: error in recv :
           104" for every rc6 panel. Anything past the length is ignored:
           the image is validated next */
        esp_http_client_set_timeout_ms(h, 2000);
        int extra = 0;
        for (int k = 0; k < 4; k++) {
            int m = esp_http_client_read(h, buf, 4096);
            if (m <= 0) break;
            extra += m;
        }
        if (extra)
            printf("ota: the source sent %d B past the %ld it said - "
                   "ignored\n", extra, expect);
        printf("ota: %ld KB received, validating...\n", got / 1024);
        rc = PULL_OK;
    } while (0);
    esp_http_client_cleanup(h);
    return rc;
}

esp_err_t whm_ota_from_url(const char *arg)
{
    char url[160];
    if (!strncasecmp(arg, "https://", 8)) {
        /* (rc6) no CA is configured here, so TLS never verified a source
           and every https pull failed - and its certificate checks run
           deeper than a console task's stack (tools/gates/stackcheck.py) */
        printf("ota: https is not supported - use http://host/fw (or just "
               "the host)\n");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (strstr(arg, "://")) {
        strlcpy(url, arg, sizeof(url));
    } else if (strchr(arg, '/')) {
        snprintf(url, sizeof(url), "http://%s", arg);
    } else {
        if (arg[0] == '@') arg++;   /* forgive @one.local */
        snprintf(url, sizeof(url), "http://%s/fw", arg);
    }

    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    if (!dst) {
        printf("ota: no update partition?!\n");
        return ESP_FAIL;
    }
    printf("ota: %s -> %s (keep power on; ~10-60s)\n", url, dst->label);
    {
        const esp_app_desc_t *me0 = esp_app_get_description();
        whm_ui_ota_begin(me0 ? me0->version : "?", NULL,
                         (uint32_t)(dst->size / 1024));
    }
    char *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(4096);
    if (!buf) {
        whm_ui_ota_phase(3, "NO MEMORY");
        return ESP_ERR_NO_MEM;
    }

    esp_ota_handle_t oh = 0;          /* 0: the slot needs erasing */
    esp_err_t err = ESP_FAIL;
    char why[20] = "";
    int rc = PULL_FATAL, again_s = 0;
    for (int t = 1; t <= OTA_TRIES; t++) {
        if (t > 1) {
            /* the source's Retry-After, else 3-8 s - panels that failed
               together don't come back together */
            int w = again_s ? again_s : 3 + (int)(esp_random() % 6u);
            char rw[20];
            snprintf(rw, sizeof(rw), "%.12s %d/%d", why, t, OTA_TRIES);
            whm_ui_ota_phase(5, rw);     /* RETRY */
            printf("ota: try %d of %d in %d s\n", t, OTA_TRIES, w);
            vTaskDelay(pdMS_TO_TICKS(w * 1000));
        }
        if (!oh) {
            /* ERASE BEFORE CONNECT: esp_ota_begin with SIZE_UNKNOWN
               erases the whole 3MB slot (~10-20s). Doing it after open()
               left the server pushing into a deaf client: httpd send
               timed out at 5s (errno 11 @8192) while we erased - the
               zero-window deadlock behind every 11KB truncation. */
            whm_ui_ota_phase(4, NULL);   /* ERASING */
            printf("ota: erasing target slot (~10-20s - normal, do not "
                   "power off)\n");
            esp_err_t e0 = esp_ota_begin(dst, OTA_SIZE_UNKNOWN, &oh);
            if (e0 != ESP_OK) {
                printf("ota: erase/begin failed: %s\n", esp_err_to_name(e0));
                whm_ui_ota_phase(3, "ERASE FAIL");
                oh = 0;
                err = e0;
                break;
            }
        }
        long wrote = 0;
        rc = ota_pull(url, dst, oh, buf, &wrote, &again_s, why, sizeof(why));
        if (rc == PULL_OK || rc == PULL_FATAL) break;
        if (wrote > 0) {                 /* written: erase again first */
            esp_ota_abort(oh);
            oh = 0;
        }
    }
    free(buf);
    if (rc != PULL_OK) {
        if (oh) esp_ota_abort(oh);
        whm_ui_ota_phase(3, why[0] ? why : "FAILED");
        printf("ota: FAILED (%s)%s - boot unchanged\n", why[0] ? why : "?",
               rc == PULL_FATAL ? "" : " after every try");
        return err != ESP_FAIL ? err : ESP_FAIL;
    }

    whm_ui_ota_phase(1, NULL);           /* VERIFYING */
    err = esp_ota_end(oh);               /* consumed either way */
    if (err != ESP_OK) {
        whm_ui_ota_phase(3, "INVALID");
        printf("ota: image INVALID: %s (boot unchanged)\n",
               esp_err_to_name(err));
        return err;
    }
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(dst, &d) == ESP_OK) {
        printf("ota: validated %s v%s (built %s %s)\n",
               d.project_name, d.version, d.date, d.time);
    } else {
        strlcpy(d.version, "?", sizeof(d.version));
    }
    whm_ui_ota_phase(2, NULL);
    err = esp_ota_set_boot_partition(dst);
    if (err != ESP_OK) {
        whm_ui_ota_phase(3, "SET BOOT");
        printf("ota: set_boot failed: %s\n", esp_err_to_name(err));
        return err;
    }
    printf("ota: staged %s on %s - validated, rebooting\n", d.version,
           dst->label);
    whm_sync_fleet_result_now(0);       /* (rc6) the sender hears it now */
    ESP_LOGI(TAG, "staged %s on %s", d.version, dst->label);
    for (int cd = 5; cd >= 1; cd--) {   /* the panel says REBOOTING; make
                                           it true (owner's premiere photos) */
        whm_ui_ota_count((uint8_t)cd);
        printf("ota: rebooting in %d\n", cd);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    printf("ota: restarting now\n");
    esp_restart();
    return ESP_OK;
}

void whm_ota_status_print(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    const esp_app_desc_t *me = esp_app_get_description();
    printf("running:  %s  %s v%s (built %s %s)\n",
           run ? run->label : "?", me->project_name, me->version,
           me->date, me->time);
    if (boot && run && boot != run) {
        esp_app_desc_t d;
        if (esp_ota_get_partition_description(boot, &d) == ESP_OK) {
            printf("staged:   %s  v%s - reboots into this\n",
                   boot->label, d.version);
        } else {
            printf("staged:   %s (unreadable?)\n", boot->label);
        }
    } else {
        printf("staged:   (none - boot == running)\n");
    }
    printf("next slot: %s\n", next ? next->label : "?");
    printf("usage: ota <host|url>   ('ota one.local' pulls that node's "
           "running image)\n");
}

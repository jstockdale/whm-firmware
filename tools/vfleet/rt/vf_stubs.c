/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: what a virtual panel does not have yet, said so.
 *
 * Bluetooth (wh-link, the BLE gamepad): no radio - the link is down, as a
 * panel whose BLE is disabled. SSH (wolfSSH on :22): not in this slice -
 * 'ssh' says so. Album art (the ROM's JPEG decoder): not in this slice -
 * the art is the placeholder, as for a file whose JPEG will not decode.
 * The console's USB-Serial-JTAG driver: the fleet runner's relay is the
 * USB device (line endings there). linenoise: the firmware has its own
 * line editor; IDF's console links one function of it. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "vf.h"
#include "vf_drv.h"
#include "vf_net.h"
#include "whlink.h"
#include "whpad.h"
#include "whssh.h"

/* ---- wh-link (main/whlink.h) */
void whm_whlink_init(void)
{
    nvs_handle_t h;
    uint8_t dis = 0;
    if (nvs_open("whlink", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "disable", &dis);
        nvs_close(h);
    }
    if (dis) printf("whlink: DISABLED ('ble enable' to turn back on)\n");
    else printf("whlink: no Bluetooth on a virtual panel - the link stays down\n");
}
void whm_whlink_pair_window(uint32_t secs)
{
    (void)secs;
    printf("whlink: no Bluetooth on a virtual panel - no pairing window\n");
}
void whm_whlink_off(void) { }
void whm_whlink_status_print(void)
{
    printf("whlink: idle | window closed | mtu pref 517\n");
    printf("whlink: no Bluetooth on a virtual panel\n");
}
void whm_whlink_status_line(char *out, size_t cap) { snprintf(out, cap, "down (no Bluetooth: a virtual panel)"); }
void whm_whlink_sas_result(bool match) { (void)match; }
void whm_whlink_forget(void) { }
void whm_whlink_feed(bool on) { (void)on; }
const char *whm_whlink_radio_state(void) { return "off"; }

/* ---- the BLE gamepad (components/whpad) */
void whpad_set_inject(whpad_inject_fn fn) { (void)fn; }
int whpad_pair(int secs)
{
    (void)secs;
    return -1;                   /* "BLE is down" */
}
void whpad_forget(void) { }
void whpad_status(char *out, int cap) { snprintf(out, (size_t)cap, "pad: none (no Bluetooth on a virtual panel)\n"); }

/* ---- SSH (components/whssh) */
void wh_ssh_start(void) { ESP_LOGI("ssh", "not in the virtual fleet yet (slice 3): no listener on :22"); }
void wh_ssh_cmd(wh_out_fn out, void *ctx, char **av, int n)
{
    (void)av; (void)n;
    out(ctx, "ssh: not in the virtual fleet yet (slice 3) - no server, no keys\n");
}
void whssh_log_hook_init(void) { }
void whssh_log_set_active(bool on) { (void)on; }
bool whssh_log_take(char *out, size_t cap)
{
    (void)out; (void)cap;
    return false;
}
unsigned whssh_log_dropped_take(void) { return 0; }
void whssh_log_nowait(void *task) { (void)task; }

/* ---- the ROM's TJpgDec */
JRESULT jd_prepare(JDEC *jd, UINT (*infunc)(JDEC *, BYTE *, UINT), void *pool, UINT sz_pool, void *dev)
{
    (void)pool; (void)sz_pool;
    memset(jd, 0, sizeof(*jd));
    jd->infunc = infunc;
    jd->device = dev;
    return JDR_FMT3;             /* "not supported": the firmware draws its placeholder */
}
JRESULT jd_decomp(JDEC *jd, UINT (*outfunc)(JDEC *, void *, JRECT *), BYTE scale)
{
    (void)jd; (void)outfunc; (void)scale;
    return JDR_FMT3;
}

/* ---- the console's USB device */
esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t usb_serial_jtag_driver_uninstall(void) { return ESP_OK; }
bool usb_serial_jtag_is_connected(void) { return true; }
void usb_serial_jtag_vfs_use_driver(void) { }
void usb_serial_jtag_vfs_use_nonblocking(void) { }
esp_err_t usb_serial_jtag_vfs_set_rx_line_endings(esp_line_endings_t m) { (void)m; return ESP_OK; }
esp_err_t usb_serial_jtag_vfs_set_tx_line_endings(esp_line_endings_t m) { (void)m; return ESP_OK; }

void vf_console_io_init(void) { }

/* ---- linenoise: IDF's console links its completion hook */
typedef struct linenoiseCompletions linenoiseCompletions;
void linenoiseAddCompletion(linenoiseCompletions *lc, const char *str) { (void)lc; (void)str; }

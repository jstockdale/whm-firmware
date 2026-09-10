/* whpad.c - one BLE gamepad, one panel, the walker obeys.
 * Central-role flow: scan (svc 0x1812 or appearance gamepad/joystick)
 * -> connect -> encrypt (HID mandates it; JustWorks bond persists in
 * the NimBLE NVS store) -> subscribe every Report (0x2A4D) notify ->
 * parse with an Xbox-BLE quirk map + a generic byte-0 fallback ->
 * inject acts on STATE CHANGE only. All buffers tiny; runs entirely
 * on the NimBLE host task. */
#include "whpad.h"
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_store.h"
#include "esp_timer.h"

static const char *TAG = "pad";
#define U16_HID   0x1812
#define U16_RMAP  0x2A4B
#define U16_REPT  0x2A4D
#define U16_CCCD  0x2902

enum { P_IDLE, P_SCAN, P_CONN, P_ENC, P_DISC, P_READY };
static volatile int s_st = P_IDLE;
static uint16_t s_conn = 0xFFFF;
static ble_addr_t s_peer;
static char s_name[24];
static whpad_inject_fn s_inject;
static uint32_t s_rx, s_inj;
static int64_t s_last_us;
static uint8_t s_dir;                 /* 0 C, 1 L, 2 R */
static uint8_t s_btn;                 /* prev buttons byte */
static bool s_xbox;

void whpad_set_inject(whpad_inject_fn fn) { s_inject = fn; }

static void inj(uint8_t act)
{ if (s_inject) { s_inject(act); s_inj++; } }

/* ---- report parsing: quirk first, generic second ---- */
static void parse_report(const uint8_t *d, int n)
{
    s_rx++; s_last_us = esp_timer_get_time();
    uint8_t dir = 0, btn = 0;
    if (s_xbox && n >= 15) {
        uint16_t x = d[0] | (d[1] << 8);
        uint8_t hat = d[12];
        if (x < 22000 || hat == 7 || hat == 6 || hat == 8) dir = 1;
        else if (x > 43000 || hat == 3 || hat == 2 || hat == 4) dir = 2;
        btn = d[13];                  /* bit0 A, bit1 B */
    } else if (n >= 3) {
        uint8_t x = d[0];
        if (x < 0x50) dir = 1; else if (x > 0xB0) dir = 2;
        btn = d[n - 2] | d[n - 1];
    } else return;
    if (dir != s_dir) {
        inj(dir == 1 ? 1 : dir == 2 ? 2 : 3);
        s_dir = dir;
    }
    uint8_t rise = btn & ~s_btn;
    if (rise & 0x01) inj(4);          /* A / south = jump */
    if (rise & 0x02 && s_dir == 0) inj(3);
    s_btn = btn;
}

static int on_notify(uint16_t ch, const struct os_mbuf *om)
{
    uint8_t buf[24];
    int n = OS_MBUF_PKTLEN(om);
    if (n > (int)sizeof buf) n = sizeof buf;
    os_mbuf_copydata(om, 0, n, buf);
    parse_report(buf, n);
    (void)ch;
    return 0;
}

/* ---- discovery: subscribe every 0x2A4D with notify ---- */
static int dsc_cb(uint16_t conn, const struct ble_gatt_error *e,
                  uint16_t chr_val, const struct ble_gatt_dsc *d,
                  void *arg)
{
    if (e->status == 0 && d &&
        ble_uuid_u16(&d->uuid.u) == U16_CCCD) {
        uint8_t v[2] = { 1, 0 };
        ble_gattc_write_flat(conn, d->handle, v, 2, NULL, NULL);
    }
    return 0;
}
static int chr_cb(uint16_t conn, const struct ble_gatt_error *e,
                  const struct ble_gatt_chr *c, void *arg)
{
    static uint16_t last_val;
    if (e->status == 0 && c) {
        if (ble_uuid_u16(&c->uuid.u) == U16_REPT &&
            (c->properties & BLE_GATT_CHR_PROP_NOTIFY)) {
            ble_gattc_disc_all_dscs(conn, c->val_handle,
                                    c->val_handle + 3, dsc_cb, NULL);
        }
        last_val = c->val_handle;
    } else if (e->status == BLE_HS_EDONE) {
        s_st = P_READY;
        ESP_LOGI(TAG, "pad ready: %s", s_name);
    }
    (void)arg; (void)last_val;
    return 0;
}
static int svc_cb(uint16_t conn, const struct ble_gatt_error *e,
                  const struct ble_gatt_svc *s, void *arg)
{
    if (e->status == 0 && s)
        ble_gattc_disc_all_chrs(conn, s->start_handle,
                                s->end_handle, chr_cb, NULL);
    return 0;
}

/* ---- GAP ---- */
static int gap_ev(struct ble_gap_event *ev, void *arg);

static void start_disc(int secs)
{
    struct ble_gap_disc_params p = { 0 };
    p.passive = 0; p.filter_duplicates = 1;
    p.itvl = 0x50; p.window = 0x30;
    ble_gap_disc(BLE_OWN_ADDR_PUBLIC, secs * 1000, &p, gap_ev, NULL);
    s_st = P_SCAN;
    ESP_LOGI(TAG, "pairing window %ds - put the pad in pair mode",
             secs);
}

static bool adv_is_pad(const struct ble_gap_disc_desc *d)
{
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0)
        return false;
    for (int i = 0; i < f.num_uuids16; i++)
        if (ble_uuid_u16(&f.uuids16[i].u) == U16_HID) goto yes;
    if (f.appearance_is_present &&
        (f.appearance == 0x03C4 || f.appearance == 0x03C3)) goto yes;
    return false;
yes:
    if (f.name && f.name_len) {
        int n = f.name_len < 23 ? f.name_len : 23;
        memcpy(s_name, f.name, n); s_name[n] = 0;
        if (strstr(s_name, "Xbox")) s_xbox = true;
    }
    return true;
}

static int gap_ev(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC:
        if (s_st == P_SCAN && adv_is_pad(&ev->disc)) {
            s_peer = ev->disc.addr;
            ble_gap_disc_cancel();
            s_st = P_CONN;
            ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &s_peer, 15000,
                            NULL, gap_ev, NULL);
        }
        return 0;
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            s_conn = ev->connect.conn_handle;
            s_st = P_ENC;
            ble_gap_security_initiate(s_conn);
        } else { s_st = P_IDLE; }
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (ev->enc_change.status == 0 && s_st == P_ENC) {
            s_st = P_DISC;
            ble_uuid16_t u = BLE_UUID16_INIT(U16_HID);
            ble_gattc_disc_svc_by_uuid(s_conn, &u.u, svc_cb, NULL);
        }
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX:
        on_notify(ev->notify_rx.attr_handle, ev->notify_rx.om);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "pad gone (%d)", ev->disconnect.reason);
        s_conn = 0xFFFF; s_st = P_IDLE; s_dir = 0; s_btn = 0;
        return 0;
    default:
        return 0;
    }
    (void)arg;
}

int whpad_pair(int secs)
{
    if (!ble_hs_synced()) return -1;   /* 'ble enable' first */
    if (s_st == P_READY) return 1;     /* already have one */
    if (secs <= 0 || secs > 300) secs = 60;
    s_xbox = false; s_name[0] = 0;
    start_disc(secs);
    return 0;
}

void whpad_forget(void)
{
    if (s_conn != 0xFFFF)
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    ble_store_util_delete_peer(&s_peer);
    s_st = P_IDLE;
}

void whpad_status(char *out, int cap)
{
    static const char *nm[] = { "idle", "scanning", "connecting",
                                "encrypting", "discovering",
                                "READY" };
    int64_t age = s_last_us ?
        (esp_timer_get_time() - s_last_us) / 1000 : -1;
    snprintf(out, cap,
             "pad: %s%s%s | rx %lu | injected %lu | last %lldms\n",
             nm[s_st], s_name[0] ? " " : "", s_name,
             (unsigned long)s_rx, (unsigned long)s_inj,
             (long long)age);
}

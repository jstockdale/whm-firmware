/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the default event loop, esp_netif, esp_wifi, SNTP,
 * mDNS (see inc/vf_net.h).
 *
 * The station: esp_wifi_start() posts STA_START; esp_wifi_connect()
 * associates in ~120 ms when the panel's link (wlan0) is up and has its
 * address - STA_CONNECTED, then the address ~40 ms later as DHCP would
 * (IP_EVENT_STA_GOT_IP, and IDF's "sta ip:" line) - or, with the link
 * down, gives up after the 3 s a real scan takes (STA_DISCONNECTED, reason
 * 201 "no AP found"). A link that goes down while connected
 * (vfleet.py link <panel> down) disconnects (reason 200, beacon timeout)
 * and the firmware reconnects as it would. The access point: 'vfleet',
 * channel 6, WPA2; it answers whatever SSID the panel was given (the
 * password is not checked). RSSI: a steady -52 dBm minus 3 per panel
 * index, give or take 2. */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "vf.h"
#include "vf_net.h"
#include "vf_sys.h"

#define IFNAME "wlan0"
static const char *TAG_NETIF = "esp_netif_handlers";

ESP_EVENT_DEFINE_BASE(WIFI_EVENT);
ESP_EVENT_DEFINE_BASE(IP_EVENT);

/* ------------------------------------------------------------ the event loop */

typedef struct handler {
    esp_event_base_t base;
    int32_t id;
    esp_event_handler_t fn;
    void *arg;
    struct handler *next;
} handler_t;

typedef struct {
    esp_event_base_t base;
    int32_t id;
    void *data;
    size_t size;
} event_t;

static pthread_mutex_t s_em = PTHREAD_MUTEX_INITIALIZER;
static handler_t *s_handlers;
static QueueHandle_t s_evq;

static void event_task(void *arg)
{
    (void)arg;
    event_t e;
    for (;;) {
        if (xQueueReceive(s_evq, &e, portMAX_DELAY) != pdTRUE) continue;
        /* a snapshot: a handler may register or unregister */
        handler_t *list[32];
        int n = 0;
        pthread_mutex_lock(&s_em);
        for (handler_t *h = s_handlers; h && n < 32; h = h->next)
            if ((h->base == NULL || h->base == e.base) && (h->id == ESP_EVENT_ANY_ID || h->id == e.id))
                list[n++] = h;
        pthread_mutex_unlock(&s_em);
        for (int i = 0; i < n; i++) list[i]->fn(list[i]->arg, e.base, e.id, e.data);
        free(e.data);
    }
}

esp_err_t esp_event_loop_create_default(void)
{
    if (s_evq) return ESP_ERR_INVALID_STATE;
    s_evq = xQueueCreate(CONFIG_ESP_SYSTEM_EVENT_QUEUE_SIZE, sizeof(event_t));
    if (!s_evq) return ESP_ERR_NO_MEM;
    xTaskCreatePinnedToCore(event_task, "sys_evt", CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE, NULL, 20,
                            NULL, 0);
    return ESP_OK;
}

esp_err_t esp_event_loop_delete_default(void) { return ESP_ERR_NOT_SUPPORTED; }

static esp_err_t reg(esp_event_base_t base, int32_t id, esp_event_handler_t fn, void *arg, void **inst)
{
    if (!fn) return ESP_ERR_INVALID_ARG;
    handler_t *h = calloc(1, sizeof(*h));
    if (!h) return ESP_ERR_NO_MEM;
    h->base = base;
    h->id = id;
    h->fn = fn;
    h->arg = arg;
    vf_heap_stack(sizeof(*h) + 16, MALLOC_CAP_INTERNAL, true);
    pthread_mutex_lock(&s_em);
    handler_t **p = &s_handlers;           /* registration order */
    while (*p) p = &(*p)->next;
    *p = h;
    pthread_mutex_unlock(&s_em);
    if (inst) *inst = h;
    return ESP_OK;
}

esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id, esp_event_handler_t h, void *arg)
{
    return reg(base, id, h, arg, NULL);
}

esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t h,
                                              void *arg, esp_event_handler_instance_t *inst)
{
    return reg(base, id, h, arg, inst);
}

static esp_err_t unreg(handler_t *which, esp_event_base_t base, int32_t id, esp_event_handler_t fn)
{
    pthread_mutex_lock(&s_em);
    for (handler_t **p = &s_handlers; *p; p = &(*p)->next) {
        handler_t *h = *p;
        if (which ? h == which : (h->base == base && h->id == id && h->fn == fn)) {
            *p = h->next;
            pthread_mutex_unlock(&s_em);
            /* in flight in the loop's snapshot: never freed (a few bytes) */
            return ESP_OK;
        }
    }
    pthread_mutex_unlock(&s_em);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t esp_event_handler_unregister(esp_event_base_t base, int32_t id, esp_event_handler_t h)
{
    return unreg(NULL, base, id, h);
}

esp_err_t esp_event_handler_instance_unregister(esp_event_base_t base, int32_t id,
                                                esp_event_handler_instance_t inst)
{
    (void)base; (void)id;
    return unreg(inst, NULL, 0, NULL);
}

esp_err_t esp_event_post(esp_event_base_t base, int32_t id, const void *data, size_t size,
                         TickType_t ticks)
{
    if (!s_evq) return ESP_ERR_INVALID_STATE;
    event_t e = { .base = base, .id = id, .size = size };
    if (data && size) {
        e.data = malloc(size);
        if (!e.data) return ESP_ERR_NO_MEM;
        memcpy(e.data, data, size);
    }
    if (xQueueSend(s_evq, &e, ticks) != pdTRUE) {
        free(e.data);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t esp_event_isr_post(esp_event_base_t base, int32_t id, const void *data, size_t size,
                             BaseType_t *woken)
{
    if (woken) *woken = pdFALSE;
    return esp_event_post(base, id, data, size, 0);
}

/* ------------------------------------------------------------ esp_netif */

struct esp_netif_obj {
    const char *key;
    bool sta;
    char hostname[33];
};
static struct esp_netif_obj s_nif_sta = { "WIFI_STA_DEF", true, "" };
static struct esp_netif_obj s_nif_ap = { "WIFI_AP_DEF", false, "" };
static bool s_netif_up;

esp_err_t esp_netif_init(void)
{
    if (s_netif_up) return ESP_ERR_INVALID_STATE;
    s_netif_up = true;
    return ESP_OK;
}

esp_netif_t *esp_netif_create_default_wifi_sta(void) { return &s_nif_sta; }
esp_netif_t *esp_netif_create_default_wifi_ap(void) { return &s_nif_ap; }

esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key)
{
    if (!strcmp(key, s_nif_sta.key)) return &s_nif_sta;
    if (!strcmp(key, s_nif_ap.key)) return &s_nif_ap;
    return NULL;
}

/* wlan0's address, netmask: what the runner gave the panel's link */
static bool link_addr(uint32_t *ip, uint32_t *mask)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return false;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", IFNAME);
    bool ok = ioctl(s, SIOCGIFADDR, &ifr) == 0;
    if (ok) *ip = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;
    if (ok && ioctl(s, SIOCGIFNETMASK, &ifr) == 0) *mask = ((struct sockaddr_in *)&ifr.ifr_netmask)->sin_addr.s_addr;
    else ok = false;
    close(s);
    return ok;
}

/* wlan0 up with a carrier (its veth's other end up). Asked of the panel's
   own network namespace - an ioctl, not /sys/class/net: sysfs shows the
   namespace of whoever mounted it, the host's, where there is no wlan0 */
static bool link_up(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return false;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", IFNAME);
    bool up = ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) && (ifr.ifr_flags & IFF_RUNNING);
    close(s);
    return up;
}

static volatile bool s_sta_connected, s_sta_has_ip;

esp_err_t esp_netif_get_ip_info(esp_netif_t *nif, esp_netif_ip_info_t *out)
{
    if (!nif || !out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (nif->sta) {
        uint32_t ip = 0, mask = 0;
        if (s_sta_has_ip && link_addr(&ip, &mask)) {
            out->ip.addr = ip;
            out->netmask.addr = mask;
            out->gw.addr = (ip & mask) | htonl(1);
        }
    } else {
        out->ip.addr = inet_addr("192.168.4.1");
        out->netmask.addr = inet_addr("255.255.255.0");
        out->gw.addr = inet_addr("192.168.4.1");
    }
    return ESP_OK;
}

esp_err_t esp_netif_get_mac(esp_netif_t *nif, uint8_t *mac)
{
    return esp_read_mac(mac, nif && !nif->sta ? ESP_MAC_WIFI_SOFTAP : ESP_MAC_WIFI_STA);
}

esp_err_t esp_netif_get_hostname(esp_netif_t *nif, const char **h)
{
    *h = nif->hostname;
    return ESP_OK;
}

esp_err_t esp_netif_set_hostname(esp_netif_t *nif, const char *h)
{
    snprintf(nif->hostname, sizeof(nif->hostname), "%s", h);
    return ESP_OK;
}

char *esp_ip4addr_ntoa(const esp_ip4_addr_t *addr, char *buf, int buflen)
{
    snprintf(buf, (size_t)buflen, IPSTR, IP2STR(addr));
    return buf;
}

uint32_t esp_ip4addr_aton(const char *addr) { return inet_addr(addr); }

/* ------------------------------------------------------------ esp_wifi */

static pthread_mutex_t s_wm = PTHREAD_MUTEX_INITIALIZER;
static bool s_wifi_init, s_wifi_started, s_connecting;
static wifi_mode_t s_mode = WIFI_MODE_NULL;
static wifi_config_t s_cfg_sta, s_cfg_ap;
static wifi_ps_type_t s_ps = WIFI_PS_MIN_MODEM;
static unsigned s_assoc_gen;           /* a connect/disconnect cancels an association in flight */
/* (rc16) the network's radios: one (as ever) or two - vf_panel.aps */
static const uint8_t k_bssids[2][6] = { { 0x02, 0x56, 0x46, 0x4c, 0x45, 0x54 },
                                        { 0x02, 0x56, 0x46, 0x4c, 0xa2, 0x02 } };
#define k_bssid (k_bssids[vf_panel.ap])
/* heard: by its --ap-hear bit, and not while <the panel's folder>/ap<i>.off
   is there (a test takes a radio away from one panel as it runs) */
static bool ap_heard(int i)
{
    if (i >= vf_panel.aps || !(vf_panel.ap_hear >> i & 1)) return false;
    char f[600];
    snprintf(f, sizeof(f), "%s/ap%d.off", vf_panel.dir, i);
    return access(f, F_OK) != 0;
}
/* the radio a join takes: the pinned one (-1: not heard), else the strongest */
static int ap_for_join(void)
{
    if (s_cfg_sta.sta.bssid_set) {
        for (int i = 0; i < vf_panel.aps; i++)
            if (!memcmp(s_cfg_sta.sta.bssid, k_bssids[i], 6)) return ap_heard(i) ? i : -1;
        return -1;
    }
    return vf_panel.ap_boot;
}
#define AP_SSID "vfleet"
#define AP_CHANNEL 6

static int8_t rssi_now(void)
{
    return (int8_t)(-52 - 3 * vf_panel.index + (int)(esp_random() % 5) - 2);
}

static void post_disconnected(uint8_t reason)
{
    wifi_event_sta_disconnected_t d;
    memset(&d, 0, sizeof(d));
    size_t n = strnlen((const char *)s_cfg_sta.sta.ssid, 32);
    memcpy(d.ssid, s_cfg_sta.sta.ssid, n);
    d.ssid_len = (uint8_t)n;
    memcpy(d.bssid, k_bssid, 6);
    d.reason = reason;
    d.rssi = rssi_now();
    esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &d, sizeof(d), portMAX_DELAY);
}

static void assoc_task(void *arg)
{
    unsigned gen = (unsigned)(uintptr_t)arg;
    int64_t give_up = vf_mono_ns() + 3000000000LL;
    vTaskDelay(pdMS_TO_TICKS(120));
    for (;;) {
        pthread_mutex_lock(&s_wm);
        bool cancelled = gen != s_assoc_gen || !s_wifi_started;
        pthread_mutex_unlock(&s_wm);
        if (cancelled) vTaskDelete(NULL);
        uint32_t ip, mask;
        if (ap_for_join() < 0) {                /* (rc16) the pinned radio is not heard */
            vTaskDelay(pdMS_TO_TICKS(1500));
            pthread_mutex_lock(&s_wm);
            bool mine = gen == s_assoc_gen;
            if (mine) s_connecting = false;
            pthread_mutex_unlock(&s_wm);
            if (mine) post_disconnected(201);  /* NO_AP_FOUND */
            vTaskDelete(NULL);
        }
        if (link_up() && link_addr(&ip, &mask)) break;
        if (vf_mono_ns() > give_up) {
            pthread_mutex_lock(&s_wm);
            s_connecting = false;
            pthread_mutex_unlock(&s_wm);
            post_disconnected(201);            /* NO_AP_FOUND */
            vTaskDelete(NULL);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    pthread_mutex_lock(&s_wm);
    if (gen != s_assoc_gen) {
        pthread_mutex_unlock(&s_wm);
        vTaskDelete(NULL);
    }
    s_connecting = false;
    vf_panel.ap = ap_for_join() < 0 ? vf_panel.ap_boot : ap_for_join();   /* (rc16) */
    s_sta_connected = true;
    pthread_mutex_unlock(&s_wm);
    wifi_event_sta_connected_t c;
    memset(&c, 0, sizeof(c));
    size_t n = strnlen((const char *)s_cfg_sta.sta.ssid, 32);
    memcpy(c.ssid, s_cfg_sta.sta.ssid, n);
    c.ssid_len = (uint8_t)n;
    memcpy(c.bssid, k_bssid, 6);
    c.channel = AP_CHANNEL;
    c.authmode = WIFI_AUTH_WPA2_PSK;
    c.aid = (uint16_t)(vf_panel.index + 1);
    printf("I (%u) wifi:connected with %.*s, aid = %u, channel %d, BW20, bssid = " MACSTR "\n",
           (unsigned)esp_log_timestamp(), (int)n, (const char *)s_cfg_sta.sta.ssid, c.aid, AP_CHANNEL,
           MAC2STR(k_bssid));
    esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &c, sizeof(c), portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(40));
    pthread_mutex_lock(&s_wm);
    bool still = gen == s_assoc_gen && s_sta_connected;
    if (still) s_sta_has_ip = true;
    pthread_mutex_unlock(&s_wm);
    if (still) {
        ip_event_got_ip_t g;
        memset(&g, 0, sizeof(g));
        g.esp_netif = &s_nif_sta;
        esp_netif_get_ip_info(&s_nif_sta, &g.ip_info);
        g.ip_changed = true;
        ESP_LOGI(TAG_NETIF, "sta ip: " IPSTR ", mask: " IPSTR ", gw: " IPSTR, IP2STR(&g.ip_info.ip),
                 IP2STR(&g.ip_info.netmask), IP2STR(&g.ip_info.gw));
        esp_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &g, sizeof(g), portMAX_DELAY);
    }
    vTaskDelete(NULL);
}

/* the link: a carrier lost while connected is a beacon timeout */
static void link_watch_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        bool up = link_up();
        bool drop = false;
        pthread_mutex_lock(&s_wm);
        if (!up && s_sta_connected) {
            s_sta_connected = false;
            s_sta_has_ip = false;
            s_assoc_gen++;
            drop = true;
        }
        pthread_mutex_unlock(&s_wm);
        if (drop) {
            printf("I (%u) wifi:bcn_timeout,ap_probe_send_start\n", (unsigned)esp_log_timestamp());
            post_disconnected(200);            /* BEACON_TIMEOUT */
        }
    }
}

esp_err_t esp_wifi_init(const wifi_init_config_t *cfg)
{
    (void)cfg;
    pthread_mutex_lock(&s_wm);
    bool again = s_wifi_init;
    s_wifi_init = true;
    pthread_mutex_unlock(&s_wm);
    if (!again) {
        /* the Wi-Fi driver, lwIP's tcpip task and their buffers: the
           bench log's drop across wifi start (post-whlink 158 KB ->
           post-wifi 104 KB), less what this runtime charges itself */
        vf_heap_reserve("wifi+lwip", 46 * 1024, 64 * 1024);
        xTaskCreatePinnedToCore(link_watch_task, "vf_link", 2048, NULL, 23, NULL, 0);
    }
    return ESP_OK;
}

esp_err_t esp_wifi_deinit(void) { return ESP_OK; }

esp_err_t esp_wifi_set_mode(wifi_mode_t mode)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    if (mode >= WIFI_MODE_MAX) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_wm);
    s_mode = mode;
    pthread_mutex_unlock(&s_wm);
    return ESP_OK;
}

esp_err_t esp_wifi_get_mode(wifi_mode_t *mode)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    *mode = s_mode;
    return ESP_OK;
}

esp_err_t esp_wifi_set_config(wifi_interface_t ifx, wifi_config_t *cfg)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    if (!cfg) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_wm);
    if (ifx == WIFI_IF_STA) s_cfg_sta = *cfg;
    else if (ifx == WIFI_IF_AP) s_cfg_ap = *cfg;
    pthread_mutex_unlock(&s_wm);
    return ifx == WIFI_IF_STA || ifx == WIFI_IF_AP ? ESP_OK : ESP_ERR_WIFI_IF;
}

esp_err_t esp_wifi_get_config(wifi_interface_t ifx, wifi_config_t *cfg)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    *cfg = ifx == WIFI_IF_STA ? s_cfg_sta : s_cfg_ap;
    return ESP_OK;
}

esp_err_t esp_wifi_start(void)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    pthread_mutex_lock(&s_wm);
    s_wifi_started = true;
    wifi_mode_t m = s_mode;
    pthread_mutex_unlock(&s_wm);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    printf("I (%u) wifi:mode : %s (" MACSTR ")\n", (unsigned)esp_log_timestamp(),
           m == WIFI_MODE_STA ? "sta" : m == WIFI_MODE_AP ? "softAP" : "sta+softAP", MAC2STR(mac));
    if (m == WIFI_MODE_STA || m == WIFI_MODE_APSTA)
        esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_START, NULL, 0, portMAX_DELAY);
    if (m == WIFI_MODE_AP || m == WIFI_MODE_APSTA)
        esp_event_post(WIFI_EVENT, WIFI_EVENT_AP_START, NULL, 0, portMAX_DELAY);
    return ESP_OK;
}

esp_err_t esp_wifi_stop(void)
{
    pthread_mutex_lock(&s_wm);
    bool was = s_sta_connected;
    s_wifi_started = false;
    s_sta_connected = s_sta_has_ip = false;
    s_assoc_gen++;
    pthread_mutex_unlock(&s_wm);
    if (was) post_disconnected(8);
    esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL, 0, portMAX_DELAY);
    return ESP_OK;
}

esp_err_t esp_wifi_connect(void)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    pthread_mutex_lock(&s_wm);
    if (!s_wifi_started) {
        pthread_mutex_unlock(&s_wm);
        return ESP_ERR_WIFI_NOT_STARTED;
    }
    if (s_mode != WIFI_MODE_STA && s_mode != WIFI_MODE_APSTA) {
        pthread_mutex_unlock(&s_wm);
        return ESP_ERR_WIFI_MODE;
    }
    if (!s_cfg_sta.sta.ssid[0]) {
        pthread_mutex_unlock(&s_wm);
        return ESP_ERR_WIFI_SSID;
    }
    if (s_connecting || s_sta_connected) {
        pthread_mutex_unlock(&s_wm);
        return ESP_ERR_WIFI_CONN;
    }
    s_connecting = true;
    unsigned gen = ++s_assoc_gen;
    pthread_mutex_unlock(&s_wm);
    xTaskCreatePinnedToCore(assoc_task, "vf_assoc", 3072, (void *)(uintptr_t)gen, 23, NULL, 0);
    return ESP_OK;
}

esp_err_t esp_wifi_disconnect(void)
{
    if (!s_wifi_init) return ESP_ERR_WIFI_NOT_INIT;
    pthread_mutex_lock(&s_wm);
    bool was = s_sta_connected || s_connecting;
    s_sta_connected = s_sta_has_ip = s_connecting = false;
    s_assoc_gen++;
    pthread_mutex_unlock(&s_wm);
    if (was) post_disconnected(8);             /* ASSOC_LEAVE */
    return ESP_OK;
}

esp_err_t esp_wifi_set_tx_done_cb(wifi_tx_done_cb_t cb)
{
    (void)cb;
    return ESP_OK;
}

esp_err_t esp_wifi_statis_dump(uint32_t modules)
{
    (void)modules;
    printf("wifi: a virtual panel has no radio - no driver counters\n");
    return ESP_OK;
}

static wifi_bandwidth_t s_vf_bw = WIFI_BW_HT40;   /* the driver's own default */
esp_err_t esp_wifi_set_bandwidth(wifi_interface_t ifx, wifi_bandwidth_t bw)
{
    (void)ifx;
    if (bw != WIFI_BW_HT20 && bw != WIFI_BW_HT40) return ESP_ERR_INVALID_ARG;
    s_vf_bw = bw;
    return ESP_OK;
}
esp_err_t esp_wifi_get_channel(uint8_t *primary, wifi_second_chan_t *second)
{
    if (primary) *primary = 1;
    if (second) *second = s_vf_bw == WIFI_BW_HT40 ? WIFI_SECOND_CHAN_ABOVE : WIFI_SECOND_CHAN_NONE;
    return ESP_OK;
}
esp_err_t esp_wifi_set_ps(wifi_ps_type_t type)
{
    s_ps = type;
    printf("I (%u) wifi:Set ps type: %d, coexist: 0\n", (unsigned)esp_log_timestamp(), (int)type);
    return ESP_OK;
}

esp_err_t esp_wifi_get_ps(wifi_ps_type_t *type)
{
    *type = s_ps;
    return ESP_OK;
}

static uint16_t s_scan_n;

esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *cfg, bool block)
{
    (void)cfg;
    if (!s_wifi_started) return ESP_ERR_WIFI_NOT_STARTED;
    if (s_mode == WIFI_MODE_AP) return ESP_ERR_WIFI_MODE;
    vTaskDelay(pdMS_TO_TICKS(block ? 1500 : 10));
    s_scan_n = 0;
    for (int i = 0; link_up() && i < vf_panel.aps; i++) s_scan_n += ap_heard(i);
    esp_event_post(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, NULL, 0, portMAX_DELAY);
    return ESP_OK;
}

esp_err_t esp_wifi_scan_stop(void) { return ESP_OK; }

esp_err_t esp_wifi_scan_get_ap_num(uint16_t *number)
{
    *number = s_scan_n;
    return ESP_OK;
}

static void ap_record_of(wifi_ap_record_t *r, int ap)
{
    memset(r, 0, sizeof(*r));
    memcpy(r->bssid, k_bssids[ap], 6);
    snprintf((char *)r->ssid, sizeof(r->ssid), "%s", AP_SSID);
    r->primary = AP_CHANNEL;
    r->rssi = ap == vf_panel.ap_boot ? rssi_now() : (int8_t)(rssi_now() - 16);   /* the far one */
    r->authmode = WIFI_AUTH_WPA2_PSK;
    r->pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
    r->group_cipher = WIFI_CIPHER_TYPE_CCMP;
    r->phy_11b = r->phy_11g = r->phy_11n = 1;
    snprintf(r->country.cc, sizeof(r->country.cc), "US");
}
static void ap_record(wifi_ap_record_t *r) { ap_record_of(r, vf_panel.ap); }

esp_err_t esp_wifi_scan_get_ap_records(uint16_t *number, wifi_ap_record_t *recs)
{
    uint16_t n = 0;
    for (int i = 0; i < vf_panel.aps && n < *number && n < s_scan_n; i++)
        if (ap_heard(i)) ap_record_of(&recs[n++], i);
    *number = n;
    s_scan_n = 0;                /* IDF frees the list once read */
    return ESP_OK;
}

esp_err_t esp_wifi_clear_ap_list(void)
{
    s_scan_n = 0;
    return ESP_OK;
}

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *info)
{
    if (!s_sta_connected) return ESP_ERR_WIFI_NOT_CONNECT;
    ap_record(info);
    /* the SSID the panel was given: the AP answers to it */
    memset(info->ssid, 0, sizeof(info->ssid));
    memcpy(info->ssid, s_cfg_sta.sta.ssid, strnlen((const char *)s_cfg_sta.sta.ssid, 32));
    return ESP_OK;
}

esp_err_t esp_wifi_sta_get_rssi(int *rssi)
{
    if (!s_sta_connected) return ESP_ERR_WIFI_NOT_CONNECT;
    *rssi = rssi_now();
    return ESP_OK;
}

esp_err_t esp_wifi_ap_get_sta_list(wifi_sta_list_t *sta)
{
    if (s_mode != WIFI_MODE_AP && s_mode != WIFI_MODE_APSTA) return ESP_ERR_WIFI_MODE;
    memset(sta, 0, sizeof(*sta));
    return ESP_OK;
}

int64_t vf_wifi_tsf_raw(int ifx)
{
    if (ifx == WIFI_IF_STA) return s_sta_connected ? vf_tsf_us() : 0;
    /* a SoftAP's TSF is its own beacon timer */
    return s_wifi_started ? vf_uptime_us() : 0;
}

int64_t esp_wifi_get_tsf_time(wifi_interface_t ifx)
{
    vf_may_block("the TSF read (esp_wifi_get_tsf_time: the Wi-Fi API's mutex)");
    return vf_wifi_tsf_raw((int)ifx);
}

esp_err_t esp_wifi_get_mac(wifi_interface_t ifx, uint8_t *mac)
{
    return esp_read_mac(mac, ifx == WIFI_IF_AP ? ESP_MAC_WIFI_SOFTAP : ESP_MAC_WIFI_STA);
}

esp_err_t esp_wifi_set_max_tx_power(int8_t power) { (void)power; return ESP_OK; }
esp_err_t esp_wifi_get_max_tx_power(int8_t *power) { *power = 80; return ESP_OK; }
esp_err_t esp_wifi_set_storage(int storage) { (void)storage; return ESP_OK; }

/* ------------------------------------------------------------ SNTP */

static pthread_mutex_t s_sm = PTHREAD_MUTEX_INITIALIZER;
static bool s_sntp_on;
static unsigned s_sntp_gen;
static uint32_t s_sntp_interval_ms = 3600000;
static sntp_sync_time_cb_t s_sntp_cb;
static char s_sntp_server[64] = "pool.ntp.org";
static sntp_sync_status_t s_sntp_status = SNTP_SYNC_STATUS_RESET;

static void sntp_task(void *arg)
{
    unsigned gen = (unsigned)(uintptr_t)arg;
    /* the first poll: a moment after start, once the station has its IP
       (lwIP's SNTP retries every 15 s until it gets an answer) */
    vTaskDelay(pdMS_TO_TICKS(1500));
    for (;;) {
        pthread_mutex_lock(&s_sm);
        bool live = s_sntp_on && gen == s_sntp_gen;
        uint32_t iv = s_sntp_interval_ms;
        sntp_sync_time_cb_t cb = s_sntp_cb;
        pthread_mutex_unlock(&s_sm);
        if (!live) vTaskDelete(NULL);
        if (s_sta_has_ip) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            struct timeval tv = { .tv_sec = ts.tv_sec, .tv_usec = ts.tv_nsec / 1000 };
            vf_wall_set_us((int64_t)tv.tv_sec * 1000000LL + tv.tv_usec);
            s_sntp_status = SNTP_SYNC_STATUS_COMPLETED;
            if (cb) cb(&tv);
            for (uint32_t waited = 0; waited < iv; waited += 1000) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                pthread_mutex_lock(&s_sm);
                live = s_sntp_on && gen == s_sntp_gen;
                if (s_sntp_interval_ms != iv) iv = s_sntp_interval_ms;
                pthread_mutex_unlock(&s_sm);
                if (!live) vTaskDelete(NULL);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(15000));
        }
    }
}

void esp_sntp_setoperatingmode(esp_sntp_operatingmode_t mode) { (void)mode; }
void esp_sntp_setservername(uint8_t idx, const char *server)
{
    if (idx == 0 && server) snprintf(s_sntp_server, sizeof(s_sntp_server), "%s", server);
}
const char *esp_sntp_getservername(uint8_t idx) { return idx == 0 ? s_sntp_server : NULL; }

void esp_sntp_init(void)
{
    pthread_mutex_lock(&s_sm);
    if (s_sntp_on) {
        pthread_mutex_unlock(&s_sm);
        return;
    }
    s_sntp_on = true;
    unsigned gen = ++s_sntp_gen;
    pthread_mutex_unlock(&s_sm);
    xTaskCreatePinnedToCore(sntp_task, "vf_sntp", 3072, (void *)(uintptr_t)gen, 18, NULL, 0);
}

void esp_sntp_stop(void)
{
    pthread_mutex_lock(&s_sm);
    s_sntp_on = false;
    s_sntp_gen++;
    pthread_mutex_unlock(&s_sm);
}

bool esp_sntp_enabled(void) { return s_sntp_on; }
void sntp_set_sync_interval(uint32_t ms)
{
    pthread_mutex_lock(&s_sm);
    s_sntp_interval_ms = ms < 15000 ? 15000 : ms;  /* lwIP's floor */
    pthread_mutex_unlock(&s_sm);
}
uint32_t sntp_get_sync_interval(void) { return s_sntp_interval_ms; }
void sntp_set_time_sync_notification_cb(sntp_sync_time_cb_t cb) { s_sntp_cb = cb; }
sntp_sync_status_t sntp_get_sync_status(void) { return s_sntp_status; }
void sntp_set_sync_mode(sntp_sync_mode_t mode) { (void)mode; }
bool sntp_restart(void)
{
    if (!s_sntp_on) return false;
    esp_sntp_stop();
    esp_sntp_init();
    return true;
}

/* ------------------------------------------------------------ mDNS */

static char s_mdns_host[64], s_mdns_inst[64];

esp_err_t mdns_init(void)
{
    vf_heap_reserve("mdns", 4 * 1024, 0);   /* its task (internal, 3 KB) and pcbs */
    return ESP_OK;
}
void mdns_free(void) { }
esp_err_t mdns_hostname_set(const char *h)
{
    snprintf(s_mdns_host, sizeof(s_mdns_host), "%s", h ? h : "");
    return ESP_OK;
}
esp_err_t mdns_instance_name_set(const char *n)
{
    snprintf(s_mdns_inst, sizeof(s_mdns_inst), "%s", n ? n : "");
    return ESP_OK;
}
esp_err_t mdns_service_add(const char *instance, const char *service, const char *proto, uint16_t port,
                           mdns_txt_item_t txt[], size_t num_items)
{
    (void)instance; (void)service; (void)proto; (void)port; (void)txt; (void)num_items;
    return ESP_OK;
}
esp_err_t mdns_service_remove(const char *service, const char *proto) { (void)service; (void)proto; return ESP_OK; }
esp_err_t mdns_service_txt_item_set(const char *service, const char *proto, const char *key, const char *value)
{
    (void)service; (void)proto; (void)key; (void)value;
    return ESP_OK;
}
esp_err_t mdns_query_ptr(const char *service, const char *proto, uint32_t timeout, size_t max_results,
                         mdns_result_t **results)
{
    (void)service; (void)proto; (void)max_results;
    vTaskDelay(pdMS_TO_TICKS(timeout));      /* the browse's wait */
    *results = NULL;                         /* nothing answers on the virtual LAN */
    return ESP_OK;
}
void mdns_query_results_free(mdns_result_t *results) { (void)results; }

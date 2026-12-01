/* THE SSH KEYS (0.74.2-rc8) - components/whssh/wh_ssh.c, the panel's real
 * source, built for the host around fakes of wolfSSH, sockets, NVS and
 * FreeRTOS (tools/sshkeys/stubinc), its SD root a temp dir.
 *
 * The owner, rc7: "there were keys saved to the sd card but they didn't load
 * on boot". 0.72.3 reloaded the authorized keys at the top of the listener's
 * loop - before accept() waited - so a client was checked against the keys
 * read when the listener BEGAN waiting: after a boot that is before /sdcard
 * mounts, and the first connection was refused; a key added to the card while
 * the listener waited missed the next client the same way. And the store had
 * no lock: the console's reloads (ssh addkey / rmkey) raced the handshake's
 * lookups.
 *
 *   ./sshkeys races     the boot race, a key added to / taken off the card
 *                       while the listener waits, the console's counts, NVS
 *                       as the fallback (and the note), bare 'ssh' status
 *   ./sshkeys threads   a console reloading as wh_ssh_start() runs (the boot
 *                       window), then while handshakes look keys up (run
 *                       under ThreadSanitizer: it must report nothing)
 * exit 0 = every case passes. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wh_ssh.c"            /* the server, as the panel builds it */

/* ---- the log: every line the server writes ---------------------------- */
static char g_log[1 << 16];
static size_t g_logn;
static pthread_mutex_t g_logmx = PTHREAD_MUTEX_INITIALIZER;
void t_log(char lvl, const char *tag, const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(b, sizeof b, "%c %s: ", lvl, tag);
    if (n < 0) n = 0;
    vsnprintf(b + n, sizeof b - (size_t)n, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_logmx);
    size_t l = strlen(b);
    if (g_logn + l + 2 < sizeof g_log) {
        memcpy(g_log + g_logn, b, l);
        g_logn += l;
        g_log[g_logn++] = '\n';
        g_log[g_logn] = 0;
    }
    pthread_mutex_unlock(&g_logmx);
    if (getenv("SSHKEYS_TRACE")) printf("    | %s\n", b);
}
static void log_clear(void) { pthread_mutex_lock(&g_logmx); g_logn = 0; g_log[0] = 0; pthread_mutex_unlock(&g_logmx); }

/* ---- FreeRTOS: a mutex is a pthread mutex (TSan sees it) --------------- */
struct t_sem { pthread_mutex_t m; };
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    struct t_sem *s = calloc(1, sizeof *s);
    pthread_mutex_init(&s->m, NULL);
    return s;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)t; pthread_mutex_lock(&s->m); return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { pthread_mutex_unlock(&s->m); return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { pthread_mutex_destroy(&s->m); free(s); }
void vTaskDelay(TickType_t t) { (void)t; }
static void (*g_ssh_task)(void *);
BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack,
                                   void *arg, unsigned prio, TaskHandle_t *h, int core)
{
    (void)stack; (void)arg; (void)prio; (void)h; (void)core;
    if (!strcmp(name, "ssh")) g_ssh_task = fn;      /* the test runs it */
    return pdPASS;
}

/* ---- NVS: a few blobs in memory ---------------------------------------- */
typedef struct { char ns[16], key[16]; unsigned char v[4096]; size_t n; int used; } nv_t;
static nv_t g_nv[8];
static char g_ns[8][16];
static nv_t *nv_find(nvs_handle_t h, const char *k, int make)
{
    if (h < 1 || h > 8) return NULL;
    for (int i = 0; i < 8; i++)
        if (g_nv[i].used && !strcmp(g_nv[i].ns, g_ns[h - 1]) && !strcmp(g_nv[i].key, k)) return &g_nv[i];
    if (!make) return NULL;
    for (int i = 0; i < 8; i++)
        if (!g_nv[i].used) {
            g_nv[i].used = 1;
            snprintf(g_nv[i].ns, sizeof g_nv[i].ns, "%s", g_ns[h - 1]);
            snprintf(g_nv[i].key, sizeof g_nv[i].key, "%s", k);
            return &g_nv[i];
        }
    return NULL;
}
esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h)
{
    (void)m;
    for (int i = 0; i < 8; i++)
        if (!g_ns[i][0] || !strcmp(g_ns[i], ns)) {
            snprintf(g_ns[i], sizeof g_ns[i], "%s", ns);
            *h = (nvs_handle_t)(i + 1);
            return ESP_OK;
        }
    return ESP_FAIL;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *v, size_t *len)
{
    nv_t *e = nv_find(h, k, 0);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    if (!v) { *len = e->n; return ESP_OK; }
    if (*len < e->n) return ESP_FAIL;
    memcpy(v, e->v, e->n);
    *len = e->n;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *v, size_t len)
{
    nv_t *e = nv_find(h, k, 1);
    if (!e || len > sizeof e->v) return ESP_FAIL;
    memcpy(e->v, v, len);
    e->n = len;
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{
    nv_t *e = nv_find(h, k, 0);
    if (e) e->used = 0;
    return e ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static void nv_reset(void)
{
    memset(g_nv, 0, sizeof g_nv);
    memset(g_ns, 0, sizeof g_ns);
    nvs_handle_t h;
    unsigned char hk[121];                       /* a host key: no keygen here */
    for (size_t i = 0; i < sizeof hk; i++) hk[i] = (unsigned char)(i * 7 + 1);
    nvs_open("ssh", NVS_READWRITE, &h);
    nvs_set_blob(h, "hostkey", hk, sizeof hk);
}

/* ---- the rest of the platform: inert -------------------------------------- */
static int64_t g_us;
int64_t esp_timer_get_time(void) { return g_us += 1000; }
void *heap_caps_malloc(size_t n, unsigned caps) { (void)caps; return malloc(n); }
void heap_caps_free(void *p) { free(p); }
size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 100000; }
size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return 50000; }
size_t heap_caps_get_allocated_size(void *p) { (void)p; return 0; }
struct t_mh { int x; };
multi_heap_handle_t multi_heap_register(void *start, size_t size) { (void)start; (void)size; static struct t_mh h; return &h; }
void *multi_heap_malloc(multi_heap_handle_t h, size_t n) { (void)h; return malloc(n); }
void multi_heap_free(multi_heap_handle_t h, void *p) { (void)h; free(p); }
size_t multi_heap_free_size(multi_heap_handle_t h) { (void)h; return 0; }
void multi_heap_get_info(multi_heap_handle_t h, multi_heap_info_t *i) { (void)h; memset(i, 0, sizeof(*i)); }
size_t multi_heap_get_allocated_size(multi_heap_handle_t h, void *p) { (void)h; (void)p; return 0; }
uint32_t esp_random(void) { return 4; }
void esp_fill_random(void *b, size_t n) { memset(b, 4, n); }
int usb_serial_jtag_write_bytes(const void *b, size_t n, uint32_t t) { (void)b; (void)t; return (int)n; }
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) { (void)key; return (esp_netif_t *)1; }
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *i) { (void)n; memset(i, 0, sizeof *i); return ESP_OK; }
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) { (void)ap; return ESP_FAIL; }
const esp_app_desc_t *esp_app_get_description(void) { static esp_app_desc_t d = { "host", "host" }; return &d; }
esp_err_t esp_console_run(const char *l, int *rc) { (void)l; if (rc) *rc = 0; return ESP_ERR_NOT_FOUND; }
bool whm_ui_egg_line(const char *l) { (void)l; return false; }
void whssh_log_set_active(bool on) { (void)on; }
bool whssh_log_take(char *out, size_t cap) { (void)out; (void)cap; return false; }
unsigned whssh_log_dropped_take(void) { return 0; }
/* (0.76.0-rc10) the allocators as wolfSSL keeps them: the last set wins. The
   real wolfCrypt_Init's first call (WOLFSSL_TRACK_MEMORY, InitMemoryTracker)
   installs the memory tracker's - pvPortMalloc, internal RAM - over whatever
   was set before it; later calls only count. wolfSSH_Init calls it. */
static wolfSSL_Malloc_cb g_al_m;
static wolfSSL_Free_cb g_al_f;
static wolfSSL_Realloc_cb g_al_r;
static int g_wc_inits;
static void *track_malloc(size_t n) { return malloc(n); }
static void track_free(void *p) { free(p); }
static void *track_realloc(void *p, size_t n) { return realloc(p, n); }
int wolfSSL_SetAllocators(wolfSSL_Malloc_cb m, wolfSSL_Free_cb f, wolfSSL_Realloc_cb r)
{ g_al_m = m; g_al_f = f; g_al_r = r; return 0; }
int wolfSSL_GetAllocators(wolfSSL_Malloc_cb *m, wolfSSL_Free_cb *f, wolfSSL_Realloc_cb *r)
{ *m = g_al_m; *f = g_al_f; *r = g_al_r; return 0; }
int wolfCrypt_Init(void)
{
    if (g_wc_inits++ == 0)
        wolfSSL_SetAllocators(track_malloc, track_free, track_realloc);
    return 0;
}
int wc_InitRng(WC_RNG *r) { (void)r; return -1; }
int wc_FreeRng(WC_RNG *r) { (void)r; return 0; }
int wc_ecc_init(ecc_key *k) { (void)k; return -1; }
int wc_ecc_make_key(WC_RNG *r, int ks, ecc_key *k) { (void)r; (void)ks; (void)k; return -1; }
int wc_ecc_free(ecc_key *k) { (void)k; return 0; }
int wc_EccKeyToDer(ecc_key *k, byte *o, word32 n) { (void)k; (void)o; (void)n; return -1; }

/* ---- the network: one listener, clients the test sends in ----------------- */
static jmp_buf g_stop;
static int g_accepts;
static int (*g_on_accept)(int call);    /* the test's script: an fd, or -2 to stop */
int t_socket(int d, int t, int p) { (void)d; (void)t; (void)p; return 3; }
int t_setsockopt(int fd, int l, int o, const void *v, socklen_t n) { (void)fd; (void)l; (void)o; (void)v; (void)n; return 0; }
int t_bind(int fd, const struct sockaddr *a, socklen_t n) { (void)fd; (void)a; (void)n; return 0; }
int t_listen(int fd, int n) { (void)fd; (void)n; return 0; }
int t_accept(int fd, struct sockaddr *__restrict a, socklen_t *__restrict n)
{
    (void)fd; (void)a; (void)n;
    int r = g_on_accept(++g_accepts);
    if (r == -2) longjmp(g_stop, 1);    /* nothing holds a lock while it waits here */
    return r;
}
ssize_t t_send(int fd, const void *b, size_t n, int f) { (void)fd; (void)b; (void)f; return (ssize_t)n; }
ssize_t t_recv(int fd, void *b, size_t n, int f) { (void)fd; (void)b; (void)n; (void)f; return 0; }
int t_shutdown(int fd, int h) { (void)fd; (void)h; return 0; }
int t_close(int fd) { (void)fd; return 0; }
int t_getpeername(int fd, struct sockaddr *__restrict a, socklen_t *__restrict n) { (void)fd; (void)a; (void)n; return -1; }

/* ---- wolfSSH: the handshake asks the server's user-auth callback about the
        key the client offers, and records the answer ---------------------- */
struct t_wolfssh { int fd; };
struct t_wolfssh_ctx { int x; };
static WS_CallbackUserAuth g_auth_cb;
static unsigned char g_offer[64];      /* the key the next client offers */
static unsigned g_offer_n;
static int g_auth_rc[16], g_nauth;
int wolfSSH_Init(void) { return wolfCrypt_Init() == 0 ? WS_SUCCESS : -1; }   /* as ssh.c's */
WOLFSSH_CTX *wolfSSH_CTX_new(byte side, void *heap) { (void)side; (void)heap; static struct t_wolfssh_ctx c; return &c; }
void wolfSSH_CTX_free(WOLFSSH_CTX *c) { (void)c; }
int wolfSSH_CTX_SetWindowPacketSize(WOLFSSH_CTX *c, word32 w, word32 p) { (void)c; (void)w; (void)p; return WS_SUCCESS; }
int wolfSSH_CTX_UsePrivateKey_buffer(WOLFSSH_CTX *c, const byte *k, word32 n, int f) { (void)c; (void)k; (void)n; (void)f; return WS_SUCCESS; }
void wolfSSH_SetUserAuth(WOLFSSH_CTX *c, WS_CallbackUserAuth cb) { (void)c; g_auth_cb = cb; }
WOLFSSH *wolfSSH_new(WOLFSSH_CTX *c) { (void)c; return calloc(1, sizeof(struct t_wolfssh)); }
void wolfSSH_free(WOLFSSH *s) { free(s); }
int wolfSSH_set_fd(WOLFSSH *s, int fd) { s->fd = fd; return WS_SUCCESS; }
static int offer(void)                 /* what a client's public-key auth sends */
{
    WS_UserAuthData d;
    memset(&d, 0, sizeof d);
    d.type = WOLFSSH_USERAUTH_PUBLICKEY;
    d.username = (const byte *)"john";
    d.usernameSz = 4;
    d.sf.publicKey.publicKeyType = (const byte *)"ssh-ed25519";
    d.sf.publicKey.publicKeyTypeSz = 11;
    d.sf.publicKey.publicKey = g_offer;
    d.sf.publicKey.publicKeySz = g_offer_n;
    return g_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &d, NULL);
}
int wolfSSH_accept(WOLFSSH *s)
{
    (void)s;
    int rc = offer();
    if (g_nauth < 16) g_auth_rc[g_nauth++] = rc;
    return WS_FATAL_ERROR;             /* the test asks who would get in, no more */
}
int wolfSSH_get_error(const WOLFSSH *s) { (void)s; return WS_FATAL_ERROR; }
int wolfSSH_GetSessionType(const WOLFSSH *s) { (void)s; return WOLFSSH_SESSION_UNKNOWN; }
const char *wolfSSH_GetSessionCommand(const WOLFSSH *s) { (void)s; return ""; }
int wolfSSH_stream_send(WOLFSSH *s, byte *b, word32 n) { (void)s; (void)b; return (int)n; }
int wolfSSH_stream_read(WOLFSSH *s, byte *b, word32 n) { (void)s; (void)b; (void)n; return WS_FATAL_ERROR; }
int wolfSSH_stream_exit(WOLFSSH *s, int st) { (void)s; (void)st; return WS_SUCCESS; }

/* ---- keys, the card, the console ------------------------------------------ */
static const char *g_sd = WHSSH_SD_ROOT;     /* run.sh: a temp dir, trailing / */
typedef struct { unsigned char blob[51]; char b64[80]; } tkey_t;
static void key_make(tkey_t *k, int seed)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 51; i++) k->blob[i] = (unsigned char)(seed * 37 + i * 11);
    int o = 0;
    for (int i = 0; i < 51; i += 3) {          /* 51 bytes: 68 digits, no padding */
        unsigned v = (unsigned)k->blob[i] << 16 | (unsigned)k->blob[i + 1] << 8 | k->blob[i + 2];
        k->b64[o++] = t[v >> 18 & 63]; k->b64[o++] = t[v >> 12 & 63];
        k->b64[o++] = t[v >> 6 & 63];  k->b64[o++] = t[v & 63];
    }
    k->b64[o] = 0;
}
static void sd_wipe(void)
{
    char p[600];
    snprintf(p, sizeof p, "%s.ssh/authorized_keys", g_sd); unlink(p);
    snprintf(p, sizeof p, "%s.ssh", g_sd); rmdir(p);
}
static void sd_add(const tkey_t *k, const char *comment)   /* as a computer writes the card */
{
    char p[600];
    snprintf(p, sizeof p, "%s.ssh", g_sd);
    mkdir(p, 0775);
    snprintf(p, sizeof p, "%s.ssh/authorized_keys", g_sd);
    FILE *f = fopen(p, "a");
    if (!f) { perror(p); exit(2); }
    fprintf(f, "ssh-ed25519 %s %s\n", k->b64, comment);
    fclose(f);
}
static void will_offer(const tkey_t *k) { memcpy(g_offer, k->blob, 51); g_offer_n = 51; }
static char g_out[8192];
static void con_out(void *ctx, const char *s) { (void)ctx; strncat(g_out, s, sizeof g_out - strlen(g_out) - 1); }
static void console(const char *line)            /* a line at the panel's console */
{
    char buf[400], *av[12];
    int n = 0;
    snprintf(buf, sizeof buf, "%s", line);
    for (char *t = strtok(buf, " "); t && n < 12; t = strtok(NULL, " ")) av[n++] = t;
    g_out[0] = 0;
    wh_ssh_cmd(con_out, NULL, av, n);
}

/* ---- a boot, and the clients that come ------------------------------------ */
static int g_fails;
#define CHECK(c, ...) do { if (c) { printf("  ok    " __VA_ARGS__); printf("\n"); } \
                           else { printf("  FAIL  " __VA_ARGS__); printf("\n"); g_fails++; } } while (0)
static void boot(void)
{
    g_nauth = 0; g_accepts = 0; g_ssh_task = NULL; g_auth_cb = NULL;
    log_clear();
    wh_ssh_start();
    if (!g_ssh_task || !g_auth_cb) { printf("  FAIL  wh_ssh_start() started no listener\n"); exit(1); }
}
static void serve(int (*script)(int))           /* the listener, until the script stops it */
{
    g_on_accept = script;
    if (!setjmp(g_stop)) g_ssh_task(NULL);
}

static tkey_t kA, kB, kC;
static int s_mount_then_A(int call)
{
    if (call == 1) { sd_add(&kA, "john@pikachu"); will_offer(&kA); return 10; }
    return -2;
}
static int s_A_then_add_B(int call)
{
    if (call == 1) { will_offer(&kA); return 11; }
    if (call == 2) { sd_add(&kB, "john@laptop"); will_offer(&kB); return 12; }
    return -2;
}
static int s_C_then_A(int call)
{
    if (call == 1) { will_offer(&kC); return 13; }
    if (call == 2) { will_offer(&kA); return 14; }
    return -2;
}
static int s_A_then_card_loses_A(int call)
{
    if (call == 1) { will_offer(&kA); return 15; }
    if (call == 2) { sd_wipe(); sd_add(&kB, "john@laptop"); will_offer(&kA); return 16; }
    return -2;
}
static int s_A_then_B(int call)
{
    if (call == 1) { will_offer(&kA); return 17; }
    if (call == 2) { will_offer(&kB); return 18; }
    return -2;
}

static void races(void)
{
    key_make(&kA, 1); key_make(&kB, 2); key_make(&kC, 3);

    /* 1. THE BOOT RACE: the listener starts (stage 2) before /sdcard mounts
          (stage 4); the card - with the owner's key on it - mounts while it
          waits; then he connects */
    nv_reset(); sd_wipe(); g_wc_inits = 0; boot();
    /* 0. (0.76.0-rc10) THE CRYPTO ARENA REALLY USED: after wh_ssh_start the
          allocators wolfSSL uses are the arena's, not the memory tracker's
          that wolfCrypt_Init's first call installs (until rc10 it came after
          ours, inside wolfSSH_Init, and replaced them); 'ssh' says so */
    CHECK(g_al_m && g_al_m != track_malloc && g_al_f != track_free && g_al_r != track_realloc &&
          g_wc_inits >= 1, "(rc10) wolfSSL allocates in the crypto arena after wh_ssh_start: the "
          "memory tracker that wolfCrypt_Init installs is replaced, not the arena's allocators");
    {
        char *av[] = { "ssh" };
        g_out[0] = 0;
        wh_ssh_cmd(con_out, NULL, av, 1);
        CHECK(strstr(g_out, "wolfSSL allocates there") != NULL,
              "(rc10) 'ssh' says wolfSSL allocates in the crypto arena");
    }
    CHECK(!strstr(g_log, "no client can authenticate") && strstr(g_log, "no authorized_keys yet"),
          "at boot, the card not mounted yet: says the keys are read as each client connects, "
          "not that no client can authenticate");
    serve(s_mount_then_A);
    CHECK(g_nauth == 1 && g_auth_rc[0] == WOLFSSH_USERAUTH_SUCCESS,
          "the first client after the boot gets in with the key on the card (%s)",
          g_nauth < 1 ? "no handshake" : g_auth_rc[0] == WOLFSSH_USERAUTH_SUCCESS ? "accepted" : "REJECTED");

    /* 2. THE HOT ADD: a key written to the card while the listener waits
          opens the next connection */
    nv_reset(); sd_wipe(); sd_add(&kA, "john@pikachu"); boot();
    serve(s_A_then_add_B);
    CHECK(g_nauth == 2 && g_auth_rc[0] == WOLFSSH_USERAUTH_SUCCESS &&
          g_auth_rc[1] == WOLFSSH_USERAUTH_SUCCESS,
          "a key added to the card while the listener waits opens the very next connection "
          "(%s, then %s)", g_nauth > 0 && g_auth_rc[0] == 0 ? "accepted" : "REJECTED",
          g_nauth > 1 && g_auth_rc[1] == 0 ? "accepted" : "REJECTED");

    /* 2b. THE HOT REMOVE: a key taken off the card while the listener waits
          (the card edited on a computer, or another card put in) no longer
          opens the next connection */
    nv_reset(); sd_wipe(); sd_add(&kA, "john@pikachu"); sd_add(&kB, "john@laptop"); boot();
    serve(s_A_then_card_loses_A);
    CHECK(g_nauth == 2 && g_auth_rc[0] == WOLFSSH_USERAUTH_SUCCESS &&
          g_auth_rc[1] == WOLFSSH_USERAUTH_INVALID_PUBLICKEY,
          "a key taken off the card while the listener waits is refused at the very next "
          "connection (%s, then %s)", g_nauth > 0 && g_auth_rc[0] == 0 ? "accepted" : "REJECTED",
          g_nauth > 1 && g_auth_rc[1] == 0 ? "ACCEPTED" : "refused");

    /* 2c. THE CONSOLE: 'ssh addkey sd' and 'ssh rmkey' say the count the
          stores hold, and the next client meets the new set */
    nv_reset(); sd_wipe(); sd_add(&kA, "john@pikachu"); boot();
    char sdl[200];
    snprintf(sdl, sizeof sdl, "ssh addkey sd ssh-ed25519 %s", kB.b64);
    console(sdl);
    CHECK(strstr(g_out, "key written to SD authorized_keys - 2 key(s) now") != NULL,
          "'ssh addkey sd' with one key on the card: written, 2 keys now (it said: %.*s)", (int)strcspn(g_out, "\n"), g_out);
    console("ssh rmkey 0");
    CHECK(strstr(g_out, "removed key #0 - 1 authorized key(s) now") != NULL,
          "'ssh rmkey 0': removed, 1 key now (it said: %.*s)", (int)strcspn(g_out, "\n"), g_out);
    serve(s_A_then_B);
    CHECK(g_nauth == 2 && g_auth_rc[0] == WOLFSSH_USERAUTH_INVALID_PUBLICKEY &&
          g_auth_rc[1] == WOLFSSH_USERAUTH_SUCCESS,
          "the next clients: the removed key refused, the added one accepted");

    /* 3. NVS IS THE FALLBACK: with a key on the card, a key added to NVS is
          not read - and 'ssh addkey' says so; the card's key still opens it */
    nv_reset(); sd_wipe(); sd_add(&kA, "john@pikachu"); boot();
    char line[200];
    snprintf(line, sizeof line, "ssh addkey ssh-ed25519 %s", kC.b64);
    console(line);
    CHECK(strstr(g_out, "key added to NVS") && strstr(g_out, "keys in NVS are not used"),
          "'ssh addkey' to NVS, with keys on the card: added, and it says NVS keys are not used");
    serve(s_C_then_A);
    CHECK(g_nauth == 2 && g_auth_rc[0] == WOLFSSH_USERAUTH_INVALID_PUBLICKEY &&
          g_auth_rc[1] == WOLFSSH_USERAUTH_SUCCESS,
          "the NVS-only key is refused while the card holds keys; the card's key gets in");

    /* 4. 'ssh' STATUS READS THE KEYS AS THEY ARE: after a boot whose load
          came before the card, before any client */
    nv_reset(); sd_wipe(); boot();
    sd_add(&kA, "john@pikachu"); sd_add(&kB, "john@laptop");
    console("ssh");
    CHECK(strstr(g_out, "|  2 authorized key(s)") != NULL,
          "bare 'ssh' after the card mounted counts the card's 2 keys (it said: %.*s)", (int)strcspn(g_out, "\n"), g_out);
}

/* 5. ONE LOCK: the console reloads (ssh addkey / rmkey / status) while the
      ssh task reloads for each client and its handshakes look keys up.
      Without the lock a lookup saw a half-loaded set; ThreadSanitizer
      reports any access to the store, or its count, outside the lock */
static int g_go;                       /* the start line (an atomic: the test's own) */
static void *reloader(void *a)
{
    (void)a;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) {}
    for (int i = 0; i < 4000; i++) {
        if (i % 4 == 0) console("ssh");     /* bare ssh: a reload, then the count */
        else authkeys_load();               /* as ssh addkey / rmkey reload */
    }
    return NULL;
}
/* 6. THE BOOT WINDOW: the console takes lines from stage 0, the listener
      starts in stage 2 - an 'ssh addkey' typed as the panel boots reloads
      while wh_ssh_start() does its own. The first rc8 build made the lock
      in wh_ssh_start(): a console reload begun before then ran unguarded
      (ThreadSanitizer: the race on the lock's pointer and the store) and
      gave back a lock it had not taken */
static int g_go0;
static void *boot_console(void *a)
{
    (void)a;
    while (!__atomic_load_n(&g_go0, __ATOMIC_ACQUIRE)) {}
    for (int i = 0; i < 400; i++) authkeys_load();
    return NULL;
}
static void threads(void)
{
    key_make(&kA, 1); key_make(&kB, 2);
    nv_reset(); sd_wipe(); sd_add(&kA, "john@pikachu"); sd_add(&kB, "john@laptop");
    pthread_t t0;
    pthread_create(&t0, NULL, boot_console, NULL);
    __atomic_store_n(&g_go0, 1, __ATOMIC_RELEASE);
    boot();                                 /* wh_ssh_start(), as stage 2 runs it */
    pthread_join(t0, NULL);
    CHECK(1, "400 console reloads while wh_ssh_start() runs (ThreadSanitizer would have "
          "stopped here)");
    will_offer(&kB);
    pthread_t t;
    pthread_create(&t, NULL, reloader, NULL);
    int bad = 0;
    __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 4000; i++) {       /* this thread is the ssh task: */
        if (i % 4 == 0) authkeys_load();    /* a client at the door, */
        if (offer() != WOLFSSH_USERAUTH_SUCCESS) bad++;   /* its handshake */
    }
    pthread_join(t, NULL);
    CHECK(bad == 0, "4,000 handshakes during 4,000 console reloads (1,000 of them a bare 'ssh'): "
          "every one accepted (%d refused)", bad);
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "races";
    printf("SSH KEYS (0.74.2-rc8): components/whssh/wh_ssh.c, %s\n", what);
    if (!strcmp(what, "threads")) threads();
    else races();
    printf("SSH KEYS %s: %s\n", what, g_fails ? "FAILURES" : "ALL PASS");
    return g_fails ? 1 : 0;
}

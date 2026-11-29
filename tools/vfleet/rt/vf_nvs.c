/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: NVS - IDF's semantics on a file (the panel's nvs.txt).
 *
 * As IDF 5.5 (nvs_api.cpp, nvs_storage.cpp, nvs_page.cpp): an entry is
 * (namespace, key, type); a get of a key stored as another type is
 * ESP_ERR_NVS_TYPE_MISMATCH; a set of another type replaces the old entry;
 * keys and namespaces are 15 characters at most; a read-only open of a
 * namespace never written is ESP_ERR_NVS_NOT_FOUND; a string or blob read
 * with no buffer answers its length, into a short one
 * ESP_ERR_NVS_INVALID_LENGTH (and the length); strings up to 4000 bytes.
 * Every set and erase reaches the file before it returns - IDF writes the
 * flash in nvs_set_*, not in nvs_commit - so a crash or a power-off
 * keeps what was set. The partition's room (24 KB: 5 usable pages of 126
 * entries) is counted; past it, ESP_ERR_NVS_NOT_ENOUGH_SPACE.
 *
 * nvs.txt is text, one entry a line: namespace TAB key TAB type TAB hex
 * value - the runner reads and seeds it.
 *
 * Faults on demand: VFLEET_NVS_FAIL="ns/key:n[,ns/key:n...]" makes the
 * next n reads of that key fail with ESP_FAIL - an error other than "no
 * such key", as a broker timeout or a flash error gives the firmware -
 * each one said on stderr ("read failed on purpose"). */
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "vf.h"
#include "vf_net.h"

#define FILE_NAME "nvs.txt"
#define SLOTS (5 * 126)
#define MAX_HANDLES 64

typedef struct {
    char ns[16];
    char key[16];
    nvs_type_t type;
    uint32_t len;               /* str: with its NUL */
    uint8_t *data;              /* str/blob: len bytes; ints: 8 bytes LE */
} ent_t;

static pthread_mutex_t s_m = PTHREAD_MUTEX_INITIALIZER;
/* reads and writes per key, for the runner's dump (SIGUSR1) */
#define KEYSTATS 128
static struct { char ns[16], key[16]; uint32_t reads, writes; } s_ks[KEYSTATS];
static void keystat(const char *ns, const char *key, bool write)
{
    for (int i = 0; i < KEYSTATS; i++) {
        if (!s_ks[i].key[0]) {
            snprintf(s_ks[i].ns, sizeof(s_ks[i].ns), "%s", ns);
            snprintf(s_ks[i].key, sizeof(s_ks[i].key), "%s", key);
        }
        if (!strcmp(s_ks[i].ns, ns) && !strcmp(s_ks[i].key, key)) {
            if (write) s_ks[i].writes++;
            else s_ks[i].reads++;
            return;
        }
    }
}
/* VFLEET_NVS_FAIL (above), read at the first get */
#define FAULTS 8
static struct { char ns[16], key[16]; int left; } s_fault[FAULTS];
static bool s_fault_read;
static void faults_load(void)
{
    s_fault_read = true;
    const char *v = getenv("VFLEET_NVS_FAIL");
    if (!v) return;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", v);
    int n = 0;
    char *save = NULL;
    for (char *t = strtok_r(buf, ",", &save); t && n < FAULTS; t = strtok_r(NULL, ",", &save)) {
        char *slash = strchr(t, '/'), *colon = strrchr(t, ':');
        if (!slash || !colon || colon < slash) vf_fatal("VFLEET_NVS_FAIL: '%s' is not ns/key:n", t);
        *slash = 0;
        *colon = 0;
        if (strlen(t) > 15 || strlen(slash + 1) > 15) vf_fatal("VFLEET_NVS_FAIL: a name over 15 characters");
        memcpy(s_fault[n].ns, t, strlen(t) + 1);
        memcpy(s_fault[n].key, slash + 1, strlen(slash + 1) + 1);
        s_fault[n].left = atoi(colon + 1);
        n++;
    }
}
/* under s_m */
static bool fault_now(const char *ns, const char *key)
{
    if (!s_fault_read) faults_load();
    for (int i = 0; i < FAULTS; i++) {
        if (s_fault[i].left > 0 && !strcmp(s_fault[i].ns, ns) && !strcmp(s_fault[i].key, key)) {
            s_fault[i].left--;
            fprintf(stderr, "vfleet: nvs %s/%s: read failed on purpose (VFLEET_NVS_FAIL; %d more)\n", ns, key,
                    s_fault[i].left);
            return true;
        }
    }
    return false;
}

static ent_t *s_ent;
static size_t s_n, s_cap;
static bool s_init;
static struct { bool used; char ns[16]; nvs_open_mode_t mode; } s_h[MAX_HANDLES];

static bool is_int(nvs_type_t t) { return t != NVS_TYPE_STR && t != NVS_TYPE_BLOB; }

static size_t slots_of(const ent_t *e)
{
    if (is_int(e->type)) return 1;
    /* a str/blob: its header entry, its data in 32-byte entries (a blob
       also an index entry) */
    return 1 + (e->len + 31) / 32 + (e->type == NVS_TYPE_BLOB ? 1 : 0);
}

static size_t slots_used(void)
{
    size_t k = 0;
    char last[16] = "";
    for (size_t i = 0; i < s_n; i++) k += slots_of(&s_ent[i]);
    /* each namespace: one entry */
    for (size_t i = 0; i < s_n; i++) {
        bool seen = false;
        for (size_t j = 0; j < i; j++)
            if (!strcmp(s_ent[j].ns, s_ent[i].ns)) { seen = true; break; }
        if (!seen) k++;
    }
    (void)last;
    return k;
}

static ent_t *find(const char *ns, const char *key)
{
    for (size_t i = 0; i < s_n; i++)
        if (!strcmp(s_ent[i].ns, ns) && !strcmp(s_ent[i].key, key)) return &s_ent[i];
    return NULL;
}

static bool ns_exists(const char *ns)
{
    for (size_t i = 0; i < s_n; i++)
        if (!strcmp(s_ent[i].ns, ns)) return true;
    return false;
}

static bool save(void)
{
    size_t cap = 4096, k = 0;
    char *b = malloc(cap);
    if (!b) return false;
    for (size_t i = 0; i < s_n; i++) {
        ent_t *e = &s_ent[i];
        size_t need = 64 + (size_t)e->len * 2 + 4;
        if (k + need >= cap) {
            cap = (k + need) * 2;
            char *nb = realloc(b, cap);
            if (!nb) { free(b); return false; }
            b = nb;
        }
        k += (size_t)sprintf(b + k, "%s\t%s\t%02x\t", e->ns, e->key, (unsigned)e->type);
        for (uint32_t j = 0; j < e->len; j++) k += (size_t)sprintf(b + k, "%02x", e->data[j]);
        b[k++] = '\n';
    }
    bool ok = vf_write_file(FILE_NAME, b, k);
    free(b);
    return ok;
}

static int hexv(int c) { return isdigit(c) ? c - '0' : (tolower(c) - 'a' + 10); }

static __thread char t_p[600];

static void load(void)
{
    char *p = t_p;
    FILE *f = fopen(vf_path(FILE_NAME, p, sizeof(t_p)), "r");
    if (!f) return;
    char *line = NULL;
    size_t ln = 0;
    while (getline(&line, &ln, f) > 0) {
        char *ns = strtok(line, "\t"), *key = strtok(NULL, "\t"), *ty = strtok(NULL, "\t"),
             *hex = strtok(NULL, "\t\n");
        if (!ns || !key || !ty) continue;
        if (!hex) hex = "";
        if (s_n == s_cap) {
            s_cap = s_cap ? s_cap * 2 : 64;
            s_ent = realloc(s_ent, s_cap * sizeof(ent_t));
        }
        ent_t *e = &s_ent[s_n++];
        memset(e, 0, sizeof(*e));
        snprintf(e->ns, sizeof(e->ns), "%s", ns);
        snprintf(e->key, sizeof(e->key), "%s", key);
        e->type = (nvs_type_t)strtoul(ty, NULL, 16);
        e->len = (uint32_t)(strlen(hex) / 2);
        e->data = malloc(e->len ? e->len : 1);
        for (uint32_t j = 0; j < e->len; j++) e->data[j] = (uint8_t)(hexv(hex[2 * j]) * 16 + hexv(hex[2 * j + 1]));
    }
    free(line);
    fclose(f);
}

esp_err_t nvs_flash_init(void)
{
    pthread_mutex_lock(&s_m);
    if (!s_init) {
        load();
        s_init = true;
    }
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}
esp_err_t nvs_flash_init_partition(const char *part)
{
    return strcmp(part, NVS_DEFAULT_PART_NAME) ? ESP_ERR_NVS_PART_NOT_FOUND : nvs_flash_init();
}
esp_err_t nvs_flash_deinit(void)
{
    pthread_mutex_lock(&s_m);
    s_init = false;
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}

esp_err_t nvs_flash_erase(void)
{
    pthread_mutex_lock(&s_m);
    for (size_t i = 0; i < s_n; i++) free(s_ent[i].data);
    s_n = 0;
    unlink(vf_path(FILE_NAME, t_p, sizeof(t_p)));
    s_init = false;              /* IDF: erase deinitialises */
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}
esp_err_t nvs_flash_erase_partition(const char *part)
{
    return strcmp(part, NVS_DEFAULT_PART_NAME) ? ESP_ERR_NVS_PART_NOT_FOUND : nvs_flash_erase();
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    if (!ns || !out) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_m);
    esp_err_t r = ESP_OK;
    if (!s_init) r = ESP_ERR_NVS_NOT_INITIALIZED;
    else if (strlen(ns) == 0 || strlen(ns) > NVS_NS_NAME_MAX_SIZE - 1) r = ESP_ERR_NVS_INVALID_NAME;
    else if (mode == NVS_READONLY && !ns_exists(ns)) r = ESP_ERR_NVS_NOT_FOUND;
    if (r == ESP_OK) {
        int i;
        for (i = 0; i < MAX_HANDLES && s_h[i].used; i++) {
        }
        if (i == MAX_HANDLES) {
            r = ESP_ERR_NO_MEM;
        } else {
            s_h[i].used = true;
            s_h[i].mode = mode;
            snprintf(s_h[i].ns, sizeof(s_h[i].ns), "%s", ns);
            *out = (nvs_handle_t)(i + 1);
        }
    }
    pthread_mutex_unlock(&s_m);
    return r;
}

esp_err_t nvs_open_from_partition(const char *part, const char *ns, nvs_open_mode_t mode,
                                  nvs_handle_t *out)
{
    if (strcmp(part, NVS_DEFAULT_PART_NAME)) return ESP_ERR_NVS_PART_NOT_FOUND;
    return nvs_open(ns, mode, out);
}

void nvs_close(nvs_handle_t h)
{
    pthread_mutex_lock(&s_m);
    if (h >= 1 && h <= MAX_HANDLES) s_h[h - 1].used = false;
    pthread_mutex_unlock(&s_m);
}

static const char *ns_of(nvs_handle_t h, bool write, esp_err_t *err)
{
    if (h < 1 || h > MAX_HANDLES || !s_h[h - 1].used) {
        *err = ESP_ERR_NVS_INVALID_HANDLE;
        return NULL;
    }
    if (write && s_h[h - 1].mode == NVS_READONLY) {
        *err = ESP_ERR_NVS_READ_ONLY;
        return NULL;
    }
    *err = ESP_OK;
    return s_h[h - 1].ns;
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    esp_err_t e;
    pthread_mutex_lock(&s_m);
    ns_of(h, false, &e);
    pthread_mutex_unlock(&s_m);
    return e;
}

static esp_err_t key_ok(const char *key)
{
    if (!key) return ESP_ERR_INVALID_ARG;
    if (strlen(key) > NVS_KEY_NAME_MAX_SIZE - 1) return ESP_ERR_NVS_KEY_TOO_LONG;
    if (!*key) return ESP_ERR_NVS_INVALID_NAME;
    return ESP_OK;
}

static esp_err_t set(nvs_handle_t h, const char *key, nvs_type_t t, const void *v, uint32_t len)
{
    esp_err_t e = key_ok(key);
    if (e) return e;
    if (t == NVS_TYPE_STR && len > 4000) return ESP_ERR_NVS_VALUE_TOO_LONG;
    if (t == NVS_TYPE_BLOB && len > 508000) return ESP_ERR_NVS_VALUE_TOO_LONG;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, true, &e);
    if (!ns) {
        pthread_mutex_unlock(&s_m);
        return e;
    }
    keystat(ns, key, true);
    ent_t *x = find(ns, key);
    ent_t nw = { .type = t, .len = len };
    snprintf(nw.ns, sizeof(nw.ns), "%s", ns);
    snprintf(nw.key, sizeof(nw.key), "%s", key);
    size_t room = SLOTS - slots_used() + (x ? slots_of(x) : 0);
    if (slots_of(&nw) > room) {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    if (x && x->type == t && x->len == len && !memcmp(x->data, v, len)) {
        pthread_mutex_unlock(&s_m);       /* IDF: an equal value is not rewritten */
        return ESP_OK;
    }
    nw.data = malloc(len ? len : 1);
    if (!nw.data) {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_NO_MEM;
    }
    memcpy(nw.data, v, len);
    if (x) {
        free(x->data);
        *x = nw;
    } else {
        if (s_n == s_cap) {
            s_cap = s_cap ? s_cap * 2 : 64;
            s_ent = realloc(s_ent, s_cap * sizeof(ent_t));
        }
        s_ent[s_n++] = nw;
    }
    bool ok = save();
    pthread_mutex_unlock(&s_m);
    return ok ? ESP_OK : ESP_FAIL;
}

static esp_err_t get_int(nvs_handle_t h, const char *key, nvs_type_t t, void *out, size_t sz)
{
    esp_err_t e = key_ok(key);
    if (e) return e;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, false, &e);
    if (!ns) {
        pthread_mutex_unlock(&s_m);
        return e;
    }
    keystat(ns, key, false);
    if (fault_now(ns, key)) {
        pthread_mutex_unlock(&s_m);
        return ESP_FAIL;
    }
    ent_t *x = find(ns, key);
    if (!x) e = ESP_ERR_NVS_NOT_FOUND;
    else if (x->type != t) e = ESP_ERR_NVS_TYPE_MISMATCH;
    else if (out) memcpy(out, x->data, sz);
    pthread_mutex_unlock(&s_m);
    return e;
}

#define INTS(T, ty, enm)                                                                   \
    esp_err_t nvs_set_##ty(nvs_handle_t h, const char *key, T v)                          \
    {                                                                                      \
        uint8_t b[8] = { 0 };                                                              \
        memcpy(b, &v, sizeof(v));                                                          \
        return set(h, key, enm, b, sizeof(v));                                             \
    }                                                                                      \
    esp_err_t nvs_get_##ty(nvs_handle_t h, const char *key, T *out)                       \
    {                                                                                      \
        return get_int(h, key, enm, out, sizeof(T));                                       \
    }
INTS(int8_t, i8, NVS_TYPE_I8)
INTS(uint8_t, u8, NVS_TYPE_U8)
INTS(int16_t, i16, NVS_TYPE_I16)
INTS(uint16_t, u16, NVS_TYPE_U16)
INTS(int32_t, i32, NVS_TYPE_I32)
INTS(uint32_t, u32, NVS_TYPE_U32)
INTS(int64_t, i64, NVS_TYPE_I64)
INTS(uint64_t, u64, NVS_TYPE_U64)
#undef INTS

esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v)
{
    if (!v) return ESP_ERR_INVALID_ARG;
    return set(h, key, NVS_TYPE_STR, v, (uint32_t)strlen(v) + 1);
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len)
{
    if (!v && len) return ESP_ERR_INVALID_ARG;
    return set(h, key, NVS_TYPE_BLOB, v ? v : "", (uint32_t)len);
}

static esp_err_t get_var(nvs_handle_t h, const char *key, nvs_type_t t, void *out, size_t *len)
{
    esp_err_t e = key_ok(key);
    if (e) return e;
    if (!len) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, false, &e);
    if (!ns) {
        pthread_mutex_unlock(&s_m);
        return e;
    }
    keystat(ns, key, false);
    if (fault_now(ns, key)) {
        pthread_mutex_unlock(&s_m);
        return ESP_FAIL;
    }
    ent_t *x = find(ns, key);
    if (!x) e = ESP_ERR_NVS_NOT_FOUND;
    else if (x->type != t) e = ESP_ERR_NVS_TYPE_MISMATCH;
    else if (!out) *len = x->len;
    else if (*len < x->len) {
        *len = x->len;
        e = ESP_ERR_NVS_INVALID_LENGTH;
    } else {
        memcpy(out, x->data, x->len);
        *len = x->len;
    }
    pthread_mutex_unlock(&s_m);
    return e;
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    return get_var(h, key, NVS_TYPE_STR, out, len);
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    return get_var(h, key, NVS_TYPE_BLOB, out, len);
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    esp_err_t e = key_ok(key);
    if (e) return e;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, true, &e);
    if (!ns) {
        pthread_mutex_unlock(&s_m);
        return e;
    }
    ent_t *x = find(ns, key);
    if (!x) {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_NVS_NOT_FOUND;
    }
    free(x->data);
    *x = s_ent[--s_n];
    bool ok = save();
    pthread_mutex_unlock(&s_m);
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t nvs_erase_all(nvs_handle_t h)
{
    esp_err_t e;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, true, &e);
    if (!ns) {
        pthread_mutex_unlock(&s_m);
        return e;
    }
    for (size_t i = 0; i < s_n;) {
        if (!strcmp(s_ent[i].ns, ns)) {
            free(s_ent[i].data);
            s_ent[i] = s_ent[--s_n];
        } else {
            i++;
        }
    }
    bool ok = save();
    pthread_mutex_unlock(&s_m);
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t nvs_get_stats(const char *part, nvs_stats_t *out)
{
    (void)part;
    if (!out) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_m);
    size_t u = slots_used();
    size_t nss = 0;
    for (size_t i = 0; i < s_n; i++) {
        bool seen = false;
        for (size_t j = 0; j < i; j++)
            if (!strcmp(s_ent[j].ns, s_ent[i].ns)) { seen = true; break; }
        if (!seen) nss++;
    }
    pthread_mutex_unlock(&s_m);
    out->used_entries = u;
    out->free_entries = 6 * 126 - u;
    out->available_entries = SLOTS - u;
    out->total_entries = 6 * 126;
    out->namespace_count = nss;
    return ESP_OK;
}

esp_err_t nvs_get_used_entry_count(nvs_handle_t h, size_t *out)
{
    esp_err_t e;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, false, &e);
    size_t k = 0;
    if (ns)
        for (size_t i = 0; i < s_n; i++)
            if (!strcmp(s_ent[i].ns, ns)) k += slots_of(&s_ent[i]);
    pthread_mutex_unlock(&s_m);
    if (out) *out = k;
    return e;
}

esp_err_t nvs_find_key(nvs_handle_t h, const char *key, nvs_type_t *out)
{
    esp_err_t e;
    pthread_mutex_lock(&s_m);
    const char *ns = ns_of(h, false, &e);
    if (ns) {
        ent_t *x = find(ns, key);
        if (!x) e = ESP_ERR_NVS_NOT_FOUND;
        else if (out) *out = x->type;
    }
    pthread_mutex_unlock(&s_m);
    return e;
}

void vf_nvs_dump(FILE *f)
{
    pthread_mutex_lock(&s_m);
    for (int i = 0; i < KEYSTATS && s_ks[i].key[0]; i++)
        fprintf(f, "vfleet: nvs %s/%s: %u reads, %u writes\n", s_ks[i].ns, s_ks[i].key, s_ks[i].reads,
                s_ks[i].writes);
    pthread_mutex_unlock(&s_m);
}

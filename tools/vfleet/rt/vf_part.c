/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the flash, its partitions, OTA, the image format (see
 * inc/vf_part.h). The partition table is partitions.csv's (the runner
 * passes it); the flash is <dir>/flash.bin, 32 MB, mapped. Which app slot
 * boots is <dir>/otadata.txt. An image is checked as IDF's bootloader and
 * esp_ota_end() check it: the 0xE9 header, the segments within the slot,
 * the XOR checksum, the SHA-256 appended. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"
#include "vf.h"
#include "vf_part.h"

#define FLASH_SIZE (32u * 1024u * 1024u)
#define MAX_PARTS 16

static esp_partition_t s_parts[MAX_PARTS];
static int s_nparts;
static uint8_t *s_flash;
static const esp_partition_t *s_running, *s_boot;
static pthread_mutex_t s_pm = PTHREAD_MUTEX_INITIALIZER;
static const char *TAG = "vf_flash";

static uint32_t num(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e;
    unsigned long v = strtoul(s, &e, 0);
    while (*e == ' ' || *e == '\t') e++;
    if (*e == 'K' || *e == 'k') v *= 1024;
    else if (*e == 'M' || *e == 'm') v *= 1024 * 1024;
    return (uint32_t)v;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
    return s;
}

static int subtype_of(const char *type, const char *sub)
{
    if (!strcmp(type, "app")) {
        if (!strcmp(sub, "factory")) return ESP_PARTITION_SUBTYPE_APP_FACTORY;
        if (!strncmp(sub, "ota_", 4)) return ESP_PARTITION_SUBTYPE_APP_OTA_MIN + atoi(sub + 4);
        return (int)num(sub);
    }
    if (!strcmp(sub, "ota")) return ESP_PARTITION_SUBTYPE_DATA_OTA;
    if (!strcmp(sub, "phy")) return ESP_PARTITION_SUBTYPE_DATA_PHY;
    if (!strcmp(sub, "nvs")) return ESP_PARTITION_SUBTYPE_DATA_NVS;
    if (!strcmp(sub, "fat")) return ESP_PARTITION_SUBTYPE_DATA_FAT;
    return (int)num(sub);
}

static void table_load(const char *csv)
{
    FILE *f = fopen(csv, "r");
    if (!f) vf_fatal("cannot read the partition table %s: %s", csv, strerror(errno));
    char line[256];
    while (fgets(line, sizeof(line), f) && s_nparts < MAX_PARTS) {
        char *l = trim(line);
        if (!*l || *l == '#') continue;
        char *fld[5] = { 0 };
        int k = 0;
        for (char *t = strtok(l, ","); t && k < 5; t = strtok(NULL, ",")) fld[k++] = trim(t);
        if (k < 5) continue;
        esp_partition_t *p = &s_parts[s_nparts++];
        memset(p, 0, sizeof(*p));
        snprintf(p->label, sizeof(p->label), "%s", fld[0]);
        p->type = !strcmp(fld[1], "app") ? ESP_PARTITION_TYPE_APP : ESP_PARTITION_TYPE_DATA;
        p->subtype = (esp_partition_subtype_t)subtype_of(fld[1], fld[2]);
        p->address = num(fld[3]);
        p->size = num(fld[4]);
        p->erase_size = 4096;
    }
    fclose(f);
    if (!s_nparts) vf_fatal("no partitions in %s", csv);
}

static const esp_partition_t *by_label(const char *l)
{
    for (int i = 0; i < s_nparts; i++)
        if (!strcmp(s_parts[i].label, l)) return &s_parts[i];
    return NULL;
}

/* ---- the image format (IDF's esp_image_format.c, the parts used here) */

static esp_err_t image_check(uint32_t off, uint32_t limit, esp_image_metadata_t *md, bool verify)
{
    if (off + sizeof(esp_image_header_t) > FLASH_SIZE) return ESP_ERR_INVALID_ARG;
    memset(md, 0, sizeof(*md));
    md->start_addr = off;
    memcpy(&md->image, s_flash + off, sizeof(esp_image_header_t));
    if (md->image.magic != ESP_IMAGE_HEADER_MAGIC) return ESP_ERR_IMAGE_INVALID;
    if (md->image.segment_count == 0 || md->image.segment_count > ESP_IMAGE_MAX_SEGMENTS) return ESP_ERR_IMAGE_INVALID;
    uint32_t p = off + sizeof(esp_image_header_t);
    uint8_t ck = 0xEF;
    for (int i = 0; i < md->image.segment_count; i++) {
        if (p + 8 > off + limit) return ESP_ERR_IMAGE_INVALID;
        memcpy(&md->segments[i], s_flash + p, 8);
        p += 8;
        md->segment_data[i] = p;
        uint32_t n = md->segments[i].data_len;
        if (n > limit || p + n > off + limit) return ESP_ERR_IMAGE_INVALID;
        if (verify)
            for (uint32_t j = 0; j < n; j++) ck ^= s_flash[p + j];
        p += n;
    }
    uint32_t len = p - off + 1;              /* + the checksum byte */
    len = (len + 15) & ~15u;
    if (verify && s_flash[off + len - 1] != ck) {
        ESP_LOGE(TAG, "Checksum failed. Calculated 0x%x read 0x%x", ck, s_flash[off + len - 1]);
        return ESP_ERR_IMAGE_INVALID;
    }
    if (md->image.hash_appended) {
        if (verify) {
            uint8_t h[32];
            mbedtls_sha256(s_flash + off, len, h, 0);
            if (memcmp(h, s_flash + off + len, 32)) {
                ESP_LOGE(TAG, "Image hash failed - image is corrupt");
                return ESP_ERR_IMAGE_INVALID;
            }
            memcpy(md->image_digest, h, 32);
        }
        len += 32;
    }
    if (len > limit) return ESP_ERR_IMAGE_INVALID;
    md->image_len = len;
    return ESP_OK;
}

esp_err_t esp_image_get_metadata(const esp_partition_pos_t *part, esp_image_metadata_t *md)
{
    if (!part || !md || !s_flash) return ESP_ERR_INVALID_ARG;
    return image_check(part->offset, part->size, md, false);
}

/* ---- boot: the slot otadata names runs this build */

static void otadata_save(const esp_partition_t *p)
{
    char b[32];
    int n = snprintf(b, sizeof(b), "boot=%s\n", p->label);
    vf_write_file("otadata.txt", b, (size_t)n);
}

void vf_part_init(const char *csv, const char *fw_image)
{
    table_load(csv);
    char p[620];
    int fd = open(vf_path("flash.bin", p, sizeof(p)), O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, FLASH_SIZE)) vf_fatal("flash.bin: %s", strerror(errno));
    s_flash = mmap(NULL, FLASH_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s_flash == MAP_FAILED) vf_fatal("flash.bin: mmap: %s", strerror(errno));
    char b[64] = "";
    size_t n = 0;
    if (vf_read_file("otadata.txt", b, sizeof(b) - 1, &n)) {
        b[n] = 0;
        char *v = strstr(b, "boot=");
        if (v) s_boot = by_label(trim(v + 5));
    }
    if (!s_boot) s_boot = by_label("ota_0");
    if (!s_boot) s_boot = by_label("factory");
    if (!s_boot) vf_fatal("no app slot in %s", csv);
    s_running = s_boot;
    /* the build that runs is this one, whatever the slot held: the slot is
       given this release's image, so what the panel serves is what runs */
    if (fw_image && *fw_image) {
        FILE *f = fopen(fw_image, "rb");
        if (!f) vf_fatal("the firmware image %s: %s", fw_image, strerror(errno));
        uint8_t *slot = s_flash + s_running->address;
        size_t k = fread(slot, 1, s_running->size, f);
        fclose(f);
        if (k < s_running->size) memset(slot + k, 0xFF, s_running->size - k);
    }
}

/* ---- esp_partition */

struct esp_partition_iterator_opaque_ {
    esp_partition_type_t type;
    esp_partition_subtype_t sub;
    char label[17];
    int i;
};

static bool match(const esp_partition_t *p, esp_partition_type_t t, esp_partition_subtype_t s, const char *l)
{
    return (t == ESP_PARTITION_TYPE_ANY || p->type == t) &&
           (s == ESP_PARTITION_SUBTYPE_ANY || p->subtype == s) && (!l || !strcmp(p->label, l));
}

const esp_partition_t *esp_partition_find_first(esp_partition_type_t t, esp_partition_subtype_t s,
                                                const char *l)
{
    for (int i = 0; i < s_nparts; i++)
        if (match(&s_parts[i], t, s, l)) return &s_parts[i];
    return NULL;
}

esp_partition_iterator_t esp_partition_find(esp_partition_type_t t, esp_partition_subtype_t s,
                                            const char *l)
{
    for (int i = 0; i < s_nparts; i++)
        if (match(&s_parts[i], t, s, l)) {
            esp_partition_iterator_t it = calloc(1, sizeof(*it));
            if (!it) return NULL;
            it->type = t;
            it->sub = s;
            if (l) snprintf(it->label, sizeof(it->label), "%s", l);
            it->i = i;
            return it;
        }
    return NULL;
}

const esp_partition_t *esp_partition_get(esp_partition_iterator_t it) { return it ? &s_parts[it->i] : NULL; }

esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t it)
{
    for (int i = it->i + 1; i < s_nparts; i++)
        if (match(&s_parts[i], it->type, it->sub, it->label[0] ? it->label : NULL)) {
            it->i = i;
            return it;
        }
    free(it);
    return NULL;
}

void esp_partition_iterator_release(esp_partition_iterator_t it) { free(it); }

static bool in_part(const esp_partition_t *p, size_t off, size_t n)
{
    return p && off <= p->size && n <= p->size - off;
}

esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    if (!in_part(p, off, n)) return ESP_ERR_INVALID_SIZE;
    memcpy(dst, s_flash + p->address + off, n);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    if (!in_part(p, off, n)) return ESP_ERR_INVALID_SIZE;
    /* NOR flash: a write clears bits, never sets them */
    const uint8_t *s = src;
    uint8_t *d = s_flash + p->address + off;
    for (size_t i = 0; i < n; i++) d[i] &= s[i];
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    if (!in_part(p, off, n)) return ESP_ERR_INVALID_SIZE;
    if (off % 4096 || n % 4096) return ESP_ERR_INVALID_ARG;
    memset(s_flash + p->address + off, 0xFF, n);
    return ESP_OK;
}

esp_err_t esp_partition_mmap(const esp_partition_t *p, size_t off, size_t n, esp_partition_mmap_memory_t mem,
                             const void **out, esp_partition_mmap_handle_t *h)
{
    (void)mem;
    if (!in_part(p, off, n)) return ESP_ERR_INVALID_ARG;
    *out = s_flash + p->address + off;
    if (h) *h = 1;
    return ESP_OK;
}

void esp_partition_munmap(esp_partition_mmap_handle_t h) { (void)h; }

/* ---- OTA */

typedef struct {
    bool used;
    const esp_partition_t *p;
    uint32_t wrote;
    bool erased_all;
} ota_t;
static ota_t s_ota[2];

const esp_partition_t *esp_ota_get_running_partition(void) { return s_running; }
const esp_partition_t *esp_ota_get_boot_partition(void) { return s_boot; }

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *from)
{
    const esp_partition_t *cur = from ? from : s_running;
    int n = 0, at = -1;
    const esp_partition_t *ota[16];
    for (int i = 0; i < s_nparts; i++)
        if (s_parts[i].type == ESP_PARTITION_TYPE_APP && s_parts[i].subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN &&
            s_parts[i].subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
            if (&s_parts[i] == cur) at = n;
            ota[n++] = &s_parts[i];
        }
    if (!n) return NULL;
    return ota[(at + 1) % n];
}

esp_err_t esp_ota_begin(const esp_partition_t *p, size_t size, esp_ota_handle_t *out)
{
    if (!p || !out) return ESP_ERR_INVALID_ARG;
    if (p == s_running) return ESP_ERR_OTA_PARTITION_CONFLICT;
    if (size != OTA_SIZE_UNKNOWN && size != OTA_WITH_SEQUENTIAL_WRITES && size > p->size)
        return ESP_ERR_INVALID_SIZE;
    pthread_mutex_lock(&s_pm);
    int i;
    for (i = 0; i < 2 && s_ota[i].used; i++) {
    }
    if (i == 2) {
        pthread_mutex_unlock(&s_pm);
        return ESP_ERR_NO_MEM;
    }
    s_ota[i] = (ota_t){ .used = true, .p = p };
    pthread_mutex_unlock(&s_pm);
    /* the erase: the whole slot for an unknown size - ~10 s on the device's
       32 MB octal flash for 3 MB; here a moment */
    size_t er = (size == OTA_SIZE_UNKNOWN || size == OTA_WITH_SEQUENTIAL_WRITES) ? p->size
                                                                                  : ((size + 4095) & ~4095u);
    if (size != OTA_WITH_SEQUENTIAL_WRITES) esp_partition_erase_range(p, 0, er);
    s_ota[i].erased_all = er == p->size;
    *out = (esp_ota_handle_t)(i + 1);
    return ESP_OK;
}

static ota_t *ota_of(esp_ota_handle_t h)
{
    if (h < 1 || h > 2 || !s_ota[h - 1].used) return NULL;
    return &s_ota[h - 1];
}

esp_err_t esp_ota_write(esp_ota_handle_t h, const void *data, size_t n)
{
    ota_t *o = ota_of(h);
    if (!o) return ESP_ERR_INVALID_ARG;
    if (o->wrote == 0 && n && ((const uint8_t *)data)[0] != ESP_IMAGE_HEADER_MAGIC) {
        ESP_LOGE("esp_ota_ops", "OTA image has invalid magic byte (expected 0xE9, saw 0x%02x)",
                 ((const uint8_t *)data)[0]);
        return ESP_ERR_OTA_VALIDATE_FAILED;
    }
    if (o->wrote + n > o->p->size) return ESP_ERR_INVALID_SIZE;
    esp_err_t e = esp_partition_write(o->p, o->wrote, data, n);
    if (e == ESP_OK) o->wrote += (uint32_t)n;
    return e;
}

esp_err_t esp_ota_abort(esp_ota_handle_t h)
{
    ota_t *o = ota_of(h);
    if (!o) return ESP_ERR_NOT_FOUND;
    o->used = false;
    return ESP_OK;
}

esp_err_t esp_ota_end(esp_ota_handle_t h)
{
    ota_t *o = ota_of(h);
    if (!o) return ESP_ERR_NOT_FOUND;
    esp_image_metadata_t md;
    esp_err_t e = o->wrote < sizeof(esp_image_header_t) ? ESP_ERR_OTA_VALIDATE_FAILED
                                                         : image_check(o->p->address, o->p->size, &md, true);
    o->used = false;
    return e == ESP_OK ? ESP_OK : ESP_ERR_OTA_VALIDATE_FAILED;
}

esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p)
{
    if (!p || p->type != ESP_PARTITION_TYPE_APP) return ESP_ERR_INVALID_ARG;
    esp_image_metadata_t md;
    if (image_check(p->address, p->size, &md, true) != ESP_OK) return ESP_ERR_OTA_VALIDATE_FAILED;
    s_boot = p;
    otadata_save(p);
    return ESP_OK;
}

esp_err_t esp_ota_get_partition_description(const esp_partition_t *p, esp_app_desc_t *out)
{
    if (!p || !out) return ESP_ERR_INVALID_ARG;
    esp_image_metadata_t md;
    if (image_check(p->address, p->size, &md, false) != ESP_OK) return ESP_ERR_NOT_FOUND;
    /* the app description opens the first segment */
    memcpy(out, s_flash + md.segment_data[0], sizeof(*out));
    if (out->magic_word != ESP_APP_DESC_MAGIC_WORD) return ESP_ERR_NOT_FOUND;
    return ESP_OK;
}

esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *out)
{
    if (!p || !out) return ESP_ERR_INVALID_ARG;
    *out = ESP_OTA_IMG_VALID;
    return ESP_OK;
}

esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) { return ESP_OK; }

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the SD card and the firmware's file calls.
 *
 * The card is the panel's folder's sd/ - a 32 GB SDHC card as the bench's
 * (30436 MB, 1-bit bus, 40 MHz). The firmware's path calls (the build
 * renames fopen, opendir, stat, mkdir, rename, unlink, remove, rmdir,
 * access, open in its objects to these) see /sdcard/... there while the
 * card is mounted, and fail ENOENT otherwise - as the device's VFS, which
 * has nothing else mounted. Nothing the firmware does reaches the host's
 * own files. FAT's limits are not modelled (8.3 names, its case rules, its
 * 4 GB file size): a name FAT would refuse works here. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"
#include "vf.h"
#include "vf_drv.h"

#define MOUNT "/sdcard"
#define CARD_SECTORS 62333952u          /* 30436 MB: the bench's SK32G */
#define FAT_TOTAL (30421ULL * 1024 * 1024)

/* the mapped paths: thread-local, so a firmware task's stack measures the
   firmware and libc, not this layer */
static __thread char t_b[1200], t_b2[1200];
static volatile bool s_mounted;
static char s_sd[600];
static sdmmc_card_t s_card;

const char *vf_sd_dir(void)
{
    if (!s_sd[0]) vf_path("sd", s_sd, sizeof(s_sd));
    return s_sd;
}

/* /sdcard/x -> <dir>/sd/x; anything else: no such file (the device's VFS) */
static const char *map(const char *p, char *buf, size_t n)
{
    if (!p) { errno = EFAULT; return NULL; }
    size_t m = strlen(MOUNT);
    if (strncmp(p, MOUNT, m) || (p[m] && p[m] != '/')) {
        errno = ENOENT;
        return NULL;
    }
    if (!s_mounted) {
        errno = ENOENT;
        return NULL;
    }
    snprintf(buf, n, "%s%s", vf_sd_dir(), p + m);
    return buf;
}

FILE *vf_fopen(const char *path, const char *mode)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? fopen(h, mode) : NULL;
}

DIR *vf_opendir(const char *path)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? opendir(h) : NULL;
}

int vf_stat(const char *path, struct stat *st)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? stat(h, st) : -1;
}

int vf_lstat(const char *path, struct stat *st)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? lstat(h, st) : -1;
}

int vf_mkdir(const char *path, mode_t m)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? mkdir(h, m) : -1;
}

int vf_rmdir(const char *path)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? rmdir(h) : -1;
}

int vf_rename(const char *a, const char *b)
{
    const char *ha = map(a, t_b, sizeof(t_b));
    const char *hb = ha ? map(b, t_b2, sizeof(t_b2)) : NULL;
    if (!ha || !hb) return -1;
    /* FAT (newlib's VFS): rename onto an existing file fails EEXIST */
    struct stat st;
    if (stat(hb, &st) == 0) {
        errno = EEXIST;
        return -1;
    }
    return rename(ha, hb);
}

int vf_unlink(const char *path)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? unlink(h) : -1;
}

int vf_remove(const char *path)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? remove(h) : -1;
}

int vf_access(const char *path, int mode)
{
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? access(h, mode) : -1;
}

int vf_open(const char *path, int flags, ...)
{
    mode_t m = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        m = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    const char *h = map(path, t_b, sizeof(t_b));
    return h ? open(h, flags, m) : -1;
}

/* ------------------------------------------------------------ the card */

esp_err_t esp_vfs_fat_sdmmc_mount(const char *base, const sdmmc_host_t *host, const void *slot,
                                  const esp_vfs_fat_mount_config_t *cfg, sdmmc_card_t **out)
{
    (void)slot; (void)cfg;
    if (!base || strcmp(base, MOUNT)) return ESP_ERR_INVALID_ARG;
    if (s_mounted) return ESP_ERR_INVALID_STATE;
    /* a card the runner pulled (vfleet.py card <panel> out): no card */
    struct stat st;
    if (stat(vf_path("sd.removed", t_b, sizeof(t_b)), &st) == 0) return ESP_ERR_TIMEOUT;
    mkdir(vf_sd_dir(), 0755);
    memset(&s_card, 0, sizeof(s_card));
    if (host) s_card.host = *host;
    snprintf(s_card.cid.name, sizeof(s_card.cid.name), "%s", "VFSD32");
    s_card.cid.mfg_id = 0x03;
    s_card.cid.oem_id = 0x5344;
    s_card.cid.serial = (int)(0x5f000000u | ((unsigned)vf_panel.index << 8) | vf_panel.mac[5]);
    s_card.csd.csd_ver = 1;
    s_card.csd.capacity = (int)CARD_SECTORS;
    s_card.csd.sector_size = 512;
    s_card.csd.read_block_len = 9;
    s_card.max_freq_khz = 40000;
    s_card.real_freq_khz = 40000;
    s_card.is_mem = 1;
    s_card.log_bus_width = 0;
    s_card.ocr = 0x40000000;           /* SDHC */
    s_mounted = true;
    if (out) *out = &s_card;
    return ESP_OK;
}

esp_err_t esp_vfs_fat_sdcard_unmount(const char *base, sdmmc_card_t *card)
{
    (void)card;
    if (!base || strcmp(base, MOUNT) || !s_mounted) return ESP_ERR_INVALID_STATE;
    s_mounted = false;
    return ESP_OK;
}

static int rm_cb(const char *p, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st; (void)flag;
    if (ftw->level == 0) return 0;     /* the card's root stays */
    return remove(p);
}

esp_err_t esp_vfs_fat_sdcard_format(const char *base, sdmmc_card_t *card)
{
    (void)card;
    if (!base || strcmp(base, MOUNT) || !s_mounted) return ESP_ERR_INVALID_STATE;
    nftw(vf_sd_dir(), rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    return ESP_OK;
}

static uint64_t s_used;
static int du_cb(const char *p, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)p; (void)ftw;
    if (flag == FTW_F) s_used += ((uint64_t)st->st_size + 32767) / 32768 * 32768;  /* 32 KB clusters */
    return 0;
}

esp_err_t esp_vfs_fat_info(const char *base, uint64_t *total, uint64_t *free_bytes)
{
    if (!base || strcmp(base, MOUNT) || !s_mounted) return ESP_ERR_INVALID_STATE;
    s_used = 0;
    nftw(vf_sd_dir(), du_cb, 16, FTW_PHYS);
    if (total) *total = FAT_TOTAL;
    if (free_bytes) *free_bytes = s_used >= FAT_TOTAL ? 0 : FAT_TOTAL - s_used;
    return ESP_OK;
}

void sdmmc_card_print_info(FILE *stream, const sdmmc_card_t *card)
{
    fprintf(stream, "Name: %s\n", card->cid.name);
    fprintf(stream, "Type: %s\n", "SDHC");
    fprintf(stream, "Speed: %.2f MHz (limit: %.2f MHz)\n", card->real_freq_khz / 1000.0,
            card->max_freq_khz / 1000.0);
    fprintf(stream, "Size: %lluMB\n", (unsigned long long)card->csd.capacity * card->csd.sector_size /
                                         (1024ULL * 1024ULL));
    fprintf(stream, "CSD: ver=%d, sector_size=%d, capacity=%d read_bl_len=%d\n", card->csd.csd_ver + 1,
            card->csd.sector_size, card->csd.capacity, card->csd.read_block_len);
    fprintf(stream, "SSR: bus_width=%d\n", 1 << card->log_bus_width);
}

esp_err_t sdmmc_get_status(sdmmc_card_t *card)
{
    (void)card;
    struct stat st;
    if (stat(vf_path("sd.removed", t_b, sizeof(t_b)), &st) == 0) return ESP_ERR_TIMEOUT;
    return s_mounted ? ESP_OK : ESP_ERR_INVALID_STATE;
}

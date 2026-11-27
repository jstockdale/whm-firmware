/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
esp_err_t whm_http_start(void);
esp_err_t whm_media_sync(const char *host);
void      whm_http_media_dirty(void);
esp_err_t whm_http_media_sha_cached(const char *name, char sha_out[65]);
esp_err_t whm_http_media_lookup(const char *name, char sha_out[65],
                                long *size);
/* the upload window (PUT /media/<name>): 'media recv [secs]' opens it,
   0 closes it; uploads are refused outside it */
#define WHM_UPLOAD_MAX (64u * 1024u * 1024u)
void      whm_http_upload_window(uint32_t secs);
bool      whm_http_upload_open(uint32_t *secs_left);
